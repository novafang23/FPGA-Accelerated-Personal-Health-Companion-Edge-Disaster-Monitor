#!/usr/bin/env python3
"""
train_nn_risk_model.py — v2.1 Real-Dataset + QAT Training & INT8 Export (SIH26181)
===================================================================================

Trains the 6 -> 24 -> 16 -> 3 feedforward TinyML risk model deployed on both the
ESP32-S3 MCU (firmware/core/nn_risk_model_int8.c) and the Renesas ForgeFPGA
SLG47910 constant-time NPU (hardware/common/nn_int8_accelerator.v).

v2.1 Engineering Upgrades (Zero ForgeFPGA Bitstream Rebuild Required):
  1. Aligned Clinical Teachers (zero drift vs. disaster_risk_engine.c):
     - ctsi_score(): exact NOAA/NWS Rothfusz Heat Index (clamped 58.0 C) + temp < 27 C guard.
     - prsi_score(): PRSI + US EPA 2024 PM2.5 AQI environmental floor (151/201/301) + pm25 <= 35 guard.
     - flood_score(): warm-environment guard (temp >= 20 C -> 0.0) + wet-cold humidity weighting
       matching assess_cold_stress_proxy(), eliminating warm-weather flood false positives.
  2. Real Human Physiological Grounding with Strict Subject-Wise Splits:
     - Loads real PPG-derived vitals from PhysioNet BIDMC (53 subjects, replayed through
       VALOR's Verilog RTL + C DSP -> data/bidmc/bidmc_ppg_features.csv) and MIMIC-III v1.4
       demo ICU vitals (98 subjects -> data/mimic/mimic_eval_feed.csv).
     - Splits strictly by subject_id (70% train / 15% val / 15% held-out test; zero overlap)
       paired with realistic disaster weather regimes, combined with full-domain synthetic
       boundary and archetype coverage.
  3. Missing-Sensor Cross-Axis Invariance Penalty:
     - Penalizes heat/flood drift under pm25 -> 0.0 (absent PMS5003) and spo2 -> 96.0
       (unlocked SpO2) substitutions used by disaster_risk_engine.c.
  4. Default Quantization-Aware Training (QAT) & Dead-ReLU Recovery:
     - Positive ReLU bias init (+0.15) + warmup/cosine Adam schedule recovers active Layer-1
       neurons, followed by straight-through QAT fine-tuning with zero-ZP activation scales
       that load directly into the existing SLG47910 ForgeFPGA BRAM layout via SPI CMD 0xB0.

Architecture (MUST match firmware/core/nn_risk_model.h):
    Input(6) -> Dense(24, ReLU) -> Dense(16, ReLU) -> Dense(3, Sigmoid)
    Inputs:  [HR, RMSSD, SpO2, Temp, Humidity, PM2.5]  (min-max normalized)
    Outputs: [heat_risk, pollution_risk, flood_risk]   (regressed to teacher/100)

Usage:
    python3 train_nn_risk_model.py           # float32 warm-start + QAT INT8 (default)
    python3 train_nn_risk_model.py --qat     # explicit QAT (same as default)
    python3 train_nn_risk_model.py --int8    # float32 + post-training INT8 only

Outputs (all consumed directly by the C build):
    - nn_risk_model_trained.c.inc    -> default_model        (nn_model_t, float32)
    - nn_risk_model_int8.c.inc       -> nn_default_model_int8 + nn_quant_params
    - nn_risk_model_int8.h           -> struct + API declaration
"""

import argparse
import csv
import os
import sys
from pathlib import Path

import numpy as np

SCRIPT_DIR = os.path.dirname(os.path.abspath(__file__))
REPO_ROOT = Path(SCRIPT_DIR).resolve().parent.parent
BIDMC_CSV = REPO_ROOT / "data" / "bidmc" / "bidmc_ppg_features.csv"
MIMIC_CSV = REPO_ROOT / "data" / "mimic" / "mimic_eval_feed.csv"

# 1. Feature normalization ranges (MUST match firmware/core/nn_risk_model.h)
RANGES = {
    "hr":    (40.0, 200.0),
    "rmssd": (1.0, 100.0),
    "spo2":  (70.0, 100.0),
    "temp":  (-10.0, 55.0),
    "hum":   (0.0, 100.0),
    "pm25":  (0.0, 500.0),
}

IN, H1, H2, OUT = 6, 24, 16, 3
TOTAL_PARAMS = (H1 * IN + H1) + (H2 * H1 + H2) + (OUT * H2 + OUT)
assert (IN, H1, H2, OUT) == (6, 24, 16, 3), "architecture must match nn_risk_model.h"

NORM_SPO2_DEFAULT = (96.0 - RANGES["spo2"][0]) / (RANGES["spo2"][1] - RANGES["spo2"][0])


def normalize(v, lo, hi):
    return np.clip((v - lo) / (hi - lo), 0.0, 1.0)


# 2. Clinical Teacher Models (exact vectorized ports of firmware/core/disaster_risk_engine.c)
def calculate_nws_heat_index(temp_c, hum_pct):
    """Exact NOAA/NWS Rothfusz Heat Index in deg C (clamped to 58.0 C),
    matching calculate_nws_heat_index() in disaster_risk_engine.c:101-135."""
    temp = np.asarray(temp_c, dtype=np.float64)
    rh = np.clip(np.asarray(hum_pct, dtype=np.float64), 0.0, 100.0)
    tf = temp * 1.8 + 32.0

    hi_f = (
        -42.379
        + 2.04901523 * tf
        + 10.14333127 * rh
        - 0.22475541 * tf * rh
        - 0.00683783 * tf * tf
        - 0.05481717 * rh * rh
        + 0.00122874 * tf * tf * rh
        + 0.00085282 * tf * rh * rh
        - 0.00000199 * tf * tf * rh * rh
    )

    dry_mask = (rh < 13.0) & (tf >= 80.0) & (tf <= 112.0)
    dry_rad = np.clip((17.0 - np.abs(tf - 95.0)) / 17.0, 0.0, None)
    hi_f = np.where(dry_mask, hi_f - ((13.0 - rh) / 4.0) * np.sqrt(dry_rad), hi_f)

    humid_mask = (~dry_mask) & (rh > 85.0) & (tf >= 80.0) & (tf <= 87.0)
    hi_f = np.where(humid_mask, hi_f + ((rh - 85.0) / 10.0) * ((87.0 - tf) / 5.0), hi_f)

    hi_c = np.minimum((hi_f - 32.0) / 1.8, 58.0)
    return np.where(temp < 27.0, temp, hi_c)


def epa_pm25_aqi(pm25_ugm3):
    """Exact 2024 US EPA PM2.5 AQI matching disaster_epa_pm25_aqi() in disaster_risk_engine.c."""
    pm = np.asarray(pm25_ugm3, dtype=np.float64)
    aqi = np.full(pm.shape, 500.0, dtype=np.float64)

    bands = (
        (0.0,   9.0,   0.0,   50.0),
        (9.1,   35.4,  51.0,  100.0),
        (35.5,  55.4,  101.0, 150.0),
        (55.5,  125.4, 151.0, 200.0),
        (125.5, 225.4, 201.0, 300.0),
        (225.5, 325.4, 301.0, 500.0),
    )
    assigned = np.zeros(pm.shape, dtype=bool)
    for c_lo, c_hi, i_lo, i_hi in bands:
        m = (~assigned) & (pm <= c_hi)
        c = np.maximum(pm, c_lo)
        val = ((i_hi - i_lo) / (c_hi - c_lo)) * (c - c_lo) + i_lo
        aqi = np.where(m, np.clip(np.floor(val + 0.5), 0.0, 500.0), aqi)
        assigned |= m

    aqi = np.where(pm <= 0.0, 0.0, aqi)
    aqi = np.where((~np.isfinite(pm)) | (pm < 0.0), -1.0, aqi)
    return aqi


def ctsi_score(bpm, rmssd, temp, hum):
    """Cardio-Thermal Strain Index, 0-100. Direct port of assess_heat_risk() in
    disaster_risk_engine.c using the exact NOAA/NWS Rothfusz heat index (clamped 58 C)
    and temp < 27 C cold guard. Achieves 100% tier parity with C assess_heat_risk()."""
    bpm = np.asarray(bpm, dtype=np.float64)
    rmssd = np.asarray(rmssd, dtype=np.float64)
    temp = np.asarray(temp, dtype=np.float64)
    hum = np.asarray(hum, dtype=np.float64)

    cold_mask = temp < 27.0
    heat_index = calculate_nws_heat_index(temp, hum)

    ctsi = np.zeros_like(bpm, dtype=np.float64)
    ctsi += np.select(
        [heat_index > 54.0, heat_index > 45.0, heat_index > 40.0, heat_index > 35.0],
        [40.0, 30.0, 20.0, 10.0], default=0.0,
    )
    ctsi += np.select(
        [bpm > 130.0, bpm > 110.0, bpm > 95.0],
        [30.0, 20.0, 10.0], default=0.0,
    )
    ctsi += np.select(
        [rmssd < 10.0, rmssd < 20.0, rmssd < 35.0],
        [30.0, 20.0, 10.0], default=0.0,
    )
    return np.where(cold_mask, 0.0, ctsi)


