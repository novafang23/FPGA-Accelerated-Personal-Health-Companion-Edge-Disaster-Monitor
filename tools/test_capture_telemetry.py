#!/usr/bin/env python3
"""Unit tests for tools/capture_telemetry.py."""
from __future__ import annotations

import csv
import io
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parent))

from capture_telemetry import CaptureStats, capture, capture_from_lines, parse_line


class TestCaptureTelemetry(unittest.TestCase):
    """Test suite for serial telemetry parsing and CSV capture."""

    def test_parses_telemetry_line(self) -> None:
        d = parse_line("[TELEMETRY] HR=89.6,SPO2=98.2,RMSSD=47.0,PMCONF=OK")
        self.assertEqual(
            d,
            {"HR": "89.6", "SPO2": "98.2", "RMSSD": "47.0", "PMCONF": "OK"},
        )

    def test_parses_triage_line(self) -> None:
        d = parse_line("[TRIAGE] NEWS2=1,LEVEL=1,RISK=CRITICAL")
        self.assertIsNotNone(d)
        assert d is not None
        self.assertEqual(d["RISK"], "CRITICAL")
        self.assertEqual(d["NEWS2"], "1")
        self.assertEqual(d["LEVEL"], "1")

    def test_ignores_other_log_lines(self) -> None:
        self.assertIsNone(parse_line("I (1234) wifi: started"))
        self.assertIsNone(parse_line(""))
        self.assertIsNone(parse_line("W (500) TMP117: probe absent"))

    def test_rejected_lines_are_counted(self) -> None:
        with tempfile.TemporaryDirectory() as tmpdir:
            tmp_csv = Path(tmpdir) / "telemetry.csv"
            stats = capture_from_lines(
                [
                    "[TELEMETRY] HR=70.0",
                    "[TELEMETRY] HR=7\x00garbage",
                    "[TELEMETRY] HR=71.0",
                ],
                out_csv=tmp_csv,
            )
            self.assertIsInstance(stats, CaptureStats)
            self.assertEqual(stats.rows, 2)
            self.assertEqual(stats.rejected, 1)
            self.assertGreaterEqual(stats.duration_s, 0.0)

    def test_rejected_missing_equals_is_counted(self) -> None:
        with self.assertRaises(ValueError):
            parse_line("[TELEMETRY] HR=70.0,BROKEN_TOKEN")
        with self.assertRaises(ValueError):
            parse_line("[TRIAGE] ")

        with tempfile.TemporaryDirectory() as tmpdir:
            tmp_csv = Path(tmpdir) / "bad_tokens.csv"
            stats = capture_from_lines(
                [
                    "[TELEMETRY] HR=70.0",
                    "[TELEMETRY] NO_FINGER,TEMP=25.0",
                    "[TRIAGE] NEWS2=0,LEVEL=0,RISK=NORMAL",
                ],
                out_csv=tmp_csv,
            )
            self.assertEqual(stats.rows, 2)
            self.assertEqual(stats.rejected, 1)

    def test_csv_columns_order_and_union(self) -> None:
        with tempfile.TemporaryDirectory() as tmpdir:
            tmp_csv = Path(tmpdir) / "sub" / "union.csv"
            stats = capture_from_lines(
                [
                    "I (100) boot: ready",
                    "[TELEMETRY] HR=72.0,SPO2=98.0",
                    "[TRIAGE] NEWS2=0,RISK=NORMAL",
                    "[TELEMETRY] HR=73.0,PM25=14.2,SPO2=98.1",
                ],
                out_csv=tmp_csv,
            )
            self.assertEqual(stats.rows, 3)
            self.assertEqual(stats.rejected, 0)

            with tmp_csv.open("r", encoding="utf-8", newline="") as f:
                reader = csv.reader(f)
                rows = list(reader)

            self.assertEqual(
                rows[0],
                ["t_s", "HR", "SPO2", "NEWS2", "RISK", "PM25", "REF"],
            )
            self.assertEqual(len(rows), 4)
            # First row has HR and SPO2, blank for triage/PM25/REF
            self.assertEqual(rows[1][1], "72.0")
            self.assertEqual(rows[1][2], "98.0")
            self.assertEqual(rows[1][3], "")
            self.assertEqual(rows[1][6], "")
            # Second row has triage fields
            self.assertEqual(rows[2][3], "0")
            self.assertEqual(rows[2][4], "NORMAL")
            # Third row has PM25
            self.assertEqual(rows[3][5], "14.2")

    def test_capture_serial_ctrl_c_and_ref_prompt(self) -> None:
        raw_lines = [
            b"[TELEMETRY] HR=75.0,SPO2=98.0\r\n",
            b"[TELEMETRY] HR=76.0,SPO2=97.0\r\n",
            KeyboardInterrupt(),
        ]

        class FakeSerial:
            def __init__(self, port: str, baudrate: int, timeout: float = 0.2) -> None:
                self.port = port
                self.baudrate = baudrate
                self.timeout = timeout
                self._idx = 0

            def __enter__(self) -> "FakeSerial":
                return self

            def __exit__(self, exc_type: object, exc: object, tb: object) -> None:
                return None

            def readline(self) -> bytes:
                if self._idx >= len(raw_lines):
                    return b""
                item = raw_lines[self._idx]
                self._idx += 1
                if isinstance(item, BaseException):
                    raise item
                return item

        with tempfile.TemporaryDirectory() as tmpdir:
            tmp_csv = Path(tmpdir) / "serial_capture.csv"
            fake_stdin = io.StringIO("98\n")
            with (
                mock.patch("capture_telemetry.serial") as mock_serial,
                mock.patch("sys.stdin", fake_stdin),
            ):
                mock_serial.Serial.side_effect = FakeSerial
                stats = capture(
                    port="COM4",
                    seconds=10.0,
                    out_csv=tmp_csv,
                    ref_prompt=True,
                )

            mock_serial.Serial.assert_called_once()
            call_args = mock_serial.Serial.call_args
            self.assertEqual(call_args.args[0], "COM4")
            self.assertEqual(call_args.kwargs.get("baudrate", 115200), 115200)
            self.assertEqual(stats.rows, 2)
            self.assertEqual(stats.rejected, 0)

            with tmp_csv.open("r", encoding="utf-8", newline="") as f:
                dict_rows = list(csv.DictReader(f))
            self.assertEqual(len(dict_rows), 2)
            self.assertTrue(any(r["REF"] == "98" for r in dict_rows))


if __name__ == "__main__":
    unittest.main()
