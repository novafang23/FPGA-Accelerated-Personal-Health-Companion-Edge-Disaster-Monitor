# Project VALOR — A-to-Z AI System Audit & Engineering Scorecard

Reproducible audit generated from the committed weights, ForgeFPGA BRAM hex images, C firmware, RTL testbenches, and MIMIC-III evaluation feed using `python tools/audit_ai_pipeline.py --write-report docs/AI_SYSTEM_AUDIT.md --check`.

> [!NOTE]
> **Clinical & Hardware Status:** Project VALOR is a research and competition prototype, **not** a clinically validated or FDA-cleared medical device. Quantitative parity metrics in this document measure deterministic software/RTL execution against the shipped weights and rule-based teacher; hardware-in-the-loop ESP32-S3 vs. ForgeFPGA `nnbench` capture remains pending board connection.

---

## 1. Executive Verdict & Honest Engineering Scorecard

Project VALOR runs **one active TinyML neural network** on-device: a 619-parameter `6 -> 24 -> 16 -> 3` INT8 Multi-Layer Perceptron (MLP) trained by distilling the deterministic CTSI/PRSI/flood rule engine (`firmware/core/train_nn_risk_model.py`). All other intelligence modules in firmware (mNEWS2 triage, Moran PSI, PM2.5 AirGradient/Barkjohn correction, Charlton EDR, Karlen SQI, cyclone pressure trend, skin thermal FSM, and fall FSM) are **deterministic clinical or physics algorithms**, not neural networks.

| Dimension | Grade | Grounded Verdict |
|---|---|---|
| **Hardware NPU Architecture (`SLG47910`)** | **A** | Constant-time `6,460`-cycle (`129.20 µs` @ 50 MHz nominal OSC) 11-state FSM with **0 DSP, 0 FPU**, two `512x8` hard BRAMs, and `20/20` bit-exact RTL parity (`tb_nn_int8_accelerator.v`). Fits inside `755 / 1,120 LUT5` (`139 / 140` CLBs, `443 FFs`, `WNS +4.789 ns`, `Fmax 65.746 MHz`). |
| **3-Way Quantization Parity (FP32 ↔ INT8 ↔ FPGA)** | **A** | Minimal quantization loss: on the 7,000-sample synthetic audit, MCU-INT8 vs. FPGA-RTL agrees on **99.00%** of per-axis tiers (MAE `0.003037`), and FP32 vs. MCU-INT8 agrees on **97.19%** (and **99.95%** joint 3-axis agreement across all 16,387 MIMIC-III rows). |
| **Teacher Design & Label Fidelity** | **C+** | Two structural mismatches: (1) `ctsi_score()` trains on a linear humidity proxy (`temp + 0.05*(RH-40)`) instead of NWS Rothfusz (diverging up to `21.94 °C`), and (2) `flood_score()` lacks a warm-temperature guard, causing **33.77%** of `temp >= 25 °C` synthetic samples and **0.63%** of MIMIC-III Heatwave rows (`45 °C`) to trigger `flood >= 0.25` (`RISK_MODERATE+`). |
| **Model Capacity & Weight Utilization** | **C+** | `619` parameters (`576` MACs) achieve **88.47%** teacher agreement on this 7,000-sample audit (consistent with the `88.39%` INT8 / `88.47%` FP32 teacher-distillation agreement recorded in `nn_risk_model_int8.c.inc`). Weight inspection reveals **13/24** active Layer-1 ReLU neurons (`63.2%` exact zeros). |
| **Clinical Grounding (MIMIC-III)** | **B-** | On `16,387` MIMIC-III records (`98` patients), the deterministic mNEWS2 engine achieves **94.11% accuracy**, **98.19% specificity**, and **58.18% sensitivity** (paired; 698 false negatives fall in `ELEVATED`, 0 in `NORMAL`). The TinyML MLP itself was never trained on ICU outcomes — only on synthetic heuristic teacher scores. |
| **Firmware/UI Safety & Tooling Hygiene** | **A- (5 bugs fixed)** | Hardware-safe plausibility gates (`nn_inputs_valid`, NaN rejection, RMSSD `> 0` guard, XOR-CRC FPGA fallback) are solid, and all **5 software/tooling/UI defects** uncovered by this audit (header export clobber, `0.45 -> 0.50` threshold drift, runtime `RISK_UNKNOWN` fusion, `-1.0` PM2.5 / `ai_valid` dashboard rendering + NPU telemetry, and `compare_harness.c` INT8 column) are now remediated and regression-tested. |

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
   - **Primary (ForgeFPGA NPU):** `nn_quantize_inputs_u8()` quantizes `[0, 1]` features to `uint8 [0..255]`, SPI v2.0 `CMD 0xC0` triggers constant-time `6,460`-cycle inference, `CMD 0xC1` reads `{out_heat, out_poll, out_flood}`, `cycle_count`, and running XOR-CRC (`nn_int8_accelerator.v`), and `nn_dequantize_outputs_u8()` scales by `act3_scale` (`0.00382716`).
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
- **BRAM Packing Verification:** Committed `nn_bram0_init.hex` + `nn_bram1_init.hex` match [export_fpga_nn_weights.py](../firmware/core/export_fpga_nn_weights.py) byte-for-byte = **`True`** (`SHIFT=15`, multipliers `M = [646, 425, 121]`, worst-case |acc| = `[36522, 84258, 100187]`, fits 19-bit signed accumulator).
- **Quantization Scales (`nn_quant_params`):** `W1_scale=0.03131007`, `W2_scale=0.02121726`, `W3_scale=0.02267252`, `act1_scale=0.00622647`, `act2_scale=0.01018247`, `act3_scale=0.00382716` (all zero-points = `0`).
- **Weight Sparsity & Dead ReLU Capacity:** `391 / 619` INT8 parameters (**63.2%**) are exact zeros. Only **13 / 24** Layer-1 neurons have non-zero incoming weights (neurons `[0, 3, 4, 10, 13, 15, 16, 18, 20, 22, 23]` have all-zero `W1` rows in both FP32 and INT8, and Layer-2 has **10 / 16** active neurons with `[2, 4, 5, 8, 10, 14]` all-zero). Effectively, the deployed network operates as a sparse `6 -> 13 -> 10 -> 3` sub-network.

