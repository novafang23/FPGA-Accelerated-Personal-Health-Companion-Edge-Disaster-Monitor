# VALOR Bench Validation Runbook

This runbook defines the five hardware bench validation procedures for **VALOR** (Vicharak ShrikeFi + Rev 0 carrier) so every open hardware/calibration item in [PROJECT_CONTEXT.md](PROJECT_CONTEXT.md) §9 is backed by a repeatable CSV capture and an automated grading command.

> [!NOTE]
> **Scope & Regulatory Notice:** VALOR is a research and competition prototype, **not a medical device**. All bench procedures below use external reference instruments solely for engineering characterization and calibration verification.

---

## Prerequisites & Reference Instruments

- **Target Hardware:** ShrikeFi (ESP32-S3 + Renesas ForgeFPGA SLG47910V) on Rev 0 carrier or wired bench harness per [shrikefi_pinmap.h](../firmware/shrikefi/shrikefi_pinmap.h) and [MANUFACTURING_CHECKLIST.md](../hardware/pcb/rev0_carrier/fabrication_release/MANUFACTURING_CHECKLIST.md).
- **Python 3.11+ with `pyserial`:** Used by [capture_telemetry.py](../tools/capture_telemetry.py), [fit_spo2_calibration.py](../tools/fit_spo2_calibration.py), and [grade_bench.py](../tools/grade_bench.py).
- **Reference Instruments:**
  1. Clean outdoor ambient air (for PMS5003 recovery test) and dry low-pressure air duster.
  2. Commercial fingertip pulse oximeter (for SpO2 multi-point comparison).
  3. Chest-strap ECG HR monitor capable of beat-to-beat RR export, e.g., Polar H10 (for HR/HRV comparison).
  4. Oral thermometer (for optional skin-to-core session anchor checks).
  5. Inline USB-C voltage/current meter and digital multimeter (for power budget and rail checks).
- **Local Capture Directory:** Save raw bench CSVs under `bench/` (e.g. `bench/pm_clean.csv`). Do not commit raw personal capture CSVs to git.

---

## Summary of Procedures & Pass Criteria

| # | Bench Check | Capture Tool | Grader / Fitter | Pass Criterion | Status |
|---|---|---|---|---|---|
| 1 | PM2.5 clean-air check | `capture_telemetry.py --ref` | `grade_bench.py pm` | `0.0 <= PM25 < 35.0` µg/m³ within `60.0 s` of `REF=clean` | Pending hardware run |
| 2 | SpO2 multi-point calibration | `capture_telemetry.py --ref` | `fit_spo2_calibration.py` | `>= 20` aligned pairs, span `>= 6.0`%, fitted slope in `[15.0, 40.0]` | Pending hardware run |
| 3 | HR & HRV vs. chest strap | `capture_telemetry.py --ref` | `grade_bench.py hr` | HR MAE `<= 3.0 bpm`; RMSSD compared only on `>= 3 min` clean windows | Pending hardware run |
| 4 | Skin thermal state machine | `capture_telemetry.py` | `grade_bench.py skin` | `0` rows with `STABLE` while `\|rate_c_per_min\| > 0.5` °C/min | Pending hardware run |
| 5 | USB power budget (Rev 0) | `capture_telemetry.py --ref` | USB meter + serial log | VBUS `>= 4.75 V`, `3V3` within `3.30 V ± 5%`, zero brownout resets | Pending hardware run |

---

## Procedure 1: PM2.5 Clean-Air Check (`PM2.5` stuck at 400–470 µg/m³)

**Goal:** Determine whether elevated indoor readings (`400–470 µg/m³` with valid checksums) reflect genuine indoor particulate load or a fouled PMS5003 laser chamber.

### Setup
1. Connect PMS5003 to `J3` (`1=5V`, `2=GND`, `3=3V3`, `4=PMS_TX` GPIO18, `5=PMS_RX` GPIO14).
2. Verify `4.9–5.1 V` across `J3` pin 1 and pin 2 under fan load.
3. Run indoors for 5 minutes to establish baseline, then carry the powered unit outdoors into clean air and immediately press `Enter` and enter `clean` (recorded as `REF=clean`). Continue capturing for at least 90 seconds outdoors.

### Exact Commands
```powershell
# Capture 5 min indoor baseline + outdoor transition (type "clean" + Enter when stepping outside)
python tools/capture_telemetry.py --port COM4 --seconds 420 --out bench/pm_clean.csv --ref

# Grade clean-air recovery
python tools/grade_bench.py pm --csv bench/pm_clean.csv
```

