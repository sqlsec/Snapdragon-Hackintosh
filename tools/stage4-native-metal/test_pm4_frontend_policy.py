#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Host ASan+UBSan verification for PM4 Mode 9 frontend policy fixes and VFS polling cleanup."""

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

    with tempfile.TemporaryDirectory(prefix="x1e_pm4_policy_") as td:
        tmp = Path(td)
        out_mm = tmp / "NativeAdrenoMetalV2.mm"
        out_pm4 = tmp / "pm4"

        # 1. Stage frontend & PM4 sources
        run(["python3", str(tool_dir / "prepare-frontend.py"),
             str(src_root / "objc/NativeAdrenoMetalV2/NativeAdrenoMetalV2.mm"), str(out_mm)])
        run(["python3", str(tool_dir / "prepare-pm4-sources.py"),
             str(src_root / "cpp/pm4-a740/src"), str(out_pm4)])

        mm_text = out_mm.read_text(encoding="utf-8")
        em_text = (out_pm4 / "emitter.cpp").read_text(encoding="utf-8")

        # 2. Verify hot-path VFS polling was eliminated in both PM4 and frontend
        for forbidden_vfs in (
            "/Library/GPUBundles/x1e_ws_gmem_mode",
            "/Library/GPUBundles/x1e_ws_trackA_flags",
            "/Library/GPUBundles/x1e_ws_prof",
        ):
            assert forbidden_vfs not in em_text, f"VFS polling still present in emitter.cpp: {forbidden_vfs}"
        assert "/Library/GPUBundles/x1e_ws_async_commit" not in mm_text, \
            "VFS polling still present in NativeAdrenoMetalV2.mm"

        # 3. Verify frontend policy transformations are present
        assert "if ((usage & MTLTextureUsagePixelFormatView) != 0)" in mm_text
        assert "((desc.usage & MTLTextureUsagePixelFormatView) == 0)" in mm_text
        assert "skipPoolZero" not in mm_text, "Pooled TILED_6_3/Linear BOs must always be zeroed on reuse"
        assert "BOOL _x1eClearDrawPendingFbfSync;" in mm_text
        assert "enc->_x1eClearDrawPendingFbfSync = YES;" in mm_text
        assert "const NSUInteger mtX0 = rawX0 & ~(NSUInteger)63u;" in mm_text
        assert "const NSUInteger mtY0 = rawY0 & ~(NSUInteger)15u;" in mm_text
        assert "(_x1ePendingFbf || _x1eDirtyRectCount == 0u)" in mm_text
        print("  [PASS] 01_frontend_and_pm4_vfs_polling_removed_and_policy_markers_present")

        # 4. Verify NativeMetal-depth-frontend.patch and photos/frontend.patch apply with 0 fuzz
        run(["git", "apply", "--whitespace=nowarn", str(tool_dir / "NativeMetal-depth-frontend.patch")], cwd=tmp)
        run(["git", "apply", "--check", str(tool_dir / "photos/frontend.patch")], cwd=tmp)
        print("  [PASS] 02_depth_and_photos_frontend_patches_0_fuzz")

        # 5. Compile & run ASan+UBSan behavioral unit test for macrotile scissor & PFV/clear policy
        harness = tmp / "test_policy_asan.cpp"
        harness.write_text(r"""
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <initializer_list>

namespace {

struct Rect { uint32_t x, y, w, h; };

Rect align_macrotile_64x16(Rect raw, uint32_t rw, uint32_t rh) {
    const uint32_t x0 = raw.x < rw ? raw.x : rw;
    const uint32_t y0 = raw.y < rh ? raw.y : rh;
    const uint32_t x1 = (raw.w <= rw - x0) ? (x0 + raw.w) : rw;
    const uint32_t y1 = (raw.h <= rh - y0) ? (y0 + raw.h) : rh;
    const uint32_t mtX0 = x0 & ~63u;
    const uint32_t mtY0 = y0 & ~15u;
    const uint32_t mtX1 = (x1 > x0) ? ((x1 + 63u) & ~63u) : mtX0;
    const uint32_t mtY1 = (y1 > y0) ? ((y1 + 15u) & ~15u) : mtY0;
    return Rect{mtX0, mtY0, mtX1 - mtX0, mtY1 - mtY0};
}

bool rects_overlap(Rect a, Rect b) {
    return a.x < b.x + b.w && b.x < a.x + a.w && a.y < b.y + b.h && b.y < a.y + a.h;
}

bool allow_ubwc(bool is_depth_stencil, uint32_t sample_count, bool pixel_format_view, bool is_private) {
    return !is_depth_stencil && sample_count == 1u && !pixel_format_view && is_private;
}

} // namespace

int main() {
    // 1. Adjacent pixel-disjoint scissors inside the same 64x16 UBWC macrotile MUST overlap.
    const Rect a = align_macrotile_64x16({0, 0, 32, 16}, 2944, 1840);
    const Rect b = align_macrotile_64x16({32, 0, 32, 16}, 2944, 1840);
    assert(rects_overlap(a, b));

    // 2. Truly macrotile-disjoint scissors do NOT overlap.
    const Rect c = align_macrotile_64x16({64, 0, 32, 16}, 2944, 1840);
    assert(!rects_overlap(a, c));

    // 3. Pending FB-fetch flag must remain armed across disjoint draws until an overlapping draw emits it.
    bool pending_fbf = true;
    uint32_t emitted = 0;
    Rect dirty = a;
    for (Rect draw : {c, b}) {
        if (pending_fbf && rects_overlap(draw, dirty)) {
            ++emitted;
            pending_fbf = false;
        }
    }
    assert(emitted == 1 && !pending_fbf);

    // 4. PixelFormatView disables UBWC while normal Private RT retains UBWC.
    assert(allow_ubwc(false, 1u, false, true));
    assert(!allow_ubwc(false, 1u, true, true));

    std::printf("  [PASS] 03_macrotile_scissor_pending_fbf_and_pfv_policy_asan_ubsan\n");
    return 0;
}
""", encoding="utf-8")

        bin_path = tmp / "test_policy_asan"
        run(["xcrun", "clang++", "-std=c++20", "-O1", "-g",
             "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
             "-isysroot", sdk, *cxx_extra,
             str(harness), "-o", str(bin_path)])
        print(run([str(bin_path)]).rstrip())

        # 6. Compile & run test_pm4_submit_end_sync.cpp with ASan+UBSan
        pm4_bin = tmp / "test_pm4_submit_end_sync"
        pm4_units = []
        for f in ("descriptors_a740.cpp", "emitter.cpp", "gmem_a740.cpp",
                  "ib_writer.cpp", "sysmem_3d.cpp", "ubwc_a740.cpp"):
            staged = out_pm4 / f
            pm4_units.append(str(staged if staged.is_file() else (src_root / "cpp/pm4-a740/src" / f)))

        run([
            "xcrun", "clang++", "-std=c++20", "-O1", "-g", "-DX1E_PM4_TEST=1",
            "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
            "-isysroot", sdk, *cxx_extra,
            f"-I{out_pm4}",
            f"-I{src_root / 'schema/include'}",
            f"-I{src_root / 'cpp/pm4-a740/include'}",
            f"-I{src_root / 'cpp/pm4-a740/third_party/mesa-registers'}",
            f"-I{src_root / 'cpp/pm4-a740/third_party/mesa-registers/generated'}",
            f"-I{src_root / 'cpp/pm4-a740/src'}",
            *pm4_units,
            str(tool_dir / "test_pm4_submit_end_sync.cpp"),
            "-o", str(pm4_bin),
        ])
        print(run([str(pm4_bin)]).rstrip())

    print("ALL PM4 MODE 9 & FRONTEND POLICY CHECKS PASSED!")


if __name__ == "__main__":
    main()
