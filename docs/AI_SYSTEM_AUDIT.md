# Project VALOR — A-to-Z AI System Audit & Engineering Scorecard (v2.1 QAT)

Reproducible audit generated from the committed weights, ForgeFPGA BRAM hex images, C firmware, RTL testbenches, PhysioNet BIDMC real-waveform PPG benchmark, and MIMIC-III evaluation feed using `python tools/audit_ai_pipeline.py --write-report docs/AI_SYSTEM_AUDIT.md --check`.

> [!NOTE]
> **Clinical & Hardware Status:** Project VALOR is a research and competition prototype, **not** a clinically validated or FDA-cleared medical device. Quantitative parity metrics in this document measure deterministic software/RTL execution against the shipped v2.1 QAT weights, aligned rule-based teacher, and offline PhysioNet BIDMC/MIMIC-III cohorts; physical board `nnbench` capture remains pending USB connection (see [HARDWARE_TEST_CHECKLIST.md](HARDWARE_TEST_CHECKLIST.md)).

---

## 1. Executive Verdict & Honest Engineering Scorecard

Project VALOR runs **one active TinyML neural network** on-device: a 619-parameter `6 -> 24 -> 16 -> 3` INT8 Multi-Layer Perceptron (MLP) trained via **Quantization-Aware Training (QAT)** on subject-split real human physiology (PhysioNet BIDMC 53 subjects + MIMIC-III 98 subjects) paired with disaster weather regimes and full-domain boundary coverage (`firmware/core/train_nn_risk_model.py`). All other intelligence modules in firmware (mNEWS2 triage, Moran PSI, PM2.5 AirGradient/Barkjohn correction, Charlton EDR, Karlen SQI, cyclone pressure trend, skin thermal FSM, and fall FSM) are **deterministic clinical or physics algorithms**, not neural networks.

| Dimension | Grade | Grounded Verdict |
|---|---|---|
| **Hardware NPU Architecture (`SLG47910`)** | **A** | Constant-time `6,460`-cycle (`129.20 µs` @ 50 MHz nominal OSC) 11-state FSM with **0 DSP, 0 FPU**, two `512x8` hard BRAMs, and `20/20` bit-exact RTL parity (`tb_nn_int8_accelerator.v`). Fits inside `755 / 1,120 LUT5` (`139 / 140` CLBs, `443 FFs`, `WNS +4.789 ns`, `Fmax 65.746 MHz`). Weight-agnostic bitstream loads v2.1 weights dynamically at boot (`CMD 0xB0`, 944 B). |
| **3-Way Quantization Parity (FP32 ↔ INT8 ↔ FPGA)** | **A** | QAT + zero-anchored activation scales lock all three backends together: on the 7,000-sample synthetic audit, MCU-INT8 vs. FPGA-RTL agrees on **99.06%** of per-axis tiers (MAE `0.002484`), FP32 vs. MCU-INT8 agrees on **98.58%**, and MIMIC-III Normal regime achieves **100.00%** FP32↔INT8 and **100.00%** INT8↔FPGA joint 3-axis agreement across all 16,387 records (`98.65%` Heatwave, `100.00%` Smog). |
| **Teacher Design & Label Fidelity (v2.1 Aligned)** | **A-** | Heat (`100.00%` C parity via exact clamped NOAA/NWS Rothfusz) and Pollution (`100.00%` C parity via 2024 US EPA AQI floor) are fully aligned with `disaster_risk_engine.c`. Warm-environment flood guard (`temp >= 20 °C -> 0.0`) cuts `temp >= 25 °C` warm flood false positives from `33.77%` down to **0.00%** (`0.00%` on MIMIC Heatwave). |
| **Model Capacity & Weight Utilization (v2.1 QAT)** | **B+** | `619` parameters (`576` MACs) achieve **90.70%** teacher-distillation agreement on this 7,000-sample audit (`91.79%` INT8 / `91.52%` FP32 recorded on the v2.1 training validation split, up from `88.39%`). Active capacity recovered to **19/24** Layer-1 and **13/16** Layer-2 neurons (`34.6%` exact zeros, down from `63.2%`). |
| **Biomedical & Waveform Grounding (BIDMC + MIMIC-III)** | **B+** | All 53 PhysioNet BIDMC human PPG recordings (4,806 windows) replayed through VALOR's actual Verilog RTL + C DSP achieve **0.962 BPM median HR MAE** (`r = 0.9108`, mean `2.652 BPM`). On `16,387` MIMIC-III records (`98` patients), deterministic mNEWS2 achieves **94.11% accuracy**, **98.19% specificity**, and **58.18% sensitivity** (698 FNs in `ELEVATED`, 0 in `NORMAL`). TinyML weights train on strict subject-disjoint BIDMC+MIMIC physiology (never ICU outcome labels). |
| **Firmware/UI Safety & Tooling Hygiene** | **A** | Hardware-safe plausibility gates (`nn_inputs_valid`, NaN rejection, RMSSD `> 0` guard, XOR-CRC FPGA fallback), warm-skin & warm-ambient hypothermia guards in C `disaster_risk_engine.c`, and all software/tooling/UI remediations are verified by automated C, RTL, Python, and headless Chrome tests. |

