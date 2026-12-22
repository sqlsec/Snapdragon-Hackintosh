// SPDX-License-Identifier: BSD-2-Clause-Patent
// YogaStatus: a lightweight macOS menu bar utility (ported from OPP ErhaiStatus, BSD-2-Clause-Patent, yzddmr6).
// Shows live CPU, memory, network, power and profile-driven YOGA hardware telemetry in a Retina menu bar item and
// a Control Center–style popover.
#import <AppKit/AppKit.h>
#import <IOKit/ps/IOPowerSources.h>
#import <QuartzCore/QuartzCore.h>
#import <ServiceManagement/ServiceManagement.h>
#import "Controls.h"
#import "MenuBarRenderer.h"
#import "Prefs.h"
#import "Profile.h"
#import "StatusFormat.h"
#import "StatusPopoverView.h"
#import "UpdateChecker.h"
#include <math.h>
#include <time.h>

static void limitedPowerCallback(void *context);
static void *kAppearanceKVOContext = &kAppearanceKVOContext;

@interface YogaStatusApp : NSObject <NSApplicationDelegate, NSPopoverDelegate, YogaStatusPopoverDelegate>
@property (nonatomic, strong) NSStatusItem *statusItem;
@property (nonatomic, strong) NSPopover *popover;
@property (nonatomic, strong) NSMenu *moreMenu;
@end

@implementation YogaStatusApp {
    YogaProfile *_profile;
    YogaPrefStore *_store;
    YogaMetricsCollector *_metrics;
    YogaMenuBarRenderer *_barRenderer;
    YogaStatusPopoverController *_popoverController;
    YogaUpdateController *_toolUpdater;
    YogaUpdateController *_platformUpdater;
    NSArray<YogaControl *> *_controls;
    NSMutableDictionary<NSString *, NSStatusItem *> *_controlItems;
    NSString *_toolVersion;
    NSString *_toolCommit;
    NSURL *_toolURL;

    NSString *_lastBarSignature;
    CALayer *_barContentLayer;
    YogaBarLayerState _barState;
    NSAppearanceName _lastAppearanceName;
    NSStatusBarButton *_observedButton;

    YogaCpuSample _cpu;
    YogaMemSample _mem;
    YogaNetSample _net;
    YogaPanelDetails _details;
    YogaPowerSample _power;
    NSProcessInfoThermalState _thermalState;

    double _cpuHistory[kYogaSparklineCap];
    unsigned _cpuHistoryCount;
    double _rxHistory[kYogaSparklineCap];
    double _txHistory[kYogaSparklineCap];
    unsigned _netHistoryCount;

    BOOL _popoverOpen;
    BOOL _screenAsleep;
    BOOL _sessionActive;
    uint64_t _lastPopoverCloseTick;
    NSTimer *_launchOpenTimer;
    unsigned _launchOpenStepsLeft;
    NSTimer *_idleTimer;
    double _idleTimerInterval;
    NSTimer *_popoverTimer;
    CFRunLoopSourceRef _limitedPowerSource;

    NSMenuItem *_updateMenuItem;
    NSMenuItem *_toolUpdateMenuItem;
}

