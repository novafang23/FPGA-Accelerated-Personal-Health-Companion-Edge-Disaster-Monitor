# VALOR — Complete Project Context (A→Z)

**Read this first. It is the single source of truth for the project.**
Everything an agent or engineer needs to work on this repo without reading the
whole history is here: hardware, pin maps, connector pinouts, firmware
architecture, algorithms, published numbers, build/flash/test procedures, API
contracts, and the honest list of what is *not* verified.

| | |
|---|---|
| Project | SIH26181 — **VALOR** (Vital and Atmospheric Logic for Offline Rescue) |
| Repo | `FPGA-Accelerated-Personal-Health-Companion-Edge-Disaster-Monitor` |
| Branch | `main` |
| What it is | Offline, wearable, multi-hazard health + environment monitor for first responders, evacuees, industrial workers |
| Status | Bench prototype working end-to-end. Wearable PCB is **design intent only** (not fabricated): Rev A = **44 mm wrist watch**, 40 × 38 mm board: ESP32-S3-WROOM-1U **plus a bare SLG47910V (`STQFN-24`)** placed on-board |
| Regulatory | **Not a medical device.** Research / competition prototype |

---

## 1. Architecture in one picture

```
        MAX30102 (PPG, I2C 0x57)          TMP117 (skin, I2C 0x48)
        BME280   (env, I2C 0x76)          MPU6050 (IMU, I2C 0x68)
        PMS5003  (PM2.5, UART1)           GNSS    (NMEA, UART2)
                    │                            │
                    ▼                            ▼
   ┌──────────────────────────────┐   ┌───────────────────────────────┐
   │ ESP32-S3 Core 0              │   │ ESP32-S3 Core 1               │
   │  • PPG streaming @100 Hz     │   │  • env/IMU/GNSS/PM polling    │
   │  • SQI + motion gating       │   │  • mNEWS2 triage              │
   │  • IBI pipeline / HR / HRV   │   │  • INT8 TinyML risk model     │
   └───────────┬──────────────────┘   │  • OLED UI                    │
               │ SPI2 @1 MHz          │  • SoftAP HTTP server         │
               ▼                      └───────────────────────────────┘
   ┌──────────────────────────────┐                  ▲
   │ Renesas ForgeFPGA SLG47910V  │                  │ mutex-protected
   │  • 8-tap MAF + systolic FSM  │                  │ shared state
   │  • Constant-time INT8 NPU    │──────────────────┘
   │    (6→24→16→3, 2× BRAM)      │
   │  • Autonomous ~2.52 s WDT    │
   │  139/140 CLBs, 50 MHz OSC    │
   └──────────────────────────────┘
```

**Why the FPGA exists:** FreeRTOS tick jitter (5 ms at `CONFIG_FREERTOS_HZ=200`)
plus Wi-Fi/flash-cache interrupts make software peak detection non-deterministic.
The FPGA detects systolic crests in hardware so the *quantisation* is fixed at the
sample period. It does **not** give sub-sample timing — see §7.2.

---

## 2. Hardware

### 2.1 Boards

| Role | Part | Notes |
|---|---|---|
| Active target | Vicharak **ShrikeFi** — ESP32-S3 + Renesas ForgeFPGA SLG47910V | The board everything runs on today |
| Verified baseline | Xilinx **Zynq-7000** `xc7z020clg400-1` | RTL parity target, Vivado ML 2022.2 OOC synthesis |
| MCU module | **ESP32-S3-WROOM-1-N8R2** | 8 MB flash, 2 MB PSRAM, PCB antenna, 25.5×18.0 mm |
| FPGA | **SLG47910V** | 1120 5-input LUTs, 140 CLBs, 50 MHz internal ring oscillator, **24-pin `STQFN-24` (2.5 × 2.5 mm, 0.4 mm pitch)** (`package="26"` in `hardware/shrikefi/forgefpga_project/FPGA-SHRIKE.ffpga`), dual-supply (`1.1 V VDDC` on `PIN_22` + `3.3 V VDDIO` on `PIN_21`, `GND` on `PIN_12`), PCF pins `16, 17, 18, 19, 7` |

### 2.2 Voltage rules (non-negotiable)

- ESP32-S3 and ForgeFPGA I/O are **3.3 V only**. Never apply 5 V to a GPIO, SPI
  or I2C line.
- 5 V exists **only** on USB VBUS and the PMS5003 supply pin.
- All FPGA I/O is 3.3 V maximum; exceeding it damages the part.

### 2.3 ESP32-S3 pin map

Authoritative source: `firmware/shrikefi/shrikefi_pinmap.h`. This table must never
diverge from that header.