---

## 2. Complete Verified AI Inventory

| # | AI / ML Component | Source Files | Status on ESP32-S3 + ForgeFPGA Device | Engineering Notes |
|---|---|---|---|---|
| 1 | **Multi-Hazard Risk INT8 MLP (`6 -> 24 -> 16 -> 3`, 619 params, 576 MACs)** | [nn_int8_accelerator.v](../hardware/common/nn_int8_accelerator.v), [nn_risk_model_int8.c](../firmware/core/nn_risk_model_int8.c), [nn_risk_model_int8.c.inc](../firmware/core/nn_risk_model_int8.c.inc), [nn_fpga_bram_image.h](../firmware/core/nn_fpga_bram_image.h) | **ACTIVE** (ForgeFPGA NPU primary via SPI v2.0 `0xC0`/`0xC1`; MCU fallback via `nn_predict_int8()`) | Only neural network running on hardware. MCU fallback stores INT8 weights / `uint8` activations but dequantizes to single-precision `float` on ESP32-S3 FPU; ForgeFPGA NPU executes pure fixed-point shift-and-add MACs + `SHIFT=15` requant + 256B Sigmoid LUT. |
| 2 | **Multi-Hazard Risk FP32 Reference MLP (`6 -> 24 -> 16 -> 3`)** | [nn_risk_model.c](../firmware/core/nn_risk_model.c), [nn_risk_model_trained.c.inc](../firmware/core/nn_risk_model_trained.c.inc) | **COMPILED OUT ON DEVICE** (`NN_ENABLE_FLOAT32_MODEL=0` in [CMakeLists.txt](../firmware/shrikefi/main/CMakeLists.txt)) | Intentionally omitted from ESP32-S3 binary to save ~2.5 KB dead flash weights; active in Zynq host simulation, [test_disaster_risk_engine.c](../firmware/zynq/test_disaster_risk_engine.c), [compare_harness.c](../firmware/zynq/compare_harness.c), and [accuracy_evaluator.c](../firmware/core/accuracy_evaluator.c). |
| 3 | **PM2.5 Optical Calibration INT8 NN** | Formerly `pm25_calibration_int8.{h,c}` (deleted in `47b78af`) | **RETIRED & DELETED** | Unreproducible private network (no training script/dataset/citation) that under-predicted dry PM2.5 by 31–53% and collapsed `20 ug/m^3` to `0.0` at `RH >= 90%`. Replaced by peer-reviewed EPA/Barkjohn (2021) + AirGradient regression in [pm25_correction.c](../firmware/core/pm25_correction.c). |
| 4 | **DeepSeek Dev Copilot** | [deepseek_copilot.py](../scripts/deepseek_copilot.py), [deepseek.bat](../scripts/deepseek.bat) | **OFF-DEVICE DEV CLI ONLY** | Developer-machine CLI for RTL/C code review and testbench drafting; zero runtime connection to firmware. |

---

## 3. End-to-End Architecture & Resource Baselines

### 3.1 Signal & Decision Pipeline

