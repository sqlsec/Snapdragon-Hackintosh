/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * X1EVideoEffectsState.m: Thread-safe CMIOExtension stream-side video effects state machine.
 */
#import "X1EVideoEffectsState.h"

#include <math.h>
#include <os/lock.h>
#include <stdlib.h>
#include <string.h>

CMIOExtensionProperty const kX1ECmioPropPortraitEffectEnabled              = @"PortraitEffectEnabled";
CMIOExtensionProperty const kX1ECmioPropPortraitEffectActive               = @"PortraitEffectActive";
CMIOExtensionProperty const kX1ECmioPropPortraitEffectAperture             = @"PortraitEffectAperture";
CMIOExtensionProperty const kX1ECmioPropStudioLightingEnabled              = @"StudioLightingEnabled";
CMIOExtensionProperty const kX1ECmioPropStudioLightingActive               = @"StudioLightingActive";
CMIOExtensionProperty const kX1ECmioPropStudioLightingIntensity            = @"StudioLightingIntensity";
CMIOExtensionProperty const kX1ECmioPropBackgroundReplacementEnabled       = @"BackgroundReplacementEnabled";
CMIOExtensionProperty const kX1ECmioPropBackgroundReplacementActive        = @"BackgroundReplacementActive";
CMIOExtensionProperty const kX1ECmioPropBackgroundReplacementPixelBuffer   = @"BackgroundReplacementPixelBuffer";
CMIOExtensionProperty const kX1ECmioPropReactionEffectsEnabled             = @"ReactionEffectsEnabled";
CMIOExtensionProperty const kX1ECmioPropReactionEffectsActive              = @"ReactionEffectsActive";
CMIOExtensionProperty const kX1ECmioPropGesturesEnabled                    = @"GesturesEnabled";
CMIOExtensionProperty const kX1ECmioPropSuppressedGesturesEnabled          = @"SuppressedGesturesEnabled";
CMIOExtensionProperty const kX1ECmioPropReactionsInProgress                = @"ReactionsInProgress";
CMIOExtensionProperty const kX1ECmioPropSuppressedGesture                  = @"SuppressedGesture";
CMIOExtensionProperty const kX1ECmioPropSuppressVideoEffects               = @"SuppressVideoEffects";

NSString *const kX1EReactionTypeThumbsUp   = @"ReactionThumbsUp";
NSString *const kX1EReactionTypeThumbsDown = @"ReactionThumbsDown";
NSString *const kX1EReactionTypeBalloons   = @"ReactionBalloons";
NSString *const kX1EReactionTypeHeart      = @"ReactionHeart";
NSString *const kX1EReactionTypeFireworks  = @"ReactionFireworks";
NSString *const kX1EReactionTypeRain       = @"ReactionRain";
NSString *const kX1EReactionTypeConfetti   = @"ReactionConfetti";
NSString *const kX1EReactionTypeLasers     = @"ReactionLasers";

X1EReactionKind x1eReactionKindFromString(NSString *reactionType)
{
    if (![reactionType isKindOfClass:[NSString class]]) return X1EReactionKindNone;
    if ([reactionType isEqualToString:kX1EReactionTypeThumbsUp])   return X1EReactionKindThumbsUp;
    if ([reactionType isEqualToString:kX1EReactionTypeThumbsDown]) return X1EReactionKindThumbsDown;
    if ([reactionType isEqualToString:kX1EReactionTypeBalloons])   return X1EReactionKindBalloons;
    if ([reactionType isEqualToString:kX1EReactionTypeHeart])      return X1EReactionKindHeart;
    if ([reactionType isEqualToString:kX1EReactionTypeFireworks])  return X1EReactionKindFireworks;
    if ([reactionType isEqualToString:kX1EReactionTypeRain])       return X1EReactionKindRain;
    if ([reactionType isEqualToString:kX1EReactionTypeConfetti])   return X1EReactionKindConfetti;
    if ([reactionType isEqualToString:kX1EReactionTypeLasers])     return X1EReactionKindLasers;
    return X1EReactionKindNone;
}

NSString *x1eReactionStringFromKind(X1EReactionKind kind)
{
    switch (kind) {
        case X1EReactionKindThumbsUp:   return kX1EReactionTypeThumbsUp;
        case X1EReactionKindThumbsDown: return kX1EReactionTypeThumbsDown;
        case X1EReactionKindBalloons:   return kX1EReactionTypeBalloons;
        case X1EReactionKindHeart:      return kX1EReactionTypeHeart;
        case X1EReactionKindFireworks:  return kX1EReactionTypeFireworks;
        case X1EReactionKindRain:       return kX1EReactionTypeRain;
        case X1EReactionKindConfetti:   return kX1EReactionTypeConfetti;
        case X1EReactionKindLasers:     return kX1EReactionTypeLasers;
        case X1EReactionKindNone:
        default:                        return nil;
    }
}

