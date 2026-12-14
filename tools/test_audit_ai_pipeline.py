#!/usr/bin/env python3
"""Unit tests for tools/audit_ai_pipeline.py (pure Python stdlib)."""
from __future__ import annotations

import ast
import io
import json
import sys
import tempfile
import unittest
from contextlib import redirect_stdout
from pathlib import Path

TOOLS_DIR = Path(__file__).resolve().parent
REPO_ROOT = TOOLS_DIR.parent
if str(TOOLS_DIR) not in sys.path:
    sys.path.insert(0, str(TOOLS_DIR))
if str(REPO_ROOT / "firmware" / "core") not in sys.path:
    sys.path.insert(0, str(REPO_ROOT / "firmware" / "core"))

import audit_ai_pipeline as aap  # noqa: E402


class TestAuditAiPipeline(unittest.TestCase):
    def test_no_numpy_dependency(self) -> None:
        src = (TOOLS_DIR / "audit_ai_pipeline.py").read_text(encoding="utf-8")
        tree = ast.parse(src)
        imported = set()
        for node in ast.walk(tree):
            if isinstance(node, ast.Import):
                for alias in node.names:
                    imported.add(alias.name.split(".")[0])
            elif isinstance(node, ast.ImportFrom) and node.module:
                imported.add(node.module.split(".")[0])
        self.assertNotIn("numpy", imported, "audit_ai_pipeline.py must remain pure stdlib (no numpy)")

    def test_classify_tier_matches_shipped_c_thresholds(self) -> None:
        self.assertEqual(aap.classify_tier(0.00), 0)
        self.assertEqual(aap.classify_tier(0.2499), 0)
        self.assertEqual(aap.classify_tier(0.25), 1)
        self.assertEqual(aap.classify_tier(0.47), 1)  # guards 0.45 vs 0.50 drift
        self.assertEqual(aap.classify_tier(0.50), 2)
        self.assertEqual(aap.classify_tier(0.6999), 2)
        self.assertEqual(aap.classify_tier(0.70), 3)

    def test_parse_fp32_inc_shapes(self) -> None:
        fp32_path = REPO_ROOT / "firmware" / "core" / "nn_risk_model_trained.c.inc"
        fp32 = aap.parse_fp32_inc(fp32_path)
        self.assertEqual((len(fp32["W1"]), len(fp32["W1"][0])), (24, 6))
        self.assertEqual(len(fp32["b1"]), 24)
        self.assertEqual((len(fp32["W2"]), len(fp32["W2"][0])), (16, 24))
        self.assertEqual(len(fp32["b2"]), 16)
        self.assertEqual((len(fp32["W3"]), len(fp32["W3"][0])), (3, 16))
        self.assertEqual(len(fp32["b3"]), 3)

    def test_three_backend_forwards_and_rtl_golden(self) -> None:
        import export_fpga_nn_weights as exp

        fp32 = aap.parse_fp32_inc(REPO_ROOT / "firmware" / "core" / "nn_risk_model_trained.c.inc")
        int8_model = exp.parse_model(REPO_ROOT / "firmware" / "core" / "nn_risk_model_int8.c.inc")
        scales = int8_model[6]
        bram0 = aap.load_hex_bytes(REPO_ROOT / "hardware" / "common" / "nn_bram0_init.hex")
        bram1 = aap.load_hex_bytes(REPO_ROOT / "hardware" / "common" / "nn_bram1_init.hex")
        self.assertEqual(len(bram0), 512)
        self.assertEqual(len(bram1), 512)

        # Golden vector from hardware/common/tb_nn_int8_accelerator.v: heat_stroke
        # in_q = (183, 23, 204, 220, 217, 15) -> out_q = (221, 25, 106)
        x_norm = [q / 255.0 for q in (183, 23, 204, 220, 217, 15)]
        out_fp32 = aap.forward_fp32(fp32, x_norm)
        out_int8 = aap.forward_mcu_int8(int8_model, x_norm)
        out_fpga = aap.forward_fpga_rtl(bram0, bram1, scales["act3_scale"], x_norm)

        for vec in (out_fp32, out_int8, out_fpga):
            self.assertEqual(len(vec), 3)
            for v in vec:
                self.assertGreaterEqual(v, 0.0)
                self.assertLessEqual(v, 1.0)

        self.assertAlmostEqual(out_fpga[0], 221 * scales["act3_scale"], places=7)
        self.assertAlmostEqual(out_fpga[1], 25 * scales["act3_scale"], places=7)
        self.assertAlmostEqual(out_fpga[2], 106 * scales["act3_scale"], places=7)

    def test_three_way_forward_shapes_and_parity(self) -> None:
        metrics = aap.run_full_audit()
        self.assertEqual(metrics["synthetic_val"]["n"], 7000)
        self.assertEqual(metrics["mimic_normal"]["n"], 16387)
        self.assertEqual(metrics["mimic_heatwave"]["n"], 16387)
        self.assertEqual(metrics["mimic_smog"]["n"], 16387)

        # MCU-INT8 vs FPGA-RTL agreement must exceed 98% on canonical 0.25/0.50/0.70 tiers
        self.assertGreaterEqual(metrics["synthetic_val"]["int8_vs_fpga"]["tier_agree_pct"], 98.0)
        self.assertGreaterEqual(metrics["mimic_normal"]["fp32_vs_int8"]["tier_agree_pct"], 99.0)

        # Per-axis 4x4 confusion matrices against teacher labels
        for axis in ("heat", "pollution", "flood"):
            cm = metrics["synthetic_val"]["confusion_int8_vs_teacher"][axis]
            self.assertEqual(len(cm), 4)
            for row in cm:
                self.assertEqual(len(row), 4)
            self.assertEqual(sum(sum(row) for row in cm), 7000)

        # Missing-feature perturbation report must quantify both pm25=0 and spo2=96 effects
        self.assertEqual(metrics["perturbation"]["n"], 1000)
        self.assertIn("pm25_missing_max_heat_delta", metrics["perturbation"])
        self.assertIn("pm25_missing_max_flood_delta", metrics["perturbation"])
        self.assertIn("spo2_missing_max_heat_delta", metrics["perturbation"])
        self.assertIn("spo2_missing_max_flood_delta", metrics["perturbation"])

        # Warm-environment flood teacher false-positive rate must be quantified
        self.assertIn("warm_heatwave_flood_fp_rate_pct", metrics["teacher_drift"])
        self.assertGreater(metrics["teacher_drift"]["warm_heatwave_flood_fp_rate_pct"], 0.0)

        # Teacher vs C rule-engine drift section must cover all 4 archetypes
        self.assertGreaterEqual(len(metrics["archetypes"]), 4)

    def test_cli_check_json_and_write_report(self) -> None:
        with tempfile.TemporaryDirectory() as tmpdir:
            report_path = Path(tmpdir) / "AI_SYSTEM_AUDIT.md"
            buf = io.StringIO()
            with redirect_stdout(buf):
                rc = aap.main(["--write-report", str(report_path), "--check", "--json"])
            self.assertEqual(rc, 0)
            self.assertTrue(report_path.exists())
            report_text = report_path.read_text(encoding="utf-8")
            self.assertIn("AI System Audit", report_text)
            self.assertIn("nnbench", report_text)
            payload = json.loads(buf.getvalue())
            self.assertEqual(payload["synthetic_val"]["n"], 7000)


if __name__ == "__main__":
    unittest.main()