1. **Sensors -> Normalization (`NORM_RANGES`):** `[HR (40..200 bpm), RMSSD (1..100 ms), SpO2 (70..100%), Ambient Temp (-10..55 °C), Humidity (0..100%), PM2.5 (0..500 µg/m³)]` clamped to `[0, 1]` ([nn_risk_model.h](../firmware/core/nn_risk_model.h)).
2. **Plausibility & Sentinel Gates ([disaster_risk_engine.c](../firmware/core/disaster_risk_engine.c)):** Rejects non-finite inputs, unpublished `hrv->rmssd <= 0.0f`, or out-of-range vitals with `RISK_UNKNOWN`. Missing PM2.5 (`< 0`) substitutes `0.0f` and marks `pollution_risk = RISK_UNKNOWN` (`raw_out->pollution_score = -1.0f`); unlocked SpO2 (`<= 0`) substitutes `96.0f`.
3. **Inference Backends (`disaster_assess_nn_int8_with_backend`):**
   - **Primary (ForgeFPGA NPU):** `nn_quantize_inputs_u8()` quantizes `[0, 1]` features to `uint8 [0..255]`, SPI v2.0 `CMD 0xC0` triggers constant-time `6,460`-cycle inference, `CMD 0xC1` reads `{out_heat, out_poll, out_flood}`, `cycle_count`, and running XOR-CRC (`nn_int8_accelerator.v`), and `nn_dequantize_outputs_u8()` scales by `act3_scale` (`0.00382227`).
   - **Fallback (ESP32-S3 MCU):** Any SPI/CRC/readiness fault transparently invokes `nn_predict_int8()` using the exact same `nn_default_model_int8` weights.
4. **Risk Tiers & Fusion:** Scores map to tiers at canonical boundaries **`< 0.25` NORMAL, `>= 0.25` MODERATE, `>= 0.50` HIGH, `>= 0.70` CRITICAL**. Device triage takes the worst severity across the deterministic rule engine (`disaster_assess`), the TinyML NN (`disaster_assess_nn_int8_with_backend`), and mNEWS2 (`clinical_vitals_assess_ext`).

### 3.2 Hardware Synthesis & Timing Invariants

| Target | Resource / Metric | Verified Baseline | Source |
|---|---|---|---|
| **Renesas ForgeFPGA (`SLG47910V`)** | Utilization | **755 / 1,120 LUT5** (`67.41%`), **139 / 140 CLBs** (`99.29%` binding), **443 FFs**, **2 / 8 North BRAMs** | [PROJECT_CONTEXT.md](PROJECT_CONTEXT.md) |
| **Renesas ForgeFPGA (`SLG47910V`)** | Timing & NPU Latency | **WNS +4.789 ns**, **Fmax 65.746 MHz**; NPU exact **6,460 cycles** (`129.20 µs` @ 50 MHz nominal OSC, 0 DSP, 0 FPU) | [nn_int8_accelerator.v](../hardware/common/nn_int8_accelerator.v) |
| **Xilinx Zynq-7000 (`xc7z020clg400-1`)** | Vivado ML 2022.2 OOC | **185 LUT**, **16 LUTRAM**, **266 FF**, **0 DSP48**, **0 BRAM**, **WNS +5.603 ns**, WHS +0.184 ns, **Fmax 69.45 MHz** | [PROJECT_CONTEXT.md](PROJECT_CONTEXT.md) |
| **Host x86-64 (`-O2`)** | Reference Benchmark | `0.44 µs` per call on x86-64 host at `-O2` (NOT an ESP32-S3 chip latency) | [PROJECT_CONTEXT.md](PROJECT_CONTEXT.md) |
| **ESP32-S3 (`160 MHz` Xtensa LX7)** | On-Device Latency | **not measured** — `nnbench` console command landed in [main_shrikefi.c](../firmware/shrikefi/main_shrikefi.c), awaiting on-device capture | [PROJECT_CONTEXT.md](PROJECT_CONTEXT.md) |

---

## 4. Network Architecture, Capacity & Weight Utilization