double x1eReactionDurationForKind(X1EReactionKind kind)
{
    switch (kind) {
        case X1EReactionKindBalloons:   return 3.6;
        case X1EReactionKindFireworks:  return 3.5;
        case X1EReactionKindConfetti:   return 3.4;
        case X1EReactionKindRain:       return 3.5;
        case X1EReactionKindLasers:     return 3.2;
        case X1EReactionKindHeart:      return 3.2;
        case X1EReactionKindThumbsUp:   return 3.0;
        case X1EReactionKindThumbsDown: return 3.0;
        case X1EReactionKindNone:
        default:                        return X1E_REACTION_DEFAULT_DURATION;
    }
}

bool x1eVideoEffectsFeatureEnabledByEnv(void)
{
    const char *v = getenv("X1E_CAMERA_VIDEO_EFFECTS");
    if (!v || !v[0]) return true;
    return !(strcmp(v, "0") == 0 || strcasecmp(v, "false") == 0 || strcasecmp(v, "off") == 0);
}

bool x1eVideoEffectsVerboseLogEnabledByEnv(void)
{
    const char *v = getenv("X1E_CAMERA_EFFECTS_LOG");
    if (!v || !v[0]) return false;
    return (strcmp(v, "1") == 0 || strcasecmp(v, "true") == 0 || strcasecmp(v, "on") == 0);
}

static CMIOExtensionPropertyAttributes *x1eWritableAttr(void)
{
    static CMIOExtensionPropertyAttributes *attr = nil;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        attr = [CMIOExtensionPropertyAttributes propertyAttributesWithMinValue:nil
                                                                      maxValue:nil
                                                                   validValues:nil
                                                                      readOnly:NO];
    });
    return attr;
}

static CMIOExtensionPropertyAttributes *x1eApertureAttr(void)
{
    static CMIOExtensionPropertyAttributes *attr = nil;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        attr = [CMIOExtensionPropertyAttributes propertyAttributesWithMinValue:@(X1E_PORTRAIT_APERTURE_MIN)
                                                                      maxValue:@(X1E_PORTRAIT_APERTURE_MAX)
                                                                   validValues:nil
                                                                      readOnly:NO];
    });
    return attr;
}

static CMIOExtensionPropertyAttributes *x1eIntensityAttr(void)
{
    static CMIOExtensionPropertyAttributes *attr = nil;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        attr = [CMIOExtensionPropertyAttributes propertyAttributesWithMinValue:@(X1E_STUDIO_LIGHT_MIN)
                                                                      maxValue:@(X1E_STUDIO_LIGHT_MAX)
                                                                   validValues:nil
                                                                      readOnly:NO];
    });
    return attr;
}

static CMIOExtensionPropertyState *x1eBoolState(bool v, BOOL readOnly)
{
    return [CMIOExtensionPropertyState propertyStateWithValue:(v ? @YES : @NO)
                                                   attributes:(readOnly
                                                                   ? CMIOExtensionPropertyAttributes.readOnlyPropertyAttribute
                                                                   : x1eWritableAttr())];
}

static CMIOExtensionPropertyState *x1eFloatState(float v, CMIOExtensionPropertyAttributes *attr)
{
    return [CMIOExtensionPropertyState propertyStateWithValue:@(v) attributes:attr];
}

static NSArray<NSDictionary<NSString *, id> *> *x1eBuildReactionsArray(const X1EActiveReaction *list, uint32_t count)
{
    if (count == 0u) return @[];
    NSMutableArray<NSDictionary<NSString *, id> *> *arr = [NSMutableArray arrayWithCapacity:count];
    for (uint32_t i = 0u; i < count; ++i) {
        NSString *rType = x1eReactionStringFromKind(list[i].kind);
        if (!rType) continue;
        /* Matches -[AVCaptureReactionEffectState dictionaryRepresentation] on macOS 27.3 (26C62). */
        [arr addObject:@{
            @"ReactionType" : rType,
            @"StartTime"    : @(list[i].startSeconds),
        }];
    }
    return arr;
}

static bool x1eParseBoolValue(id value, bool *outVal)
{
    if (![value isKindOfClass:[NSNumber class]]) return false;
    *outVal = ([((NSNumber *)value) boolValue] ? true : false);
    return true;
}

static bool x1eParseClampedFloat(id value, float minVal, float maxVal, float *outVal)
{
    if (![value isKindOfClass:[NSNumber class]]) return false;
    const double d = [((NSNumber *)value) doubleValue];
    if (!isfinite(d)) return false;
    float f = (float)d;
    if (f < minVal) f = minVal;
    if (f > maxVal) f = maxVal;
    *outVal = f;
    return true;
}

@implementation X1EVideoEffectsState {
    os_unfair_lock _lock;
    bool _portraitEnabled;
    bool _portraitActive;
    float _portraitAperture;

    bool _studioLightEnabled;
    bool _studioLightActive;
    float _studioLightIntensity;

    bool _backgroundReplacementEnabled;
    bool _backgroundReplacementActive;
    CVPixelBufferRef _backgroundPixelBuffer;

    bool _reactionEffectsEnabled;
    bool _reactionEffectsActive;
    bool _gesturesEnabled;
    bool _suppressedGesturesEnabled;

    bool _suppressVideoEffects;

    uint32_t _activeReactionCount;
    X1EActiveReaction _activeReactions[X1E_MAX_ACTIVE_REACTIONS];
    uint32_t _reactionSeedSeq;
    double _reactionDurationOverride;
}

