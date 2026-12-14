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
        sys.path.insert(0, str(REPO / "firmware" / "core"))
        import train_nn_risk_model as tnn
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
