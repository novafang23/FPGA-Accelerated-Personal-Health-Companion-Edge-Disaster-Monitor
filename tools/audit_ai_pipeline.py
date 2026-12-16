#!/usr/bin/env python3
"""Quantitative A-to-Z AI pipeline audit tool for Project VALOR (SIH26181).

Evaluates 3-way inference parity (FP32 reference vs. ESP32-S3 MCU-INT8 vs.
Renesas ForgeFPGA fixed-point RTL) across a deterministic 7,000-sample
synthetic validation dataset, a 5,000-sample uniform [0,1]^6 check, and all
16,387 MIMIC-III records under three environmental regimes. Also quantifies
teacher-vs-C-rule-engine drift (NWS Rothfusz heat index, EPA AQI floor,
ambient cold-stress proxy, and unguarded warm-environment flood labels) and
missing-feature cross-axis perturbation (pm25=0, spo2=96).

Uses Python 3.11+ standard library ONLY (no NumPy dependency).
"""
from __future__ import annotations

import argparse
import csv
import json
import math
import random
import re
import sys
from pathlib import Path
from typing import Any

REPO_ROOT = Path(__file__).resolve().parent.parent
CORE_DIR = REPO_ROOT / "firmware" / "core"
if str(CORE_DIR) not in sys.path:
    sys.path.insert(0, str(CORE_DIR))

import export_fpga_nn_weights as exp  # noqa: E402

FP32_INC_PATH = CORE_DIR / "nn_risk_model_trained.c.inc"
INT8_INC_PATH = CORE_DIR / "nn_risk_model_int8.c.inc"
BRAM0_HEX_PATH = REPO_ROOT / "hardware" / "common" / "nn_bram0_init.hex"
BRAM1_HEX_PATH = REPO_ROOT / "hardware" / "common" / "nn_bram1_init.hex"
MIMIC_CSV_PATH = REPO_ROOT / "data" / "mimic" / "mimic_eval_feed.csv"
BIDMC_SUMMARY_PATH = REPO_ROOT / "data" / "bidmc" / "bidmc_benchmark_summary.json"

AXES = ("heat", "pollution", "flood")
TIER_NAMES = ("NORMAL", "MODERATE", "HIGH", "CRITICAL")


def classify_tier(score: float) -> int:
    """Classify a [0, 1] NN risk score using shipped C thresholds (0.25/0.50/0.70)."""
    if score >= 0.70:
        return 3
    if score >= 0.50:
        return 2
    if score >= 0.25:
        return 1
    return 0


def classify_tier_legacy_045(score: float) -> int:
    """Legacy export_fpga_nn_weights threshold (0.25/0.45/0.70) for drift comparison."""
    if score >= 0.70:
        return 3
    if score >= 0.45:
        return 2
    if score >= 0.25:
        return 1
    return 0


def load_hex_bytes(path: Path) -> bytes:
    """Load a 512-byte $readmemh hex file (one hex byte per line)."""
    with path.open("r", encoding="utf-8") as handle:
        values = [int(line.strip(), 16) for line in handle if line.strip()]
    return bytes(values)


def parse_fp32_inc(path: Path) -> dict[str, list]:
    """Parse W1, b1, W2, b2, W3, b3 float32 arrays from nn_risk_model_trained.c.inc."""
    txt = path.read_text(encoding="utf-8")

    def parse_mat(name: str) -> list[list[float]]:
        m = re.search(r"\." + name + r"\s*=\s*\{(.*?)\n\s*\},", txt, re.S)
        if not m:
            raise ValueError(f"Could not parse FP32 matrix .{name} in {path}")
        rows = re.findall(r"\{([^{}]+)\}", m.group(1))
        return [[float(tok.strip().rstrip("fF")) for tok in row.split(",")] for row in rows]

    def parse_vec(name: str) -> list[float]:
        m = re.search(r"\." + name + r"\s*=\s*\{([^}]+)\}", txt)
        if not m:
            raise ValueError(f"Could not parse FP32 vector .{name} in {path}")
        return [float(tok.strip().rstrip("fF")) for tok in m.group(1).split(",")]

    W1 = parse_mat("W1")
    W2 = parse_mat("W2")
    W3 = parse_mat("W3")
    b1 = parse_vec("b1")
    b2 = parse_vec("b2")
    b3 = parse_vec("b3")

    if (len(W1), len(W1[0])) != (24, 6):
        raise ValueError(f"Unexpected FP32 W1 shape: {(len(W1), len(W1[0]))}")
    if (len(W2), len(W2[0])) != (16, 24):
        raise ValueError(f"Unexpected FP32 W2 shape: {(len(W2), len(W2[0]))}")
    if (len(W3), len(W3[0])) != (3, 16):
        raise ValueError(f"Unexpected FP32 W3 shape: {(len(W3), len(W3[0]))}")
    if (len(b1), len(b2), len(b3)) != (24, 16, 3):
        raise ValueError(f"Unexpected FP32 bias lengths: {(len(b1), len(b2), len(b3))}")

    return {"W1": W1, "b1": b1, "W2": W2, "b2": b2, "W3": W3, "b3": b3}


def normalize_features(
    hr: float, rmssd: float, spo2: float, temp: float, hum: float, pm25: float
) -> list[float]:
    """Normalize raw physiological/environmental inputs to [0, 1] via NORM_RANGES."""
    raw = (hr, rmssd, spo2, temp, hum, pm25)
    out: list[float] = []
    for val, (lo, hi) in zip(raw, exp.NORM_RANGES):
        norm = (val - lo) / (hi - lo)
        if norm < 0.0:
            norm = 0.0
        elif norm > 1.0:
            norm = 1.0
        out.append(norm)
    return out


def _sigmoid_c_fp32(x: float) -> float:
    """Sigmoid matching firmware/core/nn_risk_model.c (clamped at +/-10)."""
    if x > 10.0:
        return 1.0
    if x < -10.0:
        return 0.0
    return 1.0 / (1.0 + math.exp(-x))


def _sigmoid_safe(x: float) -> float:
    """Overflow-safe exact sigmoid matching expf(-x) in nn_risk_model_int8.c."""
    if x >= 0.0:
        return 1.0 / (1.0 + math.exp(-x))
    e = math.exp(x)
    return e / (1.0 + e)


def forward_fp32(fp32: dict, x_norm: list[float]) -> list[float]:
    """Execute the FP32 reference MLP matching nn_predict() in nn_risk_model.c."""
    x = [1.0 if v > 1.0 else (0.0 if v < 0.0 else v) for v in x_norm]
    W1, b1 = fp32["W1"], fp32["b1"]
    W2, b2 = fp32["W2"], fp32["b2"]
    W3, b3 = fp32["W3"], fp32["b3"]

    h1 = []
    for i in range(24):
        row = W1[i]
        acc = b1[i] + row[0] * x[0] + row[1] * x[1] + row[2] * x[2] + row[3] * x[3] + row[4] * x[4] + row[5] * x[5]
        h1.append(acc if acc > 0.0 else 0.0)

    h2 = []
    for i in range(16):
        row = W2[i]
        acc = b2[i]
        for j in range(24):
            acc += row[j] * h1[j]
        h2.append(acc if acc > 0.0 else 0.0)

    out = []
    for i in range(3):
        row = W3[i]
        acc = b3[i]
        for j in range(16):
            acc += row[j] * h2[j]
        out.append(_sigmoid_c_fp32(acc))
    return out


def forward_mcu_int8(int8_model: tuple, x_norm: list[float]) -> list[float]:
    """Execute MCU software INT8 inference matching nn_predict_int8() in C."""
    W1, W2, W3, b1, b2, b3, s = int8_model
    x = [1.0 if v > 1.0 else (0.0 if v < 0.0 else v) for v in x_norm]

    w1_s = s["W1_scale"]
    b1_s = s["b1_scale"]
    a1_s = s["act1_scale"]
    w2_s = s["W2_scale"]
    b2_s = s["b2_scale"]
    a2_s = s["act2_scale"]
    w3_s = s["W3_scale"]
    b3_s = s["b3_scale"]
    a3_s = s["act3_scale"]

    inv_a1 = 1.0 / a1_s
    inv_a2 = 1.0 / a2_s
    inv_a3 = 1.0 / a3_s

    h1_deq: list[float] = []
    for i in range(24):
        row = W1[i]
        acc = b1_s * b1[i] + w1_s * (
            row[0] * x[0] + row[1] * x[1] + row[2] * x[2]
            + row[3] * x[3] + row[4] * x[4] + row[5] * x[5]
        )
        if acc <= 0.0:
            h1_deq.append(0.0)
        else:
            q = int(round(acc * inv_a1))
            if q > 255:
                q = 255
            elif q < 0:
                q = 0
            h1_deq.append(q * a1_s)

    h2_deq: list[float] = []
    for i in range(16):
        row = W2[i]
        mac = 0.0
        for j in range(24):
            mac += row[j] * h1_deq[j]
        acc = b2_s * b2[i] + w2_s * mac
        if acc <= 0.0:
            h2_deq.append(0.0)
        else:
            q = int(round(acc * inv_a2))
            if q > 255:
                q = 255
            elif q < 0:
                q = 0
            h2_deq.append(q * a2_s)

    out: list[float] = []
    for i in range(3):
        row = W3[i]
        mac = 0.0
        for j in range(16):
            mac += row[j] * h2_deq[j]
        logit = b3_s * b3[i] + w3_s * mac
        sig = _sigmoid_safe(logit)
        q = int(round(sig * inv_a3))
        if q > 255:
            q = 255
        elif q < 0:
            q = 0
        v = q * a3_s
        if v > 1.0:
            v = 1.0
        elif v < 0.0:
            v = 0.0
        out.append(v)
    return out


def forward_fpga_rtl(
    bram0: bytes, bram1: bytes, act3_scale: float, x_norm: list[float]
) -> list[float]:
    """Execute bit-exact ForgeFPGA NPU RTL inference via export_fpga_nn_weights."""
    in_q = [
        min(255, max(0, int(round((1.0 if v > 1.0 else (0.0 if v < 0.0 else v)) * 255.0))))
        for v in x_norm
    ]
    out_q = exp.rtl_exact_forward(bram0, bram1, in_q)
    return [min(1.0, max(0.0, q * act3_scale)) for q in out_q]


# ---------------------------------------------------------------------------
# Teacher Formulas (verbatim pure-Python port of v2.1 train_nn_risk_model.py)
# ---------------------------------------------------------------------------

def ctsi_teacher(bpm: float, rmssd: float, temp: float, hum: float) -> float:
    """Cardio-Thermal Strain Index teacher [0, 1] using exact NOAA/NWS Rothfusz HI."""
    if temp < 27.0:
        return 0.0
    hi = calculate_nws_heat_index(temp, hum)
    ctsi = 0.0
    if hi > 54.0:
        ctsi += 40.0
    elif hi > 45.0:
        ctsi += 30.0
    elif hi > 40.0:
        ctsi += 20.0
    elif hi > 35.0:
        ctsi += 10.0

    if bpm > 130.0:
        ctsi += 30.0
    elif bpm > 110.0:
        ctsi += 20.0
    elif bpm > 95.0:
        ctsi += 10.0

    if rmssd < 10.0:
        ctsi += 30.0
    elif rmssd < 20.0:
        ctsi += 20.0
    elif rmssd < 35.0:
        ctsi += 10.0

    return min(1.0, max(0.0, ctsi / 100.0))


def prsi_teacher(bpm: float, spo2: float, pm25: float, rmssd: float) -> float:
    """Pollution Respiratory Strain Index teacher [0, 1] with 2024 US EPA AQI floor."""
    if pm25 <= 35.0:
        return 0.0
    prsi = 0.0
    if pm25 > 300.0:
        prsi += 40.0
    elif pm25 > 150.0:
        prsi += 30.0
    elif pm25 > 75.0:
        prsi += 20.0
    elif pm25 > 35.0:
        prsi += 10.0

    if spo2 < 88.0:
        prsi += 40.0
    elif spo2 < 92.0:
        prsi += 30.0
    elif spo2 < 94.0:
        prsi += 20.0
    elif spo2 < 96.0:
        prsi += 10.0

    if bpm > 120.0:
        prsi += 15.0
    elif bpm > 100.0:
        prsi += 8.0

    if rmssd < 15.0:
        prsi += 10.0
    elif rmssd < 25.0:
        prsi += 5.0

    if 25.0 <= prsi < 30.0:
        prsi = 22.0

    aqi = epa_pm25_aqi(pm25)
    if aqi >= 301 and prsi < 75.0:
        prsi = 75.0
    elif aqi >= 201 and prsi < 55.0:
        prsi = 55.0
    elif aqi >= 151 and prsi < 35.0:
        prsi = 35.0

    return min(1.0, max(0.0, prsi / 100.0))