+ (NSSet<CMIOExtensionProperty> *)availableProperties
{
    static NSSet<CMIOExtensionProperty> *props = nil;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        props = [NSSet setWithObjects:
            kX1ECmioPropPortraitEffectEnabled,
            kX1ECmioPropPortraitEffectActive,
            kX1ECmioPropPortraitEffectAperture,
            kX1ECmioPropStudioLightingEnabled,
            kX1ECmioPropStudioLightingActive,
            kX1ECmioPropStudioLightingIntensity,
            kX1ECmioPropBackgroundReplacementEnabled,
            kX1ECmioPropBackgroundReplacementActive,
            kX1ECmioPropBackgroundReplacementPixelBuffer,
            kX1ECmioPropReactionEffectsEnabled,
            kX1ECmioPropReactionEffectsActive,
            kX1ECmioPropGesturesEnabled,
            kX1ECmioPropSuppressedGesturesEnabled,
            kX1ECmioPropReactionsInProgress,
            kX1ECmioPropSuppressedGesture,
            kX1ECmioPropSuppressVideoEffects,
            nil];
    });
    return props;
}

- (instancetype)init
{
    if (!(self = [super init])) return nil;
    _lock = OS_UNFAIR_LOCK_INIT;
    _portraitAperture = X1E_PORTRAIT_APERTURE_DEFAULT;
    _studioLightIntensity = X1E_STUDIO_LIGHT_DEFAULT;
    _reactionSeedSeq = 1u;
    _reactionDurationOverride = 0.0;
    return self;
}

- (void)dealloc
{
    CVPixelBufferRef oldPb = NULL;
    os_unfair_lock_lock(&_lock);
    oldPb = _backgroundPixelBuffer;
    _backgroundPixelBuffer = NULL;
    os_unfair_lock_unlock(&_lock);
    if (oldPb) CVPixelBufferRelease(oldPb);
}

/* Must be called with _lock held. Returns true if any reaction was removed. */
- (bool)lockedPruneExpiredAt:(double)nowSeconds
{
    bool pruned = false;
    uint32_t outIdx = 0u;
    for (uint32_t i = 0u; i < _activeReactionCount; ++i) {
        const X1EActiveReaction r = _activeReactions[i];
        const double elapsed = nowSeconds - r.startSeconds;
        /* Keep reactions whose elapsed time is within [0, duration); also keep slight negative skew. */
        if (elapsed >= r.durationSeconds) {
            pruned = true;
            continue;
        }
        if (outIdx != i) _activeReactions[outIdx] = r;
        ++outIdx;
    }
    _activeReactionCount = outIdx;
    return pruned;
}

- (void)setReactionDurationOverride:(double)durationSeconds
{
    os_unfair_lock_lock(&_lock);
    _reactionDurationOverride = (durationSeconds > 0.0 && isfinite(durationSeconds)) ? durationSeconds : 0.0;
    os_unfair_lock_unlock(&_lock);
}

