// SPDX-License-Identifier: BSD-2-Clause-Patent
// Apple Control Center–style Bento popover view controller for YogaStatus: Dashboard Mode with Progressive
// Disclosure ("Expand All Parameters"), quick controls and inline Customize Mode.
#import <AppKit/AppKit.h>
#import "Controls.h"
#import "Prefs.h"
#import "Profile.h"
#import "SystemMetrics.h"
#import "UpdateChecker.h"

NS_ASSUME_NONNULL_BEGIN

// What the panel shows that does not change while the app runs.
@interface YogaPanelModel : NSObject
+ (instancetype)modelWithProfile:(YogaProfile *)profile
                         metrics:(YogaMetricsCollector *)metrics
                        controls:(NSArray<YogaControl *> *)controls;
@property (nonatomic, copy) NSString *deviceName;
@property (nonatomic, copy) NSString *deviceSymbol;
@property (nonatomic, copy) NSString *macOSLabel;
@property (nonatomic, copy, nullable) NSString *platformVersion;
@property (nonatomic, copy, nullable) NSString *platformCommit;
// The platform's author, else the app's.
@property (nonatomic, copy, nullable) NSString *author;
@property (nonatomic, copy) NSArray<NSString *> *clusterNames;
@property (nonatomic, copy, nullable) NSString *gpuName;
@property (nonatomic, copy, nullable) NSString *kernelRelease;
@property (nonatomic) BOOL showsLaunchAtLogin;
@property (nonatomic, copy) NSArray<YogaControl *> *controls;
@end

// The panel reads the preferences from the store and asks its delegate to change them.
@protocol YogaStatusPopoverDelegate <NSObject>
- (void)popoverDidChangePrefs:(YogaPrefs)prefs;
- (void)popoverDidPlaceControl:(YogaControl *)control inBar:(BOOL)bar shown:(BOOL)shown;
- (void)popoverDidResetPrefs;
- (void)popoverRequestLaunchAtLogin:(BOOL)enabled;
- (void)popoverRequestOpenProjectURL;
- (void)popoverRequestShowChangelog;
- (void)popoverRequestShowMoreMenuFromView:(NSView *)anchorView;
@end

@interface YogaStatusPopoverController : NSViewController

@property (nonatomic, weak, nullable) id<YogaStatusPopoverDelegate> delegate;
@property (nonatomic, weak, nullable) NSPopover *owningPopover;
@property (nonatomic, assign, getter=isCustomizeMode) BOOL customizeMode;
// Whether all parameters show now; the preference only sets it at launch.
@property (nonatomic, assign) BOOL expanded;
@property (nonatomic, assign) BOOL launchAtLogin;

- (instancetype)initWithModel:(YogaPanelModel *)model store:(YogaPrefStore *)store;

// After the store changed.
- (void)prefsChanged;

// What the visible cards need from a details sample.
- (YogaDetail)detailsNeeded;

- (void)updateWithCpu:(YogaCpuSample)cpu
         cpuSparkline:(const double *)cpuHistory
             cpuCount:(unsigned)cpuCount
               memory:(YogaMemSample)mem
              details:(YogaPanelDetails)details
              network:(YogaNetSample)net
          rxSparkline:(const double *)rxHistory
          txSparkline:(const double *)txHistory
             netCount:(unsigned)netCount
                power:(YogaPowerSample)power
         thermalState:(NSProcessInfoThermalState)thermalState;

- (void)updateControls;

// A newer release of the platform shows on the version pill; of the app, as a dot on the More button.
- (void)updatePlatformRelease:(YogaUpdateState)state latestVersion:(nullable NSString *)latestVersion;
- (void)setToolUpdateAvailable:(BOOL)available;

@end

NS_ASSUME_NONNULL_END
