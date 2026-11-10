# VALOR Rev 0 — working assumptions and outstanding work

## Authoritative requested design
Passive Shrike-fi carrier, not a recreated ESP32 board. USB-C belongs to the purchased dev board ONLY. No carrier power converter, battery or charger. New request for both-face GND pour supersedes older no-pour setting; software spec still shows old flag and must be reconciled before claiming completion.

## Assumptions taken
- User-supplied goal overrides inherited generic Display/GNSS/GPIO/USB-C brief.
- Header pitch = 2.54 mm pin-centre spacing; row pitch guess = 22.86 mm row-centre spacing. These are distinct dimensions.
- HEADER_ROW_SPACING_MM = 22.86 is provisional. A genuinely executable single-parameter mechanical construction has NOT yet been implemented. Do not represent two unrelated placements as parametric.
- User pin mapping is authoritative for the proposed carrier. Official revision-matched mechanical outline, antenna region, USB shell position and pinout remain unverified. Research established architecture only, not a drop-in socket match.
- External SSD1306, BME280, MPU6050, MAX30101/TMP117, GNSS and PMS5003 modules are separately purchased and connected by headers/cables, not on-carrier chips. Sensor boards must accept 3V3 supply and logic; no 5V GPIO.
- BME280 0x76 and MPU6050 0x68 require compatible off-board strap settings. Firmware sets I2C to 100kHz. No firmware supplied.
- No other pullups assumed; parallel module pullups and total cable capacitance must be checked.
- SOS active-low uses added 10k pullup plus requested 100nF (nominal 1ms RC). Software debounce still needed.
- Added 100k FET gate pulldown keeps buzzer off during reset. Buzzer supply provisionally 5V, with 3V3 GPIO through 1k to AO3400A gate. Actual piezo capacitance/acoustic output/current at drive frequency not yet budgeted.
- PMS5003 pins 7/8 unused, pin6 RESET open, pin3 SET fixed to 3V3. Harness must match sensor contact numbering, not assume a straight-through cable.
- 10uF/100nF provided at all six peripheral connectors including PMS5003, with extra 100uF on 5V. No guessed USB or Shrike-fi supply-current capacity assigned; total external load budget unverified.
- Carrier chosen at maximum 90x60mm with square corners; mounting positions still require final placement. M2.5 clearance holes use 2.7mm drill.
- Green mask, white silk, 1oz outer copper, HASL. SMD passives and exact selected connector parts in BOM; headers and piezo may need manual fitting.
- Stock/prices are catalogue snapshots, not guaranteed current supply.
- All test pads and mounting holes are fabricated board features, not bought parts.
- FPGA contacts A14-A18 must be truly copper-free, not merely unconnected stock pads. Custom socket footprint approval is required. Proposed interpretation is unplated mechanical clearance holes accepting the socket tails, no copper annuli and no solder at those five positions.

## NOT complete / do not fabricate yet
Current initial routing is NOT final VALOR placement: socket rows not set to the requested separation/orientation; antenna and pod exclusions not established; footprint corrections for piezo/switch pending. Four mounting holes exist but not yet at final mounting stations.
Initial router used JLC default widths/clearance rather than requested 0.2/0.5mm; rules restored afterward, so old routing needs replacing and fresh checks. No final ground pours/stitching yet. No final connector pin-label legibility guarantee, title/warning text not yet added. Custom A pad removal and single-parameter row spacing not yet implemented. Do not call the board clean or ready based on the earlier routing verdict.
No final Gerbers, fabrication package or clean ERC/DRC release delivered yet.


## Layout rework measured result
Replaced Inky's old routing after checkpoint c2bffb44e4ce: removed 537 segments and 72 vias. Parallel JA/JB pad rows now at X=25 and 47.86 mm (900 mil apart); both pin 1 at Y=57.5 mm and pin 19 at Y=11.78 mm. Placement constraints use centre stations Y=34.64 mm; the engine offsets actual footprint origins to Y=57.5 mm. Four hole centres at (4,4), (86,4), (86,56), (4,56) mm. Rebuilt routing has only 0.2 and 0.5 mm widths, zero DRC errors and zero open connections. The warning and title were moved clear of pads and parts, measured by the silk check.
Provisional POD pour exclusion: rectangle X=78..90, Y=23..35 mm on both copper faces; forbids pours only, not tracks. Actual remote pod footprint/location is not established, so this must not be represented as verified coverage of the physical pod.
Ground pours remain absent: the pour operation refused because an earlier no-pour flag persists despite the person's explicit request for pours. Do not claim this meets the brief or circumvent the refusal.
Shrike-fi installed outline, antenna position and USB mouth location have not been verified, so antenna exclusion and USB-edge fit are NOT established. Socket spacing remains the user's guess, not a measured module fit. Header symbol mapping follows the user's list and has one symbol source, not independent confirmation. Some connector pin labels still do not fit. Seven reference designators are hidden for room. External modules remain separate purchases.
