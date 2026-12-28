// SPDX-License-Identifier: BSD-2-Clause-Patent
// Retina offscreen CGImage renderer for the YogaStatus menu bar item
// (single-line SF Symbol metrics plus optional dual-row network throughput mode).
#import "MenuBarRenderer.h"
#import "StatusFormat.h"
#include <math.h>
#include <string.h>

static const CGFloat kBarHeight       = 22.0;
static const CGFloat kOuterMarginX    = 4.0;
static const CGFloat kItemGapX        = 11.0;
static const CGFloat kIconTextGapX    = 4.0;
static const CGFloat kNetDualColWidth = 64.0;

// What the power item shows: measured charger input when available, else measured battery charge power
// (the adapter's rating is not a measurement); on battery, the measured discharge draw.
static NSString *barPower(YogaPowerSample power) {
    if (!power.valid) return @"--";
    return YogaWatts(yoga_bar_power_w(power.online, power.inputMeasured, power.inputW,
                                      power.batteryW, power.loadW));
}

static NSImage *makeBarSymbol(NSString *name, CGFloat ptSize, NSFontWeight weight, NSImageSymbolScale scale) {
    NSImageSymbolConfiguration *cfg =
        [NSImageSymbolConfiguration configurationWithPointSize:ptSize weight:weight scale:scale];
    NSImage *img = [[NSImage imageWithSystemSymbolName:name accessibilityDescription:nil]
                    imageWithSymbolConfiguration:cfg];
    img.template = YES;
    return img;
}

@implementation YogaMenuBarRenderer {
    NSFont *_barFont;
    NSFont *_netDualFont;
    NSImage *_cpuIcon;
    NSImage *_memIcon;
    NSImage *_netDownIcon;
    NSImage *_netUpIcon;
    NSImage *_boltIcon;
    NSImage *_boltFastIcon;
    NSImage *_gaugeIcon;
    // The least width of each value, so the items do not jitter as digits change.
    CGFloat _pctW;
    CGFloat _netW;
    CGFloat _powerW;
    CGFloat _lineH;
}

- (instancetype)init {
    self = [super init];
    if (!self) return nil;
    CGFloat barSize = [NSFont menuBarFontOfSize:0].pointSize;
    _barFont = [NSFont monospacedDigitSystemFontOfSize:barSize weight:NSFontWeightRegular];
    _netDualFont = [NSFont monospacedDigitSystemFontOfSize:8.5 weight:NSFontWeightSemibold];

    _cpuIcon = makeBarSymbol(@"cpu", barSize, NSFontWeightRegular, NSImageSymbolScaleMedium);
    _memIcon = makeBarSymbol(@"square.stack.3d.up", barSize, NSFontWeightRegular, NSImageSymbolScaleMedium);
    _netDownIcon = makeBarSymbol(@"arrow.down", barSize - 1.5, NSFontWeightSemibold, NSImageSymbolScaleSmall);
    _netUpIcon = makeBarSymbol(@"arrow.up", barSize - 1.5, NSFontWeightSemibold, NSImageSymbolScaleSmall);
    _boltIcon = makeBarSymbol(@"bolt", barSize, NSFontWeightRegular, NSImageSymbolScaleMedium);
    _boltFastIcon = makeBarSymbol(@"bolt.fill", barSize, NSFontWeightRegular, NSImageSymbolScaleMedium);
    _gaugeIcon = makeBarSymbol(@"gauge.with.dots.needle.33percent", barSize, NSFontWeightRegular,
                               NSImageSymbolScaleMedium);
    NSDictionary *attrs = @{ NSFontAttributeName: _barFont };
    _pctW = ceil([@"99%" sizeWithAttributes:attrs].width);
    _netW = ceil([@"0.0 MB/s" sizeWithAttributes:attrs].width);
    _powerW = ceil([@"9.9 W" sizeWithAttributes:attrs].width);
    _lineH = [@"99%" sizeWithAttributes:attrs].height;
    return self;
}

static BOOL showsPower(YogaPrefs prefs, YogaPowerSample power) {
    return prefs.flags[YogaFlagBarPower] && (power.online || prefs.flags[YogaFlagBarPowerOnBattery]);
}