| GPIO | Net | Direction | Connects to | Function |
|---|---|---|---|---|
| 1 | `I2C_SDA` | bidi | all I2C devices | shared serial data |
| 2 | `I2C_SCL` | out | all I2C devices | 100 kHz clock |
| 4 | `BUZZER_OUT` | out | buzzer driver FET gate | alarm |
| 5 | `SOS_CANCEL` | in | SOS button to GND | active-low, internal pull-up |
| 8 | `FPGA_EN` | out | FPGA enable/reset | boot-mode latch |
| 9 | `FPGA_PWR` | out | FPGA power switch | boot-mode latch |
| 10 | `SPI_SS_N` | out | FPGA `PIN_17` | active-low chip select |
| 11 | `SPI_MOSI` | out | FPGA `PIN_18` | MCU → FPGA samples |
| 12 | `SPI_SCK` | out | FPGA `PIN_16` | 1 MHz runtime / 16 MHz flash |
| 13 | `SPI_MISO` | in | FPGA `PIN_19` | `{beat, filtered[6:0]}` + IBI |
| 14 | `PMS_RX` | in | PMS5003 `TX` (pin 5) | UART1 RX, 9600 8N1 |
| 16 | `GPS_RX` | in | GNSS `TXD` | UART2 RX, 9600 8N1 |
| 17 | `GPS_TX` | out | GNSS `RXD` | UART2 TX |
| 18 | `PMS_TX` | out | PMS5003 `RX` (pin 4) | UART1 TX (optional) |
| 19 / 20 | `USB_D-` / `USB_D+` | bidi | USB-C | native USB JTAG/CDC |
| EN | `MCU_RESET` | in | reset button + RC | 10 kΩ pull-up, 1 µF to GND |

⚠️ **Note on EN/PWR naming:** Vicharak's documentation lists `EN=GPIO9, PWR=GPIO8`;
this repo uses the reverse names (`PIN_FPGA_PWR 9`, `PIN_FPGA_EN 8`). The header
documents this explicitly. Verify against your own wiring before flashing.

⚠️ **Strapping pins:** GPIO 0, 3, 45, 46 are sampled at reset. Do not attach
sensors, pull-ups or test loads to them.

⚠️ `PIN_MAX30102_INT` is **-1**: the MAX30102 interrupt is not routed. The driver
still writes `INT_ENABLE_1 = 0x40` (FIFO almost-full) but firmware polls.

### 2.4 I2C bus

| Address | Device | Notes |
|---|---|---|
| `0x3C` | SSD1306 OLED 128×64 | alt `0x3D` if ADDR high |
| `0x48` | TMP117 clinical skin temperature | `ADD0`→GND; ±0.1 °C class, 1/128 °C LSB |
| `0x57` | MAX30102 PPG (Red + IR) | part ID `0x15` |
| `0x68` | MPU6050 6-axis IMU | `AD0`→GND |
| `0x76` | BME280 env (T/P/RH) | `SDO`→GND |

Bus runs at **100 kHz** on GPIO1/2. Pull-ups 3.3 kΩ to 3.3 V.
MAX30102 core supply is **1.8 V** with `VLED+` at 3.3 V — a bare-IC design needs a
1.8 V rail plus an I2C level translator (see `docs/VALOR_WEARABLE_PCB_DESIGN_GUIDE.md`).

### 2.5 ForgeFPGA SPI link (`SLG47910V` `STQFN-24`)

Package: **24-pin `STQFN-24` (2.5 × 2.5 mm, 0.4 mm pitch)** (`SLG47910V`, `package="26"` in `hardware/shrikefi/forgefpga_project/FPGA-SHRIKE.ffpga`, constrained by `hardware/shrikefi/forgefpga_pins.pcf`).
Power rails: **`1.1 V VDDC` (`PIN_22`)** + **`3.3 V VDDIO` (`PIN_21`)**, **`GND` (`PIN_12`)**. Exact `PCF` signal pins: **`16, 17, 18, 19, 7`**.

| Signal | MCU | FPGA `STQFN-24` pin | Notes |
|---|---|---|---|
| SCK | GPIO12 | `PIN_16` (`GPIO3_IN`) | 1 MHz runtime, 16 MHz during bitstream load |
| SS_n | GPIO10 | `PIN_17` (`GPIO4_IN`) | driven manually per transaction |
| MOSI | GPIO11 | `PIN_18` (`GPIO5_IN`) | 8-bit optical sample |
| MISO | GPIO13 | `PIN_19` (`GPIO6_OUT` / `PIN_19_OE`) | bit7 = beat, bits[6:0] = filtered sample |
| Beat LED | — | `PIN_7` (`led_user` / `GPIO16_OUT`) | flashes on every crest |
| VDDIO | — | `PIN_21` | `3.3 V` I/O supply (`+3V3_FPGA`) |
| VDDC | — | `PIN_22` | `1.1 V` core supply (`+1V1_FPGA_CORE` via `TLV70011DCKR` LDO) |
| GND | — | `PIN_12` | ground return |
| OSC_EN | — | tied high (internal) | runs from internal 50 MHz oscillator |

SPI mode 0. The bitstream is loaded over **this same bus** at every boot.
`docs/reference/shrike_board/Web_FPGA_programmer.ino` is the original Vicharak
reference sequence the firmware mirrors.

### 2.6 External connector pinouts & Rev 0 Carrier (`hardware/pcb/rev0_carrier/valor-rev-0-carrier.kicad_sch`)

