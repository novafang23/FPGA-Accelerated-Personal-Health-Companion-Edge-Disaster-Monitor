# Project VALOR — Physical Hardware & Finger Verification Checklist

This checklist separates every verification and calibration task that **cannot be completed offline** into two buckets:
1. **Board Only (USB connected — no finger required)**
2. **Board + Finger on MAX30102 & TMP117**

Everything else (53-subject PhysioNet BIDMC raw-PPG RTL + C waveform replay, v2.1 QAT neural network retrain, ForgeFPGA BRAM export, 3-way FP32/INT8/RTL parity audit, C firmware unit tests, headless Chrome dashboard tests, and ESP-IDF v5.5.5 build) is already verified offline without needing the board.

> [!IMPORTANT]
> **Zero ForgeFPGA Bitstream Rebuild Required for v2.1 Weights:** The compiled `SLG47910` bitstream ([`forgefpga_bitstream.h`](../firmware/shrikefi/forgefpga_bitstream.h), `755 / 1120` LUT5s, `139 / 140` CLBs, `443` FFs, `WNS +4.789 ns`) is weight-agnostic — ESP32-S3 uploads the new 944-byte v2.1 BRAM weight/bias/Sigmoid image (`BRAM0` 512 B + `BRAM1` 432 B) dynamically at boot over SPI `CMD 0xB0`. You only need to flash the ESP32-S3 firmware (`idf.py build flash monitor`).

---

## Part A — Board Connected Only (USB Serial, No Finger Needed)

Connect the Vicharak ShrikeFi board via USB-C and note its COM port (e.g., `COM4` or `COM5`).

### A1. Flash Firmware & Verify FPGA Boot + v2.1 BRAM Upload
```powershell
cd firmware\shrikefi
idf.py -p COM4 build flash monitor
```
Confirm the boot log reports:
- `ForgeFPGA SLG47910 bitstream programmed successfully over SPI!`
- `ForgeFPGA v2.0 Coprocessor detected (magic=0x56 ver=0x20); uploading 944B NN weights...`
- `ForgeFPGA v2.0 NPU ONLINE (BRAM0=512B + BRAM1=432B verified, hardware WDT armed)`
- All expected I2C sensors probe cleanly (`MAX30102 0x57`, `TMP117 0x48`, `BME280 0x76`, `MPU6050 0x68`, `SSD1306 0x3C`).

### A2. Capture On-Device ESP32-S3 vs. ForgeFPGA Benchmark (`nnbench`)
In the serial monitor, type:
```text
nnbench
```
Copy and save both output lines:
- `[NNBENCH] MCU_sw: n=10000 total_us=... per_call_us=...`
- `[NNBENCH] FPGA_hw: ok=200/200 hw_cycles=6460 hw_us=129.20 spi_rtt_us=... max_diff=0.0000 wdt=OK`

**What to update after capturing:** Record the exact ESP32-S3 `per_call_us` with the `YYYY-MM-DD` measurement date into [`docs/PROJECT_CONTEXT.md`](PROJECT_CONTEXT.md) Section 7.1 (replacing `not measured`), then run `python scripts/check_presentation_claims.py`.

### A3. Run Full Hardware Self-Test (`selftest`) & Oscillator Check (`fpgahz`)
In the serial monitor, run:
```text
selftest
```
Verify:
- I2C bus probe (`0x3C / 0x48 / 0x57 / 0x68 / 0x76`)
- PMS5003 UART1 frames (`J3`) and GNSS UART2 NMEA (`J4`) if attached
- Buzzer beep + `SW1` button press confirmation
- `[SELFTEST] FPGA v2.0 NPU: PASS (magic=0x56 ver=0x20 weights=OK wdt_tripped=NO)`

Check the FPGA internal 50 MHz ring oscillator drift (after 60+ beats or synthetic pulses) using `fpgahz` (`[FPGACLK]` log).

### A4. Verify Missing-PM2.5 Handling on Live Dashboards
1. Temporarily disconnect the PMS5003 (`J3` / UART1 TX).
2. Open [`valor_dashboard.html`](../firmware/shrikefi/dashboard/valor_dashboard.html) over Web Serial **or** connect to the SoftAP Wi-Fi (`http://192.168.4.1`).
3. Confirm `/status.json` emits `nnpoll: -1.00`, `rpoll: "UNKNOWN"`, `nnsrc: "FPGA"`, `nnus: 129.2`, `wdtok: true` and the Pollution Risk gauge renders `--` (`not assessed · PM2.5 sensor absent`), never `0.0%` or `-100.0%`.
4. Confirm the `#ml-backend` chip displays `FPGA NPU · 129.2 µs`.