---

## 5. Three-Way Parity (FP32 Reference vs. MCU-INT8 vs. ForgeFPGA RTL)

| Benchmark Suite | N | Pair | Mean Abs Error | Max Abs Error | Per-Output Tier Agree (`0.25/0.50/0.70`) | Joint 3-Axis Agree |
|---|---|---|---|---|---|---|
| **Synthetic Audit Split** | 7,000 | FP32 ↔ MCU-INT8 | `0.007960` | `0.08263` | **97.19%** | 91.90% |
| **Synthetic Audit Split** | 7,000 | MCU-INT8 ↔ FPGA-RTL | `0.003037` | `0.05741` | **99.00%** | 97.00% |
| **Synthetic Audit Split** | 7,000 | FP32 ↔ FPGA-RTL | `0.008320` | `0.10177` | **97.03%** | 91.44% |
| **Uniform `[0,1]^6` (`export_fpga` grid)** | 5,000 | MCU-INT8 ↔ FPGA-RTL (canonical `0.50`) | `0.002905` | `0.04210` | **98.98%** | 96.96% |
| **Uniform `[0,1]^6` (legacy `0.45` drift check)** | 5,000 | MCU-INT8 ↔ FPGA-RTL (legacy `0.45`) | `0.002905` | `0.04210` | 99.19% | 97.56% |
| **MIMIC-III Normal `(25°C, 50%, 15)`** | 16,387 | FP32 ↔ MCU-INT8 | `0.001268` | `0.01883` | **99.98%** | 99.95% |
| **MIMIC-III Normal `(25°C, 50%, 15)`** | 16,387 | MCU-INT8 ↔ FPGA-RTL | `0.000708` | `0.01531` | **100.00%** | 99.99% |
| **MIMIC-III Heatwave `(45°C, 60%, 35)`** | 16,387 | MCU-INT8 ↔ FPGA-RTL | `0.003041` | `0.03827` | **99.63%** | 98.90% |
| **MIMIC-III Smog `(25°C, 70%, 350)`** | 16,387 | MCU-INT8 ↔ FPGA-RTL | `0.002076` | `0.02679` | **99.57%** | 98.71% |

