#!/usr/bin/env python3
"""
Deterministic Fabrication & PCBA Release Builder for VALOR Rev 0 Carrier
(hardware/pcb/rev0_carrier/build_fabrication_release.py)

Drives KiCad 10 CLI (kicad-cli) to export:
- VALOR-Rev0-Carrier-Gerbers.zip (9 Gerber X2 layers + PTH.drl + NPTH.drl + job.gbrjob)
- VALOR-Rev0-Carrier-BOM.csv (JLCPCB / PCBWay BOM with LCSC Part # & MPN, clean JA/JB refs)
- VALOR-Rev0-Carrier-CPL.csv (JLCPCB / PCBWay Pick-and-Place CPL with standard headers)
- VALOR-Rev0-Carrier-IPCD356.d356 (IPC-D-356 bare-board electrical test netlist)
- VALOR-Rev0-Carrier.step (3D STEP mechanical assembly model)
- VALOR-Rev0-Carrier-Schematic.pdf & VALOR-Rev0-Carrier-PCB.pdf

Mirrors all generated artifacts byte-for-byte between:
- hardware/pcb/rev0_carrier/fabrication_release/
- VALOR/fabrication_release/
"""

import csv
import shutil
import subprocess
import tempfile
import zipfile
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[3]
DEFAULT_KICAD_CLI = Path(r"C:\Program Files\KiCad\10.0\bin\kicad-cli.exe")

GERBER_ZIP_MEMBERS = [
    "valor-rev-0-carrier-B_Cu.gbl",
    "valor-rev-0-carrier-B_Mask.gbs",
    "valor-rev-0-carrier-B_Paste.gbp",
    "valor-rev-0-carrier-B_Silkscreen.gbo",
    "valor-rev-0-carrier-Edge_Cuts.gm1",
    "valor-rev-0-carrier-F_Cu.gtl",
    "valor-rev-0-carrier-F_Mask.gts",
    "valor-rev-0-carrier-F_Paste.gtp",
    "valor-rev-0-carrier-F_Silkscreen.gto",
    "valor-rev-0-carrier-NPTH.drl",
    "valor-rev-0-carrier-PTH.drl",
    "valor-rev-0-carrier-job.gbrjob",
]


def find_kicad_cli() -> Path | None:
    if DEFAULT_KICAD_CLI.exists():
        return DEFAULT_KICAD_CLI
    which_cli = shutil.which("kicad-cli")
    if which_cli:
        return Path(which_cli)
    return None


def _run_cmd(cmd: list[str]) -> None:
    proc = subprocess.run(cmd, capture_output=True, text=True)
    if proc.returncode != 0:
        raise RuntimeError(
            f"Command failed (exit {proc.returncode}): {' '.join(cmd)}\n"
            f"STDOUT:\n{proc.stdout}\nSTDERR:\n{proc.stderr}"
        )


