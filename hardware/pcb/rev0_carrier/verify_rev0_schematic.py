#!/usr/bin/env python3
"""Automated ERC & Netlist Verifier for VALOR Rev 0 Carrier Schematic."""

import argparse
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import xml.etree.ElementTree as ET

KICAD_CLI = Path(r"C:\Program Files\KiCad\10.0\bin\kicad-cli.exe")
SCH_PATH = Path(__file__).resolve().parent / "valor-rev-0-carrier.kicad_sch"


def find_kicad_cli() -> Path | None:
    if KICAD_CLI.exists():
        return KICAD_CLI
    found = shutil.which("kicad-cli")
    return Path(found) if found else None


def check_pin_map(comp_pins: dict, ref: str, expected: dict, unconnected=()) -> list[str]:
    errors = []
    actual = comp_pins.get(ref, {})
    for pin_num, exp_net in expected.items():
        pin_str = str(pin_num)
        act_info = actual.get(pin_str)
        if act_info is None:
            errors.append(f"{ref} pin {pin_str}: missing from netlist (expected net '{exp_net}')")
        elif act_info["net"] != exp_net:
            errors.append(f"{ref} pin {pin_str}: on net '{act_info['net']}', expected '{exp_net}'")
    for pin_num in unconnected:
        pin_str = str(pin_num)
        act_info = actual.get(pin_str)
        if act_info is None:
            errors.append(f"{ref} pin {pin_str}: missing from netlist (expected unconnected no_connect)")
        elif not act_info["net"].startswith("unconnected-") or "no_connect" not in act_info["pintype"]:
            errors.append(
                f"{ref} pin {pin_str}: expected unconnected no_connect, got net='{act_info['net']}' pintype='{act_info['pintype']}'"
            )
    expected_all = {str(k) for k in expected} | {str(u) for u in unconnected}
    extra = set(actual.keys()) - expected_all
    if extra:
        errors.append(f"{ref}: unexpected extra pins in netlist: {sorted(extra)}")
    return errors


