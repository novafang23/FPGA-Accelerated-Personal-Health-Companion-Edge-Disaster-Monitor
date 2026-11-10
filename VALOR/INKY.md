# INKY.md

Instructions for Inky on this project. Inky reads this file at the start of every message, so write here what you would otherwise repeat.

## Board
VALOR Rev 0: passive prototype carrier for Vicharak Shrike-fi, no separate MCU.
2-layer FR4, 1.6 mm, HASL, JLCPCB; maximum 90 x 60 mm; four M2.5 mounting holes.
Signal width 0.2 mm; power width 0.5 mm; clearance 0.2 mm.
USB power through the dev board ONLY. No battery, charger, LDO, boost or carrier USB connector.
Use module 3V3 for sensors, module 5V for PMS5003. All GPIO 3.3V only.
User now explicitly requests solid GND pours on both faces with stitching; this supersedes earlier no-pour state.
Two 1x19 female headers, 2.54 mm pitch. Row spacing 22.86 mm is a USER GUESS; keep adjustable as one parameter.
Pin 1 is 5V at end away from USB-C; USB-C end at edge. Keep copper and parts 15 mm clear of antenna end.
Use exact user pin lists. Never connect IO0, IO3, IO45, IO46, IO29, IO21. Header A pins 14-18 have NO PADS.
I2C IO1 SDA / IO2 SCL, 100 kHz, 3.3k pullups. OLED, BME280, MPU6050 headers; J2 JST-SH pod (MAX30101 + TMP117), no pour under pod area.
J3 eight-contact JST-GH PMS5003, J4 four-pin GNSS. Every sensor header has 10uF and 100nF decoupling.
Buzzer low-side N-FET with 1k gate resistor and flyback diode; SOS 6mm tactile to ground with 100nF.
Print VALOR Rev 0 and USB POWERED ONLY. NO BATTERY. Label every connector pin.
Deliver schematic, board, sourced BOM, Gerbers, clean ERC/DRC and every assumption. External modules are purchased separately.
