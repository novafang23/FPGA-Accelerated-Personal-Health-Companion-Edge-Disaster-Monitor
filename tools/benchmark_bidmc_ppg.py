#!/usr/bin/env python3
"""Benchmark VALOR's actual ForgeFPGA PPG Verilog RTL + C DSP firmware on real
human PPG+ECG waveforms from the PhysioNet BIDMC PPG and Respiration Dataset
(53 subjects, 125 Hz, ODC-BY 1.0).

Pipeline per subject:
  1. Parse WFDB binary (.hea + .dat, format 16) -> 125 Hz PLETH (PPG) + Lead II ECG,
     plus 1 Hz reference Numerics.csv (HR, PULSE, RESP, SpO2).
  2. Resample PLETH 125 Hz -> 100 Hz (matching MAX30102 PPG_FIFO_RATE_HZ),
     apply firmware-equivalent adaptive AC scaling around 120 + 32-tap smoothing
     (main_shrikefi.c:1003-1018).
  3. Stream all 48,000 samples through ACTUAL Verilog RTL:
       hardware/common/moving_average_8tap.v + hardware/common/ppg_peak_detector.v
     via Icarus Verilog (tools/tb_bidmc_ppg_replay.v).
  4. Feed RTL beats + 100 Hz IR waveform through ACTUAL C firmware modules:
       hrv_analysis.c + ppg_sqi.c + ppg_respiratory_rate.c + ppg_baseline_rr.c
     via GCC-compiled tools/bidmc_c_harness.c.
  5. Extract reference R-peaks from paired 125 Hz ECG (cross-checked against
     BIDMC Numerics.csv HR) and compute subject-level HR, RMSSD, and RR metrics
     with patient-clustered 95% bootstrap confidence intervals.
  6. Export compact real-PPG feature CSV (`data/bidmc/bidmc_ppg_features.csv`)
     and cohort summary JSON (`data/bidmc/bidmc_benchmark_summary.json`).

Usage:
    python tools/benchmark_bidmc_ppg.py
    python tools/benchmark_bidmc_ppg.py --limit 10
"""

from __future__ import annotations

import argparse
import csv
import json
import math
import re
import subprocess
import sys
import tempfile
from pathlib import Path

import numpy as np
from scipy import signal

REPO = Path(__file__).resolve().parent.parent
DEFAULT_RAW = REPO / "data" / "external" / "bidmc"
DEFAULT_OUT_CSV = REPO / "data" / "bidmc" / "bidmc_ppg_features.csv"
DEFAULT_OUT_JSON = REPO / "data" / "bidmc" / "bidmc_benchmark_summary.json"


def parse_wfdb_record(raw_dir: Path, sid: str) -> dict:
    """Parse WFDB format-16 .hea + .dat into physical float64 signals."""
    hea_path = raw_dir / f"bidmc{sid}.hea"
    dat_path = raw_dir / f"bidmc{sid}.dat"
    lines = [ln.strip() for ln in hea_path.read_text(encoding="utf-8").splitlines() if ln.strip()]
    header_parts = lines[0].split()
    n_sig = int(header_parts[1])
    fs = float(header_parts[2].split("/")[0])
    n_samples = int(header_parts[3])

    sig_specs = []
    for ln in lines[1 : 1 + n_sig]:
        toks = ln.split()
        # format: <file> <fmt> <gain(baseline)/units> <adc_res> <adc_zero> <init> <cksum> <bsize> <desc...>
        gain_field = toks[2]
        m = re.match(r"^([+-]?[0-9.eE+-]+)(?:\(([+-]?\d+)\))?(?:/.*)?$", gain_field)
        if not m:
            raise ValueError(f"Cannot parse gain field {gain_field!r} in {hea_path}")
        gain = float(m.group(1))
        baseline = int(m.group(2)) if m.group(2) is not None else 0
        adc_zero = int(toks[4])
        desc = " ".join(toks[8:]).rstrip(",").strip().upper()
        sig_specs.append({"desc": desc, "gain": gain, "baseline": baseline, "adc_zero": adc_zero})

    raw = np.frombuffer(dat_path.read_bytes(), dtype="<i2")
    raw = raw[: n_samples * n_sig].reshape(n_samples, n_sig).astype(np.float64)

    signals = {}
    for ch, spec in enumerate(sig_specs):
        # WFDB physical = (adc - baseline) / gain
        base = spec["baseline"] if spec["baseline"] != 0 else spec["adc_zero"]
        phys = (raw[:, ch] - base) / (spec["gain"] if spec["gain"] != 0 else 1.0)
        signals[spec["desc"]] = phys

    return {"fs": fs, "n_samples": n_samples, "signals": signals}