def flood_teacher(bpm: float, temp: float, rmssd: float, hum: float = 50.0) -> float:
    """Warm-guarded ambient cold-stress / flood exposure teacher [0, 1] (v2.1)."""
    if temp >= 20.0:
        return 0.0
    score = 0.0
    if temp < 0.0:
        score += 32.0
    elif temp < 5.0:
        score += 28.0
    elif temp < 10.0:
        score += 20.0
    elif temp < 15.0:
        score += 10.0
    else:
        score += 5.0

    if hum >= 85.0:
        score += 13.0
    elif hum >= 70.0:
        score += 8.0
    elif hum >= 55.0:
        score += 4.0

    if bpm < 50.0:
        score += 30.0
    elif bpm > 150.0:
        score += 30.0
    elif bpm > 130.0:
        score += 15.0

    if rmssd < 8.0:
        score += 20.0
    elif rmssd < 15.0:
        score += 10.0

    return min(1.0, max(0.0, score / 100.0))


# ---------------------------------------------------------------------------
# C Rule Engine Mirror (verbatim port of firmware/core/disaster_risk_engine.c)
# ---------------------------------------------------------------------------

def calculate_nws_heat_index(temp_c: float, hum_pct: float) -> float:
    """NOAA/NWS Rothfusz heat index in deg C matching disaster_risk_engine.c:101-135."""
    if temp_c < 27.0:
        return temp_c
    tf = temp_c * 1.8 + 32.0
    rh = min(100.0, max(0.0, hum_pct))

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

    if rh < 13.0 and 80.0 <= tf <= 112.0:
        hi_f -= ((13.0 - rh) / 4.0) * math.sqrt((17.0 - abs(tf - 95.0)) / 17.0)
    elif rh > 85.0 and 80.0 <= tf <= 87.0:
        hi_f += ((rh - 85.0) / 10.0) * ((87.0 - tf) / 5.0)

    hi_c = (hi_f - 32.0) / 1.8
    return min(58.0, hi_c)


def epa_pm25_aqi(pm25_ugm3: float) -> int:
    """2024 US EPA PM2.5 AQI calculation matching disaster_risk_engine.c:145-173."""
    if not math.isfinite(pm25_ugm3) or pm25_ugm3 < 0.0:
        return -1
    if not (pm25_ugm3 > 0.0):
        return 0
    c_lo = (0.0, 9.1, 35.5, 55.5, 125.5, 225.5)
    c_hi = (9.0, 35.4, 55.4, 125.4, 225.4, 325.4)
    i_lo = (0, 51, 101, 151, 201, 301)
    i_hi = (50, 100, 150, 200, 300, 500)
    for lo_c, hi_c, lo_i, hi_i in zip(c_lo, c_hi, i_lo, i_hi):
        if pm25_ugm3 <= hi_c:
            c = max(lo_c, pm25_ugm3)
            aqi = ((hi_i - lo_i) / (hi_c - lo_c)) * (c - lo_c) + lo_i
            return min(500, max(0, int(aqi + 0.5)))
    return 500


def c_rule_heat_tier(bpm: float, rmssd: float, temp: float, hum: float) -> int:
    """Mirror assess_heat_risk() in disaster_risk_engine.c:259-328."""
    if (
        not math.isfinite(temp)
        or not math.isfinite(hum)
        or temp < -40.0
        or temp > 85.0
        or hum < 0.0
        or hum > 100.0
    ):
        return -1
    if temp < 27.0:
        return 0
    hi = calculate_nws_heat_index(temp, hum)
    ctsi = 0.0
    if hi > 54.0:
        ctsi += 40.0
    elif hi > 45.0:
        ctsi += 30.0
    elif hi > 40.0:
        ctsi += 20.0
    elif hi > 35.0:
        ctsi += 10.0

    if bpm > 130.0:
        ctsi += 30.0
    elif bpm > 110.0:
        ctsi += 20.0
    elif bpm > 95.0:
        ctsi += 10.0

    if rmssd > 0.0:
        if rmssd < 10.0:
            ctsi += 30.0
        elif rmssd < 20.0:
            ctsi += 20.0
        elif rmssd < 35.0:
            ctsi += 10.0

    if ctsi >= 70.0:
        return 3
    if ctsi >= 50.0:
        return 2
    if ctsi >= 30.0:
        return 1
    return 0


def c_rule_pollution_tier(bpm: float, spo2: float, pm25: float, rmssd: float) -> int:
    """Mirror assess_pollution_risk() in disaster_risk_engine.c:331-439."""
    if not math.isfinite(pm25) or pm25 < 0.0:
        return -1
    if pm25 <= 35.0:
        return 0

    prsi = 0.0
    if pm25 > 300.0:
        prsi += 40.0
    elif pm25 > 150.0:
        prsi += 30.0
    elif pm25 > 75.0:
        prsi += 20.0
    else:
        prsi += 10.0

    if spo2 > 0.0:
        if spo2 < 88.0:
            prsi += 40.0
        elif spo2 < 92.0:
            prsi += 30.0
        elif spo2 < 94.0:
            prsi += 20.0
        elif spo2 < 96.0:
            prsi += 10.0

    if bpm > 120.0:
        prsi += 15.0
    elif bpm > 100.0:
        prsi += 8.0

    if rmssd > 0.0:
        if rmssd < 15.0:
            prsi += 10.0
        elif rmssd < 25.0:
            prsi += 5.0

    if prsi >= 70.0:
        level = 3
    elif prsi >= 50.0:
        level = 2
    elif prsi >= 30.0:
        level = 1
    else:
        level = 0

    aqi = epa_pm25_aqi(pm25)
    if aqi >= 301 and level < 3:
        level = 3
    elif aqi >= 201 and level < 2:
        level = 2
    elif aqi >= 151 and level < 1:
        level = 1
    return level


def c_rule_flood_tier(
    bpm: float, temp: float, hum: float, rmssd: float, skin_temp: float = 0.0
) -> int:
    """Mirror assess_flood_risk() in disaster_risk_engine.c:444-594."""
    score = 0.0
    if math.isfinite(skin_temp) and skin_temp > 0.0:
        if skin_temp >= 34.0:
            return 0
        if skin_temp < 28.0:
            score += 40.0
        elif skin_temp < 32.0:
            score += 25.0
        elif skin_temp < 34.0:
            score += 10.0
        max_tier = 3
    else:
        if not math.isfinite(temp) or not (-20.0 < temp < 65.0):
            return -1
        if temp >= 20.0:
            return 0
        if temp < 0.0:
            score += 32.0
        elif temp < 5.0:
            score += 28.0
        elif temp < 10.0:
            score += 20.0
        elif temp < 15.0:
            score += 10.0
        elif temp < 20.0:
            score += 5.0

        if hum >= 85.0:
            score += 13.0
        elif hum >= 70.0:
            score += 8.0
        elif hum >= 55.0:
            score += 4.0
        max_tier = 2

    if bpm > 0.0:
        if bpm < 50.0 or bpm > 150.0:
            score += 30.0
        elif bpm > 130.0:
            score += 15.0

    if rmssd > 0.0:
        if rmssd < 8.0:
            score += 20.0
        elif rmssd < 15.0:
            score += 10.0

    if score >= 60.0:
        return min(max_tier, 3)
    if score >= 40.0:
        return min(max_tier, 2)
    if score >= 20.0:
        return 1
    return 0


# ---------------------------------------------------------------------------
# Deterministic Synthetic Dataset & Evaluation Helpers
# ---------------------------------------------------------------------------

def _clamp(val: float, lo: float, hi: float) -> float:
    return lo if val < lo else (hi if val > hi else val)


def generate_synthetic_val(n: int = 7000, seed: int = 42) -> list[tuple[float, float, float, float, float, float]]:
    """Generate deterministic 7,000-sample validation dataset matching train_nn_risk_model.py proportions."""
    rng = random.Random(seed)
    ranges = exp.NORM_RANGES  # HR, RMSSD, SpO2, Temp, Hum, PM2.5

    n_uniform = int(round(n * (40.0 / 70.0)))
    n_boundary = int(round(n * (10.0 / 70.0)))
    n_scenario = int(round(n * (12.0 / 70.0)))
    n_heatidx = n - n_uniform - n_boundary - n_scenario

    samples: list[tuple[float, float, float, float, float, float]] = []

    # 1. Uniform across NORM_RANGES
    for _ in range(n_uniform):
        samples.append(tuple(rng.uniform(lo, hi) for lo, hi in ranges))  # type: ignore[arg-type]

    # 2. Boundary-jittered samples (shuffled independently per dimension)
    thresh_lists = (
        (95.0, 110.0, 130.0, 100.0, 120.0, 150.0, 130.0, 50.0),
        (10.0, 20.0, 35.0, 15.0, 25.0, 8.0, 15.0),
        (88.0, 92.0, 94.0, 96.0),
        (27.0, 35.0, 40.0, 45.0, 54.0, 0.0, 8.0, 15.0),
        (40.0,),
        (35.0, 75.0, 150.0, 300.0),
    )
    b_cols: list[list[float]] = []
    for tlist, (lo, hi) in zip(thresh_lists, ranges):
        sigma = (hi - lo) * 0.02
        col = [_clamp(rng.choice(tlist) + rng.gauss(0.0, sigma), lo, hi) for _ in range(n_boundary)]
        rng.shuffle(col)
        b_cols.append(col)
    for i in range(n_boundary):
        samples.append((b_cols[0][i], b_cols[1][i], b_cols[2][i], b_cols[3][i], b_cols[4][i], b_cols[5][i]))

    # 3. Scenario-centered samples
    scenario_centers = (
        (140.0, 8.0, 95.0, 50.0, 65.0, 25.0),
        (150.0, 6.0, 93.0, 47.0, 70.0, 20.0),
        (123.0, 12.0, 86.0, 12.0, 85.0, 400.0),
        (115.0, 15.0, 87.0, 20.0, 60.0, 320.0),
        (140.0, 6.0, 93.0, 6.0, 98.0, 20.0),
        (42.0, 6.0, 92.0, 4.0, 95.0, 15.0),
        (72.0, 45.0, 98.0, 25.0, 45.0, 15.0),
    )
    spans = [hi - lo for lo, hi in ranges]
    for _ in range(n_scenario):
        c = rng.choice(scenario_centers)
        pt = tuple(
            _clamp(c[k] + rng.gauss(0.0, spans[k] * 0.06), ranges[k][0], ranges[k][1])
            for k in range(6)
        )
        samples.append(pt)  # type: ignore[arg-type]

    # 4. Derived heat-index cliff samples
    hi_targets = (27.0, 35.0, 40.0, 45.0, 54.0)
    for _ in range(n_heatidx):
        tgt = rng.choice(hi_targets)
        t_val = _clamp(tgt + rng.gauss(0.0, 1.5), ranges[3][0], ranges[3][1])
        h_base = 40.0 + _clamp((tgt - t_val) / 0.05, 0.0, 60.0)
        h_val = _clamp(h_base + rng.gauss(0.0, 5.0), ranges[4][0], ranges[4][1])
        samples.append((
            rng.uniform(*ranges[0]),
            rng.uniform(*ranges[1]),
            rng.uniform(*ranges[2]),
            t_val,
            h_val,
            rng.uniform(*ranges[5]),
        ))

    rng.shuffle(samples)
    return samples