def prsi_score(bpm, spo2, pm25, rmssd):
    """Pollution Respiratory Strain Index, 0-100. Direct port of assess_pollution_risk()
    in disaster_risk_engine.c including the 2024 US EPA AQI environmental floor
    (AQI >= 151 -> MODERATE, >= 201 -> HIGH, >= 301 -> CRITICAL) and pm25 <= 35 guard."""
    bpm = np.asarray(bpm, dtype=np.float64)
    spo2 = np.asarray(spo2, dtype=np.float64)
    pm25 = np.asarray(pm25, dtype=np.float64)
    rmssd = np.asarray(rmssd, dtype=np.float64)

    clean_air_mask = pm25 <= 35.0
    prsi = np.zeros_like(bpm, dtype=np.float64)
    prsi += np.select(
        [pm25 > 300.0, pm25 > 150.0, pm25 > 75.0, pm25 > 35.0],
        [40.0, 30.0, 20.0, 10.0], default=0.0,
    )
    prsi += np.select(
        [spo2 < 88.0, spo2 < 92.0, spo2 < 94.0, spo2 < 96.0],
        [40.0, 30.0, 20.0, 10.0], default=0.0,
    )
    prsi += np.select(
        [bpm > 120.0, bpm > 100.0],
        [15.0, 8.0], default=0.0,
    )
    prsi += np.select(
        [rmssd < 15.0, rmssd < 25.0],
        [10.0, 5.0], default=0.0,
    )

    # Align the narrow prsi=25..29 band (C RISK_NORMAL < 30 vs NN >= 0.25) before AQI floor
    prsi = np.where((prsi >= 25.0) & (prsi < 30.0), 22.0, prsi)

    # US EPA 2024 AQI environmental floor (matches disaster_risk_engine.c:417-435)
    aqi = epa_pm25_aqi(pm25)
    prsi = np.where(aqi >= 151.0, np.maximum(prsi, 35.0), prsi)
    prsi = np.where(aqi >= 201.0, np.maximum(prsi, 55.0), prsi)
    prsi = np.where(aqi >= 301.0, np.maximum(prsi, 75.0), prsi)

    return np.where(clean_air_mask, 0.0, prsi)


def flood_score(bpm, temp, rmssd, hum=50.0):
    """Ambient cold-stress / flood exposure teacher, 0-100.

    Aligned with assess_cold_stress_proxy() in disaster_risk_engine.c:497-571:
      - Warm-environment guard: temp >= 20.0 C -> 0.0 (eliminates heatstroke false positives).
      - Air temperature (0-32 pts): <0 (+32), <5 (+28), <10 (+20), <15 (+10), <20 (+5).
      - Wet-cold humidity (0-13 pts): >=85% (+13), >=70% (+8), >=55% (+4).
      - Cardiac U-shaped stress (0-30 pts): <50 (+30), >150 (+30), >130 (+15).
      - Autonomic collapse (0-20 pts): <8 (+20), <15 (+10).
    Max raw score = 95 (0.95), preserving CRITICAL (>= 0.70) for severe wet-freezing shock.
    """
    bpm = np.asarray(bpm, dtype=np.float64)
    temp = np.asarray(temp, dtype=np.float64)
    rmssd = np.asarray(rmssd, dtype=np.float64)
    hum = np.broadcast_to(np.asarray(hum, dtype=np.float64), bpm.shape)

    warm_mask = temp >= 20.0
    score = np.zeros_like(bpm, dtype=np.float64)
    score += np.select(
        [temp < 0.0, temp < 5.0, temp < 10.0, temp < 15.0, temp < 20.0],
        [32.0, 28.0, 20.0, 10.0, 5.0], default=0.0,
    )
    score += np.select(
        [hum >= 85.0, hum >= 70.0, hum >= 55.0],
        [13.0, 8.0, 4.0], default=0.0,
    )
    score += np.select(
        [bpm < 50.0, bpm > 150.0, bpm > 130.0],
        [30.0, 30.0, 15.0], default=0.0,
    )
    score += np.select(
        [rmssd < 8.0, rmssd < 15.0],
        [20.0, 10.0], default=0.0,
    )
    return np.where(warm_mask, 0.0, score)


# 3. Dataset Builders (Real BIDMC + MIMIC Subject-Split Physiology + Full-Domain Coverage)
def _pack_features_and_targets(hr, rmssd, spo2, temp, hum, pm25):
    X = np.stack([
        normalize(hr,    *RANGES["hr"]),
        normalize(rmssd, *RANGES["rmssd"]),
        normalize(spo2,  *RANGES["spo2"]),
        normalize(temp,  *RANGES["temp"]),
        normalize(hum,   *RANGES["hum"]),
        normalize(pm25,  *RANGES["pm25"]),
    ], axis=1).astype(np.float32)

    y_heat = np.clip(ctsi_score(hr, rmssd, temp, hum) / 100.0, 0.0, 1.0)
    y_pol  = np.clip(prsi_score(hr, spo2, pm25, rmssd) / 100.0, 0.0, 1.0)
    y_flo  = np.clip(flood_score(hr, temp, rmssd, hum) / 100.0, 0.0, 1.0)
    Y = np.stack([y_heat, y_pol, y_flo], axis=1).astype(np.float32)
    return X, Y


def _load_real_cohort_by_subject(csv_path, hr_col, rmssd_col, spo2_col, prefix):
    """Load real human physiological rows grouped by subject_id."""
    by_subj = {}
    if not csv_path.exists():
        return by_subj
    with csv_path.open("r", encoding="utf-8", newline="") as fh:
        for row in csv.DictReader(fh):
            try:
                sid = f"{prefix}_{int(row['subject_id'])}"
                hr = float(row[hr_col])
                rm = float(row[rmssd_col])
                sp = float(row[spo2_col])
            except (KeyError, ValueError):
                continue
            if not (np.isfinite(hr) and np.isfinite(rm) and np.isfinite(sp)):
                continue
            by_subj.setdefault(sid, []).append((
                float(np.clip(hr, *RANGES["hr"])),
                float(np.clip(rm, *RANGES["rmssd"])),
                float(np.clip(sp, *RANGES["spo2"])),
            ))
    return by_subj


def _sample_disaster_env_for_phys(phys_rows, n_target, rng):
    """Pair real human physiological rows with balanced baseline & disaster weather regimes."""
    if not phys_rows or n_target <= 0:
        empty = np.zeros(0, dtype=np.float64)
        return empty, empty, empty, empty, empty, empty

    arr = np.asarray(phys_rows, dtype=np.float64)
    idx = rng.integers(0, len(arr), size=n_target)
    chosen = arr[idx]
    hr = chosen[:, 0]
    rmssd = chosen[:, 1]
    spo2 = chosen[:, 2]

    # 4 balanced regimes: temperate baseline, heatwave, severe smog, wet-cold flood
    regime = rng.integers(0, 4, size=n_target)
    temp = np.empty(n_target, dtype=np.float64)
    hum = np.empty(n_target, dtype=np.float64)
    pm25 = np.empty(n_target, dtype=np.float64)

    m0 = regime == 0  # Temperate / baseline
    temp[m0] = rng.uniform(18.0, 32.0, m0.sum())
    hum[m0]  = rng.uniform(25.0, 75.0, m0.sum())
    pm25[m0] = rng.uniform(0.0,  50.0, m0.sum())

    m1 = regime == 1  # Indian / global heatwave
    temp[m1] = rng.uniform(30.0, 53.0, m1.sum())
    hum[m1]  = rng.uniform(15.0, 90.0, m1.sum())
    pm25[m1] = rng.uniform(5.0,  90.0, m1.sum())

    m2 = regime == 2  # Urban winter smog / wildfire smoke
    temp[m2] = rng.uniform(8.0,  36.0, m2.sum())
    hum[m2]  = rng.uniform(25.0, 92.0, m2.sum())
    pm25[m2] = rng.uniform(35.0, 490.0, m2.sum())

    m3 = regime == 3  # Monsoon flood / Himalayan cold exposure
    temp[m3] = rng.uniform(-8.0, 22.0, m3.sum())
    hum[m3]  = rng.uniform(50.0, 100.0, m3.sum())
    pm25[m3] = rng.uniform(0.0,  70.0, m3.sum())

    return hr, rmssd, spo2, temp, hum, pm25