**PMS5003 (`J3`) — 8-pin 1.25 mm JST-GH.** Logic is 3.3 V; fan and laser need **5 V**.

| Pin | Function | Connect to |
|---|---|---|
| 1 | **VCC (5 V)** | 5 V / VBUS |
| 2 | **GND** | GND |
| 3 | `SET` mode select | 3.3 V or floating (normal run) |
| 4 | `RX` | ESP32 GPIO18 (`PMS_TX`, optional) |
| 5 | `TX` | ESP32 GPIO14 (`PMS_RX`) |
| 6 | `RESET` | leave open (low = reset) |
| 7, 8 | NC | leave open |

9600 8N1. Measure 5 V between **pin 1 and pin 2** (expect ~4.9–5.1 V under load).

**Rev 0 Plug-and-Play Carrier Module Header Pin Orders (`hardware/pcb/rev0_carrier/valor-rev-0-carrier.kicad_sch`):**

- **`J2` PPG + Skin Temp Pod (`MAX30102/MAX30101 + TMP117`, 4-pin JST-SH):** `1=3V3, 2=GND, 3=SCL (GPIO2), 4=SDA (GPIO1)`.
- **`J4` GPS (`GY-GPSU3-NEO` u-blox NEO-M8N breakout; Quectel L89-HS compatible, 4-pin 2.54 mm female socket):** `1=VCC (3V3), 2=RX (connected to ESP32 GPS_TX / GPIO17), 3=TX (connected to ESP32 GPS_RX / GPIO16), 4=GND`. NMEA-0183 at 9600.
- **`J5` OLED (`SSD1306` 4-pin I2C module, 2.54 mm female socket):** `1=GND, 2=VCC (3V3), 3=SCL (GPIO2), 4=SDA (GPIO1)`. (A bare 14-pin panel needs an SSD1306 die plus charge pump and is a separate design.)
- **`J6` BME280 (`GYBMEP` 4-pin I2C `0x76` module, 2.54 mm female socket):** `1=VIN (3V3), 2=GND, 3=SCL (GPIO2), 4=SDA (GPIO1)`.
- **`J7` MPU6050 (`GY-521` 4-pin I2C `0x68` module, 2.54 mm female socket):** `1=VCC (3V3), 2=GND, 3=SCL (GPIO2), 4=SDA (GPIO1)`.
- **`JA` / `JB` ShrikeFi 19-pin female sockets & `BZ1` (`TMB12A05` 5 V Active Magnetic Buzzer + `R6` `2.2 kΩ` parallel bleed + `D1` `1N4148WS` + `Q1` `AO3400A`):** verified by `hardware/pcb/rev0_carrier/verify_rev0_schematic.py`.

### 2.7 Power (bench prototype)

Single-cell LiPo → MCP73831 charger → DW01A + FS8205A protection →
AP2112K-3.3 LDO → 3.3 V rail. USB-C 5 V feeds the charger and the PM sensor.
Partition offsets and NVS survive reflashing, so Wi-Fi credentials persist.

### 2.8 ESP32-S3 configuration (`firmware/shrikefi/sdkconfig.defaults`)

```
CONFIG_ESPTOOLPY_FLASHSIZE_8MB=y
CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ=160
CONFIG_FREERTOS_HZ=200
CONFIG_ESP_WIFI_TASK_PINNED_TO_CORE_1=y
CONFIG_PARTITION_TABLE_CUSTOM=y   (partitions.csv)
```
`sdkconfig` itself is **not tracked** (correct IDF practice); a fresh clone
regenerates it from `sdkconfig.defaults`, which carries `CONFIG_IDF_TARGET="esp32s3"`.

Partition table: `nvs 0x9000/0x6000`, `phy_init 0xF000/0x1000`,
`factory 0x10000/0x700000` (7 MB app partition on 8 MB flash).

---

## 3. FPGA design

### 3.1 RTL

| File | Contents |
|---|---|
| `hardware/common/moving_average_8tap.v` | 8-tap running-sum boxcar, O(1), zero DSP |
| `hardware/common/ppg_peak_detector.v` | 4-state systolic crest FSM + refractory + configurable `TICK_SHIFT` prescaler (`16` on ForgeFPGA, `0` on Zynq) |
| `hardware/common/nn_int8_accelerator.v` | Constant-time `6→24→16→3` INT8 TinyML NPU (0 DSP, 0 FPU, exact `6,460` cycles = `129.20 µs` @ 50 MHz, 2× BRAM + 64×8 LUTRAM) |
| `hardware/common/sync_dpram_512x8.v` | Portable 512×8 synchronous dual-port BRAM model (active-LOW polarity matching SLG47910) |
| `hardware/shrikefi/forgefpga_ppg_top.v` | ShrikeFi v2.0 3-in-1 top (SPI v2.0 router + PPG DSP + INT8 NPU + 4-bit LFSR watchdog); vendor flat source is generated via `gen_flat_source.py` |
| `hardware/zynq/axi_ppg_accelerator.v` | AXI4-Lite wrapper for the Zynq baseline |
| `hardware/shrikefi/spi_target.v` | Mode 0 SPI slave with 2-stage SCK/SS/MOSI CDC synchronizers |

