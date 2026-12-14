#!/usr/bin/env python3
"""Export fixed-point ForgeFPGA BRAM weight/bias/Sigmoid-LUT images from the
shipped INT8 neural network (firmware/core/nn_risk_model_int8.c.inc).

Generates three deterministic artifacts so RTL simulation, ForgeFPGA hardware,
and ESP32-S3 firmware share one exact byte layout:
  1. firmware/core/nn_fpga_bram_image.h   (C header for ESP32-S3 SPI boot load)
  2. hardware/common/nn_bram0_init.hex    (512-byte BRAM0 image for $readmemh)
  3. hardware/common/nn_bram1_init.hex    (512-byte BRAM1 image for $readmemh)

Memory Map (two 512x8 SLG47910 North-bank hard BRAMs):
  BRAM0 (512 bytes):
    0x000..0x08F (144 B): W1[24][6]   (int8, row-major)
    0x090..0x0BF ( 48 B): b1_int[24]  (int16 LE, scaled to L1 accumulator units)
    0x0C0..0x0DF ( 32 B): b2_int[16]  (int16 LE, scaled to L2 accumulator units)
    0x0E0..0x0E5 (  6 B): b3_int[3]   (int16 LE, scaled to L3 accumulator units)
    0x0E6..0x0EB (  6 B): M1, M2, M3  (uint16 LE, SHIFT=15 requant multipliers)
    0x0EC..0x0FF ( 20 B): reserved 0x00
    0x100..0x1FF (256 B): Sigmoid LUT (idx = clamp(logit_q4 + 128, 0, 255))

  BRAM1 (512 bytes; active payload 432 bytes 0x000..0x1AF):
    0x000..0x17F (384 B): W2[16][24]  (int8, row-major)
    0x180..0x1AF ( 48 B): W3[3][16]   (int8, row-major)
    0x1B0..0x1FF ( 80 B): zero padding

Usage:
    python firmware/core/export_fpga_nn_weights.py           # regenerate artifacts
    python firmware/core/export_fpga_nn_weights.py --check   # verify freshness & accuracy
"""

from __future__ import annotations

import argparse
import hashlib
import math
import random
import re
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
REPO = HERE.parent.parent

SRC_INC = HERE / "nn_risk_model_int8.c.inc"
OUT_HEADER = HERE / "nn_fpga_bram_image.h"
OUT_HEX0 = REPO / "hardware" / "common" / "nn_bram0_init.hex"
OUT_HEX1 = REPO / "hardware" / "common" / "nn_bram1_init.hex"

SHIFT = 15
ROUND_HALF = 1 << (SHIFT - 1)
BRAM0_SIZE = 512
BRAM1_ACTIVE_SIZE = 432
BRAM1_SIZE = 512

# Normalization ranges (must match firmware/core/nn_risk_model.h)
NORM_RANGES = (
    (40.0, 200.0),   # HR
    (1.0, 100.0),    # RMSSD
    (70.0, 100.0),   # SpO2
    (-10.0, 55.0),   # Temp
    (0.0, 100.0),    # Humidity
    (0.0, 500.0),    # PM2.5
)