- (void)applicationDidFinishLaunching:(NSNotification *)notification {
    (void)notification;
    NSUserDefaults *defaults = [NSUserDefaults standardUserDefaults];
    _profile = [YogaProfile load];
    _store = [[YogaPrefStore alloc] initWithProfileDefaults:_profile.defaultPrefs];
    _controls = YogaMakeControls(_profile, _store);

    NSDictionary *info = [NSBundle mainBundle].infoDictionary;
    _toolVersion = info[@"CFBundleShortVersionString"];
    _toolCommit = info[@"YogaStatusCommit"];
    _toolURL = [NSURL URLWithString:[@"https://github.com/" stringByAppendingString:info[@"YogaStatusRepository"] ?: @""]];

    _metrics = [[YogaMetricsCollector alloc] initWithProfile:_profile];
    _thermalState = [NSProcessInfo processInfo].thermalState;
    _popoverController = [[YogaStatusPopoverController alloc]
        initWithModel:[YogaPanelModel modelWithProfile:_profile metrics:_metrics controls:_controls] store:_store];
    _popoverController.delegate = self;
    __weak typeof(self) weakSelf = self;
    for (YogaControl *control in _controls) {
        control.onChange = ^{
            [weakSelf controlChanged];
        };
    }

    NSString *snapshotPath = [defaults stringForKey:@"SnapshotPath"];
    if (snapshotPath.length > 0) {
        [self runSnapshot:snapshotPath.stringByExpandingTildeInPath];
        return;
    }

    NSDictionary *session = CFBridgingRelease(CGSessionCopyCurrentDictionary());
    _sessionActive = session ? [session[(__bridge NSString *)kCGSessionOnConsoleKey] boolValue] : YES;
    _screenAsleep = CGDisplayIsAsleep(CGMainDisplayID());
    _barRenderer = [[YogaMenuBarRenderer alloc] init];

    // A development build, without a version, is not offered updates.
    if (!_profile.managesApp && _toolVersion && info[@"YogaStatusRepository"]) {
        _toolUpdater = [[YogaUpdateController alloc] initWithRepository:info[@"YogaStatusRepository"]
                                                          currentVersion:_toolVersion
                                                                   title:info[@"CFBundleName"]
                                                                    hint:L(@"changelog.toolHint")
                                                              upgradeURL:nil];
        _toolUpdater.onStateChange = ^{
            [weakSelf refreshUpdateState];
        };
    }
    if (_profile.platformGithub && _profile.platformVersion) {
        _platformUpdater = [[YogaUpdateController alloc] initWithRepository:_profile.platformGithub
                                                              currentVersion:_profile.platformVersion
                                                                       title:_profile.platformName
                                                                        hint:L(@"changelog.platformHint")
                                                                  upgradeURL:_profile.upgradeURL];
        _platformUpdater.onStateChange = ^{
            [weakSelf refreshUpdateState];
        };
    }

    [self buildStatusBarAndPopover];
    [self buildMoreMenu];
    [self rebuildControlItems];
    for (YogaControl *control in _controls) [control refresh];
    _popoverController.launchAtLogin = SMAppService.mainAppService.status == SMAppServiceStatusEnabled;

    NSNotificationCenter *ws = [NSWorkspace sharedWorkspace].notificationCenter;
    [ws addObserver:self selector:@selector(onScreenSleep:) name:NSWorkspaceScreensDidSleepNotification object:nil];
    [ws addObserver:self selector:@selector(onScreenWake:) name:NSWorkspaceScreensDidWakeNotification object:nil];
    [ws addObserver:self selector:@selector(onWillSleep:) name:NSWorkspaceWillSleepNotification object:nil];
    [ws addObserver:self selector:@selector(onDidWake:) name:NSWorkspaceDidWakeNotification object:nil];
    [ws addObserver:self selector:@selector(onSessionResign:) name:NSWorkspaceSessionDidResignActiveNotification object:nil];
    [ws addObserver:self selector:@selector(onSessionBecome:) name:NSWorkspaceSessionDidBecomeActiveNotification object:nil];
    [[NSNotificationCenter defaultCenter] addObserver:self
                                             selector:@selector(onThermalChange:)
                                                 name:NSProcessInfoThermalStateDidChangeNotification
                                               object:nil];
    [[NSNotificationCenter defaultCenter] addObserver:self
                                             selector:@selector(onScreenParametersChange:)
                                                 name:NSApplicationDidChangeScreenParametersNotification
                                               object:nil];

    // Baseline sample so the menu bar renders live metrics immediately.
    _cpu = [_metrics sampleCpu];
    _mem = [_metrics sampleMemory];
    _net = [_metrics sampleNetwork];
    _power = [_metrics readPowerFull:NO];
    [self pushNetSparklineSample];
    [self updateStatusBarImage];
    [self updateActiveSubscriptions];

    // For measuring and photographing the panel: opens it once the status item's button is on a screen, checking
    // every 0.25 s for up to 3 s.
    if ([defaults boolForKey:@"OpenMenuAtLaunch"]) {
        _launchOpenStepsLeft = 12;
        _launchOpenTimer = [NSTimer scheduledTimerWithTimeInterval:0.25
                                                            target:self
                                                          selector:@selector(stepLaunchOpenPopover:)
                                                          userInfo:nil
                                                           repeats:YES];
    }
}

- (void)stepLaunchOpenPopover:(NSTimer *)timer {
    (void)timer;
    NSStatusBarButton *btn = self.statusItem.button;
    BOOL ready = ![self isSuspended] && btn.window.screen && NSWidth(btn.bounds) > 0.0;
    if (!ready && --_launchOpenStepsLeft > 0) return;
    [_launchOpenTimer invalidate];
    _launchOpenTimer = nil;
    if (!ready || self.popover.shown) return;
    self.popover.behavior = NSPopoverBehaviorApplicationDefined;
    self.popover.animates = NO;
    [NSApp activateIgnoringOtherApps:YES];
    [self.popover showRelativeToRect:btn.bounds ofView:btn preferredEdge:NSRectEdgeMinY];
    self.popover.animates = YES;
}

- (void)applicationWillTerminate:(NSNotification *)notification {
    (void)notification;
    [self stopAllTimersAndPowerSources];
    if (_observedButton) {
        [_observedButton removeObserver:self forKeyPath:@"effectiveAppearance" context:kAppearanceKVOContext];
        _observedButton = nil;
    }
    [[NSWorkspace sharedWorkspace].notificationCenter removeObserver:self];
    [[NSNotificationCenter defaultCenter] removeObserver:self];
}