⚠️ **Generated flat source:** the Renesas vendor toolchain compiles
`hardware/shrikefi/forgefpga_project/ffpga/src/forgefpga_ppg_top.v`, generated
from `hardware/shrikefi/forgefpga_ppg_top.v` + `hardware/common/*.v` by
`python hardware/shrikefi/gen_flat_source.py`. CI fails if they drift.

### 3.2 Crest detection & v2.0 SPI command router

- Arm requires `sample_in >= reg_threshold` (default `120`, runtime-programmable via `CMD 0xD0`).
- `crest_fall_min = (peak_val > 48) ? (peak_val >> 2) : 6` → a 25 % drop from the
  running peak to reject dicrotic notches.
- `first_beat_seen` suppresses the first crest after reset so no spurious interval
  is emitted.
- ForgeFPGA v2.0 uses `TICK_SHIFT=16` (1.31 ms/tick, 5.37 s range with wrap saturation) sharing one 28-bit `sys_cnt` prescaler with the 4-bit LFSR watchdog (`15 × 167.8 ms = 2.52 s` timeout → autonomous ~6 Hz fault strobe on LED `D12`).
- CS-framed SPI v2.0 commands (`0xA0` status/magic `0x56`/`0x20`, `0xB0` BRAM burst write, `0xC0` NPU trigger, `0xC1` NPU result + cycle count + XOR-CRC, `0xD0` threshold) coexist cleanly with legacy 1-byte PPG samples and 5-byte `0xC3` IBI bursts.

### 3.3 Published fit (2026-12-05, VALOR v2.0 current)

| Resource | Value |
|---|---|
| CLB LUT5s | **755 / 1120 (67.41 %)** (`691` logic + `64` distributed LUTRAM, `0` SRL16E) |
| FFs | **443** (392 CLB + 51 IOB) |
| CLBs | **139 / 140 (99.29 %)** — 1 free, **the binding constraint** |
| Hard 4k BRAMs / PLLs | **2 / 8** (North bank `BRAM0` + `BRAM1`), **0 / 1** PLL (uses internal 50 MHz OSC) |
| Timing @ 50 MHz | **WNS +4.789 ns**, TNS 0, 0 failing endpoints of 1,840 |
| Achievable Fmax | **65.746 MHz** |

Evidence: `hardware/shrikefi/synthesis_evidence/` (`resource_utilization_v2_npu_2026-12-05.log` and `timing_summary_v2_npu_2026-12-05.log`). Read its README for the full superseded fit history (342 → 363 → 362 → 535 → 515 → 533 → 755 LUT5s).

**CLB occupancy (`139 / 140`), not raw LUT count, is the binding limit.** Five RTL area-optimization passes (shared 20-bit commutative ALU, preloaded rounding, zero-adder Sigmoid & LUTRAM addressing, unified prescaler, 1-LUT2 LFSR watchdog) shrunk synthesis from 1,590 cells / 83 `CARRY4` to 933 cells / 35 `CARRY4` so the full 3-in-1 coprocessor fits with 1 CLB spare. Assume any further RTL addition requires a fitter run before claiming it fits.

### 3.4 Zynq baseline (verified, do not misstate)

`xc7z020clg400-1`, Vivado ML 2022.2 OOC: **185 LUT, 16 LUTRAM, 266 FF, 0 DSP48,
0 BRAM**, WNS +5.603 ns, WHS +0.184 ns, **Fmax 69.45 MHz** against a 50 MHz
target. Testbench `hardware/zynq/tb_ppg_system.v` — 6/6 self-checking tests.

### 3.5 Boot / configuration sequence

1. Drive `PWR`/`EN` through the boot-mode latch.
2. Stream `FPGA_bitstream_MCU.bin` (**46,408 bytes**) over SPI2 at 16 MHz in
   256-byte chunks. Nothing is read back, so this call cannot confirm delivery and
   failure is non-fatal.
3. Runtime v2.0 handshake: send `CMD 0xA0`, confirm magic `0x56` (`'V'`) and
   version `0x20`, stream the 944-byte BRAM weight/Sigmoid image (`CMD 0xB0`,
   `BRAM0` 512 B + `BRAM1` 432 B), and confirm `weights_loaded = 1`. Because the
   bitstream is weight-agnostic, v2.1 QAT weight upgrades require no bitstream rebuild.
4. Regenerate and verify derived artefacts with:
   `python firmware/core/export_fpga_nn_weights.py --check`,
   `python hardware/shrikefi/gen_flat_source.py --check`, and
   `python hardware/shrikefi/convert_bitstream.py --check`. All three must pass
   before a fit or a flash is meaningful.

---

## 4. Firmware

### 4.1 Task / core map

