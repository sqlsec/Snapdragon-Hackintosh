// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "Prefs.h"

const double kYogaRefreshChoices[kYogaRefreshChoiceCount] = { 1.0, 2.0, 5.0, 10.0 };

static const struct {
    __unsafe_unretained NSString *key;
    BOOL on;
} kFlags[YogaFlagCount] = {
    [YogaFlagBarCpu] = { @"ShowCPU", YES },
    [YogaFlagBarMemory] = { @"ShowMemory", YES },
    [YogaFlagBarNetwork] = { @"ShowBarNetwork", YES },
    [YogaFlagBarPower] = { @"ShowPower", YES },
    [YogaFlagBarPowerOnBattery] = { @"ShowPowerOnBattery", NO },
    [YogaFlagBarNetDualStacked] = { @"BarNetDualStacked", NO },
    [YogaFlagPanelCompute] = { @"ShowPanelCompute", YES },
    [YogaFlagPanelNetwork] = { @"ShowPanelNetwork", YES },
    [YogaFlagPanelPower] = { @"ShowPanelPower", YES },
    [YogaFlagExpandByDefault] = { @"ExpandAllDetails", NO },
    [YogaFlagReverseMouse] = { @"ReverseMouseScroll", NO },
    [YogaFlagReverseTrackpad] = { @"ReverseTrackpadScroll", NO },
};
static NSString *const kRefreshKey = @"RefreshIntervalSec";
static const double kRefreshDefault = 2.0;
static NSString *const kInPanelPrefix = @"ShowControl.";
static NSString *const kInBarPrefix = @"BarControl.";

@implementation YogaPrefStore {
    NSUserDefaults *_defaults;
    NSDictionary<NSString *, id> *_registered;
    YogaPrefs _prefs;
}

- (instancetype)initWithProfileDefaults:(NSDictionary<NSString *, id> *)profileDefaults {
    self = [super init];
    if (!self) return nil;
    _defaults = [NSUserDefaults standardUserDefaults];
    NSMutableDictionary *registered = [NSMutableDictionary dictionary];
    for (NSUInteger i = 0; i < YogaFlagCount; ++i) registered[kFlags[i].key] = @(kFlags[i].on);
    registered[kRefreshKey] = @(kRefreshDefault);
    [registered addEntriesFromDictionary:profileDefaults];
    _registered = [registered copy];
    [_defaults registerDefaults:_registered];
    [self load];
    return self;
}

- (void)load {
    for (NSUInteger i = 0; i < YogaFlagCount; ++i) _prefs.flags[i] = [_defaults boolForKey:kFlags[i].key];
    double sec = [_defaults doubleForKey:kRefreshKey];
    _prefs.refreshSec = kRefreshDefault;
    for (NSUInteger i = 0; i < kYogaRefreshChoiceCount; ++i) {
        if (sec == kYogaRefreshChoices[i]) _prefs.refreshSec = sec;
    }
}

- (void)write:(id)value forKey:(NSString *)key fallback:(id)fallback {
    if ([(_registered[key] ?: fallback) isEqual:value]) {
        [_defaults removeObjectForKey:key];
    } else {
        [_defaults setObject:value forKey:key];
    }
}

- (void)save:(YogaPrefs)prefs {
    for (NSUInteger i = 0; i < YogaFlagCount; ++i) {
        if (prefs.flags[i] != _prefs.flags[i]) [self write:@(prefs.flags[i]) forKey:kFlags[i].key fallback:nil];
    }
    if (prefs.refreshSec != _prefs.refreshSec) [self write:@(prefs.refreshSec) forKey:kRefreshKey fallback:nil];
    [self load];
}

- (BOOL)control:(NSString *)identifier inBar:(BOOL)bar {
    id value = [_defaults objectForKey:[(bar ? kInBarPrefix : kInPanelPrefix) stringByAppendingString:identifier]];
    return value ? [value boolValue] : !bar;
}

- (void)setControl:(NSString *)identifier inBar:(BOOL)bar shown:(BOOL)shown {
    [self write:@(shown) forKey:[(bar ? kInBarPrefix : kInPanelPrefix) stringByAppendingString:identifier]
       fallback:@(!bar)];
}

- (void)reset {
    for (NSString *key in _defaults.dictionaryRepresentation) {
        if ([key hasPrefix:kInPanelPrefix] || [key hasPrefix:kInBarPrefix]) [_defaults removeObjectForKey:key];
    }
    for (NSUInteger i = 0; i < YogaFlagCount; ++i) [_defaults removeObjectForKey:kFlags[i].key];
    [_defaults removeObjectForKey:kRefreshKey];
    [self load];
}

@end