- (void)fillStreamProperties:(CMIOExtensionStreamProperties *)props
                forRequested:(NSSet<CMIOExtensionProperty> *)requested
                  nowSeconds:(double)nowSeconds
{
    if (!props || !requested || requested.count == 0u) return;

    X1EVideoEffectsSnapshot snap;
    memset(&snap, 0, sizeof(snap));

    os_unfair_lock_lock(&_lock);
    (void)[self lockedPruneExpiredAt:nowSeconds];
    snap.portraitEnabled = _portraitEnabled;
    snap.portraitActive = _portraitActive;
    snap.portraitAperture = _portraitAperture;
    snap.studioLightEnabled = _studioLightEnabled;
    snap.studioLightActive = _studioLightActive;
    snap.studioLightIntensity = _studioLightIntensity;
    snap.backgroundReplacementEnabled = _backgroundReplacementEnabled;
    snap.backgroundReplacementActive = _backgroundReplacementActive;
    if (_backgroundPixelBuffer) snap.backgroundPixelBuffer = CVPixelBufferRetain(_backgroundPixelBuffer);
    snap.reactionEffectsEnabled = _reactionEffectsEnabled;
    snap.reactionEffectsActive = _reactionEffectsActive;
    snap.gesturesEnabled = _gesturesEnabled;
    snap.suppressedGesturesEnabled = _suppressedGesturesEnabled;
    snap.suppressVideoEffects = _suppressVideoEffects;
    snap.activeReactionCount = _activeReactionCount;
    if (_activeReactionCount > 0u) {
        memcpy(snap.activeReactions, _activeReactions, sizeof(X1EActiveReaction) * _activeReactionCount);
    }
    os_unfair_lock_unlock(&_lock);

    if ([requested containsObject:kX1ECmioPropPortraitEffectEnabled]) {
        [props setPropertyState:x1eBoolState(snap.portraitEnabled, NO) forProperty:kX1ECmioPropPortraitEffectEnabled];
    }
    if ([requested containsObject:kX1ECmioPropPortraitEffectActive]) {
        [props setPropertyState:x1eBoolState(snap.portraitActive, YES) forProperty:kX1ECmioPropPortraitEffectActive];
    }
    if ([requested containsObject:kX1ECmioPropPortraitEffectAperture]) {
        [props setPropertyState:x1eFloatState(snap.portraitAperture, x1eApertureAttr())
                    forProperty:kX1ECmioPropPortraitEffectAperture];
    }
    if ([requested containsObject:kX1ECmioPropStudioLightingEnabled]) {
        [props setPropertyState:x1eBoolState(snap.studioLightEnabled, NO) forProperty:kX1ECmioPropStudioLightingEnabled];
    }
    if ([requested containsObject:kX1ECmioPropStudioLightingActive]) {
        [props setPropertyState:x1eBoolState(snap.studioLightActive, YES) forProperty:kX1ECmioPropStudioLightingActive];
    }
    if ([requested containsObject:kX1ECmioPropStudioLightingIntensity]) {
        [props setPropertyState:x1eFloatState(snap.studioLightIntensity, x1eIntensityAttr())
                    forProperty:kX1ECmioPropStudioLightingIntensity];
    }
    if ([requested containsObject:kX1ECmioPropBackgroundReplacementEnabled]) {
        [props setPropertyState:x1eBoolState(snap.backgroundReplacementEnabled, NO)
                    forProperty:kX1ECmioPropBackgroundReplacementEnabled];
    }
    if ([requested containsObject:kX1ECmioPropBackgroundReplacementActive]) {
        [props setPropertyState:x1eBoolState(snap.backgroundReplacementActive, YES)
                    forProperty:kX1ECmioPropBackgroundReplacementActive];
    }
    if ([requested containsObject:kX1ECmioPropBackgroundReplacementPixelBuffer]) {
        id pbVal = snap.backgroundPixelBuffer ? (__bridge id)snap.backgroundPixelBuffer : nil;
        [props setPropertyState:[CMIOExtensionPropertyState propertyStateWithValue:pbVal attributes:x1eWritableAttr()]
                    forProperty:kX1ECmioPropBackgroundReplacementPixelBuffer];
    }
    if ([requested containsObject:kX1ECmioPropReactionEffectsEnabled]) {
        [props setPropertyState:x1eBoolState(snap.reactionEffectsEnabled, NO)
                    forProperty:kX1ECmioPropReactionEffectsEnabled];
    }
    if ([requested containsObject:kX1ECmioPropReactionEffectsActive]) {
        [props setPropertyState:x1eBoolState(snap.reactionEffectsActive, YES)
                    forProperty:kX1ECmioPropReactionEffectsActive];
    }
    if ([requested containsObject:kX1ECmioPropGesturesEnabled]) {
        [props setPropertyState:x1eBoolState(snap.gesturesEnabled, NO) forProperty:kX1ECmioPropGesturesEnabled];
    }
    if ([requested containsObject:kX1ECmioPropSuppressedGesturesEnabled]) {
        [props setPropertyState:x1eBoolState(snap.suppressedGesturesEnabled, NO)
                    forProperty:kX1ECmioPropSuppressedGesturesEnabled];
    }
    if ([requested containsObject:kX1ECmioPropReactionsInProgress]) {
        NSArray<NSDictionary<NSString *, id> *> *arr =
            x1eBuildReactionsArray(snap.activeReactions, snap.activeReactionCount);
        [props setPropertyState:[CMIOExtensionPropertyState propertyStateWithValue:arr
                                                                        attributes:CMIOExtensionPropertyAttributes.readOnlyPropertyAttribute]
                    forProperty:kX1ECmioPropReactionsInProgress];
    }
    if ([requested containsObject:kX1ECmioPropSuppressedGesture]) {
        [props setPropertyState:[CMIOExtensionPropertyState propertyStateWithValue:@(0)
                                                                        attributes:CMIOExtensionPropertyAttributes.readOnlyPropertyAttribute]
                    forProperty:kX1ECmioPropSuppressedGesture];
    }
    if ([requested containsObject:kX1ECmioPropSuppressVideoEffects]) {
        [props setPropertyState:x1eBoolState(snap.suppressVideoEffects, NO)
                    forProperty:kX1ECmioPropSuppressVideoEffects];
    }

    x1eVideoEffectsSnapshotRelease(&snap);
}

