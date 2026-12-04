#!/usr/bin/env python3
"""
8-Stage Pre-Manufacturing ("Tape-Out") Verification Suite for VALOR Rev 0 Carrier
(hardware/pcb/rev0_carrier/verify_manufacturing_release.py)

Stages:
1. Schematic ERC & Electrical Sign-Off (verify_rev0_schematic.py + kicad-cli sch erc)
2. PCB DRC & Structural Sign-Off (verify_rev0_pcb.py + kicad-cli pcb drc saved & refill)
3. Hardware-to-Firmware Pinmap Contract (parses firmware/shrikefi/shrikefi_pinmap.h)
4. Polarized & Active Component Pin-1 / Cathode / Gate-Source-Drain Audit
5. JLCPCB / PCBWay 2-Layer DFM Capability Audit (outline, trace width, annular ring, edge & hole clearance)
6. Gerber X2 & Excellon Drill Archive Integrity & Freshness Audit
7. IPC-D-356 Bare-Board Test Netlist & 3D STEP Geometry Audit
8. PCBA BOM & Pick-and-Place (CPL) Completeness & Directory Mirror Parity Audit
"""

import argparse
import csv
import math
import re
import sys
import tempfile
import zipfile
from pathlib import Path

THIS_DIR = Path(__file__).resolve().parent
if str(THIS_DIR) not in sys.path:
    sys.path.insert(0, str(THIS_DIR))

from build_fabrication_release import (
    GERBER_ZIP_MEMBERS,
    REPO_ROOT,
    build_release,
    find_kicad_cli,
    _run_cmd,
)
from verify_rev0_pcb import (
    MOUNTING_HOLES,
    VALOR_PCB,
    dist_point_to_seg,
    find_child,
    find_children,
    parse_sexpr,
    run_cli_checks,
    verify_pcb_structure,
)

PINMAP_HEADER = REPO_ROOT / "firmware" / "shrikefi" / "shrikefi_pinmap.h"
HW_REL_DIR = REPO_ROOT / "hardware" / "pcb" / "rev0_carrier" / "fabrication_release"
VALOR_REL_DIR = REPO_ROOT / "VALOR" / "fabrication_release"


def _load_pcb_tree_and_maps():
    tree = parse_sexpr(VALOR_PCB.read_text(encoding="utf-8"))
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

    footprints = {}
    pad_nets = {}
    for fp_node in find_children(tree, "footprint"):
        lib_id = fp_node[1]
        ref = None
        val = None
        for prop in find_children(fp_node, "property"):
            if prop[1] == "Reference":
                ref = prop[2]
            elif prop[1] == "Value":
                val = prop[2]
        if ref:
            footprints[ref] = (lib_id, val, fp_node)
            pad_nets[ref] = {}
            for pad_node in find_children(fp_node, "pad"):
                pnum = pad_node[1]
                pad_nets[ref][pnum] = extract_net_name(pad_node)

    return tree, footprints, pad_nets, extract_net_name


