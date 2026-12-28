// SPDX-License-Identifier: MIT
// Minimal Metal capability/format probe for UX-34 (Photos CAMetalLayer setPixelFormat) and
// UX-35 (Weather VFX runtime thread assertion) / UX-15 (MTLBinaryArchive).
// Read-only: creates one device and queries/catches capabilities, then exits.
//
// Build: clang -fobjc-arc -framework Foundation -framework Metal -framework QuartzCore \
//   tools/stage4-native-metal/probes/metal_caps_probe.m -o /tmp/metal_caps_probe
#import <Foundation/Foundation.h>
#import <CoreImage/CoreImage.h>
#import <CoreVideo/CoreVideo.h>
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#import <objc/message.h>
#include <stdio.h>
#include <string.h>

static BOOL respond(id obj, const char *name) {
    return obj && [obj respondsToSelector:sel_registerName(name)];
}

static id sendObj(id obj, const char *name) {
    return respond(obj, name) ? ((id (*)(id, SEL))objc_msgSend)(obj, sel_registerName(name)) : nil;
}

static BOOL sendBool(id obj, const char *name, BOOL *ok) {
    if (!respond(obj, name)) { *ok = NO; return NO; }
    *ok = YES;
    return ((BOOL (*)(id, SEL))objc_msgSend)(obj, sel_registerName(name));
}

static uint32_t sendU32(id obj, const char *name, BOOL *ok) {
    if (!respond(obj, name)) { *ok = NO; return 0; }
    *ok = YES;
    return ((uint32_t (*)(id, SEL))objc_msgSend)(obj, sel_registerName(name));
}

static uint64_t sendU64(id obj, const char *name, BOOL *ok) {
    if (!respond(obj, name)) { *ok = NO; return 0; }
    *ok = YES;
    return ((uint64_t (*)(id, SEL))objc_msgSend)(obj, sel_registerName(name));
}

