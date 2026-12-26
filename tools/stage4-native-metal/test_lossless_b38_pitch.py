#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Unit tests for lossless 10-bit '&b38' 16-line tiled IOSurface pitch adjustment."""

import importlib.util
from pathlib import Path
import sys


def load_prepare_frontend():
    path = Path(__file__).resolve().parent / "prepare-frontend.py"
    spec = importlib.util.spec_from_file_location("prepare_frontend", path)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def simulate_b38_bpr(fourcc, plane_count, plane, bpr, raw_mtl_fmt, pw, plane_height, plane_rel0, alloc_size, patched):
    if not patched:
        return bpr
    if fourcc == 0x26623338 and plane_count >= 1 and bpr >= 16 and (bpr % 16) == 0:
        linear = bpr // 16
        bpp = 4 if plane == 0 else 1
        fmt_ok = (
            raw_mtl_fmt in (550, 551, 554, 555, 90)
            if plane == 0
            else raw_mtl_fmt in (1, 10)
        )
        if (
            fmt_ok
            and pw > 0
            and linear >= pw * bpp
            and linear < ((pw + 15) & ~15) * bpp + 64
            and plane_rel0 < alloc_size
            and linear * plane_height <= alloc_size - plane_rel0
        ):
            return linear
    return bpr


def main() -> int:
    mod = load_prepare_frontend()
    assert hasattr(mod, "patch_lossless_b38_pitch"), "missing patch_lossless_b38_pitch()"

    sample = (
        "    if (surfFourCC == 0x26424741u /* '&BGA' */ && planeCount == 1 && plane == 0 && bpr >= 16u && (bpr % 16u) == 0u &&\n"
        "        (rawMtlFmt == (uint64_t)MTLPixelFormatBGRA8Unorm || rawMtlFmt == (uint64_t)MTLPixelFormatBGRA8Unorm_sRGB)) {\n"
        "        const size_t pw = IOSurfaceGetWidth(iosurface);\n"
        "        const size_t linear = bpr / 16u;\n"
        "        const uint64_t planeRel0 = (planeBase && surfBase && (uintptr_t)planeBase >= (uintptr_t)surfBase)\n"
        "            ? (uint64_t)((uintptr_t)planeBase - (uintptr_t)surfBase) : UINT64_MAX;\n"
        "        if (pw > 0 && linear >= pw * 4u && linear < ((pw + 15u) & ~(size_t)15u) * 4u + 64u && planeRel0 < (uint64_t)allocSize &&\n"
        "            (uint64_t)linear * (uint64_t)planeHeight <= (uint64_t)allocSize - planeRel0) {\n"
        "            bpr = linear;\n"
        "        }\n"
        "    }\n"
    )
    out = mod.patch_lossless_b38_pitch(sample)
    assert "0x26623338u" in out and "rawMtlFmt == 550u" in out, "patch failed to inject &b38 pitch rule"

    # Real WindowServer 2944x1840 '&b38' plane 0 (16-line tiled bpr = 2944*4*16 = 188416 -> linear 11776)
    alloc_sz = 2944 * 1840 * 4 + 2944 * 1840 + 65536
    assert simulate_b38_bpr(0x26623338, 2, 0, 188416, 550, 2944, 1840, 0, alloc_sz, True) == 11776
    assert simulate_b38_bpr(0x26623338, 2, 0, 188416, 550, 2944, 1840, 0, alloc_sz, False) == 188416  # pre-fix broken 16x pitch

    # Plane 1 (8-bit alpha): 2944*1*16 = 47104 -> linear 2944
    p1_off = 2944 * 1840 * 4
    assert simulate_b38_bpr(0x26623338, 2, 1, 47104, 1, 2944, 1840, p1_off, alloc_sz, True) == 2944

    # Already-linear bpr (11776) must NOT be divided again (linear/16 = 736 < pw*4)
    assert simulate_b38_bpr(0x26623338, 2, 0, 11776, 550, 2944, 1840, 0, alloc_sz, True) == 11776

    # Non-'&b38' format untouched
    assert simulate_b38_bpr(0x62336138, 2, 0, 188416, 550, 2944, 1840, 0, alloc_sz, True) == 188416

    # Out-of-bounds allocation guard rejects undersized backing store
    assert simulate_b38_bpr(0x26623338, 2, 0, 188416, 550, 2944, 1840, 0, 1024, True) == 188416

    print("test_lossless_b38_pitch: PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main())
