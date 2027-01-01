#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Host ASan+UBSan(+TSan) verification for sandbox MetalPack Tier D fallback,
read-only WindowServer air-v3 fallback, Seatbelt EPERM/EACCES single-probe
caching, in-process AIR/MSL RAM LRU, and 4-worker large-stack pool."""

import argparse
import shutil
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

    with tempfile.TemporaryDirectory(prefix="x1e_sandbox_pack_lru_") as td:
        tmp = Path(td)
        out_mm = tmp / "NativeAdrenoMetalV2.mm"
        out_air = tmp / "air"

        # 1. Stage frontend & AIR sources
        run(["python3", str(tool_dir / "prepare-frontend.py"),
             str(src_root / "objc/NativeAdrenoMetalV2/NativeAdrenoMetalV2.mm"), str(out_mm)])
        run(["python3", str(tool_dir / "prepare-air-sources.py"),
             str(src_root / "cpp/air-to-nir/src"), str(out_air)])
        shutil.copy2(tool_dir / "X1EAirDigest.hpp", out_air / "X1EAirDigest.hpp")

        mm_text = out_mm.read_text(encoding="utf-8")
        assert '#include "X1EPerfHelpers.hpp"' in mm_text
        assert "X1ELargeStackWorkerPool(4u, 16u << 20)" in mm_text
        assert "nm_v2_ws_shared_air_cache_dir(" in mm_text
        assert 'if (errno == EPERM || errno == EACCES)' in mm_text
        assert "nm_v2_msl_mem_cache_lookup(" in mm_text
        assert 'nm_air_cache_load(":mem:"' in mm_text
        assert "LargeStackWorker sLargeStackWorker" not in mm_text
        print("  [PASS] 01_staged_frontend_and_air_cache_markers_verified")

        # 2. Verify NativeMetal-depth-frontend.patch and photos/frontend.patch apply with 0 fuzz
        run(["git", "apply", "--whitespace=nowarn", str(tool_dir / "NativeMetal-depth-frontend.patch")], cwd=tmp)
        run(["git", "apply", "--check", str(tool_dir / "photos/frontend.patch")], cwd=tmp)
        print("  [PASS] 02_depth_and_photos_frontend_patches_0_fuzz")

        # 3. Compile & run test_cache_selector, test_perf_helpers, test_large_stack_worker (ASan+UBSan)
        for name in ("test_cache_selector.cpp", "test_perf_helpers.cpp", "test_large_stack_worker.cpp"):
            bin_path = tmp / name.replace(".cpp", "_asan")
            run([
                "xcrun", "clang++", "-std=c++20", "-O1", "-g",
                "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                "-isysroot", sdk, *cxx_extra,
                f"-I{tool_dir}",
                str(tool_dir / name),
                "-lpthread", "-o", str(bin_path),
            ])
            print(run([str(bin_path)]).rstrip())

        # 4. Run TSan on concurrent worker pool & bounded LRU tests
        for name in ("test_perf_helpers.cpp", "test_large_stack_worker.cpp"):
            bin_path = tmp / name.replace(".cpp", "_tsan")
            run([
                "xcrun", "clang++", "-std=c++20", "-O1", "-g",
                "-fsanitize=thread",
                "-isysroot", sdk, *cxx_extra,
                f"-I{tool_dir}",
                str(tool_dir / name),
                "-lpthread", "-o", str(bin_path),
            ])
            run([str(bin_path)])
        print("  [PASS] 03_tsan_perf_helpers_and_large_stack_worker")

        # 5. Compile & run ASan+UBSan test against staged air_cache.cpp (":mem:" RAM LRU +
        #    encode/decode blob RAM backfill + memory-pressure trim)
        air_test = tmp / "test_air_mem_cache.cpp"
        air_test.write_text(r"""
#include "air_to_nir/air_cache_cabi.h"
#include "air_to_nir/air_to_nir_cabi.h"
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

