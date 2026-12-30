/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * X1EVideoEffectsPipeline.h: Async CPU-only Vision person segmentation + pure standard
 * Mac2/Common2 Metal Compute video effects pipeline (Portrait Blur, Studio Lighting,
 * Background Replacement, and 8 depth-layered Reaction effects).
 */
#ifndef X1E_VIDEO_EFFECTS_PIPELINE_H
#define X1E_VIDEO_EFFECTS_PIPELINE_H

#import <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>

#import "X1EVideoEffectsState.h"

NS_ASSUME_NONNULL_BEGIN

@interface X1EVideoEffectsPipeline : NSObject

/*
 * Initialize the pipeline loading precompiled default.metallib from the main bundle / class bundle.
 * Returns nil cleanly if Metal or default.metallib cannot be initialized (caller degrades to passthrough).
 */
- (nullable instancetype)init;

/*
 * Initialize loading a precompiled metallib from an explicit path (used by standalone host tests).
 */
- (nullable instancetype)initWithMetallibPath:(nullable NSString *)metallibPath;

/*
 * Process srcPb into dstPb according to snapshot at nowSeconds.
 * - Never blocks on Vision segmentation (single-flight background queue reuses latest ready mask).
 * - Supports both '420v' (R8Unorm + RG8Unorm) and 'BGRA' (BGRA8Unorm) formats.
 * - Returns YES on success; returns NO on any allocation/Metal failure so caller emits untouched srcPb.
 */
- (BOOL)processSourcePixelBuffer:(CVPixelBufferRef)srcPb
           intoOutputPixelBuffer:(CVPixelBufferRef)dstPb
                        snapshot:(const X1EVideoEffectsSnapshot *)snapshot
                      nowSeconds:(double)nowSeconds;

/* Reset temporal EMA mask state (thread-safe; call on stream stop/restart or shutter close). */
- (void)resetTemporalState;

/* Release full-resolution private working textures (reclaimed automatically on idle or stream stop). */
- (void)releaseWorkingTextures;

/*
 * Explicitly shut down and drain any in-flight async segmentation work safely without deadlocking.
 * Call before releasing the pipeline on stream stop or teardown.
 */
- (void)invalidate;

/* Diagnostic timing metrics (milliseconds, thread-safe reads). */
- (double)lastSegmentationMs;
- (double)lastRenderMs;
- (uint64_t)segmentationFramesCompleted;

/* Host-test helpers for deterministic mask verification & draining async segmentation. */
- (void)setTestMaskData:(const uint8_t *)maskBytes width:(uint32_t)width height:(uint32_t)height;
- (void)clearTestMaskOverride;
- (void)waitForPendingSegmentation;

@end

NS_ASSUME_NONNULL_END

#endif /* X1E_VIDEO_EFFECTS_PIPELINE_H */
