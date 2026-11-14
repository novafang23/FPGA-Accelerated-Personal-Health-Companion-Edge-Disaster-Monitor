#!/usr/bin/env python3
"""Serial telemetry capture tool for VALOR bench validation.

Parses ``[TELEMETRY]`` and ``[TRIAGE]`` lines from the ShrikeFi firmware
serial console (115200 baud) and writes structured CSV files with elapsed
timestamps and optional operator-entered ``REF`` markers.
"""
from __future__ import annotations

import argparse
import csv
import queue
import sys
import threading
import time
from dataclasses import dataclass
from pathlib import Path
from typing import Iterable

try:
    import serial
except ImportError:  # pragma: no cover - optional for pure line-parsing/CI
    serial = None  # type: ignore[assignment]

_TAGS = ("[TELEMETRY]", "[TRIAGE]")
DEFAULT_BAUD = 115200


@dataclass
class CaptureStats:
    """Summary statistics from a telemetry capture run."""

    rows: int
    rejected: int
    duration_s: float


def parse_line(line: str) -> dict[str, str] | None:
    """Parse a ``[TELEMETRY]`` or ``[TRIAGE]`` ``K=V,...`` line.

    Returns:
        Dictionary of key/value pairs for recognized telemetry/triage lines,
        or ``None`` for any other log line.

    Raises:
        ValueError: If a recognized ``[TELEMETRY]`` or ``[TRIAGE]`` line
            contains non-printable control characters, replacement bytes, an
            empty payload, or a token missing ``=``.
    """
    cleaned = line.rstrip("\r\n").strip()
    matched_tag: str | None = None
    for tag in _TAGS:
        if cleaned.startswith(tag):
            matched_tag = tag
            break
    if matched_tag is None:
        return None

    if "\ufffd" in cleaned or any(not ch.isprintable() for ch in cleaned):
        raise ValueError("Line contains non-printable control characters or decode errors")

    payload = cleaned[len(matched_tag) :].strip()
    if not payload:
        raise ValueError(f"Empty payload after {matched_tag}")

    parsed: dict[str, str] = {}
    for raw_token in payload.split(","):
        token = raw_token.strip()
        if "=" not in token:
            raise ValueError(f"Malformed token without '=': {token!r}")
        key, value = token.split("=", 1)
        key = key.strip()
        value = value.strip()
        if not key:
            raise ValueError(f"Empty key in token: {token!r}")
        parsed[key] = value

    return parsed


def _write_csv(
    out_csv: Path,
    keys: list[str],
    records: list[tuple[float, dict[str, str], str]],
) -> None:
    """Write captured records to ``out_csv`` with ``t_s``, keys, and ``REF``."""
    out_path = Path(out_csv)
    out_path.parent.mkdir(parents=True, exist_ok=True)
    header = ["t_s", *keys, "REF"]
    with out_path.open("w", encoding="utf-8", newline="") as handle:
        writer = csv.writer(handle)
        writer.writerow(header)
        for t_s, fields, ref_value in records:
            row = [f"{t_s:.3f}", *(fields.get(k, "") for k in keys), ref_value]
            writer.writerow(row)


def _capture_events(
    events: Iterable[tuple[float, str, str]],
    out_csv: Path,
    t0: float | None = None,
) -> CaptureStats:
    """Shared stream processor for both ``capture_from_lines`` and ``capture``."""
    start = time.monotonic() if t0 is None else t0
    keys: list[str] = []
    seen_keys: set[str] = set()
    records: list[tuple[float, dict[str, str], str]] = []
    rejected = 0

    for elapsed_s, line, external_ref in events:
        try:
            parsed = parse_line(line)
        except ValueError:
            rejected += 1
            continue

        if parsed is None:
            continue

        inline_ref = parsed.pop("REF", "")
        ref_value = external_ref if external_ref else inline_ref

        for key in parsed:
            if key != "t_s" and key not in seen_keys:
                seen_keys.add(key)
                keys.append(key)

        records.append((max(0.0, elapsed_s), parsed, ref_value))

    duration_s = max(0.0, time.monotonic() - start)
    _write_csv(out_csv, keys, records)
    return CaptureStats(rows=len(records), rejected=rejected, duration_s=duration_s)


def capture_from_lines(lines: Iterable[str], out_csv: Path) -> CaptureStats:
    """Parse an iterable of raw log lines and write them to ``out_csv``.

    CSV columns are ``t_s``, the union of telemetry/triage keys in first-seen
    order, and ``REF``. Lines starting with ``[TELEMETRY]`` or ``[TRIAGE]``
    that fail validation are counted in ``CaptureStats.rejected``.
    """
    t0 = time.monotonic()
    events = ((time.monotonic() - t0, line, "") for line in lines)
    return _capture_events(events, out_csv=out_csv, t0=t0)


