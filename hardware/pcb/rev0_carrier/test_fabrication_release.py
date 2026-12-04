#!/usr/bin/env python3
"""
Unit tests for VALOR Rev 0 Carrier Fabrication & PCBA Release Builder.
"""

import csv
import sys
import unittest
import zipfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

from build_fabrication_release import build_release, find_kicad_cli, REPO_ROOT
from verify_manufacturing_release import (
    verify_firmware_pinmap_contract,
    verify_polarized_and_active_components,
    verify_dfm_capabilities,
    verify_gerber_and_drill_archive,
    verify_ipcd356_and_step,
    verify_bom_and_cpl,
    run_all_manufacturing_checks,
)


@unittest.skipUnless(find_kicad_cli() is not None, "kicad-cli not installed on headless CI runner")
class TestFabricationReleaseBuilder(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.outputs = build_release(REPO_ROOT)

    def test_bom_has_lcsc_mpn_and_clean_designators(self):
        bom_path = self.outputs["bom"]
        with open(bom_path, encoding="utf-8", newline="") as f:
            rows = list(csv.DictReader(f))
        self.assertEqual(len(rows), 32)
        designators = {r["Designator"] for r in rows}
        self.assertIn("JA", designators)
        self.assertIn("JB", designators)
        self.assertIn("R6", designators)
        for r in rows:
            self.assertNotIn("?", r["Designator"], f"Unannotated ref in BOM: {r}")
            self.assertRegex(r["LCSC Part #"], r"^C\d+$", f"Missing LCSC part for {r['Designator']}")
            self.assertTrue(len(r["MPN"].strip()) > 0, f"Missing MPN for {r['Designator']}")

    def test_cpl_headers_and_component_coverage(self):
        cpl_path = self.outputs["cpl"]
        with open(cpl_path, encoding="utf-8", newline="") as f:
            reader = csv.DictReader(f)
            self.assertEqual(
                reader.fieldnames,
                ["Designator", "Val", "Package", "Mid X", "Mid Y", "Rotation", "Layer"],
            )
            rows = list(reader)
        self.assertEqual(len(rows), 32)
        for r in rows:
            x, y = float(r["Mid X"]), abs(float(r["Mid Y"]))
            self.assertTrue(0.0 < x < 90.0 and 0.0 < y < 60.0, f"Out of board bounds: {r}")

    def test_gerber_zip_and_ancillary_files_exist_and_mirror(self):
        expected_zip_members = {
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
        }
        with zipfile.ZipFile(self.outputs["gerber_zip"]) as zf:
            self.assertEqual(set(zf.namelist()), expected_zip_members)
        self.assertTrue(self.outputs["ipcd356"].stat().st_size > 5000)
        self.assertTrue(self.outputs["step"].stat().st_size > 10000)

    def test_release_is_reproducible(self):
        import time
        first_zip = self.outputs["gerber_zip"].read_bytes()
        first_step = self.outputs["step"].read_bytes()
        time.sleep(1.1)
        second_outputs = build_release(REPO_ROOT)
        second_zip = second_outputs["gerber_zip"].read_bytes()
        second_step = second_outputs["step"].read_bytes()
        self.assertEqual(first_zip, second_zip, "VALOR-Rev0-Carrier-Gerbers.zip is not byte-for-byte reproducible")
        self.assertEqual(first_step, second_step, "VALOR-Rev0-Carrier.step is not byte-for-byte reproducible")


class TestManufacturingVerificationSuite(unittest.TestCase):
    def test_stage_3_firmware_pinmap_contract(self):
        verify_firmware_pinmap_contract()

    def test_stage_4_polarized_and_active_components(self):
        verify_polarized_and_active_components()

    def test_stage_5_dfm_capabilities(self):
        verify_dfm_capabilities()

    def test_stage_6_gerber_and_drill_archive(self):
        verify_gerber_and_drill_archive(skip_cli_reexport=(find_kicad_cli() is None))

    def test_stage_7_ipcd356_and_step(self):
        verify_ipcd356_and_step()

    def test_stage_8_bom_and_cpl_parity(self):
        verify_bom_and_cpl()

    def test_manufacturing_checklist_exists_and_synced(self):
        hw_doc = REPO_ROOT / "hardware" / "pcb" / "rev0_carrier" / "fabrication_release" / "MANUFACTURING_CHECKLIST.md"
        valor_doc = REPO_ROOT / "VALOR" / "fabrication_release" / "MANUFACTURING_CHECKLIST.md"
        self.assertTrue(hw_doc.exists())
        self.assertTrue(valor_doc.exists())
        self.assertEqual(hw_doc.read_bytes(), valor_doc.read_bytes())
        text = hw_doc.read_text(encoding="utf-8")
        for token in (
            "VALOR-Rev0-Carrier-Gerbers.zip",
            "VALOR-Rev0-Carrier-BOM.csv",
            "VALOR-Rev0-Carrier-CPL.csv",
            "VALOR-Rev0-Carrier-IPCD356.d356",
            "90.00 mm x 60.00 mm",
            "C96150",
            "selftest",
            "SELFTEST PASS",
        ):
            self.assertIn(token, text)


if __name__ == "__main__":
    unittest.main()
