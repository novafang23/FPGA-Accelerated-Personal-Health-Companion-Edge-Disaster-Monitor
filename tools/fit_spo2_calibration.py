#!/usr/bin/env python3
"""Guarded least-squares SpO2 calibration fitter for VALOR bench data.

Fits ``SpO2 = intercept - slope * R`` against reference fingertip oximeter
readings after shifting the reference series back by ``lag_s`` seconds to
compensate for oximeter averaging delay.
"""
from __future__ import annotations

import argparse
import bisect
import csv
import math
import sys
from pathlib import Path

MIN_PAIRS = 20
MIN_SPAN_PCT = 6.0
MIN_SLOPE = 15.0
MAX_SLOPE = 40.0
MAX_TIME_MATCH_TOL_S = 2.0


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


def fit(pairs: list[tuple[float, float]], lag_s: float = 6.0) -> tuple[float, float]:
    """Fit ``SpO2 = intercept - slope * R`` via ordinary least squares.

    Args:
        pairs: Sequence of ``(R, spo2_ref)`` pairs (sampled at 1 Hz when
            ``lag_s > 0``).
        lag_s: Seconds to shift ``spo2_ref`` backward relative to ``R``.

    Returns:
        Tuple ``(intercept, slope)``.

    Raises:
        ValueError: If ``lag_s < 0``, fewer than 20 aligned pairs remain,
            ``max(spo2) - min(spo2) < 6.0``, ``R`` has zero variance, or
            the fitted ``slope`` falls outside ``[15.0, 40.0]``.
    """
    if not math.isfinite(lag_s) or lag_s < 0.0:
        raise ValueError(f"lag_s must be finite and >= 0, got {lag_s!r}")

    if len(pairs) < MIN_PAIRS:
        raise ValueError(f"Need at least {MIN_PAIRS} pairs, got {len(pairs)}")

    clean_pairs: list[tuple[float, float]] = []
    for r_val, spo2_val in pairs:
        if not (math.isfinite(r_val) and math.isfinite(spo2_val)):
            raise ValueError("Pairs must contain finite floats")
        clean_pairs.append((float(r_val), float(spo2_val)))

    shift = int(round(lag_s)) if lag_s > 0.0 else 0
    if shift > 0:
        if shift >= len(clean_pairs):
            raise ValueError(
                f"lag shift {shift} exceeds number of pairs ({len(clean_pairs)})"
            )
        aligned = [
            (clean_pairs[i][0], clean_pairs[i + shift][1])
            for i in range(len(clean_pairs) - shift)
        ]
    else:
        aligned = clean_pairs

    if len(aligned) < MIN_PAIRS:
        raise ValueError(
            f"Need at least {MIN_PAIRS} aligned pairs after lag shift, got {len(aligned)}"
        )

    spo2_vals = [y for _, y in aligned]
    span = max(spo2_vals) - min(spo2_vals)
    if span < MIN_SPAN_PCT:
        raise ValueError(
            f"Reference SpO2 span {span:.2f}% is below minimum {MIN_SPAN_PCT:.1f}%"
        )

    n = len(aligned)
    mean_r = sum(r for r, _ in aligned) / n
    mean_y = sum(y for _, y in aligned) / n
    sxx = sum((r - mean_r) ** 2 for r, _ in aligned)
    if sxx <= 1e-12:
        raise ValueError("Zero variance in R values; cannot fit calibration slope")

    sxy = sum((r - mean_r) * (y - mean_y) for r, y in aligned)
    beta = sxy / sxx
    slope = -beta
    intercept = mean_y - beta * mean_r

    if slope < MIN_SLOPE or slope > MAX_SLOPE:
        raise ValueError(
            f"Fitted slope {slope:.3f} is outside allowed range [{MIN_SLOPE}, {MAX_SLOPE}]"
        )

    return (float(intercept), float(slope))


