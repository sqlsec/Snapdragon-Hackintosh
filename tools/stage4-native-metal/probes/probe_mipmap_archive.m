// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// Host/device probe for issues #37 (AppleMetalOpenGLRenderer glGenerateMipmap)
// and #38 (MTLAssetUpgraderD / binary archive slice selection). Prints the
// private Metal answers that select the OpenGL mipmap path and feed
// +[MTLLoader sliceIDForDevice:...], then exercises the public blit mipmap and
// MTLBinaryArchive APIs. Read-only; no driver state is changed.
//
// Build:
//   clang -fobjc-arc -framework Foundation -framework Metal \
//     tools/stage4-native-metal/probes/probe_mipmap_archive.m -o /tmp/probe_mipmap_archive

#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <objc/message.h>
#include <stdio.h>
#include <string.h>

static BOOL respond(id obj, const char *name) {
    return obj && [obj respondsToSelector:sel_registerName(name)];
}

static id sendObj(id obj, const char *name) {
    if (!respond(obj, name)) return nil;
    return ((id (*)(id, SEL))objc_msgSend)(obj, sel_registerName(name));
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

int main(int argc, char **argv) {
    setbuf(stdout, NULL);
    @autoreleasepool {
        if (argc > 1 && strcmp(argv[1], "--help") == 0) {
            puts("usage: probe_mipmap_archive [archive-path]");
            return 0;
        }
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        if (!dev) {
            puts("FAIL: MTLCreateSystemDefaultDevice returned nil");
            return 2;
        }
        printf("device.name=%s\n", dev.name ? dev.name.UTF8String : "(null)");
        printf("device.registryID=%llu\n", (unsigned long long)dev.registryID);
        BOOL ok = NO;
        const BOOL binaryArchives = sendBool(dev, "supportsBinaryArchives", &ok);
        printf("responds.supportsBinaryArchives=%d value=%d\n", ok ? 1 : 0, binaryArchives ? 1 : 0);

        id arch = sendObj(dev, "targetDeviceArchitecture");
        printf("responds.targetDeviceArchitecture=1 value=%s\n", arch ? "non-nil" : "nil");
        if (arch) {
            BOOL cpuOk = NO, subOk = NO, drvOk = NO;
            const uint32_t cpu = sendU32(arch, "cpuType", &cpuOk);
            const uint32_t sub = sendU32(arch, "subType", &subOk);
            const uint64_t drv = sendU64(arch, "driverVersion", &drvOk);
            printf("arch.cpuType%s=0x%08x arch.subType%s=0x%x arch.driverVersion%s=%llu\n",
                   cpuOk ? "" : "(missing)", cpu, subOk ? "" : "(missing)", sub,
                   drvOk ? "" : "(missing)", (unsigned long long)drv);
        }
        /* Do not invoke targetDeviceInfo here: on _MTLDevice it is an
         * IOGPU-backed accessor with a non-object/internal calling convention;
         * merely query selector availability for comparison. */
        printf("responds.targetDeviceInfo=%d\n", respond(dev, "targetDeviceInfo") ? 1 : 0);

        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                      width:64 height:64 mipmapped:YES];
        td.storageMode = MTLStorageModeShared;
        td.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
        if (!tex) {
            puts("FAIL: newTextureWithDescriptor returned nil");
            return 3;
        }
        BOOL canOk = NO;
        const BOOL can = sendBool(tex, "canGenerateMipmapLevels", &canOk);
        printf("texture.mipmapLevelCount=%lu responds.canGenerateMipmapLevels=%d value=%d\n",
               (unsigned long)tex.mipmapLevelCount, canOk ? 1 : 0, can ? 1 : 0);
        id<MTLCommandQueue> queue = [dev newCommandQueue];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
        if (!blit) {
            puts("FAIL: blitCommandEncoder returned nil");
            return 4;
        }
        [blit generateMipmapsForTexture:tex];
        [blit endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        printf("blit.mipmap.status=%ld error=%s\n", (long)cb.status,
               cb.error ? cb.error.localizedDescription.UTF8String : "none");
        if (cb.status == MTLCommandBufferStatusError) return 5;

        NSString *archivePath = (argc > 1 && argv[1][0] != '-')
            ? [NSString stringWithUTF8String:argv[1]]
            : [NSTemporaryDirectory() stringByAppendingPathComponent:@"nmv2-probe-archive.metallibarchive"];
        [[NSFileManager defaultManager] removeItemAtPath:archivePath error:nil];
        MTLBinaryArchiveDescriptor *ad = [[MTLBinaryArchiveDescriptor alloc] init];
        ad.url = nil;
        NSError *err = nil;
        id<MTLBinaryArchive> archive = [dev newBinaryArchiveWithDescriptor:ad error:&err];
        printf("binaryArchive.new=%s error=%s\n", archive ? "ok" : "nil",
               err ? err.localizedDescription.UTF8String : "none");
        if (archive) {
            ad.url = [NSURL fileURLWithPath:archivePath];
            NSError *serializeErr = nil;
            const BOOL serialized = [archive serializeToURL:ad.url error:&serializeErr];
            printf("binaryArchive.serialize=%s error=%s path=%s\n",
                   serialized ? "ok" : "failed",
                   serializeErr ? serializeErr.localizedDescription.UTF8String : "none",
                   archivePath.lastPathComponent.UTF8String);
            [[NSFileManager defaultManager] removeItemAtPath:archivePath error:nil];
        }
        puts("PROBE_DONE");
        return 0;
    }
}