#pragma mark - Snapshot

// Draws the panel into a PNG and quits: no status item, network, permission prompt or login item.
- (void)runSnapshot:(NSString *)path {
    NSUserDefaults *defaults = [NSUserDefaults standardUserDefaults];
    (void)_popoverController.view;
    _popoverController.expanded = [defaults boolForKey:@"SnapshotExpanded"];
    _popoverController.customizeMode = [defaults boolForKey:@"SnapshotCustomize"];
    [self sampleAllForPanel];
    // CPU usage and network rates are differences between two samples.
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC), dispatch_get_main_queue(), ^{
        [self sampleAllForPanel];
        NSView *view = self->_popoverController.view;
        NSRect bounds = view.bounds;
        NSBitmapImageRep *panel = [view bitmapImageRepForCachingDisplayInRect:bounds];
        [view cacheDisplayInRect:bounds toBitmapImageRep:panel];
        NSBitmapImageRep *out = [[NSBitmapImageRep alloc] initWithBitmapDataPlanes:NULL
                                                                        pixelsWide:panel.pixelsWide
                                                                        pixelsHigh:panel.pixelsHigh
                                                                     bitsPerSample:8
                                                                   samplesPerPixel:4
                                                                          hasAlpha:YES
                                                                          isPlanar:NO
                                                                    colorSpaceName:NSDeviceRGBColorSpace
                                                                       bytesPerRow:0
                                                                      bitsPerPixel:0];
        out.size = bounds.size;
        [NSGraphicsContext saveGraphicsState];
        NSGraphicsContext.currentContext = [NSGraphicsContext graphicsContextWithBitmapImageRep:out];
        [NSApp.effectiveAppearance performAsCurrentDrawingAppearance:^{
            [[NSColor windowBackgroundColor] setFill];
            NSRectFill(bounds);
        }];
        [panel drawInRect:bounds];
        [NSGraphicsContext restoreGraphicsState];
        NSData *png = [out representationUsingType:NSBitmapImageFileTypePNG properties:@{}];
        if (![png writeToFile:path atomically:YES]) fprintf(stderr, "YogaStatus: cannot write %s\n", path.UTF8String);
        [NSApp terminate:nil];
    });
}

- (void)sampleAllForPanel {
    _cpu = [_metrics sampleCpu];
    _mem = [_metrics sampleMemory];
    _net = [_metrics sampleNetwork];
    _details = [_metrics sampleDetails:[_popoverController detailsNeeded] primaryInterface:_net.primaryInterface];
    _power = [_metrics readPowerFull:YES];
    _thermalState = [NSProcessInfo processInfo].thermalState;
    [self pushCpuSparklineSample];
    [self pushNetSparklineSample];
    [self refreshPopoverTelemetry];
}

#pragma mark - Status Items & Menus

- (void)buildStatusBarAndPopover {
    self.statusItem = [[NSStatusBar systemStatusBar] statusItemWithLength:NSVariableStatusItemLength];
    NSStatusBarButton *btn = self.statusItem.button;
    btn.title = @"";
    btn.imagePosition = NSImageOnly;
    if (btn) {
        btn.wantsLayer = YES;
        _barContentLayer = [CALayer layer];
        _barContentLayer.contentsGravity = kCAGravityCenter;
        _barContentLayer.autoresizingMask = kCALayerWidthSizable | kCALayerHeightSizable;
        _barContentLayer.frame = btn.bounds;
        [btn.layer addSublayer:_barContentLayer];
        [btn addObserver:self forKeyPath:@"effectiveAppearance" options:0 context:kAppearanceKVOContext];
        _observedButton = btn;
    }
    btn.target = self;
    btn.action = @selector(togglePopover:);
    [btn sendActionOn:(NSEventMaskLeftMouseDown | NSEventMaskRightMouseDown)];

    self.popover = [[NSPopover alloc] init];
    self.popover.behavior = NSPopoverBehaviorTransient;
    self.popover.animates = YES;
    self.popover.delegate = self;
    self.popover.contentViewController = _popoverController;
    _popoverController.owningPopover = self.popover;
}