def _stdin_ref_reader(
    ref_queue: queue.Queue[str],
    stop_event: threading.Event,
) -> None:
    """Read operator reference entries from stdin until EOF or ``stop_event``."""
    while not stop_event.is_set():
        try:
            raw = sys.stdin.readline()
        except (OSError, ValueError):
            break
        if raw == "":
            break
        val = raw.strip()
        if val == "":
            sys.stdout.write("REF=<value>: ")
            sys.stdout.flush()
            try:
                raw_follow = sys.stdin.readline()
            except (OSError, ValueError):
                break
            if raw_follow == "":
                break
            val = raw_follow.strip()
        if val.upper().startswith("REF="):
            val = val[4:].strip()
        if val:
            ref_queue.put(val)
            print(f"[REF] Queued REF={val}", flush=True)


def capture(
    port: str,
    seconds: float,
    out_csv: Path,
    ref_prompt: bool = False,
) -> CaptureStats:
    """Capture telemetry from a serial port at 115200 baud into ``out_csv``.

    Ctrl-C terminates capture cleanly, still writing captured rows to disk.
    When ``ref_prompt`` is True, pressing Enter or typing a value queues a
    ``REF=<value>`` entry attached to the next valid telemetry row.
    """
    if serial is None:
        raise RuntimeError("pyserial is required for serial capture (pip install pyserial)")
    if seconds <= 0:
        raise ValueError("seconds must be positive")

    ref_queue: queue.Queue[str] = queue.Queue()
    stop_event = threading.Event()
    if ref_prompt:
        print(
            "[REF] Type a reference value and press Enter (or press Enter to prompt)...",
            flush=True,
        )
        reader_thread = threading.Thread(
            target=_stdin_ref_reader,
            args=(ref_queue, stop_event),
            daemon=True,
        )
        reader_thread.start()
        time.sleep(0.01)

    t0 = time.monotonic()

    def _serial_events() -> Iterable[tuple[float, str, str]]:
        pending_ref = ""
        try:
            with serial.Serial(port, baudrate=DEFAULT_BAUD, timeout=0.2) as ser:
                while (time.monotonic() - t0) < seconds:
                    try:
                        raw_bytes = ser.readline()
                    except KeyboardInterrupt:
                        break
                    if not raw_bytes:
                        continue
                    line = raw_bytes.decode("utf-8", errors="replace")
                    if not pending_ref and not ref_queue.empty():
                        try:
                            pending_ref = ref_queue.get_nowait()
                        except queue.Empty:
                            pending_ref = ""
                    # Peek whether line is a valid [TELEMETRY] row before consuming pending_ref
                    try:
                        parsed = parse_line(line)
                    except ValueError:
                        yield (time.monotonic() - t0, line, "")
                        continue
                    if parsed is None:
                        continue
                    ref_to_attach = ""
                    if pending_ref and line.lstrip().startswith("[TELEMETRY]"):
                        ref_to_attach = pending_ref
                        pending_ref = ""
                    yield (time.monotonic() - t0, line, ref_to_attach)
        except KeyboardInterrupt:
            pass
        finally:
            stop_event.set()

    return _capture_events(_serial_events(), out_csv=out_csv, t0=t0)


def _build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        description="Capture VALOR [TELEMETRY]/[TRIAGE] serial output to CSV."
    )
    parser.add_argument("--port", required=True, help="Serial port (e.g. COM4 or /dev/ttyACM0)")
    parser.add_argument(
        "--seconds",
        type=float,
        default=60.0,
        help="Capture duration in seconds (default: 60)",
    )
    parser.add_argument("--out", type=Path, required=True, help="Output CSV path")
    parser.add_argument(
        "--ref",
        action="store_true",
        help="Enable interactive Enter prompt to insert REF=<value> markers",
    )
    return parser


def main(argv: list[str] | None = None) -> int:
    """CLI entry point for serial telemetry capture."""
    args = _build_parser().parse_args(argv)
    try:
        stats = capture(
            port=args.port,
            seconds=args.seconds,
            out_csv=args.out,
            ref_prompt=args.ref,
        )
    except (OSError, RuntimeError, ValueError) as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 1

    print(
        f"Captured {stats.rows} rows ({stats.rejected} rejected) "
        f"in {stats.duration_s:.2f}s -> {args.out}"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