int main(void) {
    @autoreleasepool {
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        if (!dev) { puts("FAIL: MTLCreateSystemDefaultDevice returned nil"); return 2; }
        printf("device.name=%s\n", dev.name.UTF8String);
        printf("device.registryID=%llu\n", (unsigned long long)dev.registryID);
        printf("hasUnifiedMemory=%d\n", dev.hasUnifiedMemory ? 1 : 0);
        printf("maxThreadsPerThreadgroup=%lux%lux%lu\n",
               (unsigned long)dev.maxThreadsPerThreadgroup.width,
               (unsigned long)dev.maxThreadsPerThreadgroup.height,
               (unsigned long)dev.maxThreadsPerThreadgroup.depth);
        printf("recommendedMaxWorkingSetSize=%llu\n", (unsigned long long)dev.recommendedMaxWorkingSetSize);
        BOOL ok = NO;
        BOOL xr = sendBool(dev, "supportsExtendedXR10Formats", &ok);
        printf("responds.supportsExtendedXR10Formats=%d value=%d\n", ok ? 1 : 0, xr ? 1 : 0);
        BOOL baOk = NO;
        BOOL ba = sendBool(dev, "supportsBinaryArchives", &baOk);
        printf("responds.supportsBinaryArchives=%d value=%d\n", baOk ? 1 : 0, ba ? 1 : 0);
        id arch = sendObj(dev, "targetDeviceArchitecture");
        printf("targetDeviceArchitecture=%s\n", arch ? "non-nil" : "nil");
        if (arch) {
            BOOL cok = NO, sok = NO, dok = NO;
            uint32_t cpu = sendU32(arch, "cpuType", &cok);
            uint32_t sub = sendU32(arch, "subType", &sok);
            uint64_t drv = sendU64(arch, "driverVersion", &dok);
            printf("arch.cpuType=0x%x arch.subType=0x%x arch.driverVersion=%llu (ok=%d/%d/%d)\n",
                   cpu, sub, (unsigned long long)drv, cok ? 1 : 0, sok ? 1 : 0, dok ? 1 : 0);
        }
        const int fams[] = { 1001, 1002, 1003, 1004, 1005, 1006, 1007, 1008, 1009, 1010,
                             2001, 2002, 3001, 3002, 3003, 5001, 5002 };
        for (unsigned i = 0; i < sizeof(fams) / sizeof(fams[0]); ++i) {
            printf("supportsFamily(%d)=%d\n", fams[i], [dev supportsFamily:(MTLGPUFamily)fams[i]] ? 1 : 0);
        }
        const uint32_t fmts[] = { 80, 552, 554, 550, 115, 10, 70 };
        for (unsigned i = 0; i < sizeof(fmts) / sizeof(fmts[0]); ++i) {
            MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:(MTLPixelFormat)fmts[i]
                                                                                         width:64 height:64 mipmapped:NO];
            d.storageMode = MTLStorageModeShared;
            d.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
            id<MTLTexture> t = [dev newTextureWithDescriptor:d];
            printf("newTexture(pixelFormat=%u)=%s\n", fmts[i], t ? "OK" : "NIL");
        }
        for (NSNumber *v in @[ @80, @552, @554 ]) {
            CAMetalLayer *layer = [CAMetalLayer layer];
            layer.device = dev;
            @try {
                layer.pixelFormat = (MTLPixelFormat)v.unsignedIntegerValue;
                printf("CAMetalLayer.setPixelFormat(%u)=accepted\n", v.unsignedIntValue);
            } @catch (NSException *ex) {
                printf("CAMetalLayer.setPixelFormat(%u)=rejected reason=%s\n", v.unsignedIntValue,
                       ex.reason.UTF8String ?: "unknown");
            }
        }
        NSError *err = nil;
        NSString *src = @"#include <metal_stdlib>\nusing namespace metal;\n"
                        "fragment float4 f() { return float4(0.25, 0.5, 0.75, 1.0); }\n";
        id<MTLLibrary> lib = [dev newLibraryWithSource:src options:nil error:&err];
        printf("newLibraryWithSource=%s error=%s\n", lib ? "OK" : "NIL",
               err ? err.localizedDescription.UTF8String : "none");
        @try {
            CIContext *ci = [CIContext contextWithMTLDevice:dev options:nil];
            CIImage *img = [CIImage imageWithColor:[CIColor colorWithRed:0.25 green:0.5 blue:0.75 alpha:1.0]];
            CVPixelBufferRef pb = NULL;
            NSDictionary *attrs = @{ (id)kCVPixelBufferIOSurfacePropertiesKey : @{},
                                     (id)kCVPixelBufferMetalCompatibilityKey : @YES };
            CVReturn cr = CVPixelBufferCreate(kCFAllocatorDefault, 64, 64, kCVPixelFormatType_32BGRA,
                                              (__bridge CFDictionaryRef)attrs, &pb);
            if (ci && pb && cr == kCVReturnSuccess) {
                [ci render:img toCVPixelBuffer:pb];
                CVPixelBufferLockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
                const uint8_t *p = CVPixelBufferGetBaseAddress(pb);
                size_t pitch = CVPixelBufferGetBytesPerRow(pb);
                const uint8_t *c = p ? p + (32 * pitch) + (32 * 4) : NULL;
                printf("CIContext.render=%s bgra=%u,%u,%u,%u\n", c ? "OK" : "NIL",
                       c ? c[0] : 0, c ? c[1] : 0, c ? c[2] : 0, c ? c[3] : 0);
                CVPixelBufferUnlockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
            } else {
                printf("CIContext.render=FAIL context=%s pb=%s cv=%d\n", ci ? "OK" : "NIL", pb ? "OK" : "NIL", cr);
            }
            if (pb) CVPixelBufferRelease(pb);
        } @catch (NSException *ex) {
            printf("CIContext.render=EXCEPTION %s\n", ex.reason.UTF8String ?: "unknown");
        }
        puts("PROBE_DONE");
    }
    return 0;
}