// The one More menu, grouped as an app menu: about, updates, customizing, quit.
- (void)buildMoreMenu {
    self.moreMenu = [[NSMenu alloc] initWithTitle:@""];
    self.moreMenu.autoenablesItems = NO;
    NSMenuItem *(^add)(NSString *, SEL, NSString *) = ^NSMenuItem *(NSString *title, SEL action, NSString *key) {
        NSMenuItem *item = [[NSMenuItem alloc] initWithTitle:title action:action keyEquivalent:key];
        item.target = self;
        [self.moreMenu addItem:item];
        return item;
    };
    add([NSString stringWithFormat:L(@"about.menu"), NSProcessInfo.processInfo.processName], @selector(showAbout:), @"");
    [self.moreMenu addItem:[NSMenuItem separatorItem]];
    if (_platformUpdater) {
        _updateMenuItem = add(L(@"update.check"), @selector(handleUpdateAction:), @"");
        add(L(@"menu.changelog"), @selector(showChangelog:), @"");
    }
    if (_toolUpdater) {
        _toolUpdateMenuItem = add(@"", @selector(showToolUpdate:), @"");
        _toolUpdateMenuItem.hidden = YES;
    }
    if (_platformUpdater) [self.moreMenu addItem:[NSMenuItem separatorItem]];
    add(L(@"menu.customize"), @selector(openCustomizeFromMenu:), @",");
    [self.moreMenu addItem:[NSMenuItem separatorItem]];
    add(L(@"app.quit"), @selector(quitApp:), @"q");
}

- (void)rebuildControlItems {
    if (!_controlItems) _controlItems = [NSMutableDictionary dictionary];
    for (YogaControl *control in _controls) {
        BOOL wanted = [_store control:control.identifier inBar:YES];
        NSStatusItem *item = _controlItems[control.identifier];
        if (wanted && !item) {
            item = [[NSStatusBar systemStatusBar] statusItemWithLength:NSSquareStatusItemLength];
            NSImage *img = [NSImage imageWithSystemSymbolName:control.symbol accessibilityDescription:control.label];
            img.template = YES;
            item.button.image = img;
            item.button.toolTip = control.label;
            item.button.target = control;
            item.button.action = @selector(toggle);
            _controlItems[control.identifier] = item;
        } else if (!wanted && item) {
            [[NSStatusBar systemStatusBar] removeStatusItem:item];
            [_controlItems removeObjectForKey:control.identifier];
        }
    }
    [self refreshControlItems];
}

// A control's own menu bar item is dimmed while the control is off, or not yet allowed.
- (void)refreshControlItems {
    for (YogaControl *control in _controls) {
        NSStatusItem *item = _controlItems[control.identifier];
        if (!item) continue;
        item.button.alphaValue = control.state == YogaControlOn ? 1.0 : 0.4;
    }
}

- (void)controlChanged {
    [_popoverController updateControls];
    [self refreshControlItems];
}

#pragma mark - Sparklines & Bar Image

- (void)pushCpuSparklineSample {
    if (!_cpu.valid) return;
    yoga_sparkline_push(_cpuHistory, kYogaSparklineCap, &_cpuHistoryCount, yoga_clamp_percent(_cpu.totalPercent));
}

- (void)pushNetSparklineSample {
    if (!_net.valid) return;
    unsigned rxCount = _netHistoryCount;
    unsigned txCount = _netHistoryCount;
    yoga_sparkline_push(_rxHistory, kYogaSparklineCap, &rxCount, (double)_net.rxBytesPerSec);
    yoga_sparkline_push(_txHistory, kYogaSparklineCap, &txCount, (double)_net.txBytesPerSec);
    _netHistoryCount = rxCount;
}

- (void)observeValueForKeyPath:(NSString *)keyPath
                      ofObject:(id)object
                        change:(NSDictionary<NSKeyValueChangeKey, id> *)change
                       context:(void *)context {
    if (context == kAppearanceKVOContext) {
        __weak typeof(self) weakSelf = self;
        dispatch_async(dispatch_get_main_queue(), ^{
            YogaStatusApp *strongSelf = weakSelf;
            if (!strongSelf || [strongSelf isSuspended]) return;
            [strongSelf updateStatusBarImage];
        });
        return;
    }
    [super observeValueForKeyPath:keyPath ofObject:object change:change context:context];
}

- (BOOL)powerInBar {
    YogaPrefs prefs = _store.prefs;
    return prefs.flags[YogaFlagBarPower] && (_power.online || prefs.flags[YogaFlagBarPowerOnBattery]);
}

- (void)onScreenParametersChange:(NSNotification *)notification {
    (void)notification;
    [_metrics displayChanged];
    if ([self isSuspended]) return;
    [self updateStatusBarImage];
}

