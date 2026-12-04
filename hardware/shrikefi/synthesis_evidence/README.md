# ShrikeFi ForgeFPGA synthesis evidence

Raw fitter reports for the ShrikeFi target. There are **seven files** here, covering
the retired parallel link, historical SPI fits, and the current **v2.0 3-in-1 Edge Coprocessor**
(PPG DSP + constant-time INT8 TinyML NPU + autonomous hardware watchdog), so nobody quotes a superseded fit.

| File | Design | Status |
|---|---|---|
| `resource_utilization_parallel_link_superseded.log` | 4-bit parallel link | **Superseded** — the interconnect was replaced |
| `resource_utilization_spi_link.log` | 4-wire SPI link + 32-bit IBI burst | **Superseded** — 2026-10-19 fit, before crest timestamping |
| `timing_summary_spi_link_50mhz.log` | 4-wire SPI link + 32-bit IBI burst | **Superseded** — first fit checked against a real 50 MHz constraint, 2026-10-20 |
| `resource_utilization_spi_link_crest_2026-11-02.log` | SPI v1.0 + crest timestamping | **Superseded** — 2026-11-02 fitter run (PPG DSP only) |
| `timing_summary_spi_link_crest_2026-11-02.log` | SPI v1.0 + crest timestamping | **Superseded** — 2026-11-02 fit, 50 MHz constraint |
| `resource_utilization_v2_npu_2026-12-05.log` | **VALOR v2.0 3-in-1 Coprocessor** (PPG DSP + INT8 NPU + WDT) | **Current** — 2026-12-05 post-route fitter run |
| `timing_summary_v2_npu_2026-12-05.log` | **VALOR v2.0 3-in-1 Coprocessor** (PPG DSP + INT8 NPU + WDT) | **Current** — 2026-12-05 post-route timing @ 50 MHz |

All are byte-identical copies of Renesas ForgeFPGA Workshop fitter output
(`forgefpga_project/ffpga/build/resource-utilization-report.log` and
`.../PNR_TIMING.log`); the whole `ffpga/build/` tree is gitignored, so these are
the tracked copies. `resource_utilization_spi_link.log` is still byte-identical
after the 2026-10-20 constrained re-fit: adding the clock constraint moved
routing but changed no resource count. The timing file is the report header only
— the full `PNR_TIMING.log` is 6.8 MB of per-path detail and the header carries
the summary.

## Why there are two

Commit `a44013f` (2026-09-12 23:24) replaced the 4-bit parallel MCU link with a
4-wire SPI target and replaced the PLL clocking with the on-chip oscillator. The
older log was committed *before* that rewrite, so its numbers describe a design
that no longer exists.

The port signature makes the difference unambiguous — it is visible directly in
each log:

| Field | parallel link (superseded) | SPI link (current) |
|---|---|---|
| RTL input ports | 8 | 4 |
| RTL output ports | 6 | 5 |
| GPIOs | 1 / 19 | 5 / 19 |
| PLLs | **1 / 1** | **0 / 1** |
| OSCs | 0 / 1 | **1 / 1** |

## Comparison

| Resource | parallel link (superseded) | SPI v1.0 + crest timestamp (2026-11-02) | **VALOR v2.0 3-in-1 Coprocessor (current)** |
|---|---|---|---|
| CLB LUT5s | 443 / 1120 (39.55%) | 533 / 1120 (47.59%) | **755 / 1120 (67.41%)** |
| — of which Lut5 (logic) | 443 | 533 | **691 (61.70%)** |
| — as shift-register (`SRL16E`) | 0 | 0 | **0 (0.00%)** |
| — as distributed LUTRAM (`RAM64X1D`) | 0 | 0 | **64 (20.00% of RAM CLBs)** |
| FFs | 353 | 367 (362 CLB + 5 IOB) | **443** (392 CLB + 51 IOB) |
| CLBs | 85 / 140 (60.71%) | 118 / 140 (84.29%) | **139 / 140 (99.29%)** |
| Hard 4k BRAMs | 0 / 8 | 0 / 8 | **2 / 8 (25.00%, North bank `BRAM0` + `BRAM1`)** |
| PLLs | 1 / 1 (100%) | 0 / 1 (0%) | **0 / 1 (0%)** |
| OSCs | 0 / 1 | 1 / 1 (100%) | **1 / 1 (100%)** |
| Post-Route Timing @ 50 MHz | unconstrained | WNS +7.131 ns / Fmax 77.712 MHz | **WNS +4.789 ns / TNS 0 / Fmax 65.746 MHz** |

Consequences worth knowing:

* **The footprint figures previously quoted in older revisions (`443 LUT5s`, `533 LUT5s`) belong to superseded builds.**
  The v2.0 bitstream adds a full constant-time INT8 TinyML accelerator (`6 → 24 → 16 → 3`), two hard North-bank 4k BRAMs, a 64×8 distributed LUTRAM activation scratchpad (`8× RAM64X1D`), a CS-framed SPI v2.0 command router with XOR-CRC, and an autonomous 4-bit LFSR hardware safety watchdog — all inside the single 140-CLB SLG47910 tile.