- **Topology:** `6 -> 24 -> 16 -> 3` (**619** INT8 parameters, **576** MACs per inference).
- **BRAM Packing Verification:** Committed `nn_bram0_init.hex` + `nn_bram1_init.hex` match [export_fpga_nn_weights.py](../firmware/core/export_fpga_nn_weights.py) byte-for-byte = **`True`** (`SHIFT=15`, multipliers `M = [519, 274, 109]`, worst-case |acc| = `[40099, 132095, 126132]`, fits 19-bit signed accumulator).
- **Quantization Scales (`nn_quant_params`):** `W1_scale=0.02499236`, `W2_scale=0.01533894`, `W3_scale=0.01827947`, `act1_scale=0.00618914`, `act2_scale=0.01133730`, `act3_scale=0.00382227` (all zero-points = `0`).
- **Weight Sparsity & Active ReLU Capacity:** `214 / 619` INT8 parameters (**34.6%**) are exact zeros. **19 / 24** Layer-1 neurons have non-zero incoming weights (neurons `[4, 9, 16, 17, 20]` have all-zero `W1` rows in both FP32 and INT8), and Layer-2 has **13 / 16** active neurons (`[3, 4, 5]` all-zero). Effectively, the deployed network operates as a `6 -> 19 -> 13 -> 3` sub-network.

---

## 5. Three-Way Parity (FP32 Reference vs. MCU-INT8 vs. ForgeFPGA RTL)

| Benchmark Suite | N | Pair | Mean Abs Error | Max Abs Error | Per-Output Tier Agree (`0.25/0.50/0.70`) | Joint 3-Axis Agree |
|---|---|---|---|---|---|---|
| **Synthetic Audit Split** | 7,000 | FP32 ↔ MCU-INT8 | `0.004510` | `0.06964` | **98.58%** | 95.83% |
| **Synthetic Audit Split** | 7,000 | MCU-INT8 ↔ FPGA-RTL | `0.002484` | `0.03058` | **99.06%** | 97.23% |
| **Synthetic Audit Split** | 7,000 | FP32 ↔ FPGA-RTL | `0.004917` | `0.09241` | **98.35%** | 95.10% |
| **Uniform `[0,1]^6` (`export_fpga` grid)** | 5,000 | MCU-INT8 ↔ FPGA-RTL (canonical `0.50`) | `0.002466` | `0.03058` | **99.09%** | 97.28% |
| **Uniform `[0,1]^6` (legacy `0.45` drift check)** | 5,000 | MCU-INT8 ↔ FPGA-RTL (legacy `0.45`) | `0.002466` | `0.03058` | 99.18% | 97.54% |
| **MIMIC-III Normal `(25°C, 50%, 15)`** | 16,387 | FP32 ↔ MCU-INT8 | `0.001364` | `0.02620` | **100.00%** | 100.00% |
| **MIMIC-III Normal `(25°C, 50%, 15)`** | 16,387 | MCU-INT8 ↔ FPGA-RTL | `0.000800` | `0.01529` | **100.00%** | 100.00% |
| **MIMIC-III Heatwave `(45°C, 60%, 35)`** | 16,387 | FP32 ↔ MCU-INT8 | `0.002756` | `0.06228` | **99.55%** | 98.65% |
| **MIMIC-III Heatwave `(45°C, 60%, 35)`** | 16,387 | MCU-INT8 ↔ FPGA-RTL | `0.002373` | `0.03058` | **99.47%** | 98.40% |
| **MIMIC-III Smog `(25°C, 70%, 350)`** | 16,387 | MCU-INT8 ↔ FPGA-RTL | `0.001580` | `0.01529` | **100.00%** | 100.00% |

> **Threshold Alignment Verified:** `export_fpga_nn_weights.py` (`risk_cls()`) enforces canonical `disaster_risk_engine.c` tiers (`0.25 / 0.50 / 0.70`), achieving `99.09%` FPGA↔MCU-INT8 agreement (`mean_err=0.002466`, `max_err=0.03058`) on `N=5,000` uniform `[0,1]^6` vectors.

---

## 6. Per-Axis Teacher Agreement & Confusion Matrices (N = 7,000 Synthetic)

On the v2.1 training validation split (7,000 synthetic + 3,000 real-subject), `nn_risk_model_int8.c.inc` records `91.52%` (FP32) and `91.79%` (INT8) teacher-distillation agreement. On this independent 7,000-sample deterministic synthetic audit (`random.Random(42)`), teacher-distillation agreement is:

| Backend | Overall Teacher Agreement | Heat Axis | Pollution Axis | Flood Axis |
|---|---|---|---|---|
| **FP32 Reference** | **90.60%** (teacher-distillation) | 89.21% | 89.50% | 93.09% |
| **MCU-INT8 (Shipped)** | **90.70%** (teacher-distillation) | 89.80% | 89.44% | 92.86% |
| **ForgeFPGA RTL (Shipped)** | **91.00%** (teacher-distillation) | 90.19% | 89.86% | 92.96% |

