# ShrikeFi Hardware — VALOR v2.0 3-in-1 Coprocessor (Renesas ForgeFPGA `SLG47910`)

Synthesizable Verilog RTL, Renesas Go Configure / ForgeFPGA Workshop project, and post-route synthesis evidence for the **ShrikeFi** target: an **ESP32-S3** paired over a **4-wire SPI Mode 0 v2.0 link** with a **Renesas ForgeFPGA `SLG47910`** (1,120 five-input LUTs, 140 CLBs, 8 hard 4k BRAMs). See [`docs/PROJECT_CONTEXT.md`](../../docs/PROJECT_CONTEXT.md) for full system context.

## What Runs on the ForgeFPGA (v2.0 3-in-1 Architecture)

1. **Real-Time PPG DSP Pipeline:** 8-tap $O(1)$ running-sum boxcar filter (`moving_average_8tap.v`, 0 DSP) + 4-state systolic crest detector (`ppg_peak_detector.v`) with 250 ms refractory blanking, runtime-configurable threshold (`CMD 0xD0`), and `TICK_SHIFT=16` prescaled crest timestamps (1.31 ms/tick, 5.37 s non-wrapping range).
2. **Constant-Time INT8 TinyML NPU (`nn_int8_accelerator.v`):** Pure-Verilog `6 → 24 → 16 → 3` multi-hazard MLP (**0 DSP, 0 FPU, 0 latches**) executing in an exact **6,460 cycles (129.20 µs @ 50 MHz)** using **2 hard North-bank 4k BRAMs** (`BRAM0`: W1, int16 biases, M1..M3, 256B Sigmoid LUT; `BRAM1`: W2, W3) and a **64×8 distributed LUTRAM** (`8× RAM64X1D`).
3. **Autonomous Hardware Safety Watchdog:** 4-bit maximal XNOR LFSR clocked from the FPGA's internal 50 MHz oscillator (~2.52 s timeout). If the ESP32-S3 halts or stops sending SPI frames, the FPGA autonomously strobes blue LED `D12` (`PIN_7`) at ~6 Hz.

## RTL Layout

| File | Purpose |
|---|---|
| `forgefpga_ppg_top.v` | Top-level v2.0 3-in-1 coprocessor: CS-framed SPI v2.0 command router, PPG DSP + INT8 NPU instantiation, BRAM write bus, and 4-bit LFSR hardware watchdog |
| `spi_target.v` | Mode 0 SPI target with 2-stage SCK/SS/MOSI CDC synchronizers into the 50 MHz clock domain |
| `../common/moving_average_8tap.v` | 8-tap running-sum moving-average filter — shared with Zynq baseline |
| `../common/ppg_peak_detector.v` | 4-state systolic crest FSM + unified 28-bit prescaler (`TICK_SHIFT=16` on ForgeFPGA, `0` on Zynq) |
| `../common/nn_int8_accelerator.v` | 11-state constant-time INT8 TinyML NPU (shared 20-bit commutative shift-and-add ALU, zero-adder LUTRAM & Sigmoid LUT) |
| `../common/sync_dpram_512x8.v` | Portable 512×8 synchronous dual-port BRAM model matching SLG47910 active-LOW control polarity |
| `tb_forgefpga_system.v` | Self-checking full-system SPI + DSP + NPU + WDT testbench (**26 checks**) |
| `gen_flat_source.py` | Generates the single-file flat source (`forgefpga_project/ffpga/src/forgefpga_ppg_top.v`) + vendor sim testbench |
| `convert_bitstream.py` | Converts `FPGA_bitstream_MCU.bin` into `firmware/shrikefi/forgefpga_bitstream.h` with SHA-256 verification |
| `forgefpga_project/` | Renesas Go Configure / ForgeFPGA Workshop project (`FPGA-SHRIKE.ffpga`, North BRAM enabled, 91 pre-bound I/O Planner records, 50 MHz SDC constraint) |
| `forgefpga_pins.pcf` / `.pdc` | Physical I/O placement constraints |
| `build_shrikefi_sim.bat` | Compiles and runs `tb_forgefpga_system.v` with Icarus Verilog |

### Shared Vendor-Agnostic RTL & Flat Vendor Source Set

`forgefpga_ppg_top.v` instantiates `moving_average_8tap`, `ppg_peak_detector`, and `nn_int8_accelerator` from `hardware/common/` rather than maintaining hand-pasted duplicates. The Renesas vendor toolchain consumes a single flat source file generated deterministically by `gen_flat_source.py`:

