#!/usr/bin/env python3
"""
Unit tests for VALOR Rev 0 Carrier Fabrication & PCBA Release Builder.
"""

import csv
import unittest
import zipfile
from pathlib import Path
from build_fabrication_release import build_release, REPO_ROOT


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


if __name__ == "__main__":
    unittest.main()
