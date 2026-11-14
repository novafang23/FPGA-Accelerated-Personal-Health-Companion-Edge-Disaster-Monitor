# VALOR Rev 0 Carrier PCB — Pre-Manufacturing & PCBA Sign-Off Checklist

**Project:** SIH26181 — FPGA-Accelerated Personal Health Companion & Edge Disaster Monitor (`VALOR`)  
**Board Revision:** `valor-rev-0-carrier` (Rev 0 Plug-and-Play Carrier for Vicharak Shrike-fi)  
**Verification Status:** **8 / 8 Pre-Manufacturing Tape-Out Stages PASSED (0 ERC errors, 0 DRC errors, 0 warnings, 0 unconnected items, 0 schematic parity issues)**

---

## 1. Files to Upload to Fabrication House (JLCPCB / PCBWay)

| Order Step | Artifact File Name | Description |
| :--- | :--- | :--- |
| **1. Bare PCB Fabrication** | `VALOR-Rev0-Carrier-Gerbers.zip` | 12-file archive: `F_Cu.gtl`, `B_Cu.gbl`, `F_Mask.gts`, `B_Mask.gbs`, `F_Silkscreen.gto`, `B_Silkscreen.gbo`, `F_Paste.gtp`, `B_Paste.gbp`, `Edge_Cuts.gm1`, `PTH.drl` (154 plated drills), `NPTH.drl` (4 unplated M2.5 mounting holes), `job.gbrjob` |
| **2. Bare-Board Flying-Probe Electrical Test** | `VALOR-Rev0-Carrier-IPCD356.d356` | IPC-D-356A netlist covering all 19 active nets (`5V`, `3V3`, `GND`, `I2C_SDA`, `I2C_SCL`, `GPS_TX`, `GPS_RX`, `PMS_TX`, `PMS_RX`, `BUZZER_OUT`, `BUZZER_GATE`, `BUZZER_SWITCH`, `SOS_CANCEL`, `IO6`, `IO7`, `IO15`, `IO38`, `IO47`, `IO48`) |
| **3. SMT / PCBA Bill of Materials** | `VALOR-Rev0-Carrier-BOM.csv` | 32-component BOM with `Designator,Comment,Footprint,LCSC Part #,MPN,Quantity,DNP` |
| **4. SMT / PCBA Component Placement (CPL)** | `VALOR-Rev0-Carrier-CPL.csv` | Pick-and-Place centroid file (`Designator,Val,Package,Mid X,Mid Y,Rotation,Layer`) in `mm` |
| **5. 3D Mechanical Fit Verification** | `VALOR-Rev0-Carrier.step` | ISO-10303-21 3D STEP assembly model |
| **6. Visual Inspection Reference** | `VALOR-Rev0-Carrier-Schematic.pdf`, `VALOR-Rev0-Carrier-PCB.pdf` | Reference plots for assembly QC |

---

## 2. JLCPCB / PCBWay Bare-Board Order Parameters

| Parameter | Specification | Verified Value |
| :--- | :--- | :--- |
| **Base Material** | FR-4 Standard Tg 135-140 °C | FR-4 |
| **Layers** | 2 Layers (`F.Cu`, `B.Cu`) | 2 Layers |
| **Dimensions** | `90.00 mm x 60.00 mm` | `90.00 mm x 60.00 mm` |
| **PCB Thickness** | `1.6 mm` | `1.6 mm` |
| **Outer Copper Weight** | `1 oz` (`35 µm`) | `1 oz` |
| **Minimum Track / Spacing** | `>= 0.20 mm` (`8 mil`) signal; `0.50 mm` (`20 mil`) power (`5V`, `3V3`) | `0.20 mm` min / `0.50 mm` power |
| **Minimum Via Hole / Pad** | `0.30 mm` drill / `0.45 mm` signal via (`0.60 mm` GND stitching vias) | `0.30 mm` min drill |
| **Surface Finish** | Lead-Free HASL (RoHS) or ENIG | Lead-Free HASL / ENIG |
| **Solder Mask Color** | Green (or Matte Black) | Green |
| **Silkscreen** | White (`F.Silkscreen` with `--subtract-soldermask`) | White |
| **Via Covering** | Tented Vias (Front & Back) | Tented |
| **Flying Probe Test** | 100% Fully Tested (`VALOR-Rev0-Carrier-IPCD356.d356`) | Required |

---

## 3. Complete 32-Component Bill of Materials (LCSC Matched)