| Task | Core | Prio | Stack | Job |
|---|---|---|---|---|
| `PPG_Accel` | 0 | 5 | 7168 | 100 Hz sample stream, FPGA SPI, SQI, IBI, HR/HRV |
| `Risk_Monitor` | 1 | 2 | 10240 | clinical engine, TinyML, status publish, OLED |
| `PMS5003_UART` | 1 | 3 | 4096 | PM frames |
| `GPS_UART` | 1 | 3 | 4096 | NMEA |
| `IMU_Monitor` | 1 | 3 | 4096 | motion / fall |
| `CAL_Console` | 1 | 1 | 4096 | serial calibration commands |
| HTTP server | 1 | — | — | SoftAP dashboard + JSON |

Wi-Fi is pinned to Core 1 specifically to protect Core 0's PPG timing.

### 4.2 Source layout

```
firmware/core/           portable logic (also compiled on the host)
  disaster_risk_engine.c   rule engine, NEWS2, Moran PSI, PM2.5 strain, cyclone
  clinical_vitals_engine.c NEWS2 scoring, plausibility gates
  hrv_analysis.c           RMSSD / IBI windowing
  spo2_engine.c            R/ratio → SpO2, moving-average filtering
  ppg_sqi.c                signal quality index (Elgarten/Karlen style)
  ppg_respiratory_rate.c   RSA-based RR (Charlton 2018)
  ppg_baseline_rr.c        personal RR baseline
  pm25_correction.c        EPA/Barkjohn + AirGradient PMS5003 correction
  pm25_aqi_avg.c           24 h PM2.5 mean (12 h floor)
  pressure_trend.c         barometric rate → cyclone risk
  skin_thermal.c           peripheral thermal state machine
  nn_risk_model.c          FP32 MLP
  nn_risk_model_int8.c     INT8 quantised MLP (the one deployed)
firmware/shrikefi/       ESP32-specific
  main_shrikefi.c          app_main, all tasks, PPG pipeline, host test
  shrikefi_pinmap.h        THE pin map
  shrikefi_link_driver.c   FPGA SPI + bitstream load
  max30102.c bme280.c tmp117.c mpu6050.c pms5003.c gnss_nmea.c
  web_status.c/.h          SoftAP, all HTTP routes, status JSON
  skin_calib.c/.h          per-session core offset (+NVS persistence)
  dashboard/valor_dashboard.html   the dashboard (gzipped into firmware)
  valor_dashboard_gz.h     generated: dashboard gzip byte array
```

### 4.3 PPG data flow (Core 0, 100 Hz)

1. MAX30102 FIFO → 18-bit Red + IR.
2. `max30102_scale_to_8bit_ch()` normalises IR to an 8-bit sample centred on 120.
3. A 32-sample (320 ms) boxcar smooths it — the FPGA's own 8 taps are only 80 ms
   wide at 100 Hz, which was too narrow and let the dicrotic notch split beats.
4. Sample goes to the FPGA over SPI; MISO returns `{beat, filtered[6:0]}`.
5. A beat latches a µs timer; the IBI pipeline filters intervals, and
   `IBI >= 10` valid intervals arms the risk engines.
6. Contact gate: `IR > 60,000` counts (empty shroud ≈ 18,000; finger 120k–185k).
   The gate keys on **absolute light budget only** — ratios are not usable on this
   hardware (with a finger, Red actually reads *higher* than IR).

### 4.4 Measured live example

```
[TELEMETRY] HR=89.6,SPO2=98.2,RMSSD=47.0,TEMP=27.4,HUM=58.5,PM25=394.8,
            RR=0.0,SQI=0.80,PI=0.98,HRVN=206,PMRAW=381.5,PMCONF=OK,SKINTEMP=33.7
[TRIAGE] NEWS2=1,LEVEL=1,FLAGS=0x00,RISK=CRITICAL,PSI=0.89,AHA=0.50,AIVALID=1
```

### 4.5 Serial console commands

| Command | Effect |
|---|---|
| `cal <oral_ref_C>` | anchor the current skin reading to a reference thermometer |
| `calstat` | print skin temp, thermal state, settled flag, stored calibration |
| `selftest` | probe required I2C devices (OLED, MAX30102, MPU6050, BME280; TMP117 optional), listen for PMS5003/GNSS frames, chirp buzzer, check SW1 SOS button |
| `nnbench` | benchmark both the ForgeFPGA hardware NPU (exact 6,460 cycles + SPI round-trip) and MCU `nn_predict_int8()` with `esp_timer_get_time()`, printing parity and microseconds |

`/cal` refuses unless `skin_thermal` reports `STABLE`.

---

## 5. Clinical and risk logic

### 5.1 mNEWS2 triage

Royal College of Physicians NEWS2, modified for the available sensors.
`LEVEL` 0 normal → 3 critical. **The temperature row is deliberately withheld at
0** because NEWS2 defines it on core/tympanic values and a healthy fingertip
(30–34 °C) would score +3 hypothermia on every well subject.

### 5.2 Moran Physiological Strain Index (PSI)

Moran et al. (1998), scale 0–10. Implemented in `disaster_risk_engine.c`.