```bash
python hardware/shrikefi/gen_flat_source.py          # regenerate flat RTL + sim copy
python hardware/shrikefi/gen_flat_source.py --check  # fail if stale (enforced in CI)
```

## Simulation

```bat
cd hardware\shrikefi
build_shrikefi_sim.bat
```

Expected result: `RESULTS: 26 passed, 0 failed (out of 26 checks)`.

Standalone NPU golden testbench (20 quantized vectors, exact 6,460-cycle check):

```bash
iverilog -o sim_nn.vvp hardware/common/tb_nn_int8_accelerator.v hardware/common/nn_int8_accelerator.v hardware/common/sync_dpram_512x8.v
vvp sim_nn.vvp
# Expected: 20 passed, 0 failed
```

## Post-Route Silicon Results (VALOR v2.0 — 2026-12-05)

Latest post-route fitter run (`synthesis_evidence/resource_utilization_v2_npu_2026-12-05.log` and `synthesis_evidence/timing_summary_v2_npu_2026-12-05.log`, constrained at 50 MHz):

| Resource / Metric | Verified Post-Route Usage |
|---|---|
| **CLB LUT5s** | **755 / 1120 (67.41%)** (`691` logic + `64` distributed LUTRAM, `0` SRL16E) |
| **Flip-Flops** | **443 FFs** (392 CLB + 51 IOB) |
| **CLBs** | **139 / 140 (99.29%)** — 1 CLB spare (binding silicon constraint) |
| **Hard 4k BRAMs** | **2 / 8 (25.00%)** — North bank `BRAM0` + `BRAM1` |
| **PLLs / OSCs** | **0 / 1 PLL**, **1 / 1 internal 50 MHz OSC** (`CLK_t[0:0]_N_out0/1` clock North BRAMs) |
| **Post-Route Timing @ 50 MHz** | **WNS +4.789 ns**, **TNS 0 ps** (0 failing of 1,840 endpoints), **Fmax 65.746 MHz** |
| **Bitstream Image** | `46,408` bytes, SHA-256 `50e7e1092da37ad7b1698b307a173d70fd629e1eb84aa21f2138642201a4d438` |

> **Historical note:** Earlier superseded builds (443 LUT5 parallel link; 533 LUT5 / 118 CLB v1.0 PPG-only SPI link) are archived for comparison in [`synthesis_evidence/README.md`](synthesis_evidence/README.md). Do not quote superseded counts for the current v2.0 bitstream.

## SPI v2.0 Interconnect Protocol

SPI Mode 0, MSB first, 1 MHz runtime / 16 MHz boot bitstream load:

* **Single-byte CS frame (legacy PPG):** MOSI carries the 8-bit optical sample; MISO returns `{beat_latched, filt_sample[6:0]}` and queues a 5-byte `0xC3` IBI burst on each detected crest.
* **Multi-byte CS frames (v2.0 commands):**
  * `0xA0` (4 bytes): Read magic `0x56` (`'V'`), status byte `{4'b0101, wdt_tripped_sticky, weights_loaded, nn_busy, nn_done_latched}`, version `0x20`; clears sticky WDT flag.
  * `0xB0` (`3 + N` bytes): Burst write to `BRAM0` (`bank=0`) or `BRAM1` (`bank=1`) with auto-incrementing 9-bit address.
  * `0xC0` (7 bytes): Write 6 quantized `uint8` features and trigger constant-time 6,460-cycle NPU execution.
  * `0xC1` (8 bytes): Read `status`, `out_heat`, `out_poll`, `out_flood`, `cycle_count[15:8]`, `cycle_count[7:0]` (`0x193C`), and running XOR-CRC.
  * `0xD0` (2 bytes): Dynamically update the peak detector systolic threshold register.

## Rebuilding the Bitstream

1. Regenerate derived sources if RTL or NN weights changed:
   ```bash
   python firmware/core/export_fpga_nn_weights.py
   python hardware/shrikefi/gen_flat_source.py
   ```
2. Open `hardware/shrikefi/forgefpga_project/FPGA-SHRIKE.ffpga` in **Renesas Go Configure Software Hub** (confirm **North BRAM = ON** in NVM settings), run **Synthesize** and **Generate Bitstream**.
3. Embed the new bitstream into the ESP32-S3 firmware header and verify parity:
   ```bash
   python hardware/shrikefi/convert_bitstream.py
   python hardware/shrikefi/convert_bitstream.py --check
   ```
