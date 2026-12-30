// SPDX-License-Identifier: MIT
// X1E desktop regression. Use temporary surfaces, never the actual framebuffer.
// xcrun clang -O2 -fobjc-arc -framework Foundation -framework IOSurface -framework Metal test_b3a8.m -o test_b3a8
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static NSDictionary *planeInfo(size_t w, size_t h, size_t bpp, size_t offset) {
    const size_t stride = (w * bpp + 63) & ~(size_t)63;
    return @{
        (id)kIOSurfacePlaneWidth : @(w),
        (id)kIOSurfacePlaneHeight : @(h),
        (id)kIOSurfacePlaneBytesPerElement : @(bpp),
        (id)kIOSurfacePlaneBytesPerRow : @(stride),
        (id)kIOSurfacePlaneOffset : @(offset),
        (id)kIOSurfacePlaneSize : @(stride * h)
    };
}

// The red and blue channels traverse 1024 code values in opposite directions.
// A successful texture allocation alone is insufficient: test the attachment too.
static id<MTLRenderPipelineState> makePipeline(id<MTLDevice> device, NSUInteger fmt) {
    NSString *source = @"#include <metal_stdlib>\n"
                        "using namespace metal;\n"
                        "vertex float4 x1e_vertex(uint i [[vertex_id]]) { "
                        "float2 p[] = {float2(-1,-1),float2(3,-1),float2(-1,3)}; "
                        "return float4(p[i],0,1); }\n"
                        "fragment float4 x1e_color(float4 p [[position]]) { uint u=uint(p.x)&1023u; return "
                        "float4(float(u)/1023.0,0.5,float(1023u-u)/1023.0,1.0); }\n";
    NSError *err = nil;
    id<MTLLibrary> lib = [device newLibraryWithSource:source options:nil error:&err];
    if (!lib) {
        fprintf(stderr, "shader failed: %s\n", err.localizedDescription.UTF8String);
        return nil;
    }
    MTLRenderPipelineDescriptor *p = [MTLRenderPipelineDescriptor new];
    p.vertexFunction = [lib newFunctionWithName:@"x1e_vertex"];
    p.fragmentFunction = [lib newFunctionWithName:@"x1e_color"];
    p.colorAttachments[0].pixelFormat = (MTLPixelFormat)fmt;
    id<MTLRenderPipelineState> pso = [device newRenderPipelineStateWithDescriptor:p error:&err];
    if (!pso)
        fprintf(stderr, "pipeline failed fmt=%lu: %s\n", (unsigned long)fmt,
                err.localizedDescription.UTF8String);
    return pso;
}

