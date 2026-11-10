# Vicharak Shrike-fi on Passive VALOR Rev 0 carrier by Vicharak

Researched by Inky on 2026-11-06. Fidelity: tier 1 — architecture.

Asked: Passive VALOR Rev 0 carrier only, no recreation of module. Verify official dimensions, two 19-pin header maps, row spacing, USB and antenna ends, power limits. User supplied mapping wins unless unsafe; carrier max 90x60mm.

## Subsystems
- **Module attachment** — interfaces: Two 19-pin connections required
- **MCU** — parts: ESP32-S3FN8; interfaces: SPI, UART0, USB full-speed
- **FPGA** — parts: SLG47910V, SLG47910; interfaces: SPI
- **MCU–FPGA link** — interfaces: SPI
- **USB-UART** — parts: CH9102; interfaces: USB, UART0
- **External interfaces** — interfaces: Qwiic: SDA GPIO7, SCL GPIO6, PMOD, Native USB full-speed, Dual USB-C

## Board
- 2 layers, Proposed passive rigid PCB; no HDI, microvias, BGA assembly or flexes anticipated., complexity hobby-2layer

## Mechanical
- Form factor: Intact development module on proposed socketed passive carrier
- Attachments: Two 1×19 female sockets proposed; compatibility unverified

## Open questions
- Can you provide the revision-matched official mechanical drawing?
- Can you provide both complete header maps with numbering and viewing convention?
- Can you provide your intended VALOR mapping for both headers?

## Sources
- https://github.com/vicharak-in/shrike
- https://blog.vicharak.in/esp32-meets-fpga-understanding-shrikefi/
- https://robu.in/product/vicharak-shrikefi-esp32-s3-fpga-development-board/
- https://docs.zephyrproject.org/latest/boards/vicharak/shrike_fi/doc/index.html
- https://vicharak-in.github.io/shrike/
