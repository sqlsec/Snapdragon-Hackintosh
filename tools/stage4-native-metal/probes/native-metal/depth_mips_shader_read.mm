// SPDX-License-Identifier: MIT
// Adapted from JohnWJ-co's regression in sqlsec/Snapdragon-Hackintosh#106
// https://github.com/sqlsec/Snapdragon-Hackintosh/pull/106#issuecomment-8112564053
// xcrun clang++ -std=c++17 -O2 -fobjc-arc depth_mips_shader_read.mm -framework Metal -framework Foundation -o depth_mips_shader_read
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <initializer_list>

static NSString *const kSource = @R"(
#include <metal_stdlib>
using namespace metal;
struct Args { uint width, mip, slice; };
constexpr sampler s(coord::normalized, filter::nearest, mip_filter::nearest);
kernel void check(depth2d_array<float> d [[texture(0)]],
                  texture2d_array<uint> st [[texture(1)]],
                  device float4 *out [[buffer(0)]],
                  constant Args &a [[buffer(1)]],
                  uint2 p [[thread_position_in_grid]]) {
    float2 uv = (float2(p) + 0.5f) / float(a.width);
    out[p.y * a.width + p.x] = float4(d.read(p, a.slice, a.mip),
        d.sample(s, uv, a.slice, level(a.mip)), st.read(p, a.slice, a.mip).x,
        st.sample(s, uv, a.slice, level(a.mip)).x);
})";

#define REQUIRE(X) do { if (!(X)) { std::printf("FAIL line %d: %s\n", __LINE__, #X); return false; } } while (0)

static bool complete(id<MTLCommandBuffer> cb) {
    [cb commit];
    [cb waitUntilCompleted];
    if (cb.status == MTLCommandBufferStatusCompleted) return true;
    std::printf("command failed, status=%lu code=%ld\n", (unsigned long)cb.status, (long)cb.error.code);
    return false;
}

static bool run(id<MTLDevice> dev, id<MTLCommandQueue> queue,
                id<MTLComputePipelineState> pso, NSUInteger size, NSUInteger layers) {
    auto desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float_Stencil8
                                                                  width:size height:size mipmapped:YES];
    desc.textureType = MTLTextureType2DArray;
    desc.arrayLength = layers;
    desc.storageMode = MTLStorageModePrivate;
    desc.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView;
    id<MTLTexture> tex = [dev newTextureWithDescriptor:desc];
    REQUIRE(tex && tex.mipmapLevelCount == desc.mipmapLevelCount && tex.mipmapLevelCount > 1);
    id<MTLTexture> stencil = [tex newTextureViewWithPixelFormat:MTLPixelFormatX32_Stencil8];
    REQUIRE(stencil && stencil.arrayLength == layers && stencil.mipmapLevelCount == tex.mipmapLevelCount);

    auto depthAt = [](NSUInteger m, NSUInteger l) { return 0.2f + 0.05f * m + 0.013f * l; };
    auto stencilAt = [](NSUInteger m, NSUInteger l) { return (uint32_t)(10 + m + 16 * l); };
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    for (NSUInteger m = 0; m < tex.mipmapLevelCount; ++m) {
        for (NSUInteger l = 0; l < layers; ++l) {
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.depthAttachment.texture = tex;
            rp.depthAttachment.level = m;
            rp.depthAttachment.slice = l;
            rp.depthAttachment.loadAction = MTLLoadActionClear;
            rp.depthAttachment.storeAction = MTLStoreActionStore;
            rp.depthAttachment.clearDepth = depthAt(m, l);
            rp.stencilAttachment.texture = tex;
            rp.stencilAttachment.level = m;
            rp.stencilAttachment.slice = l;
            rp.stencilAttachment.loadAction = MTLLoadActionClear;
            rp.stencilAttachment.storeAction = MTLStoreActionStore;
            rp.stencilAttachment.clearStencil = stencilAt(m, l);
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
            REQUIRE(enc);
            [enc endEncoding];
        }
    }
    REQUIRE(complete(cb));

    for (NSUInteger m = 0; m < tex.mipmapLevelCount; ++m) {
        for (NSUInteger l = 0; l < layers; ++l) {
            const uint32_t w = MAX(1u, (uint32_t)size >> m);
            const uint32_t args[] = {w, (uint32_t)m, (uint32_t)l};
            id<MTLBuffer> out = [dev newBufferWithLength:w*w*4*sizeof(float) options:MTLResourceStorageModeShared];
            REQUIRE(out && out.contents);
            cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
            REQUIRE(enc);
            [enc setComputePipelineState:pso];
            [enc setTexture:tex atIndex:0];
            [enc setTexture:stencil atIndex:1];
            [enc setBuffer:out offset:0 atIndex:0];
            [enc setBytes:args length:sizeof(args) atIndex:1];
            [enc dispatchThreads:MTLSizeMake(w,w,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)];
            [enc endEncoding];
            REQUIRE(complete(cb));
            const float *values = (const float *)out.contents;
            for (uint32_t i = 0; i < w*w; ++i) {
                for (int k = 0; k < 4; ++k) {
                    float ref = k < 2 ? depthAt(m,l) : (float)stencilAt(m,l);
                    float result = values[i*4+k];
                    if (!(std::fabs(result - ref) < 1e-5f)) {
                        std::printf("mip=%lu slice=%lu pixel=%u channel=%d expected=%g got=%g\n",
                                    (unsigned long)m, (unsigned long)l, i, k, ref, result);
                        return false;
                    }
                }
            }
        }
    }
    return true;
}

int main() {
    @autoreleasepool {
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        id<MTLCommandQueue> queue = [dev newCommandQueue];
        if (!dev || !queue) return 2;
        NSError *err = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:kSource options:nil error:&err];
        id<MTLFunction> fn = [lib newFunctionWithName:@"check"];
        if (!fn) { NSLog(@"library or kernel failed: %@", err); return 2; }
        id<MTLComputePipelineState> pso = [dev newComputePipelineStateWithFunction:fn error:&err];
        if (!pso) { NSLog(@"pipeline failed: %@", err); return 2; }
        int failed = 0;
        for (NSUInteger size : {16, 64, 300}) {
            for (NSUInteger layers : {1, 3}) {
                @autoreleasepool {
                    bool ok = run(dev, queue, pso, size, layers);
                    std::printf("D32S8 size=%lu layers=%lu %s\n",
                                (unsigned long)size, (unsigned long)layers, ok ? "PASS" : "FAIL");
                    failed += !ok;
                }
            }
        }
        return failed != 0;
    }
}
