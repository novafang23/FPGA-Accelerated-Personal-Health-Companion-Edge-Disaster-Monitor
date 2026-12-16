# VALOR — FPGA-Accelerated Personal Health Companion & Edge Disaster Monitor

**SIH26181 | Vital and Atmospheric Logic for Offline Rescue**

[![CI](https://github.com/novafang23/FPGA-Accelerated-Personal-Health-Companion-Edge-Disaster-Monitor/actions/workflows/ci.yml/badge.svg)](https://github.com/novafang23/FPGA-Accelerated-Personal-Health-Companion-Edge-Disaster-Monitor/actions/workflows/ci.yml)
[![Security](https://github.com/novafang23/FPGA-Accelerated-Personal-Health-Companion-Edge-Disaster-Monitor/actions/workflows/security.yml/badge.svg)](https://github.com/novafang23/FPGA-Accelerated-Personal-Health-Companion-Edge-Disaster-Monitor/actions/workflows/security.yml)
[![License: MIT](https://img.shields.io/badge/License-MIT-blue.svg)](LICENSE)

An end-to-end heterogeneous edge System-on-Chip (SoC) combining a **custom 3-in-1 synthesizable Verilog FPGA coprocessor** (PPG DSP + **constant-time INT8 TinyML NPU** + autonomous hardware safety watchdog), **dual-core ESP32-S3 FreeRTOS firmware**, a **2-layer plug-and-play Rev 0 carrier PCB**, and a **100% offline clinical & disaster triage stack**.

Built to operate with **zero cloud or cellular dependency** in disaster zones (heat waves, severe smog, floods/hypothermia), VALOR offloads real-time optical pulse extraction, neural multi-hazard inference, and fail-safe watchdog monitoring onto an ultra-constrained **1,120-LUT5 / 140-CLB Renesas ForgeFPGA (`SLG47910`)** while maintaining a verified **Xilinx Zynq-7000 (`xc7z020`) AXI4-Lite** RTL baseline.

---

## Key Silicon & System Highlights (Verified Post-Route)

| Dimension | Verified Result | Evidence / Reproducibility |
|---|---|---|
| **Active FPGA Silicon (v2.0 3-in-1 Coprocessor)** | **Renesas ForgeFPGA `SLG47910`** — **139 / 140 CLBs (99.29%)**, **755 / 1120 LUT5s (67.41%)**, **443 FFs**, **2 / 8 hard 4k BRAMs**, **0 DSP**, **0 PLL** | [`resource_utilization_v2_npu_2026-12-05.log`](hardware/shrikefi/synthesis_evidence/resource_utilization_v2_npu_2026-12-05.log) |
| **ForgeFPGA Post-Route Timing @ 50 MHz** | **WNS +4.789 ns**, **TNS 0 ps** (0 failing of 1,840 endpoints), **Fmax 65.746 MHz** (+31.5% margin) | [`timing_summary_v2_npu_2026-12-05.log`](hardware/shrikefi/synthesis_evidence/timing_summary_v2_npu_2026-12-05.log) |
| **Hardware INT8 TinyML NPU (`6→24→16→3`, v2.1 QAT)** | **0 DSP / 0 FPU**, exact constant-time **6,460 cycles (129.20 µs @ 50 MHz)**, **99.09%** FPGA↔MCU-INT8 tier agreement (`N=5,000` uniform, mean err `0.002466`; **99.06%** on `N=7,000` split, **98.35%** FPGA↔FP32, **0.00%** warm-weather flood FP) | [`nn_int8_accelerator.v`](hardware/common/nn_int8_accelerator.v), [`tb_nn_int8_accelerator.v`](hardware/common/tb_nn_int8_accelerator.v) (20/20 pass), [`docs/AI_SYSTEM_AUDIT.md`](docs/AI_SYSTEM_AUDIT.md) |
| **Autonomous Hardware Watchdog** | CPU-independent 4-bit XNOR LFSR (~2.52 s timeout @ 50 MHz) driving a ~6 Hz fault beacon on LED `D12` if the MCU halts | [`forgefpga_ppg_top.v`](hardware/shrikefi/forgefpga_ppg_top.v), [`tb_forgefpga_system.v`](hardware/shrikefi/tb_forgefpga_system.v) (26/26 pass) |
| **Xilinx Zynq-7000 AXI4-Lite Baseline** | **`xc7z020clg400-1`** — **185 LUT**, 16 LUTRAM, **266 FF**, **0 DSP48**, **0 BRAM**, **WNS +5.603 ns**, **Fmax 69.45 MHz** | [`hardware/zynq/synthesis_evidence/`](hardware/zynq/synthesis_evidence/README.md), `tb_ppg_system.v` (6/6 pass) |
| **Firmware & SPI v2.0 Co-Design** | Dual-core ESP32-S3 FreeRTOS, boot-time SPI2 FPGA programming (46,408 B) + BRAM weight loader + XOR-CRC + transparent MCU fallback | [`shrikefi_link_driver.c`](firmware/shrikefi/shrikefi_link_driver.c), [`test_fpga_nn_bridge.c`](firmware/shrikefi/test_fpga_nn_bridge.c) (20/20 pass) |
| **Hardware Carrier PCB (Rev 0)** | 90 × 60 mm 2-layer plug-and-play carrier PCB (KiCad 10), **0 ERC / 0 DRC** violations, automated 8-stage tape-out verification | [`hardware/pcb/rev0_carrier/`](hardware/pcb/rev0_carrier/fabrication_release/MANUFACTURING_CHECKLIST.md) |
| **Real-Waveform PPG RTL+C Benchmark (PhysioNet BIDMC)** | **53 real human ICU recordings** (`4,806` windows replayed through VALOR Verilog RTL + C DSP): **0.962 BPM** median HR MAE (`r = 0.9108`, mean `2.652 BPM`), **4.019 br/min** median RR MAE (`80.45%` cov) | [`benchmark_bidmc_ppg.py`](tools/benchmark_bidmc_ppg.py), [`bidmc_benchmark_summary.json`](data/bidmc/bidmc_benchmark_summary.json) |
| **Clinical Triage Benchmark (MIMIC-III Demo)** | **94.11%** triage accuracy, **58.18%** sensitivity, **98.19%** specificity across 16,387 ICU time steps (98 subjects; **100.00%** Normal & Smog FP32↔INT8 parity) | [`accuracy_evaluator.c`](firmware/core/accuracy_evaluator.c) |

---

## How the 3-in-1 FPGA Accelerator Works

Rather than using the FPGA as a single-purpose filter, VALOR v2.0 packs **three concurrent hardware subsystems** inside the single 140-CLB tile of the Renesas ForgeFPGA `SLG47910` (with **zero external PCB changes** to the Vicharak ShrikeFi board):

```text
+---------------------------------------------------------------------------------------------------+
|                           PHYSICAL SENSORS (3.3 V I2C / UART / SPI)                               |
|  MAX30102 (PPG)  |  TMP117 (Skin Temp)  |  BME280 (T/RH/P)  |  PMS5003 (PM2.5)  |  MPU6050 / GNSS |
+-------------------------------------------------+-------------------------------------------------+
                                                  |
                                                  v
+---------------------------------------------------------------------------------------------------+
|                             ESP32-S3 DUAL-CORE MCU (FreeRTOS @ 160 MHz)                           |
|                                                                                                   |
|  Core 0 (Real-Time Biometric Loop, 100 Hz)         Core 1 (Clinical Triage, UI & Networking)      |
|  -----------------------------------------         -----------------------------------------      |
|  • MAX30102 FIFO read & optical contact gate       • BME280, TMP117, PMS5003, MPU6050, GNSS       |
|  • SPI2 @ 1 MHz PPG streaming (s_fpga_spi_mutex)   • mNEWS2, Moran PSI, Steadman HI, PM2.5 corr.  |
|  • Hardware beat & IBI burst extraction (0xC3)     • Dispatches 6-feature vector -> FPGA NPU      |
|  • Elgendi SQI, HRV (RMSSD/SDNN), SpO2, RR         • Transparent MCU INT8 fallback on CRC fault   |
|  • Boot-time FPGA bitstream (46 KB) + BRAM load    • SSD1306 OLED, SoftAP HTTP, Web Serial JSON   |
+-------------------------------------------------+-------------------------------------------------+
                                                  | 4-Wire SPI Mode 0 (GPIO 10/11/12/13)
                                                  | 16 MHz Boot Bitstream | 1 MHz Runtime Protocol
                                                  v
+---------------------------------------------------------------------------------------------------+
|                RENESAS FORGEFPGA SLG47910 — VALOR v2.0 3-IN-1 EDGE COPROCESSOR                    |
|        Internal 50 MHz OSC  |  139/140 CLBs (99.29%)  |  755/1120 LUT5s  |  Fmax 65.746 MHz       |
|                                                                                                   |
|  +---------------------------------------------------------------------------------------------+  |
|  | CS-Framed SPI v2.0 Command Router (spi_target.v + forgefpga_ppg_top.v)                      |  |
|  |  • Legacy 1B PPG + 5B 0xC3 IBI burst  • 0xA0 Status/Magic  • 0xB0 BRAM Weight Load          |  |
|  |  • 0xC0 NPU Trigger (6B uint8 in)     • 0xC1 Result + Cycle Count + XOR-CRC  • 0xD0 Thresh  |  |
|  +---------------+-----------------------------------+--------------------------------------+--+  |
|                  |                                   |                                      |     |
|                  v                                   v                                      v     |
|  +-------------------------------+   +-------------------------------+   +---------------------+  |
|  | 1. PPG DSP ENGINE             |   | 2. CONSTANT-TIME INT8 NPU     |   | 3. HARDWARE WDT     |  |
|  | • 8-tap O(1) running-sum MAF  |   |   (nn_int8_accelerator.v)     |   | • 4-bit XNOR LFSR   |  |
|  |   (wire-shift >> 3, 0 DSP)    |   | • 6 -> 24 -> 16 -> 3 MLP      |   |   (1 LUT2, 0 CARRY) |  |
|  | • 4-state systolic crest FSM  |   | • 11-state constant-time FSM  |   | • ~2.52 s timeout   |  |
|  |   (250 ms refractory, dyn thr)|   |   exact 6,460 cyc (129.20 us) |   |   from 50 MHz OSC   |  |
|  | • Prescaled timestamp counter |   | • Shared 20-bit shift-and-add |   | • Autonomous ~6 Hz  |  |
|  |   (TICK_SHIFT=16, 5.37 s max) |   |   MAC + requant ALU (0 DSP)   |   |   beacon on LED D12 |  |
|  +-------------------------------+   | • 2x Hard North 4k BRAMs      |   |   if ESP32 halts    |  |
|                                      |   BRAM0: W1, b1-3, M1-3, Sig  |   +----------+----------+  |
|                                      |   BRAM1: W2, W3               |              |             |
|                                      | • 64x8 LUTRAM (8x RAM64X1D)   |              v             |
|                                      +-------------------------------+        Blue LED D12        |
|                                                                              (FPGA PIN_7)         |
+---------------------------------------------------------------------------------------------------+
```

### 1. Real-Time PPG DSP Pipeline (`moving_average_8tap.v` + `ppg_peak_detector.v`)
* **Zero-Multiplier Boxcar Filter (`moving_average_8tap.v`):** Implements $y[n] = y[n-1] + \frac{x[n] - x[n-8]}{8}$ via an $O(1)$ 11-bit running sum and hardwired bit-shift (`>> 3`), requiring **0 DSP slices and 0 BRAM**.
* **4-State Systolic Crest FSM (`ppg_peak_detector.v`):** Tracks `ARMED → RISING → PEAK_FOUND → REFRACTORY` with a positive-slope arming gate, a 25% peak-fall dicrotic-notch rejection floor (`peak_val >> 2`), a 250 ms refractory blanking window, and runtime-programmable threshold (`CMD 0xD0`).
* **Dual-Target Parameterization (`TICK_SHIFT`):**
  * **Xilinx Zynq-7000 (`TICK_SHIFT=0`):** Full 32-bit 50 MHz cycle counter (`20 ns` counter LSB, 85.89 s range), preserving the `v1.0-zynq-SIH` baseline bit-for-bit.
  * **Renesas ForgeFPGA (`TICK_SHIFT=16`):** Unified 28-bit `sys_cnt` prescaler sharing one carry chain across crest timestamps (1.31 ms/tick, 5.37 s range with wrap saturation) and the watchdog heartbeat tick — saving 16 flip-flops and 12 `CARRY4` blocks for the NPU.

### 2. Constant-Time Pure-Verilog INT8 TinyML NPU (`nn_int8_accelerator.v`)
The `6 → 24 → 16 → 3` disaster risk neural network (619 parameters, 576 MACs, 40 ReLUs, 3 Sigmoids) runs directly in programmable logic with **zero DSP multipliers and zero floating-point units**:

* **Exact Deterministic Timing:** An 11-state (4-bit) FSM executes every inference in **exactly 6,460 clock cycles (129.20 µs @ 50 MHz)** regardless of input values — zero input-dependent branches and zero RTOS scheduling jitter:
  * 3 layers × 3 cycles (`M_L` fetch) + 43 neurons × 3 cycles (`int16` bias fetch) + 576 MACs × 10 cycles + 40 hidden ReLUs × 13 cycles + 3 output Sigmoids × 14 cycles = **6,460 cycles**.
* **Hard BRAM + Distributed LUTRAM Memory Hierarchy:**
  * **Hard North `BRAM0` (512 × 8, 4 kb):** `W1` (`0x000..0x08F`, 144 B), `int16` little-endian biases `b1`/`b2`/`b3` (`0x090..0x0E5`, 86 B), per-layer 10-bit fixed-point requantization multipliers `M1`/`M2`/`M3` (`0x0E6..0x0EB`, 6 B), and a **256-byte quantized Sigmoid LUT** (`0x100..0x1FF`).
  * **Hard North `BRAM1` (512 × 8, 4 kb):** `W2` (`0x000..0x17F`, 384 B) and `W3` (`0x180..0x1AF`, 48 B).
  * **Inferred Distributed LUTRAM (`8× RAM64X1D`, 64 × 8):** Zero-adder bit-concatenated addressing maps `in_q[0..5]` → `[0..5]`, `h2_q[0..15]` → `[16..31]`, and `h1_q[0..23]` → `[32..55]`.
* **Fixed-Point & 3-Way Parity:** Verified on 5,000 uniform random `[0,1]^6` vectors in [`export_fpga_nn_weights.py`](firmware/core/export_fpga_nn_weights.py) (FPGA NPU vs. MCU-INT8 on canonical `0.25/0.50/0.70` tiers: `mean_err = 0.002466`, `max_err = 0.03058`, **99.09%** tier agreement), across the 7,000-sample synthetic audit split in [`audit_ai_pipeline.py`](tools/audit_ai_pipeline.py) (**99.06%** FPGA↔MCU-INT8, **98.58%** FP32↔MCU-INT8, **98.35%** FPGA↔FP32 tier agreement), and across 20 golden test vectors in [`tb_nn_int8_accelerator.v`](hardware/common/tb_nn_int8_accelerator.v) (**20/20 exact bit match**). Full methodology and confusion matrices are documented in [`docs/AI_SYSTEM_AUDIT.md`](docs/AI_SYSTEM_AUDIT.md).

### 3. VLSI Area-Optimization Story (How It Fit in 140 CLBs)
The Renesas `SLG47910` has only **140 CLBs** (1,120 LUT5s; 40 CLBs support RAM/SR; 1 `CARRY4` per CLB), making CLB packing — not raw LUT count — the binding silicon constraint. Initial unoptimized RTL synthesized to **1,590 cells / 83 `CARRY4`**, which could not fit in 140 CLBs. Five systematic microarchitecture passes brought it down to **933 cells / 35 `CARRY4`**, closing Place & Route on the first pass at **139 / 140 CLBs (99.29%)** and **65.746 MHz**:

1. **Shared 20-bit Commutative Shift-and-Add ALU:** One 20-bit signed adder executes both `8×8` MACs and `19×10 >> 15` fixed-point requantization; keeping `add_a` permanently wired to `acc` and `add_b[14:0]` permanently wired to `rq_hi[14:0]` eliminated 35 of 40 operand-mux LUTs.
2. **Preloaded Rounding & Zero-Adder Sigmoid Indexing:** Preloading `+16384` ($2^{14}$) into `rq_hi` at `S_REQ_SETUP` performs round-to-nearest during the shift loop, and flipping bit 7 (`{~q_val[7], q_val[6:0]}`) after clamping maps signed `[-128, +127]` to `[0, 255]` — eliminating two 15-bit post-requantization adders (-8 `CARRY4`).
3. **Zero-Adder LUTRAM Addressing & Combinational BRAM Reads:** Partitioning `act_ram[0..63]` on power-of-two boundaries eliminated all address adders; driving `bram*_raddr` combinationally into the hard BRAM's internal address registers saved 18 FFs and 3 wait states per MAC.
4. **Unified Prescaler + 1-LUT2 Watchdog:** Merging the crest timestamp prescaler and watchdog tick into one 28-bit `sys_cnt` and replacing a binary watchdog counter with a 4-bit maximal XNOR LFSR (`15 × 167.8 ms = 2.52 s`) cost just **1 LUT2 and 0 `CARRY4`**.
5. **No Unsupported Primitives (`0 SRL16E`):** Replaced an 8-bit shift-register POR (which inferred banned `SRL16E`) with a 3-bit counter + glitch-free registered `rst_n`, and pre-bound all 91 I/O Planner signals (`CLK_t[0:0]_N_out0/1`, 80 `BRAM0`/`BRAM1` pins, SPI/LED/OSC) in [`FPGA-SHRIKE.ffpga`](hardware/shrikefi/forgefpga_project/FPGA-SHRIKE.ffpga).

### 4. Autonomous CPU-Independent Hardware Watchdog
Any valid SPI byte from the ESP32-S3 arms and resets a 4-bit maximal XNOR LFSR inside the FPGA. If the MCU crashes, deadlocks, or enters brownout reset for **> 2.52 s**, the FPGA independently asserts `wdt_fault` + sticky `wdt_tripped_sticky` and overrides blue LED `D12` (`PIN_7`) with a **~6 Hz autonomous distress strobe** driven solely by the FPGA's internal 50 MHz oscillator.

---

## How the Accelerator Integrates into VALOR

### 1. Boot Sequence & Runtime Control Flow
1. **SPI2 Bitstream Programming (No External Programmer):** On every boot, [`shrikefi_fpga_flash_init()`](firmware/shrikefi/shrikefi_link_driver.c) clocks the embedded 46,408-byte [`forgefpga_bitstream.h`](firmware/shrikefi/forgefpga_bitstream.h) (SHA-256 `50e7e109…`) into the ForgeFPGA at 16 MHz over `SPI2_HOST`.
2. **Version Handshake & BRAM Weight Upload:** The driver issues `CMD 0xA0` to confirm magic `0x56` (`'V'`) and protocol version `0x20` (`v2.0`), then streams the 944-byte quantized parameter/Sigmoid image (`BRAM0` 512 B + `BRAM1` 432 B, [`nn_fpga_bram_image.h`](firmware/core/nn_fpga_bram_image.h)) into `BRAM0` and `BRAM1` via `CMD 0xB0` and confirms `weights_loaded = 1`. Because the `SLG47910` bitstream is weight-agnostic, v2.1 QAT weight upgrades deploy via firmware flash alone with zero bitstream rebuild.
3. **Dual-Core FreeRTOS Scheduling:**
   * **Core 0 (`PPG_Accel`, 100 Hz):** Streams normalized IR samples to the FPGA over SPI2 (1 MHz, guarded by `s_fpga_spi_mutex` with DMA-aligned buffers), reads `{beat_latched, filt_sample[6:0]}` + 5-byte `0xC3` IBI bursts, and feeds the HRV/SpO₂/SQI/RR engines. When no finger is present, periodic status keepalives keep the hardware watchdog fed.
   * **Core 1 (`Risk_Monitor`, 1 Hz):** Polls environmental/IMU/GNSS sensors, runs mNEWS2 & Moran PSI, quantizes the 6-feature vector (`HR`, `RMSSD`, `SpO2`, `Temp`, `Humidity`, `PM2.5`) to `uint8`, triggers the FPGA NPU (`0xC0`), waits ~200 µs, and reads back scores + cycle count + XOR-CRC (`0xC1`).
4. **Safety-First Transparent Fallback:** If the FPGA is unprogrammed, busy, times out, or fails the `0xC1` XOR-CRC integrity check, [`disaster_risk_engine.c`](firmware/core/disaster_risk_engine.c) seamlessly falls back to the bit-compatible MCU INT8 kernel (`nn_predict_int8()`). The active inference source (`FPGA` vs `MCU`), latency (`nnus`), and watchdog health (`wdtok`) are published live in `/status.json` and on the console (`nnbench`, `selftest`).

### 2. Backward-Compatible CS-Framed SPI v2.0 Protocol
Single-byte CS frames remain **100% backward-compatible** with legacy 100 Hz PPG streaming and 5-byte `0xC3` IBI bursts. Multi-byte CS frames dispatch v2.0 coprocessor commands:

| Command | Frame Length | MOSI Payload (MCU → FPGA) | MISO Response (FPGA → MCU) | Function |
|:---:|:---:|---|---|---|
| *Legacy PPG* | 1 byte | `raw_sample[7:0]` | `{beat_latched, filt[6:0]}` | 100 Hz PPG filter + crest detection; queues 5-byte `0xC3` IBI burst on beat |
| `0xA0` | 4 bytes | `0xA0, 0x00, 0x00, 0x00` | `idle, 0x56 ('V'), status, 0x20 (v2.0)` | Read magic/version/status (`{4'b0101, wdt_sticky, wt_ok, busy, done}`); clears sticky WDT |
| `0xB0` | `3 + N` bytes | `0xB0, {addr[8], 6'b0, bank}, addr[7:0], data[0..N-1]` | `idle…` | Auto-increment burst write to hard `BRAM0` (`bank=0`) or `BRAM1` (`bank=1`) |
| `0xC0` | 7 bytes | `0xC0, in0, in1, in2, in3, in4, in5` | `idle…` | Load 6 quantized `uint8` features into `act_ram` and launch 6,460-cycle NPU run |
| `0xC1` | 8 bytes | `0xC1, 0x00 × 7` | `idle, status, heat, poll, flood, cyc_hi, cyc_lo, xor_crc` | Read 3 post-sigmoid risk scores `[0..255]`, `0x193C` (6,460), and running XOR-CRC |
| `0xD0` | 2 bytes | `0xD0, new_thresh[7:0]` | `idle, old_thresh` | Dynamically update systolic peak detector threshold register |

---

## Dual-Target FPGA Silicon Comparison

| Metric / Resource | **Renesas ForgeFPGA `SLG47910` (Active v2.0 3-in-1 Coprocessor)** | **Xilinx Zynq-7000 `xc7z020clg400-1` (Verified v1.0 Baseline)** |
|---|---|---|
| **Role** | 3-in-1 Edge Coprocessor (PPG DSP + INT8 TinyML NPU + Watchdog) | Standalone AXI4-Lite PPG DSP Accelerator (`v1.0-zynq-SIH`) |
| **Host Interface** | 4-wire SPI Mode 0 v2.0 (ESP32-S3 `SPI2_HOST`) | Decoupled AMBA AXI4-Lite Slave (`0x43C00000`, W1C status) |
| **LUT Utilization** | **755 / 1120 CLB LUT5s (67.41%)** (`691` logic + `64` LUTRAM) | **185 LUT** / 53,200 (0.35%) + 16 LUTRAM |
| **Flip-Flops** | **443 FFs** (392 CLB + 51 IOB) | **266 FF** / 106,400 (0.25%) |
| **CLB Macrocells** | **139 / 140 CLBs (99.29%)** (1 CLB spare) | — |
| **Hard BRAM / DSP / PLL** | **2 / 8** 4k BRAMs (North bank), **0 DSP**, **0 / 1 PLL** (internal 50 MHz OSC) | **0 BRAM**, **0 DSP48** |
| **Static Timing (50 MHz target)** | **WNS +4.789 ns**, TNS 0 ps (1,840 endpoints), **Fmax 65.746 MHz** | **WNS +5.603 ns**, WHS +0.184 ns, **Fmax 69.45 MHz** |
| **RTL Verification** | `tb_forgefpga_system.v` (**26/26**) + `tb_nn_int8_accelerator.v` (**20/20**) | `tb_ppg_system.v` (**6/6**) + `tb_ppg_peak_detector.v` (**4/4**) |
| **Evidence Logs** | [`hardware/shrikefi/synthesis_evidence/`](hardware/shrikefi/synthesis_evidence/README.md) | [`hardware/zynq/synthesis_evidence/`](hardware/zynq/synthesis_evidence/README.md) |

> **Zynq re-synthesis note:** An integrated Vivado v2026.1 re-synthesis of `axi_ppg_accelerator` OOC (`198` LUTs / `267` FFs, `0` DSP, `0` BRAM) and full `design_ZYNQ_wrapper` (`+12.836 ns` WNS post-route across 1,806 endpoints) is archived in [`hardware/zynq/synthesis_evidence/`](hardware/zynq/synthesis_evidence/README.md). The `185 LUT / +5.603 ns` figures are the frozen `v1.0-zynq-SIH` OOC baseline.

---

## Reproducibility & Evidence Provenance

Every headline number in this README is reproducible from a committed command and enforced by [`.github/workflows/ci.yml`](.github/workflows/ci.yml).

### Reproducible Claims

| Claim | Reproduce with | Expected Result |
|---|---|---|
| ForgeFPGA v2.0 full-system SPI + DSP + NPU + WDT testbench | `hardware/shrikefi/build_shrikefi_sim.bat` | `RESULTS: 26 passed, 0 failed` |
| Standalone INT8 NPU RTL testbench (20 golden vectors, exact cycle count) | `iverilog -o sim_nn.vvp hardware/common/tb_nn_int8_accelerator.v hardware/common/nn_int8_accelerator.v hardware/common/sync_dpram_512x8.v && vvp sim_nn.vvp` | `20 passed, 0 failed` (`6,460` cycles) |
| Zynq-7000 AXI4-Lite RTL testbench | `hardware/zynq/build_and_run.bat` | `6 passed, 0 failed` |
| Common peak detector unit testbench | `iverilog -o sim_c.vvp hardware/common/tb_ppg_peak_detector.v hardware/common/moving_average_8tap.v hardware/common/ppg_peak_detector.v && vvp sim_c.vvp` | `ALL 4 TESTS PASSED` |
| Flat vendor source, NPU BRAM image & 3-way AI audit parity | `python firmware/core/export_fpga_nn_weights.py --check`, `python hardware/shrikefi/gen_flat_source.py --check` & `python tools/audit_ai_pipeline.py --check` | `PASS` (`N=5,000` uniform `mean_err=0.002466`, `max_err=0.03058`, `agree=99.09%`; `N=7,000` split `INT8↔FPGA=99.06%`, `FP32↔FPGA=98.35%`, `warm_flood_FP=0.00%`) |
| ESP32-S3 host test suite (incl. 20/20 FPGA NPU bridge & CRC, JSON, Moran PSI, thermal, SpO₂) | `firmware/shrikefi/run_host_test.bat --no-pause` | All suites pass (`test_fpga_nn_bridge` 20/20) |
| Firmware core unit tests (incl. FP32↔INT8 parity & `-Wdouble-promotion`) | `make -C firmware/zynq test` | `ALL TESTS PASSED.` |
| INT8 TinyML QAT training & distillation (v2.1, subject-split BIDMC+MIMIC) | `python3 firmware/core/train_nn_risk_model.py` | `91.52%` FP32 / `91.79%` INT8 teacher agreement (`94.42%` held-out real subjects, `0.00%` warm flood FP), `619` params |
| Real-waveform PhysioNet BIDMC PPG RTL + C benchmark | `python3 tools/benchmark_bidmc_ppg.py` & `python3 -m unittest tools/test_bidmc_benchmark.py` | `53` subjects / `4,806` windows: `0.962 BPM` median HR MAE (`r=0.9108`), `12.987 ms` median RMSSD MAE vs. ECG, `4.019 br/min` median RR MAE |
| Clinical triage metrics (MIMIC-III demo) | build & run `firmware/core/accuracy_evaluator.c` on `data/mimic/mimic_eval_feed.csv` | accuracy `94.11%`, sensitivity `58.18%`, specificity `98.19%` (16,387 records; `100.00%` Normal FP32↔INT8 agreement) |
| ForgeFPGA v2.0 post-route utilization & timing | [`resource_utilization_v2_npu_2026-12-05.log`](hardware/shrikefi/synthesis_evidence/resource_utilization_v2_npu_2026-12-05.log) & [`timing_summary_v2_npu_2026-12-05.log`](hardware/shrikefi/synthesis_evidence/timing_summary_v2_npu_2026-12-05.log) | `755 / 1120` LUT5s, `443` FFs, `139 / 140` CLBs, `2 / 8` BRAMs, `WNS +4.789 ns`, `Fmax 65.746 MHz` |
| Rev 0 Carrier PCB 8-stage tape-out verification | `python hardware/pcb/rev0_carrier/verify_manufacturing_release.py --skip-kicad-cli-if-unavailable` | All 8 stages PASS (0 ERC/DRC, 32 LCSC parts) |
| Documentation number & link integrity | `python scripts/check_presentation_claims.py` & `python tools/check_doc_links.py` | `0 fatal violations`, all relative links resolve |

### Provenance Caveats (Read Before Quoting)

1. **Not a certified medical device.** VALOR is an engineering & edge disaster-resilience prototype — it is **not** CDSCO/FDA cleared or clinically validated on human subjects.
2. **IBI / HRV measurement resolution is 10 ms** (set by the 100 Hz MAX30102 optical sample rate). The FPGA's 50 MHz clock (20 ns tick on Zynq; 1.31 ms prescaled tick on ForgeFPGA v2.0) provides deterministic, RTOS-jitter-free hardware crest timing, not sub-sample optical resolution. HRV/RMSSD accuracy has not yet been validated against a reference ECG Holter monitor.
3. **Hardware NPU latency vs. CPU latency:** The FPGA NPU executes in an **exact cycle-accurate 6,460 cycles = 129.20 µs** at the nominal 50 MHz internal oscillator (plus ~100 µs SPI framing overhead). By contrast, the software `0.44 µs` figure for `nn_predict_int8()` is an **x86-64 host `-O2`** measurement; ESP32-S3 software latency is **not yet measured** (the `nnbench` serial command is wired in firmware awaiting on-device capture).
4. **The "91.79% accuracy" figure is teacher-distillation agreement** with the aligned rule-based engine (`disaster_risk_engine.c`) on the v2.1 validation split (`91.52%` FP32 reference; `90.70%` INT8 / `91.00%` FPGA on the independent 7,000-sample audit split; `94.42%` on strict subject-held-out BIDMC+MIMIC physiology), not independent clinical outcome accuracy.
5. **Real-waveform PPG vs. tabular MIMIC-III provenance:** The 53-subject PhysioNet BIDMC benchmark ([`benchmark_bidmc_ppg.py`](tools/benchmark_bidmc_ppg.py)) replays **genuine raw PPG + simultaneous ECG waveforms** through VALOR's Verilog RTL and C DSP (`0.962 BPM` median HR MAE; `12.987 ms` median RMSSD MAE vs. ECG reflecting the 10 ms optical sampling floor). By contrast, in the MIMIC-III v1.4 demo feeds (98 subjects, 16,387 rows), HR and SpO₂ are genuine `CHARTEVENTS` values whereas RMSSD and `ground_truth_crisis` labels are derived in-tree because MIMIC-III v1.4 contains no waveforms.
6. **Hardware-in-the-loop status for v2.0 bitstream + v2.1 QAT weights:** The v2.0 bitstream (`FPGA_bitstream_MCU.bin`, SHA-256 `50e7e109…`) is post-route timing-closed (`+4.789 ns`), embedded in `forgefpga_bitstream.h`, and compiled cleanly into the ESP32-S3 firmware (`idf.py build` passes with 0 warnings) together with the 944-byte v2.1 QAT BRAM image (`nn_fpga_bram_image.h`); live bench capture on the physical ShrikeFi board (`nnbench`, `selftest`, finger-on MAX30102/TMP117 calibration) is tracked step-by-step in [`docs/HARDWARE_TEST_CHECKLIST.md`](docs/HARDWARE_TEST_CHECKLIST.md).

---

## Hardware Platform, Pinout & Rev 0 Carrier PCB

![ShrikeFi Pinout & Interconnect Diagram](docs/images/shrike_fi_pinouts.svg)

> [!CAUTION]
> **3.3 V LVCMOS Strict Electrical Limit:** All ESP32-S3 and Renesas ForgeFPGA (`SLG47910V`) I/O pins are strictly 3.3 V maximum. Only USB VBUS and the PMS5003 supply pin carry 5 V.

### ESP32-S3 ↔ Renesas ForgeFPGA (`SLG47910V` `STQFN-24`) Interconnect

| ESP32-S3 GPIO | ForgeFPGA Pin | Signal | Direction | Function |
|:---:|:---:|:---|:---:|:---|
| **GPIO 10** | **PIN_17** | `spi_ss_n` | MCU → FPGA | Active-low chip select (frames single-byte PPG & multi-byte v2.0 commands) |
| **GPIO 11** | **PIN_18** | `spi_mosi` | MCU → FPGA | SPI MOSI (PPG samples, BRAM weights, NPU inputs, thresholds) |
| **GPIO 12** | **PIN_16** | `spi_sck` | MCU → FPGA | SPI Mode 0 clock (16 MHz boot bitstream, 1 MHz runtime) |
| **GPIO 13** | **PIN_19** (+ OE) | `spi_miso` | FPGA → MCU | SPI MISO (`{beat, filt[6:0]}`, `0xC3` IBI burst, NPU results + CRC) |
| **GPIO 8 / 9** | — | `fpga_en` / `fpga_pwr` | MCU → FPGA | Boot-mode configuration latch (per [`shrikefi_pinmap.h`](firmware/shrikefi/shrikefi_pinmap.h)) |
| — | **PIN_7** (+ OE) | `led_user` | FPGA → LED D12 | Blue user LED: flashes on systolic crest; autonomous ~6 Hz strobe on WDT fault |
| — | `OSC_EN` / `CLK_N_out0..1` | `clk_en` / `clk` | FPGA internal | Internal 50 MHz ring oscillator clocking logic + North `BRAM0`/`BRAM1` |
| **GPIO 1 / 2** | — | `I2C0` (100 kHz) | Shared Bus | MAX30102 (`0x57`), TMP117 (`0x48`), BME280 (`0x76`), MPU6050 (`0x68`), SSD1306 (`0x3C`) |
| **GPIO 14 / 18** | — | `UART1` (9600 8N1) | PMS5003 | Laser particulate matter sensor (PM2.5) |
| **GPIO 16 / 17** | — | `UART2` (9600 8N1) | GNSS | NMEA-0183 positioning (u-blox NEO-M8N / Quectel L89-HS) |

### Rev 0 Plug-and-Play Carrier PCB (`hardware/pcb/rev0_carrier/`)
A fabrication-ready **90 × 60 mm 2-layer KiCad 10 carrier board** mounts the ShrikeFi module alongside plug-and-play headers for every sensor pod (`J2` PPG+TMP117 JST-SH, `J3` PMS5003 JST-GH, `J4..J7` female sockets for GNSS/OLED/BME280/MPU6050) and an active 5 V magnetic buzzer driver (`Q1` AO3400A + `D1` 1N4148WS flyback). Automated verification (`verify_manufacturing_release.py`) enforces 0 ERC/DRC errors, pinmap contract parity with `shrikefi_pinmap.h`, JLCPCB/PCBWay DFM checks, 32 LCSC-matched BOM/CPL entries, Gerber X2 + Excellon drills, IPC-D-356 netlist, and STEP 3D export. See [`MANUFACTURING_CHECKLIST.md`](hardware/pcb/rev0_carrier/fabrication_release/MANUFACTURING_CHECKLIST.md).

---

## Clinical Intelligence & Multi-Hazard TinyML Stack

* **Input Vector (6 Features):** `HR` (BPM), `RMSSD` (ms, vagal HRV), `SpO2` (%), `Ambient Temp` (°C), `Relative Humidity` (%), `PM2.5` (µg/m³).
* **Model Architecture (`6 → 24 → 16 → 3`):** 2 ReLU hidden layers + 3 independent Logistic Sigmoid outputs (**Heat Stroke**, **Air Pollution**, **Flood / Hypothermia**), totaling **619 parameters** (**576 MACs**).
* **Two Bit-Compatible Execution Backends:**
  1. **ForgeFPGA Hardware NPU (`nn_int8_accelerator.v`):** Pure integer/fixed-point RTL using 2 hard BRAMs + 256-byte Sigmoid LUT, executing in **129.20 µs** deterministic hardware time.
  2. **ESP32-S3 Software Fallback (`nn_risk_model_int8.c`):** Per-tensor INT8 weights trained with Quantization-Aware Training (QAT) on subject-split PhysioNet BIDMC + MIMIC-III physiology and aligned Rothfusz/EPA/cold-guard teachers, dequantized on the ESP32-S3 single-precision FPU (`float` only, `-Wdouble-promotion` clean), achieving **91.79% teacher-distillation agreement** on the v2.1 validation split (`91.52%` FP32 reference; `94.42%` on strict subject-held-out clinical physiology; `0.00%` warm-weather flood FP). See [`docs/AI_SYSTEM_AUDIT.md`](docs/AI_SYSTEM_AUDIT.md) for the complete 3-way parity report, confusion matrices, and BIDMC real-waveform validation.
* **Rule-Based Clinical & Environmental Fusion (`firmware/core/`):**
  * **mNEWS2 Early Warning Triage** (Royal College of Physicians; fingertip temperature row deliberately withheld to avoid false hypothermia alerts).
  * **Moran Physiological Strain Index (PSI)** with explicit provenance (`CORE` from reference-anchored TMP117, `EST` fallback, or `NONE`).
  * **NOAA Steadman / Rothfusz Heat Index** & barometric rate-of-fall cyclone detector.
  * **EPA/Barkjohn (2021) + AirGradient PMS5003 Correction** paired with a project PM2.5–HRV autonomic-strain heuristic (motivated by Brook et al., *Circulation* 2010).
  * **Elgendi-style PPG SQI** & **Charlton (2018) PPG-derived Respiratory Rate**.

---

## Offline Dashboards (Zero CDN, Zero Cloud)

### 1. VALOR Web Dashboard (`firmware/shrikefi/dashboard/valor_dashboard.html`)
A single self-contained offline HTML/JS application (also gzipped into ESP32-S3 flash at `http://192.168.4.1/desktop` over SoftAP `VALOR-0081`). Connects directly to the ESP32-S3 via Chrome/Edge **Web Serial** or SoftAP HTTP `/status.json`, and runs 6 built-in disaster profiles when no board is connected. Launches via `launch_web_dashboard.bat`. See [`firmware/shrikefi/dashboard/README.md`](firmware/shrikefi/dashboard/README.md).

### 2. Native Win32 Oscilloscope GUI (`firmware/shrikefi/shrikefi_dashboard.c`)
Pure-C Win32 GDI 60 FPS desktop application with zero external runtime dependencies, plotting live optical PPG waveforms, vital biomarkers, mNEWS2 triage, and multi-hazard gauges (`launch_dashboard.bat`).

---

## Quickstart: Simulate, Test & Build

### 1. Simulate the FPGA Accelerator (Icarus Verilog)
```bash
# Standalone INT8 TinyML NPU (20 golden vectors, exact 6,460 cycles)
iverilog -o sim_nn.vvp hardware/common/tb_nn_int8_accelerator.v hardware/common/nn_int8_accelerator.v hardware/common/sync_dpram_512x8.v
vvp sim_nn.vvp

# Full ShrikeFi ForgeFPGA v2.0 3-in-1 Coprocessor (PPG + NPU + Watchdog + SPI v2.0, 26/26 checks)
iverilog -o sim_shrikefi.vvp hardware/shrikefi/tb_forgefpga_system.v hardware/shrikefi/forgefpga_ppg_top.v hardware/shrikefi/spi_target.v hardware/common/moving_average_8tap.v hardware/common/ppg_peak_detector.v hardware/common/nn_int8_accelerator.v hardware/common/sync_dpram_512x8.v
vvp sim_shrikefi.vvp

# Verified Xilinx Zynq-7000 AXI4-Lite Baseline (6/6 checks)
iverilog -o sim_ppg.vvp hardware/zynq/tb_ppg_system.v hardware/zynq/axi_ppg_accelerator.v hardware/common/moving_average_8tap.v hardware/common/ppg_peak_detector.v
vvp sim_ppg.vvp
```

### 2. Verify Weights, Flat RTL & Host Firmware Tests
```bash
# Verify BRAM weight image & vendor flat RTL parity
python3 firmware/core/export_fpga_nn_weights.py --check
python3 hardware/shrikefi/gen_flat_source.py --check

# Run full Windows host test suite (incl. 20/20 FPGA NPU bridge & CRC tests)
firmware\shrikefi\run_host_test.bat --no-pause

# Or on Linux / macOS: run core firmware unit tests
make -C firmware/zynq test
```

### 3. Build & Flash ESP32-S3 Firmware (Auto-Programs ForgeFPGA at Boot)
```powershell
. C:\Espressif\frameworks\esp-idf-v5.5.5\export.ps1
idf.py -C firmware\shrikefi build
idf.py -C firmware\shrikefi -p COM4 flash monitor
```
In the serial monitor, run `nnbench` (FPGA vs. MCU INT8 benchmark), `selftest` (I2C/UART/FPGA/buzzer diagnostics), or hold ESP32 `RESET` > 2.6 s to trigger the autonomous FPGA watchdog beacon on blue LED `D12`.

---

## Repository Directory Structure

```text
.
├── hardware/
│   ├── common/                           # Vendor-agnostic synthesizable Verilog RTL (0 DSP, 0 latches)
│   │   ├── moving_average_8tap.v         # O(1) running-sum 8-tap PPG noise filter
│   │   ├── ppg_peak_detector.v           # 4-state systolic crest FSM + configurable TICK_SHIFT prescaler
│   │   ├── nn_int8_accelerator.v         # Constant-time 6->24->16->3 INT8 TinyML NPU (6,460 cycles)
│   │   ├── sync_dpram_512x8.v            # Portable 512x8 synchronous dual-port BRAM model
│   │   ├── nn_bram0_init.hex / _bram1_   # Verified BRAM initialization images for RTL simulation
│   │   ├── tb_nn_int8_accelerator.v      # Standalone NPU testbench (20/20 golden vectors)
│   │   └── tb_ppg_peak_detector.v        # Peak detector unit testbench (4/4 passing)
│   ├── shrikefi/                         # Active target: Renesas ForgeFPGA SLG47910 + ESP32-S3
│   │   ├── forgefpga_ppg_top.v           # v2.0 3-in-1 coprocessor top (PPG + NPU + WDT + SPI v2.0)
│   │   ├── spi_target.v                  # 2-stage CDC SPI Mode 0 target
│   │   ├── tb_forgefpga_system.v         # Full-system SPI/DSP/NPU/WDT testbench (26/26 passing)
│   │   ├── gen_flat_source.py            # Generates flat vendor RTL + checks parity in CI
│   │   ├── convert_bitstream.py          # Converts FPGA_bitstream_MCU.bin -> forgefpga_bitstream.h
│   │   ├── forgefpga_project/            # Renesas Go Configure / ForgeFPGA Workshop project (.ffpga)
│   │   ├── synthesis_evidence/           # Raw post-route utilization & 50 MHz timing logs
│   │   └── README.md                     # Detailed ShrikeFi RTL & fit documentation
│   ├── zynq/                             # Verified Xilinx Zynq-7000 baseline (v1.0-zynq-SIH)
│   │   ├── axi_ppg_accelerator.v         # Decoupled AMBA AXI4-Lite slave + dual-channel PPG DSP
│   │   ├── tb_ppg_system.v               # Self-checking AXI4-Lite testbench (6/6 passing)
│   │   └── synthesis_evidence/           # Vivado utilization & timing reports
│   └── pcb/rev0_carrier/                 # Fabrication-ready 2-layer KiCad 10 Rev 0 Carrier PCB
│       ├── valor-rev-0-carrier.kicad_*   # Schematic, routed PCB, BOM/CPL/Gerbers/STEP release
│       └── verify_manufacturing_release.py # 8-stage automated pre-tapeout verification suite
│
├── firmware/
│   ├── core/                             # Platform-agnostic clinical, DSP & TinyML C11 core
│   │   ├── disaster_risk_engine.c / .h   # Multi-hazard fusion, Moran PSI, FPGA NPU + MCU fallback
│   │   ├── nn_risk_model_int8.c / .h     # Quantized 6->24->16->3 TinyML kernel + u8 codecs
│   │   ├── export_fpga_nn_weights.py     # Generates BRAM hex + C header & verifies FP32 parity
│   │   ├── nn_fpga_bram_image.h          # 944-byte BRAM0/BRAM1 + Sigmoid LUT image for ESP32 boot
│   │   ├── clinical_vitals_engine.c      # Royal College of Physicians mNEWS2 triage
│   │   ├── hrv_analysis.c / spo2_engine.c / ppg_sqi.c / ppg_respiratory_rate.c
│   │   ├── pm25_correction.c / pressure_trend.c / skin_thermal.c / fpga_clock_est.c
│   │   └── accuracy_evaluator.c          # MIMIC-III triage evaluator (94.11% acc / 58.18% sens)
│   ├── shrikefi/                         # ESP-IDF v5.5.5 dual-core FreeRTOS application
│   │   ├── main_shrikefi.c               # Core 0 PPG/SPI2 + Core 1 triage/NPU/OLED/SoftAP
│   │   ├── shrikefi_link_driver.c / .h   # SPI2 bitstream programmer + v2.0 NPU/WDT/BRAM protocol
│   │   ├── forgefpga_bitstream.h         # Embedded 46,408-byte ForgeFPGA v2.0 bitstream (SHA 50e7e109)
│   │   ├── test_fpga_nn_bridge.c         # 20/20 host test suite for SPI v2.0, CRC & fallback
│   │   ├── web_status.c / dashboard/     # 100% offline SoftAP + Web Serial HTML dashboard
│   │   └── README.md                     # Bring-up, flashing & runtime verification guide
│   └── zynq/                             # Zynq PS drivers, simulation demo & unit test suite
│
├── docs/
│   ├── PROJECT_CONTEXT.md                # Complete A->Z engineering reference (single source of truth)
│   ├── AI_SYSTEM_AUDIT.md                # Reproducible 3-way FP32/INT8/FPGA AI audit & scorecard
│   ├── HARDWARE_TEST_CHECKLIST.md        # Step-by-step board & fingertip sensor verification runbook
│   ├── BENCH_VALIDATION.md               # Hardware bench characterization & calibration runbook
│   ├── VALOR_WEARABLE_PCB_DESIGN_GUIDE.md# Bare-IC 44 mm wrist wearable PCB design intent
│   └── images/shrike_fi_pinouts.svg      # Vector interconnect diagram
│
├── data/mimic/                           # MIMIC-III demo validation fixtures (98 subjects)
├── scripts/check_presentation_claims.py  # Automated technical-claim & silicon-number gate
├── tools/check_doc_links.py              # Automated Markdown link verifier
└── .github/workflows/                    # CI (Verilator, Icarus, GCC, MIMIC, PCB, ESP-IDF, docs)
```

---

## Documentation Index

* **[`docs/PROJECT_CONTEXT.md`](docs/PROJECT_CONTEXT.md)** — Complete A→Z system reference (pin maps, FreeRTOS tasks, API contracts, clinical formulas, known limitations).
* **[`docs/AI_SYSTEM_AUDIT.md`](docs/AI_SYSTEM_AUDIT.md)** — Reproducible A→Z AI system audit: 3-way FP32/INT8/FPGA parity, confusion matrices, MIMIC-III regime evaluation, and teacher drift.
* **[`hardware/shrikefi/README.md`](hardware/shrikefi/README.md)** — ForgeFPGA v2.0 RTL architecture, SPI v2.0 protocol, flat-source generation, and synthesis details.
* **[`hardware/shrikefi/synthesis_evidence/README.md`](hardware/shrikefi/synthesis_evidence/README.md)** — Complete post-route silicon fit history and timing reports.
* **[`firmware/shrikefi/README.md`](firmware/shrikefi/README.md)** — ESP32-S3 build, flashing, boot-time FPGA programming, and runtime bring-up guide.
* **[`hardware/pcb/rev0_carrier/fabrication_release/MANUFACTURING_CHECKLIST.md`](hardware/pcb/rev0_carrier/fabrication_release/MANUFACTURING_CHECKLIST.md)** — Rev 0 carrier PCB sign-off and fabrication checklist.

---

## License & Attribution

Developed for the **Smart India Hackathon 2026 (SIH26181)**.
All Verilog RTL, C firmware, Python verification tools, and documentation are released under the [MIT License](LICENSE).
