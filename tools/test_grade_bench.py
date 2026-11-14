#!/usr/bin/env python3
"""Unit tests for tools/grade_bench.py."""
from __future__ import annotations

import csv
import io
import sys
import tempfile
import unittest
from contextlib import redirect_stdout
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

from grade_bench import grade_hr, grade_pm_clean_air, grade_skin_states, main


def _write_csv(path: Path, headers: list[str], rows: list[list[object]]) -> None:
    with path.open("w", encoding="utf-8", newline="") as handle:
        writer = csv.writer(handle)
        writer.writerow(headers)
        writer.writerows(rows)


class TestGradeBench(unittest.TestCase):
    """Passing and failing synthetic CSV tests for all three bench graders."""

    def test_grade_pm_clean_air_pass(self) -> None:
        with tempfile.TemporaryDirectory() as tmpdir:
            csv_path = Path(tmpdir) / "pm_pass.csv"
            _write_csv(
                csv_path,
                ["t_s", "PM25", "REF"],
                [
                    [0.0, 420.0, ""],
                    [10.0, 415.0, "clean"],
                    [20.0, 180.0, ""],
                    [35.0, 32.4, ""],
                    [45.0, 14.0, ""],
                ],
            )
            passed, elapsed_s = grade_pm_clean_air(csv_path)
            self.assertTrue(passed)
            self.assertIsNotNone(elapsed_s)
            assert elapsed_s is not None
            self.assertAlmostEqual(elapsed_s, 25.0, places=3)

    def test_grade_pm_clean_air_fail_stuck_and_late(self) -> None:
        with tempfile.TemporaryDirectory() as tmpdir:
            stuck_csv = Path(tmpdir) / "pm_stuck.csv"
            _write_csv(
                stuck_csv,
                ["t_s", "PM25", "REF"],
                [
                    [0.0, 430.0, ""],
                    [5.0, 425.0, "clean"],
                    [30.0, 412.0, ""],
                    [65.0, 418.0, ""],
                    [120.0, 410.0, ""],
                ],
            )
            self.assertEqual(grade_pm_clean_air(stuck_csv), (False, None))

            # Drops below 35 only after > 60 s, plus ignores negative NODATA sentinel
            late_csv = Path(tmpdir) / "pm_late.csv"
            _write_csv(
                late_csv,
                ["t_s", "PM25", "REF"],
                [
                    [0.0, 420.0, "clean"],
                    [15.0, -1.0, ""],  # NODATA sentinel must not count as < 35
                    [61.0, 20.0, ""],
                ],
            )
            self.assertEqual(grade_pm_clean_air(late_csv), (False, None))

            buf = io.StringIO()
            with redirect_stdout(buf):
                self.assertEqual(main(["pm", "--csv", str(stuck_csv)]), 1)

    def test_grade_hr_pass_and_fail(self) -> None:
        with tempfile.TemporaryDirectory() as tmpdir:
            pass_csv = Path(tmpdir) / "hr_pass.csv"
            _write_csv(
                pass_csv,
                ["t_s", "HR", "REF"],
                [
                    [0.0, 0.0, ""],     # no finger / no ref -> skipped
                    [1.0, 72.0, "73"],
                    [2.0, 74.5, "74"],
                    [3.0, 75.0, ""],     # no ref -> skipped
                    [4.0, 70.0, "71"],
                ],
            )
            mae, count = grade_hr(pass_csv)
            self.assertEqual(count, 3)
            self.assertAlmostEqual(mae, (1.0 + 0.5 + 1.0) / 3.0, places=4)
            self.assertLessEqual(mae, 3.0)

            fail_csv = Path(tmpdir) / "hr_fail.csv"
            _write_csv(
                fail_csv,
                ["t_s", "HR", "REF"],
                [
                    [1.0, 62.0, "74"],
                    [2.0, 88.0, "75"],
                ],
            )
            mae_fail, count_fail = grade_hr(fail_csv)
            self.assertEqual(count_fail, 2)
            self.assertGreater(mae_fail, 3.0)

            buf = io.StringIO()
            with redirect_stdout(buf):
                self.assertEqual(main(["hr", "--csv", str(pass_csv)]), 0)
                self.assertEqual(main(["hr", "--csv", str(fail_csv)]), 1)

    def test_grade_skin_states_pass_and_fail(self) -> None:
        with tempfile.TemporaryDirectory() as tmpdir:
            pass_csv = Path(tmpdir) / "skin_pass.csv"
            _write_csv(
                pass_csv,
                ["t_s", "SKINSTATE", "rate_c_per_min"],
                [
                    [1.0, "UNKNOWN", "0.00"],
                    [15.0, "REWARMING", "2.00"],
                    [40.0, "STABLE", "0.08"],
                    [60.0, "COOLING", "-0.60"],
                ],
            )
            res_pass = grade_skin_states(pass_csv)
            self.assertTrue(res_pass["passed"])
            self.assertEqual(res_pass["violation_count"], 0)
            self.assertEqual(res_pass["violations"], [])
            self.assertEqual(
                res_pass["counts"],
                {"UNKNOWN": 1, "REWARMING": 1, "STABLE": 1, "COOLING": 1},
            )

            fail_csv = Path(tmpdir) / "skin_fail.csv"
            _write_csv(
                fail_csv,
                ["t_s", "state", "SKINRATE"],
                [
                    [13.0, "STABLE", "4.00"],
                    [14.0, "STABLE", "-0.75"],
                    [30.0, "STABLE", "0.10"],
                ],
            )
            res_fail = grade_skin_states(fail_csv)
            self.assertFalse(res_fail["passed"])
            self.assertEqual(res_fail["violation_count"], 2)
            violations = res_fail["violations"]
            assert isinstance(violations, list)
            self.assertEqual(len(violations), 2)
            self.assertEqual(res_fail["counts"], {"STABLE": 3})

            buf = io.StringIO()
            with redirect_stdout(buf):
                self.assertEqual(main(["skin", "--csv", str(pass_csv)]), 0)
                self.assertEqual(main(["skin", "--csv", str(fail_csv)]), 1)


if __name__ == "__main__":
    unittest.main()