def parse_numerics(raw_dir: Path, sid: str) -> dict[int, dict[str, float]]:
    """Parse 1 Hz bidmc_XX_Numerics.csv -> {sec: {hr, pulse, resp, spo2}}."""
    path = raw_dir / f"bidmc_{sid}_Numerics.csv"
    out: dict[int, dict[str, float]] = {}
    with path.open("r", encoding="utf-8", newline="") as f:
        reader = csv.DictReader(f)
        for row in reader:
            clean = {k.strip(): (v.strip() if v is not None else "") for k, v in row.items() if k}
            try:
                t = int(round(float(clean["Time [s]"])))
            except (KeyError, ValueError):
                continue

            def _f(key: str) -> float:
                val = clean.get(key, "")
                if not val or val.lower() == "nan":
                    return float("nan")
                try:
                    return float(val)
                except ValueError:
                    return float("nan")

            out[t] = {
                "hr": _f("HR"),
                "pulse": _f("PULSE"),
                "resp": _f("RESP"),
                "spo2": _f("SpO2"),
            }
    return out


def extract_ecg_rpeaks(ecg: np.ndarray, fs: float) -> np.ndarray:
    """Pan-Tompkins-style QRS detector returning sample indices of R-peaks."""
    ecg = np.nan_to_num(ecg.astype(np.float64), nan=float(np.nanmedian(ecg)))
    sos = signal.butter(2, [5.0, 18.0], btype="bandpass", fs=fs, output="sos")
    bp = signal.sosfiltfilt(sos, ecg)
    # Handle inverted lead polarity by picking dominant excursion sign after squaring
    diff = np.diff(bp, prepend=bp[0])
    sq = diff * diff
    win = max(1, int(round(0.12 * fs)))
    mwi = np.convolve(sq, np.ones(win) / win, mode="same")

    # Adaptive threshold via rolling 4 s 95th percentile
    prom = np.percentile(mwi, 90) * 0.25
    if not np.isfinite(prom) or prom <= 0:
        return np.array([], dtype=int)
    min_dist = int(round(0.28 * fs))  # <= 214 BPM refractory
    peaks, _ = signal.find_peaks(mwi, height=prom, distance=min_dist)

    # Refine each peak to the local |bp| maximum within +/- 60 ms
    half = int(round(0.06 * fs))
    refined = []
    n = len(bp)
    for p in peaks:
        lo = max(0, p - half)
        hi = min(n, p + half + 1)
        idx = lo + int(np.argmax(np.abs(bp[lo:hi])))
        if not refined or (idx - refined[-1]) >= min_dist:
            refined.append(idx)
    return np.array(refined, dtype=int)


def ecg_metrics_in_window(rpeaks: np.ndarray, fs: float, t_end_s: float, win_s: float = 30.0) -> tuple[float, float]:
    """Return (ecg_hr_bpm, ecg_rmssd_ms) over [t_end_s - win_s, t_end_s]."""
    lo_s = t_end_s - win_s
    t_pk = rpeaks / fs
    sel = t_pk[(t_pk >= lo_s) & (t_pk <= t_end_s)]
    if len(sel) < 6:
        return float("nan"), float("nan")
    ibis = np.diff(sel) * 1000.0
    valid = ibis[(ibis >= 285.0) & (ibis <= 2000.0)]
    if len(valid) < 5:
        return float("nan"), float("nan")
    med = float(np.median(valid))
    # Clean ectopic/missed beats matching Task Force / firmware 0.75-1.30x & 120 ms jump
    clean_ibis = []
    diffs = []
    prev_ok = False
    prev_val = 0.0
    for ibi in ibis:
        ok = (285.0 <= ibi <= 2000.0) and (0.75 * med <= ibi <= 1.30 * med)
        if ok:
            clean_ibis.append(ibi)
            if prev_ok and abs(ibi - prev_val) <= 120.0:
                diffs.append(ibi - prev_val)
            prev_val = ibi
            prev_ok = True
        else:
            prev_ok = False
    if len(clean_ibis) < 5 or len(diffs) < 4:
        return float("nan"), float("nan")
    hr = 60000.0 / float(np.mean(clean_ibis))
    rmssd = math.sqrt(float(np.mean(np.square(diffs))))
    return hr, rmssd