- (void)updateStatusBarImage {
    NSStatusBarButton *btn = self.statusItem.button;
    if (!btn || !_barContentLayer) return;

    YogaPrefs prefs = _store.prefs;
    NSString *sig = [_barRenderer signatureForPrefs:prefs cpu:_cpu memory:_mem network:_net power:_power];
    NSAppearance *appearance = btn.effectiveAppearance ?: [NSAppearance currentDrawingAppearance];
    NSAppearanceName appearanceName = appearance.name ?: @"";
    CGFloat scale = btn.window.backingScaleFactor;
    if (scale < 1.0) scale = [NSScreen mainScreen].backingScaleFactor;
    if (scale < 1.0) scale = 1.0;

    if (!yoga_bar_should_render(&_barState,
                                 [sig isEqualToString:_lastBarSignature],
                                 [appearanceName isEqualToString:_lastAppearanceName],
                                 scale)) {
        return;
    }

    CGFloat newWidth = 0.0;
    CGImageRef cgImg = [_barRenderer createBarCGImageForPrefs:prefs
                                                          cpu:_cpu
                                                       memory:_mem
                                                      network:_net
                                                        power:_power
                                                   appearance:appearance
                                                        scale:scale
                                                     outWidth:&newWidth];
    if (!cgImg) return;

    _lastBarSignature = sig;
    _lastAppearanceName = [appearanceName copy];

    if (yoga_bar_commit_needs_resize(&_barState, newWidth, scale)) {
        self.statusItem.length = newWidth;
    }

    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    _barContentLayer.contentsScale = scale;
    _barContentLayer.contents = (__bridge id)cgImg;
    [CATransaction commit];
    CGImageRelease(cgImg);
}

- (void)refreshPopoverTelemetry {
    [_popoverController updateWithCpu:_cpu
                         cpuSparkline:_cpuHistory
                             cpuCount:_cpuHistoryCount
                               memory:_mem
                              details:_details
                              network:_net
                          rxSparkline:_rxHistory
                          txSparkline:_txHistory
                             netCount:_netHistoryCount
                                power:_power
                         thermalState:_thermalState];
}

- (void)refreshUpdateState {
    switch (_platformUpdater.state) {
        case YogaUpdateStateIdle:
            _updateMenuItem.title = L(@"update.check");
            _updateMenuItem.enabled = YES;
            break;
        case YogaUpdateStateChecking:
            _updateMenuItem.title = L(@"update.checking");
            _updateMenuItem.enabled = NO;
            break;
        case YogaUpdateStateUpToDate:
            _updateMenuItem.title = L(@"update.upToDate");
            _updateMenuItem.enabled = YES;
            break;
        case YogaUpdateStateAvailable:
            _updateMenuItem.title = [NSString stringWithFormat:L(@"update.available"),
                                     _platformUpdater.latestAvailableVersion ?: @""];
            _updateMenuItem.enabled = YES;
            break;
        case YogaUpdateStateFailed:
            _updateMenuItem.title = L(@"update.failed");
            _updateMenuItem.enabled = YES;
            break;
    }
    [_popoverController updatePlatformRelease:_platformUpdater.state
                                latestVersion:_platformUpdater.latestAvailableVersion];
    BOOL toolUpdate = _toolUpdater.state == YogaUpdateStateAvailable;
    _toolUpdateMenuItem.hidden = !toolUpdate;
    if (toolUpdate) {
        _toolUpdateMenuItem.title = [NSString stringWithFormat:L(@"update.to"), _toolUpdater.latestAvailableVersion];
    }
    [_popoverController setToolUpdateAvailable:toolUpdate];
}

#pragma mark - Timers, Power Sources, and Zero-Wakeup Sleep Lifecycle

- (BOOL)isSuspended {
    return _screenAsleep || !_sessionActive;
}

- (void)attachLimitedPowerSource {
    if (_limitedPowerSource) return;
    _limitedPowerSource = IOPSCreateLimitedPowerNotification(limitedPowerCallback, (__bridge void *)self);
    if (_limitedPowerSource) {
        CFRunLoopAddSource(CFRunLoopGetMain(), _limitedPowerSource, kCFRunLoopCommonModes);
    }
}

- (void)detachLimitedPowerSource {
    if (!_limitedPowerSource) return;
    CFRunLoopRemoveSource(CFRunLoopGetMain(), _limitedPowerSource, kCFRunLoopCommonModes);
    CFRelease(_limitedPowerSource);
    _limitedPowerSource = NULL;
}

- (void)stopAllTimersAndPowerSources {
    [_launchOpenTimer invalidate];
    _launchOpenTimer = nil;
    [_idleTimer invalidate];
    _idleTimer = nil;
    _idleTimerInterval = 0.0;
    [_popoverTimer invalidate];
    _popoverTimer = nil;
    [self detachLimitedPowerSource];
}