#### 6.1 Heat Axis — Shipped MCU-INT8 vs. Aligned Rothfusz CTSI Teacher (N = 7,000)

| Teacher \ Predicted | NORMAL (`<0.25`) | MODERATE (`0.25-0.49`) | HIGH (`0.50-0.69`) | CRITICAL (`>=0.70`) | Recall |
|---|---|---|---|---|---|
| **NORMAL** | 3959 | 28 | 0 | 0 | 99.3% (3959/3987) |
| **MODERATE** | 167 | 657 | 11 | 0 | 78.7% (657/835) |
| **HIGH** | 7 | 237 | 549 | 11 | 68.3% (549/804) |
| **CRITICAL** | 0 | 1 | 252 | 1121 | 81.6% (1121/1374) |

#### 6.2 Pollution Axis — Shipped MCU-INT8 vs. Aligned EPA-AQI PRSI Teacher (N = 7,000)

| Teacher \ Predicted | NORMAL (`<0.25`) | MODERATE (`0.25-0.49`) | HIGH (`0.50-0.69`) | CRITICAL (`>=0.70`) | Recall |
|---|---|---|---|---|---|
| **NORMAL** | 1078 | 63 | 1 | 0 | 94.4% (1078/1142) |
| **MODERATE** | 55 | 426 | 22 | 0 | 84.7% (426/503) |
| **HIGH** | 5 | 249 | 937 | 40 | 76.1% (937/1231) |
| **CRITICAL** | 0 | 8 | 296 | 3820 | 92.6% (3820/4124) |

#### 6.3 Flood / Cold-Exposure Axis — Shipped MCU-INT8 vs. Warm-Guarded Flood Teacher (N = 7,000)

| Teacher \ Predicted | NORMAL (`<0.25`) | MODERATE (`0.25-0.49`) | HIGH (`0.50-0.69`) | CRITICAL (`>=0.70`) | Recall |
|---|---|---|---|---|---|
| **NORMAL** | 4807 | 72 | 0 | 0 | 98.5% (4807/4879) |
| **MODERATE** | 130 | 963 | 47 | 0 | 84.5% (963/1140) |
| **HIGH** | 0 | 121 | 484 | 32 | 76.0% (484/637) |
| **CRITICAL** | 0 | 0 | 98 | 246 | 71.5% (246/344) |

---

## 7. MIMIC-III Evaluation Across Environmental Regimes (16,387 Records / 98 Patients)

In [accuracy_evaluator.c](../firmware/core/accuracy_evaluator.c), the clinical triage benchmark reports **94.11% overall accuracy**, **58.18% sensitivity** (patient-level 95% CI `49.7% – 70.3%`), and **98.19% specificity** (`TP=971, FP=267, TN=14,451, FN=698`; all 698 false negatives in `ELEVATED`, 0 in `NORMAL`) for the **deterministic mNEWS2 clinical engine** (`clinical_vitals_assess()`). In that same C harness, the TinyML NN is evaluated at `(25 °C, 50%, 15 µg/m³)` for FP32-vs-INT8 parity.

| MIMIC-III Regime (16,387 rows) | Mean INT8 Scores `(Heat, Poll, Flood)` | INT8 `flood >= 0.25` | INT8 `flood >= 0.50` | FP32 ↔ INT8 Joint Agree | INT8 ↔ FPGA Joint Agree |
|---|---|---|---|---|---|
| **Normal `(25 °C, 50%, 15)`** | `(0.023, 0.014, 0.011)` | 0.00% | 0.00% | **100.00%** | **100.00%** |
| **Heatwave `(45 °C, 60%, 35)`** | `(0.469, 0.078, 0.000)` | **0.00%** | **0.00%** | **98.65%** | **98.40%** |
| **Smog `(25 °C, 70%, 350)`** | `(0.028, 0.749, 0.014)` | 0.00% | 0.00% | **100.00%** | **100.00%** |