- (NSString *)signatureForPrefs:(YogaPrefs)prefs
                            cpu:(YogaCpuSample)cpu
                         memory:(YogaMemSample)mem
                        network:(YogaNetSample)net
                          power:(YogaPowerSample)power {
    char rxBuf[24] = "0 KB/s";
    char txBuf[24] = "0 KB/s";
    BOOL txDominant = NO;
    BOOL showNet = prefs.flags[YogaFlagBarNetwork];
    if (showNet && net.valid) {
        yoga_format_net_rate(net.rxBytesPerSec, rxBuf, sizeof(rxBuf));
        yoga_format_net_rate(net.txBytesPerSec, txBuf, sizeof(txBuf));
        txDominant = (net.txBytesPerSec > net.rxBytesPerSec && net.txBytesPerSec >= 1024ULL);
    }
    BOOL showCpu = prefs.flags[YogaFlagBarCpu], showMem = prefs.flags[YogaFlagBarMemory];
    BOOL showPwr = showsPower(prefs, power);
    return [NSString stringWithFormat:@"ND%d|C%d:%@|M%d:%@|N%d:%d:%s:%s|P%d:%d:%@",
            prefs.flags[YogaFlagBarNetDualStacked],
            showCpu, showCpu && cpu.valid ? YogaPercent(cpu.totalPercent) : @"",
            showMem, showMem && mem.valid ? YogaPercent(mem.usedPercent) : @"",
            showNet, txDominant, rxBuf, txBuf,
            showPwr, showPwr && power.fastCharging, showPwr ? barPower(power) : @""];
}

static void drawTintedIcon(CGContextRef cgCtx, NSImage *icon, CGRect rect, CGColorRef fgColor) {
    CGContextSaveGState(cgCtx);
    CGContextBeginTransparencyLayerWithRect(cgCtx, rect, NULL);
    [icon drawInRect:NSRectFromCGRect(rect)
            fromRect:NSZeroRect
           operation:NSCompositingOperationSourceOver
            fraction:1.0
      respectFlipped:YES
               hints:nil];
    CGContextSetBlendMode(cgCtx, kCGBlendModeSourceIn);
    CGContextSetFillColorWithColor(cgCtx, fgColor);
    CGContextFillRect(cgCtx, rect);
    CGContextEndTransparencyLayer(cgCtx);
    CGContextRestoreGState(cgCtx);
}

static CGImageRef _Nullable createOffscreenBarImage(
    CGFloat width, CGFloat height, CGFloat scale, NSAppearance *_Nullable appearance,
    void (^drawBlock)(CGContextRef cgCtx, NSColor *fgColor)) {
    if (!isfinite(width) || !isfinite(height) || !isfinite(scale) ||
        width <= 0.0 || height <= 0.0 || scale < 1.0) return NULL;
    size_t pxW = (size_t)llround(width * scale);
    size_t pxH = (size_t)llround(height * scale);
    if (pxW == 0 || pxH == 0) return NULL;

    CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    if (!cs) return NULL;
    CGContextRef cgCtx = CGBitmapContextCreate(
        NULL, pxW, pxH, 8, 0, cs,
        (CGBitmapInfo)kCGImageAlphaPremultipliedFirst | kCGBitmapByteOrder32Host);
    CGColorSpaceRelease(cs);
    if (!cgCtx) return NULL;

    // Match AppKit flipped:YES coordinates (origin at top-left in points).
    CGContextTranslateCTM(cgCtx, 0.0, (CGFloat)pxH);
    CGContextScaleCTM(cgCtx, scale, -scale);

    NSGraphicsContext *gc = [NSGraphicsContext graphicsContextWithCGContext:cgCtx flipped:YES];
    if (!gc) { CGContextRelease(cgCtx); return NULL; }
    NSGraphicsContext *prevGC = [NSGraphicsContext currentContext];
    [NSGraphicsContext setCurrentContext:gc];

    NSAppearance *effective = appearance ?: [NSAppearance currentDrawingAppearance];
    [effective performAsCurrentDrawingAppearance:^{ drawBlock(cgCtx, [NSColor labelColor]); }];

    [NSGraphicsContext setCurrentContext:prevGC];
    CGImageRef image = CGBitmapContextCreateImage(cgCtx);
    CGContextRelease(cgCtx);
    return image;
}