- (BOOL)validateStreamProperties:(CMIOExtensionStreamProperties *)props
                           error:(NSError **)outError
{
    if (!props) return YES;
    NSDictionary<CMIOExtensionProperty, CMIOExtensionPropertyState *> *dict = props.propertiesDictionary;
    if (!dict || dict.count == 0u) return YES;

    bool dummyB = false;
    float dummyF = 0.0f;
    CMIOExtensionPropertyState *st = nil;
    if ((st = dict[kX1ECmioPropPortraitEffectEnabled]) && !x1eParseBoolValue(st.value, &dummyB)) goto bad;
    if ((st = dict[kX1ECmioPropPortraitEffectAperture]) &&
        !x1eParseClampedFloat(st.value, X1E_PORTRAIT_APERTURE_MIN, X1E_PORTRAIT_APERTURE_MAX, &dummyF)) goto bad;
    if ((st = dict[kX1ECmioPropStudioLightingEnabled]) && !x1eParseBoolValue(st.value, &dummyB)) goto bad;
    if ((st = dict[kX1ECmioPropStudioLightingIntensity]) &&
        !x1eParseClampedFloat(st.value, X1E_STUDIO_LIGHT_MIN, X1E_STUDIO_LIGHT_MAX, &dummyF)) goto bad;
    if ((st = dict[kX1ECmioPropBackgroundReplacementEnabled]) && !x1eParseBoolValue(st.value, &dummyB)) goto bad;
    if ((st = dict[kX1ECmioPropBackgroundReplacementPixelBuffer])) {
        id v = st.value;
        if (v != nil && ![v isKindOfClass:[NSNull class]] &&
            CFGetTypeID((__bridge CFTypeRef)v) != CVPixelBufferGetTypeID()) {
            goto bad;
        }
    }
    if ((st = dict[kX1ECmioPropReactionEffectsEnabled]) && !x1eParseBoolValue(st.value, &dummyB)) goto bad;
    if ((st = dict[kX1ECmioPropGesturesEnabled]) && !x1eParseBoolValue(st.value, &dummyB)) goto bad;
    if ((st = dict[kX1ECmioPropSuppressedGesturesEnabled]) && !x1eParseBoolValue(st.value, &dummyB)) goto bad;
    if ((st = dict[kX1ECmioPropSuppressVideoEffects]) && !x1eParseBoolValue(st.value, &dummyB)) goto bad;
    return YES;

bad:
    if (outError) {
        *outError = [NSError errorWithDomain:NSOSStatusErrorDomain code:paramErr userInfo:nil];
    }
    return NO;
}