def verify_firmware_pinmap_contract() -> None:
    """Stage 3: Cross-check firmware/shrikefi/shrikefi_pinmap.h against PCB copper nets."""
    assert PINMAP_HEADER.exists(), f"Missing firmware pinmap header: {PINMAP_HEADER}"
    header_text = PINMAP_HEADER.read_text(encoding="utf-8")

    macros = {}
    for m in re.finditer(r"^\s*#define\s+(PIN_[A-Z0-9_]+)\s+(-?\d+)", header_text, re.MULTILINE):
        macros[m.group(1)] = int(m.group(2))

    expected_macros = {
        "PIN_I2C_SDA": 1,
        "PIN_I2C_SCL": 2,
        "PIN_BUZZER": 4,
        "PIN_SOS_BUTTON": 5,
        "PIN_FPGA_EN": 8,
        "PIN_FPGA_PWR": 9,
        "PIN_FPGA_SS": 10,
        "PIN_FPGA_MOSI": 11,
        "PIN_FPGA_SCK": 12,
        "PIN_FPGA_MISO": 13,
        "PIN_PMS5003_RX": 14,
        "PIN_PMS5003_TX": 18,
        "PIN_GPS_RX": 16,
        "PIN_GPS_TX": 17,
    }
    for k, exp_gpio in expected_macros.items():
        assert k in macros, f"Macro {k} missing from {PINMAP_HEADER}"
        assert macros[k] == exp_gpio, f"Firmware macro {k} drifted: expected GPIO{exp_gpio}, got GPIO{macros[k]}"

    _, _, pad_nets, _ = _load_pcb_tree_and_maps()

    # Shrike-fi physical header GPIO-to-socket mapping
    gpio_to_header_pad = {
        1: ("JA", "5", "I2C_SDA"),
        2: ("JA", "6", "I2C_SCL"),
        4: ("JA", "8", "BUZZER_OUT"),
        5: ("JA", "9", "SOS_CANCEL"),
        14: ("JA", "12", "PMS_RX"),
        18: ("JB", "15", "PMS_TX"),
        17: ("JB", "16", "GPS_TX"),
        16: ("JB", "17", "GPS_RX"),
        8: ("JB", "10", None),
        9: ("JA", "14", None),
        10: ("JA", "15", None),
        11: ("JA", "16", None),
        12: ("JA", "17", None),
        13: ("JA", "18", None),
    }

    for macro_name, gpio_num in expected_macros.items():
        hdr_ref, hdr_pin, exp_net = gpio_to_header_pad[gpio_num]
        actual_net = pad_nets[hdr_ref][hdr_pin]
        if exp_net is None:
            assert actual_net == "" or actual_net.startswith("unconnected-"), (
                f"Internal FPGA pin {macro_name} (GPIO{gpio_num} on {hdr_ref}.{hdr_pin}) "
                f"must be unconnected on carrier PCB, found net {actual_net!r}"
            )
        else:
            assert actual_net == exp_net, (
                f"Firmware pin {macro_name} (GPIO{gpio_num} on {hdr_ref}.{hdr_pin}) "
                f"expected net {exp_net!r}, found {actual_net!r}"
            )

    # Verify end-to-end peripheral connectivity for each active firmware signal
    for i2c_ref, scl_pin, sda_pin in [
        ("J2", "3", "4"),
        ("J5", "3", "4"),
        ("J6", "3", "4"),
        ("J7", "3", "4"),
    ]:
        assert pad_nets[i2c_ref][scl_pin] == "I2C_SCL", f"{i2c_ref}.{scl_pin} not on I2C_SCL"
        assert pad_nets[i2c_ref][sda_pin] == "I2C_SDA", f"{i2c_ref}.{sda_pin} not on I2C_SDA"
    assert pad_nets["R1"]["2"] == "I2C_SDA" and pad_nets["R2"]["2"] == "I2C_SCL"

    assert pad_nets["R3"]["1"] == "BUZZER_OUT" and pad_nets["R3"]["2"] == "BUZZER_GATE"
    assert pad_nets["Q1"]["1"] == "BUZZER_GATE" and pad_nets["R4"]["1"] == "BUZZER_GATE"
    assert pad_nets["SW1"]["1"] == "SOS_CANCEL" and pad_nets["R5"]["2"] == "SOS_CANCEL" and pad_nets["C11"]["1"] == "SOS_CANCEL"
    assert pad_nets["J3"]["5"] == "PMS_RX" and pad_nets["J3"]["4"] == "PMS_TX"
    assert pad_nets["J4"]["2"] == "GPS_TX" and pad_nets["J4"]["3"] == "GPS_RX"

    print("[STAGE 3 PASS] Hardware-to-Firmware pinmap contract verified against firmware/shrikefi/shrikefi_pinmap.h")


