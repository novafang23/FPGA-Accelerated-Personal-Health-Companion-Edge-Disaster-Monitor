#!/usr/bin/env python3
"""Automated bench-validation CSV graders for VALOR.

Grades captured telemetry CSVs produced by ``tools/capture_telemetry.py`` for:
  1. PM2.5 clean-air recovery (``PM25 < 35.0`` within 60 s of ``REF=clean``)
  2. Heart-rate accuracy against reference chest strap (MAE in BPM)
  3. Skin thermal state-machine consistency (no ``STABLE`` with ``|rate| > 0.5``)
"""
from __future__ import annotations

import argparse
import csv
import math
import sys
from pathlib import Path

PM_CLEAN_THRESHOLD_UG_M3 = 35.0
PM_CLEAN_WINDOW_S = 60.0
DEFAULT_HR_MAX_MAE_BPM = 3.0
SKIN_STABLE_MAX_ABS_RATE_C_MIN = 0.5

_STATE_COLUMNS = (
    "SKINSTATE",
    "skinstate",
    "skintherm",
    "state",
    "STATE",
    "thermal_state",
)
_RATE_COLUMNS = (
    "rate_c_per_min",
    "SKINRATE",
    "skinrate",
    "rate",
    "RATE",
)


def _try_parse_float(raw: str | None) -> float | None:
    if raw is None:
        return None
    text = raw.strip()
    if not text:
        return None
    try:
        val = float(text)
    except ValueError:
        return None
    return val if math.isfinite(val) else None


def _read_csv_rows(csv_path: Path) -> tuple[list[str], list[dict[str, str]]]:
    path = Path(csv_path)
    with path.open("r", encoding="utf-8", newline="") as handle:
        reader = csv.DictReader(handle)
        if not reader.fieldnames:
            raise ValueError(f"Empty CSV or missing header: {path}")
        return list(reader.fieldnames), list(reader)


def grade_pm_clean_air(csv_path: Path) -> tuple[bool, float | None]:
    """Grade PMS5003 clean-air recovery against a ``REF=clean`` marker.

    Passes if any valid ``PM25`` reading (``0.0 <= PM25 < 35.0``) occurs
    within ``60.0 s`` after the first ``REF=clean`` row.

    Returns:
        ``(passed, elapsed_s_to_below_35)`` where ``elapsed_s_to_below_35`` is
        ``None`` when the check fails.
    """
    fieldnames, rows = _read_csv_rows(csv_path)
    field_set = set(fieldnames)
    for req in ("t_s", "PM25", "REF"):
        if req not in field_set:
            raise ValueError(f"CSV missing required column {req!r}: {csv_path}")

    t_clean: float | None = None
    for row in rows:
        t_val = _try_parse_float(row.get("t_s"))
        if t_val is None:
            continue
        if t_clean is None:
            ref_norm = (row.get("REF") or "").strip().lower()
            if ref_norm in ("clean", "ref=clean"):
                t_clean = t_val
            else:
                continue

        dt = t_val - t_clean
        if 0.0 <= dt <= PM_CLEAN_WINDOW_S:
            pm25 = _try_parse_float(row.get("PM25"))
            if pm25 is not None and 0.0 <= pm25 < PM_CLEAN_THRESHOLD_UG_M3:
                return (True, round(dt, 3))

    return (False, None)


def grade_hr(csv_path: Path) -> tuple[float, int]:
    """Compute HR mean absolute error (BPM) across rows with numeric ``HR`` and ``REF``.

    Skips rows where ``HR`` or ``REF`` is missing, non-numeric, or ``<= 0``.

    Returns:
        ``(mae_bpm, count)``.
    """
    fieldnames, rows = _read_csv_rows(csv_path)
    field_set = set(fieldnames)
    for req in ("HR", "REF"):
        if req not in field_set:
            raise ValueError(f"CSV missing required column {req!r}: {csv_path}")

    errors: list[float] = []
    for row in rows:
        hr_val = _try_parse_float(row.get("HR"))
        ref_val = _try_parse_float(row.get("REF"))
        if hr_val is None or ref_val is None:
            continue
        if hr_val <= 0.0 or ref_val <= 0.0:
            continue
        errors.append(abs(hr_val - ref_val))

    if not errors:
        raise ValueError(f"No valid paired HR and REF rows found in {csv_path}")

    return (sum(errors) / len(errors), len(errors))


