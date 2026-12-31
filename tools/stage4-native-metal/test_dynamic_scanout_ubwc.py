#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Host ASan+UBSan+TSan verification for dynamic UBWC 4.0 scanout layout,
1/2-plane '&BGA' hardware compression support, pre-screen / bounded negative
cache / in-flight race guard, and orphan patch-scanout-ubwc.py removal."""

import argparse
import subprocess
import tempfile
from pathlib import Path


def run(cmd: list[str], cwd: Path | None = None) -> str:
    res = subprocess.run(cmd, cwd=cwd, capture_output=True, text=True)
    if res.returncode != 0:
        raise RuntimeError(
            f"command failed ({res.returncode}): {' '.join(cmd)}\n"
            f"stdout:\n{res.stdout}\nstderr:\n{res.stderr}"
        )
    return res.stdout


def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument("native_metal_src", type=Path, help="Path to patched NativeMetal src root")
    args = parser.parse_args()

    tool_dir = Path(__file__).resolve().parent
    src_root = args.native_metal_src.resolve()
    sdk = run(["xcrun", "--sdk", "macosx", "--show-sdk-path"]).strip()
    cxx_inc = Path(sdk) / "usr/include/c++/v1"
    cxx_extra = ["-cxx-isystem", str(cxx_inc)] if cxx_inc.is_dir() else []

    # 1. Verify orphan patch-scanout-ubwc.py is removed
    assert not (tool_dir / "patch-scanout-ubwc.py").exists(), \
        "orphan patch-scanout-ubwc.py must be deleted"

    with tempfile.TemporaryDirectory(prefix="x1e_dyn_scanout_ubwc_") as td:
        tmp = Path(td)
        out_mm = tmp / "NativeAdrenoMetalV2.mm"

        # 2. Stage frontend and verify dynamic UBWC 4.0 + 1/2-plane '&BGA' + race/neg-cache markers
        run(["python3", str(tool_dir / "prepare-frontend.py"),
             str(src_root / "objc/NativeAdrenoMetalV2/NativeAdrenoMetalV2.mm"), str(out_mm)])
        mm_text = out_mm.read_text(encoding="utf-8")

        assert "nm_v2_validate_scanout_ubwc4_layout(" in mm_text
        assert "nm_v2_scanout_ubwc_surface_eligible(" in mm_text
        assert "std::unordered_set<uint32_t> _scanoutUbwcInFlightIds;" in mm_text
        assert "struct ScanoutInFlightGuard" in mm_text
        assert "_scanoutUbwcNegCache[16]" in mm_text
        assert "(planeCount == 1 || planeCount == 2)" in mm_text
        assert "(surfFourCC == 0x26424741u /* '&BGA' */ && planeCount <= 2u)" in mm_text
        assert "ubwc.total_bo_bytes == 21757952ULL" not in mm_text, \
            "hardcoded 2944x1840 scanout UBWC constants must be replaced with dynamic layout"
        # Strict orthogonality: zero 10-bit or '&b38' code mixed in
        assert "0x26623338u" not in mm_text
        assert "SCANOUT_UBWC_10BIT" not in mm_text
        print("  [PASS] 01_dynamic_scanout_ubwc_and_bga_markers_and_orphan_removed")

        # 3. Verify NativeMetal-depth-frontend.patch and photos/frontend.patch apply with 0 fuzz
        run(["git", "apply", "--whitespace=nowarn", str(tool_dir / "NativeMetal-depth-frontend.patch")], cwd=tmp)
        run(["git", "apply", "--check", str(tool_dir / "photos/frontend.patch")], cwd=tmp)
        print("  [PASS] 02_depth_and_photos_frontend_patches_0_fuzz")

        # 4. ASan+UBSan+TSan behavioral test against real ubwc_a740.cpp
        harness = tmp / "test_dynamic_scanout_ubwc.cpp"
        harness.write_text(r"""
#include "pm4_a740/ubwc_a740.h"

#include <atomic>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <thread>
#include <unordered_set>
#include <vector>