def parse_model(path: Path) -> tuple[list[list[int]], list[list[int]], list[list[int]], list[int], list[int], list[int], dict[str, float]]:
    txt = path.read_text(encoding="utf-8")

    def parse_mat(name: str) -> list[list[int]]:
        m = re.search(r"\." + name + r"\s*=\s*\{(.*?)\n\s*\},", txt, re.S)
        if not m:
            raise ValueError(f"Could not parse matrix .{name} in {path}")
        rows = re.findall(r"\{([^{}]+)\}", m.group(1))
        return [[int(x.strip()) for x in r.split(",")] for r in rows]

    def parse_vec(name: str) -> list[int]:
        m = re.search(r"\." + name + r"\s*=\s*\{([^}]+)\}", txt)
        if not m:
            raise ValueError(f"Could not parse vector .{name} in {path}")
        return [int(x.strip()) for x in m.group(1).split(",")]

    def parse_float(name: str) -> float:
        m = re.search(r"\." + name + r"\s*=\s*([0-9.eE+-]+)f", txt)
        if not m:
            raise ValueError(f"Could not parse scale .{name} in {path}")
        return float(m.group(1))

    def parse_int(name: str) -> int:
        m = re.search(r"\." + name + r"\s*=\s*([+-]?\d+)", txt)
        if not m:
            raise ValueError(f"Could not parse zero-point .{name} in {path}")
        return int(m.group(1))

    for zp_name in ("W1_zp", "W2_zp", "W3_zp", "b1_zp", "b2_zp", "b3_zp",
                    "act1_zp", "act2_zp", "act3_zp"):
        if parse_int(zp_name) != 0:
            raise ValueError(f"Non-zero zero-point {zp_name} not supported by zero-ZP RTL")

    W1, W2, W3 = parse_mat("W1"), parse_mat("W2"), parse_mat("W3")
    b1, b2, b3 = parse_vec("b1"), parse_vec("b2"), parse_vec("b3")
    scales = {
        k: parse_float(k)
        for k in (
            "W1_scale", "W2_scale", "W3_scale",
            "b1_scale", "b2_scale", "b3_scale",
            "act1_scale", "act2_scale", "act3_scale",
        )
    }

    if (len(W1), len(W1[0])) != (24, 6):
        raise ValueError(f"Unexpected W1 shape: {(len(W1), len(W1[0]))}")
    if (len(W2), len(W2[0])) != (16, 24):
        raise ValueError(f"Unexpected W2 shape: {(len(W2), len(W2[0]))}")
    if (len(W3), len(W3[0])) != (3, 16):
        raise ValueError(f"Unexpected W3 shape: {(len(W3), len(W3[0]))}")
    if (len(b1), len(b2), len(b3)) != (24, 16, 3):
        raise ValueError(f"Unexpected bias lengths: {(len(b1), len(b2), len(b3))}")

    return W1, W2, W3, b1, b2, b3, scales


def pack_i8(val: int) -> int:
    if not (-128 <= val <= 127):
        raise ValueError(f"int8 out of range: {val}")
    return val & 0xFF


def pack_i16_le(val: int) -> tuple[int, int]:
    if not (-32768 <= val <= 32767):
        raise ValueError(f"int16 out of range: {val}")
    u = val & 0xFFFF
    return (u & 0xFF, (u >> 8) & 0xFF)


def pack_u16_le(val: int) -> tuple[int, int]:
    if not (0 <= val <= 1023):
        raise ValueError(f"10-bit uint multiplier out of range: {val}")
    return (val & 0xFF, (val >> 8) & 0xFF)