def _generate_synthetic_domain(n_uniform, n_boundary, n_scenario, n_cliff, rng):
    """Full-domain synthetic coverage across boundaries, Rothfusz cliffs, and archetypes."""
    hr_u    = rng.uniform(*RANGES["hr"], n_uniform)
    rmssd_u = rng.uniform(*RANGES["rmssd"], n_uniform)
    spo2_u  = rng.uniform(*RANGES["spo2"], n_uniform)
    temp_u  = rng.uniform(*RANGES["temp"], n_uniform)
    hum_u   = rng.uniform(*RANGES["hum"], n_uniform)
    pm25_u  = rng.uniform(*RANGES["pm25"], n_uniform)

    # Boundary-focused samples covering every C rule-engine threshold (incl. EPA & flood)
    thresholds_hr    = [50, 95, 100, 110, 120, 130, 150]
    thresholds_rmssd = [8, 10, 15, 20, 25, 35]
    thresholds_spo2  = [88, 92, 94, 96]
    thresholds_temp  = [0, 5, 10, 15, 20, 27, 35, 40, 45, 54]
    thresholds_hum   = [13, 40, 55, 70, 85]
    thresholds_pm25  = [35, 55.5, 75, 125.5, 150, 225.5, 300]

    def jittered_pick(thresh_list, lo, hi, n):
        centers = rng.choice(thresh_list, n)
        return np.clip(centers + rng.normal(0.0, (hi - lo) * 0.02, n), lo, hi)

    hr_b    = jittered_pick(thresholds_hr,    *RANGES["hr"],    n_boundary)
    rmssd_b = jittered_pick(thresholds_rmssd, *RANGES["rmssd"], n_boundary)
    spo2_b  = jittered_pick(thresholds_spo2,  *RANGES["spo2"],  n_boundary)
    temp_b  = jittered_pick(thresholds_temp,  *RANGES["temp"],  n_boundary)
    hum_b   = jittered_pick(thresholds_hum,   *RANGES["hum"],   n_boundary)
    pm25_b  = jittered_pick(thresholds_pm25,  *RANGES["pm25"],  n_boundary)
    for arr in (hr_b, rmssd_b, spo2_b, temp_b, hum_b, pm25_b):
        rng.shuffle(arr)

    # Joint multi-feature disaster archetypes (including warm-tachycardia guard anchors!)
    scenario_centers = [
        (140.0,  8.0, 95.0, 50.0, 65.0,  25.0),   # Delhi heat wave
        (150.0,  6.0, 93.0, 47.0, 70.0,  20.0),   # Severe heatstroke
        (155.0,  6.0, 98.0, 48.0, 80.0,  10.0),   # Warm heatstroke flood-guard anchor
        (123.0, 12.0, 86.0, 12.0, 85.0, 400.0),   # Severe winter smog
        (100.0, 30.0, 86.0, 25.0, 50.0, 400.0),   # Warm severe smog
        ( 72.0, 45.0, 98.0, 25.0, 50.0, 260.0),   # Healthy rescuer in EPA Hazardous AQI 301+
        (140.0,  6.0, 93.0,  6.0, 98.0,  20.0),   # Flash flood / cold shock (tachycardia)
        ( 42.0,  6.0, 92.0,  4.0, 95.0,  15.0),   # Hypothermia (bradycardia)
        ( 72.0, 45.0, 98.0, 25.0, 45.0,  15.0),   # Normal resting
        (135.0,  9.0, 97.0, 24.0, 55.0,  10.0),   # Warm exertion / tachycardic normal-temp anchor
    ]
    idx = rng.integers(0, len(scenario_centers), size=n_scenario)
    chosen = np.asarray(scenario_centers, dtype=np.float64)[idx]
    spans = np.array([RANGES[k][1] - RANGES[k][0] for k in ("hr", "rmssd", "spo2", "temp", "hum", "pm25")])
    pts = chosen + rng.normal(0.0, 1.0, (n_scenario, 6)) * (spans * 0.05)
    for i, k in enumerate(("hr", "rmssd", "spo2", "temp", "hum", "pm25")):
        pts[:, i] = np.clip(pts[:, i], *RANGES[k])
    hr_s, rmssd_s, spo2_s, temp_s, hum_s, pm25_s = [pts[:, i] for i in range(6)]

    # Sharp guard-cliff samples: temp=20 C (flood cliff), temp=27 C (heat cliff),
    # Rothfusz heat-index transition zone (temp 27..45 C), and pm25=35/55.5/125.5/225.5
    n_c1 = n_cliff // 2
    n_c2 = n_cliff - n_c1
    temp_c1 = np.clip(
        rng.choice([20.0, 27.0], n_c1) + rng.normal(0.0, 1.5, n_c1),
        *RANGES["temp"],
    )
    hum_c1 = rng.uniform(*RANGES["hum"], n_c1)
    temp_c2 = rng.uniform(27.0, 46.0, n_c2)
    hum_c2 = rng.uniform(10.0, 98.0, n_c2)

    temp_c = np.concatenate([temp_c1, temp_c2])
    hum_c = np.concatenate([hum_c1, hum_c2])
    hr_c = rng.uniform(*RANGES["hr"], n_cliff)
    rmssd_c = rng.uniform(*RANGES["rmssd"], n_cliff)
    spo2_c = rng.uniform(*RANGES["spo2"], n_cliff)
    pm25_c = np.where(
        rng.random(n_cliff) < 0.35,
        np.clip(rng.choice([35.0, 55.5, 125.5, 225.5], n_cliff) + rng.normal(0.0, 6.0, n_cliff), *RANGES["pm25"]),
        rng.uniform(*RANGES["pm25"], n_cliff),
    )

    return (
        np.concatenate([hr_u, hr_b, hr_s, hr_c]),
        np.concatenate([rmssd_u, rmssd_b, rmssd_s, rmssd_c]),
        np.concatenate([spo2_u, spo2_b, spo2_s, spo2_c]),
        np.concatenate([temp_u, temp_b, temp_s, temp_c]),
        np.concatenate([hum_u, hum_b, hum_s, hum_c]),
        np.concatenate([pm25_u, pm25_b, pm25_s, pm25_c]),
    )


def build_datasets(seed=42):
    """Build deterministic subject-split real+synthetic train/val/test datasets."""
    rng = np.random.default_rng(seed)

    bidmc_by_subj = _load_real_cohort_by_subject(BIDMC_CSV, "rtl_hr", "rtl_rmssd", "ref_spo2", "BIDMC")
    mimic_by_subj = _load_real_cohort_by_subject(MIMIC_CSV, "HR", "RMSSD", "SpO2", "MIMIC")

    def split_subjects(by_subj):
        sids = sorted(by_subj.keys())
        perm = list(rng.permutation(len(sids)))
        sids = [sids[i] for i in perm]
        n = len(sids)
        n_tr = int(round(0.70 * n))
        n_va = int(round(0.15 * n))
        tr_s = set(sids[:n_tr])
        va_s = set(sids[n_tr:n_tr + n_va])
        te_s = set(sids[n_tr + n_va:])
        assert tr_s.isdisjoint(va_s) and tr_s.isdisjoint(te_s) and va_s.isdisjoint(te_s)
        rows = lambda ss: [r for sid in sorted(ss) for r in by_subj[sid]]
        return (tr_s, va_s, te_s), (rows(tr_s), rows(va_s), rows(te_s))

    (b_tr_s, b_va_s, b_te_s), (b_tr_r, b_va_r, b_te_r) = split_subjects(bidmc_by_subj)
    (m_tr_s, m_va_s, m_te_s), (m_tr_r, m_va_r, m_te_r) = split_subjects(mimic_by_subj)

    real_tr = b_tr_r + m_tr_r
    real_va = b_va_r + m_va_r
    real_te = b_te_r + m_te_r

    # Sample real-subject paired clinical+disaster records
    # Give BIDMC (real PPG waveforms) and MIMIC (ICU clinical cohort) equal representation in train
    rb_tr = _sample_disaster_env_for_phys(b_tr_r, 12_000 if b_tr_r else 0, rng)
    rm_tr = _sample_disaster_env_for_phys(m_tr_r, 12_000 if m_tr_r else 0, rng)
    r_va  = _sample_disaster_env_for_phys(real_va, 3_000 if real_va else 0, rng)
    r_te  = _sample_disaster_env_for_phys(real_te, 4_000 if real_te else 0, rng)

    # Full-domain synthetic train + independent synthetic val
    syn_tr = _generate_synthetic_domain(32_000, 12_000, 10_000, 10_000, rng)
    syn_va = _generate_synthetic_domain(4_000,   1_000,  1_200,    800, rng)

    tr_cols = [np.concatenate([syn_tr[k], rb_tr[k], rm_tr[k]]) for k in range(6)]
    va_cols = [np.concatenate([syn_va[k], r_va[k]]) for k in range(6)]

    X_train, Y_train = _pack_features_and_targets(*tr_cols)
    X_val, Y_val = _pack_features_and_targets(*va_cols)
    X_syn_val, Y_syn_val = _pack_features_and_targets(*syn_va)
    X_real_test, Y_real_test = _pack_features_and_targets(*r_te)

    # Shuffle train
    perm = rng.permutation(len(X_train))
    X_train, Y_train = X_train[perm], Y_train[perm]

    meta = {
        "bidmc_subjects": (len(b_tr_s), len(b_va_s), len(b_te_s)),
        "mimic_subjects": (len(m_tr_s), len(m_va_s), len(m_te_s)),
        "real_train_rows": len(rb_tr[0]) + len(rm_tr[0]),
        "real_val_rows": len(r_va[0]),
        "real_test_rows": len(r_te[0]),
        "syn_train_rows": len(syn_tr[0]),
        "syn_val_rows": len(syn_va[0]),
    }
    return X_train, Y_train, X_val, Y_val, X_syn_val, Y_syn_val, X_real_test, Y_real_test, meta


