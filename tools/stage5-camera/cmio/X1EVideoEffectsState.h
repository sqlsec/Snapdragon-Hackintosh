/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * X1EVideoEffectsState.h: Native CoreMediaIO CMIOExtension stream-side video effects
 * protocol constants, thread-safe property state machine, and active reaction queue.
 *
 * All property key strings and reaction type strings are empirically verified against
 * macOS 27.3 (26C62) CoreMediaIO.framework and AVFCapture.framework runtime exports.
 */
#ifndef X1E_VIDEO_EFFECTS_STATE_H
#define X1E_VIDEO_EFFECTS_STATE_H

#import <CoreMedia/CoreMedia.h>
#import <CoreMediaIO/CoreMediaIO.h>
#import <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

NS_ASSUME_NONNULL_BEGIN

/* Standard CoreMediaIO CMIOExtensionPropertyStream* string keys (verified on 26C62). */
extern CMIOExtensionProperty const kX1ECmioPropPortraitEffectEnabled;
extern CMIOExtensionProperty const kX1ECmioPropPortraitEffectActive;
extern CMIOExtensionProperty const kX1ECmioPropPortraitEffectAperture;
extern CMIOExtensionProperty const kX1ECmioPropStudioLightingEnabled;
extern CMIOExtensionProperty const kX1ECmioPropStudioLightingActive;
extern CMIOExtensionProperty const kX1ECmioPropStudioLightingIntensity;
extern CMIOExtensionProperty const kX1ECmioPropBackgroundReplacementEnabled;
extern CMIOExtensionProperty const kX1ECmioPropBackgroundReplacementActive;
extern CMIOExtensionProperty const kX1ECmioPropBackgroundReplacementPixelBuffer;
extern CMIOExtensionProperty const kX1ECmioPropReactionEffectsEnabled;
extern CMIOExtensionProperty const kX1ECmioPropReactionEffectsActive;
extern CMIOExtensionProperty const kX1ECmioPropGesturesEnabled;
extern CMIOExtensionProperty const kX1ECmioPropSuppressedGesturesEnabled;
extern CMIOExtensionProperty const kX1ECmioPropReactionsInProgress;
extern CMIOExtensionProperty const kX1ECmioPropSuppressedGesture;
extern CMIOExtensionProperty const kX1ECmioPropSuppressVideoEffects;

/* Standard AVCaptureReactionType wire string values (verified on 26C62). */
extern NSString *const kX1EReactionTypeThumbsUp;
extern NSString *const kX1EReactionTypeThumbsDown;
extern NSString *const kX1EReactionTypeBalloons;
extern NSString *const kX1EReactionTypeHeart;
extern NSString *const kX1EReactionTypeFireworks;
extern NSString *const kX1EReactionTypeRain;
extern NSString *const kX1EReactionTypeConfetti;
extern NSString *const kX1EReactionTypeLasers;

typedef enum : uint32_t {
    X1EReactionKindNone       = 0u,
    X1EReactionKindThumbsUp   = 1u,
    X1EReactionKindThumbsDown = 2u,
    X1EReactionKindBalloons   = 3u,
    X1EReactionKindHeart      = 4u,
    X1EReactionKindFireworks  = 5u,
    X1EReactionKindRain       = 6u,
    X1EReactionKindConfetti   = 7u,
    X1EReactionKindLasers     = 8u,
} X1EReactionKind;

enum {
    X1E_MAX_ACTIVE_REACTIONS = 8,
};

#define X1E_PORTRAIT_APERTURE_MIN     1.4f
#define X1E_PORTRAIT_APERTURE_MAX     16.0f
#define X1E_PORTRAIT_APERTURE_DEFAULT 4.5f

#define X1E_STUDIO_LIGHT_MIN          0.0f
#define X1E_STUDIO_LIGHT_MAX          1.0f
#define X1E_STUDIO_LIGHT_DEFAULT      0.5f

#define X1E_REACTION_DEFAULT_DURATION 3.2

typedef struct {
    X1EReactionKind kind;
    uint32_t seed;
    double startSeconds;
    double durationSeconds;
} X1EActiveReaction;

typedef struct {
    bool portraitEnabled;
    bool portraitActive;
    float portraitAperture;

    bool studioLightEnabled;
    bool studioLightActive;
    float studioLightIntensity;

    bool backgroundReplacementEnabled;
    bool backgroundReplacementActive;
    CVPixelBufferRef _Nullable backgroundPixelBuffer; /* Retained; release with x1eVideoEffectsSnapshotRelease() */

    bool reactionEffectsEnabled;
    bool reactionEffectsActive;
    bool gesturesEnabled;
    bool suppressedGesturesEnabled;

    bool suppressVideoEffects;

    uint32_t activeReactionCount;
    X1EActiveReaction activeReactions[X1E_MAX_ACTIVE_REACTIONS];
} X1EVideoEffectsSnapshot;

