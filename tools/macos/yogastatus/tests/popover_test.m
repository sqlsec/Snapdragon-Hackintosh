// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "StatusPopoverView.h"
#import "StatusFormat.h"
#include <assert.h>

// Preferences come from the registration domain only, so a run writes nothing to the user's defaults.
static YogaPrefStore *store(BOOL expanded, BOOL compute) {
    return [[YogaPrefStore alloc] initWithProfileDefaults:@{
        @"ShowPanelCompute": @(compute),
        @"ShowPanelNetwork": @YES,
        @"ShowPanelPower": @YES,
        @"ExpandAllDetails": @(expanded),
    }];
}

// The panel as the profile given with -ProfilePath configures it, with the YOGA facts in place of this Mac's.
static YogaPanelModel *model(YogaProfile *profile, YogaPrefStore *prefs) {
    YogaMetricsCollector *metrics = [[YogaMetricsCollector alloc] initWithProfile:profile];
    YogaPanelModel *m = [YogaPanelModel modelWithProfile:profile metrics:metrics
                                                  controls:YogaMakeControls(profile, prefs)];
    m.deviceName = @"YOGA Air 14s";
    m.macOSLabel = @"macOS 27.3";
    m.platformVersion = @"0.1.0";
    m.platformCommit = @"abc1234def";
    m.author = @"sqlsec";
    m.gpuName = @"Qualcomm Adreno X1-85";
    m.kernelRelease = @"25.0.0";
    return m;
}

static YogaStatusPopoverController *panel(YogaProfile *profile, BOOL expanded) {
    YogaPrefStore *prefs = store(expanded, YES);
    YogaStatusPopoverController *c = [[YogaStatusPopoverController alloc] initWithModel:model(profile, prefs)
                                                                                    store:prefs];
    (void)c.view;
    return c;
}

static YogaPowerSample fixturePower(void) {
    YogaPowerSample p = { .valid = YES, .batteryInstalled = YES, .online = YES, .charging = YES, .percent = 76,
                           .temperatureC = 32, .temperatureValid = YES, .timeToFullMin = 125,
                           .adapterDescription = "pd charger", .adapterRatedW = 65, .healthValid = YES,
                           .healthPct = 100, .cyclesValid = YES, .cycleCount = 1500, .inputMv = 11000,
                           .inputMa = 5900, .inputMeasured = YES, .inputW = 38.2, .loadW = 15,
                           .batteryW = 14.1, .fastCharging = YES };
    return p;
}