| Designator | Value / Comment | Footprint | LCSC Part # | MPN | Qty |
| :--- | :--- | :--- | :--- | :--- | :--- |
| `BZ1` | `TMB12A05 (Active 5V)` | `Buzzer_Beeper:Buzzer_12x9.5RM7.6` | `C96150` | `TMB12A05` | 1 |
| `C1, C3, C5, C7, C9, C12` | `10uF 10V` | `Capacitor_SMD:C_0603_1608Metric` | `C19702` | `CL10A106KP8NNNC` | 6 |
| `C2, C4, C6, C8, C10, C11, C13` | `100nF 50V` | `Capacitor_SMD:C_0603_1608Metric` | `C14663` | `CC0603KRX7R9BB104` | 7 |
| `C14` | `100uF 50V` | `Capacitor_THT:CP_Radial_D8.0mm_P3.50mm` | `C112510` | `ERS1HM101F12OT` | 1 |
| `D1` | `1N4148WS` | `Diode_SMD:D_SOD-323` | `C2128` | `1N4148WS` | 1 |
| `J2` | `MAX30101 TMP117 POD` | `Connector_JST:JST_SH_SM04B-SRSS-TB_1x04-1MP_P1.00mm_Horizontal` | `C160404` | `SM04B-SRSS-TB(LF)(SN)` | 1 |
| `J3` | `PMS5003` | `Connector_JST:JST_GH_BM08B-GHS-TBT_1x08-1MP_P1.25mm_Vertical` | `C133062` | `BM08B-GHS-TBT(LF)(SN)` | 1 |
| `J4, J5, J6, J7` | `GNSS / OLED / BME280 / MPU6050` | `Connector_PinSocket_2.54mm:PinSocket_1x04_P2.54mm_Vertical` | `C2897367` | `PM254-1-04-Z-8.5` | 4 |
| `JA, JB` | `Shrike-fi HEADER A / B` | `Connector_PinSocket_2.54mm:PinSocket_1x19_P2.54mm_Vertical` | `C2897382` | `PM254-1-19-Z-8.5` | 2 |
| `Q1` | `AO3400A` | `Package_TO_SOT_SMD:SOT-23` | `C20917` | `AO3400A` | 1 |
| `R1, R2` | `3.3k` | `Resistor_SMD:R_0603_1608Metric` | `C22978` | `0603WAF3301T5E` | 2 |
| `R3` | `1k` | `Resistor_SMD:R_0603_1608Metric` | `C21190` | `0603WAF1001T5E` | 1 |
| `R4` | `100k` | `Resistor_SMD:R_0603_1608Metric` | `C25803` | `0603WAF1003T5E` | 1 |
| `R5` | `10k` | `Resistor_SMD:R_0603_1608Metric` | `C25804` | `0603WAF1002T5E` | 1 |
| `R6` | `2.2k` | `Resistor_SMD:R_0603_1608Metric` | `C22962` | `0603WAF2201T5E` | 1 |
| `SW1` | `SOS CANCEL 6x6` | `Button_Switch_SMD:SW_SPST_TL3342` | `C2837531` | `KH-6X6X5H-STM` | 1 |

---

## 4. Polarized & Active Component Orientation Sign-Off Table

| Designator | Part | Package | Pin 1 / Cathode / Gate Net | Pin 2 / Anode / Source Net | Pin 3 / Drain Net | Physical Orientation Check |
| :--- | :--- | :--- | :--- | :--- | :--- | :--- |
| `D1` | `1N4148WS` Flyback Diode | `SOD-323` | **Pin 1 (Cathode Bar) = `5V`** | **Pin 2 (Anode) = `BUZZER_SWITCH`** | — | Cathode stripe MUST face `+5V` (East / right at `180°` rotation) so flyback current is clamped without shorting `5V` to `GND` when `Q1` turns on. |
| `BZ1` | `TMB12A05` Active 5V Buzzer | `12x9.5mm RM7.6` | **Pin 1 (`+`) = `5V`** | **Pin 2 (`-`) = `BUZZER_SWITCH`** | — | `+` marking on buzzer case aligns with `(+) ` silkscreen and `Pin 1` at `(4.775, 31.856)`. |
| `C14` | `100uF 50V` Bulk Electrolytic | `D8.0mm P3.50mm` | **Pin 1 (`+` Rectangular Pad) = `5V`** | **Pin 2 (`-` Round Pad) = `GND`** | — | Negative stripe on capacitor body faces East toward Pin 2 (`GND` at `66.25, 28.00`). |
| `Q1` | `AO3400A` N-MOSFET | `SOT-23` | **Pin 1 (Gate) = `BUZZER_GATE`** | **Pin 2 (Source) = `GND`** | **Pin 3 (Drain) = `BUZZER_SWITCH`** | Standard SOT-23 orientation (`0°` at `52.50, 30.00`). |

---

## 5. Plug-and-Play Connector Pinout Verification Table