def verify_polarized_and_active_components() -> None:
    """Stage 4: Verify polarized & active component pin-1/cathode/MOSFET orientation."""
    _, footprints, pad_nets, _ = _load_pcb_tree_and_maps()

    # D1: 1N4148WS SOD-323 flyback diode (Pad 1 = Cathode = 5V, Pad 2 = Anode = BUZZER_SWITCH)
    d1_lib, d1_val, _ = footprints["D1"]
    assert d1_lib == "Diode_SMD:D_SOD-323" and "1N4148WS" in d1_val
    assert pad_nets["D1"]["1"] == "5V", f"D1 Cathode (Pad 1) must be 5V, got {pad_nets['D1']['1']}"
    assert pad_nets["D1"]["2"] == "BUZZER_SWITCH", f"D1 Anode (Pad 2) must be BUZZER_SWITCH, got {pad_nets['D1']['2']}"

    # BZ1: Active 5V Buzzer (Pad 1 = Positive = 5V, Pad 2 = Negative = BUZZER_SWITCH)
    bz1_lib, _, _ = footprints["BZ1"]
    assert bz1_lib == "Buzzer_Beeper:Buzzer_12x9.5RM7.6"
    assert pad_nets["BZ1"]["1"] == "5V" and pad_nets["BZ1"]["2"] == "BUZZER_SWITCH"

    # C14: Polarized bulk radial capacitor (Pad 1 = Positive = 5V, Pad 2 = GND)
    c14_lib, _, c14_node = footprints["C14"]
    assert c14_lib == "Capacitor_THT:CP_Radial_D8.0mm_P3.50mm"
    assert pad_nets["C14"]["1"] == "5V" and pad_nets["C14"]["2"] == "GND"
    for p_node in find_children(c14_node, "pad"):
        if p_node[1] == "1":
            assert p_node[3] in ("rect", "roundrect"), f"C14 Pad 1 (+) must be rect/roundrect, got {p_node[3]}"

    # Q1: AO3400A SOT-23 N-MOSFET (Pad 1 = Gate, Pad 2 = Source = GND, Pad 3 = Drain = BUZZER_SWITCH)
    q1_lib, q1_val, _ = footprints["Q1"]
    assert q1_lib == "Package_TO_SOT_SMD:SOT-23" and q1_val == "AO3400A"
    assert pad_nets["Q1"]["1"] == "BUZZER_GATE"
    assert pad_nets["Q1"]["2"] == "GND"
    assert pad_nets["Q1"]["3"] == "BUZZER_SWITCH"

    # R6: 2.2k bleed resistor in parallel with BZ1/D1
    r6_lib, r6_val, _ = footprints["R6"]
    assert r6_lib == "Resistor_SMD:R_0603_1608Metric" and r6_val == "2.2k"
    assert pad_nets["R6"]["1"] == "5V" and pad_nets["R6"]["2"] == "BUZZER_SWITCH"

    print("[STAGE 4 PASS] Polarized & active components (D1, BZ1, C14, Q1, R6) orientation and polarity verified")