def _first_present_column(fieldnames: list[str], candidates: tuple[str, ...]) -> str | None:
    field_set = set(fieldnames)
    for name in candidates:
        if name in field_set:
            return name
    return None


def grade_skin_states(csv_path: Path) -> dict[str, object]:
    """Count skin thermal states and flag ``STABLE`` rows with ``|rate| > 0.5 C/min``.

    Supports ``SKINSTATE`` / ``skintherm`` / ``state`` for state names and
    ``rate_c_per_min`` / ``SKINRATE`` / ``skinrate`` / ``rate`` for slope.
    """
    fieldnames, rows = _read_csv_rows(csv_path)
    state_col = _first_present_column(fieldnames, _STATE_COLUMNS)
    if state_col is None:
        raise ValueError(
            f"CSV missing skin thermal state column (expected one of {_STATE_COLUMNS}): {csv_path}"
        )
    rate_col = _first_present_column(fieldnames, _RATE_COLUMNS)
    if rate_col is None:
        raise ValueError(
            f"CSV missing skin thermal rate column (expected one of {_RATE_COLUMNS}): {csv_path}"
        )

    counts: dict[str, int] = {}
    violations: list[dict[str, object]] = []
    total_rows = 0

    for idx, row in enumerate(rows, start=1):
        state_raw = (row.get(state_col) or "").strip().upper()
        if not state_raw:
            continue
        total_rows += 1
        counts[state_raw] = counts.get(state_raw, 0) + 1

        rate_val = _try_parse_float(row.get(rate_col))
        if (
            state_raw == "STABLE"
            and rate_val is not None
            and abs(rate_val) > SKIN_STABLE_MAX_ABS_RATE_C_MIN
        ):
            violations.append(
                {
                    "row": idx,
                    "t_s": row.get("t_s", ""),
                    "state": state_raw,
                    "rate_c_per_min": rate_val,
                }
            )

    if total_rows == 0:
        raise ValueError(f"No skin thermal state rows found in {csv_path}")

    return {
        "passed": len(violations) == 0,
        "counts": counts,
        "violations": violations,
        "violation_count": len(violations),
    }


def _build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(description="Grade VALOR bench validation CSVs.")
    subparsers = parser.add_subparsers(dest="mode", required=True)

    pm_p = subparsers.add_parser("pm", help="Grade PM2.5 clean-air recovery")
    pm_p.add_argument("--csv", type=Path, required=True, help="Captured CSV path")

    hr_p = subparsers.add_parser("hr", help="Grade HR MAE against REF column")
    hr_p.add_argument("--csv", type=Path, required=True, help="Captured CSV path")
    hr_p.add_argument(
        "--max-mae",
        type=float,
        default=DEFAULT_HR_MAX_MAE_BPM,
        help=f"Pass threshold for MAE in BPM (default: {DEFAULT_HR_MAX_MAE_BPM})",
    )

    skin_p = subparsers.add_parser("skin", help="Grade skin thermal state consistency")
    skin_p.add_argument("--csv", type=Path, required=True, help="Captured CSV path")

    return parser


def main(argv: list[str] | None = None) -> int:
    """CLI entry point returning 0 on pass and 1 on fail."""
    args = _build_parser().parse_args(argv)
    try:
        if args.mode == "pm":
            passed, elapsed = grade_pm_clean_air(args.csv)
            if passed:
                print(f"PASS pm_clean_air: PM25 < 35 ug/m3 reached in {elapsed:.2f} s")
                return 0
            print("FAIL pm_clean_air: PM25 did not drop below 35 ug/m3 within 60.0 s")
            return 1

        if args.mode == "hr":
            mae, count = grade_hr(args.csv)
            passed = mae <= args.max_mae
            status = "PASS" if passed else "FAIL"
            print(f"{status} hr: MAE={mae:.2f} bpm over {count} paired samples (limit <= {args.max_mae:.2f})")
            return 0 if passed else 1

        if args.mode == "skin":
            res = grade_skin_states(args.csv)
            passed = bool(res["passed"])
            status = "PASS" if passed else "FAIL"
            print(
                f"{status} skin_states: counts={res['counts']} "
                f"violations={res['violation_count']}"
            )
            return 0 if passed else 1
    except (OSError, ValueError) as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 1

    return 1


if __name__ == "__main__":
    raise SystemExit(main())