```
PSI = 5·(T_core − 37.0)/(39.5 − 37.0) + 5·(HR − 70)/(180 − 70)
```
Simplifies to **2 PSI points per °C** of core temperature. Constants:
`PSI_T_CORE_REST_C 37.0`, `PSI_T_CORE_LIMIT_C 39.5`, `PSI_HR_REST_BPM 70`,
`PSI_HR_LIMIT_BPM 180`, valid core band 30–45 °C.

**Two provenances, and the device publishes which one it used** (`psisrc`):

| `psisrc` | Meaning |
|---|---|
| `CORE` | TMP117 anchored to a reference this session, periphery `STABLE`, core in band |
| `EST` | heart-rate + ambient heuristic (fallback) |
| `NONE` | not computable this cycle |

A raw fingertip is **never** promoted to core — 30–34 °C would report calm during
real heat illness. A unit test asserts that comparison.

Known limitation: the heuristic's thermal term is conservative (50 °C ambient at
rest scores only ~1.13/10), so PSI is in practice heart-rate dominated. The acute
heat signal is carried by the Steadman heat-index card.

### 5.3 PM2.5 autonomic strain

**A project heuristic motivated by** the AHA statement (Brook et al., *Circulation*
2010) — the AHA does **not** define this formula or its weights. Never describe it
as an "AHA formula".

```
pm_factor       = clamp((PM2.5 − 15)/(150 − 15), 0, 1)
hrv_suppression = clamp((35 − RMSSD)/(35 − 5), 0, 1)
strain          = 0.5·pm_factor + 0.5·hrv_suppression
                  + 0.25·clamp((PM2.5−35)/115,0,1)·hrv_suppression
```

### 5.4 Other indices

- **Heat:** NOAA Steadman/Rothfusz heat index → category.
- **PM correction:** EPA/Barkjohn (2021) + AirGradient PMS5003 "atm" equations on
  a 60 s mean, with a confidence code (`OK`, `DUST`, `HUMID`, `RANGE`, `NODATA`,
  `SETTLING`). Published nRMSE 79 %→38 %, MAE 7→3 µg/m³; **inherited from the
  literature, not locally validated** (no reference instrument).
- **Cyclone:** barometric **rate of fall** (hPa/hr) plus absolute drop; requires
  both. A short window yields `RISK_UNKNOWN`, never `NORMAL`.
- **Cold/flood:** heuristic exposure estimate, explicitly not the Moran Cold Strain
  Index.
- **Fall:** MPU6050 kinematic FSM.

### 5.5 Skin temperature

Source is **TMP117 only**. There is no die-based estimator any more
(`skin_estimate.c` was deleted 2026-11-02). If the probe does not answer, no value
is published — never an estimate dressed as a measurement.

`skin_thermal.c` is a peripheral **state machine**, not an estimator:
`UNKNOWN / STABLE / COOLING / REWARMING / VASOCONSTRICTED`. Key constants: 12 s
settle, `|dT/dt| < 0.15 °C/min` → STABLE, ≤ −0.35 → COOLING, ≥ +0.50 → REWARMING,
29 °C absolute vasoconstriction floor, 35 % ambient coupling.

`skin_calib.c` provides a per-session core offset (core = skin + offset):

| Rule | Value |
|---|---|
| Accepts skin in | 20 – 42 °C |
| Accepts reference in | 30 – 43 °C |
| Accepts offset in | −2 … +12 °C |
| Validity | 4 hours |
| Invalidated by | > 3 °C skin drift from the calibration point |
| Persistence | **NVS** (`skincal` + `devclk` keys), survives reboot/reflash |

Typical measured pair: skin 33.7 °C, oral 36.8 °C → offset ≈ 3.1 °C.

⚠️ **The plateau depends on placement.** Measured 33.7 °C in one session and
33.1 °C in another with the same person — over half a degree, i.e. ~1 PSI. A
single-point additive offset is only valid for similar contact.

---

## 6. Web interface and API

SoftAP: SSID **`VALOR-0081`**, password **`valorhealth`**, `http://192.168.4.1`.
A 4-digit control PIN is generated per boot, shown on the OLED, and logged.

| Route | Purpose |
|---|---|
| `/` | light status page |
| `/desktop` | full dashboard (gzipped into firmware) |
| `/status.json` | the status snapshot (see below) |
| `/cal?ref=<oral_C>` | anchor skin→core; refuses if skin not settled |
| `/api/emergency/cancel` | silences an SOS — **requires PIN** |
| `/location` | sets location — **requires PIN** |

**The dashboard is compiled into the app image** (`valor_dashboard_gz.h`, 40,091
bytes gzipped from 142,250 bytes of HTML). Flashing updates it. Regenerate with
`python scripts/bundle_desktop_dashboard.py` — it is reproducible (`mtime=0`).
Editing the inline script requires recomputing **two** CSP hashes: the `<meta>`
one *and* the `h_root` HTTP header hash.