* **CLB packing (`139 / 140 = 99.29%`) is the binding constraint.** Fitting the full 3-in-1 coprocessor inside 140 CLBs required five deliberate RTL area-optimization passes (shared 20-bit commutative shift-and-add ALU, preloaded `+16384` rounding, zero-adder bit-7 Sigmoid index flip, zero-adder LUTRAM addressing, unified 28-bit `sys_cnt` prescaler with `TICK_SHIFT=16`, and 1-LUT2 4-bit XNOR LFSR watchdog), shrinking synthesis from 1,590 cells / 83 `CARRY4` down to 933 cells / 35 `CARRY4`. Only **1 CLB remains free**, so any further RTL addition requires a fresh fitter run before claiming it fits.
* **The PLL remains completely free (`0 / 1`).** The design runs off the SLG47910 internal 50 MHz oscillator (`OSC_EN`), and `CLK_t[0:0]_N_out0/1` distribute `clk` directly to North `BRAM0`/`BRAM1`.

## Fit history of the SPI design

Every figure below is a real measurement of a different netlist. Quote only the
last row as current.

| Fit | CLB LUT5s | FFs | CLBs | What changed |
|---|---|---|---|---|
| 2026-09-16 | 342 / 1120 (30.54%) | 194 | 76/140 | shared `hardware/common/` sources + internal power-on reset |
| 2026-09-21 | 363 / 1120 (32.41%) | 202 | 75/140 | `STATE_ARMED` positive-slope gate (H-01) |
| 2026-10-17 | 362 / 1120 (32.32%) | 204 | 74/140 | re-fit of the pre-burst flat source; bitstream `2b204d00…` |
| 2026-10-18 | 535 / 1120 (47.77%) | 303 | 108/140 | 32-bit IBI burst (`0xC3`) + dummy-byte suppression; bitstream `50623aa2…` |
| 2026-10-19 | **515 / 1120 (45.98%)** | **303** | **105/140 (75.00%)** | `crest_fall_min` raised from peak/8 to **peak/4** to reject the dicrotic notch; bitstream `d9d58daa…` |

| 2026-10-20 | 515 / 1120 (45.98%) | 303 | 105/140 (75.00%) | no RTL change: a real 50 MHz `create_clock` was added, so this is the first fit timed against its actual clock; bitstream `6930ba88…` |
| 2026-11-02 | 533 / 1120 (47.59%) | 367 | 118/140 (84.29%) | peak detector latches the crest **timestamp**, not just the crest flag; bitstream `494eedb8…` |
| 2026-12-05 | **755 / 1120 (67.41%)** | **443** | **139/140 (99.29%)** | **VALOR v2.0 3-in-1 Coprocessor**: prescaled PPG DSP (`TICK_SHIFT=16`) + constant-time INT8 TinyML NPU (`6→24→16→3`, 2 North BRAMs + 64×8 LUTRAM) + autonomous 4-bit LFSR hardware watchdog + CS-framed SPI v2.0 router; bitstream `50e7e109…` |

The 2026-11-02 crest-timestamping change is the +64 FFs: the detector now
captures a 32-bit cycle counter at the systolic crest so the firmware can compute
IBI to the FPGA sample clock instead of to the SPI poll rate. That is the
capability the interval math depends on, and it is why CLB occupancy jumped from
75.00% to 84.29% — a 13-CLB increase for a change that touched only 18 LUT5s.
That asymmetry is the thing to remember when judging headroom: on this part,
widening a datapath costs CLBs far faster than it costs LUTs.

The 2026-10-19 crest refit was **smaller** than the 2026-10-18 burst fit:
515 LUT5s / 303 FFs / 105 CLBs, with **35 CLBs free**. That change was a constant
bit-select in an existing comparator, so it was consistent with fitter variation
and not a resource increase.

The 342 → 363 delta was the slope comparison added to the peak detector's arm
condition, which stops a still-decaying pulse tail from being counted as a
second beat. The 2026-10-17 re-fit of the same pre-burst sources landed at 362
LUT5s / 204 FFs (one LUT fewer, two FFs more), which is normal fitter variation.

The jump to 535 LUT5s / 303 FFs is the **IBI burst feature, not fitter noise**:
the FPGA now latches a 32-bit IBI and queues the five-byte `0xC3` response,
which widens the interval/IBI counters and adds the burst state machine and
byte-select muxes. It also suppresses the dummy MOSI bytes during a burst so
they never enter the 8-tap filter. That is a deliberate capability increase; it
is still well inside the fabric, but it is no longer a "small" fit.

## Timing: constrained at 50 MHz and closed (2026-10-20)

Until 2026-10-20 the project carried **no clock constraint at all**:
`forgefpga_pins.pcf` declares only `set_io` lines and `FPGA-SHRIKE.ffpga` had an
empty `<timing-constraints/>` element, so the fitter auto-constrained every
register to a **2000 ps (500 MHz)** placeholder. Every WNS reported before that
date was therefore measured against a frequency this design never runs at, and
was unusable in both directions.