- (void)updateActiveSubscriptions {
    if ([self isSuspended]) {
        if (self.popover.shown) {
            [self.popover performClose:nil];
        }
        [self stopAllTimersAndPowerSources];
        return;
    }

    [self attachLimitedPowerSource];

    if (_popoverOpen) {
        [_idleTimer invalidate];
        _idleTimer = nil;
        _idleTimerInterval = 0.0;

        // The open panel refreshes every second, the shortest interval offered.
        if (!_popoverTimer) {
            _popoverTimer = [NSTimer timerWithTimeInterval:kYogaRefreshChoices[0]
                                                    target:self
                                                  selector:@selector(tickPopoverOpen:)
                                                  userInfo:nil
                                                   repeats:YES];
            _popoverTimer.tolerance = 0.1 * kYogaRefreshChoices[0];
            [[NSRunLoop mainRunLoop] addTimer:_popoverTimer forMode:NSRunLoopCommonModes];
        }
        return;
    }

    [_popoverTimer invalidate];
    _popoverTimer = nil;

    YogaPrefs prefs = _store.prefs;
    BOOL needIdleTimer = prefs.flags[YogaFlagBarCpu] || prefs.flags[YogaFlagBarMemory] ||
                         prefs.flags[YogaFlagBarNetwork] || [self powerInBar];
    double desiredIv = prefs.refreshSec;

    if (needIdleTimer) {
        if (_idleTimer && fabs(_idleTimerInterval - desiredIv) > 0.05) {
            [_idleTimer invalidate];
            _idleTimer = nil;
        }
        if (!_idleTimer) {
            _idleTimerInterval = desiredIv;
            _idleTimer = [NSTimer timerWithTimeInterval:desiredIv
                                                 target:self
                                               selector:@selector(tickIdle:)
                                               userInfo:nil
                                                repeats:YES];
            _idleTimer.tolerance = 0.25 * desiredIv;
            [[NSRunLoop mainRunLoop] addTimer:_idleTimer forMode:NSDefaultRunLoopMode];
        }
    } else if (_idleTimer) {
        [_idleTimer invalidate];
        _idleTimer = nil;
        _idleTimerInterval = 0.0;
    }
}

- (void)onScreenSleep:(NSNotification *)n   { (void)n; _screenAsleep = YES; [self updateActiveSubscriptions]; }
- (void)onWillSleep:(NSNotification *)n     { (void)n; _screenAsleep = YES; [self updateActiveSubscriptions]; }
- (void)onScreenWake:(NSNotification *)n    { (void)n; _screenAsleep = NO; [self resumeAfterWake]; }
- (void)onDidWake:(NSNotification *)n       { (void)n; _screenAsleep = NO; [self resumeAfterWake]; }
- (void)onSessionResign:(NSNotification *)n { (void)n; _sessionActive = NO; [self updateActiveSubscriptions]; }
- (void)onSessionBecome:(NSNotification *)n { (void)n; _sessionActive = YES; [self resumeAfterWake]; }

- (void)resumeAfterWake {
    if ([self isSuspended]) return;
    _power = [_metrics readPowerFull:_popoverOpen];
    _cpu = [_metrics sampleCpu];
    _mem = [_metrics sampleMemory];
    _net = [_metrics sampleNetwork];
    [self pushCpuSparklineSample];
    [self pushNetSparklineSample];
    [self updateStatusBarImage];
    [self updateActiveSubscriptions];
    if (_popoverOpen) {
        _details = [_metrics sampleDetails:[_popoverController detailsNeeded] primaryInterface:_net.primaryInterface];
        [self refreshPopoverTelemetry];
    }
}

- (void)applyThermalStateChange {
    _thermalState = [NSProcessInfo processInfo].thermalState;
    if (_popoverOpen) {
        [self refreshPopoverTelemetry];
    }
}

- (void)onThermalChange:(NSNotification *)n {
    (void)n;
    // NSProcessInfoThermalStateDidChangeNotification may arrive on a background queue;
    // serialize ivar updates and AppKit view mutations onto the main queue.
    __weak typeof(self) weakSelf = self;
    dispatch_async(dispatch_get_main_queue(), ^{
        [weakSelf applyThermalStateChange];
    });
}

- (void)handleLimitedPowerEvent {
    if ([self isSuspended]) return;
    _power = [_metrics readPowerFull:_popoverOpen];
    [self updateActiveSubscriptions];
    [self updateStatusBarImage];
    if (_popoverOpen) {
        [self refreshPopoverTelemetry];
    }
}

- (void)tickIdle:(NSTimer *)timer {
    (void)timer;
    if ([self isSuspended] || _popoverOpen) return;
    [self sampleForBar];
    [self updateStatusBarImage];
}

// What the menu bar shows and has no sample of yet, or every tick.
- (void)sampleForBar {
    YogaPrefs prefs = _store.prefs;
    if (prefs.flags[YogaFlagBarCpu]) {
        _cpu = [_metrics sampleCpu];
        [self pushCpuSparklineSample];
    }
    if (prefs.flags[YogaFlagBarMemory]) _mem = [_metrics sampleMemory];
    if (prefs.flags[YogaFlagBarNetwork]) {
        _net = [_metrics sampleNetwork];
        [self pushNetSparklineSample];
    }
    if ([self powerInBar]) _power = [_metrics readPowerFull:_popoverOpen];
}