- (nullable CGImageRef)createBarCGImageForPrefs:(YogaPrefs)prefs
                                            cpu:(YogaCpuSample)cpu
                                         memory:(YogaMemSample)mem
                                        network:(YogaNetSample)net
                                          power:(YogaPowerSample)power
                                     appearance:(nullable NSAppearance *)appearance
                                          scale:(CGFloat)scale
                                       outWidth:(CGFloat *)outWidth {
    BOOL showCpu = prefs.flags[YogaFlagBarCpu], showMem = prefs.flags[YogaFlagBarMemory];
    BOOL showNet = prefs.flags[YogaFlagBarNetwork], dual = prefs.flags[YogaFlagBarNetDualStacked];
    BOOL showPowerNow = showsPower(prefs, power);
    if (!showCpu && !showMem && !showNet && !showPowerNow) {
        NSImage *icon = _gaugeIcon;
        NSSize isz = icon.size;
        CGFloat totalWidth = ceil(isz.width) + 2.0 * kOuterMarginX;
        if (outWidth) *outWidth = totalWidth;
        return createOffscreenBarImage(totalWidth, kBarHeight, scale, appearance,
                                       ^(CGContextRef cgCtx, NSColor *fgColor) {
            CGRect r = CGRectMake((totalWidth - isz.width) * 0.5, (kBarHeight - isz.height) * 0.5, isz.width, isz.height);
            drawTintedIcon(cgCtx, icon, r, fgColor.CGColor);
        });
    }

    char rxBuf[24] = "0 KB/s";
    char txBuf[24] = "0 KB/s";
    BOOL txDominant = NO;
    if (net.valid) {
        yoga_format_net_rate(net.rxBytesPerSec, rxBuf, sizeof(rxBuf));
        yoga_format_net_rate(net.txBytesPerSec, txBuf, sizeof(txBuf));
        txDominant = (net.txBytesPerSec > net.rxBytesPerSec && net.txBytesPerSec >= 1024ULL);
    }
    NSString *rxText = [NSString stringWithUTF8String:rxBuf];
    NSString *txText = [NSString stringWithUTF8String:txBuf];
    NSString *singleNetText = txDominant ? txText : rxText;
    NSImage *netIcon = txDominant ? _netUpIcon : _netDownIcon;

    NSString *cpuStr = cpu.valid ? YogaPercent(cpu.totalPercent) : @"--";
    NSString *memStr = mem.valid ? YogaPercent(mem.usedPercent) : @"--";
    NSString *pwrStr = barPower(power);
    NSImage *pwrIcon = power.fastCharging ? _boltFastIcon : _boltIcon;

    NSDictionary<NSAttributedStringKey, id> *valAttrs = @{
        NSFontAttributeName: _barFont,
    };
    BOOL rxIdle = (strcmp(rxBuf, "0 KB/s") == 0);
    BOOL txIdle = (strcmp(txBuf, "0 KB/s") == 0);

    CGFloat cpuIconW = ceil(_cpuIcon.size.width);
    CGFloat cpuSlotW = cpuIconW + kIconTextGapX + MAX(ceil([cpuStr sizeWithAttributes:valAttrs].width), _pctW);
    CGFloat memIconW = ceil(_memIcon.size.width);
    CGFloat memSlotW = memIconW + kIconTextGapX + MAX(ceil([memStr sizeWithAttributes:valAttrs].width), _pctW);
    CGFloat netIconW = ceil(netIcon.size.width);
    CGFloat netSlotW = dual ? kNetDualColWidth
                            : netIconW + 3.0 + MAX(ceil([singleNetText sizeWithAttributes:valAttrs].width), _netW);
    CGFloat pwrIconW = ceil(pwrIcon.size.width);
    CGFloat pwrSlotW = pwrIconW + kIconTextGapX + MAX(ceil([pwrStr sizeWithAttributes:valAttrs].width), _powerW);

    CGFloat totalX = kOuterMarginX;
    unsigned cols = 0;
    if (showCpu)      { totalX += cpuSlotW; ++cols; }
    if (showMem)      { if (cols++) totalX += kItemGapX; totalX += memSlotW; }
    if (showNet)      { if (cols++) totalX += kItemGapX; totalX += netSlotW; }
    if (showPowerNow) { if (cols++) totalX += kItemGapX; totalX += pwrSlotW; }
    CGFloat totalWidth = ceil(totalX + kOuterMarginX);
    if (outWidth) *outWidth = totalWidth;

    CGFloat textY = (kBarHeight - _lineH) * 0.5;

    NSImage *cpuImg = _cpuIcon;
    NSImage *memImg = _memIcon;
    NSFont *barFont = _barFont;
    NSFont *netDualFont = _netDualFont;

    return createOffscreenBarImage(totalWidth, kBarHeight, scale, appearance,
                                   ^(CGContextRef cgCtx, NSColor *fgColor) {
        CGColorRef fgCG = fgColor.CGColor;
        NSDictionary<NSAttributedStringKey, id> *drawAttrs =
            @{ NSFontAttributeName: barFont, NSForegroundColorAttributeName: fgColor };
        NSDictionary<NSAttributedStringKey, id> *netDualAttrs =
            @{ NSFontAttributeName: netDualFont, NSForegroundColorAttributeName: fgColor };
        NSDictionary<NSAttributedStringKey, id> *netDualIdleAttrs = @{
            NSFontAttributeName: netDualFont,
            NSForegroundColorAttributeName: [fgColor colorWithAlphaComponent:CGColorGetAlpha(fgCG) * 0.65],
        };

        CGFloat x = kOuterMarginX;
        unsigned drawn = 0;

        void (^drawIconText)(CGFloat, NSImage *, CGFloat, CGFloat, NSString *, CGFloat) =
            ^(CGFloat slotX, NSImage *icon, CGFloat iconW, CGFloat gap, NSString *val, CGFloat slotRight) {
                NSSize isz = icon.size;
                drawTintedIcon(cgCtx, icon, CGRectMake(slotX, (kBarHeight - isz.height) * 0.5, isz.width, isz.height), fgCG);
                CGFloat vx = slotX + iconW + gap;
                NSSize vsz = [val sizeWithAttributes:drawAttrs];
                CGFloat rightEdge = MAX(vx + vsz.width, slotRight);
                [val drawAtPoint:NSMakePoint(rightEdge - vsz.width, textY) withAttributes:drawAttrs];
            };

        if (showCpu) {
            drawIconText(x, cpuImg, cpuIconW, kIconTextGapX, cpuStr, x + cpuSlotW);
            x += cpuSlotW;
            ++drawn;
        }
        if (showMem) {
            if (drawn++) x += kItemGapX;
            drawIconText(x, memImg, memIconW, kIconTextGapX, memStr, x + memSlotW);
            x += memSlotW;
        }
        if (showNet) {
            if (drawn++) x += kItemGapX;
            if (dual) {
                CGFloat rightEdge = x + kNetDualColWidth;
                NSString *upLine = [NSString stringWithFormat:@"↑ %@", txText];
                NSString *dnLine = [NSString stringWithFormat:@"↓ %@", rxText];
                NSDictionary<NSAttributedStringKey, id> *upAttr = txIdle ? netDualIdleAttrs : netDualAttrs;
                NSDictionary<NSAttributedStringKey, id> *dnAttr = rxIdle ? netDualIdleAttrs : netDualAttrs;
                NSSize upSz = [upLine sizeWithAttributes:upAttr];
                NSSize dnSz = [dnLine sizeWithAttributes:dnAttr];
                [upLine drawAtPoint:NSMakePoint(rightEdge - upSz.width, 1.0) withAttributes:upAttr];
                [dnLine drawAtPoint:NSMakePoint(rightEdge - dnSz.width, 11.0) withAttributes:dnAttr];
            } else {
                drawIconText(x, netIcon, netIconW, 3.0, singleNetText, x + netSlotW);
            }
            x += netSlotW;
        }
        if (showPowerNow) {
            if (drawn++) x += kItemGapX;
            drawIconText(x, pwrIcon, pwrIconW, kIconTextGapX, pwrStr, x + pwrSlotW);
        }
    });
}

@end