### Pass Criterion & Remediation
- **Pass:** `grade_pm_clean_air()` returns `(True, t_below_35_s)` — `PM25` drops to `0.0 <= PM25 < 35.0` µg/m³ within `60.0 s` after the `REF=clean` marker (healthy units typically settle to `10–20 µg/m³` within `~30 s`).
- **If Failed:** Gently blow low-pressure dry air through the PMS5003 inlet/outlet vents and repeat the procedure. If `PM25` remains stuck near `400–470 µg/m³` with verified `5 V` supply, replace the PMS5003 optical module.

---

## Procedure 2: SpO2 Multi-Point Calibration Fit

**Goal:** Replace any unverified calibration assumptions in [spo2_engine.h](../firmware/core/spo2_engine.h) using a guarded least-squares fit (`SpO2 = intercept - slope * R`) against a commercial fingertip oximeter, compensating for reference averaging lag (`6.0 s` default).

### Setup
1. Place the ShrikeFi MAX30102 optical probe (`J2`, I2C `0x57`) on one hand and the reference fingertip pulse oximeter on the opposite hand.
2. Ensure firmware `[TELEMETRY]` emits the optical ratio column `R` alongside `SPO2`.
3. Keep the subject seated and comfortable. Collect `>= 20` paired `REF` readings across resting baseline and slow, supervised breath-holds (**stop immediately at any discomfort or dizziness**), achieving at least `6.0` percentage points of reference SpO2 span.
4. Type each reference oximeter reading and press `Enter` whenever the reference display updates (`--ref` attaches `REF=<value>` to the next `[TELEMETRY]` row).

### Exact Commands
```powershell
# Capture telemetry while entering fingertip reference SpO2 readings via --ref
python tools/capture_telemetry.py --port COM4 --seconds 300 --out bench/spo2_cal.csv --ref

# Fit SpO2 = intercept - slope * R with 6.0 s reference lag compensation
python tools/fit_spo2_calibration.py --csv bench/spo2_cal.csv --lag 6.0
```

### Pass Criterion
- **Pass:** [fit_spo2_calibration.py](../tools/fit_spo2_calibration.py) exits `0` and prints `#define SPO2_CAL_INTERCEPT ...` and `#define SPO2_CAL_SLOPE ...` without raising `ValueError`:
  - `>= 20` aligned `(R, REF)` pairs after `lag_s` shift,
  - `max(REF) - min(REF) >= 6.0` percentage points,
  - fitted `slope` within `[15.0, 40.0]`.
- Only update `SPO2_CAL_INTERCEPT` and `SPO2_CAL_SLOPE` in [spo2_engine.h](../firmware/core/spo2_engine.h) when `fit_spo2_calibration.py` accepts the fit.

---

## Procedure 3: HR & HRV vs. Chest Strap (`>= 3 min` Window)

**Goal:** Verify PPG heart-rate accuracy against an ECG chest strap across rest and post-exercise recovery, and bound HRV (`RMSSD`) comparisons to clean captures of at least 3 minutes (10 ms IBI quantization from the 100 Hz PPG stream).

### Setup
1. Fit the ECG chest strap (e.g., Polar H10 with RR export enabled) and the MAX30102 probe (`J2`).
2. Run two separate 5-minute (`300 s`) captures:
   - **Rest:** Subject seated quietly for 5 minutes.
   - **Post-exercise recovery:** Immediately after light exercise (e.g., brisk stair climb or squats), sit quietly and record for 5 minutes.
3. During each capture, enter chest-strap HR readings via `--ref` at regular intervals (e.g., every 10–15 s) or merge time-aligned chest-strap HR into the `REF` column of the CSV.

### Exact Commands
```powershell
# 5 min seated rest
python tools/capture_telemetry.py --port COM4 --seconds 300 --out bench/hr_rest.csv --ref

# 5 min post-exercise recovery
python tools/capture_telemetry.py --port COM4 --seconds 300 --out bench/hr_exercise.csv --ref

# Grade HR Mean Absolute Error against REF
python tools/grade_bench.py hr --csv bench/hr_rest.csv --max-mae 3.0
python tools/grade_bench.py hr --csv bench/hr_exercise.csv --max-mae 3.0
```

### Pass Criterion
- **HR:** `grade_hr()` reports `MAE <= 3.0 bpm` on both rest and post-exercise sessions (`exit code 0`).
- **HRV (`RMSSD`):** Compare device `RMSSD` against chest-strap RR-derived RMSSD **only** across continuous clean segments of `>= 3 minutes` (`>= 180 s`, `SQI >= 0.70`, no motion drop-outs). Never evaluate or demo HRV from 15 s captures.

---

## Procedure 4: Skin Thermal State Machine (`skin_thermal`)

**Goal:** Confirm [skin_thermal.h](../firmware/core/skin_thermal.h) never reports `STABLE` during initial contact settling (`12 s` settle + `12` ring samples) or during rapid skin warming/cooling, and transitions to `STABLE` within `~20 s` once a thermal plateau is reached.

