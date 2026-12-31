#!/usr/bin/env python3
"""Host ASan+UBSan regression test for dynamic shader compile concurrency & shared-mem RO SSBO isam.v.

Verifies on an isolated staging directory (never mutating the upstream NativeMetal tree):
  1. Dynamic compile concurrency formula min(max(ncpu / 2, 4), 8) + X1E_COMPILE_MAX_CONCURRENCY
     override/rollback (=3, invalid/zero fallback, upper clamp) + AirCompilerPool worker clamping.
  2. Per-SSBO-binding static write/atomic/dynamic-index/barrier safety analysis for shared-memory
     shaders in ir3_pipeline.cpp + X1E_DISABLE_SHARED_RO_ISAM=1 emergency rollback & cache revision.
  3. Prepared NativeAdrenoMetalV2.mm, ir3_pipeline.cpp, and air_to_nir_cabi.cpp compile cleanly,
     and X1E_PHOTOS_XR=1 photos/frontend.patch applies with 0 fuzz.
"""

import os
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent


def find_native_metal_root() -> tuple[Path, Path | None, Path | None]:
    env_src = os.environ.get("X1E_NATIVE_METAL_SRC")
    src = Path(env_src).expanduser().resolve() if env_src else (Path.home() / "x1e-native-metal" / "src")
    if not src.is_dir():
        raise SystemExit("NativeMetal source tree not found; set X1E_NATIVE_METAL_SRC")

    env_mesa = os.environ.get("X1E_NATIVE_METAL_MESA")
    mesa_src = Path(env_mesa).expanduser().resolve() if env_mesa else (Path.home() / "x1e-native-metal" / "mesa")
    env_mesa_bld = os.environ.get("X1E_NATIVE_METAL_MESA_BLD")
    mesa_bld = (
        Path(env_mesa_bld).expanduser().resolve()
        if env_mesa_bld
        else (Path.home() / "x1e-native-metal" / "build-mesa-arm64e")
    )
    return src, (mesa_src if mesa_src.is_dir() else None), (mesa_bld if mesa_bld.is_dir() else None)


def check_prepared_sources(frontend_mm: Path, air_dir: Path) -> None:
    fe = frontend_mm.read_text(encoding="utf-8")
    assert "nm_v2_x1e_compile_max_concurrency(" in fe
    assert 'getenv("X1E_COMPILE_MAX_CONCURRENCY")' in fe
    assert "activeProcessorCount" in fe
    assert "sCompileSem = dispatch_semaphore_create((long)maxConc);" in fe
    assert "sCompileSem = dispatch_semaphore_create(3);" not in fe
    assert "sCompileSem = dispatch_semaphore_create(4);" not in fe

    ir3 = (air_dir / "ir3_pipeline.cpp").read_text(encoding="utf-8")
    assert "struct X1ERoSsboBindingAnalysis" in ir3
    assert "x1e_disable_shared_ro_isam(" in ir3
    assert "x1e_shared_ro_ssbo_slot_safe(" in ir3
    assert 'std::getenv("X1E_DISABLE_SHARED_RO_ISAM")' in ir3
    assert "shared_mem_blocks_isam" in ir3
    assert "eff_max_comp = uses_shared_mem ? 1u : fp32_max_comp_env;" not in ir3

    cabi = (air_dir / "air_to_nir_cabi.cpp").read_text(encoding="utf-8")
    assert "v59-x1e-ro-tex-unroll4-t2-fp32div-mipw-shro+mesa-" in cabi
    assert 'std::getenv("X1E_DISABLE_SHARED_RO_ISAM")' in cabi
    assert '"-noshro"' in cabi

    depth_patch = ROOT / "NativeMetal-depth-frontend.patch"
    subprocess.run(
        ["git", "apply", "--check", str(depth_patch)],
        cwd=frontend_mm.parent,
        check=True,
    )
    subprocess.run(
        ["git", "apply", str(depth_patch)],
        cwd=frontend_mm.parent,
        check=True,
    )
    patch_file = ROOT / "photos" / "frontend.patch"
    subprocess.run(
        ["git", "apply", "--check", str(patch_file)],
        cwd=frontend_mm.parent,
        check=True,
    )
    print("  [PASS] 01_prepared_sources_and_depth_plus_photos_frontend_patches_0_fuzz")