- (BOOL)applyStreamProperties:(CMIOExtensionStreamProperties *)props
                   nowSeconds:(double)nowSeconds
                   changedOut:(NSDictionary<CMIOExtensionProperty, CMIOExtensionPropertyState *> **)changedOut
                        error:(NSError **)outError
{
    if (changedOut) *changedOut = nil;
    if (!props) return YES;

    NSDictionary<CMIOExtensionProperty, CMIOExtensionPropertyState *> *dict = props.propertiesDictionary;
    if (!dict || dict.count == 0u) return YES;

    /* Pre-parse and validate all supplied fields before mutating state so partial failures remain atomic. */
    bool hasPE = false, valPE = false;
    bool hasPA = false; float valPA = 0.0f;
    bool hasSL = false, valSL = false;
    bool hasSI = false; float valSI = 0.0f;
    bool hasBR = false, valBR = false;
    bool hasBPB = false; CVPixelBufferRef newBPB = NULL;
    bool hasRE = false, valRE = false;
    bool hasGE = false, valGE = false;
    bool hasSGE = false, valSGE = false;
    bool hasSup = false, valSup = false;

    CMIOExtensionPropertyState *st = nil;
    if ((st = dict[kX1ECmioPropPortraitEffectEnabled])) {
        if (!x1eParseBoolValue(st.value, &valPE)) goto bad_param;
        hasPE = true;
    }
    if ((st = dict[kX1ECmioPropPortraitEffectAperture])) {
        if (!x1eParseClampedFloat(st.value, X1E_PORTRAIT_APERTURE_MIN, X1E_PORTRAIT_APERTURE_MAX, &valPA)) goto bad_param;
        hasPA = true;
    }
    if ((st = dict[kX1ECmioPropStudioLightingEnabled])) {
        if (!x1eParseBoolValue(st.value, &valSL)) goto bad_param;
        hasSL = true;
    }
    if ((st = dict[kX1ECmioPropStudioLightingIntensity])) {
        if (!x1eParseClampedFloat(st.value, X1E_STUDIO_LIGHT_MIN, X1E_STUDIO_LIGHT_MAX, &valSI)) goto bad_param;
        hasSI = true;
    }
    if ((st = dict[kX1ECmioPropBackgroundReplacementEnabled])) {
        if (!x1eParseBoolValue(st.value, &valBR)) goto bad_param;
        hasBR = true;
    }
    if ((st = dict[kX1ECmioPropBackgroundReplacementPixelBuffer])) {
        id v = st.value;
        if (v == nil || [v isKindOfClass:[NSNull class]]) {
            newBPB = NULL;
        } else {
            CFTypeRef cfv = (__bridge CFTypeRef)v;
            if (CFGetTypeID(cfv) != CVPixelBufferGetTypeID()) goto bad_param;
            newBPB = CVPixelBufferRetain((CVPixelBufferRef)cfv);
        }
        hasBPB = true;
    }
    if ((st = dict[kX1ECmioPropReactionEffectsEnabled])) {
        if (!x1eParseBoolValue(st.value, &valRE)) goto bad_param;
        hasRE = true;
    }
    if ((st = dict[kX1ECmioPropGesturesEnabled])) {
        if (!x1eParseBoolValue(st.value, &valGE)) goto bad_param;
        hasGE = true;
    }
    if ((st = dict[kX1ECmioPropSuppressedGesturesEnabled])) {
        if (!x1eParseBoolValue(st.value, &valSGE)) goto bad_param;
        hasSGE = true;
    }
    if ((st = dict[kX1ECmioPropSuppressVideoEffects])) {
        if (!x1eParseBoolValue(st.value, &valSup)) goto bad_param;
        hasSup = true;
    }

    /* Atomically commit and compute synchronous *Active transitions. */
    CVPixelBufferRef oldBPB = NULL;
    CVPixelBufferRef notifyBPB = NULL;
    bool chPE = false, chPAct = false, chPA = false;
    bool chSL = false, chSAct = false, chSI = false;
    bool chBR = false, chBAct = false, chBPB = false;
    bool chRE = false, chRAct = false, chGE = false, chSGE = false, chSup = false;
    bool chReactions = false;

    X1EVideoEffectsSnapshot after;
    memset(&after, 0, sizeof(after));

    os_unfair_lock_lock(&_lock);
    chReactions = [self lockedPruneExpiredAt:nowSeconds];

    if (hasPE && _portraitEnabled != valPE) { _portraitEnabled = valPE; chPE = true; }
    if (hasPA && fabsf(_portraitAperture - valPA) > 1e-6f) { _portraitAperture = valPA; chPA = true; }
    if (hasSL && _studioLightEnabled != valSL) { _studioLightEnabled = valSL; chSL = true; }
    if (hasSI && fabsf(_studioLightIntensity - valSI) > 1e-6f) { _studioLightIntensity = valSI; chSI = true; }
    if (hasBR && _backgroundReplacementEnabled != valBR) { _backgroundReplacementEnabled = valBR; chBR = true; }
    if (hasBPB) {
        if (_backgroundPixelBuffer != newBPB) {
            oldBPB = _backgroundPixelBuffer;
            _backgroundPixelBuffer = newBPB;
            newBPB = NULL; /* ownership moved to _backgroundPixelBuffer */
            chBPB = true;
        } else {
            /* Same buffer passed again; release our extra retain outside the lock. */
            oldBPB = newBPB;
            newBPB = NULL;
        }
    }
    if (hasRE && _reactionEffectsEnabled != valRE) { _reactionEffectsEnabled = valRE; chRE = true; }
    if (hasGE && _gesturesEnabled != valGE) { _gesturesEnabled = valGE; chGE = true; }
    if (hasSGE && _suppressedGesturesEnabled != valSGE) { _suppressedGesturesEnabled = valSGE; chSGE = true; }
    if (hasSup && _suppressVideoEffects != valSup) { _suppressVideoEffects = valSup; chSup = true; }

    /* Recompute *Active = enabled && !suppressed synchronously. */
    const bool nextPAct = _portraitEnabled && !_suppressVideoEffects;
    const bool nextSAct = _studioLightEnabled && !_suppressVideoEffects;
    const bool nextBAct = _backgroundReplacementEnabled && !_suppressVideoEffects;
    const bool nextRAct = _reactionEffectsEnabled && !_suppressVideoEffects;

    /* Always notify *Active whenever its value changed OR its corresponding *Enabled was written
     * (ensuring CMIOBaseUnits' AddStreamFeatureActiveListeners sees an immediate confirmation). */
    if (_portraitActive != nextPAct || hasPE || hasSup) { _portraitActive = nextPAct; chPAct = true; }
    if (_studioLightActive != nextSAct || hasSL || hasSup) { _studioLightActive = nextSAct; chSAct = true; }
    if (_backgroundReplacementActive != nextBAct || hasBR || hasSup) { _backgroundReplacementActive = nextBAct; chBAct = true; }
    if (_reactionEffectsActive != nextRAct || hasRE || hasSup) { _reactionEffectsActive = nextRAct; chRAct = true; }

    /* If reaction effects become inactive (disabled or suppressed), clear any in-progress reactions
     * immediately so ReactionsInProgress never advertises reactions that are no longer rendered. */
    if (!_reactionEffectsActive && _activeReactionCount > 0u) {
        _activeReactionCount = 0u;
        chReactions = true;
    }

    after.portraitEnabled = _portraitEnabled;
    after.portraitActive = _portraitActive;
    after.portraitAperture = _portraitAperture;
    after.studioLightEnabled = _studioLightEnabled;
    after.studioLightActive = _studioLightActive;
    after.studioLightIntensity = _studioLightIntensity;
    after.backgroundReplacementEnabled = _backgroundReplacementEnabled;
    after.backgroundReplacementActive = _backgroundReplacementActive;
    if (chBPB && _backgroundPixelBuffer) notifyBPB = CVPixelBufferRetain(_backgroundPixelBuffer);
    after.reactionEffectsEnabled = _reactionEffectsEnabled;
    after.reactionEffectsActive = _reactionEffectsActive;
    after.gesturesEnabled = _gesturesEnabled;
    after.suppressedGesturesEnabled = _suppressedGesturesEnabled;
    after.suppressVideoEffects = _suppressVideoEffects;
    after.activeReactionCount = _activeReactionCount;
    if (_activeReactionCount > 0u) {
        memcpy(after.activeReactions, _activeReactions, sizeof(X1EActiveReaction) * _activeReactionCount);
    }
    os_unfair_lock_unlock(&_lock);

    if (oldBPB) CVPixelBufferRelease(oldBPB);

    if (changedOut) {
        NSMutableDictionary<CMIOExtensionProperty, CMIOExtensionPropertyState *> *changed = [NSMutableDictionary dictionary];
        if (chPE)   changed[kX1ECmioPropPortraitEffectEnabled]            = x1eBoolState(after.portraitEnabled, NO);
        if (chPAct) changed[kX1ECmioPropPortraitEffectActive]             = x1eBoolState(after.portraitActive, YES);
        if (chPA)   changed[kX1ECmioPropPortraitEffectAperture]           = x1eFloatState(after.portraitAperture, x1eApertureAttr());
        if (chSL)   changed[kX1ECmioPropStudioLightingEnabled]            = x1eBoolState(after.studioLightEnabled, NO);
        if (chSAct) changed[kX1ECmioPropStudioLightingActive]             = x1eBoolState(after.studioLightActive, YES);
        if (chSI)   changed[kX1ECmioPropStudioLightingIntensity]          = x1eFloatState(after.studioLightIntensity, x1eIntensityAttr());
        if (chBR)   changed[kX1ECmioPropBackgroundReplacementEnabled]     = x1eBoolState(after.backgroundReplacementEnabled, NO);
        if (chBAct) changed[kX1ECmioPropBackgroundReplacementActive]      = x1eBoolState(after.backgroundReplacementActive, YES);
        if (chBPB) {
            id pbVal = notifyBPB ? (__bridge id)notifyBPB : nil;
            changed[kX1ECmioPropBackgroundReplacementPixelBuffer] =
                [CMIOExtensionPropertyState propertyStateWithValue:pbVal attributes:x1eWritableAttr()];
        }
        if (chRE)   changed[kX1ECmioPropReactionEffectsEnabled]           = x1eBoolState(after.reactionEffectsEnabled, NO);
        if (chRAct) changed[kX1ECmioPropReactionEffectsActive]            = x1eBoolState(after.reactionEffectsActive, YES);
        if (chGE)   changed[kX1ECmioPropGesturesEnabled]                  = x1eBoolState(after.gesturesEnabled, NO);
        if (chSGE)  changed[kX1ECmioPropSuppressedGesturesEnabled]        = x1eBoolState(after.suppressedGesturesEnabled, NO);
        if (chSup)  changed[kX1ECmioPropSuppressVideoEffects]             = x1eBoolState(after.suppressVideoEffects, NO);
        if (chReactions) {
            NSArray<NSDictionary<NSString *, id> *> *arr =
                x1eBuildReactionsArray(after.activeReactions, after.activeReactionCount);
            changed[kX1ECmioPropReactionsInProgress] =
                [CMIOExtensionPropertyState propertyStateWithValue:arr
                                                        attributes:CMIOExtensionPropertyAttributes.readOnlyPropertyAttribute];
        }
        if (changed.count > 0u) *changedOut = changed;
    }

    if (notifyBPB) CVPixelBufferRelease(notifyBPB);
    return YES;

bad_param:
    if (newBPB) CVPixelBufferRelease(newBPB);
    if (outError) {
        *outError = [NSError errorWithDomain:NSOSStatusErrorDomain code:paramErr userInfo:nil];
    }
    return NO;
}