static void feedPower(YogaStatusPopoverController *c, double totalGiB, double swapGiB, int pressure,
                      YogaPowerSample p, NSProcessInfoThermalState thermal) {
    const uint64_t gib = 1ULL << 30;
    double history[kYogaSparklineCap] = { 10, 20, 15, 30, 25, 23 };
    YogaCpuSample cpu = { .valid = YES, .totalPercent = 23, .userPercent = 15, .systemPercent = 8 };
    uint64_t total = (uint64_t)(totalGiB * gib);
    YogaMemSample mem = { .valid = YES, .totalBytes = total, .usedBytes = total / 1000 * 999,
                           .appBytes = total / 10 * 7, .wiredBytes = total / 10 * 2, .compressedBytes = total / 10,
                           .usedPercent = 99.9 };
    YogaPanelDetails d = { .available = YogaAvailableClusterFreq | YogaAvailableCpuTemp | YogaAvailableSpeedLimit |
                                         YogaAvailableGpuFreq | YogaAvailableThermalState,
                            .clusterCount = 3, .cpuTempValid = YES, .cpuTempC = 45, .thermalStateValid = YES,
                            .thermalState = 1, .speedLimitValid = YES,
                            .speedLimitPct = 100, .loadValid = YES, .load = { 11.5, 1.2, 0.9 }, .swapValid = YES,
                            .swapUsedBytes = (uint64_t)(swapGiB * gib), .pressureValid = YES,
                            .pressureLevel = pressure, .addressInterface = "en10", .address = "192.0.2.10",
                            .gpuIrqActive = NO, .gpuTempValid = YES, .gpuTempC = 38, .skinTempValid = YES,
                            .skinTempC = 40, .gpuFreqValid = YES, .gpuCurValid = YES, .gpuCurMhz = 390,
                            .gpuMaxMhz = 1250, .gpuLimitMhz = 1250,
                            .displayValid = YES, .displayWidthPx = 2800, .displayHeightPx = 2000,
                            .displayRefreshHz = 144, .brightnessValid = YES, .brightnessPct = 100,
                            .storageValid = YES, .storageTotalBytes = 1907 * gib, .storageUsedBytes = 1000 * gib,
                            .uptimeSeconds = 99 * 86400 + 23 * 3600 };
    d.clusters[0] = (YogaClusterInfo){ .cores = 2, .freqValid = YES, .mhz = 3417.6, .limitMhz = 0 };
    d.clusters[1] = (YogaClusterInfo){ .cores = 4, .freqValid = YES, .mhz = 2515.2, .limitMhz = 0 };
    d.clusters[2] = (YogaClusterInfo){ .cores = 4, .freqValid = YES, .mhz = 1190.4, .limitMhz = 0 };
    YogaNetSample net = { .valid = YES, .activeLink = YES, .primaryKind = YogaNetLinkWiFi, .primaryInterface = "en0",
                           .rxBytesPerSec = 1258291, .txBytesPerSec = 30720, .totalRxPackets = 123456789,
                           .totalTxPackets = 98765432, .totalErrors = 12345 };
    [c updateWithCpu:cpu cpuSparkline:history cpuCount:6 memory:mem details:d network:net rxSparkline:history
         txSparkline:history netCount:6 power:p thermalState:thermal];
}

static void feed(YogaStatusPopoverController *c, double totalGiB, double swapGiB, int pressure) {
    feedPower(c, totalGiB, swapGiB, pressure, fixturePower(), NSProcessInfoThermalStateNominal);
}

// Kernel thermal state overrides a nominal ProcessInfo state, and the badge distinguishes a measured
// input power from the adapter's rating.
static void testThermalAndPower(YogaProfile *profile) {
    YogaStatusPopoverController *c = panel(profile, NO);
    feed(c, 16, 0, 1);
    assert([[c valueForKey:@"thermalState"] isEqualToString:L(@"thermal.serious")]);
    id pill = [c valueForKey:@"powerBadgePill"];
    NSString *badge = [pill valueForKey:@"text"];
    assert([badge isEqualToString:YogaJoin(@[@"pd charger", YogaWatts(38.2)])]);

    YogaPowerSample rated = fixturePower();
    rated.inputMeasured = NO;
    rated.inputW = 0;
    rated.batteryW = 14.1;
    feedPower(c, 16, 0, 1, rated, NSProcessInfoThermalStateNominal);
    badge = [pill valueForKey:@"text"];
    NSString *want = YogaJoin(@[@"pd charger",
                                [NSString stringWithFormat:L(@"panel.power.ratedBadge"), YogaWatts(65)]]);
    assert([badge isEqualToString:want]);

    // PLD telemetry reports input power without VBUS voltage/current; the input row shows watts.
    YogaPowerSample pld = fixturePower();
    pld.inputMv = 0;
    pld.inputMa = 0;
    pld.inputMeasured = YES;
    pld.inputW = 29.09;
    feedPower(c, 16, 0, 1, pld, NSProcessInfoThermalStateNominal);
    NSTextField *inputRow = [c valueForKey:@"powerInputRow"];
    assert([inputRow.stringValue isEqualToString:YogaWatts(29.09)]);
    badge = [pill valueForKey:@"text"];
    assert([badge isEqualToString:YogaJoin(@[@"pd charger", YogaWatts(29.09)])]);
}