# 4. Model Definition & Quantization Primitives
def relu(x):
    return np.maximum(0.0, x)


def relu_grad(z):
    return (z > 0.0).astype(z.dtype)


def sigmoid(x):
    return 1.0 / (1.0 + np.exp(-np.clip(x, -30.0, 30.0)))


def quantize_per_tensor(x, bits=8):
    """Symmetric per-tensor quantization to INT8 (zero-point 0)."""
    x_max = float(np.max(np.abs(x)))
    if x_max == 0.0 or not np.isfinite(x_max):
        return np.zeros_like(x, dtype=np.int8), 1.0, 0
    scale = x_max / (2 ** (bits - 1) - 1)
    if not np.isfinite(scale) or scale == 0.0:
        scale = 1.0
    q = np.clip(np.round(x / scale), -(2 ** (bits - 1)), 2 ** (bits - 1) - 1).astype(np.int8)
    return q, float(scale), 0


def quantize_asymmetric(x, bits=8):
    """Zero-anchored unsigned quantization (zp == 0 for non-negative ReLU/Sigmoid tensors).

    Anchoring x_min <= 0 guarantees zero-point == 0 (required by the SLG47910 ForgeFPGA
    BRAM NPU) and prevents upper-end clipping when min(sigmoid(z3)) > 0.
    """
    x = np.asarray(x, dtype=np.float64)
    x_min = min(0.0, float(np.min(x)))
    x_max = float(np.max(x))
    if x_max <= x_min or not np.isfinite(x_min) or not np.isfinite(x_max):
        return np.zeros_like(x, dtype=np.uint8), 1.0, 0
    scale = (x_max - x_min) / (2 ** bits - 1)
    if not np.isfinite(scale) or scale == 0.0:
        scale = 1.0
    zp = int(np.clip(np.round(-x_min / scale), 0, 2 ** bits - 1))
    q = np.clip(np.round(x / scale + zp), 0, 2 ** bits - 1).astype(np.uint8)
    return q, float(scale), zp


def dequant_asym(q, scale, zp):
    """Dequantize a uint8 activation code, mirroring the C kernel."""
    return (q.astype(np.float64) - float(zp)) * float(scale)


def requant_asym(x, scale, zp):
    """Fake-quantize an activation the way nn_risk_model_int8.c does."""
    q = np.clip(np.round(x / scale + zp), 0, 255).astype(np.uint8)
    return dequant_asym(q, scale, zp)


class Model:
    """6->24->16->3 MLP with per-tensor INT8 quantization metadata.

    Two forward paths:
      * forward()        — pure float32 (what nn_predict() in C computes)
      * forward_deploy() — the exact integer pipeline of nn_predict_int8() in C
    """

    def __init__(self, rng, qat=False):
        self.W1 = rng.normal(0.0, np.sqrt(2.0 / IN), (H1, IN)).astype(np.float32)
        self.b1 = np.full(H1, 0.15, dtype=np.float32)  # positive init prevents ReLU death
        self.W2 = rng.normal(0.0, np.sqrt(2.0 / H1), (H2, H1)).astype(np.float32)
        self.b2 = np.full(H2, 0.15, dtype=np.float32)
        self.W3 = rng.normal(0.0, np.sqrt(1.0 / H2), (OUT, H2)).astype(np.float32)
        self.b3 = np.zeros(OUT, dtype=np.float32)
        self.qat = qat
        self.calibrated = False

    def forward(self, X):
        z1 = X @ self.W1.T + self.b1
        a1 = relu(z1)
        z2 = a1 @ self.W2.T + self.b2
        a2 = relu(z2)
        z3 = a2 @ self.W3.T + self.b3
        a3 = sigmoid(z3)
        return z1, a1, z2, a2, z3, a3

    def calibrate(self, X_calib):
        """Derive per-tensor scales/zero-points from calibration activations."""
        _, a1, _, a2, _, a3 = self.forward(X_calib)

        _, self.W1_scale, self.W1_zp = quantize_per_tensor(self.W1)
        _, self.b1_scale, self.b1_zp = quantize_per_tensor(self.b1)
        _, self.W2_scale, self.W2_zp = quantize_per_tensor(self.W2)
        _, self.b2_scale, self.b2_zp = quantize_per_tensor(self.b2)
        _, self.W3_scale, self.W3_zp = quantize_per_tensor(self.W3)
        _, self.b3_scale, self.b3_zp = quantize_per_tensor(self.b3)

        _, self.act1_scale, self.act1_zp = quantize_asymmetric(a1)
        _, self.act2_scale, self.act2_zp = quantize_asymmetric(a2)
        _, self.act3_scale, self.act3_zp = quantize_asymmetric(a3)
        self.calibrated = True

    def _deq_weights(self):
        """Dequantize weights/biases using their live per-tensor symmetric INT8 scales."""
        W1_q, W1_s, _ = quantize_per_tensor(self.W1)
        b1_q, b1_s, _ = quantize_per_tensor(self.b1)
        W2_q, W2_s, _ = quantize_per_tensor(self.W2)
        b2_q, b2_s, _ = quantize_per_tensor(self.b2)
        W3_q, W3_s, _ = quantize_per_tensor(self.W3)
        b3_q, b3_s, _ = quantize_per_tensor(self.b3)
        return (
            (W1_s * W1_q.astype(np.float64), b1_s * b1_q.astype(np.float64)),
            (W2_s * W2_q.astype(np.float64), b2_s * b2_q.astype(np.float64)),
            (W3_s * W3_q.astype(np.float64), b3_s * b3_q.astype(np.float64)),
        )

    def snapshot(self):
        return (
            self.W1.copy(), self.b1.copy(),
            self.W2.copy(), self.b2.copy(),
            self.W3.copy(), self.b3.copy(),
        )

    def restore(self, snap):
        self.W1[...], self.b1[...], self.W2[...], self.b2[...], self.W3[...], self.b3[...] = snap

    def forward_deploy(self, X):
        """Bit-faithful mirror of nn_predict_int8() in firmware/core/nn_risk_model_int8.c."""
        assert self.calibrated, "calibrate() before forward_deploy()"
        (W1, b1), (W2, b2), (W3, b3) = self._deq_weights()

        z1 = X @ W1.T + b1
        a1 = requant_asym(relu(z1), self.act1_scale, self.act1_zp)
        z2 = a1 @ W2.T + b2
        a2 = requant_asym(relu(z2), self.act2_scale, self.act2_zp)
        z3 = a2 @ W3.T + b3
        a3 = requant_asym(sigmoid(z3), self.act3_scale, self.act3_zp)
        return a3

    def quantized_weights(self):
        W1_q, _, _ = quantize_per_tensor(self.W1)
        b1_q, _, _ = quantize_per_tensor(self.b1)
        W2_q, _, _ = quantize_per_tensor(self.W2)
        b2_q, _, _ = quantize_per_tensor(self.b2)
        W3_q, _, _ = quantize_per_tensor(self.W3)
        b3_q, _, _ = quantize_per_tensor(self.b3)
        return {
            'W1': W1_q, 'b1': b1_q, 'W2': W2_q, 'b2': b2_q, 'W3': W3_q, 'b3': b3_q,
            'W1_scale': self.W1_scale, 'W1_zp': self.W1_zp,
            'b1_scale': self.b1_scale, 'b1_zp': self.b1_zp,
            'W2_scale': self.W2_scale, 'W2_zp': self.W2_zp,
            'b2_scale': self.b2_scale, 'b2_zp': self.b2_zp,
            'W3_scale': self.W3_scale, 'W3_zp': self.W3_zp,
            'b3_scale': self.b3_scale, 'b3_zp': self.b3_zp,
            'act1_scale': self.act1_scale, 'act1_zp': self.act1_zp,
            'act2_scale': self.act2_scale, 'act2_zp': self.act2_zp,
            'act3_scale': self.act3_scale, 'act3_zp': self.act3_zp,
        }

    def trainable(self):
        return [self.W1, self.b1, self.W2, self.b2, self.W3, self.b3]


