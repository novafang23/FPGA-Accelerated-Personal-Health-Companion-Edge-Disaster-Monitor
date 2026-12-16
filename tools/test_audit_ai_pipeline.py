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

        # Golden vector from hardware/common/tb_nn_int8_accelerator.v: heat_stroke (v2.1 QAT)
        # in_q = (183, 23, 204, 220, 217, 15) -> out_q = (239, 43, 1)
        x_norm = [q / 255.0 for q in (183, 23, 204, 220, 217, 15)]
        out_fp32 = aap.forward_fp32(fp32, x_norm)
        out_int8 = aap.forward_mcu_int8(int8_model, x_norm)
        out_fpga = aap.forward_fpga_rtl(bram0, bram1, scales["act3_scale"], x_norm)

        for vec in (out_fp32, out_int8, out_fpga):
            self.assertEqual(len(vec), 3)
            for v in vec:
                self.assertGreaterEqual(v, 0.0)
                self.assertLessEqual(v, 1.0)

        self.assertAlmostEqual(out_fpga[0], 239 * scales["act3_scale"], places=7)
        self.assertAlmostEqual(out_fpga[1], 43 * scales["act3_scale"], places=7)
        self.assertAlmostEqual(out_fpga[2], 1 * scales["act3_scale"], places=7)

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

        # v2.1 warm-environment flood guard must eliminate warm false positives (< 1.0%)
        self.assertIn("warm_heatwave_flood_fp_rate_pct", metrics["teacher_drift"])
        self.assertLess(metrics["teacher_drift"]["warm_heatwave_flood_fp_rate_pct"], 1.0)
        self.assertGreaterEqual(metrics["teacher_drift"]["heat_teacher_vs_c_rule_agree_pct"], 99.9)
        self.assertGreaterEqual(metrics["teacher_drift"]["pollution_teacher_vs_c_rule_agree_pct"], 99.9)
        self.assertGreaterEqual(metrics["mimic_heatwave"]["fp32_vs_int8"]["joint_tier_agree_pct"], 95.0)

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
            self.assertIn("[main_shrikefi.c](../firmware/shrikefi/main_shrikefi.c)", report_text)
            self.assertNotIn("Both exceed 99%", report_text)
            payload = json.loads(buf.getvalue())
            self.assertEqual(payload["synthetic_val"]["n"], 7000)

    def test_normalize_features_bounds_and_midpoint(self) -> None:
        self.assertEqual(aap.normalize_features(40.0, 1.0, 70.0, -10.0, 0.0, 0.0), [0.0] * 6)
        self.assertEqual(aap.normalize_features(10.0, 0.0, 50.0, -30.0, -5.0, -1.0), [0.0] * 6)
        self.assertEqual(aap.normalize_features(200.0, 100.0, 100.0, 55.0, 100.0, 500.0), [1.0] * 6)
        self.assertEqual(aap.normalize_features(250.0, 150.0, 105.0, 70.0, 110.0, 800.0), [1.0] * 6)
        mid = aap.normalize_features(120.0, 50.5, 85.0, 22.5, 50.0, 250.0)
        for v in mid:
            self.assertAlmostEqual(v, 0.5, places=7)

    def test_teacher_functions_guards_and_v21_alignment(self) -> None:
        # Heat teacher: <27 guard and exact NWS Rothfusz HI (50 C, 65% RH -> clamped 58 C -> +40 +30 +30 = 1.00)
        self.assertEqual(aap.ctsi_teacher(150.0, 5.0, 26.5, 80.0), 0.0)
        self.assertAlmostEqual(aap.ctsi_teacher(140.0, 8.0, 50.0, 65.0), 1.00, places=6)
        # Pollution teacher: <=35 guard and 2024 EPA AQI floor (PM2.5=250 -> AQI >= 301 -> floor 0.75 CRITICAL)
        self.assertEqual(aap.prsi_teacher(140.0, 85.0, 35.0, 8.0), 0.0)
        self.assertAlmostEqual(aap.prsi_teacher(72.0, 98.0, 250.0, 45.0), 0.75, places=6)
        # Flood teacher: warm guard (>=20 C -> 0.0) + wet-cold humidity weighting
        self.assertEqual(aap.flood_teacher(155.0, 47.0, 6.0, 80.0), 0.0)
        self.assertAlmostEqual(aap.flood_teacher(45.0, -2.0, 6.0, 90.0), 0.95, places=6)
        self.assertAlmostEqual(aap.flood_teacher(42.0, 4.0, 6.0, 95.0), 0.91, places=6)

    def test_c_rule_engine_mirrors(self) -> None:
        # NWS Rothfusz heat index: <27 passthrough, dry adjustment (<13% RH), humid adjustment, 58 C clamp
        self.assertEqual(aap.calculate_nws_heat_index(25.0, 80.0), 25.0)
        dry_hi = aap.calculate_nws_heat_index(35.0, 10.0)
        self.assertLess(dry_hi, 35.0)
        self.assertGreater(dry_hi, 30.0)
        humid_hi = aap.calculate_nws_heat_index(28.0, 90.0)
        self.assertGreater(humid_hi, 30.0)
        self.assertEqual(aap.calculate_nws_heat_index(50.0, 90.0), 58.0)

        # EPA 2024 PM2.5 AQI breakpoints
        self.assertEqual(aap.epa_pm25_aqi(-1.0), -1)
        self.assertEqual(aap.epa_pm25_aqi(0.0), 0)
        self.assertEqual(aap.epa_pm25_aqi(9.0), 50)
        self.assertEqual(aap.epa_pm25_aqi(35.4), 100)
        self.assertEqual(aap.epa_pm25_aqi(55.4), 150)
        self.assertEqual(aap.epa_pm25_aqi(125.4), 200)
        self.assertEqual(aap.epa_pm25_aqi(225.4), 300)
        self.assertEqual(aap.epa_pm25_aqi(400.0), 500)

        # Heat tier: <27 guard and exact Rothfusz alignment between C and teacher
        self.assertEqual(aap.c_rule_heat_tier(150.0, 5.0, 26.5, 80.0), 0)
        self.assertEqual(aap.c_rule_heat_tier(140.0, 8.0, 50.0, 65.0), 3)
        self.assertEqual(aap.c_rule_heat_tier(100.0, 30.0, 36.0, 45.0), 1)
        self.assertEqual(aap.c_rule_heat_tier(100.0, 30.0, 42.0, 40.0), 2)
        self.assertAlmostEqual(aap.ctsi_teacher(100.0, 30.0, 42.0, 40.0), 0.50, places=6)
        self.assertEqual(aap.c_rule_heat_tier(72.0, 40.0, float("nan"), 50.0), -1)

        # Pollution tier: negative/NaN UNKNOWN, <=35 clean guard, EPA AQI floor escalation
        self.assertEqual(aap.c_rule_pollution_tier(120.0, 85.0, -1.0, 10.0), -1)
        self.assertEqual(aap.c_rule_pollution_tier(120.0, 85.0, float("nan"), 10.0), -1)
        self.assertEqual(aap.c_rule_pollution_tier(140.0, 85.0, 35.0, 8.0), 0)
        self.assertEqual(aap.c_rule_pollution_tier(72.0, 98.0, 250.0, 45.0), 3)

        # Flood tier: skin-temp CRITICAL, warm guards (>=34 skin / >=20 ambient), ambient HIGH cap, out-of-range UNKNOWN
        self.assertEqual(aap.c_rule_flood_tier(45.0, 25.0, 50.0, 6.0, skin_temp=24.5), 3)
        self.assertEqual(aap.c_rule_flood_tier(155.0, 50.0, 65.0, 6.0, skin_temp=39.0), 0)
        self.assertEqual(aap.c_rule_flood_tier(155.0, 48.0, 80.0, 6.0, skin_temp=0.0), 0)
        self.assertEqual(aap.c_rule_flood_tier(45.0, -2.0, 90.0, 6.0, skin_temp=0.0), 2)
        self.assertEqual(aap.c_rule_flood_tier(72.0, -25.0, 50.0, 45.0, skin_temp=0.0), -1)

    def test_run_check_rejects_failures(self) -> None:
        def make_valid_metrics() -> dict:
            return {
                "bram_matches_exporter": True,
                "synthetic_val": {
                    "n": 7000,
                    "int8_vs_fpga": {"tier_agree_pct": 99.0},
                    "fp32_vs_int8": {"tier_agree_pct": 97.0},
                },
                "mimic_normal": {
                    "n": 16387,
                    "fp32_vs_int8": {"joint_tier_agree_pct": 99.9},
                    "int8_vs_fpga": {"tier_agree_pct": 99.9},
                },
                "mimic_heatwave": {
                    "n": 16387,
                    "fp32_vs_int8": {"joint_tier_agree_pct": 98.0},
                },
                "teacher_drift": {
                    "warm_heatwave_flood_fp_rate_pct": 0.0,
                },
            }

        ok, errs = aap.run_check(make_valid_metrics())
        self.assertTrue(ok)
        self.assertEqual(errs, [])

        bad_bram = make_valid_metrics()
        bad_bram["bram_matches_exporter"] = False
        ok, errs = aap.run_check(bad_bram)
        self.assertFalse(ok)
        self.assertTrue(any("nn_bram0_init.hex" in e for e in errs))

        bad_synth_n = make_valid_metrics()
        bad_synth_n["synthetic_val"]["n"] = 123
        ok, errs = aap.run_check(bad_synth_n)
        self.assertFalse(ok)
        self.assertTrue(any("n=7000" in e for e in errs))

        bad_fpga_agree = make_valid_metrics()
        bad_fpga_agree["synthetic_val"]["int8_vs_fpga"]["tier_agree_pct"] = 97.9
        ok, errs = aap.run_check(bad_fpga_agree)
        self.assertFalse(ok)
        self.assertTrue(any("98.0%" in e for e in errs))

        bad_fp32_agree = make_valid_metrics()
        bad_fp32_agree["synthetic_val"]["fp32_vs_int8"]["tier_agree_pct"] = 94.5
        ok, errs = aap.run_check(bad_fp32_agree)
        self.assertFalse(ok)
        self.assertTrue(any("95.0%" in e for e in errs))

        bad_mimic_n = make_valid_metrics()
        bad_mimic_n["mimic_normal"]["n"] = 100
        ok, errs = aap.run_check(bad_mimic_n)
        self.assertFalse(ok)
        self.assertTrue(any("16387" in e for e in errs))

        bad_mimic_fp32 = make_valid_metrics()
        bad_mimic_fp32["mimic_normal"]["fp32_vs_int8"]["joint_tier_agree_pct"] = 98.5
        ok, errs = aap.run_check(bad_mimic_fp32)
        self.assertFalse(ok)
        self.assertTrue(any("99.0%" in e for e in errs))

        bad_mimic_fpga = make_valid_metrics()
        bad_mimic_fpga["mimic_normal"]["int8_vs_fpga"]["tier_agree_pct"] = 97.0
        ok, errs = aap.run_check(bad_mimic_fpga)
        self.assertFalse(ok)
        self.assertTrue(any("98.0%" in e for e in errs))

        bad_warm_flood = make_valid_metrics()
        bad_warm_flood["teacher_drift"]["warm_heatwave_flood_fp_rate_pct"] = 2.5
        ok, errs = aap.run_check(bad_warm_flood)
        self.assertFalse(ok)
        self.assertTrue(any("Warm-weather flood FP" in e for e in errs))

        bad_heatwave_parity = make_valid_metrics()
        bad_heatwave_parity["mimic_heatwave"]["fp32_vs_int8"]["joint_tier_agree_pct"] = 90.0
        ok, errs = aap.run_check(bad_heatwave_parity)
        self.assertFalse(ok)
        self.assertTrue(any("MIMIC Heatwave" in e for e in errs))


if __name__ == "__main__":
    unittest.main()