For transparency, evaluating the NN's own max-axis `HIGH/CRITICAL` (`>= 0.50`) output alone on MIMIC Normal `(25 °C, 50%, 15 µg/m³)` yields `89.82%` accuracy (`sensitivity 0.00%`, `specificity 100.00%`), confirming that acute clinical ICU detection on device is driven by **mNEWS2** (`clinical_vitals_assess_ext`), while the NN contributes multi-hazard environmental-physiological pattern fusion. With v2.1 QAT, FP32↔INT8 joint parity across all 16,387 MIMIC-III records jumped from `79.43%` (Heatwave) and `82.61%` (Smog) up to **98.65%** and **100.00%**, while false warm-weather flood alarms collapsed to **0.00%**.

---

## 8. Teacher-vs-C-Rule-Engine Alignment & Canonical Archetypes

### 8.1 Quantified Alignment (`train_nn_risk_model.py` v2.1 vs. `disaster_risk_engine.c`)

| Alignment Check | Measured Result | Engineering Explanation |
|---|---|---|
| **Heat Teacher vs. C NWS Rothfusz** | Tier agreement = **100.00%** | `ctsi_score()` now uses the exact clamped NOAA/NWS Rothfusz Heat Index (`calculate_nws_heat_index()`, max `58 °C`), closing the legacy linear-proxy drift (`max 21.94 °C`). |
| **PRSI Teacher vs. C EPA AQI Floor** | Tier agreement = **100.00%**; `0` / 7,000 uncaptured floor elevations | `prsi_score()` now mirrors the 2024 US EPA PM2.5 AQI floors (`151 -> MODERATE`, `201 -> HIGH`, `301 -> CRITICAL`), matching `assess_pollution_risk()`. |
| **Warm-Weather Flood Guard (`temp >= 25 °C`)** | **0.00%** of `temp >= 25 °C` samples (`3761` rows) trigger INT8 `flood >= 0.25` (**0.00%** FPGA; **0.00%** `>= 0.50`) | Both `flood_score()` and C `assess_cold_stress_proxy()` now enforce `temp >= 20 °C -> 0.0` (and C `assess_skin_hypothermia()` enforces `skin_temp >= 34 °C -> NORMAL`), cutting warm-weather false flood alarms from `33.77%` to **0.00%**. |
| **Flood Teacher vs. C Ambient Cold Proxy** | Tier agreement = **86.04%** | Both use the identical air-temp + wet-cold humidity + cardiac/autonomic points; remaining differences reflect the intentional C `RISK_HIGH` cap when no skin sensor is present vs. the NN's `0.25/0.50/0.70` bands. |

### 8.2 Canonical 4-Archetype Evaluation (`compare_harness.c` Scenarios)

| Scenario | Teacher `(H, P, F)` | C Rule Skin / Ambient Proxy | FP32 `(H, P, F)` | MCU-INT8 `(H, P, F)` | ForgeFPGA RTL `(H, P, F)` |
|---|---|---|---|---|---|
| **Normal Resting** | `(0.00, 0.00, 0.00)` | `NOR/NOR/NOR` / `NOR/NOR/NOR` | `(0.014, 0.010, 0.012)` | `(0.015, 0.008, 0.011)` | `(0.011, 0.011, 0.011)` |
| **Heat Wave (Delhi 47C)** | `(1.00, 0.00, 0.00)` | `CRI/NOR/NOR` / `CRI/NOR/NOR` | `(0.912, 0.101, 0.002)` | `(0.914, 0.107, 0.000)` | `(0.910, 0.115, 0.000)` |
| **Severe Smog (AQI500+)** | `(0.00, 1.00, 0.33)` | `NOR/CRI/MOD` / `NOR/CRI/MOD` | `(0.002, 0.919, 0.352)` | `(0.004, 0.917, 0.333)` | `(0.004, 0.921, 0.336)` |
| **Flash Flood/Hypothermia** | `(0.00, 0.00, 0.68)` | `NOR/NOR/CRI` / `NOR/NOR/HIG` | `(0.002, 0.083, 0.684)` | `(0.000, 0.088, 0.677)` | `(0.000, 0.084, 0.665)` |

In **Heat Wave (Delhi 47C)** (`HR=140, RMSSD=8, Temp=50 °C, Hum=65%`), the aligned teacher, C skin/ambient rule engines, FP32 reference, MCU-INT8, and ForgeFPGA RTL all agree on `heat = CRITICAL` and `flood = NORMAL` (MCU-INT8 `flood = 0.000`, FPGA `flood = 0.000`).

---

## 9. Missing-Feature Perturbation & Cross-Axis Leakage (N = 1,000)