static unsigned truncated(NSView *view) {
    unsigned n = 0;
    for (NSView *sub in view.subviews) {
        if (sub.hidden) continue;
        if ([sub isKindOfClass:[NSTextField class]]) {
            NSTextField *f = (NSTextField *)sub;
            CGFloat need = [f.cell cellSizeForBounds:NSMakeRect(0, 0, CGFLOAT_MAX, f.frame.size.height)].width;
            if (need > f.frame.size.width + 0.5) {
                fprintf(stderr, "truncated: \"%s\" needs %.1f, has %.1f\n", f.stringValue.UTF8String, need,
                        f.frame.size.width);
                ++n;
            }
        }
        n += truncated(sub);
    }
    return n;
}

// Memory of 8 to 128 GiB nearly full, swap up to tens of GiB, every pressure level: no text may be cut off.
static void testNothingTruncated(YogaProfile *profile) {
    YogaStatusPopoverController *c = panel(profile, YES);
    const double totals[] = { 8, 16, 24, 64, 128 };
    const double swaps[] = { 0, 0.1, 9.96, 45.5, 99.4 };
    const int pressures[] = { 1, 2, 4 };
    unsigned failures = 0;
    for (unsigned t = 0; t < 5; ++t) {
        for (unsigned w = 0; w < 5; ++w) {
            for (unsigned p = 0; p < 3; ++p) {
                feed(c, totals[t], swaps[w], pressures[p]);
                failures += truncated(c.view);
            }
        }
    }
    assert(failures == 0);
}

static void assertInside(NSView *view, NSView *parent) {
    assert(NSContainsRect(parent.bounds, view.frame));
}

// The visible rows of a card's details stack 17 points apart inside the card.
static void assertRows(NSView *list, NSView *card) {
    if (list.hidden) return;
    assert(NSMaxY(list.frame) <= NSHeight(card.frame));
    NSRect previous = NSZeroRect;
    for (NSView *row in list.subviews) {
        if (row.hidden || ![row isKindOfClass:[NSTextField class]]) continue;
        assertInside(row, list);
        if (!NSIsEmptyRect(previous) && NSMinY(row.frame) != NSMinY(previous)) {
            assert(NSMinY(row.frame) == NSMinY(previous) + 17.0);
        }
        previous = row.frame;
    }
}

// The cards stack 8 points apart across the full width in the order of the panel, the popover fits them, every row
// and button stays inside its card, and the header's pills follow its labels.
static void testLayout(YogaProfile *profile) {
    CGFloat collapsedPower = 0;
    for (int expanded = 0; expanded < 2; ++expanded) {
        YogaStatusPopoverController *c = panel(profile, expanded);
        feed(c, 16, 0, 1);
        NSMutableArray<NSString *> *order = [@[@"computeRow", @"netCard", @"powerCard", @"hwCard", @"expandToggleBtn",
                                               @"controlsCard"] mutableCopy];
        if (!expanded) [order removeObject:@"hwCard"];
        CGFloat y = 0.0;
        for (NSString *name in order) {
            NSView *card = [c valueForKey:name];
            assert(!card.hidden && NSMinX(card.frame) == 0.0 && NSWidth(card.frame) == 336.0);
            assert(NSMinY(card.frame) == (y > 0.0 ? y + 8.0 : 0.0));
            y = NSMaxY(card.frame);
        }
        assert(((NSView *)[c valueForKey:@"hwCard"]).hidden == !expanded);
        assert(NSHeight(((NSView *)[c valueForKey:@"dashboardGroup"]).frame) == y);
        assert(c.preferredContentSize.height == 60.0 + y + 12.0);

        NSView *cpu = [c valueForKey:@"cpuCard"], *mem = [c valueForKey:@"memCard"];
        assert(NSEqualSizes(cpu.frame.size, mem.frame.size) && NSMinX(mem.frame) == NSMaxX(cpu.frame) + 8.0);
        assert(NSHeight(cpu.frame) == NSHeight(((NSView *)[c valueForKey:@"computeRow"]).frame));
        NSView *power = [c valueForKey:@"powerCard"];
        if (!expanded) collapsedPower = NSHeight(power.frame);
        else assert(NSHeight(power.frame) > collapsedPower);
        for (NSArray *pair in @[@[@"cpuDetail", @"cpuCard"], @[@"memDetail", @"memCard"], @[@"netDetail", @"netCard"],
                                @[@"powerDetail", @"powerCard"], @[@"hwDetail", @"hwCard"]]) {
            NSView *list = [c valueForKey:pair[0]], *card = [c valueForKey:pair[1]];
            if (card.hidden) continue;
            assert(list.hidden == !expanded);
            assertRows(list, card);
        }
        for (NSString *name in @[@"controlsCard"]) {
            NSView *card = [c valueForKey:name];
            for (NSView *button in card.subviews) {
                if (!button.hidden) assertInside(button, card);
            }
        }

        NSView *title = [c valueForKey:@"titleLabel"], *version = [c valueForKey:@"versionPill"];
        NSView *os = [c valueForKey:@"macOSField"], *author = [c valueForKey:@"authorPill"];
        NSView *more = [c valueForKey:@"moreBtn"];
        assert(NSMinX(version.frame) > NSMaxX(title.frame) && NSMaxX(version.frame) < NSMinX(more.frame));
        assert(NSMinX(author.frame) > NSMaxX(os.frame) && NSMaxX(author.frame) < NSMinX(more.frame));
    }
}

