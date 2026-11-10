#!/usr/bin/env python3
"""
Automated PCB & Schematic Verification Suite for VALOR Rev 0 Carrier
(hardware/pcb/rev0_carrier/verify_rev0_pcb.py)

Verifies:
1. KiCad 10 ERC (--severity-all --exit-code-violations) on both VALOR/ and
   hardware/pcb/rev0_carrier/ schematics (0 errors, 0 warnings).
2. KiCad 10 DRC (--severity-all --schematic-parity --exit-code-violations,
   both with and without --refill-zones) on VALOR/valor-rev-0-carrier.kicad_pcb
   (0 errors, 0 warnings, 0 unconnected items, 0 schematic parity issues).
3. Byte-for-byte parity between VALOR/ and hardware/pcb/rev0_carrier/ for both
   valor-rev-0-carrier.kicad_sch and valor-rev-0-carrier.kicad_pcb.
4. S-expression structural verification of every footprint (JA, JB, J2..J7,
   SW1, BZ1, D1, Q1, R1..R6, C1..C14, H1..H4, TP1..TP6), every pad-to-net
   assignment, 3.3V GPIO safety (5V rail isolation), H1..H4 >= 3.5 mm copper
   clearance, >= 0.50 mm 5V/3V3 trace widths, F.Cu/B.Cu GND planes + stitching
   vias, and plug-and-play silkscreen pin labels + Pin 1 markers.
"""

import json
import math
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[3]
VALOR_SCH = REPO_ROOT / "VALOR" / "valor-rev-0-carrier.kicad_sch"
VALOR_PCB = REPO_ROOT / "VALOR" / "valor-rev-0-carrier.kicad_pcb"
HW_SCH = REPO_ROOT / "hardware" / "pcb" / "rev0_carrier" / "valor-rev-0-carrier.kicad_sch"
HW_PCB = REPO_ROOT / "hardware" / "pcb" / "rev0_carrier" / "valor-rev-0-carrier.kicad_pcb"

DEFAULT_KICAD_CLI = Path(r"C:\Program Files\KiCad\10.0\bin\kicad-cli.exe")


def find_kicad_cli() -> Path:
    if DEFAULT_KICAD_CLI.exists():
        return DEFAULT_KICAD_CLI
    which_cli = shutil.which("kicad-cli")
    if which_cli:
        return Path(which_cli)
    raise FileNotFoundError("kicad-cli executable not found")


def tokenize_sexpr(text: str):
    tokens = []
    i = 0
    n = len(text)
    while i < n:
        c = text[i]
        if c.isspace():
            i += 1
        elif c in ("(", ")"):
            tokens.append(c)
            i += 1
        elif c == '"':
            j = i + 1
            out = []
            while j < n:
                if text[j] == "\\" and j + 1 < n:
                    out.append(text[j + 1])
                    j += 2
                elif text[j] == '"':
                    break
                else:
                    out.append(text[j])
                    j += 1
            tokens.append("".join(out))
            i = j + 1
        else:
            j = i
            while j < n and not text[j].isspace() and text[j] not in ("(", ")"):
                j += 1
            tokens.append(text[i:j])
            i = j
    return tokens


def parse_sexpr(text: str):
    tokens = tokenize_sexpr(text)
    pos = 0

    def parse_node():
        nonlocal pos
        tok = tokens[pos]
        if tok == "(":
            pos += 1
            lst = []
            while tokens[pos] != ")":
                lst.append(parse_node())
            pos += 1
            return lst
        pos += 1
        return tok

    return parse_node()


def find_children(node, tag: str):
    return [c for c in node[1:] if isinstance(c, list) and len(c) > 0 and c[0] == tag]


def find_child(node, tag: str):
    for c in node[1:]:
        if isinstance(c, list) and len(c) > 0 and c[0] == tag:
            return c
    return None


def dist_point_to_seg(px: float, py: float, x1: float, y1: float, x2: float, y2: float) -> float:
    dx, dy = x2 - x1, y2 - y1
    if dx == 0.0 and dy == 0.0:
        return math.hypot(px - x1, py - y1)
    t = max(0.0, min(1.0, ((px - x1) * dx + (py - y1) * dy) / (dx * dx + dy * dy)))
    return math.hypot(px - (x1 + t * dx), py - (y1 + t * dy))