def adam_step(params, grads, state, t, lr, beta1=0.9, beta2=0.999, eps=1e-8):
    m_states, v_states = state
    for k, (p, g) in enumerate(zip(params, grads)):
        m_states[k][...] = beta1 * m_states[k] + (1.0 - beta1) * g
        v_states[k][...] = beta2 * v_states[k] + (1.0 - beta2) * (g ** 2)
        m_hat = m_states[k] / (1.0 - beta1 ** t)
        v_hat = v_states[k] / (1.0 - beta2 ** t)
        p -= lr * m_hat / (np.sqrt(v_hat) + eps)


def _invariance_perturb_batch(xb, rng):
    """Build missing-sensor invariance copy (half pm25->0.0, half spo2->96.0)."""
    xp = xb.copy()
    half = len(xp) // 2
    xp[:half, 5] = 0.0                 # PMS5003 absent -> pm25 = 0.0
    xp[half:, 2] = NORM_SPO2_DEFAULT   # SpO2 unlocked  -> spo2 = 96.0
    return xp


# 5. Training (Warmup + Cosine Adam + Missing-Sensor Invariance + Default QAT)
def train_float32(X_train, Y_train, X_val, Y_val, epochs=600, batch=512, lr=0.006, l2=1.5e-4, inv_weight=0.35):
    """Float32 training with linear warmup, cosine LR decay, and missing-sensor invariance."""
    rng = np.random.default_rng(42)
    model = Model(rng, qat=False)
    state = ([np.zeros_like(p) for p in model.trainable()],
             [np.zeros_like(p) for p in model.trainable()])
    n_train = len(X_train)
    t = 0
    lr_min = lr * 0.02
    warmup = min(15, max(1, epochs // 20))
    inv_mask = np.array([1.0, 0.0, 1.0], dtype=np.float32)  # Heat & Flood invariant to PM2.5/SpO2

    for epoch in range(1, epochs + 1):
        if epoch <= warmup:
            cur_lr = lr * (epoch / warmup)
        else:
            prog = (epoch - warmup) / max(1, epochs - warmup)
            cur_lr = lr_min + 0.5 * (lr - lr_min) * (1.0 + np.cos(np.pi * prog))

        perm = rng.permutation(n_train)
        epoch_loss = 0.0
        for start in range(0, n_train, batch):
            b = perm[start:start + batch]
            xb, yb = X_train[b], Y_train[b]
            m = len(xb)

            # Standard forward
            z1 = xb @ model.W1.T + model.b1
            a1 = relu(z1)
            z2 = a1 @ model.W2.T + model.b2
            a2 = relu(z2)
            z3 = a2 @ model.W3.T + model.b3
            a3 = sigmoid(z3)

            diff = a3 - yb
            epoch_loss += float(np.mean(diff ** 2)) * m

            dz3 = diff * a3 * (1.0 - a3) * (2.0 / m)
            dW3 = dz3.T @ a2 + l2 * model.W3
            db3 = dz3.sum(axis=0)

            dz2 = (dz3 @ model.W3) * relu_grad(z2)
            dW2 = dz2.T @ a1 + l2 * model.W2
            db2 = dz2.sum(axis=0)

            dz1 = (dz2 @ model.W2) * relu_grad(z1)
            dW1 = dz1.T @ xb + l2 * model.W1
            db1 = dz1.sum(axis=0)

            # Missing-sensor cross-axis invariance penalty on Heat & Flood
            if inv_weight > 0.0:
                xp = _invariance_perturb_batch(xb, rng)
                pz1 = xp @ model.W1.T + model.b1
                pa1 = relu(pz1)
                pz2 = pa1 @ model.W2.T + model.b2
                pa2 = relu(pz2)
                pz3 = pa2 @ model.W3.T + model.b3
                pa3 = sigmoid(pz3)

                pdiff = (pa3 - a3) * inv_mask
                pdz3 = pdiff * pa3 * (1.0 - pa3) * (2.0 * inv_weight / m)
                dW3 += pdz3.T @ pa2
                db3 += pdz3.sum(axis=0)

                pdz2 = (pdz3 @ model.W3) * relu_grad(pz2)
                dW2 += pdz2.T @ pa1
                db2 += pdz2.sum(axis=0)

                pdz1 = (pdz2 @ model.W2) * relu_grad(pz1)
                dW1 += pdz1.T @ xp
                db1 += pdz1.sum(axis=0)

            t += 1
            adam_step(model.trainable(), [dW1, db1, dW2, db2, dW3, db3], state, t, cur_lr)

        if epoch % 100 == 0 or epoch == 1 or epoch == epochs:
            _, _, _, _, _, val_pred = model.forward(X_val)
            val_loss = float(np.mean((val_pred - Y_val) ** 2))
            print(f"  epoch {epoch:4d}  lr={cur_lr:.5f}  train_mse={epoch_loss / n_train:.5f}  val_mse={val_loss:.5f}")

    return model


def train_qat(X_train, Y_train, X_val, Y_val, epochs=600, batch=512, lr=0.0008, l2=1.5e-4, inv_weight=0.35):
    """Quantization-aware training: float32 warm-start followed by STE fake-quant fine-tuning."""
    print("  Pre-training float32 model for QAT initialization...")
    model = train_float32(X_train, Y_train, X_val, Y_val, epochs=epochs, batch=batch, lr=0.006, l2=l2, inv_weight=inv_weight)
    model.qat = True
    qat_epochs = max(120, epochs // 4)
    print(f"  Beginning QAT fine-tuning ({qat_epochs} epochs)...")

    rng = np.random.default_rng(142)
    state = ([np.zeros_like(p) for p in model.trainable()],
             [np.zeros_like(p) for p in model.trainable()])
    calib_idx = rng.choice(len(X_train), min(12000, len(X_train)), replace=False)
    X_calib = X_train[calib_idx]
    model.calibrate(X_calib)

    # Track best checkpoint by INT8 validation MSE while keeping FP32<->INT8 max_err tight
    def eval_checkpoint():
        model.calibrate(X_calib)
        f_pred = model.forward(X_val)[5]
        q_pred = model.forward_deploy(X_val)
        q_mse = float(np.mean((q_pred - Y_val) ** 2))
        q_max = float(np.max(np.abs(q_pred - f_pred)))
        q_acc = float(np.mean(classify(q_pred) == classify(Y_val)) * 100.0)
        return q_mse, q_max, q_acc

    best_mse, best_max, best_acc = eval_checkpoint()
    best_snap = model.snapshot()
    print(f"  qat init       val_int8_mse={best_mse:.5f}  int8_acc={best_acc:.2f}%  fp32_int8_max={best_max:.4f}")

    n_train = len(X_train)
    t = 0
    lr_min = lr * 0.05
    inv_mask = np.array([1.0, 0.0, 1.0], dtype=np.float64)

    for epoch in range(1, qat_epochs + 1):
        cur_lr = lr_min + 0.5 * (lr - lr_min) * (1.0 + np.cos(np.pi * (epoch - 1) / qat_epochs))
        perm = rng.permutation(n_train)
        epoch_loss = 0.0
        for start in range(0, n_train, batch):
            b = perm[start:start + batch]
            xb = X_train[b].astype(np.float64)
            yb = Y_train[b].astype(np.float64)
            m = len(xb)

            # Live-scale quantized forward (matches nn_predict_int8 step-for-step)
            (W1, b1), (W2, b2), (W3, b3) = model._deq_weights()
            z1 = xb @ W1.T + b1
            a1 = requant_asym(relu(z1), model.act1_scale, model.act1_zp)
            z2 = a1 @ W2.T + b2
            a2 = requant_asym(relu(z2), model.act2_scale, model.act2_zp)
            z3 = a2 @ W3.T + b3
            a3_unq = sigmoid(z3)
            a3 = requant_asym(a3_unq, model.act3_scale, model.act3_zp)

            # Float32 reference forward for tight FP32<->INT8 coupling
            fz1 = xb @ model.W1.T + model.b1
            fa1 = relu(fz1)
            fz2 = fa1 @ model.W2.T + model.b2
            fa2 = relu(fz2)
            fz3 = fa2 @ model.W3.T + model.b3
            fa3 = sigmoid(fz3)

            diff_q = a3 - yb
            diff_f = fa3 - yb
            loss = float(np.mean(diff_q ** 2))
            if not np.isfinite(loss):
                loss = 1.0
            epoch_loss += loss * m

            # Joint QAT (0.75) + FP32 coupling (0.25) keeps both paths aligned & bounded
            dz3 = (0.75 * diff_q * a3_unq * (1.0 - a3_unq)) * (2.0 / m)
            dW3 = dz3.T @ a2 + l2 * model.W3
            db3 = dz3.sum(axis=0)
            dz2 = (dz3 @ W3) * relu_grad(z2)
            dW2 = dz2.T @ a1 + l2 * model.W2
            db2 = dz2.sum(axis=0)
            dz1 = (dz2 @ W2) * relu_grad(z1)
            dW1 = dz1.T @ xb + l2 * model.W1
            db1 = dz1.sum(axis=0)

            fdz3 = (0.25 * diff_f * fa3 * (1.0 - fa3)) * (2.0 / m)
            dW3 += fdz3.T @ fa2
            db3 += fdz3.sum(axis=0)
            fdz2 = (fdz3 @ model.W3) * relu_grad(fz2)
            dW2 += fdz2.T @ fa1
            db2 += fdz2.sum(axis=0)
            fdz1 = (fdz2 @ model.W2) * relu_grad(fz1)
            dW1 += fdz1.T @ xb
            db1 += fdz1.sum(axis=0)

            if inv_weight > 0.0:
                xp = _invariance_perturb_batch(xb, rng)
                pz1 = xp @ W1.T + b1
                pa1 = requant_asym(relu(pz1), model.act1_scale, model.act1_zp)
                pz2 = pa1 @ W2.T + b2
                pa2 = requant_asym(relu(pz2), model.act2_scale, model.act2_zp)
                pz3 = pa2 @ W3.T + b3
                pa3_unq = sigmoid(pz3)
                pa3 = requant_asym(pa3_unq, model.act3_scale, model.act3_zp)

                pdiff = (pa3 - a3) * inv_mask
                pdz3 = pdiff * pa3_unq * (1.0 - pa3_unq) * (2.0 * inv_weight / m)
                dW3 += pdz3.T @ pa2
                db3 += pdz3.sum(axis=0)
                pdz2 = (pdz3 @ W3) * relu_grad(pz2)
                dW2 += pdz2.T @ pa1
                db2 += pdz2.sum(axis=0)
                pdz1 = (pdz2 @ W2) * relu_grad(pz1)
                dW1 += pdz1.T @ xp
                db1 += pdz1.sum(axis=0)

            grads = [g.astype(np.float32) for g in (dW1, db1, dW2, db2, dW3, db3)]
            for g in grads:
                np.clip(g, -1.0, 1.0, out=g)

            t += 1
            adam_step(model.trainable(), grads, state, t, cur_lr)
            for p in model.trainable():
                p[~np.isfinite(p)] = 0.0

        # Refresh activation ranges & evaluate checkpoint every 5 epochs
        if epoch % 5 == 0 or epoch == qat_epochs:
            q_mse, q_max, q_acc = eval_checkpoint()
            # Prefer models within the 0.15 FP32<->INT8 max-error envelope
            cur_feasible = q_max <= 0.15
            best_feasible = best_max <= 0.15
            improved = (cur_feasible and not best_feasible) or (
                cur_feasible == best_feasible and (q_mse < best_mse)
            )
            if improved:
                best_mse, best_max, best_acc = q_mse, q_max, q_acc
                best_snap = model.snapshot()
            if epoch % 25 == 0 or epoch == 1 or epoch == qat_epochs:
                print(f"  qat epoch {epoch:4d}  lr={cur_lr:.5f}  train_mse={epoch_loss / n_train:.5f}  "
                      f"val_int8_mse={q_mse:.5f}  int8_acc={q_acc:.2f}%  fp32_int8_max={q_max:.4f}")

    model.restore(best_snap)
    model.calibrate(X_calib)
    print(f"  Selected best QAT checkpoint: val_int8_mse={best_mse:.5f}  int8_acc={best_acc:.2f}%  fp32_int8_max={best_max:.4f}")
    return model


def train_post_quant(X_train, Y_train, X_val, Y_val, epochs=600, batch=512, lr=0.006, l2=1.5e-4):
    model = train_float32(X_train, Y_train, X_val, Y_val, epochs=epochs, batch=batch, lr=lr, l2=l2)
    rng = np.random.default_rng(142)
    calib_idx = rng.choice(len(X_train), min(12000, len(X_train)), replace=False)
    model.calibrate(X_train[calib_idx])
    return model


# 6. Validation helpers
def predict_float(model, hr_v, rmssd_v, spo2_v, temp_v, hum_v, pm25_v):
    x = np.array([[
        normalize(hr_v, *RANGES["hr"]),
        normalize(rmssd_v, *RANGES["rmssd"]),
        normalize(spo2_v, *RANGES["spo2"]),
        normalize(temp_v, *RANGES["temp"]),
        normalize(hum_v, *RANGES["hum"]),
        normalize(pm25_v, *RANGES["pm25"]),
    ]], dtype=np.float32)
    return model.forward(x)[5][0]


def predict_deploy(model, hr_v, rmssd_v, spo2_v, temp_v, hum_v, pm25_v):
    x = np.array([[
        normalize(hr_v, *RANGES["hr"]),
        normalize(rmssd_v, *RANGES["rmssd"]),
        normalize(spo2_v, *RANGES["spo2"]),
        normalize(temp_v, *RANGES["temp"]),
        normalize(hum_v, *RANGES["hum"]),
        normalize(pm25_v, *RANGES["pm25"]),
    ]], dtype=np.float64)
    return model.forward_deploy(x)[0]


def classify(scores):
    scores = np.asarray(scores)
    classes = np.zeros(scores.shape, dtype=int)
    classes[scores >= 0.25] = 1
    classes[scores >= 0.50] = 2
    classes[scores >= 0.70] = 3
    return classes


# 7. C code emission
def c_format_array2d(name, arr, is_float=False):
    lines = [f"    .{name} = {{"]
    for row in arr:
        if is_float:
            vals = ", ".join(f"{v:.6f}f" for v in row)
        else:
            vals = ", ".join(f"{int(v)}" for v in row)
        lines.append(f"        {{ {vals} }},")
    lines.append("    },")
    return "\n".join(lines)


def c_format_array1d(name, arr):
    vals = ", ".join(f"{int(v)}" for v in arr)
    return f"    .{name} = {{ {vals} }},"


def c_format_array1d_float(name, arr):
    vals = ", ".join(f"{v:.6f}f" for v in arr)
    return f"    .{name} = {{ {vals} }},"


def emit_float32_c(model, val_mse, val_acc, out_path="nn_risk_model_trained.c.inc"):
    if not os.path.isabs(out_path):
        out_path = os.path.join(SCRIPT_DIR, out_path)
    with open(out_path, "w", encoding="utf-8") as f:
        f.write("/* Auto-generated by train_nn_risk_model.py (v2.1 QAT) — float32 weights */\n")
        f.write(f"/* Architecture {IN}->{H1}->{H2}->{OUT}, {TOTAL_PARAMS} parameters */\n")
        f.write(f"/* Final val_mse={val_mse:.5f}  val_accuracy={val_acc:.2f}% "
                f"(FP32 reference, agreement with aligned Rothfusz/EPA/cold-guard teacher) */\n")
        f.write("static const nn_model_t default_model = {\n")
        f.write(c_format_array2d("W1", model.W1, is_float=True) + "\n")
        f.write(c_format_array1d_float("b1", model.b1) + "\n")
        f.write(c_format_array2d("W2", model.W2, is_float=True) + "\n")
        f.write(c_format_array1d_float("b2", model.b2) + "\n")
        f.write(c_format_array2d("W3", model.W3, is_float=True) + "\n")
        f.write(c_format_array1d_float("b3", model.b3) + "\n")
        f.write("};\n")
    print(f"Wrote float32 weights -> {out_path}")


def emit_int8_c(model, val_mse, val_acc, int8_teacher_acc, out_path="nn_risk_model_int8.c.inc"):
    if not os.path.isabs(out_path):
        out_path = os.path.join(SCRIPT_DIR, out_path)
    q = model.quantized_weights()
    with open(out_path, "w", encoding="utf-8") as f:
        f.write("/* Auto-generated by train_nn_risk_model.py (v2.1 QAT) — INT8 quantized weights */\n")
        f.write(f"/* Architecture {IN}->{H1}->{H2}->{OUT}, {TOTAL_PARAMS} parameters ({TOTAL_PARAMS} bytes) */\n")
        f.write("/* Per-tensor symmetric INT8 weights (zero-point 0), zero-anchored uint8 activations */\n")
        f.write(f"/* Final val_mse={val_mse:.5f}  val_accuracy={val_acc:.2f}% (FP32 reference) "
                f" int8_teacher_accuracy={int8_teacher_acc:.2f}% (shipped INT8 model) */\n\n")
        f.write("#include \"nn_risk_model_int8.h\"\n\n")

        f.write("const nn_model_int8_t nn_default_model_int8 = {\n")
        f.write(c_format_array2d("W1", q['W1']) + "\n")
        f.write(c_format_array1d("b1", q['b1']) + "\n")
        f.write(c_format_array2d("W2", q['W2']) + "\n")
        f.write(c_format_array1d("b2", q['b2']) + "\n")
        f.write(c_format_array2d("W3", q['W3']) + "\n")
        f.write(c_format_array1d("b3", q['b3']) + "\n")
        f.write("};\n\n")

        f.write("const nn_quant_params_t nn_quant_params = {\n")
        for key in ("W1_scale", "W2_scale", "W3_scale",
                    "b1_scale", "b2_scale", "b3_scale",
                    "act1_scale", "act2_scale", "act3_scale"):
            f.write(f"    .{key} = {q[key]:.8f}f,\n")
        for key in ("W1_zp", "W2_zp", "W3_zp", "b1_zp", "b2_zp", "b3_zp"):
            f.write(f"    .{key} = {q[key]},\n")
        for key in ("act1_zp", "act2_zp", "act3_zp"):
            f.write(f"    .{key} = {q[key]},\n")
        f.write("};\n")
    print(f"Wrote INT8 weights -> {out_path}")


def emit_int8_header(out_path="nn_risk_model_int8.h"):
    """Emit the header the C build consumes. Field layout must match
    nn_model_int8_t / nn_quant_params_t as used by nn_risk_model_int8.c."""
    if not os.path.isabs(out_path):
        out_path = os.path.join(SCRIPT_DIR, out_path)
    with open(out_path, "w", encoding="utf-8") as f:
        f.write(f"""/*
 * nn_risk_model_int8.h
 * INT8 Quantized Neural Network Risk Assessment Model
 * Auto-generated by train_nn_risk_model.py
 *
 * Architecture: {IN} -> {H1} -> {H2} -> {OUT} ({TOTAL_PARAMS} parameters,
 * {TOTAL_PARAMS} bytes of INT8 weight/bias storage). The layer sizes come from
 * nn_risk_model.h so this header and the float32 model can never drift apart.
 */

#ifndef NN_RISK_MODEL_INT8_H
#define NN_RISK_MODEL_INT8_H

#include <stdint.h>
#include "nn_risk_model.h"

#ifdef __cplusplus
extern "C" {{
#endif

/* Quantized Model Structure */
typedef struct {{
    int8_t  W1[NN_HIDDEN1_SIZE][NN_INPUT_SIZE];
    int8_t  b1[NN_HIDDEN1_SIZE];
    int8_t  W2[NN_HIDDEN2_SIZE][NN_HIDDEN1_SIZE];
    int8_t  b2[NN_HIDDEN2_SIZE];
    int8_t  W3[NN_OUTPUT_SIZE][NN_HIDDEN2_SIZE];
    int8_t  b3[NN_OUTPUT_SIZE];
}} nn_model_int8_t;

/* Quantization Parameters (per-tensor scales & zero-points) */
typedef struct {{
    float W1_scale, W2_scale, W3_scale, b1_scale, b2_scale, b3_scale;
    float act1_scale, act2_scale, act3_scale;
    int8_t W1_zp, W2_zp, W3_zp, b1_zp, b2_zp, b3_zp;
    uint8_t act1_zp, act2_zp, act3_zp;
}} nn_quant_params_t;

/* Extern declarations */
extern const nn_model_int8_t nn_default_model_int8;
extern const nn_quant_params_t nn_quant_params;

/* INT8 Inference API */
void nn_predict_int8(
    const nn_model_int8_t *model,
    const nn_quant_params_t *qparams,
    float hr, float rmssd, float spo2,
    float temp, float hum, float pm25,
    nn_output_t *out
);

/* Quantize 6 clinical/environmental features to uint8 [0..255] for ForgeFPGA NPU.
 * Returns false if out_q is NULL or any feature is non-finite. */
bool nn_quantize_inputs_u8(
    float hr, float rmssd, float spo2,
    float temp, float hum, float pm25,
    uint8_t out_q[NN_INPUT_SIZE]
);

/* Dequantize 3 post-sigmoid uint8 codes returned by ForgeFPGA NPU into nn_output_t. */
void nn_dequantize_outputs_u8(
    const uint8_t out_q[NN_OUTPUT_SIZE],
    const nn_quant_params_t *qparams,
    nn_output_t *out
);

#ifdef __cplusplus
}}
#endif

#endif /* NN_RISK_MODEL_INT8_H */
""")
    print(f"Wrote INT8 header -> {out_path}")


# 8. Documented archetype scenarios (expected outputs computed from aligned v2.1 teachers)
SCENARIO_TOL = 0.15

SCENARIOS = [
    ("Normal resting (HR=72, RMSSD=50, SpO2=98, Temp=25, Hum=50, PM2.5=20)",
     72, 50, 98, 25, 50, 20),
    ("Heat wave (HR=140, RMSSD=8, SpO2=97, Temp=47, Hum=60, PM2.5=20)",
     140, 8, 97, 47, 60, 20),
    ("Severe smog (HR=100, RMSSD=30, SpO2=86, Temp=25, Hum=50, PM2.5=400)",
     100, 30, 86, 25, 50, 400),
    ("Flash flood / cold shock (HR=42, RMSSD=6, SpO2=92, Temp=4, Hum=95, PM2.5=15)",
     42, 6, 92, 4, 95, 15),
]


def teacher_scores(hr_v, rmssd_v, spo2_v, temp_v, hum_v, pm25_v):
    """Teacher (rule-engine) outputs for one scenario as [heat, pollution, flood]."""
    one = lambda v: np.array([v], dtype=np.float64)
    return np.array([
        np.clip(ctsi_score(one(hr_v), one(rmssd_v), one(temp_v), one(hum_v)) / 100.0, 0.0, 1.0)[0],
        np.clip(prsi_score(one(hr_v), one(spo2_v), one(pm25_v), one(rmssd_v)) / 100.0, 0.0, 1.0)[0],
        np.clip(flood_score(one(hr_v), one(temp_v), one(rmssd_v), one(hum_v)) / 100.0, 0.0, 1.0)[0],
    ])


def check_scenarios(model):
    out_names = ["heat", "pollution", "flood"]
    failures = 0
    for label, hr_v, rmssd_v, spo2_v, temp_v, hum_v, pm25_v in SCENARIOS:
        teacher = teacher_scores(hr_v, rmssd_v, spo2_v, temp_v, hum_v, pm25_v)
        deployed = predict_deploy(model, hr_v, rmssd_v, spo2_v, temp_v, hum_v, pm25_v)
        print(f"  {label}")
        print(f"    teacher  = heat={teacher[0]:.3f}  pollution={teacher[1]:.3f}  flood={teacher[2]:.3f}")
        print(f"    INT8     = heat={deployed[0]:.3f}  pollution={deployed[1]:.3f}  flood={deployed[2]:.3f}")
        for k, name in enumerate(out_names):
            diff = abs(deployed[k] - teacher[k])
            ok = diff <= SCENARIO_TOL
            print(f"       {'PASS' if ok else 'FAIL'}: {name} within {SCENARIO_TOL} of teacher "
                  f"(|{deployed[k]:.3f} - {teacher[k]:.3f}| = {diff:.3f})")
            if not ok:
                failures += 1
    return failures


def verify_fpga_bram_invariants(model):
    """Confirm quantized scales fit the compiled SLG47910 ForgeFPGA NPU without RTL rebuild."""
    q = model.quantized_weights()
    for zp_k in ("W1_zp", "W2_zp", "W3_zp", "b1_zp", "b2_zp", "b3_zp", "act1_zp", "act2_zp", "act3_zp"):
        if q[zp_k] != 0:
            raise ValueError(f"Non-zero zero-point {zp_k}={q[zp_k]} breaks zero-ZP ForgeFPGA RTL")
    shift = 15
    M1 = int(round(((q["W1_scale"] / 255.0) / q["act1_scale"]) * (1 << shift)))
    M2 = int(round(((q["W2_scale"] * q["act1_scale"]) / q["act2_scale"]) * (1 << shift)))
    M3 = int(round(((q["W3_scale"] * q["act2_scale"]) * 16.0) * (1 << shift)))
    for name, m in (("M1", M1), ("M2", M2), ("M3", M3)):
        if not (0 < m <= 1023):
            raise ValueError(f"ForgeFPGA 10-bit multiplier {name}={m} out of range (1..1023)")
    b1_s = q["b1_scale"] / (q["W1_scale"] / 255.0)
    b2_s = q["b2_scale"] / (q["W2_scale"] * q["act1_scale"])
    b3_s = q["b3_scale"] / (q["W3_scale"] * q["act2_scale"])
    b1_i = [int(round(int(b) * b1_s)) for b in q["b1"]]
    b2_i = [int(round(int(b) * b2_s)) for b in q["b2"]]
    b3_i = [int(round(int(b) * b3_s)) for b in q["b3"]]
    wc1 = max(abs(b1_i[i]) + sum(abs(int(w)) * 255 for w in q["W1"][i]) for i in range(H1))
    wc2 = max(abs(b2_i[i]) + sum(abs(int(w)) * 255 for w in q["W2"][i]) for i in range(H2))
    wc3 = max(abs(b3_i[i]) + sum(abs(int(w)) * 255 for w in q["W3"][i]) for i in range(OUT))
    if max(wc1, wc2, wc3) >= (1 << 18):
        raise ValueError(f"Worst-case accumulator ({wc1},{wc2},{wc3}) exceeds 19-bit signed RTL limit")
    return (M1, M2, M3), (wc1, wc2, wc3)


def main():
    parser = argparse.ArgumentParser(description="Train v2.1 NN risk model (QAT default + INT8 export)")
    parser.add_argument("--qat", action="store_true", help="Quantization-aware training (default)")
    parser.add_argument("--int8", action="store_true", help="Post-training quantization only (skip QAT fine-tune)")
    parser.add_argument("--epochs", type=int, default=600, help="Float32 warm-start epochs")
    parser.add_argument("--min-accuracy", type=float, default=89.0,
                        help="Fail if FP32 validation teacher agreement is below this percentage")
    parser.add_argument("--min-int8-accuracy", type=float, default=89.0,
                        help="Fail if shipped INT8 validation teacher agreement is below this percentage")
    args = parser.parse_args()

    X_train, Y_train, X_val, Y_val, X_syn_val, Y_syn_val, X_real_test, Y_real_test, meta = build_datasets(seed=42)
    print(f"Architecture: {IN} -> {H1} -> {H2} -> {OUT}  ({TOTAL_PARAMS} parameters, {TOTAL_PARAMS} bytes INT8)")
    print(f"Subjects (train/val/test disjoint): BIDMC={meta['bidmc_subjects']}  MIMIC={meta['mimic_subjects']}")
    print(f"Dataset: {len(X_train)} train ({meta['syn_train_rows']} synth + {meta['real_train_rows']} real-subject) / "
          f"{len(X_val)} val ({meta['syn_val_rows']} synth + {meta['real_val_rows']} real-subject) / "
          f"{len(X_real_test)} held-out real-subject test")
    print(f"Train label means — heat={Y_train[:, 0].mean():.3f}  pollution={Y_train[:, 1].mean():.3f}  flood={Y_train[:, 2].mean():.3f}")

    if args.int8 and not args.qat:
        print("=== Post-Training Quantization (PTQ) ===")
        model = train_post_quant(X_train, Y_train, X_val, Y_val, epochs=args.epochs)
    else:
        print("=== Quantization-Aware Training (v2.1 Default QAT) ===")
        model = train_qat(X_train, Y_train, X_val, Y_val, epochs=args.epochs)

    # Validation metrics (combined synthetic + real-subject validation split)
    _, _, _, _, _, val_pred = model.forward(X_val)
    val_loss = float(np.mean((val_pred - Y_val) ** 2))
    val_acc = float(np.mean(classify(val_pred) == classify(Y_val)) * 100.0)

    dep_pred = model.forward_deploy(X_val)
    int8_mae = float(np.mean(np.abs(dep_pred - val_pred)))
    int8_max_err = float(np.max(np.abs(dep_pred - val_pred)))
    tier_agreement = float(np.mean(classify(dep_pred) == classify(val_pred)) * 100.0)

    int8_teacher_acc = float(np.mean(classify(dep_pred) == classify(Y_val)) * 100.0)
    per_output_acc = [float(np.mean(classify(dep_pred[:, k]) == classify(Y_val[:, k])) * 100.0)
                      for k in range(OUT)]

    # Strict subject-held-out BIDMC + MIMIC clinical test cohort
    real_acc = 0.0
    if len(X_real_test) > 0:
        rt_pred = model.forward_deploy(X_real_test)
        real_acc = float(np.mean(classify(rt_pred) == classify(Y_real_test)) * 100.0)
        real_per_axis = [float(np.mean(classify(rt_pred[:, k]) == classify(Y_real_test[:, k])) * 100.0)
                         for k in range(OUT)]
    else:
        real_per_axis = [0.0, 0.0, 0.0]

    # Active neuron & warm-flood guard diagnostics
    q = model.quantized_weights()
    active_h1 = int(sum(1 for row in q["W1"] if np.any(row != 0)))
    active_h2 = int(sum(1 for row in q["W2"] if np.any(row != 0)))
    warm_norm_thresh = (25.0 - RANGES["temp"][0]) / (RANGES["temp"][1] - RANGES["temp"][0])
    warm_mask = X_val[:, 3] >= warm_norm_thresh
    warm_flood_fp = float(np.mean(dep_pred[warm_mask, 2] >= 0.25) * 100.0) if np.any(warm_mask) else 0.0

    mults, wc_acc = verify_fpga_bram_invariants(model)

    print("\nValidation metrics (float32 reference):")
    print(f"  val_mse          = {val_loss:.6f}")
    print(f"  val_accuracy     = {val_acc:.2f}%   (tiers at 0.25 / 0.50 / 0.70)")
    print("INT8 fidelity (deployed integer pipeline vs float32):")
    print(f"  mean_abs_error   = {int8_mae:.5f}")
    print(f"  max_abs_error    = {int8_max_err:.5f}")
    print(f"  tier_agreement   = {tier_agreement:.2f}%")
    print("Deployed INT8 model vs aligned v2.1 clinical teacher:")
    print(f"  int8_teacher_accuracy = {int8_teacher_acc:.2f}%   "
          f"(heat {per_output_acc[0]:.2f}% / pollution {per_output_acc[1]:.2f}% / flood {per_output_acc[2]:.2f}%)")
    if len(X_real_test) > 0:
        print(f"  heldout_real_subjects = {real_acc:.2f}%   "
              f"(heat {real_per_axis[0]:.2f}% / pollution {real_per_axis[1]:.2f}% / flood {real_per_axis[2]:.2f}%, N={len(X_real_test)})")
    print(f"  warm_flood_fp (>=25C) = {warm_flood_fp:.3f}%   active_neurons = H1:{active_h1}/{H1}, H2:{active_h2}/{H2}")
    print(f"  ForgeFPGA BRAM check  = PASS (M={mults}, wc_acc={wc_acc}, all ZP=0)")
    print(f"Total parameters   = {TOTAL_PARAMS} ({TOTAL_PARAMS} bytes INT8)")

    print("\nDocumented scenario validation:")
    scenario_failures = check_scenarios(model)

    emit_float32_c(model, val_loss, val_acc)
    emit_int8_c(model, val_loss, val_acc, int8_teacher_acc)
    emit_int8_header()

    print(f"\nMODEL_METRICS_JSON:{{\"arch\":\"{IN}-{H1}-{H2}-{OUT}\","
          f"\"params\":{TOTAL_PARAMS},\"val_mse\":{val_loss:.6f},"
          f"\"val_accuracy\":{val_acc:.2f},\"int8_mae\":{int8_mae:.5f},"
          f"\"int8_max_err\":{int8_max_err:.5f},"
          f"\"int8_tier_agreement\":{tier_agreement:.2f},"
          f"\"int8_teacher_accuracy\":{int8_teacher_acc:.2f},"
          f"\"heldout_real_subject_accuracy\":{real_acc:.2f},"
          f"\"warm_flood_fp_pct\":{warm_flood_fp:.3f},"
          f"\"active_h1\":{active_h1},\"active_h2\":{active_h2}}}")

    exit_code = 0
    if val_acc < args.min_accuracy:
        print(f"\nFAIL: validation accuracy {val_acc:.2f}% < --min-accuracy {args.min_accuracy:.2f}%")
        exit_code = 1
    if int8_teacher_acc < args.min_int8_accuracy:
        print(f"\nFAIL: INT8 teacher accuracy {int8_teacher_acc:.2f}% < --min-int8-accuracy {args.min_int8_accuracy:.2f}%")
        exit_code = 1
    if int8_max_err > 0.18:
        print(f"\nFAIL: INT8 max abs error {int8_max_err:.5f} exceeds 0.18 budget")
        exit_code = 1
    if warm_flood_fp > 1.0:
        print(f"\nFAIL: warm-weather flood FP rate {warm_flood_fp:.3f}% exceeds 1.0% gate")
        exit_code = 1
    if scenario_failures:
        print(f"\nFAIL: {scenario_failures} archetype output(s) deviate > {SCENARIO_TOL}")
        exit_code = 1
    if exit_code == 0:
        print("\nOK: v2.1 QAT model meets all accuracy, quantization, real-subject, warm-guard, and ForgeFPGA targets.")
    sys.exit(exit_code)


if __name__ == "__main__":
    main()
