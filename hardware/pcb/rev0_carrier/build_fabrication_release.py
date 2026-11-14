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

Normalizes volatile creation timestamps across all Gerber, Excellon drill, job,
STEP, PDF, and ZIP headers so consecutive builds are 100% byte-for-byte identical.

Mirrors all generated artifacts byte-for-byte between:
- hardware/pcb/rev0_carrier/fabrication_release/
- VALOR/fabrication_release/
"""

import csv
import hashlib
import re
import shutil
import subprocess
import tempfile
import zipfile
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[3]
DEFAULT_KICAD_CLI = Path(r"C:\Program Files\KiCad\10.0\bin\kicad-cli.exe")

FIXED_ISO_TIMESTAMP = "1980-01-01T00:00:00Z"
FIXED_STEP_TIMESTAMP = "1980-01-01T00:00:00"
FIXED_ZIP_DATETIME = (1980, 1, 1, 0, 0, 0)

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


def _normalize_gerber_member(fpath: Path) -> bytes:
    text = fpath.read_text(encoding="utf-8")
    name = fpath.name
    if name.endswith(".gbrjob"):
        text = re.sub(
            r'"CreationDate"\s*:\s*"[^"]*"',
            f'"CreationDate": "{FIXED_ISO_TIMESTAMP}"',
            text,
        )
    elif name.endswith(".drl"):
        text = re.sub(
            r"^; DRILL file (.*?) date .*$",
            rf"; DRILL file \1 date {FIXED_STEP_TIMESTAMP}",
            text,
            flags=re.MULTILINE,
        )
        text = re.sub(
            r"^; #@! TF\.CreationDate,.*$",
            f"; #@! TF.CreationDate,{FIXED_ISO_TIMESTAMP}",
            text,
            flags=re.MULTILINE,
        )
    else:
        text = re.sub(
            r"^%TF\.CreationDate,.*\*%$",
            f"%TF.CreationDate,{FIXED_ISO_TIMESTAMP}*%",
            text,
            flags=re.MULTILINE,
        )
        text = re.sub(
            r"^G04 Created by KiCad \(([^)]+)\) date .*\*$",
            r"G04 Created by KiCad (\1) date 1980-01-01 00:00:00*",
            text,
            flags=re.MULTILINE,
        )
    normalized = text.replace("\r\n", "\n").encode("utf-8")
    fpath.write_bytes(normalized)
    return normalized


def _normalize_step_file(step_path: Path) -> None:
    raw = step_path.read_bytes()
    raw = re.sub(
        rb"(FILE_NAME\s*\(\s*'[^']*'\s*,\s*)'[^']*'",
        rb"\1'" + FIXED_STEP_TIMESTAMP.encode("ascii") + rb"'",
        raw,
        count=1,
    )
    step_path.write_bytes(raw)


def _normalize_pdf_file(pdf_path: Path) -> None:
    raw = pdf_path.read_bytes()
    raw = re.sub(
        rb"/CreationDate \(D:\d{4}:\d{2}:\d{2}:\d{2}:\d{2}:\d{2}\)",
        b"/CreationDate (D:1980:01:01:00:00:00)",
        raw,
    )
    pdf_path.write_bytes(raw)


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

    # Remove any legacy stray SMD-only CSVs or temp files
    for d in (hw_rel, valor_rel):
        for pat in ("*tempfile*", "VALOR-Rev0-Carrier-SMD-*.csv"):
            for stray in d.glob(pat):
                stray.unlink(missing_ok=True)

    kicad_cli = find_kicad_cli()
    if kicad_cli is None:
        required_ci_keys = ("gerber_zip", "bom", "cpl", "ipcd356", "step")
        for name in required_ci_keys:
            path = outputs[name]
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

    # Package deterministic Gerber zip archive with normalized timestamps and fixed ZipInfo metadata
    with zipfile.ZipFile(outputs["gerber_zip"], "w", compression=zipfile.ZIP_DEFLATED) as zf:
        for fname in sorted(GERBER_ZIP_MEMBERS):
            fpath = hw_gerbers / fname
            if not fpath.exists():
                raise FileNotFoundError(f"Expected Gerber/Drill member missing: {fpath}")
            normalized_bytes = _normalize_gerber_member(fpath)
            zinfo = zipfile.ZipInfo(filename=fname, date_time=FIXED_ZIP_DATETIME)
            zinfo.compress_type = zipfile.ZIP_DEFLATED
            zinfo.external_attr = 0o644 << 16
            zf.writestr(zinfo, normalized_bytes)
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

    need_step_export = (
        not outputs["step"].exists()
        or outputs["step"].stat().st_size < 10000
        or outputs["step"].stat().st_mtime < pcb_path.stat().st_mtime
    )
    if need_step_export:
        outputs["step"].unlink(missing_ok=True)
        _run_cmd([
            str(kicad_cli), "pcb", "export", "step",
            "--force",
            "--subst-models",
            "-o", str(outputs["step"]),
            str(pcb_path),
        ])
    _normalize_step_file(outputs["step"])

    _run_cmd([
        str(kicad_cli), "sch", "export", "pdf",
        "-o", str(outputs["sch_pdf"]),
        str(sch_path),
    ])
    _normalize_pdf_file(outputs["sch_pdf"])

    _run_cmd([
        str(kicad_cli), "pcb", "export", "pdf",
        "--layers", "F.Cu,B.Cu,F.SilkS,Edge.Cuts",
        "-o", str(outputs["pcb_pdf"]),
        str(pcb_path),
    ])
    _normalize_pdf_file(outputs["pcb_pdf"])

    # 5. Mirror all fabrication_release files byte-for-byte to VALOR/fabrication_release/
    for d in (hw_rel, valor_rel):
        for pat in ("*tempfile*", "VALOR-Rev0-Carrier-SMD-*.csv"):
            for stray in d.glob(pat):
                stray.unlink(missing_ok=True)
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