`/status.json`: **69 keys** (incl. v2.0 accelerator telemetry `nnsrc`, `nnus`, `wdtok`), in a 1,536-byte static buffer. Key groups: vitals (`hr`, `spo2`, `rr`, `sqi`, `rmssd`),
environment (`temp`, `hum`, `pm25`, `pressure`), `skintemp`/`skinsrc`/`skincal`/
`coretemp`, `psi`/`aha`/`psisrc`, NEWS2 sub-scores, rule strings, `nnsrc`/`nnus`/`wdtok`, `sos`, `loc`,
`uptime`. All floats print `%.2f` — never `%+.2f`, which produces invalid JSON.

---

## 7. Numbers you may quote

### 7.1 TinyML

| Metric | Value |
|---|---|
| Topology | 6 → 24 → 16 → 3 MLP |
| INT8 parameters | **619 bytes** |
| MACs | 576 |
| Teacher agreement (FP32, v2.1 QAT) | 91.52 % (teacher-distillation validation split; `90.60 %` on 7,000-sample audit split) |
| Teacher agreement (INT8, deployed v2.1 QAT) | **91.79 %** (teacher-distillation validation split; `90.70 %` INT8 / `91.00 %` FPGA on 7,000-sample audit split; `94.42 %` on strict subject-held-out BIDMC+MIMIC clinical physiology; `0.00 %` warm-weather flood FP — see [`AI_SYSTEM_AUDIT.md`](AI_SYSTEM_AUDIT.md)) |
| Quantization parity (`0.25/0.50/0.70` tiers) | **99.09 %** FPGA NPU ↔ MCU-INT8 on `N=5,000` uniform `[0,1]^6` (`mean_err=0.002466`, `max_err=0.03058`); **99.06 %** FPGA↔MCU-INT8 & **98.35 %** FPGA↔FP32 on `N=7,000` synthetic split; **100.00 %** Normal & Smog / **98.65 %** Heatwave FP32↔INT8 joint parity on MIMIC-III |
| FPGA NPU RTL latency | **129.20 µs** deterministic (exact `6,460` cycles @ nominal 50 MHz OSC; 0 DSP, 0 FPU) |
| Host MCU inference latency | **0.44 µs** on an x86-64 host at `-O2` |
| ESP32-S3 latency | **not measured** — `nnbench` console command landed in firmware, awaiting on-device serial capture |

On the MCU fallback path, "weights are INT8" ≠ "integer MAC unit": the C fallback kernel dequantises and multiplies in single-precision float on the ESP32-S3's FPU. On the **ForgeFPGA hardware NPU**, all MACs, requantization shifts, ReLU clamps, and 256-byte Sigmoid lookups execute purely in integer/fixed-point RTL with **0 DSP and 0 FPU**.

### 7.2 Timing

**IBI / HRV resolution is 10 ms**, because the sensor delivers 100 Hz. The 50 MHz
FPGA clock gives a 20 ns counter LSB — that is *quantisation of the counter*, not
measurement resolution. Quote 10 ms. The FPGA's contribution is determinism, not
sub-sample precision.

### 7.3 Clinical validation (MIMIC-III)

| Metric | Value |
|---|---|
| Cohort | 16,387 records / 98 patients |
| Sensitivity | 58.18 % (patient-level 95 % CI 49.7 – 70.3) |
| Specificity | 98.19 % |
| Accuracy | 94.11 % |
| TP / FP / TN / FN | 971 / 267 / 14,451 / 698 |

All 698 false negatives land in ELEVATED, none in NORMAL. Reproduce with
`tools/mimic_clustered_stats.py`.

### 7.4 Real-waveform PPG RTL + C benchmark (PhysioNet BIDMC)

All 53 human ICU recordings (8 min each, 125 Hz PPG + simultaneous ECG + impedance
RR) from PhysioNet BIDMC v1.0.0 were resampled to 100 Hz and replayed through
VALOR's actual Verilog RTL (`moving_average_8tap.v` + `ppg_peak_detector.v`) and
C DSP (`hrv_analysis.c`, `ppg_sqi.c`, `ppg_respiratory_rate.c`, `ppg_baseline_rr.c`)
via `tools/benchmark_bidmc_ppg.py` (`4,806` settled windows):

| Metric | Subject Median MAE | Subject Mean MAE (95 % CI) | Notes |
|---|---|---|---|
| Heart Rate (RTL + C vs. BIDMC Numerics) | **0.962 BPM** | 2.652 BPM (`1.561 – 4.026`) | Pearson `r = 0.9108`, `79.33 %` within ±3 BPM, `87.01 %` within ±5 BPM |
| HRV RMSSD (100 Hz PPG vs. ECG R-peaks) | **12.987 ms** | 16.832 ms (`13.889 – 19.994`) | `r = 0.6057` — bounded by 10 ms optical sample floor (ECG Holter T4.1 still open) |
| Respiratory Rate (C RSA+Baseline vs. Impedance) | **4.019 br/min** | 4.393 br/min (`3.652 – 5.178`) | `80.45 %` mean publication coverage |

---

## 8. Build, flash, test