def extract_c_block(source: str, start_marker: str, end_marker: str) -> str:
    s = source.index(start_marker)
    e = source.index(end_marker, s)
    return source[s:e]


def run_unit_sanitizer_tests(
    tmp: Path, frontend_mm: Path, air_dir: Path, sdk: str, sanitizer: str = "asan_ubsan"
) -> None:
    fe = frontend_mm.read_text(encoding="utf-8")
    ir3 = (air_dir / "ir3_pipeline.cpp").read_text(encoding="utf-8")

    # Extract the exact generated helpers from prepared sources so tests cannot drift.
    conc_fn = extract_c_block(
        fe,
        "static inline uint32_t nm_v2_x1e_compile_max_concurrency(",
        "\n#if NM_V2_HAS_AIR_COMPILER",
    )
    # Replace ObjC NSUInteger with unsigned long for pure C++ host harness compilation.
    conc_fn_cpp = re.sub(r"\bNSUInteger\b", "unsigned long", conc_fn)

    isam_helpers = extract_c_block(
        ir3,
        "struct X1ERoSsboBindingAnalysis {",
        "\nvoid promote_readonly_ssbo_can_reorder(",
    )

    if sanitizer == "asan_ubsan":
        san_flags = ["-fsanitize=address,undefined", "-fno-sanitize-recover=all"]
        tag = "02_compile_concurrency_and_shared_ro_isam_unit_asan_ubsan"
    elif sanitizer == "tsan":
        san_flags = ["-fsanitize=thread"]
        tag = "03_compile_concurrency_and_shared_ro_isam_unit_tsan"
    else:
        raise ValueError(f"unsupported sanitizer: {sanitizer}")

    test_cpp = tmp / f"test_p06_unit_{sanitizer}.cpp"
    test_cpp.write_text(
        f"""// SPDX-License-Identifier: MIT
#include "X1EAirCompilerPool.hpp"

#include <atomic>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <thread>
#include <vector>

{conc_fn_cpp}

{isam_helpers}

static uint32_t compute_eff_max_comp(const X1ERoSsboBindingAnalysis &a,
                                     bool has_const_slot,
                                     uint32_t slot,
                                     bool disable_shared_ro_isam,
                                     bool post_unroll,
                                     bool in_loop,
                                     uint32_t fp32_vec4_ro_loads,
                                     uint32_t bit_size) {{
    if (a.has_any_write && (a.has_device_barrier || a.has_global_or_unknown_store)) {{
        return 0u; // early return -> blocked
    }}
    if (!has_const_slot || slot >= 64u || (a.written_ssbo_slots & (1ULL << slot)) != 0ULL) {{
        return 0u; // non-const or written slot -> skipped
    }}
    const bool shared_mem_blocks_isam =
        a.uses_shared_mem &&
        !x1e_shared_ro_ssbo_slot_safe(a, has_const_slot, slot, disable_shared_ro_isam);
    constexpr bool allow_fp32_loop_noshared = true;
    constexpr uint32_t fp32_max_comp_env = 2u;
    if (bit_size <= 16u) return 4u;
    if (bit_size == 32u) {{
        if (post_unroll && allow_fp32_loop_noshared && !shared_mem_blocks_isam &&
            in_loop && fp32_vec4_ro_loads <= 8u) {{
            return 4u;
        }}
        return shared_mem_blocks_isam ? 1u : fp32_max_comp_env;
    }}
    return fp32_max_comp_env;
}}

static void test_compile_concurrency() {{
    // 1. Dynamic default formula: min(max(ncpu / 2, 4), 8).
    assert(nm_v2_x1e_compile_max_concurrency(0u, nullptr) == 4u);
    assert(nm_v2_x1e_compile_max_concurrency(1u, nullptr) == 4u);
    assert(nm_v2_x1e_compile_max_concurrency(4u, nullptr) == 4u);
    assert(nm_v2_x1e_compile_max_concurrency(8u, nullptr) == 4u);
    assert(nm_v2_x1e_compile_max_concurrency(9u, nullptr) == 4u);
    assert(nm_v2_x1e_compile_max_concurrency(10u, nullptr) == 5u);
    assert(nm_v2_x1e_compile_max_concurrency(12u, nullptr) == 6u); // 12-core Oryon -> 6
    assert(nm_v2_x1e_compile_max_concurrency(14u, nullptr) == 7u);
    assert(nm_v2_x1e_compile_max_concurrency(16u, nullptr) == 8u);
    assert(nm_v2_x1e_compile_max_concurrency(24u, nullptr) == 8u);
    assert(nm_v2_x1e_compile_max_concurrency(12u, "") == 6u);

    // 2. Explicit X1E_COMPILE_MAX_CONCURRENCY overrides (including =3 rollback and upper clamp).
    assert(nm_v2_x1e_compile_max_concurrency(12u, "3") == 3u);
    assert(nm_v2_x1e_compile_max_concurrency(12u, "1") == 1u);
    assert(nm_v2_x1e_compile_max_concurrency(12u, "8") == 8u);
    assert(nm_v2_x1e_compile_max_concurrency(12u, "16") == 16u);
    assert(nm_v2_x1e_compile_max_concurrency(12u, "64") == 16u);

    // 3. Invalid / zero overrides fall back safely to dynamic default (never 0 -> no deadlock).
    assert(nm_v2_x1e_compile_max_concurrency(12u, "0") == 6u);
    assert(nm_v2_x1e_compile_max_concurrency(12u, "-3") == 6u);
    assert(nm_v2_x1e_compile_max_concurrency(12u, "abc") == 6u);
    assert(nm_v2_x1e_compile_max_concurrency(12u, "6x") == 6u);

    // 4. AirCompilerPool clamp stays bounded within [1, 8] and tracks 12-core -> 6 and rollback -> 3.
    using Pool = x1e_air_pool::AirCompilerPool<int>;
    assert(Pool::clampWorkerCount(nm_v2_x1e_compile_max_concurrency(12u, nullptr)) == 6u);
    assert(Pool::clampWorkerCount(nm_v2_x1e_compile_max_concurrency(12u, "3")) == 3u);
    assert(Pool::clampWorkerCount(nm_v2_x1e_compile_max_concurrency(12u, "16")) == 8u);

    // 5. Multi-threaded AirCompilerPool lease/release stress at dynamic 12-core concurrency (6 workers).
    struct PoolCtx {{
        std::atomic<int> nextId{{1}};
        std::atomic<int> destroyed{{0}};
    }} ctx;
    auto createFn = [](uint32_t, int **out, void *vctx) -> bool {{
        auto *c = static_cast<PoolCtx *>(vctx);
        *out = new int(c->nextId.fetch_add(1, std::memory_order_relaxed));
        return true;
    }};
    auto destroyFn = [](int *p, void *vctx) {{
        auto *c = static_cast<PoolCtx *>(vctx);
        delete p;
        c->destroyed.fetch_add(1, std::memory_order_relaxed);
    }};
    Pool pool;
    const uint32_t workers = Pool::clampWorkerCount(nm_v2_x1e_compile_max_concurrency(12u, nullptr));
    assert(workers == 6u);
    const bool ok = pool.init(workers, createFn, destroyFn, &ctx);
    assert(ok);
    std::atomic<int> active{{0}};
    std::atomic<int> peakActive{{0}};
    std::vector<std::thread> threads;
    for (int t = 0; t < 12; ++t) {{
        threads.emplace_back([&, t]() {{
            for (int iter = 0; iter < 64; ++iter) {{
                const uint64_t ts = static_cast<uint64_t>(t * 1000 + iter);
                auto lease = pool.acquire(0x43050c01u, ts);
                assert(lease.valid());
                int cur = active.fetch_add(1, std::memory_order_acq_rel) + 1;
                int prev = peakActive.load(std::memory_order_relaxed);
                while (cur > prev && !peakActive.compare_exchange_weak(prev, cur, std::memory_order_relaxed)) {{}}
                assert(cur <= (int)workers);
                active.fetch_sub(1, std::memory_order_acq_rel);
                pool.release(lease, ts + 1ULL, nullptr);
            }}
        }});
    }}
    for (auto &th : threads) th.join();
    pool.shutdown();
    assert(peakActive.load(std::memory_order_acquire) <= (int)workers);
    assert(ctx.destroyed.load(std::memory_order_acquire) == ctx.nextId.load(std::memory_order_acquire) - 1);
    assert(ctx.destroyed.load(std::memory_order_acquire) <= (int)workers);
}}

static void test_shared_mem_ro_ssbo_isam_analysis() {{
    // 1. Emergency switch parser: strict exact "1".
    assert(x1e_disable_shared_ro_isam("1") == true);
    assert(x1e_disable_shared_ro_isam(nullptr) == false);
    assert(x1e_disable_shared_ro_isam("") == false);
    assert(x1e_disable_shared_ro_isam("0") == false);
    assert(x1e_disable_shared_ro_isam("10") == false);
    assert(x1e_disable_shared_ro_isam("true") == false);

    // 2. Tiled SGEMM / Skia Graphite compute kernel:
    //    uses_shared_mem=true (threadgroup tile + threadgroup_barrier), writes slot 2,
    //    reads strictly read-only slots 0 (A) and 1 (B).
    X1ERoSsboBindingAnalysis gemm{{}};
    gemm.uses_shared_mem = true;
    gemm.has_any_write = true;
    gemm.written_ssbo_slots = (1ULL << 2);

    assert(x1e_shared_ro_ssbo_slot_safe(gemm, true, 0u, false) == true);
    assert(x1e_shared_ro_ssbo_slot_safe(gemm, true, 1u, false) == true);
    assert(x1e_shared_ro_ssbo_slot_safe(gemm, true, 2u, false) == false);  // written slot blocked
    assert(x1e_shared_ro_ssbo_slot_safe(gemm, false, 0u, false) == false); // dynamic binding blocked
    assert(x1e_shared_ro_ssbo_slot_safe(gemm, true, 64u, false) == false); // out-of-range slot blocked

    // Verify eff_max_comp recovers float4 inside loops and float2 outside loops for RO slots 0 & 1.
    assert(compute_eff_max_comp(gemm, true, 0u, false, true, true, 4u, 32u) == 4u);
    assert(compute_eff_max_comp(gemm, true, 1u, false, true, false, 2u, 32u) == 2u);
    assert(compute_eff_max_comp(gemm, true, 2u, false, true, true, 4u, 32u) == 0u);

    // 3. Emergency escape switch X1E_DISABLE_SHARED_RO_ISAM=1 restores legacy scalar=1 throttle.
    assert(x1e_shared_ro_ssbo_slot_safe(gemm, true, 0u, true) == false);
    assert(compute_eff_max_comp(gemm, true, 0u, true, true, true, 4u, 32u) == 1u);
    assert(compute_eff_max_comp(gemm, true, 1u, true, true, false, 2u, 32u) == 1u);

    // 4. Atomic write to slot 1 blocks slot 1 while allowing disjoint RO slot 0.
    X1ERoSsboBindingAnalysis atomic_case = gemm;
    atomic_case.written_ssbo_slots |= (1ULL << 1);
    assert(x1e_shared_ro_ssbo_slot_safe(atomic_case, true, 0u, false) == true);
    assert(x1e_shared_ro_ssbo_slot_safe(atomic_case, true, 1u, false) == false);
    assert(compute_eff_max_comp(atomic_case, true, 1u, false, true, true, 2u, 32u) == 0u);

    // 5. Device-scope SSBO/global barrier conservatively blocks ALL slots.
    X1ERoSsboBindingAnalysis barrier_case = gemm;
    barrier_case.has_device_barrier = true;
    assert(x1e_shared_ro_ssbo_slot_safe(barrier_case, true, 0u, false) == false);
    assert(compute_eff_max_comp(barrier_case, true, 0u, false, true, true, 2u, 32u) == 0u);

    // 6. Unknown/dynamic-slot store or raw global store/atomic conservatively blocks ALL slots.
    X1ERoSsboBindingAnalysis unknown_store = gemm;
    unknown_store.has_global_or_unknown_store = true;
    assert(x1e_shared_ro_ssbo_slot_safe(unknown_store, true, 0u, false) == false);
    assert(compute_eff_max_comp(unknown_store, true, 0u, false, true, true, 2u, 32u) == 0u);
}}

int main() {{
    test_compile_concurrency();
    test_shared_mem_ro_ssbo_isam_analysis();
    std::printf("  [PASS] {tag}\\n");
    return 0;
}}
""",
        encoding="utf-8",
    )
    exe = tmp / f"test_p06_unit_{sanitizer}"
    subprocess.run(
        [
            "xcrun",
            "clang++",
            "-std=c++20",
            "-O1",
            "-g",
            "-Wall",
            "-Wextra",
            "-Werror",
            *san_flags,
            "-fno-omit-frame-pointer",
            "-isysroot",
            sdk,
            "-cxx-isystem",
            f"{sdk}/usr/include/c++/v1",
            f"-I{ROOT}",
            str(test_cpp),
            "-o",
            str(exe),
        ],
        check=True,
    )
    subprocess.run([str(exe)], check=True)


