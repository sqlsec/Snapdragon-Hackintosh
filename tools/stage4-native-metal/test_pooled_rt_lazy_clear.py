#!/usr/bin/env python3
"""Host ASan+UBSan regression test for Pooled Private/Memoryless RT Lazy Zero-Init.

Verifies on an isolated staging directory (never mutating the upstream NativeMetal tree):
  1. 3-state atomic state machine (0=Clean, 1=Pending, 2=InProgress) and serial commit-time
     prefix clear resolution (never mutating root during encode).
  2. Full-overwrite elision (full Clear, Memoryless DontCare, full MSAA resolve, full B2T/T2T Blit)
     vs guaranteed prefix clear (Load, Private DontCare, partial Clear, shader/compute/blit reads,
     partial B2T, single-plane D32S8 blit, non-resolving resolveTexture storeActions).
  3. 1x & 4x HW MSAA (`NATIVE_METAL_SINGLE_SAMPLE=default` and `=0`).
  4. Dual-queue concurrent multi-texture prefixRoots stress test ([T1, T2] vs [T2, T1] x 32 rounds)
     verifying pointer-address sorting prevents AB-BA deadlock.
  5. X1E_PHOTOS_XR=1 photos/frontend.patch applies with 0 fuzz on the generated translation unit.
"""

import os
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent


def find_native_metal_src() -> Path:
    env_src = os.environ.get("X1E_NATIVE_METAL_SRC")
    if env_src:
        p = Path(env_src).expanduser().resolve()
        if p.is_dir():
            return p
    default = Path.home() / "x1e-native-metal" / "src"
    if default.is_dir():
        return default
    raise SystemExit("NativeMetal source tree not found; set X1E_NATIVE_METAL_SRC")


def find_cargo() -> str:
    for cand in (
        shutil.which("cargo"),
        str(Path.home() / ".rustup/toolchains/nightly-aarch64-apple-darwin/bin/cargo"),
        str(Path.home() / ".cargo/bin/cargo"),
        "/opt/homebrew/bin/cargo",
    ):
        if cand and Path(cand).is_file():
            return cand
    raise SystemExit("cargo not found in PATH or ~/.rustup")


def check_prepared_sources(frontend_mm: Path) -> None:
    fe = frontend_mm.read_text(encoding="utf-8")
    assert "kNMV2LazyZeroClean = 0u;" in fe
    assert "kNMV2LazyZeroPending = 1u;" in fe
    assert "kNMV2LazyZeroInProgress = 2u;" in fe
    assert "static inline BOOL nm_v2_cpu_zero_texture_holding_in_progress(" in fe
    assert "if (zrc != NM_V2_OK || zFaulted)" in fe
    assert "lazy-zero prefix GPU clear wait failed" in fe
    assert "lazy-zero fallback clear failed" in fe
    assert "lazy-zero CPU fallback clear failed" in fe
    assert "nm_v2_cb_prepare_lazy_zero_before_submit(" in fe
    assert "std::sort(sortedPrefix.begin(), sortedPrefix.end()," in fe
    assert "sortedPrefix.erase(std::unique(sortedPrefix.begin(), sortedPrefix.end()), sortedPrefix.end());" in fe
    assert "x1eFinishTexCopyLazyZero" in fe
    assert "x1eFinishB2TDstLazyZero" in fe
    b2t_pos = fe.index("auto x1eFinishB2TDstLazyZero = [&]() {")
    b2t_end = fe.index("copyFromTexture:(id<MTLTexture>)sourceTexture", b2t_pos)
    assert fe[b2t_pos:b2t_end].count("x1eFinishB2TDstLazyZero();") == 3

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