def build_bram_images(W1, W2, W3, b1, b2, b3, s) -> tuple[bytearray, bytearray, dict]:
    b1_acc_scale = s["b1_scale"] / (s["W1_scale"] / 255.0)
    b2_acc_scale = s["b2_scale"] / (s["W2_scale"] * s["act1_scale"])
    b3_acc_scale = s["b3_scale"] / (s["W3_scale"] * s["act2_scale"])

    b1_int = [int(round(b * b1_acc_scale)) for b in b1]
    b2_int = [int(round(b * b2_acc_scale)) for b in b2]
    b3_int = [int(round(b * b3_acc_scale)) for b in b3]

    m1 = (s["W1_scale"] / 255.0) / s["act1_scale"]
    m2 = (s["W2_scale"] * s["act1_scale"]) / s["act2_scale"]
    m3_q4 = (s["W3_scale"] * s["act2_scale"]) * 16.0

    M1 = int(round(m1 * (1 << SHIFT)))
    M2 = int(round(m2 * (1 << SHIFT)))
    M3 = int(round(m3_q4 * (1 << SHIFT)))

    sig_lut = []
    for idx in range(256):
        logit = (idx - 128) / 16.0
        sig = 1.0 / (1.0 + math.exp(-logit))
        q = min(255, max(0, int(round(sig / s["act3_scale"]))))
        sig_lut.append(q)

    # Worst-case mathematical accumulator bound (even for adversarial 0..255 inputs)
    wc_l1 = max(abs(b1_int[i]) + sum(abs(w) * 255 for w in W1[i]) for i in range(24))
    wc_l2 = max(abs(b2_int[i]) + sum(abs(w) * 255 for w in W2[i]) for i in range(16))
    wc_l3 = max(abs(b3_int[i]) + sum(abs(w) * 255 for w in W3[i]) for i in range(3))
    wc_max = max(wc_l1, wc_l2, wc_l3)
    if wc_max >= (1 << 18):
        raise ValueError(f"Worst-case accumulator {wc_max} exceeds 19-bit signed range")

    bram0 = bytearray(BRAM0_SIZE)
    addr = 0x000
    for row in W1:
        for w in row:
            bram0[addr] = pack_i8(w)
            addr += 1
    assert addr == 0x090

    for b in b1_int:
        lo, hi = pack_i16_le(b)
        bram0[addr], bram0[addr + 1] = lo, hi
        addr += 2
    assert addr == 0x0C0

    for b in b2_int:
        lo, hi = pack_i16_le(b)
        bram0[addr], bram0[addr + 1] = lo, hi
        addr += 2
    assert addr == 0x0E0

    for b in b3_int:
        lo, hi = pack_i16_le(b)
        bram0[addr], bram0[addr + 1] = lo, hi
        addr += 2
    assert addr == 0x0E6

    for mult in (M1, M2, M3):
        lo, hi = pack_u16_le(mult)
        bram0[addr], bram0[addr + 1] = lo, hi
        addr += 2
    assert addr == 0x0EC

    for idx, q in enumerate(sig_lut):
        bram0[0x100 + idx] = q

    bram1 = bytearray(BRAM1_SIZE)
    addr = 0x000
    for row in W2:
        for w in row:
            bram1[addr] = pack_i8(w)
            addr += 1
    assert addr == 0x180

    for row in W3:
        for w in row:
            bram1[addr] = pack_i8(w)
            addr += 1
    assert addr == 0x1B0

    meta = {
        "b1_int": b1_int,
        "b2_int": b2_int,
        "b3_int": b3_int,
        "M": (M1, M2, M3),
        "sig_lut": sig_lut,
        "wc_acc": (wc_l1, wc_l2, wc_l3),
    }
    return bram0, bram1, meta


def rtl_exact_forward(bram0: bytes, bram1: bytes, in_q: list[int]) -> list[int]:
    """Bit-exact behavioral mirror of hardware/common/nn_int8_accelerator.v."""
    def s8(b: int) -> int:
        return b - 256 if b >= 128 else b

    def s16(lo: int, hi: int) -> int:
        v = lo | (hi << 8)
        return v - 65536 if v >= 32768 else v

    def u10(lo: int, hi: int) -> int:
        return (lo | (hi << 8)) & 0x3FF

    M1 = u10(bram0[0x0E6], bram0[0x0E7])
    M2 = u10(bram0[0x0E8], bram0[0x0E9])
    M3 = u10(bram0[0x0EA], bram0[0x0EB])

    # Layer 1: 6 -> 24
    h1 = []
    for i in range(24):
        acc = s16(bram0[0x090 + 2 * i], bram0[0x090 + 2 * i + 1])
        for j in range(6):
            acc += s8(bram0[i * 6 + j]) * in_q[j]
        if acc <= 0:
            h1.append(0)
        else:
            q = (acc * M1 + ROUND_HALF) >> SHIFT
            h1.append(min(255, q))

    # Layer 2: 24 -> 16
    h2 = []
    for i in range(16):
        acc = s16(bram0[0x0C0 + 2 * i], bram0[0x0C0 + 2 * i + 1])
        for j in range(24):
            acc += s8(bram1[i * 24 + j]) * h1[j]
        if acc <= 0:
            h2.append(0)
        else:
            q = (acc * M2 + ROUND_HALF) >> SHIFT
            h2.append(min(255, q))

    # Layer 3: 16 -> 3
    out_q = []
    for i in range(3):
        acc = s16(bram0[0x0E0 + 2 * i], bram0[0x0E0 + 2 * i + 1])
        for j in range(16):
            acc += s8(bram1[0x180 + i * 16 + j]) * h2[j]
        logit_q4 = (acc * M3 + ROUND_HALF) >> SHIFT
        idx = min(255, max(0, logit_q4 + 128))
        out_q.append(bram0[0x100 + idx])

    return out_q