static inline bool x1eVideoEffectsNeedsProcessing(const X1EVideoEffectsSnapshot * _Nullable snap)
{
    if (!snap || snap->suppressVideoEffects) return false;
    if (snap->portraitActive || snap->studioLightActive || snap->backgroundReplacementActive) return true;
    if (snap->reactionEffectsActive && snap->activeReactionCount > 0u) return true;
    return false;
}

static inline void x1eVideoEffectsSnapshotRelease(X1EVideoEffectsSnapshot * _Nullable snap)
{
    if (!snap) return;
    if (snap->backgroundPixelBuffer) {
        CVPixelBufferRelease(snap->backgroundPixelBuffer);
        snap->backgroundPixelBuffer = NULL;
    }
}

X1EReactionKind x1eReactionKindFromString(NSString * _Nullable reactionType);
NSString * _Nullable x1eReactionStringFromKind(X1EReactionKind kind);
double x1eReactionDurationForKind(X1EReactionKind kind);
bool x1eVideoEffectsFeatureEnabledByEnv(void);
bool x1eVideoEffectsVerboseLogEnabledByEnv(void);

#ifdef __cplusplus
}
#endif

@interface X1EVideoEffectsState : NSObject

/* Set of all 16 standard CoreMediaIO stream-side video effects property keys. */
+ (NSSet<CMIOExtensionProperty> *)availableProperties;

/* Populate requested effect properties into props (reads thread-safely under lock). */
- (void)fillStreamProperties:(CMIOExtensionStreamProperties *)props
                forRequested:(NSSet<CMIOExtensionProperty> *)requested
                  nowSeconds:(double)nowSeconds;

/* Pre-validate any effect properties present in props without mutating state. */
- (BOOL)validateStreamProperties:(CMIOExtensionStreamProperties *)props
                           error:(NSError * _Nullable * _Nullable)outError;

/*
 * Validate and atomically apply any effect properties present in props.propertiesDictionary.
 * Synchronously recomputes all *Active flags (enabled && !suppressed) and returns in *changedOut
 * every changed property (including derived *Active flags) ready for -[CMIOExtensionStream notifyPropertiesChanged:].
 */
- (BOOL)applyStreamProperties:(CMIOExtensionStreamProperties *)props
                   nowSeconds:(double)nowSeconds
                   changedOut:(NSDictionary<CMIOExtensionProperty, CMIOExtensionPropertyState *> * _Nullable * _Nullable)changedOut
                        error:(NSError * _Nullable * _Nullable)outError;

/*
 * Enqueue one of the 8 standard system reactions. Returns noErr (0) on success or a non-zero
 * OSStatus error code (paramErr / kCMIOHardwareIllegalOperationError) on invalid input.
 * Populates *changedOut with the updated ReactionsInProgress property state when enqueued.
 */
- (int32_t)enqueueReactionEffect:(NSString * _Nullable)reactionType
                      nowSeconds:(double)nowSeconds
                      changedOut:(NSDictionary<CMIOExtensionProperty, CMIOExtensionPropertyState *> * _Nullable * _Nullable)changedOut;

/* Override reaction duration for deterministic unit tests (<= 0 restores per-effect defaults). */
- (void)setReactionDurationOverride:(double)durationSeconds;

/*
 * Prune expired reactions at nowSeconds. If any reaction expired, returns YES and populates
 * *changedOut with the updated ReactionsInProgress property state.
 */
- (BOOL)pruneExpiredReactionsAtSeconds:(double)nowSeconds
                            changedOut:(NSDictionary<CMIOExtensionProperty, CMIOExtensionPropertyState *> * _Nullable * _Nullable)changedOut;

/*
 * Copy a thread-safe snapshot of current state (pruning expired reactions first).
 * If any reaction expired during snapshot, *expiredChangedOut receives the updated ReactionsInProgress.
 * Caller MUST call x1eVideoEffectsSnapshotRelease(outSnapshot) when finished.
 */
- (void)copySnapshotAtSeconds:(double)nowSeconds
                  outSnapshot:(X1EVideoEffectsSnapshot *)outSnapshot
            expiredChangedOut:(NSDictionary<CMIOExtensionProperty, CMIOExtensionPropertyState *> * _Nullable * _Nullable)expiredChangedOut;

@end

NS_ASSUME_NONNULL_END

#endif /* X1E_VIDEO_EFFECTS_STATE_H */
