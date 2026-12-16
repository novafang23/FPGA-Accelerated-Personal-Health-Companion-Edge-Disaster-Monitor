import importlib.util
import sys
import tempfile
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
HAS_NUMPY = importlib.util.find_spec("numpy") is not None


@unittest.skipUnless(HAS_NUMPY, "numpy required to import train_nn_risk_model (runs in nn-train CI job)")
class TestTrainNnRiskModel(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        for p in (str(REPO / "firmware" / "core"), str(REPO / "tools")):
            if p not in sys.path:
                sys.path.insert(0, p)
        import audit_ai_pipeline as aap
        import export_fpga_nn_weights as exp
        import train_nn_risk_model as tnn
        cls.aap = aap
        cls.exp = exp
        cls.tnn = tnn

    def test_emit_int8_header_preserves_fpga_bridge_api(self):
        with tempfile.TemporaryDirectory() as tmp:
            out = Path(tmp) / "nn_risk_model_int8.h"
            self.tnn.emit_int8_header(str(out))
            generated = out.read_text(encoding="utf-8")
            self.assertIn("bool nn_quantize_inputs_u8(", generated)
            self.assertIn("void nn_dequantize_outputs_u8(", generated)
            self.assertIn("void nn_predict_int8(", generated)
            shipped = (REPO / "firmware" / "core" / "nn_risk_model_int8.h").read_text(encoding="utf-8")
            self.assertEqual(generated.replace("\r\n", "\n"), shipped.replace("\r\n", "\n"))

    def test_scenarios_cover_all_three_hazard_axes(self):
        self.assertGreaterEqual(len(self.tnn.SCENARIOS), 4)
        flood_scores = [self.tnn.teacher_scores(*s[1:])[2] for s in self.tnn.SCENARIOS]
        self.assertGreaterEqual(max(flood_scores), 0.70, "SCENARIOS must include a CRITICAL flood/cold-shock case")

    def test_all_scenarios_pass_shipped_int8_within_tolerance(self):
        int8_model = self.exp.parse_model(self.aap.INT8_INC_PATH)
        for label, hr, rmssd, spo2, temp, hum, pm25 in self.tnn.SCENARIOS:
            teacher = self.tnn.teacher_scores(hr, rmssd, spo2, temp, hum, pm25)
            x_norm = [
                float(self.tnn.normalize(v, *self.tnn.RANGES[k]))
                for v, k in (
                    (hr, "hr"),
                    (rmssd, "rmssd"),
                    (spo2, "spo2"),
                    (temp, "temp"),
                    (hum, "hum"),
                    (pm25, "pm25"),
                )
            ]
            deployed = self.aap.forward_mcu_int8(int8_model, x_norm)
            for idx, axis in enumerate(("heat", "pollution", "flood")):
                diff = abs(deployed[idx] - float(teacher[idx]))
                self.assertLessEqual(
                    diff,
                    self.tnn.SCENARIO_TOL,
                    f"{label} [{axis}]: shipped INT8={deployed[idx]:.4f} vs teacher={teacher[idx]:.4f} (diff={diff:.4f})",
                )

    def test_v21_teachers_enforce_guards_and_alignment(self):
        # Heat < 27 C guard and clamped NWS Rothfusz HI at 50 C / 65% RH
        self.assertEqual(float(self.tnn.ctsi_score(150.0, 5.0, 26.5, 80.0)), 0.0)
        self.assertAlmostEqual(float(self.tnn.ctsi_score(140.0, 8.0, 50.0, 65.0)), 100.0, places=5)
        # Pollution <= 35 guard and EPA AQI Hazardous floor (>= 75.0 CRITICAL)
        self.assertEqual(float(self.tnn.prsi_score(140.0, 85.0, 35.0, 8.0)), 0.0)
        self.assertAlmostEqual(float(self.tnn.prsi_score(72.0, 98.0, 250.0, 45.0)), 75.0, places=5)
        # Flood >= 20 C warm guard and wet-cold humidity weighting
        self.assertEqual(float(self.tnn.flood_score(155.0, 48.0, 6.0, 80.0)), 0.0)
        self.assertAlmostEqual(float(self.tnn.flood_score(42.0, 4.0, 6.0, 95.0)), 91.0, places=5)

    def test_build_datasets_loads_bidmc_and_mimic_with_disjoint_subjects(self):
        _, _, _, _, _, _, X_rt, Y_rt, meta = self.tnn.build_datasets(seed=42)
        self.assertEqual(sum(meta["bidmc_subjects"]), 53)
        self.assertEqual(sum(meta["mimic_subjects"]), 98)
        self.assertGreater(meta["real_train_rows"], 0)
        self.assertEqual(len(X_rt), len(Y_rt))
        self.assertEqual(len(X_rt), 4000)