def run_syntax_checks(
    tmp: Path,
    src: Path,
    frontend_mm: Path,
    air_dir: Path,
    mesa_src: Path | None,
    mesa_bld: Path | None,
    sdk: str,
) -> None:
    shutil.copy2(ROOT / "X1EAirDigest.hpp", air_dir / "X1EAirDigest.hpp")
    for hdr in (
        "X1EMetalPackCache.hpp",
        "X1EAirCompilerPool.hpp",
        "X1ENpuOffload.hpp",
        "X1EMpsGraphNpuCompiler.hpp",
        "X1EMpsGraphNpuProfile.hpp",
        "X1ESurfaceFence.hpp",
        "X1EThreadgroup.hpp",
        "X1EMipWrite.hpp",
        "X1EFreeWakeup.hpp",
    ):
        shutil.copy2(ROOT / hdr, frontend_mm.parent / hdr)

    subprocess.run(
        [
            "xcrun",
            "clang++",
            "-fsyntax-only",
            "-std=c++20",
            "-fobjc-arc",
            "-Wno-deprecated-declarations",
            "-isysroot",
            sdk,
            "-cxx-isystem",
            f"{sdk}/usr/include/c++/v1",
            f"-F{sdk}/System/Library/PrivateFrameworks",
            f"-I{frontend_mm.parent}",
            f"-I{air_dir}",
            f"-I{src / 'objc/NativeAdrenoMetalV2'}",
            f"-I{src / 'schema/include'}",
            f"-I{src / 'cpp/pm4-a740/include'}",
            f"-I{src / 'cpp/air-to-nir/include'}",
            "-x",
            "objective-c++",
            str(frontend_mm),
        ],
        check=True,
    )
    print("  [PASS] 03_staged_frontend_objcpp_syntax_ok")

    if mesa_src and mesa_bld:
        subprocess.run(
            [
                "xcrun",
                "clang++",
                "-fsyntax-only",
                "-std=c++20",
                "-DNM_AIR_HAS_MESA=1",
                "-DNDEBUG",
                "-DHAVE_FUNC_ATTRIBUTE_PACKED=1",
                "-DUTIL_ARCH_LITTLE_ENDIAN=1",
                "-DUTIL_ARCH_BIG_ENDIAN=0",
                "-DHAVE_PTHREAD=1",
                "-DHAVE_TIMESPEC_GET=1",
                "-DHAVE_STRUCT_TIMESPEC=1",
                "-isysroot",
                sdk,
                "-cxx-isystem",
                f"{sdk}/usr/include/c++/v1",
                f"-I{air_dir}",
                f"-I{src / 'cpp/air-to-nir/include'}",
                f"-I{src / 'cpp/air-to-nir/src'}",
                "-isystem",
                str(mesa_src / "include"),
                "-isystem",
                str(mesa_src / "src"),
                "-isystem",
                str(mesa_src / "src/compiler"),
                "-isystem",
                str(mesa_src / "src/compiler/nir"),
                "-isystem",
                str(mesa_src / "src/freedreno"),
                "-isystem",
                str(mesa_src / "src/freedreno/common"),
                "-isystem",
                str(mesa_src / "src/freedreno/ir3"),
                "-isystem",
                str(mesa_bld / "src"),
                "-isystem",
                str(mesa_bld / "src/compiler"),
                "-isystem",
                str(mesa_bld / "src/compiler/nir"),
                "-isystem",
                str(mesa_bld / "src/freedreno"),
                "-isystem",
                str(mesa_bld / "src/freedreno/common"),
                "-isystem",
                str(mesa_bld / "src/freedreno/ir3"),
                "-isystem",
                str(mesa_bld / "src/freedreno/isa"),
                "-isystem",
                str(mesa_bld / "src/util"),
                str(air_dir / "ir3_pipeline.cpp"),
                str(air_dir / "air_to_nir_cabi.cpp"),
            ],
            check=True,
        )
        print("  [PASS] 04_staged_ir3_pipeline_and_cabi_cpp_syntax_ok")
    else:
        print("  [SKIP] 04_staged_ir3_pipeline_and_cabi_cpp_syntax_ok (Mesa tree not present)")