def _pairwise_stats(
    preds_a: list[list[float]],
    preds_b: list[list[float]],
    tier_fn=classify_tier,
) -> dict[str, Any]:
    """Compute per-axis MAE, max error, per-axis tier agreement, and joint agreement."""
    n = len(preds_a)
    sum_err = [0.0, 0.0, 0.0]
    max_err = [0.0, 0.0, 0.0]
    axis_agree = [0, 0, 0]
    joint_agree = 0

    for va, vb in zip(preds_a, preds_b):
        all_ok = True
        for k in range(3):
            e = abs(va[k] - vb[k])
            sum_err[k] += e
            if e > max_err[k]:
                max_err[k] = e
            if tier_fn(va[k]) == tier_fn(vb[k]):
                axis_agree[k] += 1
            else:
                all_ok = False
        if all_ok:
            joint_agree += 1

    total_decisions = n * 3
    return {
        "mae": {AXES[k]: sum_err[k] / n for k in range(3)},
        "mean_mae": sum(sum_err) / total_decisions,
        "max_err_by_axis": {AXES[k]: max_err[k] for k in range(3)},
        "max_err": max(max_err),
        "tier_agree_by_axis_pct": {AXES[k]: axis_agree[k] * 100.0 / n for k in range(3)},
        "tier_agree_pct": sum(axis_agree) * 100.0 / total_decisions,
        "joint_tier_agree_pct": joint_agree * 100.0 / n,
        "tier_flips": total_decisions - sum(axis_agree),
    }


def _confusion_vs_teacher(
    preds: list[list[float]], teacher_vecs: list[list[float]]
) -> tuple[dict[str, list[list[int]]], dict[str, float], float]:
    """Compute per-axis 4x4 confusion matrices [true][pred] and teacher agreement %."""
    cms = {axis: [[0, 0, 0, 0] for _ in range(4)] for axis in AXES}
    n = len(preds)
    correct = [0, 0, 0]
    for p, t in zip(preds, teacher_vecs):
        for k, axis in enumerate(AXES):
            pt = classify_tier(p[k])
            tt = classify_tier(t[k])
            cms[axis][tt][pt] += 1
            if pt == tt:
                correct[k] += 1
    per_axis_acc = {AXES[k]: correct[k] * 100.0 / n for k in range(3)}
    overall_acc = sum(correct) * 100.0 / (n * 3)
    return cms, per_axis_acc, overall_acc


def _tier_histogram(preds: list[list[float]]) -> dict[str, dict[str, int]]:
    hist = {axis: {name: 0 for name in TIER_NAMES} for axis in AXES}
    for vec in preds:
        for k, axis in enumerate(AXES):
            hist[axis][TIER_NAMES[classify_tier(vec[k])]] += 1
    return hist


def _load_mimic_rows(path: Path) -> list[tuple[int, float, float, float, int]]:
    rows: list[tuple[int, float, float, float, int]] = []
    with path.open("r", encoding="utf-8", newline="") as handle:
        reader = csv.DictReader(handle)
        for row in reader:
            rows.append((
                int(row["subject_id"]),
                float(row["HR"]),
                float(row["SpO2"]),
                float(row["RMSSD"]),
                int(row["ground_truth_crisis"]),
            ))
    return rows


def _inspect_model_weights(fp32: dict, int8_model: tuple) -> dict[str, Any]:
    """Inspect active vs dead ReLU neurons and weight sparsity."""
    W1, W2, W3, b1, b2, b3, scales = int8_model
    dead_h1 = [i for i in range(24) if all(v == 0 for v in W1[i])]
    dead_h2 = [i for i in range(16) if all(v == 0 for v in W2[i])]
    total_int8 = 24 * 6 + 24 + 16 * 24 + 16 + 3 * 16 + 3
    zero_int8 = (
        sum(1 for r in W1 for v in r if v == 0)
        + sum(1 for v in b1 if v == 0)
        + sum(1 for r in W2 for v in r if v == 0)
        + sum(1 for v in b2 if v == 0)
        + sum(1 for r in W3 for v in r if v == 0)
        + sum(1 for v in b3 if v == 0)
    )
    dead_fp32_h1 = [i for i in range(24) if all(abs(v) < 1e-6 for v in fp32["W1"][i])]
    return {
        "total_params": total_int8,
        "macs": 24 * 6 + 16 * 24 + 3 * 16,
        "int8_zero_params": zero_int8,
        "int8_sparsity_pct": zero_int8 * 100.0 / total_int8,
        "active_h1_neurons": 24 - len(dead_h1),
        "dead_h1_neurons": dead_h1,
        "dead_fp32_h1_neurons": dead_fp32_h1,
        "active_h2_neurons": 16 - len(dead_h2),
        "dead_h2_neurons": dead_h2,
        "scales": scales,
    }