def risk_cls(v: float) -> int:
    """Classify a [0, 1] NN risk score using shipped C thresholds (0.25/0.50/0.70)."""
    if v >= 0.70:
        return 3
    if v >= 0.50:
        return 2
    if v >= 0.25:
        return 1
    return 0


def verify_accuracy(W1, W2, W3, b1, b2, b3, s, bram0: bytes, bram1: bytes) -> dict:
    """Verify fixed-point RTL model against nn_predict_int8() over 5,000 samples."""
    def ref_c_int8(x: list[float]) -> list[float]:
        h1 = [
            max(0.0, s["b1_scale"] * b1[i] + sum(s["W1_scale"] * W1[i][j] * x[j] for j in range(6)))
            for i in range(24)
        ]
        h1_q = [min(255, max(0, int(round(v / s["act1_scale"])))) for v in h1]
        h2 = [
            max(0.0, s["b2_scale"] * b2[i] + sum(s["W2_scale"] * W2[i][j] * (h1_q[j] * s["act1_scale"]) for j in range(24)))
            for i in range(16)
        ]
        h2_q = [min(255, max(0, int(round(v / s["act2_scale"])))) for v in h2]
        logits = [
            s["b3_scale"] * b3[i] + sum(s["W3_scale"] * W3[i][j] * (h2_q[j] * s["act2_scale"]) for j in range(16))
            for i in range(3)
        ]
        out = []
        for l in logits:
            sig = 1.0 / (1.0 + math.exp(-l))
            q = min(255, max(0, int(round(sig / s["act3_scale"]))))
            out.append(q * s["act3_scale"])
        return out

    rng = random.Random(42)
    n = 5000
    max_err = 0.0
    sum_err = 0.0
    flips = 0
    for _ in range(n):
        x = [rng.random() for _ in range(6)]
        in_q = [min(255, max(0, int(round(v * 255.0)))) for v in x]
        r_out = ref_c_int8(x)
        h_q = rtl_exact_forward(bram0, bram1, in_q)
        h_out = [q * s["act3_scale"] for q in h_q]
        for k in range(3):
            e = abs(r_out[k] - h_out[k])
            if e > max_err:
                max_err = e
            sum_err += e
            if risk_cls(r_out[k]) != risk_cls(h_out[k]):
                flips += 1

    mean_err = sum_err / (n * 3)
    agree_pct = (1.0 - flips / (n * 3)) * 100.0
    return {
        "n": n,
        "max_err": max_err,
        "mean_err": mean_err,
        "agree_pct": agree_pct,
        "flips": flips,
    }


def render_hex(data: bytes) -> str:
    return "\n".join(f"{b:02X}" for b in data) + "\n"


def format_c_bytes(name: str, data: bytes) -> str:
    lines = [f"static const uint8_t {name}[{len(data)}] = {{"]
    for i in range(0, len(data), 16):
        chunk = ", ".join(f"0x{b:02X}" for b in data[i:i + 16])
        comma = "," if (i + 16) < len(data) else ""
        lines.append(f"    {chunk}{comma}")
    lines.append("};")
    return "\n".join(lines)


