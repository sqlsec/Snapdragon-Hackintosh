#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Test the actual RGB import and pipeline decisions with mocked descriptors.

Pass the prepared NativeMetal src directory, before optional frontend rewrites.
This host test does not access an IOSurface. See probes/test_b3a8.m for the
device-side check, including the alpha plane.
"""

import argparse
import subprocess
import tempfile
from pathlib import Path


def decision(source, starts, end):
    matches = [s for s in starts if s in source]
    if len(matches) != 1 or source.count(matches[0]) != 1:
        raise ValueError(f"expected one format decision matching {starts!r}")
    i = source.index(matches[0])
    return source[i:source.index(end, i)]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("src", type=Path)
    src = parser.parse_args().src
    text = (src / "objc/NativeAdrenoMetalV2/NativeAdrenoMetalV2.mm").read_text()
    # Accept either implementation so main fails on the result, not on parsing.
    rgb = decision(text, (
        "const bool x1eRgbPlane =",
        "const uint16_t fmt = bindBiPlanarYCbCr ?",
    ), "const uint32_t surfId = IOSurfaceGetID(")
    pipeline = decision(text, (
        "const uint16_t mapped = (uint64_t)ca.pixelFormat == 550u",
        "const uint16_t mapped = nm_v2_map_mtl_pixel_format((uint64_t)ca.pixelFormat);",
    ), "if (mapped == NM_FMT_NONE)")
    program = r"""
#include <cstddef>
#include <cstdint>
#include <cstdio>

constexpr uint16_t NM_FMT_BGR10A2_UNORM = 94;
uint16_t nm_v2_map_mtl_pixel_format(uint64_t n) {
    return n == 94 || n == 70 ? static_cast<uint16_t>(n) : 0;
}
size_t IOSurfaceGetWidth(size_t width) { return width; }
struct Descriptor { size_t width, height; };
struct Attachment { uint64_t pixelFormat; };

struct Surface {
    uint64_t rawMtlFmt = 550;
    size_t plane = 0, planeCount = 2;
    uint32_t surfFourCC = 0x62336138;
    Descriptor desc{2944, 1840};
    size_t iosurface = 2944, planeHeight = 1840;
    size_t bpr = 11776, planeRegionLimit = 11776 * 1840;
    bool bindBiPlanarYCbCr = false;
    uint16_t ycbcrFmt = 80;

    uint16_t map() const {
        @RGB@
        return fmt;
    }
};
uint16_t pipeline(Attachment ca) {
    @PIPELINE@
    return mapped;
}

#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "failed: %s\n", #x); return 1; } } while (0)
#define REJECT(field, value) do { Surface bad; bad.field = value; CHECK(bad.map() == 0); } while (0)

int main() {
    Surface s;
    CHECK(s.map() == 94);
    CHECK(pipeline({550}) == 94);
    CHECK(pipeline({94}) == 94 && pipeline({70}) == 70 && pipeline({999}) == 0);
    s.rawMtlFmt = 94;
    CHECK(s.map() == 94);
    s.rawMtlFmt = 70;
    CHECK(s.map() == 70);
    s.rawMtlFmt = 0;
    s.bindBiPlanarYCbCr = true;
    CHECK(s.map() == 80);

    REJECT(plane, 1);
    REJECT(planeCount, 3);
    REJECT(surfFourCC, 0x42475241);
    REJECT(rawMtlFmt, 551);
    REJECT(desc.width, 0);
    REJECT(desc.height, 0);
    REJECT(desc.width, 2945);
    REJECT(desc.height, 1841);
    REJECT(desc.width, SIZE_MAX);
    REJECT(desc.height, SIZE_MAX);
    REJECT(planeHeight, 1839);
    REJECT(bpr, 0);
    REJECT(bpr, 11775);
    REJECT(bpr, SIZE_MAX);
    REJECT(planeRegionLimit, 11776 * 1840 - 1);
    REJECT(planeRegionLimit, 0);
    REJECT(iosurface, 2943);

    // A tiled pitch must be normalized upstream before this format decision.
    s = Surface{};
    s.surfFourCC = 0x26623338;
    CHECK(s.map() == 94);
    s.bpr *= 16;
    s.planeRegionLimit *= 16;
    CHECK(s.map() == 0);

    for (size_t w = 1; w <= 8192; ++w) {
        Surface t;
        t.desc = {w, 64};
        t.iosurface = w;
        t.planeHeight = 64;
        t.bpr = (4 * w + 63) & ~size_t(63);
        t.planeRegionLimit = t.bpr * 64;
        CHECK(t.map() == 94);
        --t.planeRegionLimit;
        CHECK(t.map() == 0);
        t.bpr = 4 * w - 1;
        CHECK(t.map() == 0);
    }
    std::puts("PASS: 24576 stride/extent cases and fixed controls");
}
"""
    with tempfile.TemporaryDirectory() as tmp:
        source = Path(tmp) / "check.cpp"
        source.write_text(program.replace("@RGB@", rgb).replace("@PIPELINE@", pipeline))
        exe = Path(tmp) / "check"
        subprocess.run([
            "clang++", "-std=c++17", "-fsanitize=address,undefined",
            "-fno-sanitize-recover=all", "-O1", str(source), "-o", str(exe),
        ], check=True)
        raise SystemExit(subprocess.run([str(exe)]).returncode)


if __name__ == "__main__":
    main()