- (int32_t)enqueueReactionEffect:(NSString *)reactionType
                      nowSeconds:(double)nowSeconds
                      changedOut:(NSDictionary<CMIOExtensionProperty, CMIOExtensionPropertyState *> **)changedOut
{
    if (changedOut) *changedOut = nil;
    const X1EReactionKind kind = x1eReactionKindFromString(reactionType);
    if (kind == X1EReactionKindNone) {
        return paramErr;
    }

    X1EActiveReaction listCopy[X1E_MAX_ACTIVE_REACTIONS];
    uint32_t countCopy = 0u;
    bool allowed = false;

    os_unfair_lock_lock(&_lock);
    (void)[self lockedPruneExpiredAt:nowSeconds];
    allowed = (_reactionEffectsEnabled && !_suppressVideoEffects);
    if (allowed) {
        if (_activeReactionCount >= (uint32_t)X1E_MAX_ACTIVE_REACTIONS) {
            /* Drop the oldest entry to make room for the newest trigger. */
            memmove(&_activeReactions[0], &_activeReactions[1],
                    sizeof(X1EActiveReaction) * ((size_t)X1E_MAX_ACTIVE_REACTIONS - 1u));
            _activeReactionCount = (uint32_t)(X1E_MAX_ACTIVE_REACTIONS - 1u);
        }
        X1EActiveReaction r;
        r.kind = kind;
        r.seed = _reactionSeedSeq++;
        r.startSeconds = nowSeconds;
        r.durationSeconds = (_reactionDurationOverride > 0.0)
                                ? _reactionDurationOverride
                                : x1eReactionDurationForKind(kind);
        _activeReactions[_activeReactionCount++] = r;
    }
    countCopy = _activeReactionCount;
    if (countCopy > 0u) {
        memcpy(listCopy, _activeReactions, sizeof(X1EActiveReaction) * countCopy);
    }
    os_unfair_lock_unlock(&_lock);

    if (!allowed) {
        return kCMIOHardwareIllegalOperationError;
    }

    if (changedOut) {
        NSArray<NSDictionary<NSString *, id> *> *arr = x1eBuildReactionsArray(listCopy, countCopy);
        CMIOExtensionPropertyState *st =
            [CMIOExtensionPropertyState propertyStateWithValue:arr
                                                    attributes:CMIOExtensionPropertyAttributes.readOnlyPropertyAttribute];
        *changedOut = @{ kX1ECmioPropReactionsInProgress : st };
    }
    return noErr;
}