When PMS5003 is unavailable (`pm25 < 0`), `disaster_risk_engine.c` substitutes `nn_pm25 = 0.0f`; when SpO2 is unlocked (`spo2 <= 0`), it substitutes `nn_spo2 = 96.0f`. v2.1 adds a missing-sensor invariance penalty during training, cutting worst-case cross-axis drift by 2–4×:

| Perturbation (N = 1,000) | Affected Output | Mean `|Δ|` (INT8) | Max `|Δ|` (INT8) | Max `|Δ|` (FPGA) | Tier Flips (INT8) |
|---|---|---|---|---|---|
| **`pm25 -> 0.0` (PMS5003 absent)** | `heat_score` | `0.00326` | `0.02676` | `0.03058` | 13 / 1000 |
| **`pm25 -> 0.0` (PMS5003 absent)** | `flood_score` | `0.00267` | `0.03440` | `0.04204` | 9 / 1000 |
| **`spo2 -> 96.0` (SpO2 unlocked)** | `heat_score` | `0.00375` | `0.05351` | `0.06498` | 14 / 1000 |
| **`spo2 -> 96.0` (SpO2 unlocked)** | `flood_score` | `0.00236` | `0.03822` | `0.03822` | 13 / 1000 |

---

## 10. Remediated Audit Defects & v2.1 Improvements

### 10.1 Remediated Software, Firmware & UI Defects

1. **`train_nn_risk_model.py` Header-Clobber & Flood Scenario (FIXED):** `emit_int8_header()` preserves `nn_quantize_inputs_u8()` and `nn_dequantize_outputs_u8()` (guarded by CI `git diff --exit-code` and [test_train_nn_risk_model.py](../tools/test_train_nn_risk_model.py)), and `SCENARIOS` covers all 3 hazard axes.
2. **`export_fpga_nn_weights.py` Threshold Alignment (FIXED):** `risk_cls()` classifies `HIGH` at `>= 0.50` matching `disaster_risk_engine.c` (`mean_err=0.002466`, `max_err=0.03058`, `agree=99.09%` on `N=5,000` uniform `[0,1]^6`).
3. **Runtime Fusion `RISK_UNKNOWN` & Warm-Temperature Guards (`disaster_risk_engine.c`, `main_shrikefi.c`) (FIXED):** Pure `disaster_fuse_rule_and_nn()` preserves `RISK_UNKNOWN` on skipped axes, and both `assess_cold_stress_proxy()` (`temp >= 20 °C`) and `assess_skin_hypothermia()` (`skin_temp >= 34 °C`) reject warm-weather hypothermia false alarms.
4. **Negative Unassessed PM2.5 (`-1.0`), `NO_FINGER` Reset & NPU Telemetry Rendering (FIXED):** `[TRIAGE]` appends `NNSRC`/`NNUS`/`WDTOK` and gates `AIVALID` on `nn_out.valid`; [valor_dashboard.html](../firmware/shrikefi/dashboard/valor_dashboard.html) (`valor_dashboard_gz.h`) and [shrikefi_dashboard.c](../firmware/shrikefi/shrikefi_dashboard.c) clear stale AI scores on `NO_FINGER`/`ACQUIRING`, display `-- (not assessed)` on negative sentinels, and surface `#ml-backend` FPGA/MCU telemetry.
5. **`compare_harness.c` INT8 Coverage (FIXED):** Prints Rule Engine, FP32 reference, and shipped MCU-INT8 side-by-side across all 4 canonical scenarios.

### 10.2 v2.1 Model & Validation Upgrades (Zero ForgeFPGA Bitstream Rebuild Required)

1. **Aligned Rothfusz / EPA-AQI / Warm-Guarded Flood Teachers (DONE):** Heat & Pollution teacher-vs-C parity reached `100.00%`; warm-weather (`temp >= 25 °C`) flood false positives dropped from `33.77%` to **0.00%**.
2. **Real Subject-Disjoint BIDMC + MIMIC Physiological Grounding + Default QAT (DONE):** Trained with strict subject-level splits across 53 BIDMC + 98 MIMIC-III patients (zero overlap), positive ReLU bias init, live-scale QAT, and zero-ZP activation quantization. Uploaded dynamically at boot into the existing `SLG47910` bitstream (`CMD 0xB0`, 944 B) — **zero RTL edits or bitstream rebuild required**.
3. **Missing-Sensor Invariance Penalty (DONE):** Cut max cross-axis drift under `pm25 -> 0.0` from `0.103` down to `0.0268`.
4. **Remaining Hardware-Only Step:** Physical board `nnbench` capture and fingertip sensor checks — see Section 11 and [HARDWARE_TEST_CHECKLIST.md](HARDWARE_TEST_CHECKLIST.md).