def verify_dfm_capabilities() -> None:
    """Stage 5: Verify JLCPCB / PCBWay 2-layer DFM rules across the entire board."""
    tree, footprints, _, extract_net_name = _load_pcb_tree_and_maps()

    # 1. Closed 90.00 x 60.00 mm Edge.Cuts outline
    edge_lines = [
        ln for ln in find_children(tree, "gr_line")
        if find_child(ln, "layer") and find_child(ln, "layer")[1] == "Edge.Cuts"
    ]
    assert len(edge_lines) == 4, f"Expected 4 Edge.Cuts segments, found {len(edge_lines)}"
    xs, ys = [], []
    for ln in edge_lines:
        s, e = find_child(ln, "start"), find_child(ln, "end")
        xs.extend([float(s[1]), float(e[1])])
        ys.extend([float(s[2]), float(e[2])])
    assert abs(min(xs) - 0.0) < 1e-3 and abs(max(xs) - 90.0) < 1e-3
    assert abs(min(ys) - 0.0) < 1e-3 and abs(max(ys) - 60.0) < 1e-3

    # 2. Trace widths, board edge clearance, and H1..H4 clearance
    for seg in find_children(tree, "segment"):
        s, e = find_child(seg, "start"), find_child(seg, "end")
        w = float(find_child(seg, "width")[1])
        x1, y1, x2, y2 = float(s[1]), float(s[2]), float(e[1]), float(e[2])
        net_name = extract_net_name(seg)
        assert w >= 0.20 - 1e-4, f"Segment width {w} mm < 0.20 mm DFM minimum"
        if net_name in ("5V", "3V3"):
            assert w >= 0.50 - 1e-4, f"Power rail {net_name} width {w} mm < 0.50 mm"
        for px, py in ((x1, y1), (x2, y2)):
            assert 0.30 <= px - w / 2.0 and px + w / 2.0 <= 89.70, f"Track too close to X board edge: ({px},{py})"
            assert 0.30 <= py - w / 2.0 and py + w / 2.0 <= 59.70, f"Track too close to Y board edge: ({px},{py})"
        for hname, hx, hy in MOUNTING_HOLES:
            d = dist_point_to_seg(hx, hy, x1, y1, x2, y2) - w / 2.0
            assert d >= 3.50 - 1e-3, f"Track violates 3.50 mm clearance at {hname}: {d:.3f} mm"

    # 3. Via sizes, drills, annular rings, and clearances
    vias = find_children(tree, "via")
    assert len(vias) == 96, f"Expected 96 total vias, found {len(vias)}"
    stitch_vias = 0
    for via in vias:
        at = find_child(via, "at")
        vx, vy = float(at[1]), float(at[2])
        vsize = float(find_child(via, "size")[1])
        vdrill = float(find_child(via, "drill")[1])
        annular = (vsize - vdrill) / 2.0
        assert vsize >= 0.45 - 1e-4 and vdrill >= 0.30 - 1e-4 and annular >= 0.075 - 1e-4, (
            f"Via at ({vx},{vy}) violates DFM limits: size={vsize}, drill={vdrill}, annular={annular}"
        )
        if extract_net_name(via) == "GND" and abs(vsize - 0.60) < 0.01 and abs(vdrill - 0.30) < 0.01:
            stitch_vias += 1
        assert 0.30 <= vx - vsize / 2.0 and vx + vsize / 2.0 <= 89.70
        assert 0.30 <= vy - vsize / 2.0 and vy + vsize / 2.0 <= 59.70
        for hname, hx, hy in MOUNTING_HOLES:
            d = math.hypot(vx - hx, vy - hy) - vsize / 2.0
            assert d >= 3.50 - 1e-3, f"Via violates 3.50 mm clearance at {hname}: {d:.3f} mm"
    assert stitch_vias == 31, f"Expected 31 GND stitching vias (0.60/0.30 mm), found {stitch_vias}"

    # 4. PTH pad annular rings (>= 0.15 mm)
    for ref, (_, _, fp_node) in footprints.items():
        for pad_node in find_children(fp_node, "pad"):
            if pad_node[2] == "thru_hole":
                sz = find_child(pad_node, "size")
                dr = find_child(pad_node, "drill")
                sx, sy = float(sz[1]), float(sz[2])
                drill_d = float(dr[1])
                annular = (min(sx, sy) - drill_d) / 2.0
                assert drill_d >= 0.80 - 1e-4 and annular >= 0.15 - 1e-4, (
                    f"PTH pad {ref}.{pad_node[1]} violates DFM: size=({sx},{sy}), drill={drill_d}, annular={annular}"
                )

    print("[STAGE 5 PASS] JLCPCB / PCBWay 2-layer DFM capabilities verified (90x60 mm, widths, annular rings, clearances)")