def render_header(bram0: bytes, bram1_active: bytes, meta: dict, stats: dict, src_sha256: str) -> str:
    xor_crc = 0
    for b in bram0:
        xor_crc ^= b
    for b in bram1_active:
        xor_crc ^= b

    M1, M2, M3 = meta["M"]
    wc1, wc2, wc3 = meta["wc_acc"]
    return f"""/* Auto-generated by export_fpga_nn_weights.py -- DO NOT EDIT */
/* Source: nn_risk_model_int8.c.inc (SHA256: {src_sha256[:16]}) */
/* Architecture: 6 -> 24 -> 16 -> 3 (SHIFT={SHIFT}, M=({M1}, {M2}, {M3})) */
/* Worst-case |acc|: L1={wc1}, L2={wc2}, L3={wc3} (fits signed 19-bit accumulator) */
/* Accuracy vs nn_predict_int8 (N={stats['n']}): mean_err={stats['mean_err']:.6f}, max_err={stats['max_err']:.5f}, class_agree={stats['agree_pct']:.2f}% */

#ifndef NN_FPGA_BRAM_IMAGE_H
#define NN_FPGA_BRAM_IMAGE_H

#include <stdint.h>

#define NN_FPGA_BRAM0_BYTES        {len(bram0)}u
#define NN_FPGA_BRAM1_ACTIVE_BYTES {len(bram1_active)}u
#define NN_FPGA_TOTAL_UPLOAD_BYTES ({len(bram0)}u + {len(bram1_active)}u)
#define NN_FPGA_IMAGE_XOR_CRC      0x{xor_crc:02X}u
#define NN_FPGA_SHIFT              {SHIFT}u
#define NN_FPGA_MULT_L1            {M1}u
#define NN_FPGA_MULT_L2            {M2}u
#define NN_FPGA_MULT_L3            {M3}u

{format_c_bytes("nn_fpga_bram0_image", bram0)}

{format_c_bytes("nn_fpga_bram1_image", bram1_active)}

#endif /* NN_FPGA_BRAM_IMAGE_H */
"""


def main() -> int:
    parser = argparse.ArgumentParser(description="Export fixed-point ForgeFPGA BRAM NN weight images.")
    parser.add_argument("--check", action="store_true", help="Verify generated artifacts are up to date and pass accuracy gate.")
    args = parser.parse_args()

    src_bytes = SRC_INC.read_bytes().replace(b"\r\n", b"\n")
    src_sha256 = hashlib.sha256(src_bytes).hexdigest()

    W1, W2, W3, b1, b2, b3, scales = parse_model(SRC_INC)
    bram0, bram1, meta = build_bram_images(W1, W2, W3, b1, b2, b3, scales)
    stats = verify_accuracy(W1, W2, W3, b1, b2, b3, scales, bram0, bram1)

    # Canonical 0.25/0.50/0.70 thresholds yield 98.98% agreement on the 5,000-sample
    # uniform [0,1]^6 grid (vs 99.19% under legacy 0.45); match audit_ai_pipeline.py's 98.0% gate.
    if stats["mean_err"] >= 0.005 or stats["agree_pct"] < 98.0:
        print(
            f"ERROR: Fixed-point accuracy gate failed: mean_err={stats['mean_err']:.6f}, "
            f"agree={stats['agree_pct']:.2f}%",
            file=sys.stderr,
        )
        return 1

    header_text = render_header(bram0, bytes(bram1[:BRAM1_ACTIVE_SIZE]), meta, stats, src_sha256)
    hex0_text = render_hex(bram0)
    hex1_text = render_hex(bram1)

    outputs = [
        (OUT_HEADER, header_text),
        (OUT_HEX0, hex0_text),
        (OUT_HEX1, hex1_text),
    ]

    if args.check:
        stale = []
        for path, expected in outputs:
            if not path.exists() or path.read_text(encoding="utf-8").replace("\r\n", "\n") != expected:
                stale.append(str(path))
        if stale:
            print("ERROR: Stale or missing FPGA NN artifacts:", ", ".join(stale), file=sys.stderr)
            return 1
        print(
            f"[PASS] FPGA NN weights fresh & accurate: mean_err={stats['mean_err']:.6f}, "
            f"max_err={stats['max_err']:.5f}, agree={stats['agree_pct']:.2f}% "
            f"(worst-case |acc|={meta['wc_acc']})"
        )
        return 0

    for path, content in outputs:
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(content, encoding="utf-8", newline="\n")
        print(f"Wrote {path} ({len(content)} chars)")

    print(
        f"[OK] Fixed-point accuracy: mean_err={stats['mean_err']:.6f}, "
        f"max_err={stats['max_err']:.5f}, agree={stats['agree_pct']:.2f}% "
        f"(M={meta['M']}, worst-case |acc|={meta['wc_acc']})"
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