def build_release(repo_root: Path = REPO_ROOT) -> dict[str, Path]:
    hw_dir = repo_root / "hardware" / "pcb" / "rev0_carrier"
    valor_dir = repo_root / "VALOR"

    sch_path = hw_dir / "valor-rev-0-carrier.kicad_sch"
    pcb_path = hw_dir / "valor-rev-0-carrier.kicad_pcb"

    hw_rel = hw_dir / "fabrication_release"
    valor_rel = valor_dir / "fabrication_release"
    hw_gerbers = hw_dir / "gerbers"
    valor_gerbers = valor_dir / "gerbers"

    hw_rel.mkdir(parents=True, exist_ok=True)
    valor_rel.mkdir(parents=True, exist_ok=True)
    hw_gerbers.mkdir(parents=True, exist_ok=True)
    valor_gerbers.mkdir(parents=True, exist_ok=True)

    outputs = {
        "gerber_zip": hw_rel / "VALOR-Rev0-Carrier-Gerbers.zip",
        "bom": hw_rel / "VALOR-Rev0-Carrier-BOM.csv",
        "cpl": hw_rel / "VALOR-Rev0-Carrier-CPL.csv",
        "ipcd356": hw_rel / "VALOR-Rev0-Carrier-IPCD356.d356",
        "step": hw_rel / "VALOR-Rev0-Carrier.step",
        "sch_pdf": hw_rel / "VALOR-Rev0-Carrier-Schematic.pdf",
        "pcb_pdf": hw_rel / "VALOR-Rev0-Carrier-PCB.pdf",
    }

    kicad_cli = find_kicad_cli()
    if kicad_cli is None:
        # In CI environments without KiCad installed, verify pre-generated artifacts exist
        for name, path in outputs.items():
            if not path.exists():
                raise FileNotFoundError(
                    f"kicad-cli is not installed and pre-generated artifact '{name}' is missing at {path}"
                )
        return outputs

    # 1. Export Gerbers & Excellon Drills
    _run_cmd([
        str(kicad_cli), "pcb", "export", "gerbers",
        "--layers", "F.Cu,B.Cu,F.SilkS,B.SilkS,F.Mask,B.Mask,Edge.Cuts,F.Paste,B.Paste",
        "--check-zones",
        "--subtract-soldermask",
        "-o", str(hw_gerbers) + "/",
        str(pcb_path),
    ])
    _run_cmd([
        str(kicad_cli), "pcb", "export", "drill",
        "--format", "excellon",
        "--excellon-units", "mm",
        "--excellon-separate-th",
        "-o", str(hw_gerbers) + "/",
        str(pcb_path),
    ])

    # Package deterministic Gerber zip archive
    with zipfile.ZipFile(outputs["gerber_zip"], "w", compression=zipfile.ZIP_DEFLATED) as zf:
        for fname in sorted(GERBER_ZIP_MEMBERS):
            fpath = hw_gerbers / fname
            if not fpath.exists():
                raise FileNotFoundError(f"Expected Gerber/Drill member missing: {fpath}")
            zf.write(fpath, arcname=fname)
            shutil.copy2(fpath, valor_gerbers / fname)

    # 2. Export & Normalize BOM CSV (preserve LCSC, MPN, and fix JA? -> JA, JB? -> JB)
    with tempfile.TemporaryDirectory() as tmpdir:
        raw_bom = Path(tmpdir) / "raw_bom.csv"
        _run_cmd([
            str(kicad_cli), "sch", "export", "bom",
            "--fields", "Reference,Value,Footprint,LCSC,MPN,${QUANTITY},${DNP}",
            "--labels", "Designator,Comment,Footprint,LCSC Part #,MPN,Quantity,DNP",
            "--group-by", "",
            "-o", str(raw_bom),
            str(sch_path),
        ])
        with open(raw_bom, encoding="utf-8", newline="") as f:
            reader = csv.DictReader(f)
            bom_rows = []
            for row in reader:
                des = row["Designator"].strip()
                if des.endswith("?"):
                    des = des[:-1]
                # Skip mechanical mounting holes or test points if any appear without LCSC
                if des.startswith(("H", "TP")):
                    continue
                row["Designator"] = des
                bom_rows.append(row)

        bom_rows.sort(key=lambda r: r["Designator"])
        fieldnames = ["Designator", "Comment", "Footprint", "LCSC Part #", "MPN", "Quantity", "DNP"]
        with open(outputs["bom"], "w", encoding="utf-8", newline="") as f:
            writer = csv.DictWriter(f, fieldnames=fieldnames)
            writer.writeheader()
            for r in bom_rows:
                writer.writerow({k: r.get(k, "") for k in fieldnames})

        # 3. Export & Normalize CPL (Pick-and-Place Position CSV)
        raw_pos = Path(tmpdir) / "raw_pos.csv"
        _run_cmd([
            str(kicad_cli), "pcb", "export", "pos",
            "--format", "csv",
            "--units", "mm",
            "-o", str(raw_pos),
            str(pcb_path),
        ])
        with open(raw_pos, encoding="utf-8", newline="") as f:
            pos_reader = csv.DictReader(f)
            cpl_rows = []
            for row in pos_reader:
                ref = row["Ref"].strip()
                if ref.startswith(("H", "TP")):
                    continue
                cpl_rows.append({
                    "Designator": ref,
                    "Val": row["Val"].strip(),
                    "Package": row["Package"].strip(),
                    "Mid X": row["PosX"].strip(),
                    "Mid Y": row["PosY"].strip(),
                    "Rotation": row["Rot"].strip(),
                    "Layer": row["Side"].strip(),
                })

        cpl_rows.sort(key=lambda r: r["Designator"])
        cpl_fields = ["Designator", "Val", "Package", "Mid X", "Mid Y", "Rotation", "Layer"]
        with open(outputs["cpl"], "w", encoding="utf-8", newline="") as f:
            writer = csv.DictWriter(f, fieldnames=cpl_fields)
            writer.writeheader()
            for r in cpl_rows:
                writer.writerow(r)

    # 4. Export IPC-D-356 Netlist, 3D STEP, and Schematic/PCB PDFs
    _run_cmd([
        str(kicad_cli), "pcb", "export", "ipcd356",
        "-o", str(outputs["ipcd356"]),
        str(pcb_path),
    ])
    outputs["step"].unlink(missing_ok=True)
    for d in (hw_rel, valor_rel):
        for tmp_step in d.glob("*tempfile*"):
            tmp_step.unlink(missing_ok=True)
    _run_cmd([
        str(kicad_cli), "pcb", "export", "step",
        "--force",
        "--subst-models",
        "-o", str(outputs["step"]),
        str(pcb_path),
    ])
    _run_cmd([
        str(kicad_cli), "sch", "export", "pdf",
        "-o", str(outputs["sch_pdf"]),
        str(sch_path),
    ])
    _run_cmd([
        str(kicad_cli), "pcb", "export", "pdf",
        "--layers", "F.Cu,B.Cu,F.SilkS,Edge.Cuts",
        "-o", str(outputs["pcb_pdf"]),
        str(pcb_path),
    ])

    # 5. Mirror all fabrication_release files byte-for-byte to VALOR/fabrication_release/
    for d in (hw_rel, valor_rel):
        for tmp_step in d.glob("*tempfile*"):
            tmp_step.unlink(missing_ok=True)
    for item in hw_rel.iterdir():
        if item.is_file():
            shutil.copy2(item, valor_rel / item.name)
    for item in list(valor_rel.iterdir()):
        if item.is_file() and not (hw_rel / item.name).exists():
            item.unlink(missing_ok=True)

    return outputs


if __name__ == "__main__":
    generated = build_release(REPO_ROOT)
    for k, v in generated.items():
        print(f"[GENERATED] {k}: {v.relative_to(REPO_ROOT)} ({v.stat().st_size} bytes)")