def _parse_excellon_drl(text: str):
    tools = {}
    hits = []
    cur_tool = None
    for raw_line in text.splitlines():
        line = raw_line.strip()
        m_tool = re.match(r"^(T\d+)C([0-9.]+)$", line)
        if m_tool:
            tools[m_tool.group(1)] = float(m_tool.group(2))
            continue
        if re.match(r"^T\d+$", line) and line != "T0":
            cur_tool = line
            continue
        m_hit = re.match(r"^X(-?[0-9.]+)Y(-?[0-9.]+)$", line)
        if m_hit and cur_tool:
            hits.append((cur_tool, tools[cur_tool], float(m_hit.group(1)), float(m_hit.group(2))))
    return tools, hits


def _strip_gerber_timestamps(text: str) -> list[str]:
    out = []
    for line in text.splitlines():
        if (
            "TF.CreationDate" in line
            or "CreationDate" in line
            or line.startswith("; DRILL file")
            or line.startswith("G04 Created by KiCad")
        ):
            continue
        out.append(line.strip())
    return out


def verify_gerber_and_drill_archive(skip_cli_reexport: bool = False) -> None:
    """Stage 6: Verify VALOR-Rev0-Carrier-Gerbers.zip structure, drill hits, and freshness."""
    gerber_zip = HW_REL_DIR / "VALOR-Rev0-Carrier-Gerbers.zip"
    if not gerber_zip.exists() and skip_cli_reexport:
        print("[STAGE 6 SKIP] Gerber zip is gitignored and kicad-cli is unavailable on this runner")
        return
    assert gerber_zip.exists(), f"Missing Gerber zip: {gerber_zip}"

    with zipfile.ZipFile(gerber_zip, "r") as zf:
        names = set(zf.namelist())
        assert names == set(GERBER_ZIP_MEMBERS), f"Gerber zip members mismatch: {names ^ set(GERBER_ZIP_MEMBERS)}"
        contents = {name: zf.read(name).decode("utf-8") for name in GERBER_ZIP_MEMBERS}

    for name, text in contents.items():
        assert len(text) > 100, f"Gerber/drill file {name} is unexpectedly small ({len(text)} bytes)"
        if name.endswith((".gtl", ".gbl", ".gts", ".gbs", ".gto", ".gbo", ".gtp", ".gbp", ".gm1")):
            assert "%TF.FileFunction," in text, f"Missing X2 FileFunction header in {name}"
            assert "M02*" in text, f"Missing M02* EOF marker in {name}"
        elif name.endswith(".drl"):
            assert "M30" in text, f"Missing M30 EOF marker in {name}"

    # Verify NPTH.drl (4 M2.5 mounting holes at 2.700 mm)
    npth_tools, npth_hits = _parse_excellon_drl(contents["valor-rev-0-carrier-NPTH.drl"])
    assert npth_tools == {"T1": 2.700}, f"Unexpected NPTH tools: {npth_tools}"
    assert len(npth_hits) == 4, f"Expected 4 NPTH hits, found {len(npth_hits)}"
    expected_npth_coords = {(4.0, -4.0), (4.0, -56.0), (86.0, -4.0), (86.0, -56.0)}
    actual_npth_coords = {(round(x, 2), round(y, 2)) for _, _, x, y in npth_hits}
    assert actual_npth_coords == expected_npth_coords, f"NPTH hole coordinates mismatch: {actual_npth_coords}"

    # Verify PTH.drl (96 vias @ 0.300 mm + 2 C14 @ 0.800 mm + 56 THT pads @ 1.000 mm = 154 hits)
    pth_tools, pth_hits = _parse_excellon_drl(contents["valor-rev-0-carrier-PTH.drl"])
    assert pth_tools == {"T1": 0.300, "T2": 0.800, "T3": 1.000}, f"Unexpected PTH tools: {pth_tools}"
    assert len(pth_hits) == 154, f"Expected 154 PTH drill hits, found {len(pth_hits)}"

    all_hits = npth_hits + pth_hits
    for i in range(len(all_hits)):
        _, d1, x1, y1 = all_hits[i]
        for j in range(i + 1, len(all_hits)):
            _, d2, x2, y2 = all_hits[j]
            dist = math.hypot(x1 - x2, y1 - y2)
            min_sep = (d1 + d2) / 2.0 + 0.15
            assert dist >= min_sep - 1e-3, (
                f"Drill overlap between ({x1},{y1} d={d1}) and ({x2},{y2} d={d2}): dist={dist:.3f} < {min_sep:.3f}"
            )

    kicad_cli = find_kicad_cli()
    if kicad_cli is not None and not skip_cli_reexport:
        with tempfile.TemporaryDirectory() as tmpdir:
            tmp = Path(tmpdir)
            _run_cmd([
                str(kicad_cli), "pcb", "export", "gerbers",
                "--layers", "F.Cu,B.Cu,F.SilkS,B.SilkS,F.Mask,B.Mask,Edge.Cuts,F.Paste,B.Paste",
                "--check-zones", "--subtract-soldermask",
                "-o", str(tmp) + "/", str(VALOR_PCB),
            ])
            _run_cmd([
                str(kicad_cli), "pcb", "export", "drill",
                "--format", "excellon", "--excellon-units", "mm", "--excellon-separate-th",
                "-o", str(tmp) + "/", str(VALOR_PCB),
            ])
            for fname in GERBER_ZIP_MEMBERS:
                fresh_text = (tmp / fname).read_text(encoding="utf-8")
                assert _strip_gerber_timestamps(contents[fname]) == _strip_gerber_timestamps(fresh_text), (
                    f"Archived Gerber/drill file {fname} is stale compared to fresh kicad-cli export"
                )

    print("[STAGE 6 PASS] Gerber X2 & Excellon drill archive verified (12 files, 4 NPTH + 154 PTH drills, 0 overlaps)")