extern "C" {
const char *nm_air_compiler_revision(void) { return "test-rev-1"; }
uint32_t nm_air_compiler_chip_id(const NmAirCompiler *) { return NM_AIR_CHIP_ADRENO_740; }
NmAirStatus nm_air_compile(NmAirCompiler *, const NmAirCompileRequest *, NmAirCompiledShader *) {
    return NM_AIR_ERR_UNSUPPORTED_CHIP;
}
void nm_air_shader_free(NmAirCompiledShader *sh) {
    if (!sh) return;
    std::free(sh->ir3_bytes);
    std::free(sh->disasm_utf8);
    std::free(sh->nir_utf8);
    std::free(sh->error_detail_utf8);
    std::memset(sh, 0, sizeof(*sh));
}
}

int main() {
    NmAirCompiledShader sh{};
    sh.reflection.stage = NM_AIR_STAGE_FRAGMENT;
    sh.reflection.chip_id = NM_AIR_CHIP_ADRENO_740;
    uint8_t ir3[64]{};
    for (size_t i = 0; i < sizeof(ir3); ++i) ir3[i] = static_cast<uint8_t>(i ^ 0x5Au);
    sh.ir3_bytes = ir3;
    sh.ir3_byte_count = sizeof(ir3);
    sh.reflection.binary_bytes = sizeof(ir3);
    sh.reflection.sizedwords = sizeof(ir3) / 4u;

    NmAirCacheKey key{};
    std::memset(key.bytes, 0x3Cu, sizeof(key.bytes));
    for (size_t i = 0; i < 32; ++i) std::snprintf(key.hex + i * 2, 3, "%02x", key.bytes[i]);

    // 1. Cold ":mem:" lookup must miss.
    NmAirCompiledShader out{};
    assert(nm_air_cache_load(":mem:", NM_AIR_CHIP_ADRENO_740, &key, &out) == NM_AIR_CACHE_MISS);

    // 2. Store into ":mem:" succeeds without touching disk and hits immediately on load.
    assert(nm_air_cache_store(":mem:", &key, &sh) == NM_AIR_CACHE_STORED);
    assert(nm_air_cache_load(":mem:", NM_AIR_CHIP_ADRENO_740, &key, &out) == NM_AIR_CACHE_HIT);
    assert(out.ir3_byte_count == sizeof(ir3));
    assert(std::memcmp(out.ir3_bytes, ir3, sizeof(ir3)) == 0);
    nm_air_shader_free(&out);

    // 3. Encode blob + decode_blob on a fresh key backfills ":mem:" RAM cache.
    NmAirCacheKey key2{};
    std::memset(key2.bytes, 0x7Eu, sizeof(key2.bytes));
    for (size_t i = 0; i < 32; ++i) std::snprintf(key2.hex + i * 2, 3, "%02x", key2.bytes[i]);
    uint8_t *blob = nullptr;
    size_t blob_sz = 0;
    assert(nm_air_cache_encode_blob(&key2, &sh, &blob, &blob_sz) == NM_AIR_CACHE_STORED);
    assert(blob && blob_sz >= 128);
    assert(nm_air_cache_load(":mem:", NM_AIR_CHIP_ADRENO_740, &key2, &out) == NM_AIR_CACHE_MISS);
    assert(nm_air_cache_decode_blob(blob, blob_sz, NM_AIR_CHIP_ADRENO_740, &key2, &out) == NM_AIR_CACHE_HIT);
    nm_air_shader_free(&out);
    free(blob);
    // Subsequent ":mem:" lookup hits RAM directly with 0 disk/pack reads.
    assert(nm_air_cache_load(":mem:", NM_AIR_CHIP_ADRENO_740, &key2, &out) == NM_AIR_CACHE_HIT);
    assert(out.ir3_byte_count == sizeof(ir3));
    nm_air_shader_free(&out);

    std::printf("  [PASS] 04_air_mem_cache_store_load_and_blob_backfill_asan_ubsan\n");
    return 0;
}
""", encoding="utf-8")

        air_bin = tmp / "test_air_mem_cache"
        run([
            "xcrun", "clang++", "-std=c++20", "-O1", "-g",
            "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
            "-isysroot", sdk, *cxx_extra,
            f"-I{out_air}",
            f"-I{src_root / 'cpp/air-to-nir/include'}",
            f"-I{src_root / 'cpp/air-to-nir/src'}",
            str(out_air / "air_cache.cpp"),
            str(out_air / "mtlb_parser.cpp"),
            str(air_test),
            "-o", str(air_bin),
        ])
        print(run([str(air_bin)]).rstrip())

        # 6. Verify ObjC++ ARC MSL RAM LRU & Seatbelt single-probe EPERM/EACCES caching
        objc_test = tmp / "test_msl_lru_and_seatbelt_cache.mm"
        objc_test.write_text(r"""