```powershell
# Firmware build / flash
. C:\Espressif\frameworks\esp-idf-v5.5.5\export.ps1
cd firmware/shrikefi
idf.py build
idf.py -p COM4 flash monitor

# Host test suite (PPG pipeline, JSON validity, PSI/AHA, TMP117, control PIN)
cd firmware/shrikefi
run_host_test.bat --no-pause

# Gates
python scripts/check_presentation_claims.py   # numbers must match reality
python tools/check_doc_links.py               # every relative link resolves

# RTL
hardware/zynq/build_and_run.bat               # 6/6
hardware/shrikefi/build_shrikefi_sim.bat      # 26/26
# Plus standalone NPU golden testbench (20/20):
iverilog -o sim_nn.vvp hardware/common/tb_nn_int8_accelerator.v hardware/common/nn_int8_accelerator.v hardware/common/sync_dpram_512x8.v && vvp sim_nn.vvp
```

CI (`.github/workflows/ci.yml`) runs: docs (numbers + links), Verilator lint,
secret scan (rejects committed Wi-Fi credentials and unverified TLS contexts),
RTL + firmware simulation, the MIMIC accuracy gate (floors: accuracy ≥ 93 %,
FP32/INT8 agreement ≥ 99 %), and the PSI/AHA regression suite.

---

## 9. Known limitations and open issues

**Deliberate non-claims**

- Not a medical device; no clinical validation of PSI, strain or SpO2 on humans.
- SpO2 is computed but unvalidated against a reference oximeter.
- HRV/RMSSD needs ~3 minutes of clean signal; **never demo HRV from a 15 s
  capture**.
- Heat-index and PM values are published-method estimates, not local measurements.

**Open defects / risks (state these honestly)**

| Item | Detail |
|---|---|
| PM2.5 stuck ≈ 400–470 µg/m³ | Frames pass checksum and drift smoothly, supply measured 4.72 V (in spec) → either genuinely dirty air or a fouled laser chamber. Take the sensor to clean air and watch it; a real sensor falls to 10–20 µg/m³ within ~30 s |
| `skin_thermal` state bug (on-device verification pending) | State-machine/rate fixes landed (`UNKNOWN` until settled, newest 12-sample float slope, baseline re-anchor on `STABLE`; 4/4 host tests pass); 25 s plateau hardware soak pending |
| `ppg_has_optical_contact` unused warning (fixed in code) | Duplicate `ppg_has_tissue_signature()` removed; device path calls `ppg_has_optical_contact()` directly (0 `-Wunused-function` warnings in ESP-IDF compile) |
| SpO2 calibration | Withdrawn `101.8 - 6.67*R` curve replaced by generic `110.0 - 25.0*R` (`_Static_assert` + `spo2_from_ratio()` host tests pass); unvalidated against a reference oximeter pending bench fit (`tools/fit_spo2_calibration.py`) |
| No IBI A/B comparison | The old bitstream was overwritten and is gitignored, so old-vs-new cannot be compared |
| FPGA clock never measured (capture pending) | `fpga_clock_est` beat-pair estimator (`[FPGACLK]` log + `fpgahz` in `/status.json`, 3/3 host tests pass) awaits a >= 60-beat hardware capture; 50 MHz remains nominal until measured |
| No power/battery measurement | No fuel gauge, no VBAT sense divider |
| Skin calibration is one point | Additive offset only; the gradient varies with vasomotor state and contact pressure |

**Banned phrasings:** claiming 20 ns resolution (it is 10 ms); clinical-validation or medical-device wording; calling the PM2.5 strain an AHA formula; quoting the 0.44 µs host figure as an ESP32 number.

---

## 10. Where the original hardware reference lives

`docs/reference/shrike_board/` — the unmodified Vicharak material:

| File | Contents |
|---|---|
| `shrike_pinouts_full.txt` | **original ShrikeFi pinout dump** |
| `shrike_getting_started.txt` | board bring-up |
| `shrike_bitstream_guide.txt` | bitstream/OTP procedure |
| `Web_FPGA_programmer.ino` | the reference SPI programming sequence |
| `esp.rs`, `universal.rs` | Rust tooling references |
| `vicharak_spi_target.v` | reference SPI target RTL |

`docs/reference/valor_rigorous_skin_temperature_calibration_fusion_master_spec.md` —
the skin-temperature calibration spec.

---

## 11. Glossary

| Term | Meaning |
|---|---|
| IBI | Inter-beat interval (ms) |
| HRV / RMSSD | Heart-rate variability; root mean square of successive differences |
| SQI | Signal quality index (0–1) |
| PI | Perfusion index (AC/DC %) |
| PSI | Physiological Strain Index (Moran 1998) |
| NEWS2 | National Early Warning Score 2 |
| AHA | American Heart Association (cited as motivation only) |
| CLB | Configurable Logic Block — the FPGA's binding resource |
| SoftAP | The ESP32 acting as a Wi-Fi access point |
| NVS | ESP32 non-volatile storage |
| OOC | Out-of-context synthesis (Vivado) |
| MAF | Moving average filter |

---

*Single consolidated context document. Supersedes the previous narrative guides
that were removed from this folder; their history remains in git.*