int main(void) {
    @autoreleasepool {
        [NSApplication sharedApplication];
        // Run with -ProfilePath naming the 83ED profile and the localizations beside the binary.
        assert(![NSLocalizedString(@"panel.cpu.title", nil) isEqualToString:@"panel.cpu.title"]);
        YogaProfile *profile = [YogaProfile load];
        assert(profile.path.length > 0);
        assert(profile.controls.count == 0);
        assert(profile.networkClasses.count > 0);
        assert([profile source:@"cluster_freq"] != nil);
        assert([profile source:@"gpu_temp"] != nil);
        assert([profile source:@"thermal_state"] != nil);

        YogaPrefStore *prefs = store(NO, YES);
        YogaStatusPopoverController *controller = [[YogaStatusPopoverController alloc]
            initWithModel:model(profile, prefs) store:prefs];
        NSView *root = controller.view;
        NSView *container = root.subviews.firstObject;
        NSSize dashboard = root.frame.size;
        controller.customizeMode = YES;

        // Stand in for the origin assigned by NSPopover after the mode switch.
        [root setFrameOrigin:NSMakePoint(13, 9)];
        NSRect customize = root.frame;
        assert(!NSEqualSizes(customize.size, dashboard));
        [controller prefsChanged];
        assert(NSEqualRects(root.frame, customize));
        assert(NSEqualRects(container.frame, root.bounds));

        controller.customizeMode = NO;
        assert(NSEqualSizes(root.frame.size, dashboard));
        assert(NSEqualPoints(root.frame.origin, customize.origin));
        assert(NSEqualRects(container.frame, root.bounds));

        // When hosted in an NSPopover, relayout must drive NSPopover.contentSize without
        // mutating the content view frame directly (which prevents NSPopover from growing
        // its window when expanding details and clips the top).
        NSPopover *popover = [[NSPopover alloc] init];
        YogaStatusPopoverController *hosted = [[YogaStatusPopoverController alloc] initWithModel:model(profile, prefs)
                                                                                             store:prefs];
        popover.contentViewController = hosted;
        hosted.owningPopover = popover;
        NSView *hostedRoot = hosted.view;
        NSSize collapsed = hosted.preferredContentSize;
        assert(NSEqualSizes(popover.contentSize, collapsed));
        [hostedRoot setFrameOrigin:NSMakePoint(13, 9)];
        NSRect beforeExpand = hostedRoot.frame;
        hosted.expanded = YES;
        assert(hosted.preferredContentSize.height > collapsed.height);
        assert(NSEqualSizes(popover.contentSize, hosted.preferredContentSize));
        assert(NSEqualPoints(hostedRoot.frame.origin, beforeExpand.origin));
        assert(NSEqualSizes(hostedRoot.frame.size, beforeExpand.size));

        testNothingTruncated(profile);
        testLayout(profile);
        testThermalAndPower(profile);
    }
    return 0;
}