EXPECTED_FOOTPRINTS = {
    "JA": "Connector_PinSocket_2.54mm:PinSocket_1x19_P2.54mm_Vertical",
    "JB": "Connector_PinSocket_2.54mm:PinSocket_1x19_P2.54mm_Vertical",
    "J2": "Connector_JST:JST_SH_SM04B-SRSS-TB_1x04-1MP_P1.00mm_Horizontal",
    "J3": "Connector_JST:JST_GH_BM08B-GHS-TBT_1x08-1MP_P1.25mm_Vertical",
    "J4": "Connector_PinSocket_2.54mm:PinSocket_1x04_P2.54mm_Vertical",
    "J5": "Connector_PinSocket_2.54mm:PinSocket_1x04_P2.54mm_Vertical",
    "J6": "Connector_PinSocket_2.54mm:PinSocket_1x04_P2.54mm_Vertical",
    "J7": "Connector_PinSocket_2.54mm:PinSocket_1x04_P2.54mm_Vertical",
    "SW1": "Button_Switch_SMD:SW_SPST_TL3342",
    "BZ1": "Buzzer_Beeper:Buzzer_12x9.5RM7.6",
    "D1": "Diode_SMD:D_SOD-323",
    "Q1": "Package_TO_SOT_SMD:SOT-23",
    **{f"R{i}": "Resistor_SMD:R_0603_1608Metric" for i in range(1, 7)},
    **{f"C{i}": "Capacitor_SMD:C_0603_1608Metric" for i in range(1, 14)},
    "C14": "Capacitor_THT:CP_Radial_D8.0mm_P3.50mm",
    **{f"H{i}": "MountingHole:MountingHole_2.7mm_M2.5" for i in range(1, 5)},
    **{f"TP{i}": "TestPoint:TestPoint_Pad_D1.5mm" for i in range(1, 7)},
}

EXPECTED_PADS = {
    "JA": {
        "1": "5V", "2": "3V3", "3": "GND", "4": None,
        "5": "I2C_SDA", "6": "I2C_SCL", "7": None,
        "8": "BUZZER_OUT", "9": "SOS_CANCEL", "10": "IO6", "11": "IO7",
        "12": "PMS_RX", "13": "GND",
        "14": None, "15": None, "16": None, "17": None, "18": None,
        "19": "GND",
    },
    "JB": {
        "1": "5V", "2": "3V3", "3": "GND", "4": "IO48", "5": "IO47",
        "6": None, "7": None, "8": "IO38",
        "9": None, "10": None, "11": None, "12": None, "13": None, "14": None,
        "15": "PMS_TX", "16": "GPS_TX", "17": "GPS_RX", "18": "IO15", "19": "GND",
    },
    "J2": {
        "1": "3V3", "2": "GND", "3": "I2C_SCL", "4": "I2C_SDA",
    },
    "J3": {
        "1": "5V", "2": "GND", "3": "3V3", "4": "PMS_TX", "5": "PMS_RX",
        "6": None, "7": None, "8": None,
    },
    "J4": {"1": "3V3", "2": "GPS_TX", "3": "GPS_RX", "4": "GND"},
    "J5": {"1": "GND", "2": "3V3", "3": "I2C_SCL", "4": "I2C_SDA"},
    "J6": {"1": "3V3", "2": "GND", "3": "I2C_SCL", "4": "I2C_SDA"},
    "J7": {"1": "3V3", "2": "GND", "3": "I2C_SCL", "4": "I2C_SDA"},
    "BZ1": {"1": "5V", "2": "BUZZER_SWITCH"},
    "D1": {"1": "5V", "2": "BUZZER_SWITCH"},
    "Q1": {"1": "BUZZER_GATE", "2": "GND", "3": "BUZZER_SWITCH"},
    "R1": {"1": "3V3", "2": "I2C_SDA"},
    "R2": {"1": "3V3", "2": "I2C_SCL"},
    "R3": {"1": "BUZZER_OUT", "2": "BUZZER_GATE"},
    "R4": {"1": "BUZZER_GATE", "2": "GND"},
    "R5": {"1": "3V3", "2": "SOS_CANCEL"},
    "R6": {"1": "5V", "2": "BUZZER_SWITCH"},
    "SW1": {"1": "SOS_CANCEL", "2": "GND"},
}

