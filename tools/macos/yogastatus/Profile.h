// SPDX-License-Identifier: BSD-2-Clause-Patent
// The device profile: an optional JSON5 file, parsed once at launch, that adds device names and data sources
// to what every Mac has. Ported from OPP ErhaiStatus (BSD-2-Clause-Patent, yzddmr6).
#import <Foundation/Foundation.h>
#import "Registry.h"

NS_ASSUME_NONNULL_BEGIN

typedef NS_ENUM(NSInteger, YogaNetLinkKind) {
    YogaNetLinkNone = 0,
    YogaNetLinkWiFi,
    YogaNetLinkEthernet,
    YogaNetLinkUSB,
    YogaNetLinkCellular,
};

// A number or string from a sysctl, an IORegistry property or a literal. A key or sysctl may hold "{i}", which
// expands to every consecutive index from 0. A sysctl string can be parsed after a "match" prefix.
@interface YogaSource : NSObject
- (NSUInteger)count;
- (BOOL)read:(double *)value;
- (BOOL)read:(double *)value at:(NSUInteger)index;
- (nullable NSString *)string;
@end

@interface YogaControlSpec : NSObject
@property (nonatomic, readonly, copy) NSString *identifier;
@property (nonatomic, readonly, copy) NSString *label;
@property (nonatomic, readonly, copy) NSString *symbol;
@property (nonatomic, readonly, copy) NSString *domain;
@property (nonatomic, readonly, copy) NSString *key;
@property (nonatomic, readonly) BOOL invert;
@property (nonatomic, readonly, copy, nullable) NSString *notify;
@end

// Hardware slots, named by what the panel shows. Frequencies are in MHz, temperatures in °C, limits and brightness in %.
extern NSString *const kYogaSlotClusterFreq;
extern NSString *const kYogaSlotClusterMaxFreq;
extern NSString *const kYogaSlotClusterLimitFreq;
extern NSString *const kYogaSlotCpuTemp;
extern NSString *const kYogaSlotCpuSpeedLimit;
// Hardware thermal state: 0 nominal, 1 throttling, 2 critical.
extern NSString *const kYogaSlotThermalState;
extern NSString *const kYogaSlotGpuName;
extern NSString *const kYogaSlotGpuFreq;
extern NSString *const kYogaSlotGpuMaxFreq;
extern NSString *const kYogaSlotGpuLimitFreq;
extern NSString *const kYogaSlotGpuIrq;
extern NSString *const kYogaSlotGpuTemp;
extern NSString *const kYogaSlotSkinTemp;
extern NSString *const kYogaSlotRefreshRate;
extern NSString *const kYogaSlotBrightness;

@interface YogaProfile : NSObject

// -ProfilePath alone if given; otherwise ~/Library/Application Support/YogaStatus/profile.json5, then the same under
// /Library.
+ (instancetype)load;

@property (nonatomic, readonly, copy, nullable) NSString *path;
@property (nonatomic, readonly, copy, nullable) NSString *deviceName;
@property (nonatomic, readonly, copy, nullable) NSString *deviceSymbol;

// The platform is a GitHub repository, "owner/name": its name, author and page follow from it.
@property (nonatomic, readonly, copy, nullable) NSString *platformGithub;
@property (nonatomic, readonly, copy, nullable) NSString *platformName;
@property (nonatomic, readonly, copy, nullable) NSString *platformAuthor;
@property (nonatomic, readonly, copy, nullable) NSURL *platformURL;
// The installed release, from VERSION in the platform's directory: the version, then key=value lines such as commit=.
@property (nonatomic, readonly, copy, nullable) NSString *platformVersion;
@property (nonatomic, readonly, copy, nullable) NSString *platformCommit;
@property (nonatomic, readonly, copy, nullable) NSURL *noticesURL;
@property (nonatomic, readonly, copy, nullable) NSURL *upgradeURL;
@property (nonatomic, readonly) BOOL managesApp;

@property (nonatomic, readonly, copy) NSArray<NSString *> *clusterNames;
// IOKit class of a network controller -> its YogaNetLinkKind.
@property (nonatomic, readonly, copy) NSDictionary<NSString *, NSNumber *> *networkClasses;
@property (nonatomic, readonly, copy, nullable) NSString *fastChargeMarker;
@property (nonatomic, readonly, copy) NSArray<YogaControlSpec *> *controls;
@property (nonatomic, readonly, copy) NSDictionary<NSString *, id> *defaultPrefs;

- (nullable YogaSource *)source:(NSString *)slot;

@end

// A value, or a dictionary of values by language: the one for the app's language, with "en" as the fallback.
id _Nullable YogaLocalized(id _Nullable value);

NS_ASSUME_NONNULL_END