### Setup
1. Ensure TMP117 is connected at I2C `0x48` (`J2`).
2. Run two sessions using a thermal-capable telemetry stream (columns `SKINSTATE` / `state` / `skintherm` and `rate_c_per_min` / `SKINRATE` / `skinrate` — either via `[TELEMETRY]` fields or `/status.json` logging):
   - **Cold-hand to warm-hand transient:** Chill fingertips slightly (e.g., cool pack or cold water dried thoroughly), place on probe, allow finger to rewarm for ~60–90 s, then hold steady for 40 s.
   - **Warm-hand steady contact:** Place warm, dry fingertip on probe and hold steady for 90 s.
3. Optionally cross-check serial `calstat` output during settling (`settled=no` while warming, `settled=yes` after plateau).

### Exact Commands
```powershell
# Capture cold-to-warm and steady sessions
python tools/capture_telemetry.py --port COM4 --seconds 150 --out bench/skin_cold_warm.csv
python tools/capture_telemetry.py --port COM4 --seconds 90 --out bench/skin_warm_steady.csv

# Grade thermal state consistency
python tools/grade_bench.py skin --csv bench/skin_cold_warm.csv
python tools/grade_bench.py skin --csv bench/skin_warm_steady.csv
```

### Pass Criterion
- **Pass:** `grade_skin_states()` returns `passed=True` (`0` violations where state is `STABLE` while `|rate_c_per_min| > 0.5 °C/min`), `UNKNOWN` covers the initial settle period before `12` valid ring samples accumulate, and `STABLE` is reached within `<= 20 s` after entering a `±0.05 °C` plateau.

---

## Procedure 5: USB Power Budget (Rev 0 Carrier)

**Goal:** Measure steady-state and peak USB-C power draw across operating modes on the Rev 0 carrier and confirm rail stability without brownouts.

> [!NOTE]
> Battery operation, LiPo charger thermal behavior, and off-state drain are **out of scope** for the Rev 0 carrier (which is USB-powered by design). Wearable battery power-path design and LiPo notes live in [VALOR_WEARABLE_PCB_DESIGN_GUIDE.md](VALOR_WEARABLE_PCB_DESIGN_GUIDE.md).

### Setup
1. Place an inline USB-C power meter between the USB power source and the ShrikeFi USB-C port.
2. Connect all Rev 0 modules (`J2` MAX30102/TMP117, `J3` PMS5003, `J4` GNSS, `J5` OLED, `J6` BME280, `J7` MPU6050).
3. Step through three operating regimes while capturing serial output and logging meter readings (e.g., `idle_520mW`, `fan_980mW`, `buzzer_1350mW`) via `--ref`:
   - **Idle / SoftAP + OLED + I2C polling** (PMS5003 standby / no buzzer).
   - **PMS5003 laser + fan active** (`J3` 5 V load active).
   - **Alarm active (`BZ1` TMB12A05 buzzer on)** via SOS test (`selftest` buzzer chirp or alarm trigger).
4. Simultaneously probe `3V3` and `5V` test points on `JA.2`/`JA.1` (relative to `JA.3` `GND`) with a multimeter during peak load.

### Exact Command
```powershell
# Log serial health and annotate power-meter readings for idle, fan_on, and buzzer_on states
python tools/capture_telemetry.py --port COM4 --seconds 180 --out bench/power_budget.csv --ref
```

### Pass Criterion
- **VBUS (`5V` rail):** Remains `>= 4.75 V` (`4.9–5.1 V` nominal) across idle, PMS5003 fan active, and buzzer active phases.
- **Logic Rail (`3V3`):** Remains within `3.30 V ± 5%` (`3.135–3.465 V`) on all 3.3 V headers (`J2`, `J4`, `J5`, `J6`, `J7`).
- **Total Current & Stability:** Peak current remains within the USB supply rating (`<= 500 mA` for USB 2.0 host ports or `<= 900 mA` for USB 3.0 / dedicated 5 V adapter) with **zero** brownout resets or FPGA SPI drop-outs in the captured serial log.

---

## Recorded Bench Results

Record completed run dates, raw values, and pass/fail verdicts below and mirror verified outcomes into [PROJECT_CONTEXT.md](PROJECT_CONTEXT.md) §9.

| Procedure | Date | Measured Summary | Result |
|---|---|---|---|
| 1. PM2.5 clean-air check | — | *Pending hardware run* | Pending |
| 2. SpO2 multi-point fit | — | *Pending hardware run* | Pending |
| 3. HR/HRV vs. chest strap | — | *Pending hardware run* | Pending |
| 4. Skin thermal states | — | *Pending hardware run* | Pending |
| 5. USB power budget | — | *Pending hardware run* | Pending |