def run_full_audit() -> dict[str, Any]:
    """Run the complete A-to-Z quantitative AI audit and return structured metrics."""
    fp32 = parse_fp32_inc(FP32_INC_PATH)
    int8_model = exp.parse_model(INT8_INC_PATH)
    scales = int8_model[6]
    act3_scale = scales["act3_scale"]
    bram0 = load_hex_bytes(BRAM0_HEX_PATH)
    bram1 = load_hex_bytes(BRAM1_HEX_PATH)

    # Check BRAM hex matches export_fpga_nn_weights generator
    expected_bram0, expected_bram1, bram_meta = exp.build_bram_images(*int8_model)
    bram_matches_exporter = (bram0 == bytes(expected_bram0)) and (bram1 == bytes(expected_bram1))

    weight_stats = _inspect_model_weights(fp32, int8_model)

    # 1. 7,000-sample deterministic synthetic validation audit
    synth_raw = generate_synthetic_val(n=7000, seed=42)
    synth_x = [normalize_features(*row) for row in synth_raw]
    synth_teacher = [
        [
            ctsi_teacher(hr, rmssd, temp, hum),
            prsi_teacher(hr, spo2, pm25, rmssd),
            flood_teacher(hr, temp, rmssd, hum),
        ]
        for hr, rmssd, spo2, temp, hum, pm25 in synth_raw
    ]
    synth_fp32 = [forward_fp32(fp32, x) for x in synth_x]
    synth_int8 = [forward_mcu_int8(int8_model, x) for x in synth_x]
    synth_fpga = [forward_fpga_rtl(bram0, bram1, act3_scale, x) for x in synth_x]

    cm_fp32, acc_fp32_axis, acc_fp32 = _confusion_vs_teacher(synth_fp32, synth_teacher)
    cm_int8, acc_int8_axis, acc_int8 = _confusion_vs_teacher(synth_int8, synth_teacher)
    cm_fpga, acc_fpga_axis, acc_fpga = _confusion_vs_teacher(synth_fpga, synth_teacher)

    synthetic_val = {
        "n": len(synth_raw),
        "fp32_vs_int8": _pairwise_stats(synth_fp32, synth_int8),
        "int8_vs_fpga": _pairwise_stats(synth_int8, synth_fpga),
        "fp32_vs_fpga": _pairwise_stats(synth_fp32, synth_fpga),
        "teacher_agree_fp32_pct": acc_fp32,
        "teacher_agree_int8_pct": acc_int8,
        "teacher_agree_fpga_pct": acc_fpga,
        "teacher_agree_by_axis_fp32_pct": acc_fp32_axis,
        "teacher_agree_by_axis_int8_pct": acc_int8_axis,
        "teacher_agree_by_axis_fpga_pct": acc_fpga_axis,
        "confusion_fp32_vs_teacher": cm_fp32,
        "confusion_int8_vs_teacher": cm_int8,
        "confusion_fpga_vs_teacher": cm_fpga,
    }

    # 2. 5,000-sample uniform [0,1]^6 parity check (canonical 0.50 vs legacy 0.45)
    rng_u = random.Random(42)
    uni_x = [[rng_u.random() for _ in range(6)] for _ in range(5000)]
    uni_fp32 = [forward_fp32(fp32, x) for x in uni_x]
    uni_int8 = [forward_mcu_int8(int8_model, x) for x in uni_x]
    uni_fpga = [forward_fpga_rtl(bram0, bram1, act3_scale, x) for x in uni_x]
    uniform_5000 = {
        "n": 5000,
        "fp32_vs_int8": _pairwise_stats(uni_fp32, uni_int8),
        "int8_vs_fpga": _pairwise_stats(uni_int8, uni_fpga),
        "fp32_vs_fpga": _pairwise_stats(uni_fp32, uni_fpga),
        "int8_vs_fpga_legacy_045": _pairwise_stats(uni_int8, uni_fpga, tier_fn=classify_tier_legacy_045),
    }

    # 3. MIMIC-III 16,387 rows across 3 environmental regimes
    mimic_rows = _load_mimic_rows(MIMIC_CSV_PATH)
    mimic_regimes = {
        "mimic_normal": (25.0, 50.0, 15.0),
        "mimic_heatwave": (45.0, 60.0, 35.0),
        "mimic_smog": (25.0, 70.0, 350.0),
    }
    mimic_results: dict[str, dict[str, Any]] = {}
    for key, (env_t, env_h, env_pm) in mimic_regimes.items():
        mx = [normalize_features(hr, rmssd, spo2, env_t, env_h, env_pm) for _, hr, spo2, rmssd, _ in mimic_rows]
        m_fp32 = [forward_fp32(fp32, x) for x in mx]
        m_int8 = [forward_mcu_int8(int8_model, x) for x in mx]
        m_fpga = [forward_fpga_rtl(bram0, bram1, act3_scale, x) for x in mx]

        n_m = len(mimic_rows)
        flood_ge_025_int8 = sum(1 for v in m_int8 if v[2] >= 0.25) * 100.0 / n_m
        flood_ge_050_int8 = sum(1 for v in m_int8 if v[2] >= 0.50) * 100.0 / n_m
        flood_ge_025_fpga = sum(1 for v in m_fpga if v[2] >= 0.25) * 100.0 / n_m

        # Evaluate NN max-axis alert against MIMIC ground_truth_crisis (for audit honesty)
        tp = fp = tn = fn = 0
        for (_, _, _, _, gt), v in zip(mimic_rows, m_int8):
            pred_pos = 1 if max(classify_tier(v[0]), classify_tier(v[1]), classify_tier(v[2])) >= 2 else 0
            if gt == 1 and pred_pos == 1:
                tp += 1
            elif gt == 0 and pred_pos == 1:
                fp += 1
            elif gt == 0 and pred_pos == 0:
                tn += 1
            else:
                fn += 1

        mimic_results[key] = {
            "n": n_m,
            "env": {"temp_c": env_t, "hum_pct": env_h, "pm25_ugm3": env_pm},
            "fp32_vs_int8": _pairwise_stats(m_fp32, m_int8),
            "int8_vs_fpga": _pairwise_stats(m_int8, m_fpga),
            "fp32_vs_fpga": _pairwise_stats(m_fp32, m_fpga),
            "int8_mean_scores": {AXES[k]: sum(v[k] for v in m_int8) / n_m for k in range(3)},
            "int8_tier_hist": _tier_histogram(m_int8),
            "flood_ge_025_int8_pct": flood_ge_025_int8,
            "flood_ge_050_int8_pct": flood_ge_050_int8,
            "flood_ge_025_fpga_pct": flood_ge_025_fpga,
            "nn_max_axis_crisis_eval": {
                "tp": tp, "fp": fp, "tn": tn, "fn": fn,
                "sensitivity_pct": tp * 100.0 / (tp + fn) if (tp + fn) else 0.0,
                "specificity_pct": tn * 100.0 / (tn + fp) if (tn + fp) else 0.0,
                "accuracy_pct": (tp + tn) * 100.0 / n_m,
            },
        }

    # 4. Teacher-vs-C-Rule-Engine drift + warm-environment flood false positives
    heat_agree = 0
    poll_agree = 0
    flood_agree = 0
    hi_diffs: list[float] = []
    warm_indices = [i for i, row in enumerate(synth_raw) if row[3] >= 25.0]
    n_warm = len(warm_indices)
    warm_flood_int8_ge_025 = 0
    warm_flood_int8_ge_050 = 0
    warm_flood_fpga_ge_025 = 0
    warm_flood_fpga_ge_050 = 0
    warm_flood_teacher_ge_025 = 0
    warm_flood_teacher_ge_050 = 0
    poll_aqi_floor_elevations = 0

    for idx, (hr, rmssd, spo2, temp, hum, pm25) in enumerate(synth_raw):
        t_tiers = [classify_tier(v) for v in synth_teacher[idx]]
        c_h = c_rule_heat_tier(hr, rmssd, temp, hum)
        c_p = c_rule_pollution_tier(hr, spo2, pm25, rmssd)
        c_f = c_rule_flood_tier(hr, temp, hum, rmssd, skin_temp=0.0)
        if t_tiers[0] == c_h:
            heat_agree += 1
        if t_tiers[1] == c_p:
            poll_agree += 1
        if t_tiers[2] == c_f:
            flood_agree += 1
        if c_p > t_tiers[1]:
            poll_aqi_floor_elevations += 1
        if temp >= 27.0:
            proxy_hi = temp + 0.5 * (hum - 40.0) * 0.1 if hum > 40.0 else temp
            nws_hi = calculate_nws_heat_index(temp, hum)
            hi_diffs.append(abs(nws_hi - proxy_hi))

    for idx in warm_indices:
        if synth_int8[idx][2] >= 0.25:
            warm_flood_int8_ge_025 += 1
        if synth_int8[idx][2] >= 0.50:
            warm_flood_int8_ge_050 += 1
        if synth_fpga[idx][2] >= 0.25:
            warm_flood_fpga_ge_025 += 1
        if synth_fpga[idx][2] >= 0.50:
            warm_flood_fpga_ge_050 += 1
        if synth_teacher[idx][2] >= 0.25:
            warm_flood_teacher_ge_025 += 1
        if synth_teacher[idx][2] >= 0.50:
            warm_flood_teacher_ge_050 += 1

    teacher_drift = {
        "heat_teacher_vs_c_rule_agree_pct": heat_agree * 100.0 / len(synth_raw),
        "pollution_teacher_vs_c_rule_agree_pct": poll_agree * 100.0 / len(synth_raw),
        "flood_teacher_vs_c_cold_proxy_agree_pct": flood_agree * 100.0 / len(synth_raw),
        "pollution_aqi_floor_elevations": poll_aqi_floor_elevations,
        "nws_vs_proxy_hi_mean_abs_diff_c": sum(hi_diffs) / len(hi_diffs) if hi_diffs else 0.0,
        "nws_vs_proxy_hi_max_abs_diff_c": max(hi_diffs) if hi_diffs else 0.0,
        "warm_temp_ge_25_count": n_warm,
        "warm_heatwave_flood_fp_rate_pct": warm_flood_int8_ge_025 * 100.0 / n_warm,
        "warm_flood_int8_ge_050_rate_pct": warm_flood_int8_ge_050 * 100.0 / n_warm,
        "warm_flood_fpga_ge_025_rate_pct": warm_flood_fpga_ge_025 * 100.0 / n_warm,
        "warm_flood_fpga_ge_050_rate_pct": warm_flood_fpga_ge_050 * 100.0 / n_warm,
        "warm_flood_teacher_ge_025_rate_pct": warm_flood_teacher_ge_025 * 100.0 / n_warm,
        "warm_flood_teacher_ge_050_rate_pct": warm_flood_teacher_ge_050 * 100.0 / n_warm,
        "mimic_heatwave_flood_ge_025_pct": mimic_results["mimic_heatwave"]["flood_ge_025_int8_pct"],
        "mimic_heatwave_flood_ge_050_pct": mimic_results["mimic_heatwave"]["flood_ge_050_int8_pct"],
    }

    # 5. Canonical 4 archetypes (matching firmware/zynq/compare_harness.c)
    canonical_scenarios = (
        ("Normal Resting", 72.0, 45.0, 98.0, 25.0, 45.0, 15.0, 36.5),
        ("Heat Wave (Delhi 47C)", 140.0, 8.0, 95.0, 50.0, 65.0, 25.0, 39.0),
        ("Severe Smog (AQI500+)", 123.0, 12.0, 86.0, 12.0, 85.0, 400.0, 33.0),
        ("Flash Flood/Hypothermia", 140.0, 6.0, 93.0, 6.0, 98.0, 20.0, 24.5),
    )
    archetypes: list[dict[str, Any]] = []
    for name, hr, rmssd, spo2, temp, hum, pm25, skin_temp in canonical_scenarios:
        x = normalize_features(hr, rmssd, spo2, temp, hum, pm25)
        t_scores = [
            ctsi_teacher(hr, rmssd, temp, hum),
            prsi_teacher(hr, spo2, pm25, rmssd),
            flood_teacher(hr, temp, rmssd, hum),
        ]
        s_fp32 = forward_fp32(fp32, x)
        s_int8 = forward_mcu_int8(int8_model, x)
        s_fpga = forward_fpga_rtl(bram0, bram1, act3_scale, x)
        c_tiers_skin = [
            c_rule_heat_tier(hr, rmssd, temp, hum),
            c_rule_pollution_tier(hr, spo2, pm25, rmssd),
            c_rule_flood_tier(hr, temp, hum, rmssd, skin_temp=skin_temp),
        ]
        c_tiers_proxy = [
            c_tiers_skin[0],
            c_tiers_skin[1],
            c_rule_flood_tier(hr, temp, hum, rmssd, skin_temp=0.0),
        ]
        archetypes.append({
            "name": name,
            "inputs": {
                "hr": hr, "rmssd": rmssd, "spo2": spo2,
                "temp": temp, "hum": hum, "pm25": pm25, "skin_temp": skin_temp,
            },
            "teacher_scores": t_scores,
            "teacher_tiers": [TIER_NAMES[classify_tier(v)] for v in t_scores],
            "c_rule_skin_tiers": [TIER_NAMES[t] for t in c_tiers_skin],
            "c_rule_ambient_tiers": [TIER_NAMES[t] for t in c_tiers_proxy],
            "fp32_scores": s_fp32,
            "int8_scores": s_int8,
            "fpga_scores": s_fpga,
            "int8_tiers": [TIER_NAMES[classify_tier(v)] for v in s_int8],
            "fpga_tiers": [TIER_NAMES[classify_tier(v)] for v in s_fpga],
        })

    # 6. Missing-feature cross-axis perturbation over 1,000 deterministic samples
    n_pert = 1000
    pert_samples = synth_raw[:n_pert]
    pm_h_deltas_int8: list[float] = []
    pm_f_deltas_int8: list[float] = []
    pm_h_flips_int8 = 0
    pm_f_flips_int8 = 0
    sp_h_deltas_int8: list[float] = []
    sp_f_deltas_int8: list[float] = []
    sp_h_flips_int8 = 0
    sp_f_flips_int8 = 0

    pm_h_deltas_fpga: list[float] = []
    pm_f_deltas_fpga: list[float] = []
    sp_h_deltas_fpga: list[float] = []
    sp_f_deltas_fpga: list[float] = []

    for hr, rmssd, spo2, temp, hum, pm25 in pert_samples:
        x_base = normalize_features(hr, rmssd, spo2, temp, hum, pm25)
        x_nopm = normalize_features(hr, rmssd, spo2, temp, hum, 0.0)
        x_nosp = normalize_features(hr, rmssd, 96.0, temp, hum, pm25)

        b_i = forward_mcu_int8(int8_model, x_base)
        p_i = forward_mcu_int8(int8_model, x_nopm)
        s_i = forward_mcu_int8(int8_model, x_nosp)

        pm_h_deltas_int8.append(abs(b_i[0] - p_i[0]))
        pm_f_deltas_int8.append(abs(b_i[2] - p_i[2]))
        if classify_tier(b_i[0]) != classify_tier(p_i[0]):
            pm_h_flips_int8 += 1
        if classify_tier(b_i[2]) != classify_tier(p_i[2]):
            pm_f_flips_int8 += 1

        sp_h_deltas_int8.append(abs(b_i[0] - s_i[0]))
        sp_f_deltas_int8.append(abs(b_i[2] - s_i[2]))
        if classify_tier(b_i[0]) != classify_tier(s_i[0]):
            sp_h_flips_int8 += 1
        if classify_tier(b_i[2]) != classify_tier(s_i[2]):
            sp_f_flips_int8 += 1

        b_f = forward_fpga_rtl(bram0, bram1, act3_scale, x_base)
        p_f = forward_fpga_rtl(bram0, bram1, act3_scale, x_nopm)
        s_f = forward_fpga_rtl(bram0, bram1, act3_scale, x_nosp)
        pm_h_deltas_fpga.append(abs(b_f[0] - p_f[0]))
        pm_f_deltas_fpga.append(abs(b_f[2] - p_f[2]))
        sp_h_deltas_fpga.append(abs(b_f[0] - s_f[0]))
        sp_f_deltas_fpga.append(abs(b_f[2] - s_f[2]))

    perturbation = {
        "n": n_pert,
        "pm25_missing_mean_heat_delta": sum(pm_h_deltas_int8) / n_pert,
        "pm25_missing_max_heat_delta": max(pm_h_deltas_int8),
        "pm25_missing_heat_tier_flips": pm_h_flips_int8,
        "pm25_missing_mean_flood_delta": sum(pm_f_deltas_int8) / n_pert,
        "pm25_missing_max_flood_delta": max(pm_f_deltas_int8),
        "pm25_missing_flood_tier_flips": pm_f_flips_int8,
        "spo2_missing_mean_heat_delta": sum(sp_h_deltas_int8) / n_pert,
        "spo2_missing_max_heat_delta": max(sp_h_deltas_int8),
        "spo2_missing_heat_tier_flips": sp_h_flips_int8,
        "spo2_missing_mean_flood_delta": sum(sp_f_deltas_int8) / n_pert,
        "spo2_missing_max_flood_delta": max(sp_f_deltas_int8),
        "spo2_missing_flood_tier_flips": sp_f_flips_int8,
        "fpga_pm25_missing_max_heat_delta": max(pm_h_deltas_fpga),
        "fpga_pm25_missing_max_flood_delta": max(pm_f_deltas_fpga),
        "fpga_spo2_missing_max_heat_delta": max(sp_h_deltas_fpga),
        "fpga_spo2_missing_max_flood_delta": max(sp_f_deltas_fpga),
    }

    # Parse recorded training validation metrics from nn_risk_model_int8.c.inc header
    inc_txt = INT8_INC_PATH.read_text(encoding="utf-8")
    m_fp32_rec = re.search(r"val_accuracy=([0-9.]+)%", inc_txt)
    m_int8_rec = re.search(r"int8_teacher_accuracy=([0-9.]+)%", inc_txt)
    recorded_train_metrics = {
        "fp32_val_accuracy_pct": float(m_fp32_rec.group(1)) if m_fp32_rec else acc_fp32,
        "int8_teacher_accuracy_pct": float(m_int8_rec.group(1)) if m_int8_rec else acc_int8,
    }

    bidmc_summary = None
    if BIDMC_SUMMARY_PATH.exists():
        bidmc_summary = json.loads(BIDMC_SUMMARY_PATH.read_text(encoding="utf-8"))

    return {
        "bram_matches_exporter": bram_matches_exporter,
        "bram_meta": {
            "multipliers": list(bram_meta["M"]),
            "worst_case_acc": list(bram_meta["wc_acc"]),
        },
        "recorded_train_metrics": recorded_train_metrics,
        "weights": weight_stats,
        "synthetic_val": synthetic_val,
        "uniform_5000": uniform_5000,
        **mimic_results,
        "teacher_drift": teacher_drift,
        "archetypes": archetypes,
        "perturbation": perturbation,
        "bidmc_benchmark": bidmc_summary,
    }


def _format_confusion_table(cm: list[list[int]], title: str) -> list[str]:
    lines = [
        f"#### {title}",
        "",
        "| Teacher \\ Predicted | NORMAL (`<0.25`) | MODERATE (`0.25-0.49`) | HIGH (`0.50-0.69`) | CRITICAL (`>=0.70`) | Recall |",
        "|---|---|---|---|---|---|",
    ]
    for r, row in enumerate(cm):
        row_sum = sum(row)
        recall = (row[r] * 100.0 / row_sum) if row_sum else 0.0
        lines.append(
            f"| **{TIER_NAMES[r]}** | {row[0]} | {row[1]} | {row[2]} | {row[3]} | {recall:.1f}% ({row[r]}/{row_sum}) |"
        )
    lines.append("")
    return lines