> **Threshold Drift Resolved:** On the 5,000-sample uniform `[0,1]^6` grid, the legacy `0.45` HIGH threshold yielded `99.19%` while the canonical shipped `0.50` HIGH threshold yields `98.98%`. `export_fpga_nn_weights.py` (`risk_cls()`) has been aligned to `disaster_risk_engine.c` (`0.25 / 0.50 / 0.70`) with zero BRAM payload byte difference.

---

## 6. Per-Axis Teacher Agreement & Confusion Matrices (N = 7,000 Synthetic)

On the original training validation split, `nn_risk_model_int8.c.inc` records `88.47%` (FP32) and `88.39%` (INT8) teacher-distillation agreement. On this independent 7,000-sample deterministic synthetic audit (`random.Random(42)`), teacher agreement is:

| Backend | Overall Teacher Agreement | Heat Axis | Pollution Axis | Flood Axis |
|---|---|---|---|---|
| **FP32 Reference** | **88.51%** (teacher-distillation) | — | — | — |
| **MCU-INT8 (Shipped)** | **88.47%** (teacher-distillation) | 92.14% | 87.23% | 86.03% |
| **ForgeFPGA RTL (Shipped)** | **88.61%** (teacher-distillation) | 92.31% | 87.37% | 86.14% |

#### 6.1 Heat Axis — Shipped MCU-INT8 vs. CTSI Teacher (N = 7,000)

| Teacher \ Predicted | NORMAL (`<0.25`) | MODERATE (`0.25-0.49`) | HIGH (`0.50-0.69`) | CRITICAL (`>=0.70`) | Recall |
|---|---|---|---|---|---|
| **NORMAL** | 4137 | 46 | 0 | 0 | 98.9% (4137/4183) |
| **MODERATE** | 125 | 885 | 18 | 0 | 86.1% (885/1028) |
| **HIGH** | 5 | 224 | 669 | 28 | 72.2% (669/926) |
| **CRITICAL** | 0 | 0 | 104 | 759 | 87.9% (759/863) |

#### 6.2 Pollution Axis — Shipped MCU-INT8 vs. PRSI Teacher (N = 7,000)

| Teacher \ Predicted | NORMAL (`<0.25`) | MODERATE (`0.25-0.49`) | HIGH (`0.50-0.69`) | CRITICAL (`>=0.70`) | Recall |
|---|---|---|---|---|---|
| **NORMAL** | 1149 | 31 | 0 | 0 | 97.4% (1149/1180) |
| **MODERATE** | 67 | 790 | 52 | 0 | 86.9% (790/909) |
| **HIGH** | 7 | 316 | 1117 | 127 | 71.3% (1117/1567) |
| **CRITICAL** | 0 | 9 | 285 | 3050 | 91.2% (3050/3344) |

#### 6.3 Flood / Cold-Exposure Axis — Shipped MCU-INT8 vs. Flood Teacher (N = 7,000)

| Teacher \ Predicted | NORMAL (`<0.25`) | MODERATE (`0.25-0.49`) | HIGH (`0.50-0.69`) | CRITICAL (`>=0.70`) | Recall |
|---|---|---|---|---|---|
| **NORMAL** | 3260 | 59 | 0 | 0 | 98.2% (3260/3319) |
| **MODERATE** | 449 | 2131 | 42 | 0 | 81.3% (2131/2622) |
| **HIGH** | 0 | 225 | 430 | 22 | 63.5% (430/677) |
| **CRITICAL** | 0 | 1 | 180 | 201 | 52.6% (201/382) |

---

## 7. MIMIC-III Evaluation Across Environmental Regimes (16,387 Records / 98 Patients)

In [accuracy_evaluator.c](../firmware/core/accuracy_evaluator.c), the clinical triage benchmark reports **94.11% overall accuracy**, **58.18% sensitivity** (patient-level 95% CI `49.7% – 70.3%`), and **98.19% specificity** (`TP=971, FP=267, TN=14,451, FN=698`; all 698 false negatives in `ELEVATED`, 0 in `NORMAL`) for the **deterministic mNEWS2 clinical engine** (`clinical_vitals_assess()`). In that same C harness, the TinyML NN is evaluated only at fixed `(25 °C, 50%, 15 µg/m³)` for FP32-vs-INT8 parity.

