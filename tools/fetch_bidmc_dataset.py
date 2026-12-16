#!/usr/bin/env python3
"""Download the PhysioNet BIDMC PPG and Respiration Dataset (v1.0.0, 53 subjects)
in compact WFDB binary format (.hea + .dat, ~600 KB/subject, 4.5x smaller than CSV)
plus 1 Hz reference Numerics.csv.

Citation:
  Pimentel MAF, Johnson AEW, Charlton PH, Birrenkott D, Watkinson PJ,
  Tarassenko L, Clifton DA. "Toward a Robust Estimation of Respiratory Rate From
  Pulse Oximeters." IEEE Trans Biomed Eng. 2017;64(8):1914-1923.
  PhysioNet: https://physionet.org/content/bidmc/1.0.0/ (ODC-BY 1.0)

Usage:
    python tools/fetch_bidmc_dataset.py              # all 53 subjects (~32 MiB)
    python tools/fetch_bidmc_dataset.py --limit 20   # first 20 subjects
"""

from __future__ import annotations

import argparse
import concurrent.futures
import sys
import time
import urllib.request
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
DEFAULT_OUT = REPO / "data" / "external" / "bidmc"
BASE_WFDB = "https://physionet.org/files/bidmc/1.0.0"
BASE_CSV = "https://physionet.org/files/bidmc/1.0.0/bidmc_csv"
ALL_IDS = [f"{i:02d}" for i in range(1, 54)]


def download_one(url: str, dst: Path, timeout: int = 120, retries: int = 3) -> tuple[str, int, bool]:
    if dst.exists() and dst.stat().st_size > 0:
        return dst.name, dst.stat().st_size, True
    dst.parent.mkdir(parents=True, exist_ok=True)
    tmp = dst.with_suffix(dst.suffix + ".part")
    last_err: Exception | None = None
    for attempt in range(retries):
        try:
            req = urllib.request.Request(url, headers={"User-Agent": "VALOR-BIDMC-Benchmark/1.0"})
            with urllib.request.urlopen(req, timeout=timeout) as resp:
                expected = resp.headers.get("Content-Length")
                chunks: list[bytes] = []
                while True:
                    buf = resp.read(32768)
                    if not buf:
                        break
                    chunks.append(buf)
                data = b"".join(chunks)
            if expected and len(data) != int(expected):
                raise IOError(f"truncated download: got {len(data)} != expected {expected}")
            tmp.write_bytes(data)
            tmp.replace(dst)
            return dst.name, len(data), False
        except Exception as exc:
            last_err = exc
            if tmp.exists():
                tmp.unlink(missing_ok=True)
            time.sleep(1.5 * (attempt + 1))
    raise RuntimeError(f"failed after {retries} attempts: {last_err}")


def fetch_bidmc(out_dir: Path, subject_ids: list[str], workers: int = 10) -> tuple[int, int]:
    jobs: list[tuple[str, Path]] = []
    for sid in subject_ids:
        jobs.append((f"{BASE_WFDB}/bidmc{sid}.hea", out_dir / f"bidmc{sid}.hea"))
        jobs.append((f"{BASE_WFDB}/bidmc{sid}.dat", out_dir / f"bidmc{sid}.dat"))
        jobs.append((f"{BASE_CSV}/bidmc_{sid}_Numerics.csv", out_dir / f"bidmc_{sid}_Numerics.csv"))

    ok = 0
    failed = 0
    total_bytes = 0
    with concurrent.futures.ThreadPoolExecutor(max_workers=workers) as pool:
        futs = {pool.submit(download_one, url, dst): dst.name for url, dst in jobs}
        for fut in concurrent.futures.as_completed(futs):
            name = futs[fut]
            try:
                _, size, _ = fut.result()
                ok += 1
                total_bytes += size
                if ok % 15 == 0 or ok == len(jobs):
                    print(f"  progress: {ok}/{len(jobs)} files ({total_bytes / (1024 * 1024):.1f} MiB)", flush=True)
            except Exception as exc:
                failed += 1
                print(f"[FAIL] {name}: {exc}", file=sys.stderr, flush=True)
    print(
        f"BIDMC WFDB fetch complete: {ok}/{len(jobs)} files ready "
        f"({total_bytes / (1024 * 1024):.1f} MiB, {failed} failed) -> {out_dir}"
    )
    return ok, failed


def main() -> int:
    ap = argparse.ArgumentParser(description="Fetch PhysioNet BIDMC v1.0.0 WFDB + Numerics")
    ap.add_argument("--out", type=Path, default=DEFAULT_OUT)
    ap.add_argument("--limit", type=int, default=53, help="Number of subjects (1..53)")
    ap.add_argument("--workers", type=int, default=10)
    args = ap.parse_args()
    ids = ALL_IDS[: max(1, min(53, args.limit))]
    _, failed = fetch_bidmc(args.out, ids, workers=args.workers)
    return 1 if failed else 0


if __name__ == "__main__":
    raise SystemExit(main())