ALLOWED_5V_REFS = {"JA", "JB", "J3", "BZ1", "D1", "R6", "C12", "C13", "C14"}
MOUNTING_HOLES = [("H1", 4.0, 4.0), ("H2", 86.0, 4.0), ("H3", 86.0, 56.0), ("H4", 4.0, 56.0)]
REQUIRED_SILK_LABELS = [
    "1:GND  2:3V3  3:SCL  4:SDA",
    "1:3V3  2:TX  3:RX  4:GND",
    "1:3V3  2:GND  3:SCL  4:SDA",
    "1:5V 2:GND 3:3V3 4:TX 5:RX",
]


def run_cli_checks(kicad_cli: Path):
    with tempfile.TemporaryDirectory() as tmpdir:
        tmp = Path(tmpdir)
        for sch in (VALOR_SCH, HW_SCH):
            out_json = tmp / f"erc_{sch.parent.name}.json"
            proc = subprocess.run(
                [
                    str(kicad_cli), "sch", "erc",
                    "--severity-all", "--format", "json", "--exit-code-violations",
                    "-o", str(out_json), str(sch),
                ],
                capture_output=True, text=True,
            )
            data = json.loads(out_json.read_text(encoding="utf-8"))
            violations = sum(len(s.get("violations", [])) for s in data.get("sheets", []))
            assert proc.returncode == 0 and violations == 0, (
                f"ERC failed on {sch}: exit={proc.returncode}, violations={violations}\n{proc.stdout}\n{proc.stderr}"
            )
            print(f"[PASS] ERC clean on {sch.relative_to(REPO_ROOT)} (0 errors, 0 warnings)")

        for refill in (False, True):
            tag = "refill" if refill else "saved"
            out_json = tmp / f"drc_{tag}.json"
            cmd = [
                str(kicad_cli), "pcb", "drc",
                "--severity-all", "--schematic-parity", "--format", "json", "--exit-code-violations",
            ]
            if refill:
                cmd.append("--refill-zones")
            cmd.extend(["-o", str(out_json), str(VALOR_PCB)])
            proc = subprocess.run(cmd, capture_output=True, text=True)
            data = json.loads(out_json.read_text(encoding="utf-8"))
            v_count = len(data.get("violations", []))
            u_count = len(data.get("unconnected_items", []))
            p_count = len(data.get("schematic_parity", []))
            assert proc.returncode == 0 and v_count == 0 and u_count == 0 and p_count == 0, (
                f"DRC ({tag}) failed: exit={proc.returncode}, violations={v_count}, "
                f"unconnected={u_count}, parity={p_count}\n{proc.stdout}\n{proc.stderr}"
            )
            print(
                f"[PASS] DRC ({tag}) clean on {VALOR_PCB.relative_to(REPO_ROOT)} "
                f"(0 violations, 0 unconnected, 0 parity issues)"
            )


