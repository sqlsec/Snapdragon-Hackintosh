// SPDX-License-Identifier: BSD-2-Clause-Patent
// Privacy-preserving GitHub Releases update checker and release notes panel, one per project.
#import <AppKit/AppKit.h>

NS_ASSUME_NONNULL_BEGIN

typedef NS_ENUM(NSInteger, YogaUpdateState) {
    YogaUpdateStateIdle = 0,
    YogaUpdateStateChecking,
    YogaUpdateStateUpToDate,
    YogaUpdateStateAvailable,
    YogaUpdateStateFailed,
};

@interface YogaUpdateController : NSObject

@property (nonatomic, readonly) YogaUpdateState state;
@property (nonatomic, readonly, copy, nullable) NSString *latestAvailableVersion;
@property (nonatomic, copy, nullable) void (^onStateChange)(void);

// repository is "owner/repo"; a development build, without a version, has no updater.
- (instancetype)initWithRepository:(NSString *)repository
                    currentVersion:(NSString *)currentVersion
                             title:(NSString *)title
                              hint:(NSString *)hint
                        upgradeURL:(nullable NSURL *)upgradeURL;
- (void)checkIfDue;
- (void)checkNow;
- (void)showChangelogPanel;

@end

NS_ASSUME_NONNULL_END