| MIMIC-III Regime (16,387 rows) | Mean INT8 Scores `(Heat, Poll, Flood)` | INT8 `flood >= 0.25` | INT8 `flood >= 0.50` | FP32 ↔ INT8 Joint Agree | INT8 ↔ FPGA Joint Agree |
|---|---|---|---|---|---|
| **Normal `(25 °C, 50%, 15)`** | `(0.027, 0.005, 0.039)` | 0.54% | 0.00% | 99.95% | 99.99% |
| **Heatwave `(45 °C, 60%, 35)`** | `(0.361, 0.093, 0.033)` | **0.63%** | **0.00%** | 79.43% | 98.90% |
| **Smog `(25 °C, 70%, 350)`** | `(0.026, 0.404, 0.040)` | 0.59% | 0.00% | 93.62% | 98.71% |

For transparency, evaluating the NN's own max-axis `HIGH/CRITICAL` (`>= 0.50`) output alone on MIMIC Normal `(25 °C, 50%, 15 µg/m³)` yields `89.82%` accuracy (`sensitivity 0.00%`, `specificity 100.00%`), confirming that acute clinical ICU detection on device is driven by **mNEWS2** (`clinical_vitals_assess_ext`), while the NN contributes multi-hazard environmental-physiological pattern fusion. The lower FP32↔INT8 joint agreement under `Heatwave` (`79.43%`) and `Smog` (`93.62%`) reflects the MIMIC cohort clustering near the `0.25`/`0.50` tier boundaries under fixed environmental stress (mean heat `0.361`, mean pollution `0.404`), whereas MCU-INT8↔FPGA-RTL joint parity stays `>= 98.71%` across all three regimes.

---

## 8. Teacher-vs-C-Rule-Engine Drift & Canonical Archetypes

### 8.1 Quantified Algorithmic Drift (`train_nn_risk_model.py` vs. `disaster_risk_engine.c`)

| Drift Mechanism | Measured Impact | Engineering Explanation |
|---|---|---|
| **Heat Index Proxy vs. NWS Rothfusz** | Tier agreement = **83.63%**; HI diff mean `6.90 °C`, max `21.94 °C` | `ctsi_score()` uses linear `temp + 0.05*(RH-40)` instead of NWS Rothfusz (`calculate_nws_heat_index()`, clamped `58 °C`). C rule engine acts as a conservative safety floor on device. |
| **PRSI Teacher vs. C EPA AQI Floor** | Tier agreement = **85.17%**; `1019` / 7,000 samples elevated by AQI floor | `assess_pollution_risk()` enforces US EPA AQI floors (`151 -> MODERATE`, `201 -> HIGH`, `301 -> CRITICAL`) even with normal vitals; `prsi_score()` omits the AQI floor. |
| **Unguarded `flood_score()` in Warm Weather (`temp >= 25 °C`)** | **33.77%** of `temp >= 25 °C` samples (`3761` rows) trigger INT8 `flood >= 0.25` (**33.79%** FPGA; **1.86%** `>= 0.50`) | Unlike `ctsi_score()` (`temp < 27` guard) and `prsi_score()` (`pm25 <= 35` guard), `flood_score()` awards up to +50 pts for tachycardia (`HR > 130/150`) and suppressed HRV (`RMSSD < 8/15`) at ANY ambient temperature, labeling heatstroke victims with moderate/high **hypothermia/flood** risk! |
| **Flood Teacher vs. C Ambient Cold Proxy** | Tier agreement = **78.40%** | C `assess_cold_stress_proxy()` adds a wet-cold humidity term (`0–13` pts when `temp < 20 °C`) and caps at `RISK_HIGH`; `flood_score()` ignores humidity and reaches `0.90`. |

### 8.2 Canonical 4-Archetype Evaluation (`compare_harness.c` Scenarios)