The project now has `ffpga/timing-constraints/timing_constraints.sdc`, referenced
from `FPGA-SHRIKE.ffpga`, and it contains one line:

```tcl
create_clock -name clk {clk} -period 20.000 -waveform {0 10.000}
```

That is the **complete** constraint, because the design has exactly one clock:
`clk`, the SLG47910 internal 50 MHz oscillator (`clk_en -> OSC_EN`; it has no
`set_io` line because it is an internal resource, not a pin). `spi_sck` is **not**
a clock domain — the SPI lines are sampled inside the `clk` domain. The ESP32
drives SCK at 1 MHz for the runtime link and 16 MHz while flashing, both far
below 50 MHz, so a second `create_clock` and a `set_clock_groups` would describe
hardware that does not exist. The syntax follows Renesas AN-FG-036 and the
installed `an-fg-024` example project verbatim.

`PNR_TIMING.log` from the 2026-10-20 constrained run reports, at POST-ROUTE:

```
Group        No. Clocks  No. Clock Pairs  WNS(ps)  TNS(ps)  TNS Endpoints
<DEFAULT>    1           1                +7316    0        0
```

| Clock | Constrained period | Waveform | Achievable period | Achievable frequency |
|---|---|---|---|---|
| `clk` | **20,000 ps (50 MHz)** | (0, 10,000) | 12,683 ps | 78.846 MHz |

**WNS +7,316 ps (+7.316 ns), TNS 0, zero failing endpoints** across 1260
endpoints: the design closes timing at the 50 MHz it is specified for, and the
fitter still finds headroom to 78.846 MHz. The tracked copy is
`timing_summary_spi_link_50mhz.log`.

The earlier unconstrained run reported `-9357 ps` against `(auto) 2000 ps` with
an achievable period of 11,356 ps (88.059 MHz); the 2026-10-18 run reported
-10.219 ns / 81.846 MHz. Both are historical. Adding the constraint changed
routing without changing resources: the bitstream hash moved from `d9d58daa…` to
`6930ba88…`, while `resource_utilization_spi_link.log` is byte-identical.

## Timing: re-fit after crest timestamping (2026-11-02)

The crest-timestamp change was re-fitted against the same 20,000 ps constraint:

```
Group        No. Clocks  No. Clock Pairs  WNS(ps)  TNS(ps)  TNS Endpoints
<DEFAULT>    1           1                +7131    0        0
```

| Clock | Constrained period | Waveform | Achievable period | Achievable frequency |
|---|---|---|---|---|
| `clk` | **20,000 ps (50 MHz)** | (0, 10,000) | 12,868 ps | **77.712 MHz** |

**WNS +7,131 ps (+7.131 ns), TNS 0, zero failing endpoints** across 1664
endpoints (up from 1260, which is the 64 added timestamp flops plus their fan-out).
The design still closes 50 MHz with 7.1 ns to spare; achievable frequency fell
from 78.846 to 77.712 MHz, which is the expected direction for 64 more flip-flops
and nothing to be alarmed about. Tracked copy:
`timing_summary_spi_link_crest_2026-11-02.log`.

## Timing: VALOR v2.0 3-in-1 Coprocessor (2026-12-05, current)

The full v2.0 3-in-1 design (PPG DSP + INT8 NPU with 2 hard BRAMs + autonomous watchdog) closes post-route static timing cleanly against the same 20,000 ps (50 MHz) constraint:

```
Group        No. Clocks  No. Clock Pairs  WNS(ps)  TNS(ps)  TNS Endpoints
<DEFAULT>    1           1                +4789    0        0
```

| Clock | Constrained period | Waveform | Achievable period | Achievable frequency |
|---|---|---|---|---|
| `clk` | **20,000 ps (50 MHz)** | (0, 10,000) | 15,210 ps | **65.746 MHz** |

**WNS +4,789 ps (+4.789 ns), TNS 0, zero failing endpoints** across **1,840 endpoints** (+31.5% frequency margin over 50 MHz). Tracked copies: `resource_utilization_v2_npu_2026-12-05.log` and `timing_summary_v2_npu_2026-12-05.log`. Bitstream SHA-256: `50e7e1092da37ad7b1698b307a173d70fd629e1eb84aa21f2138642201a4d438` (46,408 bytes, North BRAM enabled in NVM).

## Reproducing

`forgefpga_project/` is the vendor project (open `FPGA-SHRIKE.ffpga` in Renesas
Go Configure Software Hub / ForgeFPGA Workshop; ensure **North BRAM = ON**).
Regenerate the flat source set, BRAM weight header, and bitstream C header, then verify:

```
python firmware/core/export_fpga_nn_weights.py --check
python hardware/shrikefi/gen_flat_source.py --check
python hardware/shrikefi/convert_bitstream.py --check
```

All three must pass before a fit is meaningful. The RTL testbenches are separate gates:
run `build_shrikefi_sim.bat` from `hardware/shrikefi/` and expect **26/26 checks passing**
plus `hardware/common/tb_nn_int8_accelerator.v` (**20/20 vectors passing**, exact `6,460` cycles).