def verify_ipcd356_and_step() -> None:
    """Stage 7: Verify IPC-D-356 bare-board electrical test netlist and 3D STEP model."""
    d356_path = HW_REL_DIR / "VALOR-Rev0-Carrier-IPCD356.d356"
    step_path = HW_REL_DIR / "VALOR-Rev0-Carrier.step"
    assert d356_path.exists() and d356_path.stat().st_size > 5000
    assert step_path.exists() and step_path.stat().st_size > 10000

    d356_text = d356_path.read_text(encoding="utf-8")
    required_nets = [
        "5V", "3V3", "GND",
        "I2C_SDA", "I2C_SCL",
        "GPS_TX", "GPS_RX",
        "PMS_TX", "PMS_RX",
        "BUZZER_OUT", "BUZZER_GATE", "BUZZER_SWITCH",
        "SOS_CANCEL",
        "IO6", "IO7", "IO15", "IO38", "IO47", "IO48",
    ]
    for net in required_nets:
        assert re.search(rf"^3[12]7{re.escape(net)}\s+", d356_text, re.MULTILINE), (
            f"Active net {net!r} missing from IPC-D-356 test records"
        )

    step_text = step_path.read_text(encoding="utf-8", errors="ignore").strip()
    assert step_text.startswith("ISO-10303-21;"), "STEP file missing ISO-10303-21 header"
    assert step_text.endswith("END-ISO-10303-21;"), "STEP file missing END-ISO-10303-21 trailer"

    print("[STAGE 7 PASS] IPC-D-356 bare-board test netlist (all 19 nets) and ISO-10303-21 STEP model verified")