- (void)tickPopoverOpen:(NSTimer *)timer {
    (void)timer;
    if (!_popoverOpen || [self isSuspended]) return;
    [self sampleAllForPanel];
    [self updateStatusBarImage];
}

#pragma mark - Popover Opening & NSPopoverDelegate

- (void)togglePopover:(id)sender {
    (void)sender;
    NSStatusBarButton *btn = self.statusItem.button;
    if (!btn) return;

    self.popover.behavior = NSPopoverBehaviorTransient;

    NSEvent *ev = [NSApp currentEvent];
    BOOL isRightClick = ev.type == NSEventTypeRightMouseDown ||
                        (ev.type == NSEventTypeLeftMouseDown && (ev.modifierFlags & NSEventModifierFlagControl));
    if (isRightClick) {
        if (self.popover.shown) {
            [self.popover performClose:nil];
        }
        [self popoverRequestShowMoreMenuFromView:btn];
        return;
    }

    if (self.popover.shown) {
        [self.popover performClose:nil];
    } else {
        uint64_t nowTick = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
        if (_lastPopoverCloseTick > 0 && nowTick >= _lastPopoverCloseTick &&
            (nowTick - _lastPopoverCloseTick) < 150000000ULL) {
            return;
        }
        [NSApp activateIgnoringOtherApps:YES];
        [self.popover showRelativeToRect:btn.bounds ofView:btn preferredEdge:NSRectEdgeMinY];
    }
}

- (void)popoverWillShow:(NSNotification *)notification {
    (void)notification;
    _popoverOpen = YES;
    for (YogaControl *control in _controls) [control refresh];
    [self sampleAllForPanel];
    [self updateStatusBarImage];
    [self refreshUpdateState];
    [self updateActiveSubscriptions];
    [_toolUpdater checkIfDue];
    [_platformUpdater checkIfDue];
}

- (void)popoverDidClose:(NSNotification *)notification {
    (void)notification;
    _popoverOpen = NO;
    _lastPopoverCloseTick = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
    if (_popoverController.isCustomizeMode) {
        _popoverController.customizeMode = NO;
    }
    [self updateActiveSubscriptions];
}

#pragma mark - YogaStatusPopoverDelegate & Menu Actions

// After the store changed: the menu bar, its control items, the timers and the panel follow it.
- (void)prefsChanged {
    [self sampleForBar];
    [self rebuildControlItems];
    for (YogaControl *control in _controls) [control refresh];
    [_popoverController prefsChanged];
    [self updateStatusBarImage];
    [self updateActiveSubscriptions];
}

- (void)popoverDidChangePrefs:(YogaPrefs)prefs {
    [_store save:prefs];
    [self prefsChanged];
}

- (void)popoverDidPlaceControl:(YogaControl *)control inBar:(BOOL)bar shown:(BOOL)shown {
    [_store setControl:control.identifier inBar:bar shown:shown];
    [self prefsChanged];
}

- (void)popoverDidResetPrefs {
    [_store reset];
    [self prefsChanged];
}

- (void)showAlert:(NSString *)title text:(NSString *)text {
    if (self.popover.shown) [self.popover performClose:nil];
    NSAlert *alert = [[NSAlert alloc] init];
    alert.alertStyle = NSAlertStyleWarning;
    alert.messageText = title;
    alert.informativeText = text ?: @"";
    [NSApp activateIgnoringOtherApps:YES];
    [alert runModal];
}

- (void)popoverRequestLaunchAtLogin:(BOOL)enabled {
    NSError *error = nil;
    BOOL ok = enabled ? [SMAppService.mainAppService registerAndReturnError:&error]
                      : [SMAppService.mainAppService unregisterAndReturnError:&error];
    if (!ok) [self showAlert:L(@"login.errorTitle") text:error.localizedDescription];
    _popoverController.launchAtLogin = SMAppService.mainAppService.status == SMAppServiceStatusEnabled;
}

// The author pill opens the project of the author it names.
- (void)popoverRequestOpenProjectURL {
    NSURL *url = _profile.platformURL ?: _toolURL;
    if (url) [[NSWorkspace sharedWorkspace] openURL:url];
}

- (void)popoverRequestShowChangelog {
    if (!_platformUpdater) return;
    if (self.popover.shown) [self.popover performClose:nil];
    [_platformUpdater showChangelogPanel];
}

- (void)popoverRequestShowMoreMenuFromView:(NSView *)anchorView {
    [self refreshUpdateState];
    NSPoint pt = NSMakePoint(0.0, anchorView.bounds.size.height + 4.0);
    [self.moreMenu popUpMenuPositioningItem:nil atLocation:pt inView:anchorView];
}