static int run(id<MTLDevice> device, id<MTLCommandQueue> queue, size_t w, size_t h, NSUInteger fmt) {
    size_t rgbPitch = (4 * w + 63) & ~(size_t)63;
    size_t alphaPitch = (w + 63) & ~(size_t)63;
    size_t second = rgbPitch * h;
    size_t total = second + alphaPitch * h;
    NSDictionary *params = @{
        (id)kIOSurfaceWidth : @(w),
        (id)kIOSurfaceHeight : @(h),
        (id)kIOSurfacePixelFormat : @(0x62336138u),
        (id)kIOSurfaceAllocSize : @(total),
        (id)kIOSurfacePlaneInfo : @[ planeInfo(w, h, 4, 0), planeInfo(w, h, 1, second) ]
    };
    IOSurfaceRef s = IOSurfaceCreate((__bridge CFDictionaryRef)params);
    printf("b3a8 %zux%zu fmt=%lu ", w, h, (unsigned long)fmt);
    if (!s) {
        puts("cannot create IOSurface");
        return 1;
    }
    @try {
        if (IOSurfaceGetPlaneCount(s) != 2 || IOSurfaceGetAllocSize(s) < total ||
            IOSurfaceGetBytesPerRowOfPlane(s, 0) != rgbPitch ||
            IOSurfaceGetBytesPerRowOfPlane(s, 1) != alphaPitch || IOSurfaceGetWidthOfPlane(s, 0) != w ||
            IOSurfaceGetHeightOfPlane(s, 0) != h) {
            puts("unexpected plane layout");
            return 1;
        }
        if (IOSurfaceLock(s, 0, NULL)) {
            puts("lock failed");
            return 1;
        }
        void *base = IOSurfaceGetBaseAddress(s);
        BOOL valid = base && base == IOSurfaceGetBaseAddressOfPlane(s, 0) &&
                     (uint8_t *)base + second == IOSurfaceGetBaseAddressOfPlane(s, 1);
        if (valid)
            memset(base, 0xa5, total);
        IOSurfaceUnlock(s, 0, NULL);
        if (!valid) {
            puts("bad plane offset");
            return 1;
        }
        MTLTextureDescriptor *d =
            [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:(MTLPixelFormat)fmt
                                                               width:w
                                                              height:h
                                                           mipmapped:NO];
        d.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
        d.storageMode = MTLStorageModeManaged;
        if (fmt == 550 && w == 127) {
            MTLTextureDescriptor *ad =
                [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR8Unorm
                                                                   width:w
                                                                  height:h
                                                               mipmapped:NO];
            ad.usage = MTLTextureUsageShaderRead;
            ad.storageMode = d.storageMode;
            id<MTLTexture> mask = [device newTextureWithDescriptor:ad iosurface:s plane:1];
            if (!mask || mask.pixelFormat != MTLPixelFormatR8Unorm) {
                puts("A8 plane not readable as R8");
                return 1;
            }
        }
        id<MTLTexture> tex = [device newTextureWithDescriptor:d iosurface:s plane:0];
        id<MTLRenderPipelineState> pso = makePipeline(device, fmt);
        if (!tex) {
            puts("nil texture");
            return 1;
        }
        if (!pso) {
            puts("nil pipeline");
            return 1;
        }
        if (tex.width != w || tex.height != h || tex.pixelFormat != fmt) {
            puts("bad descriptor");
            return 1;
        }
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = tex;
        rp.colorAttachments[0].loadAction = MTLLoadActionClear;
        rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        rp.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 1.0, 1.0);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
        if (!enc) {
            puts("no render encoder");
            return 1;
        }
        [enc setRenderPipelineState:pso];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        if (cb.status != MTLCommandBufferStatusCompleted || cb.error) {
            puts("render failed");
            return 1;
        }
        if (IOSurfaceLock(s, kIOSurfaceLockReadOnly, NULL)) {
            puts("read lock failed");
            return 1;
        }
        const uint8_t *rgb = IOSurfaceGetBaseAddressOfPlane(s, 0);
        const uint8_t *alpha = IOSurfaceGetBaseAddressOfPlane(s, 1);
        size_t wrong = 0, overlap = 0;
        if (rgb && alpha) {
            for (size_t y = 0; y < h; y++) {
                const uint32_t *row = (const uint32_t *)(rgb + y * rgbPitch);
                for (size_t x = 0; x < w; x++) {
                    uint32_t word = row[x];
                    int red = (word >> 20) & 1023, green = (word >> 10) & 1023, blue = word & 1023;
                    if (red != (int)(x & 1023) || green < 511 || green > 512 ||
                        blue != 1023 - (int)(x & 1023))
                        ++wrong;
                }
            }
            for (size_t i = 0; i < alphaPitch * h; i++)
                if (alpha[i] != 0xa5)
                    ++overlap;
        }
        uint32_t first = 0;
        if (rgb)
            memcpy(&first, rgb, 4);
        IOSurfaceUnlock(s, kIOSurfaceLockReadOnly, NULL);
        printf("first=%08x wrong=%zu/%zu alphaModified=%zu\n", first, wrong, w * h, overlap);
        return !rgb || !alpha || wrong != 0 || overlap != 0;
    } @catch (NSException *e) {
        printf("exception %s\n", e.name.UTF8String);
        return 1;
    } @finally {
        CFRelease(s);
    }
}

// The new mapping must not turn every IOSurface into a format-550 target.
static int wrongSurface(id<MTLDevice> device) {
    NSDictionary *params = @{
        (id)kIOSurfaceWidth : @128,
        (id)kIOSurfaceHeight : @64,
        (id)kIOSurfacePixelFormat : @(0x42475241u),
        (id)kIOSurfaceBytesPerElement : @4,
        (id)kIOSurfaceBytesPerRow : @512
    };
    IOSurfaceRef s = IOSurfaceCreate((__bridge CFDictionaryRef)params);
    if (!s)
        return 1;
    @try {
        MTLTextureDescriptor *d =
            [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                               width:128
                                                              height:64
                                                           mipmapped:NO];
        d.storageMode = MTLStorageModeManaged;
        d.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
        if (![device newTextureWithDescriptor:d iosurface:s plane:0]) {
            puts("BGRA control failed");
            return 1;
        }
        d.pixelFormat = (MTLPixelFormat)550;
        if ([device newTextureWithDescriptor:d iosurface:s plane:0]) {
            puts("accepted unrelated BGRA surface");
            return 1;
        }
        puts("BGRA control ok, unrelated 550 rejected");
        return 0;
    } @finally {
        CFRelease(s);
    }
}

int main(void) {
    @autoreleasepool {
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        id<MTLCommandQueue> q = [dev newCommandQueue];
        if (!dev || !q)
            return 2;
        int failures = wrongSurface(dev);
        for (NSUInteger i = 0; i < 2; i++) {
            for (NSUInteger j = 0; j < 2; j++)
                @autoreleasepool {
                    failures +=
                        run(dev, q, i ? 2944 : 127, i ? 1840 : 64, j ? 550 : MTLPixelFormatBGR10A2Unorm);
                }
        }
        printf("failures=%d\n", failures);
        return failures ? 1 : 0;
    }
}