def verify_pcb_structure():
    assert VALOR_SCH.read_bytes() == HW_SCH.read_bytes(), (
        "Schematic mismatch between VALOR/ and hardware/pcb/rev0_carrier/"
    )
    print("[PASS] Byte-for-byte parity verified for valor-rev-0-carrier.kicad_sch")

    assert VALOR_PCB.read_bytes() == HW_PCB.read_bytes(), (
        "PCB mismatch between VALOR/ and hardware/pcb/rev0_carrier/"
    )
    print("[PASS] Byte-for-byte parity verified for valor-rev-0-carrier.kicad_pcb")

    tree = parse_sexpr(VALOR_PCB.read_text(encoding="utf-8"))
    assert tree[0] == "kicad_pcb", "Root S-expression is not kicad_pcb"

    footprints = {}
    for fp_node in find_children(tree, "footprint"):
        lib_id = fp_node[1]
        ref = None
        for prop in find_children(fp_node, "property"):
            if prop[1] == "Reference":
                ref = prop[2]
                break
        if ref:
            footprints[ref] = (lib_id, fp_node)

    for ref, expected_lib in EXPECTED_FOOTPRINTS.items():
        assert ref in footprints, f"Missing footprint {ref}"
        actual_lib, _ = footprints[ref]
        assert actual_lib == expected_lib, (
            f"Footprint {ref} lib_id mismatch: expected {expected_lib}, got {actual_lib}"
        )
    print(f"[PASS] All {len(EXPECTED_FOOTPRINTS)} footprints verified with exact library links")

    # Verify net map (supports both KiCad 8/9 (net <id> "<name>") and KiCad 10 (net "<name>"))
    net_id_to_name = {}
    for n_node in find_children(tree, "net"):
        if len(n_node) >= 3:
            net_id_to_name[str(n_node[1])] = n_node[2]
        elif len(n_node) == 2:
            net_id_to_name[str(n_node[1])] = n_node[1]

    def extract_net_name(parent_node) -> str:
        nn = find_child(parent_node, "net_name")
        if nn and len(nn) >= 2:
            return nn[-1]
        n_node = find_child(parent_node, "net")
        if not n_node or len(n_node) < 2:
            return ""
        if len(n_node) >= 3:
            return n_node[2]
        val = str(n_node[1])
        return net_id_to_name.get(val, val)

    # Verify pad-to-net mappings and 5V safety isolation
    for ref, pad_map in EXPECTED_PADS.items():
        _, fp_node = footprints[ref]
        found_pads = {}
        for pad_node in find_children(fp_node, "pad"):
            pnum = pad_node[1]
            net_name = extract_net_name(pad_node)
            found_pads[pnum] = net_name
            if ref in ("JA", "JB"):
                assert pad_node[2] == "thru_hole", f"{ref}.{pnum} must be thru_hole, got {pad_node[2]}"
        for pnum, exp_net in pad_map.items():
            assert pnum in found_pads, f"Missing pad {ref}.{pnum}"
            act_net = found_pads[pnum]
            if exp_net is None:
                assert act_net == "" or act_net.startswith("unconnected-"), (
                    f"Pad {ref}.{pnum} expected unconnected, got {act_net!r}"
                )
            else:
                assert act_net == exp_net, (
                    f"Pad {ref}.{pnum} net mismatch: expected {exp_net!r}, got {act_net!r}"
                )

    for ref, (_, fp_node) in footprints.items():
        for pad_node in find_children(fp_node, "pad"):
            pnum = pad_node[1]
            net_name = extract_net_name(pad_node)
            if net_name == "5V":
                assert ref in ALLOWED_5V_REFS, f"5V rail illegally connected to {ref}.{pnum}"
                if ref in ("JA", "JB", "J3", "BZ1", "D1", "R6"):
                    assert pnum == "1", f"5V rail on {ref} must only be on Pin 1, found on Pin {pnum}"
    print("[PASS] All connector & buzzer pad-to-net assignments and 5V rail safety verified")

    # Check 5V and 3V3 trace widths and H1..H4 clearance to tracks and vias
    segments = find_children(tree, "segment")
    vias = find_children(tree, "via")

    for seg in segments:
        s_node = find_child(seg, "start")
        e_node = find_child(seg, "end")
        w_node = find_child(seg, "width")
        x1, y1 = float(s_node[1]), float(s_node[2])
        x2, y2 = float(e_node[1]), float(e_node[2])
        w = float(w_node[1])
        net_name = extract_net_name(seg)
        if net_name in ("5V", "3V3"):
            assert w >= 0.50 - 1e-4, f"{net_name} segment ({x1},{y1})->({x2},{y2}) width {w} < 0.50 mm"
        for hname, hx, hy in MOUNTING_HOLES:
            d = dist_point_to_seg(hx, hy, x1, y1, x2, y2) - w / 2.0
            assert d >= 3.50 - 1e-3, (
                f"Track ({x1},{y1})->({x2},{y2}) [{net_name}] violates 3.5 mm clearance at {hname}: {d:.3f} mm"
            )

    gnd_stitch_vias = 0
    for via in vias:
        at_node = find_child(via, "at")
        sz_node = find_child(via, "size")
        dr_node = find_child(via, "drill")
        vx, vy = float(at_node[1]), float(at_node[2])
        vsize = float(sz_node[1])
        vdrill = float(dr_node[1])
        net_name = extract_net_name(via)
        if net_name == "GND" and abs(vsize - 0.60) < 0.02 and abs(vdrill - 0.30) < 0.02:
            gnd_stitch_vias += 1
        for hname, hx, hy in MOUNTING_HOLES:
            d = math.hypot(vx - hx, vy - hy) - vsize / 2.0
            assert d >= 3.50 - 1e-3, (
                f"Via at ({vx},{vy}) [{net_name}] violates 3.5 mm clearance at {hname}: {d:.3f} mm"
            )
    print(f"[PASS] All 5V/3V3 traces >= 0.50 mm and H1..H4 copper clearance >= 3.50 mm verified")
    assert gnd_stitch_vias >= 15, f"Expected >= 15 GND stitching vias (0.6/0.3 mm), found {gnd_stitch_vias}"
    print(f"[PASS] {gnd_stitch_vias} GND stitching vias (0.6 mm / 0.3 mm) verified")

    # Verify F.Cu and B.Cu GND zones and H1..H4 keepout zones
    zones = find_children(tree, "zone")
    gnd_zone_layers = set()
    keepout_count = 0
    for z in zones:
        if find_child(z, "keepout") is not None:
            keepout_count += 1
        else:
            net_name = extract_net_name(z)
            ln = find_child(z, "layer")
            fp_polys = find_children(z, "filled_polygon")
            if net_name == "GND" and ln and len(fp_polys) > 0:
                gnd_zone_layers.add(ln[1])
                for poly in fp_polys:
                    pts = find_child(poly, "pts")
                    for xy in find_children(pts, "xy"):
                        px, py = float(xy[1]), float(xy[2])
                        for hname, hx, hy in MOUNTING_HOLES:
                            d = math.hypot(px - hx, py - hy)
                            assert d >= 3.50 - 1e-2, (
                                f"GND zone filled_polygon vertex ({px},{py}) within 3.5 mm of {hname}: {d:.3f} mm"
                            )
    assert "F.Cu" in gnd_zone_layers and "B.Cu" in gnd_zone_layers, (
        f"Missing filled GND copper zones on F.Cu/B.Cu (found: {gnd_zone_layers})"
    )
    assert keepout_count >= 5, f"Expected >= 5 keepout zones (optical + H1..H4), found {keepout_count}"
    print(f"[PASS] Filled F.Cu & B.Cu GND zones and {keepout_count} keepout zones verified")

    # Verify silkscreen labels and Pin 1 indicator dots
    gr_texts = [t[1] for t in find_children(tree, "gr_text")]
    for req_label in REQUIRED_SILK_LABELS:
        assert req_label in gr_texts, f"Missing required F.SilkS pinout label: {req_label!r}"
    assert gr_texts.count("1:3V3  2:GND  3:SCL  4:SDA") >= 3, (
        "Expected '1:3V3  2:GND  3:SCL  4:SDA' label on J2, J6, and J7"
    )
    gr_circles = [
        c for c in find_children(tree, "gr_circle")
        if find_child(c, "layer") and find_child(c, "layer")[1] == "F.SilkS"
    ]
    assert len(gr_circles) >= 6, f"Expected >= 6 F.SilkS Pin 1 indicator dots, found {len(gr_circles)}"
    print(f"[PASS] All plug-and-play F.SilkS pinout labels and {len(gr_circles)} Pin 1 markers verified")


def main():
    kicad_cli = find_kicad_cli()
    run_cli_checks(kicad_cli)
    verify_pcb_structure()
    print("\n=== ALL VALOR REV 0 CARRIER SCHEMATIC & PCB CHECKS PASSED 100% ===")


if __name__ == "__main__":
    main()
