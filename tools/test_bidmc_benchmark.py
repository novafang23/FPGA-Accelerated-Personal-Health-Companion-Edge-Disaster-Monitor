#!/usr/bin/env python3
"""Stdlib-only validation tests for the PhysioNet BIDMC RTL+C benchmark artifacts."""
from __future__ import annotations

import csv
import json
import math
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
BIDMC_CSV = REPO / "data" / "bidmc" / "bidmc_ppg_features.csv"
BIDMC_JSON = REPO / "data" / "bidmc" / "bidmc_benchmark_summary.json"


class TestBidmcBenchmarkArtifacts(unittest.TestCase):
    def test_bidmc_summary_json_schema_and_bounds(self) -> None:
        self.assertTrue(BIDMC_JSON.exists(), f"Missing {BIDMC_JSON}")
        data = json.loads(BIDMC_JSON.read_text(encoding="utf-8"))
        self.assertEqual(data["subjects_evaluated"], 53)
        self.assertGreaterEqual(data["subjects_with_hr"], 50)
        self.assertGreaterEqual(data["total_feature_windows"], 3000)

        hr = data["cohort_hr"]
        self.assertIsNotNone(hr["subject_mean_mae_bpm"])
        self.assertIsNotNone(hr["subject_median_mae_bpm"])
        self.assertLess(hr["subject_median_mae_bpm"], 5.0)
        self.assertGreater(hr["pearson_r"], 0.85)
        self.assertEqual(len(hr["ci95_mae_bpm"]), 2)
        self.assertLessEqual(hr["ci95_mae_bpm"][0], hr["subject_mean_mae_bpm"])
        self.assertGreaterEqual(hr["ci95_mae_bpm"][1], hr["subject_mean_mae_bpm"])

        self.assertEqual(len(data["per_subject"]), 53)

    def test_bidmc_feature_csv_integrity(self) -> None:
        self.assertTrue(BIDMC_CSV.exists(), f"Missing {BIDMC_CSV}")
        required = {
            "subject_id", "time_s", "rtl_hr", "rtl_rmssd",
            "ref_spo2", "sqi", "ref_hr", "ecg_rmssd", "ref_rr", "est_rr",
        }
        subjects = set()
        row_count = 0
        with BIDMC_CSV.open("r", encoding="utf-8", newline="") as fh:
            reader = csv.DictReader(fh)
            self.assertIsNotNone(reader.fieldnames)
            self.assertTrue(required.issubset(set(reader.fieldnames or [])))
            for row in reader:
                row_count += 1
                sid = int(row["subject_id"])
                self.assertGreaterEqual(sid, 1)
                self.assertLessEqual(sid, 53)
                subjects.add(sid)

                hr = float(row["rtl_hr"])
                rmssd = float(row["rtl_rmssd"])
                spo2 = float(row["ref_spo2"])
                sqi = float(row["sqi"])
                for v in (hr, rmssd, spo2, sqi):
                    self.assertTrue(math.isfinite(v))
                self.assertGreaterEqual(hr, 35.0)
                self.assertLessEqual(hr, 220.0)
                self.assertGreater(rmssd, 0.0)
                self.assertLessEqual(rmssd, 500.0)
                self.assertGreaterEqual(spo2, 70.0)
                self.assertLessEqual(spo2, 100.0)
                self.assertGreaterEqual(sqi, 0.0)
                self.assertLessEqual(sqi, 1.0)

        self.assertGreaterEqual(len(subjects), 50)
        self.assertGreaterEqual(row_count, 3000)


if __name__ == "__main__":
    unittest.main()