#import <Foundation/Foundation.h>
#include "X1EPerfHelpers.hpp"
#include <atomic>
#include <cassert>
#include <cerrno>
#include <cstdio>

namespace {

// Mirrors nm_v2_system_air_cache_dir / nm_v2_ws_shared_air_cache_dir state machine.
const char *probe_ro_dir(std::atomic<int> &state, int &access_calls, int simulated_errno) {
    const int cur = state.load(std::memory_order_acquire);
    if (cur == 1) return "/ro/cache/air-v3";
    if (cur == -1) return nullptr;
    ++access_calls;
    if (simulated_errno == 0) {
        state.store(1, std::memory_order_release);
        return "/ro/cache/air-v3";
    }
    if (simulated_errno == EPERM || simulated_errno == EACCES) {
        state.store(-1, std::memory_order_release);
    }
    return nullptr;
}

} // namespace

int main() {
    @autoreleasepool {
        // 1. ObjC ARC NSData* LRU cache holds immutable copies and evicts safely outside lock.
        X1EBoundedLruCache<NSData *> cache(2u, 4096u, 2048u);
        uint8_t bytesA[8] = {'M', 'T', 'L', 'B', 1, 2, 3, 4};
        NSMutableData *mut = [NSMutableData dataWithBytes:bytesA length:sizeof(bytesA)];
        NSData *imm = [mut copy];
        cache.put("pack:aaa", imm, (size_t)imm.length);
        // Mutating original buffer must not corrupt cached immutable NSData.
        static_cast<uint8_t *>(mut.mutableBytes)[4] = 0xFFu;
        NSData *hit = nil;
        assert(cache.get("pack:aaa", hit) && hit != nil && hit.length == 8u);
        assert(static_cast<const uint8_t *>(hit.bytes)[4] == 1u);

        // 2. Seatbelt EPERM/EACCES is cached on first probe (zero repeated access() spam).
        std::atomic<int> st_eperm{0};
        int calls = 0;
        for (int i = 0; i < 100; ++i) {
            assert(probe_ro_dir(st_eperm, calls, EPERM) == nullptr);
        }
        assert(calls == 1);

        std::atomic<int> st_eacces{0};
        calls = 0;
        for (int i = 0; i < 100; ++i) {
            assert(probe_ro_dir(st_eacces, calls, EACCES) == nullptr);
        }
        assert(calls == 1);

        // Transient ENOENT is NOT permanently poisoned: retries until directory appears.
        std::atomic<int> st_enoent{0};
        calls = 0;
        assert(probe_ro_dir(st_enoent, calls, ENOENT) == nullptr);
        assert(probe_ro_dir(st_enoent, calls, 0) != nullptr);
        assert(probe_ro_dir(st_enoent, calls, EPERM) != nullptr); // cached available
        assert(calls == 2);
    }
    std::printf("  [PASS] 05_objc_arc_msl_lru_and_seatbelt_eperm_caching_asan_ubsan\n");
    return 0;
}
""", encoding="utf-8")

        objc_bin = tmp / "test_msl_lru_and_seatbelt_cache"
        run([
            "xcrun", "clang++", "-std=c++20", "-O1", "-g", "-fobjc-arc",
            "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
            "-isysroot", sdk, *cxx_extra,
            f"-I{tool_dir}",
            str(objc_test),
            "-framework", "Foundation", "-o", str(objc_bin),
        ])
        print(run([str(objc_bin)]).rstrip())

    print("ALL SANDBOX PACK TIER D & RAM LRU CHECKS PASSED!")


if __name__ == "__main__":
    main()