| Scenario | Teacher `(H, P, F)` | C Rule Skin / Ambient Proxy | FP32 `(H, P, F)` | MCU-INT8 `(H, P, F)` | ForgeFPGA RTL `(H, P, F)` |
|---|---|---|---|---|---|
| **Normal Resting** | `(0.00, 0.00, 0.00)` | `NOR/NOR/NOR` / `NOR/NOR/NOR` | `(0.018, 0.005, 0.030)` | `(0.019, 0.004, 0.031)` | `(0.019, 0.004, 0.031)` |
| **Heat Wave (Delhi 47C)** | `(0.90, 0.00, 0.25)` | `CRI/NOR/MOD` / `CRI/NOR/MOD` | `(0.859, 0.062, 0.291)` | `(0.869, 0.046, 0.302)` | `(0.869, 0.054, 0.295)` |
| **Severe Smog (AQI500+)** | `(0.00, 1.00, 0.20)` | `NOR/CRI/MOD` / `NOR/CRI/MOD` | `(0.001, 0.944, 0.203)` | `(0.000, 0.938, 0.199)` | `(0.000, 0.941, 0.203)` |
| **Flash Flood/Hypothermia** | `(0.00, 0.00, 0.60)` | `NOR/NOR/CRI` / `NOR/NOR/HIG` | `(0.000, 0.040, 0.531)` | `(0.000, 0.034, 0.532)` | `(0.000, 0.034, 0.532)` |

Notice **Heat Wave (Delhi 47C)** (`HR=140, RMSSD=8, Temp=50 °C, Hum=65%`): the unguarded teacher gives `flood = 0.250` (`MODERATE`), and both MCU-INT8 and ForgeFPGA RTL output `flood ≈ 0.302` (`MODERATE` hypothermia/flood alert during a 50 °C heatwave!).

---

## 9. Missing-Feature Perturbation & Cross-Axis Leakage (N = 1,000)

When PMS5003 is unavailable (`pm25 < 0`), `disaster_risk_engine.c` substitutes `nn_pm25 = 0.0f`; when SpO2 is unlocked (`spo2 <= 0`), it substitutes `nn_spo2 = 96.0f`. Because all 6 inputs mix inside dense Layer 1/2 weights, substituting one sensor alters the other two hazard outputs:

| Perturbation (N = 1,000) | Affected Output | Mean `|Δ|` (INT8) | Max `|Δ|` (INT8) | Max `|Δ|` (FPGA) | Tier Flips (INT8) |
|---|---|---|---|---|---|
| **`pm25 -> 0.0` (PMS5003 absent)** | `heat_score` | `0.00594` | `0.04210` | `0.06123` | 18 / 1000 |
| **`pm25 -> 0.0` (PMS5003 absent)** | `flood_score` | `0.00586` | `0.03062` | `0.03062` | 16 / 1000 |
| **`spo2 -> 96.0` (SpO2 unlocked)** | `heat_score` | `0.00112` | `0.01531` | `0.01531` | 5 / 1000 |
| **`spo2 -> 96.0` (SpO2 unlocked)** | `flood_score` | `0.00154` | `0.01531` | `0.01914` | 3 / 1000 |

---

## 10. Remediated Audit Defects & Open v2.1 Architectural Items

### 10.1 Remediated Software, Firmware & UI Defects (Fixed in This Audit)