def prepare_valor_ppg_100hz(pleth_125: np.ndarray) -> tuple[np.ndarray, np.ndarray]:
    """Resample 125 Hz PLETH -> 100 Hz and produce:
      1. fg_u8: 8-bit FPGA input stream matching main_shrikefi.c:997-1054
         (DC baseline tracking + centering at 120 + 32-tap firmware boxcar)
      2. ir_u32: 18-bit MAX30102-equivalent optical IR (~100,000 + AC) for
         ppg_sqi.c and ppg_baseline_rr.c.
    """
    pleth = np.nan_to_num(pleth_125.astype(np.float64), nan=float(np.nanmedian(pleth_125)))
    # Resample 125 Hz -> 100 Hz (ratio 4/5)
    ppg_100 = signal.resample_poly(pleth, up=4, down=5)

    # Smooth DC baseline (0.64 s EMA matching max30102_scale_to_8bit_ch)
    alpha = 1.0 / 64.0
    base = np.empty_like(ppg_100)
    b = ppg_100[0]
    for i, x in enumerate(ppg_100):
        b = (1.0 - alpha) * b + alpha * x
        base[i] = b
    ac = ppg_100 - base

    # Adaptive gain so typical 95th-5th AC span maps to ~160 counts around 120
    # (exact operating point of ForgeFPGA threshold=120 + crest_fall_min=peak/4)
    p95 = float(np.percentile(ac, 95))
    p05 = float(np.percentile(ac, 5))
    span = max(p95 - p05, 1e-6)
    scale = 150.0 / span
    raw_u8 = np.clip(np.round(120.0 + ac * scale), 0.0, 255.0).astype(np.uint8)

    # Exact 32-tap (320 ms @ 100 Hz) pre-FPGA smoothing from main_shrikefi.c:1003-1018
    csum = np.cumsum(raw_u8.astype(np.int64), dtype=np.int64)
    fg_u8 = np.empty_like(raw_u8)
    for i in range(len(raw_u8)):
        if i < 32:
            fg_u8[i] = int(csum[i] // (i + 1))
        else:
            fg_u8[i] = int((csum[i] - csum[i - 32]) // 32)

    # Construct 18-bit optical IR preserving baseline respiratory modulation + AC pulse
    # Perfusion index ~2.5% (typical fingertip MAX30102: DC=100,000, AC~2,500)
    p_norm = (ppg_100 - float(np.median(ppg_100))) / span
    ir_u32 = np.clip(np.round(100000.0 + p_norm * 2500.0), 10000.0, 250000.0).astype(np.uint32)
    return fg_u8, ir_u32


def compile_harnesses(work_dir: Path) -> tuple[Path, Path]:
    vvp_path = work_dir / "bidmc_rtl.vvp"
    c_exe = work_dir / ("bidmc_c_harness.exe" if sys.platform.startswith("win") else "bidmc_c_harness")

    subprocess.run(
        [
            "iverilog",
            "-o",
            str(vvp_path),
            str(REPO / "tools" / "tb_bidmc_ppg_replay.v"),
            str(REPO / "hardware" / "common" / "moving_average_8tap.v"),
            str(REPO / "hardware" / "common" / "ppg_peak_detector.v"),
        ],
        check=True,
    )
    subprocess.run(
        [
            "gcc",
            "-O2",
            "-Wall",
            "-Wextra",
            "-Werror",
            "-pedantic",
            "-std=c11",
            f"-I{REPO / 'firmware' / 'core'}",
            str(REPO / "tools" / "bidmc_c_harness.c"),
            str(REPO / "firmware" / "core" / "hrv_analysis.c"),
            str(REPO / "firmware" / "core" / "ppg_sqi.c"),
            str(REPO / "firmware" / "core" / "ppg_respiratory_rate.c"),
            str(REPO / "firmware" / "core" / "ppg_baseline_rr.c"),
            "-lm",
            "-o",
            str(c_exe),
        ],
        check=True,
    )
    return vvp_path, c_exe


def bootstrap_ci(values: list[float], n_boot: int = 2000, seed: int = 42) -> tuple[float, float]:
    if not values:
        return float("nan"), float("nan")
    arr = np.array(values, dtype=np.float64)
    rng = np.random.default_rng(seed)
    idx = rng.integers(0, len(arr), size=(n_boot, len(arr)))
    means = np.mean(arr[idx], axis=1)
    return float(np.percentile(means, 2.5)), float(np.percentile(means, 97.5))


def run_benchmark(raw_dir: Path, subject_ids: list[str], out_csv: Path, out_json: Path) -> dict:
    with tempfile.TemporaryDirectory() as tmp:
        work = Path(tmp)
        vvp_path, c_exe = compile_harnesses(work)

        feature_rows: list[dict] = []
        subject_summaries: list[dict] = []

        for sid in subject_ids:
            hea = raw_dir / f"bidmc{sid}.hea"
            dat = raw_dir / f"bidmc{sid}.dat"
            num = raw_dir / f"bidmc_{sid}_Numerics.csv"
            if not (hea.exists() and dat.exists() and num.exists()):
                continue

            rec = parse_wfdb_record(raw_dir, sid)
            nums = parse_numerics(raw_dir, sid)
            sigs = rec["signals"]
            pleth_key = next((k for k in sigs if "PLETH" in k), None)
            ecg_key = next((k for k in ("II", "V", "AVR", "III", "MCL") if k in sigs), None)
            if pleth_key is None:
                continue

            fg_u8, ir_u32 = prepare_valor_ppg_100hz(sigs[pleth_key])
            rpeaks = extract_ecg_rpeaks(sigs[ecg_key], rec["fs"]) if ecg_key else np.array([], dtype=int)

            # Write temp inputs for Verilog RTL + C harness
            hex_path = work / f"s{sid}.hex"
            ir_path = work / f"s{sid}_ir.txt"
            bt_path = work / f"s{sid}_beats.txt"
            win_path = work / f"s{sid}_win.csv"

            hex_path.write_text("\n".join(f"{int(b):02X}" for b in fg_u8) + "\n", encoding="utf-8")
            ir_path.write_text("\n".join(str(int(v)) for v in ir_u32) + "\n", encoding="utf-8")

            # Execute actual Verilog RTL simulation
            subprocess.run(
                [
                    "vvp",
                    str(vvp_path),
                    f"+SAMPLES={hex_path}",
                    f"+NSAMP={len(fg_u8)}",
                    "+THRESH=120",
                    f"+OUT={bt_path}",
                ],
                check=True,
                stdout=subprocess.DEVNULL,
            )

            # Execute actual C firmware DSP harness
            c_proc = subprocess.run(
                [str(c_exe), str(ir_path), str(bt_path), str(win_path)],
                check=True,
                capture_output=True,
                text=True,
            )
            c_summary = {}
            for ln in c_proc.stdout.splitlines():
                if ln.startswith("SUMMARY_JSON:"):
                    c_summary = json.loads(ln.split("SUMMARY_JSON:", 1)[1])

            hr_errs: list[float] = []
            rmssd_errs: list[float] = []
            rr_errs: list[float] = []
            rr_total = 0
            rr_pub = 0
            n_win_valid = 0

            with win_path.open("r", encoding="utf-8", newline="") as wf:
                for row in csv.DictReader(wf):
                    t_s = float(row["time_s"])
                    rtl_hr = float(row["hr_bpm"])
                    rtl_rmssd = float(row["rmssd_ms"])
                    sqi = float(row["sqi"])
                    rr_fused = float(row["rr_fused_bpm"])
                    rr_rel = int(row["rr_fused_rel"])
                    settled = int(row["hrv_settled"])

                    # 10-second reference window around [t_s - 10, t_s] from Numerics.csv
                    t_int = int(round(t_s))
                    ref_hrs = [nums[k]["hr"] for k in range(max(0, t_int - 10), t_int + 1) if k in nums and math.isfinite(nums[k]["hr"])]
                    ref_spo2s = [nums[k]["spo2"] for k in range(max(0, t_int - 10), t_int + 1) if k in nums and math.isfinite(nums[k]["spo2"])]
                    ref_rrs = [nums[k]["resp"] for k in range(max(0, t_int - 10), t_int + 1) if k in nums and math.isfinite(nums[k]["resp"])]

                    ref_hr = float(np.median(ref_hrs)) if ref_hrs else float("nan")
                    ref_spo2 = float(np.median(ref_spo2s)) if ref_spo2s else float("nan")
                    ref_rr = float(np.median(ref_rrs)) if ref_rrs else float("nan")

                    # Match ECG RMSSD span to hrv_state_t's active rolling window
                    # (up to 300 beats ~= min(t_s, 240 s)) for apples-to-apples comparison
                    match_win_s = min(t_s, 240.0)
                    ecg_hr, ecg_rmssd = ecg_metrics_in_window(rpeaks, rec["fs"], t_s, win_s=match_win_s)
                    # Only trust ECG RMSSD when ECG HR agrees with BIDMC Numerics HR within 5 BPM
                    ref_hrs_long = [nums[k]["hr"] for k in range(max(0, int(round(t_s - match_win_s))), t_int + 1) if k in nums and math.isfinite(nums[k]["hr"])]
                    ref_hr_long = float(np.median(ref_hrs_long)) if ref_hrs_long else ref_hr
                    ecg_ok = (
                        math.isfinite(ecg_hr)
                        and math.isfinite(ecg_rmssd)
                        and math.isfinite(ref_hr_long)
                        and abs(ecg_hr - ref_hr_long) <= 5.0
                    )

                    if settled and rtl_hr > 0 and math.isfinite(ref_hr):
                        hr_errs.append(abs(rtl_hr - ref_hr))
                        n_win_valid += 1
                    if settled and rtl_rmssd > 0 and ecg_ok:
                        rmssd_errs.append(abs(rtl_rmssd - ecg_rmssd))
                    if math.isfinite(ref_rr) and ref_rr > 0:
                        rr_total += 1
                        if rr_rel and rr_fused > 0:
                            rr_pub += 1
                            rr_errs.append(abs(rr_fused - ref_rr))

                    if settled and rtl_hr >= 35.0 and rtl_rmssd > 0.0 and math.isfinite(ref_spo2) and ref_spo2 >= 70.0:
                        feature_rows.append({
                            "subject_id": int(sid),
                            "time_s": round(t_s, 1),
                            "rtl_hr": round(rtl_hr, 2),
                            "rtl_rmssd": round(rtl_rmssd, 2),
                            "ref_spo2": round(ref_spo2, 1),
                            "sqi": round(sqi, 3),
                            "ref_hr": round(ref_hr, 2) if math.isfinite(ref_hr) else "",
                            "ecg_rmssd": round(ecg_rmssd, 2) if ecg_ok else "",
                            "ref_rr": round(ref_rr, 2) if math.isfinite(ref_rr) else "",
                            "est_rr": round(rr_fused, 2) if rr_rel else "",
                        })

            subj_rec = {
                "subject_id": int(sid),
                "raw_beats": c_summary.get("raw_beats", 0),
                "accepted_beats": c_summary.get("accepted", 0),
                "rejected_beats": c_summary.get("rejected", 0),
                "windows_evaluated": n_win_valid,
                "hr_mae_bpm": round(float(np.mean(hr_errs)), 3) if hr_errs else None,
                "hr_within_3bpm_pct": round(float(np.mean([e <= 3.0 for e in hr_errs]) * 100.0), 2) if hr_errs else None,
                "hr_within_5bpm_pct": round(float(np.mean([e <= 5.0 for e in hr_errs]) * 100.0), 2) if hr_errs else None,
                "rmssd_mae_ms": round(float(np.mean(rmssd_errs)), 3) if rmssd_errs else None,
                "rmssd_windows": len(rmssd_errs),
                "rr_mae_bpm": round(float(np.mean(rr_errs)), 3) if rr_errs else None,
                "rr_coverage_pct": round(rr_pub / rr_total * 100.0, 2) if rr_total else 0.0,
            }
            subject_summaries.append(subj_rec)
            print(
                f"  BIDMC-{sid}: beats={subj_rec['accepted_beats']}/{subj_rec['raw_beats']} "
                f"HR_MAE={subj_rec['hr_mae_bpm']} bpm | RMSSD_MAE={subj_rec['rmssd_mae_ms']} ms "
                f"| RR_MAE={subj_rec['rr_mae_bpm']} br/min (cov={subj_rec['rr_coverage_pct']}%)",
                flush=True,
            )

    # Aggregate subject-level metrics (patient-clustered!)
    hr_maes = [s["hr_mae_bpm"] for s in subject_summaries if s["hr_mae_bpm"] is not None]
    hr_3 = [s["hr_within_3bpm_pct"] for s in subject_summaries if s["hr_within_3bpm_pct"] is not None]
    hr_5 = [s["hr_within_5bpm_pct"] for s in subject_summaries if s["hr_within_5bpm_pct"] is not None]
    rmssd_maes = [s["rmssd_mae_ms"] for s in subject_summaries if s["rmssd_mae_ms"] is not None]
    rr_maes = [s["rr_mae_bpm"] for s in subject_summaries if s["rr_mae_bpm"] is not None]
    rr_covs = [s["rr_coverage_pct"] for s in subject_summaries]

    # Window-level correlations for paired HR & RMSSD
    hr_pairs = [(r["rtl_hr"], r["ref_hr"]) for r in feature_rows if r["ref_hr"] != ""]
    rm_pairs = [(r["rtl_rmssd"], r["ecg_rmssd"]) for r in feature_rows if r["ecg_rmssd"] != ""]
    hr_r = float(np.corrcoef([p[0] for p in hr_pairs], [p[1] for p in hr_pairs])[0, 1]) if len(hr_pairs) > 2 else float("nan")
    rm_r = float(np.corrcoef([p[0] for p in rm_pairs], [p[1] for p in rm_pairs])[0, 1]) if len(rm_pairs) > 2 else float("nan")

    summary = {
        "dataset": "PhysioNet BIDMC PPG and Respiration Dataset v1.0.0 (ODC-BY 1.0)",
        "subjects_evaluated": len(subject_summaries),
        "subjects_with_hr": len(hr_maes),
        "subjects_with_ecg_rmssd": len(rmssd_maes),
        "subjects_with_rr_pub": len(rr_maes),
        "total_feature_windows": len(feature_rows),
        "cohort_hr": {
            "subject_mean_mae_bpm": round(float(np.mean(hr_maes)), 3) if hr_maes else None,
            "subject_median_mae_bpm": round(float(np.median(hr_maes)), 3) if hr_maes else None,
            "ci95_mae_bpm": [round(x, 3) for x in bootstrap_ci(hr_maes)],
            "within_3bpm_pct": round(float(np.mean(hr_3)), 2) if hr_3 else None,
            "within_5bpm_pct": round(float(np.mean(hr_5)), 2) if hr_5 else None,
            "pearson_r": round(hr_r, 4) if math.isfinite(hr_r) else None,
        },
        "cohort_rmssd": {
            "subject_mean_mae_ms": round(float(np.mean(rmssd_maes)), 3) if rmssd_maes else None,
            "subject_median_mae_ms": round(float(np.median(rmssd_maes)), 3) if rmssd_maes else None,
            "ci95_mae_ms": [round(x, 3) for x in bootstrap_ci(rmssd_maes)],
            "pearson_r": round(rm_r, 4) if math.isfinite(rm_r) else None,
        },
        "cohort_rr": {
            "subject_mean_mae_bpm": round(float(np.mean(rr_maes)), 3) if rr_maes else None,
            "subject_median_mae_bpm": round(float(np.median(rr_maes)), 3) if rr_maes else None,
            "ci95_mae_bpm": [round(x, 3) for x in bootstrap_ci(rr_maes)],
            "mean_coverage_pct": round(float(np.mean(rr_covs)), 2) if rr_covs else 0.0,
        },
        "per_subject": subject_summaries,
    }

    out_csv.parent.mkdir(parents=True, exist_ok=True)
    with out_csv.open("w", encoding="utf-8", newline="") as f:
        cols = ["subject_id", "time_s", "rtl_hr", "rtl_rmssd", "ref_spo2", "sqi", "ref_hr", "ecg_rmssd", "ref_rr", "est_rr"]
        writer = csv.DictWriter(f, fieldnames=cols)
        writer.writeheader()
        writer.writerows(feature_rows)

    out_json.write_text(json.dumps(summary, indent=2) + "\n", encoding="utf-8")
    print(f"\nWrote {len(feature_rows)} real-PPG feature windows -> {out_csv}")
    print(f"Wrote cohort summary -> {out_json}")
    print("COHORT SUMMARY:", json.dumps({k: summary[k] for k in ("subjects_evaluated", "total_feature_windows", "cohort_hr", "cohort_rmssd", "cohort_rr")}, indent=2))
    return summary


def main() -> int:
    ap = argparse.ArgumentParser(description="Benchmark VALOR RTL+C PPG pipeline on PhysioNet BIDMC")
    ap.add_argument("--raw-dir", type=Path, default=DEFAULT_RAW)
    ap.add_argument("--out-csv", type=Path, default=DEFAULT_OUT_CSV)
    ap.add_argument("--out-json", type=Path, default=DEFAULT_OUT_JSON)
    ap.add_argument("--limit", type=int, default=53)
    args = ap.parse_args()
    ids = [f"{i:02d}" for i in range(1, min(53, max(1, args.limit)) + 1)]
    run_benchmark(args.raw_dir, ids, args.out_csv, args.out_json)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