def main() -> int:
    parser = argparse.ArgumentParser(description="Verify VALOR Rev 0 Carrier schematic")
    parser.add_argument(
        "--skip-kicad-cli-if-unavailable",
        action="store_true",
        help="Run structural schematic checks and skip kicad-cli ERC/netlist when kicad-cli is not installed",
    )
    args = parser.parse_args()
    failures: list[str] = []

    kicad_cli = find_kicad_cli()
    if kicad_cli is None and not args.skip_kicad_cli_if_unavailable:
        print(f"FAIL: kicad-cli not found at {KICAD_CLI}", file=sys.stderr)
        return 1
    if not SCH_PATH.exists():
        print(f"FAIL: schematic not found at {SCH_PATH}", file=sys.stderr)
        return 1

    sch_text = SCH_PATH.read_text(encoding="utf-8")

    # 1. Check for HeyPCB_ custom library/footprint strings and PWR_FLAG annotations
    if "HeyPCB_" in sch_text:
        count = sch_text.count("HeyPCB_")
        failures.append(f"Found {count} 'HeyPCB_' custom symbol/footprint occurrences in {SCH_PATH.name}")
    for bad_flg in ("#PWR058", "#PWR059", "#PWR060"):
        if bad_flg in sch_text:
            failures.append(f"Unfixed PWR_FLAG annotation '{bad_flg}' found in {SCH_PATH.name} (expected #FLG01..#FLG03)")
    for exp_flg in ("#FLG01", "#FLG02", "#FLG03"):
        if f'(reference "{exp_flg}")' not in sch_text:
            failures.append(f"Missing expected PWR_FLAG annotation '{exp_flg}' in {SCH_PATH.name}")

    if kicad_cli is None:
        if failures:
            for item in failures:
                print(f"FAIL: {item}", file=sys.stderr)
            return 1
        print("PASS: Schematic structural checks clean (kicad-cli unavailable; live ERC/netlist skipped).")
        return 0

    with tempfile.TemporaryDirectory() as tmpdir:
        tmp_path = Path(tmpdir)
        erc_rpt = tmp_path / "erc.rpt"
        netlist_xml = tmp_path / "netlist.xml"

        # 2. Run kicad-cli sch erc
        erc_proc = subprocess.run(
            [
                str(kicad_cli),
                "sch",
                "erc",
                "--severity-all",
                "--exit-code-violations",
                "-o",
                str(erc_rpt),
                str(SCH_PATH),
            ],
            capture_output=True,
            text=True,
            check=False,
        )
        erc_combined = (erc_proc.stdout or "") + "\n" + (erc_proc.stderr or "")
        rpt_text = erc_rpt.read_text(encoding="utf-8") if erc_rpt.exists() else ""
        if erc_proc.returncode != 0:
            failures.append(
                f"kicad-cli sch erc exited with {erc_proc.returncode}:\n{erc_combined.strip()}\n{rpt_text.strip()}"
            )
        for token in ("Annotation", "annotation", "Warning", "warning"):
            if token in erc_combined:
                failures.append(f"ERC CLI output contains '{token}': {erc_combined.strip()}")
        if "; warning" in rpt_text or "; error" in rpt_text:
            failures.append(f"ERC report contains warnings/errors:\n{rpt_text.strip()}")

        # 3. Run kicad-cli sch export netlist --format kicadxml
        net_proc = subprocess.run(
            [
                str(kicad_cli),
                "sch",
                "export",
                "netlist",
                "--format",
                "kicadxml",
                "-o",
                str(netlist_xml),
                str(SCH_PATH),
            ],
            capture_output=True,
            text=True,
            check=False,
        )
        net_combined = (net_proc.stdout or "") + "\n" + (net_proc.stderr or "")
        if net_proc.returncode != 0:
            failures.append(f"kicad-cli sch export netlist exited with {net_proc.returncode}:\n{net_combined.strip()}")

        if not netlist_xml.exists():
            failures.append("Netlist XML was not generated")
        else:
            tree = ET.parse(netlist_xml)
            root = tree.getroot()

            # Parse components
            comps = {}
            for comp in root.findall("./components/comp"):
                ref = comp.attrib["ref"]
                val = comp.findtext("value", default="")
                fp = comp.findtext("footprint", default="")
                libsource = comp.find("libsource")
                lib = libsource.attrib.get("lib", "") if libsource is not None else ""
                part = libsource.attrib.get("part", "") if libsource is not None else ""
                comps[ref] = {
                    "value": val,
                    "footprint": fp,
                    "lib_id": f"{lib}:{part}",
                }

            # Parse nets -> component pin map
            comp_pins: dict[str, dict[str, dict[str, str]]] = {}
            for net in root.findall("./nets/net"):
                net_name = net.attrib["name"]
                for node in net.findall("node"):
                    ref = node.attrib["ref"]
                    pin = node.attrib["pin"]
                    pintype = node.attrib.get("pintype", "")
                    comp_pins.setdefault(ref, {})[pin] = {"net": net_name, "pintype": pintype}

            # 4. Component library and footprint checks
            expected_comps = {
                "JA": ("Connector_Generic:Conn_01x19", "Connector_PinSocket_2.54mm:PinSocket_1x19_P2.54mm_Vertical", None),
                "JB": ("Connector_Generic:Conn_01x19", "Connector_PinSocket_2.54mm:PinSocket_1x19_P2.54mm_Vertical", None),
                "BZ1": ("Device:Buzzer", "Buzzer_Beeper:Buzzer_12x9.5RM7.6", "TMB12A05 (Active 5V)"),
                "Q1": ("Transistor_FET:AO3400A", "Package_TO_SOT_SMD:SOT-23", "AO3400A"),
                "D1": ("Device:D", "Diode_SMD:D_SOD-323", "1N4148WS"),
                "R6": ("Device:R", "Resistor_SMD:R_0603_1608Metric", "2.2k"),
                "J4": ("Connector_Generic:Conn_01x04", "Connector_PinSocket_2.54mm:PinSocket_1x04_P2.54mm_Vertical", None),
                "J5": ("Connector_Generic:Conn_01x04", "Connector_PinSocket_2.54mm:PinSocket_1x04_P2.54mm_Vertical", None),
                "J6": ("Connector_Generic:Conn_01x04", "Connector_PinSocket_2.54mm:PinSocket_1x04_P2.54mm_Vertical", None),
                "J7": ("Connector_Generic:Conn_01x04", "Connector_PinSocket_2.54mm:PinSocket_1x04_P2.54mm_Vertical", None),
            }
            for ref, (exp_lib, exp_fp, exp_val) in expected_comps.items():
                if ref not in comps:
                    failures.append(f"Component {ref} missing from exported netlist")
                    continue
                c = comps[ref]
                if c["lib_id"] != exp_lib:
                    failures.append(f"{ref} lib_id is '{c['lib_id']}', expected '{exp_lib}'")
                if c["footprint"] != exp_fp:
                    failures.append(f"{ref} footprint is '{c['footprint']}', expected '{exp_fp}'")
                if exp_val is not None and c["value"] != exp_val:
                    failures.append(f"{ref} value is '{c['value']}', expected '{exp_val}'")

            # 5. Exact net connectivity checks
            failures.extend(
                check_pin_map(
                    comp_pins,
                    "JA",
                    {
                        1: "5V",
                        2: "3V3",
                        3: "GND",
                        5: "I2C_SDA",
                        6: "I2C_SCL",
                        8: "BUZZER_OUT",
                        9: "SOS_CANCEL",
                        10: "IO6",
                        11: "IO7",
                        12: "PMS_RX",
                        13: "GND",
                        19: "GND",
                    },
                    unconnected=[4, 7, 14, 15, 16, 17, 18],
                )
            )
            failures.extend(
                check_pin_map(
                    comp_pins,
                    "JB",
                    {
                        1: "5V",
                        2: "3V3",
                        3: "GND",
                        4: "IO48",
                        5: "IO47",
                        8: "IO38",
                        15: "PMS_TX",
                        16: "GPS_TX",
                        17: "GPS_RX",
                        18: "IO15",
                        19: "GND",
                    },
                    unconnected=[6, 7, 9, 10, 11, 12, 13, 14],
                )
            )
            failures.extend(check_pin_map(comp_pins, "J2", {1: "3V3", 2: "GND", 3: "I2C_SCL", 4: "I2C_SDA"}))
            failures.extend(
                check_pin_map(
                    comp_pins,
                    "J3",
                    {1: "5V", 2: "GND", 3: "3V3", 4: "PMS_TX", 5: "PMS_RX"},
                    unconnected=[6, 7, 8],
                )
            )
            failures.extend(check_pin_map(comp_pins, "J4", {1: "3V3", 2: "GPS_TX", 3: "GPS_RX", 4: "GND"}))
            failures.extend(check_pin_map(comp_pins, "J5", {1: "GND", 2: "3V3", 3: "I2C_SCL", 4: "I2C_SDA"}))
            failures.extend(check_pin_map(comp_pins, "J6", {1: "3V3", 2: "GND", 3: "I2C_SCL", 4: "I2C_SDA"}))
            failures.extend(check_pin_map(comp_pins, "J7", {1: "3V3", 2: "GND", 3: "I2C_SCL", 4: "I2C_SDA"}))

            failures.extend(check_pin_map(comp_pins, "BZ1", {1: "5V", 2: "BUZZER_SWITCH"}))
            failures.extend(check_pin_map(comp_pins, "D1", {1: "5V", 2: "BUZZER_SWITCH"}))
            failures.extend(check_pin_map(comp_pins, "Q1", {1: "BUZZER_GATE", 2: "GND", 3: "BUZZER_SWITCH"}))
            failures.extend(check_pin_map(comp_pins, "R1", {1: "3V3", 2: "I2C_SDA"}))
            failures.extend(check_pin_map(comp_pins, "R2", {1: "3V3", 2: "I2C_SCL"}))
            failures.extend(check_pin_map(comp_pins, "R3", {1: "BUZZER_OUT", 2: "BUZZER_GATE"}))
            failures.extend(check_pin_map(comp_pins, "R4", {1: "BUZZER_GATE", 2: "GND"}))
            failures.extend(check_pin_map(comp_pins, "R5", {1: "3V3", 2: "SOS_CANCEL"}))
            failures.extend(check_pin_map(comp_pins, "R6", {1: "5V", 2: "BUZZER_SWITCH"}))
            failures.extend(check_pin_map(comp_pins, "SW1", {1: "SOS_CANCEL", 2: "GND"}))

            for c_idx in range(1, 11):
                failures.extend(check_pin_map(comp_pins, f"C{c_idx}", {1: "3V3", 2: "GND"}))
            failures.extend(check_pin_map(comp_pins, "C11", {1: "SOS_CANCEL", 2: "GND"}))
            for c_idx in range(12, 15):
                failures.extend(check_pin_map(comp_pins, f"C{c_idx}", {1: "5V", 2: "GND"}))

            tp_expected = {
                "TP1": "IO6",
                "TP2": "IO7",
                "TP3": "IO48",
                "TP4": "IO47",
                "TP5": "IO38",
                "TP6": "IO15",
            }
            for tp_ref, tp_net in tp_expected.items():
                failures.extend(check_pin_map(comp_pins, tp_ref, {1: tp_net}))

    if failures:
        print(f"FAIL: {len(failures)} verification error(s) found:")
        for idx, msg in enumerate(failures, 1):
            print(f"  [{idx}] {msg}")
        return 1

    print("PASS: ERC clean (0 errors, 0 warnings, 0 annotation warnings), standard KiCad 10 libraries/footprints verified, and all netlist pinouts match plug-and-play spec.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