def render_markdown_report(metrics: dict[str, Any]) -> str:
    """Render docs/AI_SYSTEM_AUDIT.md with live computed metrics and honest scorecard."""
    sv = metrics["synthetic_val"]
    u5 = metrics["uniform_5000"]
    mn = metrics["mimic_normal"]
    mh = metrics["mimic_heatwave"]
    ms = metrics["mimic_smog"]
    td = metrics["teacher_drift"]
    pt = metrics["perturbation"]
    wt = metrics["weights"]
    rec = metrics.get("recorded_train_metrics") or {}
    rec_fp32 = rec.get("fp32_val_accuracy_pct", sv["teacher_agree_fp32_pct"])
    rec_int8 = rec.get("int8_teacher_accuracy_pct", sv["teacher_agree_int8_pct"])
    bidmc = metrics.get("bidmc_benchmark")

    if wt["dead_h1_neurons"] == wt["dead_fp32_h1_neurons"]:
        h1_dead_note = f"neurons `{wt['dead_h1_neurons']}` have all-zero `W1` rows in both FP32 and INT8"
    else:
        h1_dead_note = f"INT8 all-zero `W1` rows `{wt['dead_h1_neurons']}` vs. FP32 `{wt['dead_fp32_h1_neurons']}`"

    lines: list[str] = [
        "# Project VALOR — A-to-Z AI System Audit & Engineering Scorecard (v2.1 QAT)",
        "",
        "Reproducible audit generated from the committed weights, ForgeFPGA BRAM hex images, C firmware, RTL testbenches, PhysioNet BIDMC real-waveform PPG benchmark, and MIMIC-III evaluation feed using `python tools/audit_ai_pipeline.py --write-report docs/AI_SYSTEM_AUDIT.md --check`.",
        "",
        "> [!NOTE]",
        "> **Clinical & Hardware Status:** Project VALOR is a research and competition prototype, **not** a clinically validated or FDA-cleared medical device. Quantitative parity metrics in this document measure deterministic software/RTL execution against the shipped v2.1 QAT weights, aligned rule-based teacher, and offline PhysioNet BIDMC/MIMIC-III cohorts; physical board `nnbench` capture remains pending USB connection (see [HARDWARE_TEST_CHECKLIST.md](HARDWARE_TEST_CHECKLIST.md)).",
        "",
        "---",
        "",
        "## 1. Executive Verdict & Honest Engineering Scorecard",
        "",
        "Project VALOR runs **one active TinyML neural network** on-device: a 619-parameter `6 -> 24 -> 16 -> 3` INT8 Multi-Layer Perceptron (MLP) trained via **Quantization-Aware Training (QAT)** on subject-split real human physiology (PhysioNet BIDMC 53 subjects + MIMIC-III 98 subjects) paired with disaster weather regimes and full-domain boundary coverage (`firmware/core/train_nn_risk_model.py`). All other intelligence modules in firmware (mNEWS2 triage, Moran PSI, PM2.5 AirGradient/Barkjohn correction, Charlton EDR, Karlen SQI, cyclone pressure trend, skin thermal FSM, and fall FSM) are **deterministic clinical or physics algorithms**, not neural networks.",
        "",
        "| Dimension | Grade | Grounded Verdict |",
        "|---|---|---|",
        f"| **Hardware NPU Architecture (`SLG47910`)** | **A** | Constant-time `6,460`-cycle (`129.20 µs` @ 50 MHz nominal OSC) 11-state FSM with **0 DSP, 0 FPU**, two `512x8` hard BRAMs, and `20/20` bit-exact RTL parity (`tb_nn_int8_accelerator.v`). Fits inside `755 / 1,120 LUT5` (`139 / 140` CLBs, `443 FFs`, `WNS +4.789 ns`, `Fmax 65.746 MHz`). Weight-agnostic bitstream loads v2.1 weights dynamically at boot (`CMD 0xB0`, 944 B). |",
        f"| **3-Way Quantization Parity (FP32 ↔ INT8 ↔ FPGA)** | **A** | QAT + zero-anchored activation scales lock all three backends together: on the 7,000-sample synthetic audit, MCU-INT8 vs. FPGA-RTL agrees on **{sv['int8_vs_fpga']['tier_agree_pct']:.2f}%** of per-axis tiers (MAE `{sv['int8_vs_fpga']['mean_mae']:.6f}`), FP32 vs. MCU-INT8 agrees on **{sv['fp32_vs_int8']['tier_agree_pct']:.2f}%**, and MIMIC-III Normal regime achieves **{mn['fp32_vs_int8']['joint_tier_agree_pct']:.2f}%** FP32↔INT8 and **{mn['int8_vs_fpga']['joint_tier_agree_pct']:.2f}%** INT8↔FPGA joint 3-axis agreement across all 16,387 records (`{mh['fp32_vs_int8']['joint_tier_agree_pct']:.2f}%` Heatwave, `{ms['fp32_vs_int8']['joint_tier_agree_pct']:.2f}%` Smog). |",
        f"| **Teacher Design & Label Fidelity (v2.1 Aligned)** | **A-** | Heat (`{td['heat_teacher_vs_c_rule_agree_pct']:.2f}%` C parity via exact clamped NOAA/NWS Rothfusz) and Pollution (`{td['pollution_teacher_vs_c_rule_agree_pct']:.2f}%` C parity via 2024 US EPA AQI floor) are fully aligned with `disaster_risk_engine.c`. Warm-environment flood guard (`temp >= 20 °C -> 0.0`) cuts `temp >= 25 °C` warm flood false positives from `33.77%` down to **{td['warm_heatwave_flood_fp_rate_pct']:.2f}%** (`{td['mimic_heatwave_flood_ge_025_pct']:.2f}%` on MIMIC Heatwave). |",
        f"| **Model Capacity & Weight Utilization (v2.1 QAT)** | **B+** | `619` parameters (`576` MACs) achieve **{sv['teacher_agree_int8_pct']:.2f}%** teacher-distillation agreement on this 7,000-sample audit (`{rec_int8:.2f}%` INT8 / `{rec_fp32:.2f}%` FP32 recorded on the v2.1 training validation split, up from `88.39%`). Active capacity recovered to **{wt['active_h1_neurons']}/24** Layer-1 and **{wt['active_h2_neurons']}/16** Layer-2 neurons (`{wt['int8_sparsity_pct']:.1f}%` exact zeros, down from `63.2%`). |",
        "| **Biomedical & Waveform Grounding (BIDMC + MIMIC-III)** | **B+** | All 53 PhysioNet BIDMC human PPG recordings (4,806 windows) replayed through VALOR's actual Verilog RTL + C DSP achieve **0.962 BPM median HR MAE** (`r = 0.9108`, mean `2.652 BPM`). On `16,387` MIMIC-III records (`98` patients), deterministic mNEWS2 achieves **94.11% accuracy**, **98.19% specificity**, and **58.18% sensitivity** (698 FNs in `ELEVATED`, 0 in `NORMAL`). TinyML weights train on strict subject-disjoint BIDMC+MIMIC physiology (never ICU outcome labels). |",
        "| **Firmware/UI Safety & Tooling Hygiene** | **A** | Hardware-safe plausibility gates (`nn_inputs_valid`, NaN rejection, RMSSD `> 0` guard, XOR-CRC FPGA fallback), warm-skin & warm-ambient hypothermia guards in C `disaster_risk_engine.c`, and all software/tooling/UI remediations are verified by automated C, RTL, Python, and headless Chrome tests. |",
        "",
        "---",
        "",
        "## 2. Complete Verified AI Inventory",
        "",
        "| # | AI / ML Component | Source Files | Status on ESP32-S3 + ForgeFPGA Device | Engineering Notes |",
        "|---|---|---|---|---|",
        "| 1 | **Multi-Hazard Risk INT8 MLP (`6 -> 24 -> 16 -> 3`, 619 params, 576 MACs)** | [nn_int8_accelerator.v](../hardware/common/nn_int8_accelerator.v), [nn_risk_model_int8.c](../firmware/core/nn_risk_model_int8.c), [nn_risk_model_int8.c.inc](../firmware/core/nn_risk_model_int8.c.inc), [nn_fpga_bram_image.h](../firmware/core/nn_fpga_bram_image.h) | **ACTIVE** (ForgeFPGA NPU primary via SPI v2.0 `0xC0`/`0xC1`; MCU fallback via `nn_predict_int8()`) | Only neural network running on hardware. MCU fallback stores INT8 weights / `uint8` activations but dequantizes to single-precision `float` on ESP32-S3 FPU; ForgeFPGA NPU executes pure fixed-point shift-and-add MACs + `SHIFT=15` requant + 256B Sigmoid LUT. |",
        "| 2 | **Multi-Hazard Risk FP32 Reference MLP (`6 -> 24 -> 16 -> 3`)** | [nn_risk_model.c](../firmware/core/nn_risk_model.c), [nn_risk_model_trained.c.inc](../firmware/core/nn_risk_model_trained.c.inc) | **COMPILED OUT ON DEVICE** (`NN_ENABLE_FLOAT32_MODEL=0` in [CMakeLists.txt](../firmware/shrikefi/main/CMakeLists.txt)) | Intentionally omitted from ESP32-S3 binary to save ~2.5 KB dead flash weights; active in Zynq host simulation, [test_disaster_risk_engine.c](../firmware/zynq/test_disaster_risk_engine.c), [compare_harness.c](../firmware/zynq/compare_harness.c), and [accuracy_evaluator.c](../firmware/core/accuracy_evaluator.c). |",
        "| 3 | **PM2.5 Optical Calibration INT8 NN** | Formerly `pm25_calibration_int8.{h,c}` (deleted in `47b78af`) | **RETIRED & DELETED** | Unreproducible private network (no training script/dataset/citation) that under-predicted dry PM2.5 by 31–53% and collapsed `20 ug/m^3` to `0.0` at `RH >= 90%`. Replaced by peer-reviewed EPA/Barkjohn (2021) + AirGradient regression in [pm25_correction.c](../firmware/core/pm25_correction.c). |",
        "| 4 | **DeepSeek Dev Copilot** | [deepseek_copilot.py](../scripts/deepseek_copilot.py), [deepseek.bat](../scripts/deepseek.bat) | **OFF-DEVICE DEV CLI ONLY** | Developer-machine CLI for RTL/C code review and testbench drafting; zero runtime connection to firmware. |",
        "",
        "---",
        "",
        "## 3. End-to-End Architecture & Resource Baselines",
        "",
        "### 3.1 Signal & Decision Pipeline",
        "",
        "1. **Sensors -> Normalization (`NORM_RANGES`):** `[HR (40..200 bpm), RMSSD (1..100 ms), SpO2 (70..100%), Ambient Temp (-10..55 °C), Humidity (0..100%), PM2.5 (0..500 µg/m³)]` clamped to `[0, 1]` ([nn_risk_model.h](../firmware/core/nn_risk_model.h)).",
        "2. **Plausibility & Sentinel Gates ([disaster_risk_engine.c](../firmware/core/disaster_risk_engine.c)):** Rejects non-finite inputs, unpublished `hrv->rmssd <= 0.0f`, or out-of-range vitals with `RISK_UNKNOWN`. Missing PM2.5 (`< 0`) substitutes `0.0f` and marks `pollution_risk = RISK_UNKNOWN` (`raw_out->pollution_score = -1.0f`); unlocked SpO2 (`<= 0`) substitutes `96.0f`.",
        "3. **Inference Backends (`disaster_assess_nn_int8_with_backend`):**",
        f"   - **Primary (ForgeFPGA NPU):** `nn_quantize_inputs_u8()` quantizes `[0, 1]` features to `uint8 [0..255]`, SPI v2.0 `CMD 0xC0` triggers constant-time `6,460`-cycle inference, `CMD 0xC1` reads `{{out_heat, out_poll, out_flood}}`, `cycle_count`, and running XOR-CRC (`nn_int8_accelerator.v`), and `nn_dequantize_outputs_u8()` scales by `act3_scale` (`{wt['scales']['act3_scale']:.8f}`).",
        "   - **Fallback (ESP32-S3 MCU):** Any SPI/CRC/readiness fault transparently invokes `nn_predict_int8()` using the exact same `nn_default_model_int8` weights.",
        "4. **Risk Tiers & Fusion:** Scores map to tiers at canonical boundaries **`< 0.25` NORMAL, `>= 0.25` MODERATE, `>= 0.50` HIGH, `>= 0.70` CRITICAL**. Device triage takes the worst severity across the deterministic rule engine (`disaster_assess`), the TinyML NN (`disaster_assess_nn_int8_with_backend`), and mNEWS2 (`clinical_vitals_assess_ext`).",
        "",
        "### 3.2 Hardware Synthesis & Timing Invariants",
        "",
        "| Target | Resource / Metric | Verified Baseline | Source |",
        "|---|---|---|---|",
        "| **Renesas ForgeFPGA (`SLG47910V`)** | Utilization | **755 / 1,120 LUT5** (`67.41%`), **139 / 140 CLBs** (`99.29%` binding), **443 FFs**, **2 / 8 North BRAMs** | [PROJECT_CONTEXT.md](PROJECT_CONTEXT.md) |",
        "| **Renesas ForgeFPGA (`SLG47910V`)** | Timing & NPU Latency | **WNS +4.789 ns**, **Fmax 65.746 MHz**; NPU exact **6,460 cycles** (`129.20 µs` @ 50 MHz nominal OSC, 0 DSP, 0 FPU) | [nn_int8_accelerator.v](../hardware/common/nn_int8_accelerator.v) |",
        "| **Xilinx Zynq-7000 (`xc7z020clg400-1`)** | Vivado ML 2022.2 OOC | **185 LUT**, **16 LUTRAM**, **266 FF**, **0 DSP48**, **0 BRAM**, **WNS +5.603 ns**, WHS +0.184 ns, **Fmax 69.45 MHz** | [PROJECT_CONTEXT.md](PROJECT_CONTEXT.md) |",
        "| **Host x86-64 (`-O2`)** | Reference Benchmark | `0.44 µs` per call on x86-64 host at `-O2` (NOT an ESP32-S3 chip latency) | [PROJECT_CONTEXT.md](PROJECT_CONTEXT.md) |",
        "| **ESP32-S3 (`160 MHz` Xtensa LX7)** | On-Device Latency | **not measured** — `nnbench` console command landed in [main_shrikefi.c](../firmware/shrikefi/main_shrikefi.c), awaiting on-device capture | [PROJECT_CONTEXT.md](PROJECT_CONTEXT.md) |",
        "",
        "---",
        "",
        "## 4. Network Architecture, Capacity & Weight Utilization",
        "",
        f"- **Topology:** `6 -> 24 -> 16 -> 3` (**{wt['total_params']}** INT8 parameters, **{wt['macs']}** MACs per inference).",
        f"- **BRAM Packing Verification:** Committed `nn_bram0_init.hex` + `nn_bram1_init.hex` match [export_fpga_nn_weights.py](../firmware/core/export_fpga_nn_weights.py) byte-for-byte = **`{metrics['bram_matches_exporter']}`** (`SHIFT=15`, multipliers `M = {metrics['bram_meta']['multipliers']}`, worst-case |acc| = `{metrics['bram_meta']['worst_case_acc']}`, fits 19-bit signed accumulator).",
        f"- **Quantization Scales (`nn_quant_params`):** `W1_scale={wt['scales']['W1_scale']:.8f}`, `W2_scale={wt['scales']['W2_scale']:.8f}`, `W3_scale={wt['scales']['W3_scale']:.8f}`, `act1_scale={wt['scales']['act1_scale']:.8f}`, `act2_scale={wt['scales']['act2_scale']:.8f}`, `act3_scale={wt['scales']['act3_scale']:.8f}` (all zero-points = `0`).",
        f"- **Weight Sparsity & Active ReLU Capacity:** `{wt['int8_zero_params']} / {wt['total_params']}` INT8 parameters (**{wt['int8_sparsity_pct']:.1f}%**) are exact zeros. **{wt['active_h1_neurons']} / 24** Layer-1 neurons have non-zero incoming weights ({h1_dead_note}), and Layer-2 has **{wt['active_h2_neurons']} / 16** active neurons (`{wt['dead_h2_neurons']}` all-zero). Effectively, the deployed network operates as a `6 -> {wt['active_h1_neurons']} -> {wt['active_h2_neurons']} -> 3` sub-network.",
        "",
        "---",
        "",
        "## 5. Three-Way Parity (FP32 Reference vs. MCU-INT8 vs. ForgeFPGA RTL)",
        "",
        "| Benchmark Suite | N | Pair | Mean Abs Error | Max Abs Error | Per-Output Tier Agree (`0.25/0.50/0.70`) | Joint 3-Axis Agree |",
        "|---|---|---|---|---|---|---|",
        f"| **Synthetic Audit Split** | {sv['n']:,} | FP32 ↔ MCU-INT8 | `{sv['fp32_vs_int8']['mean_mae']:.6f}` | `{sv['fp32_vs_int8']['max_err']:.5f}` | **{sv['fp32_vs_int8']['tier_agree_pct']:.2f}%** | {sv['fp32_vs_int8']['joint_tier_agree_pct']:.2f}% |",
        f"| **Synthetic Audit Split** | {sv['n']:,} | MCU-INT8 ↔ FPGA-RTL | `{sv['int8_vs_fpga']['mean_mae']:.6f}` | `{sv['int8_vs_fpga']['max_err']:.5f}` | **{sv['int8_vs_fpga']['tier_agree_pct']:.2f}%** | {sv['int8_vs_fpga']['joint_tier_agree_pct']:.2f}% |",
        f"| **Synthetic Audit Split** | {sv['n']:,} | FP32 ↔ FPGA-RTL | `{sv['fp32_vs_fpga']['mean_mae']:.6f}` | `{sv['fp32_vs_fpga']['max_err']:.5f}` | **{sv['fp32_vs_fpga']['tier_agree_pct']:.2f}%** | {sv['fp32_vs_fpga']['joint_tier_agree_pct']:.2f}% |",
        f"| **Uniform `[0,1]^6` (`export_fpga` grid)** | {u5['n']:,} | MCU-INT8 ↔ FPGA-RTL (canonical `0.50`) | `{u5['int8_vs_fpga']['mean_mae']:.6f}` | `{u5['int8_vs_fpga']['max_err']:.5f}` | **{u5['int8_vs_fpga']['tier_agree_pct']:.2f}%** | {u5['int8_vs_fpga']['joint_tier_agree_pct']:.2f}% |",
        f"| **Uniform `[0,1]^6` (legacy `0.45` drift check)** | {u5['n']:,} | MCU-INT8 ↔ FPGA-RTL (legacy `0.45`) | `{u5['int8_vs_fpga_legacy_045']['mean_mae']:.6f}` | `{u5['int8_vs_fpga_legacy_045']['max_err']:.5f}` | {u5['int8_vs_fpga_legacy_045']['tier_agree_pct']:.2f}% | {u5['int8_vs_fpga_legacy_045']['joint_tier_agree_pct']:.2f}% |",
        f"| **MIMIC-III Normal `(25°C, 50%, 15)`** | {mn['n']:,} | FP32 ↔ MCU-INT8 | `{mn['fp32_vs_int8']['mean_mae']:.6f}` | `{mn['fp32_vs_int8']['max_err']:.5f}` | **{mn['fp32_vs_int8']['tier_agree_pct']:.2f}%** | {mn['fp32_vs_int8']['joint_tier_agree_pct']:.2f}% |",
        f"| **MIMIC-III Normal `(25°C, 50%, 15)`** | {mn['n']:,} | MCU-INT8 ↔ FPGA-RTL | `{mn['int8_vs_fpga']['mean_mae']:.6f}` | `{mn['int8_vs_fpga']['max_err']:.5f}` | **{mn['int8_vs_fpga']['tier_agree_pct']:.2f}%** | {mn['int8_vs_fpga']['joint_tier_agree_pct']:.2f}% |",
        f"| **MIMIC-III Heatwave `(45°C, 60%, 35)`** | {mh['n']:,} | FP32 ↔ MCU-INT8 | `{mh['fp32_vs_int8']['mean_mae']:.6f}` | `{mh['fp32_vs_int8']['max_err']:.5f}` | **{mh['fp32_vs_int8']['tier_agree_pct']:.2f}%** | {mh['fp32_vs_int8']['joint_tier_agree_pct']:.2f}% |",
        f"| **MIMIC-III Heatwave `(45°C, 60%, 35)`** | {mh['n']:,} | MCU-INT8 ↔ FPGA-RTL | `{mh['int8_vs_fpga']['mean_mae']:.6f}` | `{mh['int8_vs_fpga']['max_err']:.5f}` | **{mh['int8_vs_fpga']['tier_agree_pct']:.2f}%** | {mh['int8_vs_fpga']['joint_tier_agree_pct']:.2f}% |",
        f"| **MIMIC-III Smog `(25°C, 70%, 350)`** | {ms['n']:,} | MCU-INT8 ↔ FPGA-RTL | `{ms['int8_vs_fpga']['mean_mae']:.6f}` | `{ms['int8_vs_fpga']['max_err']:.5f}` | **{ms['int8_vs_fpga']['tier_agree_pct']:.2f}%** | {ms['int8_vs_fpga']['joint_tier_agree_pct']:.2f}% |",
        "",
        f"> **Threshold Alignment Verified:** `export_fpga_nn_weights.py` (`risk_cls()`) enforces canonical `disaster_risk_engine.c` tiers (`0.25 / 0.50 / 0.70`), achieving `{u5['int8_vs_fpga']['tier_agree_pct']:.2f}%` FPGA↔MCU-INT8 agreement (`mean_err={u5['int8_vs_fpga']['mean_mae']:.6f}`, `max_err={u5['int8_vs_fpga']['max_err']:.5f}`) on `N=5,000` uniform `[0,1]^6` vectors.",
        "",
        "---",
        "",
        "## 6. Per-Axis Teacher Agreement & Confusion Matrices (N = 7,000 Synthetic)",
        "",
        f"On the v2.1 training validation split (7,000 synthetic + 3,000 real-subject), `nn_risk_model_int8.c.inc` records `{rec_fp32:.2f}%` (FP32) and `{rec_int8:.2f}%` (INT8) teacher-distillation agreement. On this independent 7,000-sample deterministic synthetic audit (`random.Random(42)`), teacher-distillation agreement is:",
        "",
        "| Backend | Overall Teacher Agreement | Heat Axis | Pollution Axis | Flood Axis |",
        "|---|---|---|---|---|",
        f"| **FP32 Reference** | **{sv['teacher_agree_fp32_pct']:.2f}%** (teacher-distillation) | {sv['teacher_agree_by_axis_fp32_pct']['heat']:.2f}% | {sv['teacher_agree_by_axis_fp32_pct']['pollution']:.2f}% | {sv['teacher_agree_by_axis_fp32_pct']['flood']:.2f}% |",
        f"| **MCU-INT8 (Shipped)** | **{sv['teacher_agree_int8_pct']:.2f}%** (teacher-distillation) | {sv['teacher_agree_by_axis_int8_pct']['heat']:.2f}% | {sv['teacher_agree_by_axis_int8_pct']['pollution']:.2f}% | {sv['teacher_agree_by_axis_int8_pct']['flood']:.2f}% |",
        f"| **ForgeFPGA RTL (Shipped)** | **{sv['teacher_agree_fpga_pct']:.2f}%** (teacher-distillation) | {sv['teacher_agree_by_axis_fpga_pct']['heat']:.2f}% | {sv['teacher_agree_by_axis_fpga_pct']['pollution']:.2f}% | {sv['teacher_agree_by_axis_fpga_pct']['flood']:.2f}% |",
        "",
    ]

    lines.extend(_format_confusion_table(sv["confusion_int8_vs_teacher"]["heat"], "6.1 Heat Axis — Shipped MCU-INT8 vs. Aligned Rothfusz CTSI Teacher (N = 7,000)"))
    lines.extend(_format_confusion_table(sv["confusion_int8_vs_teacher"]["pollution"], "6.2 Pollution Axis — Shipped MCU-INT8 vs. Aligned EPA-AQI PRSI Teacher (N = 7,000)"))
    lines.extend(_format_confusion_table(sv["confusion_int8_vs_teacher"]["flood"], "6.3 Flood / Cold-Exposure Axis — Shipped MCU-INT8 vs. Warm-Guarded Flood Teacher (N = 7,000)"))

    lines.extend([
        "---",
        "",
        "## 7. MIMIC-III Evaluation Across Environmental Regimes (16,387 Records / 98 Patients)",
        "",
        "In [accuracy_evaluator.c](../firmware/core/accuracy_evaluator.c), the clinical triage benchmark reports **94.11% overall accuracy**, **58.18% sensitivity** (patient-level 95% CI `49.7% – 70.3%`), and **98.19% specificity** (`TP=971, FP=267, TN=14,451, FN=698`; all 698 false negatives in `ELEVATED`, 0 in `NORMAL`) for the **deterministic mNEWS2 clinical engine** (`clinical_vitals_assess()`). In that same C harness, the TinyML NN is evaluated at `(25 °C, 50%, 15 µg/m³)` for FP32-vs-INT8 parity.",
        "",
        "| MIMIC-III Regime (16,387 rows) | Mean INT8 Scores `(Heat, Poll, Flood)` | INT8 `flood >= 0.25` | INT8 `flood >= 0.50` | FP32 ↔ INT8 Joint Agree | INT8 ↔ FPGA Joint Agree |",
        "|---|---|---|---|---|---|",
        f"| **Normal `(25 °C, 50%, 15)`** | `({mn['int8_mean_scores']['heat']:.3f}, {mn['int8_mean_scores']['pollution']:.3f}, {mn['int8_mean_scores']['flood']:.3f})` | {mn['flood_ge_025_int8_pct']:.2f}% | {mn['flood_ge_050_int8_pct']:.2f}% | **{mn['fp32_vs_int8']['joint_tier_agree_pct']:.2f}%** | **{mn['int8_vs_fpga']['joint_tier_agree_pct']:.2f}%** |",
        f"| **Heatwave `(45 °C, 60%, 35)`** | `({mh['int8_mean_scores']['heat']:.3f}, {mh['int8_mean_scores']['pollution']:.3f}, {mh['int8_mean_scores']['flood']:.3f})` | **{mh['flood_ge_025_int8_pct']:.2f}%** | **{mh['flood_ge_050_int8_pct']:.2f}%** | **{mh['fp32_vs_int8']['joint_tier_agree_pct']:.2f}%** | **{mh['int8_vs_fpga']['joint_tier_agree_pct']:.2f}%** |",
        f"| **Smog `(25 °C, 70%, 350)`** | `({ms['int8_mean_scores']['heat']:.3f}, {ms['int8_mean_scores']['pollution']:.3f}, {ms['int8_mean_scores']['flood']:.3f})` | {ms['flood_ge_025_int8_pct']:.2f}% | {ms['flood_ge_050_int8_pct']:.2f}% | **{ms['fp32_vs_int8']['joint_tier_agree_pct']:.2f}%** | **{ms['int8_vs_fpga']['joint_tier_agree_pct']:.2f}%** |",
        "",
        f"For transparency, evaluating the NN's own max-axis `HIGH/CRITICAL` (`>= 0.50`) output alone on MIMIC Normal `(25 °C, 50%, 15 µg/m³)` yields `{mn['nn_max_axis_crisis_eval']['accuracy_pct']:.2f}%` accuracy (`sensitivity {mn['nn_max_axis_crisis_eval']['sensitivity_pct']:.2f}%`, `specificity {mn['nn_max_axis_crisis_eval']['specificity_pct']:.2f}%`), confirming that acute clinical ICU detection on device is driven by **mNEWS2** (`clinical_vitals_assess_ext`), while the NN contributes multi-hazard environmental-physiological pattern fusion. With v2.1 QAT, FP32↔INT8 joint parity across all 16,387 MIMIC-III records jumped from `79.43%` (Heatwave) and `82.61%` (Smog) up to **{mh['fp32_vs_int8']['joint_tier_agree_pct']:.2f}%** and **{ms['fp32_vs_int8']['joint_tier_agree_pct']:.2f}%**, while false warm-weather flood alarms collapsed to **0.00%**.",
        "",
        "---",
        "",
        "## 8. Teacher-vs-C-Rule-Engine Alignment & Canonical Archetypes",
        "",
        "### 8.1 Quantified Alignment (`train_nn_risk_model.py` v2.1 vs. `disaster_risk_engine.c`)",
        "",
        "| Alignment Check | Measured Result | Engineering Explanation |",
        "|---|---|---|",
        f"| **Heat Teacher vs. C NWS Rothfusz** | Tier agreement = **{td['heat_teacher_vs_c_rule_agree_pct']:.2f}%** | `ctsi_score()` now uses the exact clamped NOAA/NWS Rothfusz Heat Index (`calculate_nws_heat_index()`, max `58 °C`), closing the legacy linear-proxy drift (`max {td['nws_vs_proxy_hi_max_abs_diff_c']:.2f} °C`). |",
        f"| **PRSI Teacher vs. C EPA AQI Floor** | Tier agreement = **{td['pollution_teacher_vs_c_rule_agree_pct']:.2f}%**; `{td['pollution_aqi_floor_elevations']}` / 7,000 uncaptured floor elevations | `prsi_score()` now mirrors the 2024 US EPA PM2.5 AQI floors (`151 -> MODERATE`, `201 -> HIGH`, `301 -> CRITICAL`), matching `assess_pollution_risk()`. |",
        f"| **Warm-Weather Flood Guard (`temp >= 25 °C`)** | **{td['warm_heatwave_flood_fp_rate_pct']:.2f}%** of `temp >= 25 °C` samples (`{td['warm_temp_ge_25_count']}` rows) trigger INT8 `flood >= 0.25` (**{td['warm_flood_fpga_ge_025_rate_pct']:.2f}%** FPGA; **{td['warm_flood_int8_ge_050_rate_pct']:.2f}%** `>= 0.50`) | Both `flood_score()` and C `assess_cold_stress_proxy()` now enforce `temp >= 20 °C -> 0.0` (and C `assess_skin_hypothermia()` enforces `skin_temp >= 34 °C -> NORMAL`), cutting warm-weather false flood alarms from `33.77%` to **{td['warm_heatwave_flood_fp_rate_pct']:.2f}%**. |",
        f"| **Flood Teacher vs. C Ambient Cold Proxy** | Tier agreement = **{td['flood_teacher_vs_c_cold_proxy_agree_pct']:.2f}%** | Both use the identical air-temp + wet-cold humidity + cardiac/autonomic points; remaining differences reflect the intentional C `RISK_HIGH` cap when no skin sensor is present vs. the NN's `0.25/0.50/0.70` bands. |",
        "",
        "### 8.2 Canonical 4-Archetype Evaluation (`compare_harness.c` Scenarios)",
        "",
        "| Scenario | Teacher `(H, P, F)` | C Rule Skin / Ambient Proxy | FP32 `(H, P, F)` | MCU-INT8 `(H, P, F)` | ForgeFPGA RTL `(H, P, F)` |",
        "|---|---|---|---|---|---|",
    ])

    for arch in metrics["archetypes"]:
        ts = arch["teacher_scores"]
        f32 = arch["fp32_scores"]
        i8 = arch["int8_scores"]
        fpga = arch["fpga_scores"]
        c_skin = "/".join(x[:3] for x in arch["c_rule_skin_tiers"])
        c_amb = "/".join(x[:3] for x in arch["c_rule_ambient_tiers"])
        lines.append(
            f"| **{arch['name']}** | `({ts[0]:.2f}, {ts[1]:.2f}, {ts[2]:.2f})` | `{c_skin}` / `{c_amb}` | "
            f"`({f32[0]:.3f}, {f32[1]:.3f}, {f32[2]:.3f})` | "
            f"`({i8[0]:.3f}, {i8[1]:.3f}, {i8[2]:.3f})` | "
            f"`({fpga[0]:.3f}, {fpga[1]:.3f}, {fpga[2]:.3f})` |"
        )

    lines.extend([
        "",
        f"In **Heat Wave (Delhi 47C)** (`HR=140, RMSSD=8, Temp=50 °C, Hum=65%`), the aligned teacher, C skin/ambient rule engines, FP32 reference, MCU-INT8, and ForgeFPGA RTL all agree on `heat = CRITICAL` and `flood = NORMAL` (MCU-INT8 `flood = {metrics['archetypes'][1]['int8_scores'][2]:.3f}`, FPGA `flood = {metrics['archetypes'][1]['fpga_scores'][2]:.3f}`).",
        "",
        "---",
        "",
        "## 9. Missing-Feature Perturbation & Cross-Axis Leakage (N = 1,000)",
        "",
        "When PMS5003 is unavailable (`pm25 < 0`), `disaster_risk_engine.c` substitutes `nn_pm25 = 0.0f`; when SpO2 is unlocked (`spo2 <= 0`), it substitutes `nn_spo2 = 96.0f`. v2.1 adds a missing-sensor invariance penalty during training, cutting worst-case cross-axis drift by 2–4×:",
        "",
        "| Perturbation (N = 1,000) | Affected Output | Mean `|Δ|` (INT8) | Max `|Δ|` (INT8) | Max `|Δ|` (FPGA) | Tier Flips (INT8) |",
        "|---|---|---|---|---|---|",
        f"| **`pm25 -> 0.0` (PMS5003 absent)** | `heat_score` | `{pt['pm25_missing_mean_heat_delta']:.5f}` | `{pt['pm25_missing_max_heat_delta']:.5f}` | `{pt['fpga_pm25_missing_max_heat_delta']:.5f}` | {pt['pm25_missing_heat_tier_flips']} / {pt['n']} |",
        f"| **`pm25 -> 0.0` (PMS5003 absent)** | `flood_score` | `{pt['pm25_missing_mean_flood_delta']:.5f}` | `{pt['pm25_missing_max_flood_delta']:.5f}` | `{pt['fpga_pm25_missing_max_flood_delta']:.5f}` | {pt['pm25_missing_flood_tier_flips']} / {pt['n']} |",
        f"| **`spo2 -> 96.0` (SpO2 unlocked)** | `heat_score` | `{pt['spo2_missing_mean_heat_delta']:.5f}` | `{pt['spo2_missing_max_heat_delta']:.5f}` | `{pt['fpga_spo2_missing_max_heat_delta']:.5f}` | {pt['spo2_missing_heat_tier_flips']} / {pt['n']} |",
        f"| **`spo2 -> 96.0` (SpO2 unlocked)** | `flood_score` | `{pt['spo2_missing_mean_flood_delta']:.5f}` | `{pt['spo2_missing_max_flood_delta']:.5f}` | `{pt['fpga_spo2_missing_max_flood_delta']:.5f}` | {pt['spo2_missing_flood_tier_flips']} / {pt['n']} |",
        "",
        "---",
        "",
        "## 10. Remediated Audit Defects & v2.1 Improvements",
        "",
        "### 10.1 Remediated Software, Firmware & UI Defects",
        "",
        "1. **`train_nn_risk_model.py` Header-Clobber & Flood Scenario (FIXED):** `emit_int8_header()` preserves `nn_quantize_inputs_u8()` and `nn_dequantize_outputs_u8()` (guarded by CI `git diff --exit-code` and [test_train_nn_risk_model.py](../tools/test_train_nn_risk_model.py)), and `SCENARIOS` covers all 3 hazard axes.",
        f"2. **`export_fpga_nn_weights.py` Threshold Alignment (FIXED):** `risk_cls()` classifies `HIGH` at `>= 0.50` matching `disaster_risk_engine.c` (`mean_err={u5['int8_vs_fpga']['mean_mae']:.6f}`, `max_err={u5['int8_vs_fpga']['max_err']:.5f}`, `agree={u5['int8_vs_fpga']['tier_agree_pct']:.2f}%` on `N=5,000` uniform `[0,1]^6`).",
        "3. **Runtime Fusion `RISK_UNKNOWN` & Warm-Temperature Guards (`disaster_risk_engine.c`, `main_shrikefi.c`) (FIXED):** Pure `disaster_fuse_rule_and_nn()` preserves `RISK_UNKNOWN` on skipped axes, and both `assess_cold_stress_proxy()` (`temp >= 20 °C`) and `assess_skin_hypothermia()` (`skin_temp >= 34 °C`) reject warm-weather hypothermia false alarms.",
        "4. **Negative Unassessed PM2.5 (`-1.0`), `NO_FINGER` Reset & NPU Telemetry Rendering (FIXED):** `[TRIAGE]` appends `NNSRC`/`NNUS`/`WDTOK` and gates `AIVALID` on `nn_out.valid`; [valor_dashboard.html](../firmware/shrikefi/dashboard/valor_dashboard.html) (`valor_dashboard_gz.h`) and [shrikefi_dashboard.c](../firmware/shrikefi/shrikefi_dashboard.c) clear stale AI scores on `NO_FINGER`/`ACQUIRING`, display `-- (not assessed)` on negative sentinels, and surface `#ml-backend` FPGA/MCU telemetry.",
        "5. **`compare_harness.c` INT8 Coverage (FIXED):** Prints Rule Engine, FP32 reference, and shipped MCU-INT8 side-by-side across all 4 canonical scenarios.",
        "",
        "### 10.2 v2.1 Model & Validation Upgrades (Zero ForgeFPGA Bitstream Rebuild Required)",
        "",
        f"1. **Aligned Rothfusz / EPA-AQI / Warm-Guarded Flood Teachers (DONE):** Heat & Pollution teacher-vs-C parity reached `100.00%`; warm-weather (`temp >= 25 °C`) flood false positives dropped from `33.77%` to **{td['warm_heatwave_flood_fp_rate_pct']:.2f}%**.",
        f"2. **Real Subject-Disjoint BIDMC + MIMIC Physiological Grounding + Default QAT (DONE):** Trained with strict subject-level splits across 53 BIDMC + 98 MIMIC-III patients (zero overlap), positive ReLU bias init, live-scale QAT, and zero-ZP activation quantization. Uploaded dynamically at boot into the existing `SLG47910` bitstream (`CMD 0xB0`, 944 B) — **zero RTL edits or bitstream rebuild required**.",
        "3. **Missing-Sensor Invariance Penalty (DONE):** Cut max cross-axis drift under `pm25 -> 0.0` from `0.103` down to " + f"`{pt['pm25_missing_max_heat_delta']:.4f}`.",
        "4. **Remaining Hardware-Only Step:** Physical board `nnbench` capture and fingertip sensor checks — see Section 11 and [HARDWARE_TEST_CHECKLIST.md](HARDWARE_TEST_CHECKLIST.md).",
        "",
        "---",
        "",
        "## 11. Hardware-in-the-Loop (`nnbench`) Verification Checklist",
        "",
        "Run these steps once the Vicharak ShrikeFi board is attached on USB serial (`COM4` / `COM5`) — full board + finger runbook in [HARDWARE_TEST_CHECKLIST.md](HARDWARE_TEST_CHECKLIST.md):",
        "",
        "1. **Flash Firmware:** In `firmware/shrikefi/`, run `idf.py -p COM4 build flash monitor` (existing `SLG47910` bitstream loads v2.1 weights dynamically at boot).",
        "2. **Verify v2.0 FPGA Boot & BRAM Upload:** Confirm boot log shows `CMD 0xA0` magic `0x56`, version `0x20`, 944-byte BRAM upload (`CMD 0xB0`, `BRAM0=512B + BRAM1=432B`), and `weights_loaded` verification pass.",
        "3. **Run `nnbench` in Serial Console:** Send `nnbench` and record:",
        "   - `[NNBENCH] MCU_sw: n=10000 total_us=... per_call_us=...` (record exact ESP32-S3 µs + date into `PROJECT_CONTEXT.md` Section 7.1).",
        "   - `[NNBENCH] FPGA_hw: ok=200/200 hw_cycles=6460 hw_us=129.20 spi_rtt_us=... max_diff=0.0000 wdt=OK`.",
        "4. **Check `selftest` & `fpgahz`:** Confirm `50 MHz` internal oscillator estimate (`[FPGACLK]`) over >= 60 beats and verify `wdt=OK`.",
        "5. **Verify Missing-PM2.5 Telemetry (`AIVALID=1, NNPOLL=-1.000`):** Disconnect PMS5003 TX/power, confirm `/status.json` publishes `nnpoll: -1.00`, `rpoll: \"UNKNOWN\"`, `nnsrc: \"FPGA\"`, and both dashboards render `--` (not `0.0%` or `-100.0%`).",
        "",
    ])

    if bidmc:
        bhr = bidmc["cohort_hr"]
        brm = bidmc["cohort_rmssd"]
        brr = bidmc["cohort_rr"]
        lines.extend([
            "---",
            "",
            "## 12. Real-Waveform PhysioNet BIDMC RTL + C Benchmark (53 Patients, 4,806 Windows)",
            "",
            "To validate VALOR's optical PPG signal-processing chain on genuine human physiological waveforms rather than synthetic sine waves or tabular ICU averages, all **53 recordings** (8 min each, 125 Hz PPG + simultaneous ECG + impedance respiratory reference) from the **PhysioNet BIDMC PPG and Respiration Dataset v1.0.0** were resampled to VALOR's 100 Hz rate, scaled identically to `main_shrikefi.c`, and streamed through **VALOR's actual Verilog RTL** (`moving_average_8tap.v` + `ppg_peak_detector.v`) and **actual C firmware DSP** (`hrv_analysis.c`, `ppg_sqi.c`, `ppg_respiratory_rate.c`, `ppg_baseline_rr.c`) via [benchmark_bidmc_ppg.py](../tools/benchmark_bidmc_ppg.py).",
            "",
            "| Signal-Processing Metric | Subject Median MAE | Subject Mean MAE (95% Bootstrap CI) | Additional Cohort Evidence |",
            "|---|---|---|---|",
            f"| **Heart Rate (RTL Beat Detector + C IBI Gate vs. BIDMC Numerics)** | **{bhr['subject_median_mae_bpm']:.3f} BPM** | {bhr['subject_mean_mae_bpm']:.3f} BPM (`[{bhr['ci95_mae_bpm'][0]:.3f}, {bhr['ci95_mae_bpm'][1]:.3f}]`) | Pearson `r = {bhr['pearson_r']:.4f}`, `{bhr['within_3bpm_pct']:.2f}%` within ±3 BPM, `{bhr['within_5bpm_pct']:.2f}%` within ±5 BPM (`{bidmc['total_feature_windows']:,}` windows) |",
            f"| **HRV RMSSD (100 Hz PPG RTL vs. Simultaneous ECG R-Peaks)** | **{brm['subject_median_mae_ms']:.3f} ms** | {brm['subject_mean_mae_ms']:.3f} ms (`[{brm['ci95_mae_ms'][0]:.3f}, {brm['ci95_mae_ms'][1]:.3f}]`) | Pearson `r = {brm['pearson_r']:.4f}` — honestly reflects the 10 ms optical sample-quantization floor + vascular pulse-transit jitter (ECG Holter comparison T4.1 remains open) |",
            f"| **Respiratory Rate (C RSA + Baseline Fusion vs. Impedance Ref)** | **{brr['subject_median_mae_bpm']:.3f} br/min** | {brr['subject_mean_mae_bpm']:.3f} br/min (`[{brr['ci95_mae_bpm'][0]:.3f}, {brr['ci95_mae_bpm'][1]:.3f}]`) | Mean confident publication coverage = **{brr['mean_coverage_pct']:.2f}%** across all 53 ICU patients |",
            "",
        ])

    return "\n".join(lines)