1. **`train_nn_risk_model.py` Header-Clobber & Flood Scenario (FIXED):** `emit_int8_header()` now preserves `nn_quantize_inputs_u8()` and `nn_dequantize_outputs_u8()` (guarded by CI `git diff --exit-code` and [test_train_nn_risk_model.py](../tools/test_train_nn_risk_model.py)), and `SCENARIOS` includes the Flash Flood / Hypothermia case `(42, 6, 92, 4, 95, 15)`.
2. **`export_fpga_nn_weights.py` Threshold Alignment (FIXED):** `risk_cls()` now classifies `HIGH` at `>= 0.50` matching `disaster_risk_engine.c` (`mean_err=0.002905`, `max_err=0.04210`, `agree=98.98%` on `N=5,000` uniform `[0,1]^6` with zero BRAM payload diff, guarded by [test_export_fpga_nn_weights.py](../tools/test_export_fpga_nn_weights.py)).
3. **Runtime Fusion `RISK_UNKNOWN -> RISK_NORMAL` Guard (`main_shrikefi.c`) (FIXED):** Extracted pure `disaster_fuse_rule_and_nn()` ([disaster_risk_engine.c](../firmware/core/disaster_risk_engine.c)) and initialized skipped NN tiers to `RISK_UNKNOWN` instead of `0` (`RISK_NORMAL`), verified by `test_nn_fusion_preserves_unknown()`.
4. **Negative Unassessed PM2.5 (`-1.0`) & NPU Telemetry Rendering (FIXED):** `[TRIAGE]` appends `NNSRC`/`NNUS`/`WDTOK` and gates `AIVALID`/`st.ai_valid` on `nn_out.valid`; [valor_dashboard.html](../firmware/shrikefi/dashboard/valor_dashboard.html) (`valor_dashboard_gz.h`) adds the `#ml-backend` chip and renders negative PM2.5 as `-- (not assessed)` (verified by [verify_dashboard.py](../firmware/shrikefi/dashboard/verify_dashboard.py)); [shrikefi_dashboard.c](../firmware/shrikefi/shrikefi_dashboard.c) matches `ai_valid` and unassessed PM2.5 semantics.
5. **`compare_harness.c` INT8 Coverage (FIXED):** [compare_harness.c](../firmware/zynq/compare_harness.c) now prints the shipped MCU-INT8 column alongside the Rule Engine and FP32 reference across all 4 canonical scenarios.

### 10.2 Open Architectural & Training Items (v2.1 Scope)

1. **Unguarded `flood_score()` Warm-Weather False Positives:** Fixing `flood_score()` in `train_nn_risk_model.py` requires regenerating `nn_risk_model_trained.c.inc`, `nn_risk_model_int8.c.inc`, `nn_fpga_bram_image.h`, `nn_bram*.hex`, and rebuilding/reflashing the ForgeFPGA bitstream (`FPGA_bitstream_MCU.bin`), plus re-verifying `139 / 140` CLB fit in Renesas ForgeFPGA Workshop. Until a dedicated model retrain + bitstream rebuild is scheduled, Section 8 quantifies the exact false-positive rates transparently.
2. **Synthetic-Only Teacher Distillation & Heat Index Proxy:** `ctsi_score()` trains on a linear humidity proxy (`temp + 0.05*(RH-40)`) rather than NWS Rothfusz, and the MLP was trained solely on synthetic heuristic teacher scores rather than ICU outcomes.
3. **Missing-Feature Cross-Axis Leakage:** Substituting `pm25 = 0.0f` or `spo2 = 96.0f` perturbs the other dense-layer hazard outputs (Section 9).
4. **Hardware-in-the-Loop `nnbench` Capture Pending:** Physical ESP32-S3 MCU vs. ForgeFPGA SPI round-trip benchmark awaits board connection (Section 11).

---

## 11. Hardware-in-the-Loop (`nnbench`) Verification Checklist

Run these steps once the Vicharak ShrikeFi board is attached on USB serial (`COM4` / `COM5`):

1. **Flash Firmware:** In `firmware/shrikefi/`, run `idf.py -p COM4 build flash monitor`.
2. **Verify v2.0 FPGA Boot & BRAM CRC:** Confirm boot log shows `CMD 0xA0` magic `0x56`, version `0x20`, 968-byte BRAM upload (`CMD 0xB0`), and known-answer NPU self-test pass.
3. **Run `nnbench` in Serial Console:** Send `nnbench` (`main_shrikefi.c:3343`) and record:
   - `[NNBENCH] MCU_sw: n=10000 total_us=... per_call_us=...` (record exact ESP32-S3 µs + date into `PROJECT_CONTEXT.md` Section 7.1).
   - `[NNBENCH] FPGA_hw: ok=200/200 hw_cycles=6460 hw_us=129.20 spi_rtt_us=... max_diff=0.0000 wdt=OK`.
4. **Check `selftest` & `fpgahz`:** Confirm `50 MHz` internal oscillator estimate (`[FPGACLK]`) over >= 60 beats and verify `wdt=OK`.
5. **Verify Missing-PM2.5 Telemetry (`AIVALID=1, NNPOLL=-1.000`):** Disconnect PMS5003 TX/power, confirm `/status.json` publishes `nnpoll: -1.00`, `rpoll: "UNKNOWN"`, `nnsrc: "FPGA"`, and both dashboards render `--` (not `0.0%` or `-100.0%`).