def main() -> None:
    src, mesa_src, mesa_bld = find_native_metal_root()
    sdk = subprocess.check_output(["xcrun", "--show-sdk-path"], text=True).strip()
    with tempfile.TemporaryDirectory(prefix="nm-p06-test-") as td:
        tmp = Path(td)
        out_fe = tmp / "fe"
        out_air = tmp / "air"
        out_fe.mkdir()
        out_air.mkdir()
        frontend_mm = out_fe / "NativeAdrenoMetalV2.mm"
        subprocess.run(
            [
                sys.executable,
                str(ROOT / "prepare-frontend.py"),
                str(src / "objc/NativeAdrenoMetalV2/NativeAdrenoMetalV2.mm"),
                str(frontend_mm),
            ],
            check=True,
        )
        subprocess.run(
            [
                sys.executable,
                str(ROOT / "prepare-air-sources.py"),
                str(src / "cpp/air-to-nir/src"),
                str(out_air),
            ],
            check=True,
        )
        check_prepared_sources(frontend_mm, out_air)
        run_unit_sanitizer_tests(tmp, frontend_mm, out_air, sdk, sanitizer="asan_ubsan")
        if os.environ.get("X1E_SKIP_TSAN", "0") != "1":
            run_unit_sanitizer_tests(tmp, frontend_mm, out_air, sdk, sanitizer="tsan")
        run_syntax_checks(tmp, src, frontend_mm, out_air, mesa_src, mesa_bld, sdk)
    print("ALL_COMPILE_CONCURRENCY_AND_ISAM_RO_TESTS_PASSED")


if __name__ == "__main__":
    main()