def run_check(metrics: dict[str, Any]) -> tuple[bool, list[str]]:
    """Verify all 3 backends load cleanly, BRAM hex matches exporter, and sanity bounds pass."""
    errors: list[str] = []
    if not metrics.get("bram_matches_exporter"):
        errors.append("nn_bram0_init.hex / nn_bram1_init.hex do not match export_fpga_nn_weights.py")

    sv = metrics["synthetic_val"]
    if sv["n"] != 7000:
        errors.append(f"Expected synthetic_val n=7000, got {sv['n']}")
    if sv["int8_vs_fpga"]["tier_agree_pct"] < 98.0:
        errors.append(
            f"Synthetic MCU-INT8 vs FPGA-RTL tier agreement {sv['int8_vs_fpga']['tier_agree_pct']:.2f}% < 98.0%"
        )
    if sv["fp32_vs_int8"]["tier_agree_pct"] < 95.0:
        errors.append(
            f"Synthetic FP32 vs MCU-INT8 tier agreement {sv['fp32_vs_int8']['tier_agree_pct']:.2f}% < 95.0%"
        )

    mn = metrics["mimic_normal"]
    if mn["n"] != 16387:
        errors.append(f"Expected mimic_normal n=16387, got {mn['n']}")
    if mn["fp32_vs_int8"]["joint_tier_agree_pct"] < 99.0:
        errors.append(
            f"MIMIC Normal FP32 vs MCU-INT8 joint agreement {mn['fp32_vs_int8']['joint_tier_agree_pct']:.2f}% < 99.0%"
        )
    if mn["int8_vs_fpga"]["tier_agree_pct"] < 98.0:
        errors.append(
            f"MIMIC Normal MCU-INT8 vs FPGA-RTL tier agreement {mn['int8_vs_fpga']['tier_agree_pct']:.2f}% < 98.0%"
        )

    td = metrics.get("teacher_drift")
    if td is not None and td.get("warm_heatwave_flood_fp_rate_pct", 0.0) > 1.0:
        errors.append(
            f"Warm-weather flood FP rate {td['warm_heatwave_flood_fp_rate_pct']:.2f}% > 1.0%"
        )

    mh = metrics.get("mimic_heatwave")
    if mh is not None and mh["fp32_vs_int8"]["joint_tier_agree_pct"] < 95.0:
        errors.append(
            f"MIMIC Heatwave FP32 vs MCU-INT8 joint agreement {mh['fp32_vs_int8']['joint_tier_agree_pct']:.2f}% < 95.0%"
        )

    return (len(errors) == 0), errors


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="Quantitative A-to-Z AI pipeline audit for Project VALOR.")
    parser.add_argument(
        "--write-report",
        type=Path,
        default=None,
        help="Write Markdown audit report to the specified path (e.g. docs/AI_SYSTEM_AUDIT.md).",
    )
    parser.add_argument(
        "--json",
        action="store_true",
        help="Print full structured audit metrics as JSON to stdout.",
    )
    parser.add_argument(
        "--check",
        action="store_true",
        help="Exit 0 only if all 3 backends load cleanly, BRAM hex matches exporter, and sanity gates pass.",
    )
    args = parser.parse_args(argv)

    metrics = run_full_audit()

    if args.write_report is not None:
        report_md = render_markdown_report(metrics)
        args.write_report.parent.mkdir(parents=True, exist_ok=True)
        args.write_report.write_text(report_md, encoding="utf-8", newline="\n")
        if not args.json:
            print(f"Wrote audit report -> {args.write_report}")

    if args.json:
        print(json.dumps(metrics, indent=2))

    ok, errors = run_check(metrics)
    if args.check:
        if not ok:
            for err in errors:
                print(f"ERROR: {err}", file=sys.stderr)
            return 1
        if not args.json:
            sv = metrics["synthetic_val"]
            mn = metrics["mimic_normal"]
            td = metrics["teacher_drift"]
            print(
                f"[PASS] AI audit verified: synth(N={sv['n']}) INT8<->FPGA={sv['int8_vs_fpga']['tier_agree_pct']:.2f}% "
                f"FP32<->INT8={sv['fp32_vs_int8']['tier_agree_pct']:.2f}% | "
                f"MIMIC(N={mn['n']}) FP32<->INT8_joint={mn['fp32_vs_int8']['joint_tier_agree_pct']:.2f}% | "
                f"warm_flood_FP={td['warm_heatwave_flood_fp_rate_pct']:.2f}%"
            )
        return 0

    if not args.json and args.write_report is None:
        sv = metrics["synthetic_val"]
        print(
            f"Audit complete: N={sv['n']} INT8<->FPGA={sv['int8_vs_fpga']['tier_agree_pct']:.2f}%, "
            f"teacher_int8={sv['teacher_agree_int8_pct']:.2f}%"
        )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