| Header | Module | Pin 1 | Pin 2 | Pin 3 | Pin 4 | Pin 5 | Silkscreen Legend |
| :--- | :--- | :--- | :--- | :--- | :--- | :--- | :--- |
| `J5` | `SSD1306 OLED (0.96" I2C)` | `GND` | `3V3` | `I2C_SCL` (`GPIO2`) | `I2C_SDA` (`GPIO1`) | — | `1:GND  2:3V3  3:SCL  4:SDA` |
| `J4` | `GY-GPSU3-NEO / L89HS GNSS` | `3V3` | `GPS_TX` (`GPIO17`) | `GPS_RX` (`GPIO16`) | `GND` | — | `1:3V3  2:TX  3:RX  4:GND` |
| `J6` | `GY-BME280-3.3 (0x76)` | `3V3` | `GND` | `I2C_SCL` (`GPIO2`) | `I2C_SDA` (`GPIO1`) | — | `1:3V3  2:GND  3:SCL  4:SDA` |
| `J7` | `GY-521 MPU6050 (0x68)` | `3V3` | `GND` | `I2C_SCL` (`GPIO2`) | `I2C_SDA` (`GPIO1`) | — | `1:3V3  2:GND  3:SCL  4:SDA` |
| `J2` | `MAX30101 / TMP117 Wrist Pod` | `3V3` | `GND` | `I2C_SCL` (`GPIO2`) | `I2C_SDA` (`GPIO1`) | — | `1:3V3  2:GND  3:SCL  4:SDA` |
| `J3` | `PMS5003 Particulate Sensor` | `5V` | `GND` | `3V3` | `PMS_TX` (`GPIO18`) | `PMS_RX` (`GPIO14`) | `1:5V 2:GND 3:3V3 4:TX 5:RX` |

---

## 6. Post-Delivery Bench Bring-Up Checklist (Before Seating Shrike-fi)

- [ ] **1. Rail-to-Ground Resistance Check (Unpopulated Socket Test):** Measure resistance between `JA.1` (`5V`) and `JA.3` (`GND`), and between `JA.2` (`3V3`) and `JA.3` (`GND`). Both must read `> 10 kΩ` steady-state (after `C1`–`C14` charge).
- [ ] **2. `5V`-to-`3V3` Isolation Check (`AGENTS.md` Strict 3.3 V Rule):** Measure resistance between `JA.1` (`5V`) and `JA.2` (`3V3`), and between `JA.1` (`5V`) and all signal pins (`JA.5, 6, 8, 9, 10, 11, 12`, `JB.4, 5, 8, 15, 16, 17, 18`). Every reading must be **open circuit (`OL`)**.
- [ ] **3. I2C Pull-Up Resistance Check:** Measure resistance between `JA.5` (`I2C_SDA`) and `JA.2` (`3V3`), and between `JA.6` (`I2C_SCL`) and `JA.2` (`3V3`). Both must read **`3.3 kΩ ± 5%`** (`R1`, `R2`).
- [ ] **4. Buzzer Flyback & Bleed Check:** Measure resistance across `BZ1.1` (`5V`) and `BZ1.2` (`BUZZER_SWITCH`). Must read **`~2.2 kΩ`** (`R6`) in reverse diode polarity and `~0.6 V` forward drop (`D1`) in diode mode.
- [ ] **5. M2.5 Standoff Clearance Check:** Fasten four M2.5 screws at `H1`..`H4` and verify `OL` (infinite resistance) between each screw head and `5V`, `3V3`, and `GND`.

---

## 7. Power-On Automated Self-Test (`selftest`)

Once the continuity checks in §6 pass, seat the Vicharak Shrike-fi board into `JA` and `JB`, plug in all peripheral modules (`J2`–`J7`), connect the USB-C cable, and run the built-in automated hardware bring-up command over the 115200-baud serial console (`idf.py -p COM4 monitor`):

```text
selftest
```

The `selftest` command executes `bringup_evaluate()` and verifies every carrier connector in one pass:
- **I²C Bus Scan (`GPIO1` SDA / `GPIO2` SCL):**
  - `0x3C` — SSD1306 OLED Display (`J5`) **[Required: `PASS OLED (J5)`]**
  - `0x57` — MAX30102 Pulse Oximeter (`J2`) **[Required: `PASS MAX30102 (J2)`]**
  - `0x68` — MPU6050 6-Axis IMU (`J7`) **[Required: `PASS MPU6050 (J7)`]**
  - `0x76` — BME280 Environmental Sensor (`J6`) **[Required: `PASS BME280 (J6)`]**
  - `0x48` — TMP117 Clinical Skin Probe (`J2`) **[Optional: reports `PASS TMP117 (J2)` or `ABSENT TMP117 (J2)` without failing the board]**
- **UART1 Particulate Sensor (`J3` PMS5003, `GPIO14` RX):** Verifies `pms_frames >= 1` within 10 s (**`PASS PMS5003 (J3)`**).
- **UART2 GNSS Receiver (`J4` L89HS / NEO-M8N, `GPIO16` RX / `GPIO17` TX):** Verifies `nmea_sentences >= 1` within 10 s (**`PASS GNSS (J4)`**).
- **SOS Tactile Pushbutton (`SW1`, `GPIO5`):** Verifies the line is idle-high (`R5` `10k` pull-up) and detects an active-low press during the 5 s operator prompt window (**`PASS SOS (SW1)`**).
- **Active 5V Piezo Buzzer (`BZ1` / `Q1` / `D1` / `R6`, `GPIO4`):** Chirps the buzzer for `200 ms` for audible confirmation and prints the final verdict **`SELFTEST PASS`** (or **`SELFTEST FAIL`** if any required peripheral is missing).
