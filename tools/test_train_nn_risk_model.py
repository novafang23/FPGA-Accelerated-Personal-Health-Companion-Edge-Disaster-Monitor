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