- (void)openCustomizeFromMenu:(id)sender {
    (void)sender;
    NSStatusBarButton *btn = self.statusItem.button;
    if (!btn) return;
    _popoverController.customizeMode = YES;
    if (!self.popover.shown) {
        [NSApp activateIgnoringOtherApps:YES];
        [self.popover showRelativeToRect:btn.bounds ofView:btn preferredEdge:NSRectEdgeMinY];
    }
}

- (void)handleUpdateAction:(id)sender {
    (void)sender;
    if (_platformUpdater.state == YogaUpdateStateAvailable) {
        [self popoverRequestShowChangelog];
    } else {
        [_platformUpdater checkNow];
    }
}

- (void)showChangelog:(id)sender {
    (void)sender;
    [self popoverRequestShowChangelog];
}

- (void)showToolUpdate:(id)sender {
    (void)sender;
    if (self.popover.shown) [self.popover performClose:nil];
    [_toolUpdater showChangelogPanel];
}

- (void)showAbout:(id)sender {
    (void)sender;
    if (self.popover.shown) {
        [self.popover performClose:nil];
    }
    NSMutableParagraphStyle *center = [[NSMutableParagraphStyle alloc] init];
    center.alignment = NSTextAlignmentCenter;
    center.lineSpacing = 3.0;
    NSDictionary *base = @{
        NSFontAttributeName: [NSFont systemFontOfSize:11.5],
        NSForegroundColorAttributeName: [NSColor labelColor],
        NSParagraphStyleAttributeName: center,
    };
    NSMutableAttributedString *credits = [[NSMutableAttributedString alloc] init];
    void (^text)(NSString *) = ^(NSString *s) {
        [credits appendAttributedString:[[NSAttributedString alloc] initWithString:s attributes:base]];
    };
    void (^link)(NSString *, NSURL *) = ^(NSString *s, NSURL *url) {
        NSMutableDictionary *attrs = [base mutableCopy];
        if (url) attrs[NSLinkAttributeName] = url;
        [credits appendAttributedString:[[NSAttributedString alloc] initWithString:s attributes:attrs]];
    };

    NSDictionary *info = [NSBundle mainBundle].infoDictionary;
    text([NSString stringWithFormat:@"%@\n%@\n", [NSString stringWithFormat:L(@"about.author"), info[@"YogaStatusAuthor"]],
          L(@"about.license")]);
    text(L(@"about.project"));
    link([_toolURL.host stringByAppendingString:_toolURL.path], _toolURL);
    text(@"\n\n");

    text([L(@"about.profile") stringByAppendingString:@"\n"]);
    if (!_profile.path) {
        text(L(@"about.profile.generic"));
    } else {
        NSString *name = _profile.platformName ?: _profile.path;
        text([[NSString stringWithFormat:L(@"about.profile.device"), _metrics.machineName, name] stringByAppendingString:@"\n"]);
        if (_profile.platformVersion) {
            text([[NSString stringWithFormat:@"%@ %@", name,
                   YogaVersionLabel(_profile.platformVersion, _profile.platformCommit)] stringByAppendingString:@"\n"]);
        }
        if (_profile.platformAuthor) {
            text([[NSString stringWithFormat:L(@"about.author"), _profile.platformAuthor] stringByAppendingString:@"\n"]);
        }
        if (_profile.platformURL) {
            text(L(@"about.project"));
            link([_profile.platformURL.host stringByAppendingString:_profile.platformURL.path], _profile.platformURL);
            text(@"\n");
        }
        if (_profile.noticesURL) {
            text(L(@"about.notices"));
            link(L(@"about.noticesLink"), _profile.noticesURL);
        }
    }

    NSMutableDictionary<NSAboutPanelOptionKey, id> *opts = [NSMutableDictionary dictionary];
    opts[NSAboutPanelOptionApplicationName] = NSProcessInfo.processInfo.processName;
    opts[NSAboutPanelOptionApplicationVersion] = YogaVersionLabel(_toolVersion, _toolCommit);
    opts[NSAboutPanelOptionVersion] = @"";
    opts[NSAboutPanelOptionCredits] = credits;
    [NSApp activateIgnoringOtherApps:YES];
    [NSApp orderFrontStandardAboutPanelWithOptions:opts];
}

- (void)quitApp:(id)sender {
    (void)sender;
    [NSApp terminate:nil];
}

@end

static void limitedPowerCallback(void *context) {
    YogaStatusApp *app = (__bridge YogaStatusApp *)context;
    [app handleLimitedPowerEvent];
}

int main(void) {
    @autoreleasepool {
        NSApplication *app = [NSApplication sharedApplication];
        [app setActivationPolicy:NSApplicationActivationPolicyAccessory];
        YogaStatusApp *delegate = [[YogaStatusApp alloc] init];
        app.delegate = delegate;
        [app run];
    }
    return 0;
}