---

## 11. Hardware-in-the-Loop (`nnbench`) Verification Checklist

Run these steps once the Vicharak ShrikeFi board is attached on USB serial (`COM4` / `COM5`) — full board + finger runbook in [HARDWARE_TEST_CHECKLIST.md](HARDWARE_TEST_CHECKLIST.md):

1. **Flash Firmware:** In `firmware/shrikefi/`, run `idf.py -p COM4 build flash monitor` (existing `SLG47910` bitstream loads v2.1 weights dynamically at boot).
2. **Verify v2.0 FPGA Boot & BRAM Upload:** Confirm boot log shows `CMD 0xA0` magic `0x56`, version `0x20`, 944-byte BRAM upload (`CMD 0xB0`, `BRAM0=512B + BRAM1=432B`), and `weights_loaded` verification pass.
3. **Run `nnbench` in Serial Console:** Send `nnbench` and record:
   - `[NNBENCH] MCU_sw: n=10000 total_us=... per_call_us=...` (record exact ESP32-S3 µs + date into `PROJECT_CONTEXT.md` Section 7.1).
   - `[NNBENCH] FPGA_hw: ok=200/200 hw_cycles=6460 hw_us=129.20 spi_rtt_us=... max_diff=0.0000 wdt=OK`.
4. **Check `selftest` & `fpgahz`:** Confirm `50 MHz` internal oscillator estimate (`[FPGACLK]`) over >= 60 beats and verify `wdt=OK`.
5. **Verify Missing-PM2.5 Telemetry (`AIVALID=1, NNPOLL=-1.000`):** Disconnect PMS5003 TX/power, confirm `/status.json` publishes `nnpoll: -1.00`, `rpoll: "UNKNOWN"`, `nnsrc: "FPGA"`, and both dashboards render `--` (not `0.0%` or `-100.0%`).

---

## 12. Real-Waveform PhysioNet BIDMC RTL + C Benchmark (53 Patients, 4,806 Windows)

To validate VALOR's optical PPG signal-processing chain on genuine human physiological waveforms rather than synthetic sine waves or tabular ICU averages, all **53 recordings** (8 min each, 125 Hz PPG + simultaneous ECG + impedance respiratory reference) from the **PhysioNet BIDMC PPG and Respiration Dataset v1.0.0** were resampled to VALOR's 100 Hz rate, scaled identically to `main_shrikefi.c`, and streamed through **VALOR's actual Verilog RTL** (`moving_average_8tap.v` + `ppg_peak_detector.v`) and **actual C firmware DSP** (`hrv_analysis.c`, `ppg_sqi.c`, `ppg_respiratory_rate.c`, `ppg_baseline_rr.c`) via [benchmark_bidmc_ppg.py](../tools/benchmark_bidmc_ppg.py).

| Signal-Processing Metric | Subject Median MAE | Subject Mean MAE (95% Bootstrap CI) | Additional Cohort Evidence |
|---|---|---|---|
| **Heart Rate (RTL Beat Detector + C IBI Gate vs. BIDMC Numerics)** | **0.962 BPM** | 2.652 BPM (`[1.561, 4.026]`) | Pearson `r = 0.9108`, `79.33%` within ±3 BPM, `87.01%` within ±5 BPM (`4,806` windows) |
| **HRV RMSSD (100 Hz PPG RTL vs. Simultaneous ECG R-Peaks)** | **12.987 ms** | 16.832 ms (`[13.889, 19.994]`) | Pearson `r = 0.6057` — honestly reflects the 10 ms optical sample-quantization floor + vascular pulse-transit jitter (ECG Holter comparison T4.1 remains open) |
| **Respiratory Rate (C RSA + Baseline Fusion vs. Impedance Ref)** | **4.019 br/min** | 4.393 br/min (`[3.652, 5.178]`) | Mean confident publication coverage = **80.45%** across all 53 ICU patients |