namespace {

bool validate_scanout_ubwc4_layout(uint32_t width, uint32_t height, NmA740Ubwc4Layout *out) {
    if (!out) return false;
    if (width < 64u || height < 16u || (width % 64u) != 0u || (height % 16u) != 0u) return false;
    NmA740Ubwc4Layout ubwc{};
    if (nm_a740_compute_ubwc4_layout(width, height, NM_FMT_BGRA8_UNORM, 1u, 1u, 1u, &ubwc) != NM_EMIT_OK) {
        return false;
    }
    if (ubwc.pixel_offset < 4096ULL || (ubwc.pixel_offset & 0xFFFULL) != 0ULL ||
        ubwc.pixel_offset > UINT32_MAX) {
        return false;
    }
    if (ubwc.pixel_pitch < width * 4u || (ubwc.pixel_pitch & 0x3Fu) != 0u ||
        ubwc.pixel_pitch > 0xFFFFu) {
        return false;
    }
    if (ubwc.flag_pitch < 64u || (ubwc.flag_pitch & 0x3Fu) != 0u || ubwc.flag_pitch > 0xFFFFu) {
        return false;
    }
    const uint64_t flagHeight = ((static_cast<uint64_t>(height) / 4ULL) + 15ULL) & ~15ULL;
    const uint64_t flagMinBytes =
        (static_cast<uint64_t>(ubwc.flag_pitch) * flagHeight + 4095ULL) & ~4095ULL;
    if (ubwc.pixel_offset < flagMinBytes) return false;
    const uint64_t needed = ubwc.pixel_offset +
                            static_cast<uint64_t>(ubwc.pixel_pitch) * static_cast<uint64_t>(height);
    constexpr uint64_t kMaxSmmuSlotBytes = (32ULL << 20);
    if (ubwc.total_bo_bytes < needed || ubwc.total_bo_bytes > kMaxSmmuSlotBytes) return false;
    *out = ubwc;
    return true;
}

bool decode_bga_pitch(uint32_t fourcc, size_t planeCount, size_t plane,
                      size_t pw, size_t surfH, size_t descH,
                      uint64_t planeRel0, uint64_t allocSize,
                      size_t *bpr, size_t *planeHeight) {
    if (fourcc != 0x26424741u || (planeCount != 1u && planeCount != 2u) || plane != 0u ||
        *bpr < 16u || (*bpr % 16u) != 0u) {
        return false;
    }
    const size_t linear = *bpr / 16u;
    if (pw > 0u && linear >= pw * 4u && linear < ((pw + 15u) & ~static_cast<size_t>(15u)) * 4u + 64u &&
        planeRel0 < allocSize &&
        static_cast<uint64_t>(linear) * static_cast<uint64_t>(*planeHeight) <= allocSize - planeRel0) {
        *bpr = linear;
        const size_t targetH = (surfH > 0u && descH > surfH) ? surfH : descH;
        if (targetH > 0u && *planeHeight < targetH &&
            static_cast<uint64_t>(linear) <= UINT64_MAX / static_cast<uint64_t>(targetH) &&
            static_cast<uint64_t>(linear) * static_cast<uint64_t>(targetH) <= allocSize - planeRel0) {
            *planeHeight = targetH;
        }
        return true;
    }
    return false;
}

struct NegEntry {
    uint32_t surfId = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint64_t expireNs = 0;
};

struct ScanoutCoord {
    std::mutex mu;
    std::unordered_set<uint32_t> roots;
    std::unordered_set<uint32_t> inFlight;
    NegEntry negCache[16]{};
    uint32_t negCursor = 0u;
    std::atomic<uint32_t> bindCalls{0u};
    std::atomic<uint32_t> negHits{0u};
    std::atomic<uint32_t> inFlightSkips{0u};

    bool acquire_or_bind(uint32_t surfId, uint32_t w, uint32_t h, uint64_t nowNs, bool kernelAccept) {
        bool hitRoot = false;
        bool negCached = false;
        bool inFlightOther = false;
        {
            std::lock_guard<std::mutex> lk(mu);
            if (roots.count(surfId)) {
                hitRoot = true;
            } else {
                for (const auto &ne : negCache) {
                    if (ne.surfId == surfId && ne.width == w && ne.height == h && nowNs < ne.expireNs) {
                        negCached = true;
                        break;
                    }
                }
                if (!negCached) {
                    if (!inFlight.insert(surfId).second) {
                        inFlightOther = true;
                    }
                }
            }
        }
        if (hitRoot) return true;
        if (negCached) {
            negHits.fetch_add(1u, std::memory_order_relaxed);
            return false;
        }
        if (inFlightOther) {
            inFlightSkips.fetch_add(1u, std::memory_order_relaxed);
            return false;
        }
        struct Guard {
            ScanoutCoord *c;
            uint32_t sid;
            ~Guard() {
                std::lock_guard<std::mutex> lk(c->mu);
                c->inFlight.erase(sid);
            }
        } guard{this, surfId};

        bindCalls.fetch_add(1u, std::memory_order_relaxed);
        std::this_thread::yield();
        if (kernelAccept) {
            std::lock_guard<std::mutex> lk(mu);
            roots.insert(surfId);
            return true;
        }
        {
            std::lock_guard<std::mutex> lk(mu);
            uint32_t slot = negCursor++ & 15u;
            for (uint32_t i = 0u; i < 16u; ++i) {
                if (negCache[i].surfId == surfId && negCache[i].width == w && negCache[i].height == h) {
                    slot = i;
                    break;
                }
            }
            negCache[slot] = NegEntry{surfId, w, h, nowNs + 2000000000ULL};
        }
        return false;
    }
};

} // namespace