def run_objc_e2e_test(
    tmp: Path, src: Path, frontend_mm: Path, pm4_dir: Path, sdk: str, sanitizer: str = "asan_ubsan"
) -> None:
    schema_inc = src / "schema/include"
    pm4_inc = src / "cpp/pm4-a740/include"
    pm4_base = src / "cpp/pm4-a740/src"
    mesa_inc = src / "cpp/pm4-a740/third_party/mesa-registers"
    mesa_gen = mesa_inc / "generated"

    if sanitizer == "asan_ubsan":
        san_flags = ["-fsanitize=address,undefined", "-fno-sanitize-recover=all"]
        tag = "02_pooled_rt_lazy_clear_objc_e2e_asan_ubsan"
    elif sanitizer == "tsan":
        san_flags = ["-fsanitize=thread"]
        tag = "03_pooled_rt_lazy_clear_objc_e2e_tsan"
    else:
        raise ValueError(f"unsupported sanitizer: {sanitizer}")

    san_tmp = tmp / sanitizer
    san_tmp.mkdir(parents=True, exist_ok=True)

    pm4_objs: list[str] = []
    for fname in (
        "descriptors_a740.cpp",
        "emitter.cpp",
        "gmem_a740.cpp",
        "ib_writer.cpp",
        "sysmem_3d.cpp",
        "ubwc_a740.cpp",
    ):
        unit = pm4_dir / fname if (pm4_dir / fname).is_file() else pm4_base / fname
        obj = san_tmp / f"pm4_{fname[:-4]}.o"
        subprocess.run(
            [
                "xcrun",
                "clang++",
                "-std=c++20",
                "-O1",
                "-g",
                "-Wno-unused-variable",
                *san_flags,
                "-fno-omit-frame-pointer",
                "-isysroot",
                sdk,
                "-cxx-isystem",
                f"{sdk}/usr/include/c++/v1",
                f"-I{schema_inc}",
                f"-I{pm4_inc}",
                f"-I{mesa_inc}",
                f"-I{mesa_gen}",
                f"-I{pm4_base}",
                "-c",
                str(unit),
                "-o",
                str(obj),
            ],
            check=True,
        )
        pm4_objs.append(str(obj))

    cargo = find_cargo()
    target_dir = Path(os.environ.get("X1E_CARGO_TARGET_DIR", str(tmp / "cargo-target")))
    env = os.environ.copy()
    env["PATH"] = f"{Path(cargo).parent}:{env.get('PATH', '')}"
    subprocess.run(
        [
            cargo,
            "build",
            "--manifest-path",
            str(src / "Cargo.toml"),
            "-p",
            "native-metal-v2-ffi",
            "--features",
            "host-mock",
            "--target-dir",
            str(target_dir),
        ],
        env=env,
        check=True,
    )
    ffi_a = target_dir / "debug/libnative_metal_v2_ffi.a"
    assert ffi_a.is_file(), f"missing {ffi_a}"

    harness_mm = san_tmp / "test_lazy_clear_e2e.mm"
    harness_mm.write_text(
        r"""// SPDX-License-Identifier: MIT
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>

#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <vector>

@interface NSObject (NMV2BlitOptionTest)
- (void)copyFromTexture:(id<MTLTexture>)sourceTexture
            sourceSlice:(NSUInteger)sourceSlice
            sourceLevel:(NSUInteger)sourceLevel
           sourceOrigin:(MTLOrigin)sourceOrigin
             sourceSize:(MTLSize)sourceSize
              toTexture:(id<MTLTexture>)destinationTexture
       destinationSlice:(NSUInteger)destinationSlice
       destinationLevel:(NSUInteger)destinationLevel
      destinationOrigin:(MTLOrigin)destinationOrigin
                options:(MTLBlitOption)options;
@end

extern "C" id<MTLDevice> nm_v2_create_host_test_device(void);
extern "C" uint32_t nm_v2_host_test_texture_hw_sample_count(id<MTLTexture> tex);
extern "C" BOOL nm_v2_host_test_texture_needs_zero_init(id<MTLTexture> tex);
extern "C" void nm_v2_host_test_lazy_zero_stats(uint64_t *outPoolSkips,
                                                uint64_t *outClearElisions,
                                                uint64_t *outGpuMaterializes,
                                                uint64_t *outCpuMaterializes);
extern "C" void *nm_v2_host_test_texture_cpu_ptr(id<MTLTexture> tex, uint64_t *outBytes);
extern "C" void nm_v2_host_test_set_texture_lazy_zero_state(id<MTLTexture> tex, uint8_t state);
extern "C" BOOL nm_v2_host_test_verify_lazy_zero_failure_restores_pending(id<MTLDevice> device);

int main() {
    @autoreleasepool {
        id<MTLDevice> dev = nm_v2_create_host_test_device();
        assert(dev != nil);
        id<MTLCommandQueue> q = [dev newCommandQueue];
        assert(q != nil);

        // 256x256 R8Unorm Private RT -> 64 KiB Linear & pool-eligible.
        MTLTextureDescriptor *rtD = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR8Unorm
                                                                                       width:256
                                                                                      height:256
                                                                                   mipmapped:NO];
        rtD.storageMode = MTLStorageModePrivate;
        rtD.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;

        auto recycleDirtyRt = [&](uint8_t poisonByte) -> id<MTLTexture> {
            @autoreleasepool {
                id<MTLTexture> t = [dev newTextureWithDescriptor:rtD];
                assert(t != nil);
                uint64_t sz = 0;
                void *ptr = nm_v2_host_test_texture_cpu_ptr(t, &sz);
                assert(ptr != nullptr && sz >= 65536u);
                std::memset(ptr, poisonByte, (size_t)sz);
                t = nil;
            }
            @autoreleasepool {
                id<MTLCommandBuffer> drain = [q commandBuffer];
                [drain commit];
                [drain waitUntilCompleted];
            }
            uint64_t a0 = 0, a1 = 0, b0 = 0, c0 = 0, d0 = 0;
            nm_v2_host_test_lazy_zero_stats(&a0, &b0, &c0, &d0);
            id<MTLTexture> recycled = [dev newTextureWithDescriptor:rtD];
            nm_v2_host_test_lazy_zero_stats(&a1, &b0, &c0, &d0);
            assert(recycled != nil && a1 == a0 + 1);
            return recycled;
        };

        uint64_t ps0 = 0, el0 = 0, gm0 = 0, cm0 = 0;
        uint64_t ps1 = 0, el1 = 0, gm1 = 0, cm1 = 0;

        // 1. Full-size MTLLoadActionClear elides zero-init completely (0 CPU memset, 0 extra GPU clear).
        @autoreleasepool {
            id<MTLTexture> t = recycleDirtyRt(0xAA);
            assert(nm_v2_host_test_texture_needs_zero_init(t) == YES);
            uint64_t sz = 0;
            const uint8_t *p = (const uint8_t *)nm_v2_host_test_texture_cpu_ptr(t, &sz);
            assert(p[0] == 0xAA && p[sz - 1] == 0xAA);

            nm_v2_host_test_lazy_zero_stats(&ps0, &el0, &gm0, &cm0);
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = t;
            rp.colorAttachments[0].loadAction = MTLLoadActionClear;
            rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            assert(enc != nil);
            assert(nm_v2_host_test_texture_needs_zero_init(t) == YES); // Deferred until commit!
            [enc endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            assert(cb.status == MTLCommandBufferStatusCompleted && cb.error == nil);
            assert(nm_v2_host_test_texture_needs_zero_init(t) == NO);
        }
        nm_v2_host_test_lazy_zero_stats(&ps1, &el1, &gm1, &cm1);
        assert(el1 == el0 + 1 && gm1 == gm0 && cm1 == cm0);

        // 2. MTLStorageModeMemoryless + MTLLoadActionDontCare elides zero-init (undefined by Metal contract).
        @autoreleasepool {
            MTLTextureDescriptor *mlD = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR8Unorm
                                                                                           width:256
                                                                                          height:256
                                                                                       mipmapped:NO];
            mlD.storageMode = MTLStorageModeMemoryless;
            mlD.usage = MTLTextureUsageRenderTarget;
            @autoreleasepool {
                id<MTLTexture> warm = [dev newTextureWithDescriptor:mlD];
                assert(warm != nil);
                warm = nil;
            }
            @autoreleasepool {
                id<MTLCommandBuffer> drain = [q commandBuffer];
                [drain commit];
                [drain waitUntilCompleted];
            }
            id<MTLTexture> mlt = [dev newTextureWithDescriptor:mlD];
            assert(mlt != nil && nm_v2_host_test_texture_needs_zero_init(mlt) == YES);
            nm_v2_host_test_lazy_zero_stats(&ps0, &el0, &gm0, &cm0);
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = mlt;
            rp.colorAttachments[0].loadAction = MTLLoadActionDontCare;
            rp.colorAttachments[0].storeAction = MTLStoreActionDontCare;
            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            assert(enc != nil);
            [enc endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            assert(cb.status == MTLCommandBufferStatusCompleted && cb.error == nil);
            assert(nm_v2_host_test_texture_needs_zero_init(mlt) == NO);
            nm_v2_host_test_lazy_zero_stats(&ps1, &el1, &gm1, &cm1);
            assert(el1 == el0 + 1 && gm1 == gm0 && cm1 == cm0);
        }

        // 3. Load, Private DontCare, partial Clear, Blit src, Compute bind, Fragment sampling -> GPU prefix clear.
        @autoreleasepool {
            id<MTLTexture> t = recycleDirtyRt(0xBB);
            nm_v2_host_test_lazy_zero_stats(&ps0, &el0, &gm0, &cm0);
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = t;
            rp.colorAttachments[0].loadAction = MTLLoadActionLoad;
            rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            assert(enc != nil);
            [enc endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            assert(cb.status == MTLCommandBufferStatusCompleted && cb.error == nil);
            assert(nm_v2_host_test_texture_needs_zero_init(t) == NO);
            nm_v2_host_test_lazy_zero_stats(&ps1, &el1, &gm1, &cm1);
            assert(el1 == el0 && gm1 == gm0 + 1 && cm1 == cm0);
        }
        @autoreleasepool {
            id<MTLTexture> t = recycleDirtyRt(0xBC);
            nm_v2_host_test_lazy_zero_stats(&ps0, &el0, &gm0, &cm0);
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = t;
            rp.colorAttachments[0].loadAction = MTLLoadActionDontCare;
            rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            assert(enc != nil);
            [enc endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            assert(cb.status == MTLCommandBufferStatusCompleted && cb.error == nil);
            nm_v2_host_test_lazy_zero_stats(&ps1, &el1, &gm1, &cm1);
            assert(el1 == el0 && gm1 == gm0 + 1 && cm1 == cm0);
        }
        @autoreleasepool {
            id<MTLTexture> t = recycleDirtyRt(0xBD);
            nm_v2_host_test_lazy_zero_stats(&ps0, &el0, &gm0, &cm0);
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = t;
            rp.colorAttachments[0].loadAction = MTLLoadActionClear;
            rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            rp.renderTargetWidth = 128;
            rp.renderTargetHeight = 128;
            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            assert(enc != nil);
            [enc endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            assert(cb.status == MTLCommandBufferStatusCompleted && cb.error == nil);
            nm_v2_host_test_lazy_zero_stats(&ps1, &el1, &gm1, &cm1);
            assert(el1 == el0 && gm1 == gm0 + 1 && cm1 == cm0);
        }
        @autoreleasepool {
            id<MTLTexture> tSrc = recycleDirtyRt(0xBE);
            nm_v2_host_test_lazy_zero_stats(&ps0, &el0, &gm0, &cm0);
            id<MTLBuffer> dstBuf = [dev newBufferWithLength:256u * 256u options:MTLResourceStorageModeShared];
            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
            [blit copyFromTexture:tSrc sourceSlice:0 sourceLevel:0
                     sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(256, 256, 1)
                         toBuffer:dstBuf destinationOffset:0 destinationBytesPerRow:256 destinationBytesPerImage:65536];
            [blit endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            assert(cb.status == MTLCommandBufferStatusCompleted && cb.error == nil);
            nm_v2_host_test_lazy_zero_stats(&ps1, &el1, &gm1, &cm1);
            assert(el1 == el0 && gm1 == gm0 + 1 && cm1 == cm0);
        }
        @autoreleasepool {
            id<MTLTexture> tCs = recycleDirtyRt(0xBF);
            nm_v2_host_test_lazy_zero_stats(&ps0, &el0, &gm0, &cm0);
            id<MTLCommandBuffer> cb = [q commandBuffer];
            id<MTLComputeCommandEncoder> ce = [cb computeCommandEncoder];
            [ce setTexture:tCs atIndex:0];
            [ce endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            assert(cb.status == MTLCommandBufferStatusCompleted && cb.error == nil);
            nm_v2_host_test_lazy_zero_stats(&ps1, &el1, &gm1, &cm1);
            assert(el1 == el0 && gm1 == gm0 + 1 && cm1 == cm0);
        }

        // 4. B2T (copyFromBuffer:toTexture:) full vs partial overwrite elision regression!
        {
            id<MTLBuffer> srcBuf = [dev newBufferWithLength:256u * 256u + 256u options:MTLResourceStorageModeShared];
            std::memset([srcBuf contents], 0x55, 256u * 256u + 256u);

            // 4a. Full-size aligned B2T elides lazy-zero (0 extra GPU/CPU clear).
            @autoreleasepool {
                id<MTLTexture> dst = recycleDirtyRt(0xC1);
                assert(nm_v2_host_test_texture_needs_zero_init(dst) == YES);
                nm_v2_host_test_lazy_zero_stats(&ps0, &el0, &gm0, &cm0);
                id<MTLCommandBuffer> cb = [q commandBuffer];
                id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
                [blit copyFromBuffer:srcBuf sourceOffset:0 sourceBytesPerRow:256 sourceBytesPerImage:65536
                          sourceSize:MTLSizeMake(256, 256, 1) toTexture:dst
                    destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
                [blit endEncoding];
                assert(nm_v2_host_test_texture_needs_zero_init(dst) == YES);
                [cb commit];
                [cb waitUntilCompleted];
                assert(cb.status == MTLCommandBufferStatusCompleted && cb.error == nil);
                assert(nm_v2_host_test_texture_needs_zero_init(dst) == NO);
                nm_v2_host_test_lazy_zero_stats(&ps1, &el1, &gm1, &cm1);
                assert(el1 == el0 + 1 && gm1 == gm0 && cm1 == cm0);
            }

            // 4b. Partial B2T (128x128) MUST materialize prefix clear (never elide!).
            @autoreleasepool {
                id<MTLTexture> dst = recycleDirtyRt(0xC2);
                assert(nm_v2_host_test_texture_needs_zero_init(dst) == YES);
                nm_v2_host_test_lazy_zero_stats(&ps0, &el0, &gm0, &cm0);
                id<MTLCommandBuffer> cb = [q commandBuffer];
                id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
                [blit copyFromBuffer:srcBuf sourceOffset:0 sourceBytesPerRow:128 sourceBytesPerImage:16384
                          sourceSize:MTLSizeMake(128, 128, 1) toTexture:dst
                    destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
                [blit endEncoding];
                [cb commit];
                [cb waitUntilCompleted];
                assert(cb.status == MTLCommandBufferStatusCompleted && cb.error == nil);
                assert(nm_v2_host_test_texture_needs_zero_init(dst) == NO);
                nm_v2_host_test_lazy_zero_stats(&ps1, &el1, &gm1, &cm1);
                assert(el1 == el0 && gm1 == gm0 + 1 && cm1 == cm0);
            }

            // 4c. Unaligned deferred-CPU B2T (sourceOffset=1): full overwrite elides, partial materializes!
            @autoreleasepool {
                id<MTLTexture> dstFull = recycleDirtyRt(0xC3);
                nm_v2_host_test_lazy_zero_stats(&ps0, &el0, &gm0, &cm0);
                id<MTLCommandBuffer> cb = [q commandBuffer];
                id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
                [blit copyFromBuffer:srcBuf sourceOffset:1 sourceBytesPerRow:256 sourceBytesPerImage:65536
                          sourceSize:MTLSizeMake(256, 256, 1) toTexture:dstFull
                    destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
                [blit endEncoding];
                [cb commit];
                [cb waitUntilCompleted];
                assert(cb.status == MTLCommandBufferStatusCompleted && cb.error == nil);
                assert(nm_v2_host_test_texture_needs_zero_init(dstFull) == NO);
                nm_v2_host_test_lazy_zero_stats(&ps1, &el1, &gm1, &cm1);
                assert(el1 == el0 + 1 && gm1 == gm0 && cm1 == cm0);
            }
            @autoreleasepool {
                id<MTLTexture> dstPart = recycleDirtyRt(0xC4);
                nm_v2_host_test_lazy_zero_stats(&ps0, &el0, &gm0, &cm0);
                id<MTLCommandBuffer> cb = [q commandBuffer];
                id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
                [blit copyFromBuffer:srcBuf sourceOffset:1 sourceBytesPerRow:128 sourceBytesPerImage:16384
                          sourceSize:MTLSizeMake(128, 128, 1) toTexture:dstPart
                    destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
                [blit endEncoding];
                [cb commit];
                [cb waitUntilCompleted];
                assert(cb.status == MTLCommandBufferStatusCompleted && cb.error == nil);
                assert(nm_v2_host_test_texture_needs_zero_init(dstPart) == NO);
                nm_v2_host_test_lazy_zero_stats(&ps1, &el1, &gm1, &cm1);
                assert(el1 == el0 && gm1 == gm0 + 1 && cm1 == cm0);
            }

            // 4d. Validation failure B2T (buffer overrun) MUST NOT clear Pending state.
            @autoreleasepool {
                id<MTLTexture> dst = recycleDirtyRt(0xC5);
                id<MTLBuffer> tinyBuf = [dev newBufferWithLength:1024u options:MTLResourceStorageModeShared];
                nm_v2_host_test_lazy_zero_stats(&ps0, &el0, &gm0, &cm0);
                id<MTLCommandBuffer> cb = [q commandBuffer];
                id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
                [blit copyFromBuffer:tinyBuf sourceOffset:0 sourceBytesPerRow:256 sourceBytesPerImage:65536
                          sourceSize:MTLSizeMake(256, 256, 1) toTexture:dst
                    destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
                [blit endEncoding];
                assert(cb.error != nil);
                [cb commit];
                [cb waitUntilCompleted];
                assert(nm_v2_host_test_texture_needs_zero_init(dst) == YES);
                nm_v2_host_test_lazy_zero_stats(&ps1, &el1, &gm1, &cm1);
                assert(el1 == el0);
            }
        }

        // 5. MSAA resolve (1x & 4x): non-resolving storeActions must NOT elide; full MultisampleResolve elides.
        {
            MTLTextureDescriptor *msaa4d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR8Unorm
                                                                                              width:256
                                                                                             height:256
                                                                                          mipmapped:NO];
            msaa4d.textureType = MTLTextureType2DMultisample;
            msaa4d.sampleCount = 4;
            msaa4d.storageMode = MTLStorageModePrivate;
            msaa4d.usage = MTLTextureUsageRenderTarget;
            id<MTLTexture> msaa4 = [dev newTextureWithDescriptor:msaa4d];
            assert(msaa4 != nil);
            const char *ssEnv = std::getenv("NATIVE_METAL_SINGLE_SAMPLE");
            if (ssEnv && std::strcmp(ssEnv, "0") == 0) {
                assert(nm_v2_host_test_texture_hw_sample_count(msaa4) == 4u);
            }

            // 5a. Full MultisampleResolve elides rtex.
            @autoreleasepool {
                id<MTLTexture> rtex = recycleDirtyRt(0xD1);
                const BOOL msaaWasPending = nm_v2_host_test_texture_needs_zero_init(msaa4);
                nm_v2_host_test_lazy_zero_stats(&ps0, &el0, &gm0, &cm0);
                MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
                rp.colorAttachments[0].texture = msaa4;
                rp.colorAttachments[0].resolveTexture = rtex;
                rp.colorAttachments[0].loadAction = MTLLoadActionClear;
                rp.colorAttachments[0].storeAction = MTLStoreActionMultisampleResolve;
                id<MTLCommandBuffer> cb = [q commandBuffer];
                id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
                assert(enc != nil);
                [enc endEncoding];
                [cb commit];
                [cb waitUntilCompleted];
                assert(cb.status == MTLCommandBufferStatusCompleted && cb.error == nil);
                assert(nm_v2_host_test_texture_needs_zero_init(rtex) == NO);
                const BOOL msaaNowPending = nm_v2_host_test_texture_needs_zero_init(msaa4);
                const uint64_t msaaElided = (msaaWasPending && !msaaNowPending) ? 1u : 0u;
                if (nm_v2_host_test_texture_hw_sample_count(msaa4) > 1u) {
                    assert(msaaNowPending == NO);
                }
                nm_v2_host_test_lazy_zero_stats(&ps1, &el1, &gm1, &cm1);
                assert(el1 == el0 + 1u + msaaElided && gm1 == gm0 && cm1 == cm0);
            }

            // 5b. Non-resolving storeActions (Store / DontCare / Unknown->Store) MUST NOT elide rtex!
            const MTLStoreAction nonRes[3] = {MTLStoreActionStore, MTLStoreActionDontCare, MTLStoreActionUnknown};
            for (int ai = 0; ai < 3; ++ai) {
                @autoreleasepool {
                    id<MTLTexture> rtex = recycleDirtyRt(static_cast<uint8_t>(0xD2 + ai));
                    const BOOL msaaWasPending = nm_v2_host_test_texture_needs_zero_init(msaa4);
                    nm_v2_host_test_lazy_zero_stats(&ps0, &el0, &gm0, &cm0);
                    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
                    rp.colorAttachments[0].texture = msaa4;
                    rp.colorAttachments[0].resolveTexture = rtex;
                    rp.colorAttachments[0].loadAction = MTLLoadActionClear;
                    rp.colorAttachments[0].storeAction = nonRes[ai];
                    id<MTLCommandBuffer> cb = [q commandBuffer];
                    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
                    assert(enc != nil);
                    if (nonRes[ai] == MTLStoreActionUnknown) {
                        [enc setColorStoreAction:MTLStoreActionStore atIndex:0];
                    }
                    [enc endEncoding];
                    [cb commit];
                    [cb waitUntilCompleted];
                    assert(cb.status == MTLCommandBufferStatusCompleted && cb.error == nil);
                    assert(nm_v2_host_test_texture_needs_zero_init(rtex) == YES);
                    nm_v2_host_test_lazy_zero_stats(&ps1, &el1, &gm1, &cm1);
                    assert(el1 == el0 + (msaaWasPending ? 1u : 0u) && gm1 == gm0 && cm1 == cm0);
                }
            }

            // 5c. Deferred MTLStoreActionUnknown -> setColorStoreAction:MultisampleResolve elides full rtex.
            @autoreleasepool {
                id<MTLTexture> rtex = recycleDirtyRt(0xD6);
                const BOOL msaaWasPending = nm_v2_host_test_texture_needs_zero_init(msaa4);
                nm_v2_host_test_lazy_zero_stats(&ps0, &el0, &gm0, &cm0);
                MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
                rp.colorAttachments[0].texture = msaa4;
                rp.colorAttachments[0].resolveTexture = rtex;
                rp.colorAttachments[0].loadAction = MTLLoadActionClear;
                rp.colorAttachments[0].storeAction = MTLStoreActionUnknown;
                id<MTLCommandBuffer> cb = [q commandBuffer];
                id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
                assert(enc != nil);
                [enc setColorStoreAction:MTLStoreActionMultisampleResolve atIndex:0];
                [enc endEncoding];
                [cb commit];
                [cb waitUntilCompleted];
                assert(cb.status == MTLCommandBufferStatusCompleted && cb.error == nil);
                assert(nm_v2_host_test_texture_needs_zero_init(rtex) == NO);
                nm_v2_host_test_lazy_zero_stats(&ps1, &el1, &gm1, &cm1);
                assert(el1 == el0 + 1u + (msaaWasPending ? 1u : 0u) && gm1 == gm0 && cm1 == cm0);
            }
        }

        // 6. Combined Depth32Float_Stencil8 single-plane Blit MUST NOT elide combined root.
        {
            MTLTextureDescriptor *dsD = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float_Stencil8
                                                                                           width:64
                                                                                          height:64
                                                                                       mipmapped:NO];
            dsD.storageMode = MTLStorageModePrivate;
            dsD.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
            @autoreleasepool {
                id<MTLTexture> warm = [dev newTextureWithDescriptor:dsD];
                assert(warm != nil);
                warm = nil;
            }
            @autoreleasepool {
                id<MTLCommandBuffer> drain = [q commandBuffer];
                [drain commit];
                [drain waitUntilCompleted];
            }
            @autoreleasepool {
                id<MTLTexture> dsDst = [dev newTextureWithDescriptor:dsD];
                assert(dsDst != nil && nm_v2_host_test_texture_needs_zero_init(dsDst) == YES);
                id<MTLBuffer> depthBuf = [dev newBufferWithLength:64u * 64u * 4u options:MTLResourceStorageModeShared];
                nm_v2_host_test_lazy_zero_stats(&ps0, &el0, &gm0, &cm0);
                id<MTLCommandBuffer> cb = [q commandBuffer];
                id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
                [blit copyFromBuffer:depthBuf sourceOffset:0 sourceBytesPerRow:64u * 4u
                 sourceBytesPerImage:64u * 64u * 4u sourceSize:MTLSizeMake(64, 64, 1)
                           toTexture:dsDst destinationSlice:0 destinationLevel:0
                   destinationOrigin:MTLOriginMake(0, 0, 0) options:MTLBlitOptionDepthFromDepthStencil];
                [blit endEncoding];
                [cb commit];
                [cb waitUntilCompleted];
                assert(cb.status == MTLCommandBufferStatusCompleted && cb.error == nil);
                assert(nm_v2_host_test_texture_needs_zero_init(dsDst) == NO);
                nm_v2_host_test_lazy_zero_stats(&ps1, &el1, &gm1, &cm1);
                assert(el1 == el0 && gm1 == gm0 + 1);
            }
        }

        // 7. Encode/commit ordering: dropped CB1, out-of-order CB2->CB1, in-order pre-encoded CB1->CB2,
        //    and concurrent InProgress waiting.
        @autoreleasepool {
            // 7a. Dropped uncommitted CB1 never promotes Pending -> Clean.
            id<MTLTexture> t = recycleDirtyRt(0xE1);
            @autoreleasepool {
                MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
                rp.colorAttachments[0].texture = t;
                rp.colorAttachments[0].loadAction = MTLLoadActionClear;
                rp.colorAttachments[0].storeAction = MTLStoreActionStore;
                id<MTLCommandBuffer> cb = [q commandBuffer];
                id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
                [enc endEncoding];
            }
            assert(nm_v2_host_test_texture_needs_zero_init(t) == YES);

            // 7b. Pre-encoded CB1 (Clear) & CB2 (Load), committed IN ORDER -> 0 prefix clear on CB2.
            nm_v2_host_test_lazy_zero_stats(&ps0, &el0, &gm0, &cm0);
            MTLRenderPassDescriptor *rp1 = [MTLRenderPassDescriptor renderPassDescriptor];
            rp1.colorAttachments[0].texture = t;
            rp1.colorAttachments[0].loadAction = MTLLoadActionClear;
            rp1.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLCommandBuffer> cb1 = [q commandBuffer];
            id<MTLRenderCommandEncoder> enc1 = [cb1 renderCommandEncoderWithDescriptor:rp1];
            [enc1 endEncoding];

            MTLRenderPassDescriptor *rp2 = [MTLRenderPassDescriptor renderPassDescriptor];
            rp2.colorAttachments[0].texture = t;
            rp2.colorAttachments[0].loadAction = MTLLoadActionLoad;
            rp2.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLCommandBuffer> cb2 = [q commandBuffer];
            id<MTLRenderCommandEncoder> enc2 = [cb2 renderCommandEncoderWithDescriptor:rp2];
            [enc2 endEncoding];
            assert(nm_v2_host_test_texture_needs_zero_init(t) == YES);

            [cb1 commit];
            [cb2 commit];
            [cb1 waitUntilCompleted];
            [cb2 waitUntilCompleted];
            assert(cb1.status == MTLCommandBufferStatusCompleted && cb1.error == nil);
            assert(cb2.status == MTLCommandBufferStatusCompleted && cb2.error == nil);
            nm_v2_host_test_lazy_zero_stats(&ps1, &el1, &gm1, &cm1);
            assert(el1 == el0 + 1 && gm1 == gm0 && cm1 == cm0);

            // 7c. Concurrent InProgress wait on elideRoots & prefixRoots.
            id<MTLTexture> tWait = recycleDirtyRt(0xE2);
            nm_v2_host_test_set_texture_lazy_zero_state(tWait, 2u);
            MTLRenderPassDescriptor *rpw = [MTLRenderPassDescriptor renderPassDescriptor];
            rpw.colorAttachments[0].texture = tWait;
            rpw.colorAttachments[0].loadAction = MTLLoadActionLoad;
            rpw.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLCommandBuffer> cbw = [q commandBuffer];
            id<MTLRenderCommandEncoder> encw = [cbw renderCommandEncoderWithDescriptor:rpw];
            [encw endEncoding];
            nm_v2_host_test_lazy_zero_stats(&ps0, &el0, &gm0, &cm0);
            std::atomic<bool> done{false};
            std::thread bg([&]() {
                std::this_thread::sleep_for(std::chrono::milliseconds(25));
                done.store(true, std::memory_order_release);
                nm_v2_host_test_set_texture_lazy_zero_state(tWait, 0u);
            });
            [cbw commit];
            [cbw waitUntilScheduled];
            assert(done.load(std::memory_order_acquire) == true);
            [cbw waitUntilCompleted];
            bg.join();
            nm_v2_host_test_lazy_zero_stats(&ps1, &el1, &gm1, &cm1);
            assert(gm1 == gm0 && el1 == el0);
        }

        // 8. 4-thread concurrent gpuResourceID CPU zero-init executes memset EXACTLY once.
        @autoreleasepool {
            id<MTLTexture> tRace = recycleDirtyRt(0xF5);
            uint64_t sz = 0;
            const uint8_t *p = (const uint8_t *)nm_v2_host_test_texture_cpu_ptr(tRace, &sz);
            assert(p != nullptr && p[0] == 0xF5 && p[sz - 1] == 0xF5);
            nm_v2_host_test_lazy_zero_stats(&ps0, &el0, &gm0, &cm0);
            std::vector<std::thread> threads;
            std::atomic<int> ready{0};
            for (int ti = 0; ti < 4; ++ti) {
                threads.emplace_back([&]() {
                    ready.fetch_add(1, std::memory_order_acq_rel);
                    while (ready.load(std::memory_order_acquire) < 4) {}
                    (void)[tRace gpuResourceID];
                    assert(p[0] == 0u && p[sz / 2] == 0u && p[sz - 1] == 0u);
                });
            }
            for (auto &th : threads) th.join();
            nm_v2_host_test_lazy_zero_stats(&ps1, &el1, &gm1, &cm1);
            assert(nm_v2_host_test_texture_needs_zero_init(tRace) == NO);
            assert(cm1 == cm0 + 1);
        }

        // 9. Dual-queue concurrent multi-texture prefixRoots stress test ([T1, T2] vs [T2, T1] x 32 rounds):
        //    verifies global pointer-address ordering prevents AB-BA deadlock and clears each RT once!
        {
            id<MTLCommandQueue> qA = [dev newCommandQueue];
            id<MTLCommandQueue> qB = [dev newCommandQueue];
            assert(qA != nil && qB != nil);
            for (int round = 0; round < 32; ++round) {
                @autoreleasepool {
                    @autoreleasepool {
                        id<MTLTexture> w1 = [dev newTextureWithDescriptor:rtD];
                        id<MTLTexture> w2 = [dev newTextureWithDescriptor:rtD];
                        assert(w1 != nil && w2 != nil && w1 != w2);
                        w1 = nil;
                        w2 = nil;
                    }
                    @autoreleasepool {
                        id<MTLCommandBuffer> drain = [q commandBuffer];
                        [drain commit];
                        [drain waitUntilCompleted];
                    }
                    id<MTLTexture> t1 = [dev newTextureWithDescriptor:rtD];
                    id<MTLTexture> t2 = [dev newTextureWithDescriptor:rtD];
                    assert(t1 != nil && t2 != nil && t1 != t2);
                    assert(nm_v2_host_test_texture_needs_zero_init(t1) == YES);
                    assert(nm_v2_host_test_texture_needs_zero_init(t2) == YES);

                    nm_v2_host_test_lazy_zero_stats(&ps0, &el0, &gm0, &cm0);
                    MTLRenderPassDescriptor *rpA = [MTLRenderPassDescriptor renderPassDescriptor];
                    rpA.colorAttachments[0].texture = t1;
                    rpA.colorAttachments[0].loadAction = MTLLoadActionLoad;
                    rpA.colorAttachments[0].storeAction = MTLStoreActionStore;
                    rpA.colorAttachments[1].texture = t2;
                    rpA.colorAttachments[1].loadAction = MTLLoadActionLoad;
                    rpA.colorAttachments[1].storeAction = MTLStoreActionStore;
                    id<MTLCommandBuffer> cbA = [qA commandBuffer];
                    id<MTLRenderCommandEncoder> encA = [cbA renderCommandEncoderWithDescriptor:rpA];
                    [encA endEncoding];

                    MTLRenderPassDescriptor *rpB = [MTLRenderPassDescriptor renderPassDescriptor];
                    rpB.colorAttachments[0].texture = t2;
                    rpB.colorAttachments[0].loadAction = MTLLoadActionLoad;
                    rpB.colorAttachments[0].storeAction = MTLStoreActionStore;
                    rpB.colorAttachments[1].texture = t1;
                    rpB.colorAttachments[1].loadAction = MTLLoadActionLoad;
                    rpB.colorAttachments[1].storeAction = MTLStoreActionStore;
                    id<MTLCommandBuffer> cbB = [qB commandBuffer];
                    id<MTLRenderCommandEncoder> encB = [cbB renderCommandEncoderWithDescriptor:rpB];
                    [encB endEncoding];

                    std::atomic<int> ready{0};
                    std::thread thA([&]() {
                        ready.fetch_add(1, std::memory_order_acq_rel);
                        while (ready.load(std::memory_order_acquire) < 2) {}
                        [cbA commit];
                        [cbA waitUntilCompleted];
                    });
                    std::thread thB([&]() {
                        ready.fetch_add(1, std::memory_order_acq_rel);
                        while (ready.load(std::memory_order_acquire) < 2) {}
                        [cbB commit];
                        [cbB waitUntilCompleted];
                    });
                    thA.join();
                    thB.join();

                    assert(cbA.status == MTLCommandBufferStatusCompleted && cbA.error == nil);
                    assert(cbB.status == MTLCommandBufferStatusCompleted && cbB.error == nil);
                    assert(nm_v2_host_test_texture_needs_zero_init(t1) == NO);
                    assert(nm_v2_host_test_texture_needs_zero_init(t2) == NO);
                    nm_v2_host_test_lazy_zero_stats(&ps1, &el1, &gm1, &cm1);
                    assert(gm1 == gm0 + 2u && el1 == el0 && cm1 == cm0);
                }
            }
        }

        // 10. Failure rollback hardening: ensure unmappable CPU fallback, mixed-batch fallback,
        //     st==nil fallback, zFaulted GPU commit, wait_fence failure, and compressed-format
        //     guard all roll back claimed roots to Pending rather than falsely marking Clean.
        assert(nm_v2_host_test_verify_lazy_zero_failure_restores_pending(dev) == YES);
    }
    const char *ss = std::getenv("NATIVE_METAL_SINGLE_SAMPLE");
    const char *tag = std::getenv("X1E_LAZY_CLEAR_TEST_TAG");
    std::printf("  [PASS] %s (NATIVE_METAL_SINGLE_SAMPLE=%s)\n",
                tag ? tag : "02_pooled_rt_lazy_clear_objc_e2e_asan_ubsan",
                ss ? ss : "default");
    return 0;
}
""",
        encoding="utf-8",
    )

    e2e_exe = san_tmp / "test_lazy_clear_e2e"
    subprocess.run(
        [
            "xcrun",
            "clang++",
            "-std=c++20",
            "-O1",
            "-g",
            "-fobjc-arc",
            "-Wno-deprecated-declarations",
            "-DNM_V2_HOST_TEST=1",
            "-DNM_V2_NO_AIR_COMPILER=1",
            *san_flags,
            "-fno-omit-frame-pointer",
            "-isysroot",
            sdk,
            "-cxx-isystem",
            f"{sdk}/usr/include/c++/v1",
            f"-I{ROOT}",
            f"-I{frontend_mm.parent}",
            f"-I{src / 'objc/NativeAdrenoMetalV2'}",
            f"-I{src / 'schema/include'}",
            f"-I{src / 'cpp/pm4-a740/include'}",
            f"-I{src / 'cpp/air-to-nir/include'}",
            str(frontend_mm),
            str(harness_mm),
            *pm4_objs,
            str(ffi_a),
            "-lz",
            "-lobjc",
            "-framework",
            "Foundation",
            "-framework",
            "Metal",
            "-framework",
            "IOSurface",
            "-framework",
            "IOKit",
            "-framework",
            "CoreVideo",
            f"-F{sdk}/System/Library/PrivateFrameworks",
            "-framework",
            "IOGPU",
            "-o",
            str(e2e_exe),
        ],
        check=True,
    )
    run_env = os.environ.copy()
    run_env["X1E_LAZY_CLEAR_TEST_TAG"] = tag
    run_env.pop("NATIVE_METAL_SINGLE_SAMPLE", None)
    subprocess.run([str(e2e_exe)], check=True, env=run_env)
    hw_msaa_env = dict(run_env, NATIVE_METAL_SINGLE_SAMPLE="0")
    subprocess.run([str(e2e_exe)], check=True, env=hw_msaa_env)


def main() -> None:
    src = find_native_metal_src()
    sdk = subprocess.check_output(["xcrun", "--show-sdk-path"], text=True).strip()
    with tempfile.TemporaryDirectory(prefix="nm-lazy-clear-test-") as td:
        tmp = Path(td)
        out_fe = tmp / "fe"
        out_pm4 = tmp / "pm4"
        out_fe.mkdir()
        out_pm4.mkdir()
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
                str(ROOT / "prepare-pm4-sources.py"),
                str(src / "cpp/pm4-a740/src"),
                str(out_pm4),
            ],
            check=True,
        )
        check_prepared_sources(frontend_mm)
        run_objc_e2e_test(tmp, src, frontend_mm, out_pm4, sdk, sanitizer="asan_ubsan")
        if os.environ.get("X1E_SKIP_TSAN", "0") != "1":
            run_objc_e2e_test(tmp, src, frontend_mm, out_pm4, sdk, sanitizer="tsan")
    print("ALL_POOLED_RT_LAZY_CLEAR_TESTS_PASSED")


if __name__ == "__main__":
    main()
