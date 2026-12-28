// SPDX-License-Identifier: BSD-2-Clause-Patent
// The user's preferences: one table of keys and built-in defaults, a device profile's defaults over it, and in the
// user defaults only what the user changed.
#import <Foundation/Foundation.h>

NS_ASSUME_NONNULL_BEGIN

typedef NS_ENUM(NSUInteger, YogaFlag) {
    YogaFlagBarCpu,
    YogaFlagBarMemory,
    YogaFlagBarNetwork,
    YogaFlagBarPower,
    YogaFlagBarPowerOnBattery,
    YogaFlagBarNetDualStacked,
    YogaFlagPanelCompute,
    YogaFlagPanelNetwork,
    YogaFlagPanelPower,
    YogaFlagExpandByDefault,
    YogaFlagReverseMouse,
    YogaFlagReverseTrackpad,
    YogaFlagCount,
};

enum { kYogaRefreshChoiceCount = 4 };
extern const double kYogaRefreshChoices[kYogaRefreshChoiceCount];

typedef struct {
    BOOL flags[YogaFlagCount];
    double refreshSec;
} YogaPrefs;

@interface YogaPrefStore : NSObject
- (instancetype)initWithProfileDefaults:(NSDictionary<NSString *, id> *)profileDefaults;
@property (nonatomic, readonly) YogaPrefs prefs;
// Writes only the keys whose values changed; a value equal to its default removes the user's.
- (void)save:(YogaPrefs)prefs;
// A quick control shows in the panel and not as its own menu bar item unless the profile or the user says otherwise.
- (BOOL)control:(NSString *)identifier inBar:(BOOL)bar;
- (void)setControl:(NSString *)identifier inBar:(BOOL)bar shown:(BOOL)shown;
- (void)reset;
@end

NS_ASSUME_NONNULL_END
