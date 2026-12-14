import subprocess
import sys
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(REPO / "firmware" / "core"))
import export_fpga_nn_weights as exp


class TestExportFpgaNnWeights(unittest.TestCase):
    def test_risk_cls_uses_canonical_firmware_thresholds(self):
        # Must match firmware/core/disaster_risk_engine.c:787-790 (0.25 / 0.50 / 0.70)
        self.assertEqual(exp.risk_cls(0.24), 0)
        self.assertEqual(exp.risk_cls(0.25), 1)
        self.assertEqual(exp.risk_cls(0.45), 1)  # regression guard: was wrongly 2
        self.assertEqual(exp.risk_cls(0.499), 1)
        self.assertEqual(exp.risk_cls(0.50), 2)
        self.assertEqual(exp.risk_cls(0.699), 2)
        self.assertEqual(exp.risk_cls(0.70), 3)

    def test_export_check_passes_cleanly(self):
        res = subprocess.run(
            [sys.executable, str(REPO / "firmware" / "core" / "export_fpga_nn_weights.py"), "--check"],
            capture_output=True, text=True, check=False,
        )
        self.assertEqual(res.returncode, 0, msg=res.stdout + res.stderr)


if __name__ == "__main__":
    unittest.main()