### A5. Optional: Autonomous Hardware Watchdog Verification
1. Hold the ESP32-S3 reset button (`EN`/`RST`) for **> 3 seconds** while the FPGA remains powered.
2. Confirm blue LED `D12` (`FPGA PIN_7`) autonomously switches to a **~6 Hz distress strobe** (~2.52 s LFSR timeout).
3. Release reset; confirm the next boot clears the sticky flag via `CMD 0xA0`.

---

## Part B — Board + Your Finger on MAX30102 & TMP117

Keep your fingertip resting gently (do not press hard enough to blanch capillaries) over the MAX30102 optical window and TMP117 contact pad for **2–3 minutes**.

### B1. Live Biometric Acquisition & FPGA Crest Tracking
1. Confirm the dashboard transitions cleanly: `NO_FINGER` → `ACQUIRING` (no stale previous AI scores) → live `HR`, `SpO2`, `PI`, `SQI`, and after `>= 30` accepted beats (20 s minimum settle), live `RMSSD` + active `AIVALID=1` on `FPGA NPU · 129.2 µs`.
2. Confirm blue LED `D12` flashes once per systolic pulse crest and that removing your finger immediately returns all vitals and TinyML gauges to `--` / `AI IDLE`.
3. Cross-check resting `HR` against a finger-clip pulse oximeter or manual radial pulse count (target within ±3 BPM at rest).

### B2. Paced-Breathing Respiratory Rate Check (T3.5)
1. Place finger on MAX30102 and breathe smoothly at a metronome pace of **12 breaths/min** (5 s per breath) for 90 s, then **18 breaths/min** (3.3 s per breath) for 90 s.
2. Verify the dashboard `RR` card tracks within ±2–3 breaths/min once `RRCONF` locks and drops cleanly to `--` during motion artifact.

### B3. Single-Subject TMP117 Skin-to-Core Calibration Anchor
1. Measure your resting oral reference temperature with a digital oral thermometer (e.g., `36.7 °C`).
2. Hold your finger steadily on the TMP117 + MAX30102 pod for ~90 s until `SKINTEMP` stabilizes.
3. In the serial monitor, enter:
   ```text
   cal 36.7
   calstat
   ```
   Or run the guided capture script [`tools/calibrate_skin_single_subject.py`](../tools/calibrate_skin_single_subject.py) to persist the NVS offset and inspect skin-temperature stability.

### B4. Optical SpO2 Empirical R-Curve Calibration (Finger Cradle + Reference Oximeter)
1. Wear a calibrated commercial fingertip pulse oximeter on the adjacent finger of the same hand.
2. Capture 3–5 minutes of paired MAX30102 `RED/IR` ratio-of-ratios (`R`) and reference SpO2 readings (resting + mild breath-hold if comfortable).
3. Fit the updated quadratic/linear SpO2 coefficients using [`tools/fit_spo2_calibration.py`](../tools/fit_spo2_calibration.py) and update the calibration constants in [`firmware/core/spo2_estimator.c`](../firmware/core/spo2_estimator.c) if bias exceeds ±2%.

---

## Part C — Future Clinical / Multi-Subject Validation (Requires External Clinical Gear)

These items are **out of scope for a single-user desk check** and are documented transparently as open items:
1. **ECG Holter vs. PPG HRV/RMSSD Validation (T4.1):** Record simultaneous 3-lead ECG (≥ 500 Hz) and MAX30102 100 Hz PPG across rest + recovery to establish real-hardware RMSSD Bland-Altman limits of agreement (remembering our 100 Hz optical sample floor is 10 ms).
2. **Controlled Hypoxia / Multi-Skin-Tone SpO2 Study:** ISO 80601-2-61 requires a multi-subject desaturation study across Fitzpatrick skin types I–VI; single-subject resting checks only verify normoxic offset (`95–100%`).
3. **Environmental Stress Chamber / Field Co-Location:** Co-locate the PMS5003 + BME280 pod against a reference beta-attenuation particulate monitor (BAM) and NIST-traceable hygrometer across dry heat, humid monsoon, and winter smog conditions.