- (BOOL)pruneExpiredReactionsAtSeconds:(double)nowSeconds
                            changedOut:(NSDictionary<CMIOExtensionProperty, CMIOExtensionPropertyState *> **)changedOut
{
    if (changedOut) *changedOut = nil;
    X1EActiveReaction listCopy[X1E_MAX_ACTIVE_REACTIONS];
    uint32_t countCopy = 0u;
    bool pruned = false;

    os_unfair_lock_lock(&_lock);
    pruned = [self lockedPruneExpiredAt:nowSeconds];
    if (pruned) {
        countCopy = _activeReactionCount;
        if (countCopy > 0u) {
            memcpy(listCopy, _activeReactions, sizeof(X1EActiveReaction) * countCopy);
        }
    }
    os_unfair_lock_unlock(&_lock);

    if (pruned && changedOut) {
        NSArray<NSDictionary<NSString *, id> *> *arr = x1eBuildReactionsArray(listCopy, countCopy);
        CMIOExtensionPropertyState *st =
            [CMIOExtensionPropertyState propertyStateWithValue:arr
                                                    attributes:CMIOExtensionPropertyAttributes.readOnlyPropertyAttribute];
        *changedOut = @{ kX1ECmioPropReactionsInProgress : st };
    }
    return pruned ? YES : NO;
}

- (void)copySnapshotAtSeconds:(double)nowSeconds
                  outSnapshot:(X1EVideoEffectsSnapshot *)outSnapshot
            expiredChangedOut:(NSDictionary<CMIOExtensionProperty, CMIOExtensionPropertyState *> **)expiredChangedOut
{
    if (expiredChangedOut) *expiredChangedOut = nil;
    if (!outSnapshot) return;
    memset(outSnapshot, 0, sizeof(*outSnapshot));

    bool pruned = false;
    os_unfair_lock_lock(&_lock);
    pruned = [self lockedPruneExpiredAt:nowSeconds];
    outSnapshot->portraitEnabled = _portraitEnabled;
    outSnapshot->portraitActive = _portraitActive;
    outSnapshot->portraitAperture = _portraitAperture;
    outSnapshot->studioLightEnabled = _studioLightEnabled;
    outSnapshot->studioLightActive = _studioLightActive;
    outSnapshot->studioLightIntensity = _studioLightIntensity;
    outSnapshot->backgroundReplacementEnabled = _backgroundReplacementEnabled;
    outSnapshot->backgroundReplacementActive = _backgroundReplacementActive;
    if (_backgroundPixelBuffer) {
        outSnapshot->backgroundPixelBuffer = CVPixelBufferRetain(_backgroundPixelBuffer);
    }
    outSnapshot->reactionEffectsEnabled = _reactionEffectsEnabled;
    outSnapshot->reactionEffectsActive = _reactionEffectsActive;
    outSnapshot->gesturesEnabled = _gesturesEnabled;
    outSnapshot->suppressedGesturesEnabled = _suppressedGesturesEnabled;
    outSnapshot->suppressVideoEffects = _suppressVideoEffects;
    outSnapshot->activeReactionCount = _activeReactionCount;
    if (_activeReactionCount > 0u) {
        memcpy(outSnapshot->activeReactions, _activeReactions, sizeof(X1EActiveReaction) * _activeReactionCount);
    }
    os_unfair_lock_unlock(&_lock);

    if (pruned && expiredChangedOut) {
        NSArray<NSDictionary<NSString *, id> *> *arr =
            x1eBuildReactionsArray(outSnapshot->activeReactions, outSnapshot->activeReactionCount);
        CMIOExtensionPropertyState *st =
            [CMIOExtensionPropertyState propertyStateWithValue:arr
                                                    attributes:CMIOExtensionPropertyAttributes.readOnlyPropertyAttribute];
        *expiredChangedOut = @{ kX1ECmioPropReactionsInProgress : st };
    }
}

@end
