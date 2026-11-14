#!/usr/bin/env python3
"""Unit tests for tools/fit_spo2_calibration.py."""
from __future__ import annotations

import csv
import io
import sys
import tempfile
import unittest
from contextlib import redirect_stdout
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

from fit_spo2_calibration import fit, fit_from_csv, main


class TestFitSpo2Calibration(unittest.TestCase):
    """Test suite for guarded least-squares SpO2 calibration fitter."""

    def test_fit_recovers_generic_curve(self) -> None:
        pairs = [(r, 110.0 - 25.0 * r) for r in [0.4 + 0.02 * i for i in range(40)]]
        intercept, slope = fit(pairs, lag_s=0.0)
        self.assertLess(abs(intercept - 110.0), 0.5)
        self.assertLess(abs(slope - 25.0), 0.5)

    def test_fit_rejects_narrow_span(self) -> None:
        # 30 pairs all near 98% SpO2 (< 6 percentage point span)
        pairs = [(0.45 + 0.005 * i, 98.0 - 0.1 * (i % 5)) for i in range(30)]
        with self.assertRaises(ValueError):
            fit(pairs, lag_s=0.0)

    def test_fit_rejects_too_few_pairs(self) -> None:
        pairs = [(0.4 + 0.05 * i, 110.0 - 25.0 * (0.4 + 0.05 * i)) for i in range(19)]
        with self.assertRaises(ValueError):
            fit(pairs, lag_s=0.0)

        # Also rejected if lag shift leaves fewer than 20 aligned pairs
        pairs_24 = [(0.4 + 0.04 * i, 110.0 - 25.0 * (0.4 + 0.04 * i)) for i in range(24)]
        with self.assertRaises(ValueError):
            fit(pairs_24, lag_s=6.0)

    def test_fit_rejects_out_of_bounds_slope(self) -> None:
        # Too shallow (withdrawn 101.8 - 6.67*R style curve, span >= 6.0)
        shallow_pairs = [(0.4 + 0.03 * i, 101.8 - 6.67 * (0.4 + 0.03 * i)) for i in range(40)]
        with self.assertRaises(ValueError):
            fit(shallow_pairs, lag_s=0.0)

        # Too steep (slope 45 > 40)
        steep_pairs = [(0.4 + 0.015 * i, 120.0 - 45.0 * (0.4 + 0.015 * i)) for i in range(30)]
        with self.assertRaises(ValueError):
            fit(steep_pairs, lag_s=0.0)

    def test_fit_applies_lag_shift_on_pairs(self) -> None:
        # True curve: SpO2(t) = 112 - 28 * R(t), with reference delayed by 6 s
        r_vals = [0.4 + 0.02 * i for i in range(40)]
        ref_delayed = [112.0 - 28.0 * r_vals[max(0, i - 6)] for i in range(40)]
        pairs = list(zip(r_vals, ref_delayed))
        intercept, slope = fit(pairs, lag_s=6.0)
        self.assertLess(abs(intercept - 112.0), 0.01)
        self.assertLess(abs(slope - 28.0), 0.01)

    def test_fit_from_csv_and_cli_defines(self) -> None:
        with tempfile.TemporaryDirectory() as tmpdir:
            csv_path = Path(tmpdir) / "spo2_bench.csv"
            with csv_path.open("w", encoding="utf-8", newline="") as f:
                writer = csv.writer(f)
                writer.writerow(["t_s", "HR", "SPO2", "R", "REF"])
                # 50 rows @ 1 Hz; reference oximeter lags R by 6.0 s
                r_series = [0.45 + 0.02 * (i if i < 30 else 59 - i) for i in range(50)]
                for i in range(50):
                    r_lagged = r_series[max(0, i - 6)]
                    ref_val = f"{109.5 - 24.0 * r_lagged:.2f}" if i >= 6 and i % 2 == 0 else ""
                    writer.writerow([f"{float(i):.3f}", "74.0", "97.0", f"{r_series[i]:.3f}", ref_val])

            intercept, slope = fit_from_csv(csv_path, lag_s=6.0)
            self.assertLess(abs(intercept - 109.5), 0.1)
            self.assertLess(abs(slope - 24.0), 0.1)

            buf = io.StringIO()
            with redirect_stdout(buf):
                rc = main(["--csv", str(csv_path), "--lag", "6.0"])
            self.assertEqual(rc, 0)
            out = buf.getvalue()
            self.assertIn("#define SPO2_CAL_INTERCEPT", out)
            self.assertIn("#define SPO2_CAL_SLOPE", out)


if __name__ == "__main__":
    unittest.main()