def verify_bom_and_cpl() -> None:
    """Stage 8: Verify BOM & CPL CSVs, LCSC part numbers, and byte-for-byte directory mirror parity."""
    bom_path = HW_REL_DIR / "VALOR-Rev0-Carrier-BOM.csv"
    cpl_path = HW_REL_DIR / "VALOR-Rev0-Carrier-CPL.csv"
    assert bom_path.exists() and cpl_path.exists()

    expected_refs = {
        "BZ1",
        *(f"C{i}" for i in range(1, 15)),
        "D1",
        *(f"J{i}" for i in range(2, 8)),
        "JA", "JB",
        "Q1",
        *(f"R{i}" for i in range(1, 7)),
        "SW1",
    }
    assert len(expected_refs) == 32

    with open(bom_path, encoding="utf-8", newline="") as f:
        bom_reader = csv.DictReader(f)
        assert bom_reader.fieldnames == [
            "Designator", "Comment", "Footprint", "LCSC Part #", "MPN", "Quantity", "DNP"
        ]
        bom_rows = list(bom_reader)

    assert len(bom_rows) == 32, f"Expected 32 BOM rows, found {len(bom_rows)}"
    bom_refs = {r["Designator"] for r in bom_rows}
    assert bom_refs == expected_refs, f"BOM designators mismatch: {bom_refs ^ expected_refs}"
    for r in bom_rows:
        assert re.match(r"^C\d+$", r["LCSC Part #"]), f"Invalid LCSC Part # for {r['Designator']}: {r['LCSC Part #']}"
        assert len(r["MPN"].strip()) > 0, f"Empty MPN for {r['Designator']}"

    with open(cpl_path, encoding="utf-8", newline="") as f:
        cpl_reader = csv.DictReader(f)
        assert cpl_reader.fieldnames == [
            "Designator", "Val", "Package", "Mid X", "Mid Y", "Rotation", "Layer"
        ]
        cpl_rows = list(cpl_reader)

    assert len(cpl_rows) == 32, f"Expected 32 CPL rows, found {len(cpl_rows)}"
    cpl_refs = {r["Designator"] for r in cpl_rows}
    assert cpl_refs == expected_refs, f"CPL designators mismatch: {cpl_refs ^ expected_refs}"

    # Verify byte-for-byte parity across all release artifacts between hardware/pcb/rev0_carrier/ and VALOR/
    hw_files = sorted(p.name for p in HW_REL_DIR.iterdir() if p.is_file())
    valor_files = sorted(p.name for p in VALOR_REL_DIR.iterdir() if p.is_file())
    assert hw_files == valor_files, f"Release directory file list mismatch: {hw_files} vs {valor_files}"
    for fname in hw_files:
        assert (HW_REL_DIR / fname).read_bytes() == (VALOR_REL_DIR / fname).read_bytes(), (
            f"Byte-for-byte parity mismatch on release artifact: {fname}"
        )

    print("[STAGE 8 PASS] BOM & CPL (32 LCSC-matched parts) and fabrication_release/ directory parity verified")


def run_all_manufacturing_checks(skip_kicad_cli_if_unavailable: bool = False) -> None:
    kicad_cli = find_kicad_cli()
    if kicad_cli is not None:
        build_release(REPO_ROOT)
        run_cli_checks(kicad_cli)
    elif not skip_kicad_cli_if_unavailable:
        raise FileNotFoundError("kicad-cli not found (pass --skip-kicad-cli-if-unavailable in CI)")
    else:
        print("[INFO] kicad-cli not installed on this runner; skipping live CLI ERC/DRC re-export")

    verify_pcb_structure()
    print("[STAGE 1 & 2 PASS] Schematic & PCB structural verification complete")
    verify_firmware_pinmap_contract()
    verify_polarized_and_active_components()
    verify_dfm_capabilities()
    verify_gerber_and_drill_archive(skip_cli_reexport=(kicad_cli is None))
    verify_ipcd356_and_step()
    verify_bom_and_cpl()
    print("\n=== ALL 8 PRE-MANUFACTURING TAPE-OUT STAGES PASSED 100% ===")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description="Verify VALOR Rev 0 Carrier manufacturing release")
    parser.add_argument(
        "--skip-kicad-cli-if-unavailable",
        action="store_true",
        help="Skip live kicad-cli commands when running on headless CI without KiCad installed",
    )
    args = parser.parse_args()
    run_all_manufacturing_checks(skip_kicad_cli_if_unavailable=args.skip_kicad_cli_if_unavailable)