def _nearest_r_at(
    r_times: list[float],
    r_values: list[float],
    target_t: float,
) -> float | None:
    """Return R at the closest timestamp within ``MAX_TIME_MATCH_TOL_S``."""
    if not r_times:
        return None
    idx = bisect.bisect_left(r_times, target_t)
    candidates: list[tuple[float, float]] = []
    if idx < len(r_times):
        candidates.append((abs(r_times[idx] - target_t), r_values[idx]))
    if idx > 0:
        candidates.append((abs(r_times[idx - 1] - target_t), r_values[idx - 1]))
    best_dt, best_r = min(candidates, key=lambda item: item[0])
    if best_dt <= MAX_TIME_MATCH_TOL_S:
        return best_r
    return None


def fit_from_csv(csv_path: Path, lag_s: float = 6.0) -> tuple[float, float]:
    """Load ``R`` and ``REF`` columns from a captured CSV and run ``fit()``.

    When ``t_s`` is present, ``REF`` rows are aligned to the nearest ``R`` row
    at ``t_s - lag_s`` (within 2.0 s tolerance), supporting both dense and
    sparse ``--ref`` captures. Otherwise row-wise shifting is delegated to
    ``fit()``.
    """
    if not math.isfinite(lag_s) or lag_s < 0.0:
        raise ValueError(f"lag_s must be finite and >= 0, got {lag_s!r}")

    path = Path(csv_path)
    with path.open("r", encoding="utf-8", newline="") as handle:
        reader = csv.DictReader(handle)
        if not reader.fieldnames:
            raise ValueError(f"Empty CSV or missing header: {path}")
        fields = set(reader.fieldnames)
        if "R" not in fields or "REF" not in fields:
            raise ValueError(f"CSV must contain 'R' and 'REF' columns: {path}")
        has_time = "t_s" in fields
        rows = list(reader)

    if not has_time:
        pairs: list[tuple[float, float]] = []
        for row in rows:
            r_val = _try_parse_float(row.get("R"))
            ref_val = _try_parse_float(row.get("REF"))
            if r_val is not None and r_val > 0.0 and ref_val is not None:
                pairs.append((r_val, ref_val))
        return fit(pairs, lag_s=lag_s)

    r_samples: list[tuple[float, float]] = []
    ref_samples: list[tuple[float, float]] = []
    for row in rows:
        t_val = _try_parse_float(row.get("t_s"))
        if t_val is None:
            continue
        r_val = _try_parse_float(row.get("R"))
        if r_val is not None and r_val > 0.0:
            r_samples.append((t_val, r_val))
        ref_val = _try_parse_float(row.get("REF"))
        if ref_val is not None and 0.0 < ref_val <= 100.0:
            ref_samples.append((t_val, ref_val))

    r_samples.sort(key=lambda item: item[0])
    r_times = [t for t, _ in r_samples]
    r_values = [r for _, r in r_samples]

    aligned_pairs: list[tuple[float, float]] = []
    for t_ref, ref_val in ref_samples:
        matched_r = _nearest_r_at(r_times, r_values, t_ref - lag_s)
        if matched_r is not None:
            aligned_pairs.append((matched_r, ref_val))

    return fit(aligned_pairs, lag_s=0.0)


def _build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        description="Fit SpO2 calibration curve (SpO2 = intercept - slope * R) from CSV."
    )
    parser.add_argument("--csv", type=Path, required=True, help="Captured telemetry CSV path")
    parser.add_argument(
        "--lag",
        type=float,
        default=6.0,
        help="Reference oximeter lag in seconds to shift back (default: 6.0)",
    )
    return parser


def main(argv: list[str] | None = None) -> int:
    """CLI entry point that prints C calibration macros."""
    args = _build_parser().parse_args(argv)
    try:
        intercept, slope = fit_from_csv(args.csv, lag_s=args.lag)
    except (OSError, ValueError) as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 1

    print(f"#define SPO2_CAL_INTERCEPT {intercept:.2f}f")
    print(f"#define SPO2_CAL_SLOPE {slope:.2f}f")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