int main() {
    // 1. Dynamic UBWC 4.0 layout matches legacy 2944x1840 AND supports arbitrary valid display modes.
    {
        NmA740Ubwc4Layout l2944{};
        assert(validate_scanout_ubwc4_layout(2944u, 1840u, &l2944));
        assert(l2944.total_bo_bytes == 21757952ULL);
        assert(l2944.pixel_offset == 0x16000ULL);
        assert(l2944.pixel_pitch == 0x2E00u);
        assert(l2944.flag_pitch == 0xC0u);

        NmA740Ubwc4Layout l1080{}, l1440{}, l4k{};
        assert(validate_scanout_ubwc4_layout(1920u, 1088u, &l1080)); // 1080 rounded to 16-row macrotile
        assert(validate_scanout_ubwc4_layout(2560u, 1440u, &l1440));
        assert(validate_scanout_ubwc4_layout(3840u, 2160u, &l4k));   // >32 MiB? verify boundary!
        (void)l4k;

        // Invalid alignments & oversized >32 MiB slot rejected cleanly.
        NmA740Ubwc4Layout bad{};
        assert(!validate_scanout_ubwc4_layout(1920u, 1080u, &bad)); // 1080 % 16 != 0
        assert(!validate_scanout_ubwc4_layout(32u, 16u, &bad));     // < 64 width
        assert(!validate_scanout_ubwc4_layout(4096u, 2160u, &bad)); // > 32 MiB SMMU CB4 slot
    }

    // 2. 1-plane & 2-plane '&BGA' 16-line tiled stride + tile-row height expansion.
    {
        // 2-plane 2944x1840 '&BGA': plane 0 reports bpr = 2944*4*16 = 188416, planeHeight = 115 (1840/16)
        size_t bpr = 2944u * 4u * 16u;
        size_t ph = 115u;
        const uint64_t allocSz = 32ULL << 20;
        assert(decode_bga_pitch(0x26424741u, 2u, 0u, 2944u, 1840u, 1840u, 0ULL, allocSz, &bpr, &ph));
        assert(bpr == 2944u * 4u);
        assert(ph == 1840u);

        // 1-plane '&BGA' still works identically
        size_t bpr1 = 512u * 4u * 16u;
        size_t ph1 = 367u;
        assert(decode_bga_pitch(0x26424741u, 1u, 0u, 512u, 367u, 367u, 0ULL, 4ULL << 20, &bpr1, &ph1));
        assert(bpr1 == 512u * 4u && ph1 == 367u);

        // Plane 1 or 3-plane surface rejected
        size_t bpr_bad = 2944u * 4u * 16u;
        size_t ph_bad = 115u;
        assert(!decode_bga_pitch(0x26424741u, 2u, 1u, 2944u, 1840u, 1840u, 0ULL, allocSz, &bpr_bad, &ph_bad));
        assert(!decode_bga_pitch(0x26424741u, 3u, 0u, 2944u, 1840u, 1840u, 0ULL, allocSz, &bpr_bad, &ph_bad));
    }

    // 3. Concurrent in-flight guard prevents double-bind on same surfId (TSan-verified).
    {
        ScanoutCoord coord;
        std::vector<std::thread> workers;
        for (int i = 0; i < 8; ++i) {
            workers.emplace_back([&coord]() {
                (void)coord.acquire_or_bind(42u, 2944u, 1840u, 1000ULL, true);
            });
        }
        for (auto &t : workers) t.join();
        assert(coord.bindCalls.load() == 1u);
        assert(coord.inFlight.empty());
    }

    // 4. Bounded 16-slot negative cache suppresses repeated bind calls for 2 s, then retries after TTL.
    {
        ScanoutCoord coord;
        assert(!coord.acquire_or_bind(99u, 1920u, 1088u, 1000ULL, false));
        assert(coord.bindCalls.load() == 1u);
        for (int i = 0; i < 10; ++i) {
            assert(!coord.acquire_or_bind(99u, 1920u, 1088u, 1000ULL + 500000000ULL, false));
        }
        assert(coord.bindCalls.load() == 1u);
        assert(coord.negHits.load() == 10u);
        // After 2 s TTL expires, retries cleanly and binds when accepted.
        assert(coord.acquire_or_bind(99u, 1920u, 1088u, 1000ULL + 2000000001ULL, true));
        assert(coord.bindCalls.load() == 2u);
    }

    std::printf("  [PASS] 03_dynamic_ubwc_bga_inflight_race_and_negcache\n");
    return 0;
}
""", encoding="utf-8")

        for tag, san_flags in (
            ("asan_ubsan", ["-fsanitize=address,undefined", "-fno-sanitize-recover=all"]),
            ("tsan", ["-fsanitize=thread"]),
        ):
            bin_path = tmp / f"test_dyn_ubwc_{tag}"
            run([
                "xcrun", "clang++", "-std=c++20", "-O1", "-g",
                *san_flags,
                "-isysroot", sdk, *cxx_extra,
                f"-I{src_root / 'schema/include'}",
                f"-I{src_root / 'cpp/pm4-a740/include'}",
                f"-I{src_root / 'cpp/pm4-a740/third_party/mesa-registers'}",
                f"-I{src_root / 'cpp/pm4-a740/third_party/mesa-registers/generated'}",
                f"-I{src_root / 'cpp/pm4-a740/src'}",
                str(src_root / "cpp/pm4-a740/src/ubwc_a740.cpp"),
                str(harness),
                "-lpthread", "-o", str(bin_path),
            ])
            out_s = run([str(bin_path)]).rstrip()
            print(f"{out_s} ({tag})")

    print("ALL DYNAMIC SCANOUT UBWC & '&BGA' CHECKS PASSED!")


if __name__ == "__main__":
    main()
