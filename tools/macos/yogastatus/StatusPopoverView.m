// SPDX-License-Identifier: BSD-2-Clause-Patent
// Apple Control Center–style Bento popover implementation for YogaStatus.
#import "StatusPopoverView.h"
#import "StatusFormat.h"
#include <math.h>
#include <string.h>

#pragma mark - Style

// Sizes, from the popover's width down.
enum {
    kPopoverWidth = 360,
    kPadX = 12,
    kGap = 8,
    kInnerWidth = kPopoverWidth - 2 * kPadX,
    kTileWidth = (kInnerWidth - kGap) / 2,
    kInset = 12,
    kTitleX = 30,
    kHeaderTop = 12,
    kContentTop = 60,
    kRowPitch = 17,
    kListBottom = 4,
    kTileHeight = 88,
    kNetHeight = 78,
    kHardwareHeader = 33,
    kToggleHeight = 28,
    kControlDiameter = 38,
    kControlHeight = 56,
    kControlsPerRow = 4,
    kBootButtonHeight = 30,
};
static const CGFloat kCardRadius = 12.0;
static const CGFloat kButtonRadius = 8.0;
static const CGFloat kPillRadius = 6.0;
static const CGFloat kIconRadius = 9.0;
static const CGFloat kTrackRadius = 4.5;

static NSFont *textFont(CGFloat size, NSFontWeight weight) {
    return [NSFont systemFontOfSize:size weight:weight];
}

static NSFont *digitFont(CGFloat size, NSFontWeight weight) {
    return [NSFont monospacedDigitSystemFontOfSize:size weight:weight];
}

static NSFont *titleFont(void) { return textFont(11.5, NSFontWeightMedium); }
static NSFont *sectionFont(void) { return textFont(11.5, NSFontWeightSemibold); }
static NSFont *bodyFont(void) { return textFont(11.5, NSFontWeightRegular); }
static NSFont *pillFont(void) { return textFont(10.5, NSFontWeightMedium); }
static NSFont *captionFont(void) { return textFont(10.0, NSFontWeightRegular); }
static NSFont *footerFont(void) { return digitFont(10.5, NSFontWeightRegular); }

static NSColor *dynamicColor(NSColor *light, NSColor *dark) {
    return [NSColor colorWithName:nil dynamicProvider:^NSColor *(NSAppearance *appearance) {
        NSAppearanceName match = [appearance bestMatchFromAppearancesWithNames:@[NSAppearanceNameAqua,
                                                                                  NSAppearanceNameDarkAqua]];
        return [match isEqualToString:NSAppearanceNameDarkAqua] ? dark : light;
    }];
}

static NSColor *cardFill(BOOL hovered) {
    static NSColor *normal, *hover;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        normal = dynamicColor([NSColor colorWithWhite:1.0 alpha:0.62], [NSColor colorWithWhite:1.0 alpha:0.065]);
        hover = dynamicColor([NSColor colorWithWhite:1.0 alpha:0.76], [NSColor colorWithWhite:1.0 alpha:0.095]);
    });
    return hovered ? hover : normal;
}

static NSColor *trackColor(void) {
    static NSColor *color;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        color = dynamicColor([NSColor colorWithWhite:0.0 alpha:0.075], [NSColor colorWithWhite:1.0 alpha:0.09]);
    });
    return color;
}

static NSColor *fastChargeColor(void) {
    static NSColor *color;
    static dispatch_once_t once;
    dispatch_once(&once, ^{ color = dynamicColor([NSColor systemTealColor], [NSColor systemMintColor]); });
    return color;
}

static NSColor *hairlineColor(void) {
    return [[NSColor separatorColor] colorWithAlphaComponent:0.45];
}

static NSColor *levelColor(int level) {
    if (level >= 4) return [NSColor systemRedColor];
    if (level >= 2) return [NSColor systemOrangeColor];
    if (level >= 1) return [NSColor systemYellowColor];
    return [NSColor systemGreenColor];
}

static int thermalLevel(NSProcessInfoThermalState state) {
    switch (state) {
        case NSProcessInfoThermalStateNominal: return 0;
        case NSProcessInfoThermalStateFair: return 1;
        case NSProcessInfoThermalStateSerious: return 2;
        case NSProcessInfoThermalStateCritical: return 4;
    }
    return 0;
}

static NSString *thermalText(NSProcessInfoThermalState state) {
    switch (state) {
        case NSProcessInfoThermalStateNominal: return L(@"thermal.nominal");
        case NSProcessInfoThermalStateFair: return L(@"thermal.fair");
        case NSProcessInfoThermalStateSerious: return L(@"thermal.serious");
        case NSProcessInfoThermalStateCritical: return L(@"thermal.critical");
    }
    return L(@"thermal.nominal");
}

// Kernel thermal state: 0 nominal, 1 soft cap (>= thermal_limit_c), 2 critical (>= limit + 5).
static int kernelThermalLevel(int state) {
    return state >= 2 ? 4 : (state >= 1 ? 2 : 0);
}

static NSString *kernelThermalText(int state) {
    if (state >= 2) return L(@"thermal.critical");
    if (state >= 1) return L(@"thermal.serious");
    return L(@"thermal.nominal");
}

// kern.memorystatus_vm_pressure_level: 1 normal, 2 warn, 4 critical.
static int pressureLevel(int level) {
    return level >= 4 ? 4 : (level >= 2 ? 2 : 0);
}

static NSString *pressureText(int level) {
    if (level >= 4) return L(@"mem.pressure.critical");
    if (level >= 2) return L(@"mem.pressure.warn");
    return L(@"mem.pressure.normal");
}

#pragma mark - Helpers

static NSTextField *makeLabel(NSFont *font, NSColor *color, NSTextAlignment align) {
    NSTextField *lbl = [NSTextField labelWithString:@""];
    lbl.font = font;
    lbl.textColor = color;
    lbl.alignment = align;
    lbl.lineBreakMode = NSLineBreakByTruncatingTail;
    return lbl;
}

// Sets the text only when it changed; returns whether it did.
static BOOL setText(NSTextField *label, NSString *text) {
    if ([label.stringValue isEqualToString:text]) return NO;
    label.stringValue = text;
    return YES;
}

// The width a label needs to show text untruncated (the cell insets its text by 2 points on each side).
static CGFloat labelWidth(NSTextField *label, NSString *text) {
    return ceil([text sizeWithAttributes:@{ NSFontAttributeName: label.font }].width) + 4.0;
}

static NSImage *symbolImage(NSString *name, CGFloat ptSize, NSFontWeight weight) {
    NSImageSymbolConfiguration *cfg = [NSImageSymbolConfiguration configurationWithPointSize:ptSize weight:weight];
    NSImage *img = [[NSImage imageWithSystemSymbolName:name accessibilityDescription:nil] imageWithSymbolConfiguration:cfg];
    img.template = YES;
    return img;
}

// The image view remembers its symbol in its identifier, so an unchanged symbol is not rebuilt every tick.
static void setSymbol(NSImageView *view, NSString *name, CGFloat ptSize) {
    if ([view.identifier isEqualToString:name]) return;
    view.identifier = name;
    view.image = symbolImage(name, ptSize, NSFontWeightMedium);
}

static NSImageView *makeSymbolView(NSString *name, CGFloat ptSize, NSColor *tint) {
    NSImageView *iv = [[NSImageView alloc] initWithFrame:NSZeroRect];
    iv.imageScaling = NSImageScaleProportionallyDown;
    iv.contentTintColor = tint;
    setSymbol(iv, name, ptSize);
    return iv;
}

static void drawTinted(NSImage *image, NSRect rect, NSColor *color) {
    CGContextRef ctx = NSGraphicsContext.currentContext.CGContext;
    CGContextSaveGState(ctx);
    CGContextBeginTransparencyLayerWithRect(ctx, rect, NULL);
    [image drawInRect:rect fromRect:NSZeroRect operation:NSCompositingOperationSourceOver fraction:1.0
       respectFlipped:YES hints:nil];
    [color setFill];
    NSRectFillUsingOperation(rect, NSCompositingOperationSourceAtop);
    CGContextEndTransparencyLayer(ctx);
    CGContextRestoreGState(ctx);
}

#pragma mark - Views

@interface YogaFlippedView : NSView
@end

@implementation YogaFlippedView
- (BOOL)isFlipped { return YES; }
@end

@interface YogaSquircleIconView : NSView
@end

@implementation YogaSquircleIconView

- (instancetype)initWithFrame:(NSRect)frameRect symbolName:(NSString *)symbolName {
    self = [super initWithFrame:frameRect];
    if (!self) return nil;
    NSImageView *symbol = makeSymbolView(symbolName, 15.5, [NSColor controlAccentColor]);
    symbol.frame = NSInsetRect(self.bounds, 5.0, 5.0);
    [self addSubview:symbol];
    return self;
}

- (void)drawRect:(NSRect)dirtyRect {
    (void)dirtyRect;
    NSBezierPath *p = [NSBezierPath bezierPathWithRoundedRect:NSInsetRect(self.bounds, 0.5, 0.5) xRadius:kIconRadius
                                                      yRadius:kIconRadius];
    [[[NSColor controlAccentColor] colorWithAlphaComponent:0.16] setFill];
    [p fill];
    p.lineWidth = 0.5;
    [[[NSColor controlAccentColor] colorWithAlphaComponent:0.28] setStroke];
    [p stroke];
}

@end

@interface YogaHairlineView : NSView
@end

@implementation YogaHairlineView
- (void)drawRect:(NSRect)dirtyRect {
    (void)dirtyRect;
    [hairlineColor() setFill];
    NSRectFillUsingOperation(NSMakeRect(0, 0, self.bounds.size.width, 0.5), NSCompositingOperationSourceOver);
}
@end

@interface YogaDotView : NSView
@property (nonatomic, strong) NSColor *dotColor;
@end

@implementation YogaDotView
- (void)setDotColor:(NSColor *)dotColor {
    if ([_dotColor isEqual:dotColor]) return;
    _dotColor = dotColor;
    [self setNeedsDisplay:YES];
}
- (void)drawRect:(NSRect)dirtyRect {
    (void)dirtyRect;
    [_dotColor setFill];
    [[NSBezierPath bezierPathWithOvalInRect:NSInsetRect(self.bounds, 0.5, 0.5)] fill];
}
@end

@interface YogaBentoCardView : NSView
@property (nonatomic, copy, nullable) void (^onClick)(void);
@end

@implementation YogaBentoCardView {
    NSTrackingArea *_trackingArea;
    BOOL _hovered;
    BOOL _pressed;
}

- (BOOL)isFlipped { return YES; }

- (NSView *)hitTest:(NSPoint)point {
    NSView *hit = [super hitTest:point];
    return hit && self.onClick ? self : hit;
}

- (void)updateTrackingAreas {
    [super updateTrackingAreas];
    if (_trackingArea) [self removeTrackingArea:_trackingArea];
    if (!self.onClick) return;
    NSTrackingAreaOptions opts = NSTrackingMouseEnteredAndExited | NSTrackingActiveAlways | NSTrackingInVisibleRect;
    _trackingArea = [[NSTrackingArea alloc] initWithRect:NSZeroRect options:opts owner:self userInfo:nil];
    [self addTrackingArea:_trackingArea];
}

- (void)setOnClick:(void (^)(void))onClick {
    _onClick = [onClick copy];
    [self updateTrackingAreas];
}

- (void)mouseEntered:(NSEvent *)event { (void)event; _hovered = YES; [self setNeedsDisplay:YES]; }
- (void)mouseExited:(NSEvent *)event { (void)event; _hovered = NO; _pressed = NO; [self setNeedsDisplay:YES]; }

- (void)mouseDown:(NSEvent *)event {
    if (!self.onClick) {
        [super mouseDown:event];
        return;
    }
    _pressed = YES;
    [self setNeedsDisplay:YES];
}

- (void)mouseUp:(NSEvent *)event {
    if (!self.onClick) {
        [super mouseUp:event];
        return;
    }
    BOOL wasPressed = _pressed;
    _pressed = NO;
    _hovered = NSPointInRect([self convertPoint:event.locationInWindow fromView:nil], self.bounds);
    [self setNeedsDisplay:YES];
    if (wasPressed && _hovered) self.onClick();
}

- (void)drawRect:(NSRect)dirtyRect {
    (void)dirtyRect;
    NSBezierPath *path = [NSBezierPath bezierPathWithRoundedRect:NSInsetRect(self.bounds, 0.5, 0.5) xRadius:kCardRadius
                                                         yRadius:kCardRadius];
    [cardFill(_hovered || _pressed) setFill];
    [path fill];
    path.lineWidth = 0.5;
    [hairlineColor() setStroke];
    [path stroke];
}

@end

@interface YogaCircleIconButton : NSView
// A small accent dot at the top right, for news behind the button.
@property (nonatomic, assign) BOOL badge;
@property (nonatomic, copy, nullable) void (^onAction)(NSView *sender);
@end

@implementation YogaCircleIconButton {
    NSTrackingArea *_tracking;
    BOOL _hovered;
    BOOL _pressed;
}

- (BOOL)isFlipped { return YES; }

- (instancetype)initWithFrame:(NSRect)frame symbolName:(NSString *)symbolName pointSize:(CGFloat)ptSize {
    self = [super initWithFrame:frame];
    if (!self) return nil;
    NSImageView *icon = makeSymbolView(symbolName, ptSize, [NSColor secondaryLabelColor]);
    icon.frame = NSInsetRect(self.bounds, 4.0, 4.0);
    [self addSubview:icon];
    return self;
}

- (void)updateTrackingAreas {
    [super updateTrackingAreas];
    if (_tracking) [self removeTrackingArea:_tracking];
    NSTrackingAreaOptions opts = NSTrackingMouseEnteredAndExited | NSTrackingActiveAlways | NSTrackingInVisibleRect;
    _tracking = [[NSTrackingArea alloc] initWithRect:NSZeroRect options:opts owner:self userInfo:nil];
    [self addTrackingArea:_tracking];
}

- (void)mouseEntered:(NSEvent *)e { (void)e; _hovered = YES; [self setNeedsDisplay:YES]; }
- (void)mouseExited:(NSEvent *)e { (void)e; _hovered = NO; _pressed = NO; [self setNeedsDisplay:YES]; }
- (void)mouseDown:(NSEvent *)e { (void)e; _pressed = YES; [self setNeedsDisplay:YES]; }

- (void)mouseUp:(NSEvent *)e {
    BOOL wasPressed = _pressed;
    _pressed = NO;
    _hovered = NSPointInRect([self convertPoint:e.locationInWindow fromView:nil], self.bounds);
    [self setNeedsDisplay:YES];
    if (wasPressed && _hovered && self.onAction) self.onAction(self);
}

- (void)setBadge:(BOOL)badge {
    if (_badge == badge) return;
    _badge = badge;
    [self setNeedsDisplay:YES];
}

- (void)drawRect:(NSRect)dirtyRect {
    (void)dirtyRect;
    if (_badge) {
        [[NSColor controlAccentColor] setFill];
        [[NSBezierPath bezierPathWithOvalInRect:NSMakeRect(self.bounds.size.width - 7.0, 1.0, 6.0, 6.0)] fill];
    }
    if (!_hovered && !_pressed) return;
    [[[NSColor labelColor] colorWithAlphaComponent:(_pressed ? 0.14 : 0.08)] setFill];
    [[NSBezierPath bezierPathWithOvalInRect:NSInsetRect(self.bounds, 0.5, 0.5)] fill];
}

@end

#pragma mark - Pills

// Small pills label; buttons act.
typedef NS_ENUM(NSInteger, YogaPillSize) {
    YogaPillSmall,
    YogaPillButton,
};

typedef NS_ENUM(NSInteger, YogaPillStyle) {
    YogaPillStyleNeutral,
    YogaPillStyleCard,
    YogaPillStyleAccentSubtle,
    YogaPillStyleAccentSolid,
    YogaPillStyleFastCharge,
    YogaPillStylePlain,
};

@interface YogaPillView : NSView
@property (nonatomic, copy) NSString *text;
@property (nonatomic, assign) YogaPillStyle style;
@property (nonatomic, copy, nullable) NSString *symbolName;
@property (nonatomic, copy, nullable) void (^onAction)(void);
// Plain style only: the accent color for the text.
@property (nonatomic, assign) BOOL accentText;
- (CGFloat)fittedWidth;
@end

@implementation YogaPillView {
    NSFont *_font;
    CGFloat _padding;
    CGFloat _radius;
    NSImage *_symbol;
    NSTrackingArea *_tracking;
    BOOL _hovered;
    BOOL _pressed;
}

- (instancetype)initWithSize:(YogaPillSize)size style:(YogaPillStyle)style {
    self = [super initWithFrame:NSZeroRect];
    if (!self) return nil;
    BOOL small = size == YogaPillSmall;
    _font = small ? pillFont() : textFont(11.5, style == YogaPillStyleAccentSolid ? NSFontWeightSemibold
                                                                                   : NSFontWeightMedium);
    _padding = small ? 6.0 : 7.0;
    _radius = small ? kPillRadius : kButtonRadius;
    _style = style;
    _text = @"";
    return self;
}

- (void)setText:(NSString *)text {
    if ([_text isEqualToString:text]) return;
    _text = [text copy];
    [self setNeedsDisplay:YES];
}

- (void)setStyle:(YogaPillStyle)style {
    if (_style == style) return;
    _style = style;
    [self setNeedsDisplay:YES];
}

- (void)setSymbolName:(NSString *)symbolName {
    if (_symbolName == symbolName || [_symbolName isEqualToString:symbolName]) return;
    _symbolName = [symbolName copy];
    _symbol = symbolName ? symbolImage(symbolName, _font.pointSize - 0.5, NSFontWeightSemibold) : nil;
    [self setNeedsDisplay:YES];
}

- (CGFloat)symbolWidth {
    return _symbol ? _symbol.size.width + 3.5 : 0.0;
}

- (CGFloat)fittedWidth {
    return ceil([_text sizeWithAttributes:@{ NSFontAttributeName: _font }].width + [self symbolWidth] + 2.0 * _padding + 2.0);
}

- (void)updateTrackingAreas {
    [super updateTrackingAreas];
    if (_tracking) [self removeTrackingArea:_tracking];
    if (!self.onAction) return;
    NSTrackingAreaOptions opts = NSTrackingMouseEnteredAndExited | NSTrackingActiveAlways | NSTrackingInVisibleRect;
    _tracking = [[NSTrackingArea alloc] initWithRect:NSZeroRect options:opts owner:self userInfo:nil];
    [self addTrackingArea:_tracking];
}

- (void)setOnAction:(void (^)(void))onAction {
    _onAction = [onAction copy];
    [self updateTrackingAreas];
}

- (void)mouseEntered:(NSEvent *)e { (void)e; _hovered = YES; [self setNeedsDisplay:YES]; }
- (void)mouseExited:(NSEvent *)e { (void)e; _hovered = NO; _pressed = NO; [self setNeedsDisplay:YES]; }

- (void)mouseDown:(NSEvent *)e {
    if (!_onAction) {
        [super mouseDown:e];
        return;
    }
    _pressed = YES;
    [self setNeedsDisplay:YES];
}

- (void)mouseUp:(NSEvent *)e {
    if (!_onAction) {
        [super mouseUp:e];
        return;
    }
    BOOL wasPressed = _pressed;
    _pressed = NO;
    _hovered = NSPointInRect([self convertPoint:e.locationInWindow fromView:nil], self.bounds);
    [self setNeedsDisplay:YES];
    if (wasPressed && _hovered) _onAction();
}

- (void)drawRect:(NSRect)dirtyRect {
    (void)dirtyRect;
    NSBezierPath *p = [NSBezierPath bezierPathWithRoundedRect:NSInsetRect(self.bounds, 0.5, 0.5) xRadius:_radius
                                                      yRadius:_radius];
    BOOL hi = _onAction && (_hovered || _pressed);
    NSColor *fill = nil, *stroke = nil, *fg = [NSColor labelColor];
    switch (_style) {
        case YogaPillStyleCard:
            fill = cardFill(hi);
            stroke = hairlineColor();
            break;
        case YogaPillStyleAccentSolid:
            fill = [[NSColor controlAccentColor] colorWithAlphaComponent:(_pressed ? 0.82 : (hi ? 0.92 : 1.0))];
            fg = [NSColor whiteColor];
            break;
        case YogaPillStyleAccentSubtle:
            fill = [[NSColor controlAccentColor] colorWithAlphaComponent:(_pressed ? 0.26 : (hi ? 0.20 : 0.13))];
            stroke = [[NSColor controlAccentColor] colorWithAlphaComponent:0.25];
            fg = [NSColor controlAccentColor];
            break;
        case YogaPillStyleFastCharge:
            fill = [fastChargeColor() colorWithAlphaComponent:0.16];
            stroke = [fastChargeColor() colorWithAlphaComponent:0.34];
            fg = fastChargeColor();
            break;
        case YogaPillStylePlain:
            fill = [[NSColor labelColor] colorWithAlphaComponent:(_pressed ? 0.14 : (hi ? 0.11 : 0.08))];
            if (_accentText) fg = [NSColor controlAccentColor];
            break;
        case YogaPillStyleNeutral:
            fill = [[NSColor labelColor] colorWithAlphaComponent:(_pressed ? 0.14 : (hi ? 0.10 : 0.065))];
            stroke = [[NSColor separatorColor] colorWithAlphaComponent:0.35];
            break;
    }
    [fill setFill];
    [p fill];
    if (stroke) {
        p.lineWidth = 0.5;
        [stroke setStroke];
        [p stroke];
    }

    static NSParagraphStyle *truncating;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        NSMutableParagraphStyle *ps = [[NSMutableParagraphStyle alloc] init];
        ps.lineBreakMode = NSLineBreakByTruncatingTail;
        truncating = ps;
    });
    NSDictionary *attrs = @{ NSFontAttributeName: _font, NSForegroundColorAttributeName: fg,
                             NSParagraphStyleAttributeName: truncating };
    NSSize textSz = [_text sizeWithAttributes:attrs];
    CGFloat symW = [self symbolWidth];
    CGFloat availW = MAX(4.0, self.bounds.size.width - 2.0 * _padding);
    CGFloat textW = MIN(ceil(textSz.width), MAX(2.0, availW - symW));
    CGFloat x = _padding + (availW - symW - textW) * 0.5;
    if (_symbol) {
        NSSize isz = _symbol.size;
        drawTinted(_symbol, NSMakeRect(x, (self.bounds.size.height - isz.height) * 0.5, isz.width, isz.height), fg);
        x += symW;
    }
    [_text drawInRect:NSMakeRect(x, (self.bounds.size.height - textSz.height) * 0.5, textW, ceil(textSz.height))
       withAttributes:attrs];
}

@end

#pragma mark - Sparkline

@interface YogaSparklineView : NSView
@property (nonatomic, strong) NSColor *primaryColor;
@property (nonatomic, strong, nullable) NSColor *secondaryColor;
- (void)setPrimary:(const double *)primary secondary:(nullable const double *)secondary count:(unsigned)count
          maxScale:(double)maxScale;
@end

@implementation YogaSparklineView {
    double _primary[kYogaSparklineCap];
    double _secondary[kYogaSparklineCap];
    unsigned _count;
    BOOL _hasSecondary;
    double _maxScale;
}

- (void)setPrimary:(const double *)primary secondary:(const double *)secondary count:(unsigned)count
          maxScale:(double)maxScale {
    _count = MIN(count, (unsigned)kYogaSparklineCap);
    _hasSecondary = secondary != NULL;
    memcpy(_primary, primary, (size_t)_count * sizeof(double));
    if (secondary) memcpy(_secondary, secondary, (size_t)_count * sizeof(double));
    _maxScale = maxScale;
    [self setNeedsDisplay:YES];
}

static void buildNormalizedPoints(const double *src, unsigned count, double maxScale, NSRect plotRect,
                                  CGPoint outPts[kYogaSparklineCap]) {
    double lead = count > 0 ? src[0] : 0.0;
    unsigned padCount = kYogaSparklineCap - count;
    for (unsigned i = 0; i < kYogaSparklineCap; ++i) {
        double v = i < padCount ? lead : src[i - padCount];
        double norm = maxScale > 0.0 && isfinite(v) ? MAX(0.0, MIN(1.0, v / maxScale)) : 0.0;
        CGFloat x = plotRect.origin.x + ((CGFloat)i / (CGFloat)(kYogaSparklineCap - 1)) * plotRect.size.width;
        outPts[i] = CGPointMake(x, plotRect.origin.y + (CGFloat)norm * plotRect.size.height);
    }
}

static void appendSmoothCurve(CGContextRef ctx, const CGPoint pts[kYogaSparklineCap]) {
    CGContextMoveToPoint(ctx, pts[0].x, pts[0].y);
    for (unsigned i = 1; i + 1 < kYogaSparklineCap; ++i) {
        CGContextAddQuadCurveToPoint(ctx, pts[i].x, pts[i].y, (pts[i].x + pts[i + 1].x) * 0.5,
                                     (pts[i].y + pts[i + 1].y) * 0.5);
    }
    CGPoint prev = pts[kYogaSparklineCap - 2];
    CGPoint last = pts[kYogaSparklineCap - 1];
    CGContextAddQuadCurveToPoint(ctx, prev.x, prev.y, last.x, last.y);
}

- (void)drawRect:(NSRect)dirtyRect {
    (void)dirtyRect;
    NSRect b = self.bounds;
    NSBezierPath *track = [NSBezierPath bezierPathWithRoundedRect:b xRadius:kTrackRadius yRadius:kTrackRadius];
    [[[NSColor labelColor] colorWithAlphaComponent:0.038] setFill];
    [track fill];

    CGContextRef ctx = NSGraphicsContext.currentContext.CGContext;
    CGContextSaveGState(ctx);
    [track addClip];

    [[[NSColor separatorColor] colorWithAlphaComponent:0.20] setStroke];
    NSBezierPath *midLine = [NSBezierPath bezierPath];
    CGFloat midY = floor(b.size.height * 0.5) + 0.5;
    [midLine moveToPoint:NSMakePoint(2.0, midY)];
    [midLine lineToPoint:NSMakePoint(b.size.width - 2.0, midY)];
    midLine.lineWidth = 0.5;
    [midLine stroke];

    NSRect plot = NSMakeRect(2.5, 2.5, b.size.width - 5.5, b.size.height - 5.5);
    if (_hasSecondary) {
        CGPoint secPts[kYogaSparklineCap];
        buildNormalizedPoints(_secondary, _count, _maxScale, plot, secPts);
        CGContextSaveGState(ctx);
        CGContextBeginPath(ctx);
        appendSmoothCurve(ctx, secPts);
        CGContextSetStrokeColorWithColor(ctx, [_secondaryColor colorWithAlphaComponent:0.78].CGColor);
        CGContextSetLineWidth(ctx, 1.25);
        CGContextSetLineCap(ctx, kCGLineCapRound);
        CGContextSetLineJoin(ctx, kCGLineJoinRound);
        CGContextStrokePath(ctx);
        CGContextRestoreGState(ctx);
    }

    CGPoint pts[kYogaSparklineCap];
    buildNormalizedPoints(_primary, _count, _maxScale, plot, pts);

    // The area under the primary curve, fading downwards.
    CGContextSaveGState(ctx);
    CGContextBeginPath(ctx);
    appendSmoothCurve(ctx, pts);
    CGContextAddLineToPoint(ctx, pts[kYogaSparklineCap - 1].x, 0.0);
    CGContextAddLineToPoint(ctx, pts[0].x, 0.0);
    CGContextClosePath(ctx);
    CGContextClip(ctx);
    NSGradient *fade = [[NSGradient alloc] initWithStartingColor:[_primaryColor colorWithAlphaComponent:0.25]
                                                     endingColor:[_primaryColor colorWithAlphaComponent:0.02]];
    [fade drawFromPoint:NSMakePoint(0, b.size.height) toPoint:NSZeroPoint options:0];
    CGContextRestoreGState(ctx);

    CGContextBeginPath(ctx);
    appendSmoothCurve(ctx, pts);
    CGContextSetStrokeColorWithColor(ctx, _primaryColor.CGColor);
    CGContextSetLineWidth(ctx, 1.5);
    CGContextSetLineCap(ctx, kCGLineCapRound);
    CGContextSetLineJoin(ctx, kCGLineJoinRound);
    CGContextStrokePath(ctx);
    CGPoint last = pts[kYogaSparklineCap - 1];
    CGContextSetFillColorWithColor(ctx, _primaryColor.CGColor);
    CGContextFillEllipseInRect(ctx, CGRectMake(last.x - 2.0, last.y - 2.0, 4.0, 4.0));

    CGContextRestoreGState(ctx);
}

@end

#pragma mark - Capsule bar

// A filled share and, lighter after it, a second one.
@interface YogaCapsuleBarView : NSView
@property (nonatomic, strong) NSColor *barColor;
- (void)setPrimary:(double)primary secondary:(double)secondary;
@end

@implementation YogaCapsuleBarView {
    double _primary;
    double _secondary;
}

- (void)setBarColor:(NSColor *)barColor {
    if ([_barColor isEqual:barColor]) return;
    _barColor = barColor;
    [self setNeedsDisplay:YES];
}

- (void)setPrimary:(double)primary secondary:(double)secondary {
    primary = isfinite(primary) ? MAX(0.0, MIN(1.0, primary)) : 0.0;
    secondary = isfinite(secondary) ? MAX(0.0, MIN(1.0 - primary, secondary)) : 0.0;
    if (primary == _primary && secondary == _secondary) return;
    _primary = primary;
    _secondary = secondary;
    [self setNeedsDisplay:YES];
}

- (void)drawRect:(NSRect)dirtyRect {
    (void)dirtyRect;
    NSRect b = self.bounds;
    CGFloat r = b.size.height * 0.5;
    NSBezierPath *capsule = [NSBezierPath bezierPathWithRoundedRect:b xRadius:r yRadius:r];
    [trackColor() setFill];
    [capsule fill];
    if (_primary <= 0.0 && _secondary <= 0.0) return;

    [NSGraphicsContext saveGraphicsState];
    [capsule addClip];
    CGFloat totalW = MAX((CGFloat)(_primary + _secondary) * b.size.width, b.size.height);
    if (_secondary > 0.002) {
        [[_barColor colorWithAlphaComponent:0.45] setFill];
        NSRectFillUsingOperation(NSMakeRect(0, 0, totalW, b.size.height), NSCompositingOperationSourceOver);
    }
    if (_primary > 0.0) {
        [_barColor setFill];
        CGFloat w = _secondary > 0.002 ? (CGFloat)_primary * b.size.width : totalW;
        NSRectFillUsingOperation(NSMakeRect(0, 0, w, b.size.height), NSCompositingOperationSourceOver);
    }
    [NSGraphicsContext restoreGraphicsState];
}

@end

#pragma mark - Detail list

// Key and value rows below a hairline. A key takes the width its text needs and the value, right-aligned, the rest;
// a value that does not fit is truncated.
@interface YogaDetailList : YogaFlippedView
- (instancetype)initWithFontSize:(CGFloat)fontSize;
- (NSTextField *)addRow:(NSString *)key;
- (void)setKey:(NSString *)key ofRow:(NSTextField *)row;
// A nil value hides the row; returns whether the row's visibility changed.
- (BOOL)setValue:(nullable NSString *)value ofRow:(NSTextField *)row;
// Places the visible rows and returns the height, 0 when none is visible.
- (CGFloat)layoutWithWidth:(CGFloat)width;
@end

@implementation YogaDetailList {
    CGFloat _fontSize;
    CGFloat _width;
    YogaHairlineView *_line;
    NSMutableArray<NSTextField *> *_keys;
    NSMutableArray<NSTextField *> *_values;
}

- (instancetype)initWithFontSize:(CGFloat)fontSize {
    self = [super initWithFrame:NSZeroRect];
    if (!self) return nil;
    _fontSize = fontSize;
    _line = [[YogaHairlineView alloc] initWithFrame:NSZeroRect];
    [self addSubview:_line];
    _keys = [NSMutableArray array];
    _values = [NSMutableArray array];
    return self;
}

- (NSTextField *)addRow:(NSString *)key {
    NSTextField *k = makeLabel(textFont(_fontSize, NSFontWeightRegular), [NSColor tertiaryLabelColor],
                               NSTextAlignmentLeft);
    k.stringValue = key;
    NSTextField *v = makeLabel(digitFont(_fontSize, NSFontWeightMedium), [NSColor secondaryLabelColor],
                               NSTextAlignmentRight);
    k.hidden = v.hidden = YES;
    [self addSubview:k];
    [self addSubview:v];
    [_keys addObject:k];
    [_values addObject:v];
    return v;
}

- (void)setKey:(NSString *)key ofRow:(NSTextField *)row {
    if (setText(_keys[[_values indexOfObjectIdenticalTo:row]], key) && _width > 0) [self layoutWithWidth:_width];
}

- (BOOL)setValue:(NSString *)value ofRow:(NSTextField *)row {
    BOOL hidden = value == nil;
    if (value) setText(row, value);
    if (row.hidden == hidden) return NO;
    row.hidden = _keys[[_values indexOfObjectIdenticalTo:row]].hidden = hidden;
    return YES;
}

- (CGFloat)layoutWithWidth:(CGFloat)width {
    _width = width;
    CGFloat y = 6.0;
    for (NSUInteger i = 0; i < _values.count; ++i) {
        if (_values[i].hidden) continue;
        CGFloat keyW = labelWidth(_keys[i], _keys[i].stringValue);
        _keys[i].frame = NSMakeRect(kInset, y, keyW, 14.0);
        _values[i].frame = NSMakeRect(kInset + keyW + 2.0, y, width - 2.0 * kInset - keyW - 2.0, 14.0);
        y += kRowPitch;
    }
    _line.frame = NSMakeRect(kInset, 0, width - 2.0 * kInset, 1.0);
    return y == 6.0 ? 0.0 : y;
}

@end

#pragma mark - Quick control button

// A Control Center–style round button with a caption below: filled with the accent color while on.
@interface YogaControlButton : NSView
@property (nonatomic, strong) YogaControl *control;
- (void)refresh;
@end

@implementation YogaControlButton {
    YogaDotView *_circle;
    NSImageView *_icon;
    NSTextField *_caption;
    BOOL _pressed;
}

- (BOOL)isFlipped { return YES; }

- (instancetype)initWithControl:(YogaControl *)control {
    self = [super initWithFrame:NSZeroRect];
    if (!self) return nil;
    _control = control;
    _circle = [[YogaDotView alloc] initWithFrame:NSZeroRect];
    [self addSubview:_circle];
    _icon = [[NSImageView alloc] initWithFrame:NSZeroRect];
    _icon.imageScaling = NSImageScaleProportionallyDown;
    [self addSubview:_icon];
    _caption = makeLabel(captionFont(), [NSColor secondaryLabelColor], NSTextAlignmentCenter);
    _caption.stringValue = control.label;
    [self addSubview:_caption];
    self.toolTip = control.label;
    return self;
}

- (void)setFrame:(NSRect)frame {
    [super setFrame:frame];
    CGFloat cx = floor((frame.size.width - kControlDiameter) / 2.0);
    _circle.frame = NSMakeRect(cx, 0, kControlDiameter, kControlDiameter);
    _icon.frame = NSMakeRect(cx + 10.0, 10.0, kControlDiameter - 20.0, kControlDiameter - 20.0);
    _caption.frame = NSMakeRect(0, kControlDiameter + 4.0, frame.size.width, 14.0);
}

- (void)mouseDown:(NSEvent *)event {
    (void)event;
    _pressed = YES;
    [self refresh];
}

- (void)mouseUp:(NSEvent *)event {
    _pressed = NO;
    if (NSPointInRect([self convertPoint:event.locationInWindow fromView:nil], self.bounds)) [_control toggle];
    [self refresh];
}

// Off and not yet allowed look the same: a click asks for the permission.
- (void)refresh {
    BOOL on = _control.state == YogaControlOn;
    setSymbol(_icon, _control.symbol, 15.0);
    _icon.contentTintColor = on ? [NSColor whiteColor] : [NSColor labelColor];
    NSColor *fill = on ? [NSColor controlAccentColor] : [[NSColor labelColor] colorWithAlphaComponent:0.1];
    _circle.dotColor = _pressed ? [fill colorWithAlphaComponent:fill.alphaComponent * 0.7] : fill;
}

@end

#pragma mark - Panel model

@implementation YogaPanelModel

+ (instancetype)modelWithProfile:(YogaProfile *)profile
                         metrics:(YogaMetricsCollector *)metrics
                        controls:(NSArray<YogaControl *> *)controls {
    YogaPanelModel *m = [[YogaPanelModel alloc] init];
    YogaPowerSample power = [metrics readPowerFull:NO];
    m.deviceName = profile.deviceName ?: metrics.machineName;
    m.deviceSymbol = profile.deviceSymbol ?: (power.valid && power.batteryInstalled ? @"laptopcomputer"
                                                                                      : @"desktopcomputer");
    NSOperatingSystemVersion v = NSProcessInfo.processInfo.operatingSystemVersion;
    m.macOSLabel = v.patchVersion
        ? [NSString stringWithFormat:@"macOS %ld.%ld.%ld", (long)v.majorVersion, (long)v.minorVersion, (long)v.patchVersion]
        : [NSString stringWithFormat:@"macOS %ld.%ld", (long)v.majorVersion, (long)v.minorVersion];
    m.platformVersion = profile.platformVersion;
    m.platformCommit = profile.platformCommit;
    m.author = profile.platformAuthor ?: [NSBundle.mainBundle objectForInfoDictionaryKey:@"YogaStatusAuthor"];
    m.clusterNames = metrics.clusterNames;
    m.gpuName = metrics.gpuName;
    m.kernelRelease = metrics.kernelRelease;
    m.showsLaunchAtLogin = !profile.managesApp;
    m.controls = controls;
    return m;
}

@end

#pragma mark - Popover controller

typedef struct {
    YogaFlag flag;
    __unsafe_unretained NSString *label;
} YogaFlagBox;

static const YogaFlagBox kBarBoxes[] = {
    { YogaFlagBarCpu, @"cust.bar.cpu" },
    { YogaFlagBarMemory, @"cust.bar.memory" },
    { YogaFlagBarNetwork, @"cust.bar.network" },
    { YogaFlagBarPower, @"cust.bar.power" },
    { YogaFlagBarPowerOnBattery, @"cust.bar.powerBattery" },
};

static const YogaFlagBox kPanelBoxes[] = {
    { YogaFlagPanelCompute, @"cust.panel.compute" },
    { YogaFlagPanelNetwork, @"cust.panel.network" },
    { YogaFlagPanelPower, @"cust.panel.power" },
    { YogaFlagExpandByDefault, @"cust.panel.expandDefault" },
};

@implementation YogaStatusPopoverController {
    YogaPanelModel *_model;
    YogaPrefStore *_store;

    YogaUpdateState _updateState;
    NSString *_latestVersion;
    BOOL _batteryInstalled;
    YogaAvailable _available;
    NSString *_thermalState;
    NSString *_batteryTemp;

    NSVisualEffectView *_effectView;
    YogaFlippedView *_container;

    YogaFlippedView *_headerRow;
    NSTextField *_titleLabel;
    YogaPillView *_versionPill;
    NSTextField *_macOSField;
    YogaPillView *_authorPill;
    YogaCircleIconButton *_moreBtn;

    YogaFlippedView *_dashboardGroup;
    YogaBentoCardView *_emptyHintCard;
    NSTextField *_emptyHintLabel;

    YogaFlippedView *_computeRow;
    YogaBentoCardView *_cpuCard;
    NSTextField *_cpuPctLabel;
    YogaSparklineView *_cpuSparkView;
    NSTextField *_cpuFreqLabel;
    YogaDetailList *_cpuDetail;
    NSTextField *_cpuLoadRow;
    NSTextField *_cpuSplitRow;
    NSTextField *_cpuClusterRow[kYogaMaxClusters];

    YogaBentoCardView *_memCard;
    NSImageView *_memSymbolView;
    NSTextField *_memPctLabel;
    YogaCapsuleBarView *_memBarView;
    NSTextField *_memUsedLabel;
    YogaDotView *_memPressureDot;
    NSTextField *_memPressureLabel;
    YogaDetailList *_memDetail;
    NSTextField *_memAppRow;
    NSTextField *_memWiredRow;
    NSTextField *_memCompRow;
    NSTextField *_memSwapRow;

    YogaBentoCardView *_netCard;
    NSImageView *_netSymbolView;
    NSTextField *_netTitleLabel;
    NSTextField *_netSessionLabel;
    NSTextField *_netDownArrow;
    NSTextField *_netDownValueLabel;
    NSTextField *_netUpArrow;
    NSTextField *_netUpValueLabel;
    YogaSparklineView *_netSparkView;
    YogaDetailList *_netDetail;
    NSTextField *_netIfaceRow;
    NSTextField *_netPacketsRow;

    YogaBentoCardView *_powerCard;
    NSImageView *_powerSymbolView;
    NSTextField *_powerStateLabel;
    YogaPillView *_powerBadgePill;
    YogaCapsuleBarView *_powerBarView;
    NSTextField *_powerTimeLabel;
    YogaDotView *_thermalDot;
    NSTextField *_thermalLabel;
    YogaDetailList *_powerDetail;
    NSTextField *_powerInputRow;
    NSTextField *_powerWattsRow;
    NSTextField *_powerBatteryRow;
    NSTextField *_powerThermalRow;

    YogaBentoCardView *_hwCard;
    YogaDetailList *_hwDetail;
    NSTextField *_hwGpuRow;
    NSTextField *_hwDisplayRow;
    NSTextField *_hwStorageRow;
    NSTextField *_hwUptimeRow;
    NSTextField *_hwSystemRow;

    YogaPillView *_expandToggleBtn;

    YogaBentoCardView *_controlsCard;
    NSArray<YogaControlButton *> *_controlButtons;

    YogaFlippedView *_customizeGroup;
    YogaBentoCardView *_barPrefCard;
    YogaBentoCardView *_panelPrefCard;
    YogaBentoCardView *_controlsPrefCard;
    YogaBentoCardView *_refreshCard;
    NSMutableArray<NSButton *> *_flagBoxes;
    NSSegmentedControl *_segNetStyle;
    NSMutableArray<NSButton *> *_chkControlPanel;
    NSMutableArray<NSButton *> *_chkControlBar;
    NSSegmentedControl *_segRefresh;
    NSButton *_chkLaunchAtLogin;
    YogaPillView *_resetBtn;
    YogaPillView *_doneBtn;
}

- (instancetype)initWithModel:(YogaPanelModel *)model store:(YogaPrefStore *)store {
    self = [super initWithNibName:nil bundle:nil];
    if (!self) return nil;
    _model = model;
    _store = store;
    _expanded = store.prefs.flags[YogaFlagExpandByDefault];
    _batteryInstalled = YES;
    return self;
}

- (void)loadView {
    NSRect initRect = NSMakeRect(0, 0, kPopoverWidth, 430.0);
    _effectView = [[NSVisualEffectView alloc] initWithFrame:initRect];
    _effectView.material = NSVisualEffectMaterialPopover;
    _effectView.blendingMode = NSVisualEffectBlendingModeBehindWindow;
    _effectView.state = NSVisualEffectStateActive;

    _container = [[YogaFlippedView alloc] initWithFrame:initRect];
    _container.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
    [_effectView addSubview:_container];

    [self buildHeader];
    [self buildDashboard];
    [self buildCustomize];
    [self syncCustomize];
    [self refreshVersionPill];
    [self updateControls];

    self.view = _effectView;
    [self relayout];
}

#pragma mark - Building

// A card's symbol and title; returns the symbol view.
static NSImageView *addCardHeader(NSView *card, NSString *symbol, NSString *title, CGFloat titleWidth,
                                  NSTextField *__strong *titleLabel) {
    NSImageView *sym = makeSymbolView(symbol, 12.0, [NSColor controlAccentColor]);
    sym.frame = NSMakeRect(kInset, 11.0, 15.0, 15.0);
    [card addSubview:sym];
    NSTextField *label = makeLabel(titleFont(), [NSColor secondaryLabelColor], NSTextAlignmentLeft);
    label.stringValue = title;
    label.frame = NSMakeRect(kTitleX, 10.0, titleWidth, 16.0);
    [card addSubview:label];
    if (titleLabel) *titleLabel = label;
    return sym;
}

static NSTextField *addLabel(NSView *parent, NSFont *font, NSColor *color, NSTextAlignment align, NSRect frame) {
    NSTextField *label = makeLabel(font, color, align);
    label.frame = frame;
    [parent addSubview:label];
    return label;
}

- (void)buildHeader {
    _headerRow = [[YogaFlippedView alloc] initWithFrame:NSMakeRect(kPadX, kHeaderTop, kInnerWidth, 38.0)];
    [_container addSubview:_headerRow];
    [_headerRow addSubview:[[YogaSquircleIconView alloc] initWithFrame:NSMakeRect(0, 2.0, 34.0, 34.0)
                                                             symbolName:_model.deviceSymbol]];

    _titleLabel = addLabel(_headerRow, textFont(13.5, NSFontWeightSemibold), [NSColor labelColor], NSTextAlignmentLeft,
                           NSZeroRect);
    _titleLabel.stringValue = _model.deviceName;

    __weak typeof(self) weakSelf = self;
    _versionPill = [[YogaPillView alloc] initWithSize:YogaPillSmall style:YogaPillStylePlain];
    _versionPill.onAction = ^{ [weakSelf.delegate popoverRequestShowChangelog]; };
    _versionPill.hidden = _model.platformVersion == nil;
    [_headerRow addSubview:_versionPill];

    _macOSField = addLabel(_headerRow, bodyFont(), [NSColor secondaryLabelColor], NSTextAlignmentLeft, NSZeroRect);
    _macOSField.stringValue = _model.author ? [_model.macOSLabel stringByAppendingString:@" ·"] : _model.macOSLabel;

    _authorPill = [[YogaPillView alloc] initWithSize:YogaPillSmall style:YogaPillStylePlain];
    _authorPill.text = [@"@" stringByAppendingString:_model.author ?: @""];
    _authorPill.accentText = YES;
    _authorPill.hidden = _model.author == nil;
    _authorPill.onAction = ^{ [weakSelf.delegate popoverRequestOpenProjectURL]; };
    [_headerRow addSubview:_authorPill];

    _moreBtn = [[YogaCircleIconButton alloc] initWithFrame:NSMakeRect(kInnerWidth - 26.0, 6.0, 26.0, 26.0)
                                                 symbolName:@"ellipsis.circle"
                                                  pointSize:13.5];
    _moreBtn.toolTip = L(@"header.more.tip");
    _moreBtn.onAction = ^(NSView *sender) { [weakSelf.delegate popoverRequestShowMoreMenuFromView:sender]; };
    [_headerRow addSubview:_moreBtn];
}

- (void)layoutHeader {
    _titleLabel.frame = NSMakeRect(44.0, 1.0, labelWidth(_titleLabel, _titleLabel.stringValue), 18.0);
    CGFloat pillX = NSMaxX(_titleLabel.frame) + 6.0;
    _versionPill.frame = NSMakeRect(pillX, 2.0, MIN(_versionPill.fittedWidth, kInnerWidth - 34.0 - pillX), 16.0);
    _macOSField.frame = NSMakeRect(44.0, 20.0, labelWidth(_macOSField, _macOSField.stringValue), 16.0);
    _authorPill.frame = NSMakeRect(NSMaxX(_macOSField.frame) + 4.0, 20.0, _authorPill.fittedWidth, 16.0);
}

- (void)buildDashboard {
    _dashboardGroup = [[YogaFlippedView alloc] initWithFrame:NSZeroRect];
    [_container addSubview:_dashboardGroup];
    __weak typeof(self) weakSelf = self;

    _emptyHintCard = [[YogaBentoCardView alloc] initWithFrame:NSZeroRect];
    _emptyHintLabel = addLabel(_emptyHintCard, bodyFont(), [NSColor secondaryLabelColor], NSTextAlignmentCenter,
                               NSZeroRect);
    _emptyHintLabel.stringValue = L(@"panel.empty.hint");
    _emptyHintCard.onClick = ^{ weakSelf.customizeMode = YES; };
    [_dashboardGroup addSubview:_emptyHintCard];

    [self buildComputeRow];
    [self buildNetCard];
    [self buildPowerCard];
    [self buildHardwareCard];

    _expandToggleBtn = [[YogaPillView alloc] initWithSize:YogaPillButton style:YogaPillStyleCard];
    _expandToggleBtn.onAction = ^{
        YogaStatusPopoverController *s = weakSelf;
        s.expanded = !s.expanded;
    };
    [_dashboardGroup addSubview:_expandToggleBtn];

    _controlsCard = [[YogaBentoCardView alloc] initWithFrame:NSZeroRect];
    NSMutableArray *buttons = [NSMutableArray array];
    for (YogaControl *control in _model.controls) {
        YogaControlButton *button = [[YogaControlButton alloc] initWithControl:control];
        [_controlsCard addSubview:button];
        [buttons addObject:button];
    }
    _controlButtons = buttons;
    [_dashboardGroup addSubview:_controlsCard];
}

- (void)buildComputeRow {
    _computeRow = [[YogaFlippedView alloc] initWithFrame:NSZeroRect];
    [_dashboardGroup addSubview:_computeRow];
    CGFloat contentW = kTileWidth - 2 * kInset;

    _cpuCard = [[YogaBentoCardView alloc] initWithFrame:NSZeroRect];
    [_computeRow addSubview:_cpuCard];
    addCardHeader(_cpuCard, @"cpu", L(@"panel.cpu.title"), 66.0, NULL);
    _cpuPctLabel = addLabel(_cpuCard, digitFont(16.5, NSFontWeightBold), [NSColor labelColor], NSTextAlignmentRight,
                            NSMakeRect(kTileWidth - kInset - 57.0, 7.0, 57.0, 21.0));
    _cpuSparkView = [[YogaSparklineView alloc] initWithFrame:NSMakeRect(kInset, 33.0, contentW, 26.0)];
    _cpuSparkView.primaryColor = [NSColor controlAccentColor];
    [_cpuCard addSubview:_cpuSparkView];
    _cpuFreqLabel = addLabel(_cpuCard, footerFont(), [NSColor secondaryLabelColor], NSTextAlignmentLeft,
                             NSMakeRect(kInset, 64.0, contentW, 15.0));
    _cpuDetail = [[YogaDetailList alloc] initWithFontSize:10.0];
    _cpuLoadRow = [_cpuDetail addRow:L(@"panel.cpu.kv.load")];
    _cpuSplitRow = [_cpuDetail addRow:L(@"panel.cpu.kv.split")];
    for (unsigned i = 0; i < kYogaMaxClusters; ++i) _cpuClusterRow[i] = [_cpuDetail addRow:[self clusterName:i]];
    [_cpuCard addSubview:_cpuDetail];

    _memCard = [[YogaBentoCardView alloc] initWithFrame:NSZeroRect];
    [_computeRow addSubview:_memCard];
    _memSymbolView = addCardHeader(_memCard, @"square.stack.3d.up", L(@"panel.mem.title"), 66.0, NULL);
    _memPctLabel = addLabel(_memCard, digitFont(16.5, NSFontWeightBold), [NSColor labelColor], NSTextAlignmentRight,
                            NSMakeRect(kTileWidth - kInset - 57.0, 7.0, 57.0, 21.0));
    _memBarView = [[YogaCapsuleBarView alloc] initWithFrame:NSMakeRect(kInset, 42.5, contentW, 7.0)];
    [_memCard addSubview:_memBarView];
    _memUsedLabel = addLabel(_memCard, footerFont(), [NSColor secondaryLabelColor], NSTextAlignmentLeft, NSZeroRect);
    _memPressureDot = [[YogaDotView alloc] initWithFrame:NSZeroRect];
    [_memCard addSubview:_memPressureDot];
    _memPressureLabel = addLabel(_memCard, textFont(10.5, NSFontWeightRegular), [NSColor secondaryLabelColor],
                                 NSTextAlignmentRight, NSZeroRect);
    _memDetail = [[YogaDetailList alloc] initWithFontSize:10.0];
    _memAppRow = [_memDetail addRow:L(@"panel.mem.kv.app")];
    _memWiredRow = [_memDetail addRow:L(@"panel.mem.kv.wired")];
    _memCompRow = [_memDetail addRow:L(@"panel.mem.kv.comp")];
    _memSwapRow = [_memDetail addRow:L(@"panel.mem.kv.swap")];
    [_memCard addSubview:_memDetail];
}

- (void)buildNetCard {
    _netCard = [[YogaBentoCardView alloc] initWithFrame:NSZeroRect];
    [_dashboardGroup addSubview:_netCard];
    NSTextField *title = nil;
    _netSymbolView = addCardHeader(_netCard, @"network", L(@"panel.net.title"), 110.0, &title);
    _netTitleLabel = title;
    _netSessionLabel = addLabel(_netCard, digitFont(10.0, NSFontWeightRegular), [NSColor tertiaryLabelColor],
                                NSTextAlignmentRight, NSMakeRect(146.0, 11.0, kInnerWidth - kInset - 146.0, 14.0));
    NSFont *arrowFont = textFont(13.0, NSFontWeightBold), *rateFont = digitFont(14.5, NSFontWeightBold);
    _netDownArrow = addLabel(_netCard, arrowFont, [NSColor systemCyanColor], NSTextAlignmentLeft,
                             NSMakeRect(kInset, 41.0, 15.0, 18.0));
    _netDownArrow.stringValue = @"↓";
    _netDownValueLabel = addLabel(_netCard, rateFont, [NSColor labelColor], NSTextAlignmentLeft,
                                  NSMakeRect(26.0, 40.0, 96.0, 20.0));
    _netUpArrow = addLabel(_netCard, arrowFont, [NSColor systemGreenColor], NSTextAlignmentLeft,
                           NSMakeRect(124.0, 41.0, 15.0, 18.0));
    _netUpArrow.stringValue = @"↑";
    _netUpValueLabel = addLabel(_netCard, rateFont, [NSColor labelColor], NSTextAlignmentLeft,
                                NSMakeRect(138.0, 40.0, 92.0, 20.0));
    _netSparkView = [[YogaSparklineView alloc] initWithFrame:NSMakeRect(kInnerWidth - kInset - 90.0, 36.0, 90.0, 28.0)];
    _netSparkView.primaryColor = [NSColor systemCyanColor];
    _netSparkView.secondaryColor = [NSColor systemGreenColor];
    [_netCard addSubview:_netSparkView];
    _netDetail = [[YogaDetailList alloc] initWithFontSize:10.5];
    _netIfaceRow = [_netDetail addRow:L(@"panel.net.kv.iface")];
    _netPacketsRow = [_netDetail addRow:L(@"panel.net.kv.packets")];
    [_netCard addSubview:_netDetail];
}

- (void)buildPowerCard {
    _powerCard = [[YogaBentoCardView alloc] initWithFrame:NSZeroRect];
    [_dashboardGroup addSubview:_powerCard];
    _powerSymbolView = makeSymbolView(@"battery.100percent", 13.0, [NSColor systemGreenColor]);
    _powerSymbolView.frame = NSMakeRect(kInset, 10.0, 18.0, 18.0);
    [_powerCard addSubview:_powerSymbolView];
    _powerStateLabel = addLabel(_powerCard, digitFont(13.0, NSFontWeightSemibold), [NSColor labelColor],
                                NSTextAlignmentLeft, NSZeroRect);
    _powerBadgePill = [[YogaPillView alloc] initWithSize:YogaPillSmall style:YogaPillStylePlain];
    [_powerCard addSubview:_powerBadgePill];
    _powerBarView = [[YogaCapsuleBarView alloc] initWithFrame:NSMakeRect(kInset, 38.0, kInnerWidth - 2 * kInset, 6.0)];
    [_powerCard addSubview:_powerBarView];
    _powerTimeLabel = addLabel(_powerCard, digitFont(11.0, NSFontWeightRegular), [NSColor secondaryLabelColor],
                               NSTextAlignmentLeft, NSZeroRect);
    _thermalDot = [[YogaDotView alloc] initWithFrame:NSZeroRect];
    [_powerCard addSubview:_thermalDot];
    _thermalLabel = addLabel(_powerCard, digitFont(11.0, NSFontWeightRegular), [NSColor secondaryLabelColor],
                             NSTextAlignmentRight, NSZeroRect);
    _powerDetail = [[YogaDetailList alloc] initWithFontSize:10.5];
    _powerInputRow = [_powerDetail addRow:L(@"panel.power.kv.input")];
    _powerWattsRow = [_powerDetail addRow:L(@"panel.power.kv.power")];
    _powerBatteryRow = [_powerDetail addRow:L(@"panel.power.kv.battery")];
    _powerThermalRow = [_powerDetail addRow:L(@"panel.power.kv.thermal")];
    [_powerCard addSubview:_powerDetail];
}

- (void)buildHardwareCard {
    _hwCard = [[YogaBentoCardView alloc] initWithFrame:NSZeroRect];
    [_dashboardGroup addSubview:_hwCard];
    addCardHeader(_hwCard, @"desktopcomputer", L(@"panel.hw.title"), kInnerWidth - kTitleX - kInset, NULL);
    _hwDetail = [[YogaDetailList alloc] initWithFontSize:10.5];
    _hwGpuRow = [_hwDetail addRow:L(@"panel.hw.kv.gpu")];
    _hwDisplayRow = [_hwDetail addRow:L(@"panel.hw.kv.display")];
    _hwStorageRow = [_hwDetail addRow:L(@"panel.hw.kv.storage")];
    _hwUptimeRow = [_hwDetail addRow:L(@"panel.hw.kv.uptime")];
    _hwSystemRow = [_hwDetail addRow:L(@"panel.hw.kv.system")];
    NSMutableArray *system = [NSMutableArray array];
    if (_model.kernelRelease) [system addObject:[@"XNU " stringByAppendingString:_model.kernelRelease]];
    if (_model.platformCommit) [system addObject:[_model.platformCommit substringToIndex:MIN(7u, _model.platformCommit.length)]];
    [_hwDetail setValue:system.count ? YogaJoin(system) : nil ofRow:_hwSystemRow];
    [_hwCard addSubview:_hwDetail];
}

// A checkbox per flag, two to a row, the last across the card; returns the bottom.
- (CGFloat)addFlagBoxes:(const YogaFlagBox *)boxes count:(NSUInteger)count to:(NSView *)card {
    CGFloat columnW = (kInnerWidth - 2 * kInset - 6.0) / 2.0;
    for (NSUInteger i = 0; i < count; ++i) {
        BOOL last = i + 1 == count;
        NSButton *box = [NSButton checkboxWithTitle:L(boxes[i].label) target:self action:@selector(onFlagBox:)];
        box.font = bodyFont();
        box.tag = (NSInteger)boxes[i].flag;
        box.frame = NSMakeRect(kInset + (i % 2) * (columnW + 6.0), 30.0 + (i / 2) * 22.0,
                               last ? kInnerWidth - 2 * kInset : columnW, 18.0);
        [card addSubview:box];
        [_flagBoxes addObject:box];
    }
    return 30.0 + ((count + 1) / 2) * 22.0;
}

- (YogaBentoCardView *)addPrefCard:(NSString *)section {
    YogaBentoCardView *card = [[YogaBentoCardView alloc] initWithFrame:NSZeroRect];
    addLabel(card, sectionFont(), [NSColor secondaryLabelColor], NSTextAlignmentLeft,
             NSMakeRect(kInset, 9.0, 150.0, 16.0)).stringValue = L(section);
    [_customizeGroup addSubview:card];
    return card;
}

- (NSSegmentedControl *)addSegments:(NSArray<NSString *> *)labels to:(NSView *)card frame:(NSRect)frame
                             action:(SEL)action {
    NSSegmentedControl *seg = [NSSegmentedControl segmentedControlWithLabels:labels
                                                                trackingMode:NSSegmentSwitchTrackingSelectOne
                                                                      target:self
                                                                      action:action];
    seg.controlSize = NSControlSizeSmall;
    seg.font = textFont(11.0, NSFontWeightRegular);
    seg.frame = frame;
    for (NSUInteger i = 0; i < labels.count; ++i) [seg setWidth:floor((frame.size.width - 4.0) / labels.count) forSegment:i];
    [card addSubview:seg];
    return seg;
}

- (void)buildCustomize {
    _customizeGroup = [[YogaFlippedView alloc] initWithFrame:NSZeroRect];
    [_container addSubview:_customizeGroup];
    _flagBoxes = [NSMutableArray array];
    __weak typeof(self) weakSelf = self;

    _barPrefCard = [self addPrefCard:@"cust.bar.section"];
    CGFloat y = [self addFlagBoxes:kBarBoxes count:sizeof(kBarBoxes) / sizeof(kBarBoxes[0]) to:_barPrefCard];
    [_barPrefCard addSubview:[[YogaHairlineView alloc] initWithFrame:NSMakeRect(kInset, y + 2.0, kInnerWidth - 2 * kInset, 1.0)]];
    addLabel(_barPrefCard, bodyFont(), [NSColor secondaryLabelColor], NSTextAlignmentLeft,
             NSMakeRect(kInset, y + 11.0, 88.0, 17.0)).stringValue = L(@"cust.bar.netStyle");
    _segNetStyle = [self addSegments:@[L(@"cust.bar.netSingle"), L(@"cust.bar.netDual")] to:_barPrefCard
                               frame:NSMakeRect(106.0, y + 8.0, kInnerWidth - kInset - 106.0, 22.0)
                              action:@selector(onNetStyle:)];
    _barPrefCard.frame = NSMakeRect(0, 0, kInnerWidth, y + 38.0);

    _panelPrefCard = [self addPrefCard:@"cust.panel.section"];
    y = [self addFlagBoxes:kPanelBoxes count:sizeof(kPanelBoxes) / sizeof(kPanelBoxes[0]) to:_panelPrefCard];
    _panelPrefCard.frame = NSMakeRect(0, 0, kInnerWidth, y + 6.0);

    // One row per quick control: shown in the panel, and as its own menu bar item.
    _controlsPrefCard = [self addPrefCard:@"cust.controls.section"];
    NSTextField *panelHead = addLabel(_controlsPrefCard, captionFont(), [NSColor tertiaryLabelColor],
                                      NSTextAlignmentCenter, NSMakeRect(kInnerWidth - 160.0, 10.0, 70.0, 14.0));
    panelHead.stringValue = L(@"cust.controls.panel");
    NSTextField *barHead = addLabel(_controlsPrefCard, captionFont(), [NSColor tertiaryLabelColor],
                                    NSTextAlignmentCenter, NSMakeRect(kInnerWidth - 84.0, 10.0, 70.0, 14.0));
    barHead.stringValue = L(@"cust.controls.bar");
    _chkControlPanel = [NSMutableArray array];
    _chkControlBar = [NSMutableArray array];
    y = 30.0;
    for (NSUInteger i = 0; i < _model.controls.count; ++i) {
        addLabel(_controlsPrefCard, bodyFont(), [NSColor labelColor], NSTextAlignmentLeft,
                 NSMakeRect(kInset, y, kInnerWidth - 176.0, 18.0)).stringValue = _model.controls[i].label;
        for (NSUInteger bar = 0; bar < 2; ++bar) {
            NSButton *box = [NSButton checkboxWithTitle:@"" target:self action:@selector(onPlaceControl:)];
            box.tag = (NSInteger)i;
            box.frame = NSMakeRect(bar ? kInnerWidth - 58.0 : kInnerWidth - 134.0, y, 18.0, 18.0);
            [_controlsPrefCard addSubview:box];
            [bar ? _chkControlBar : _chkControlPanel addObject:box];
        }
        y += 22.0;
    }
    _controlsPrefCard.frame = NSMakeRect(0, 0, kInnerWidth, y + 6.0);
    _controlsPrefCard.hidden = _model.controls.count == 0;

    _refreshCard = [self addPrefCard:@"cust.refresh.section"];
    NSMutableArray *choices = [NSMutableArray array];
    for (NSUInteger i = 0; i < kYogaRefreshChoiceCount; ++i) {
        [choices addObject:[NSString stringWithFormat:L(@"cust.refresh.seconds"), kYogaRefreshChoices[i]]];
    }
    _segRefresh = [self addSegments:choices to:_refreshCard frame:NSMakeRect(kInset, 31.0, kInnerWidth - 2 * kInset, 24.0)
                             action:@selector(onRefresh:)];
    y = 64.0;
    if (_model.showsLaunchAtLogin) {
        _chkLaunchAtLogin = [NSButton checkboxWithTitle:L(@"cust.launchAtLogin") target:self
                                                 action:@selector(onLaunchAtLogin:)];
        _chkLaunchAtLogin.font = bodyFont();
        _chkLaunchAtLogin.frame = NSMakeRect(kInset, 62.0, kInnerWidth - 2 * kInset, 18.0);
        [_refreshCard addSubview:_chkLaunchAtLogin];
        y = 88.0;
    }
    _refreshCard.frame = NSMakeRect(0, 0, kInnerWidth, y);

    _resetBtn = [[YogaPillView alloc] initWithSize:YogaPillButton style:YogaPillStyleCard];
    _resetBtn.text = L(@"cust.reset");
    _resetBtn.onAction = ^{ [weakSelf.delegate popoverDidResetPrefs]; };
    [_customizeGroup addSubview:_resetBtn];
    _doneBtn = [[YogaPillView alloc] initWithSize:YogaPillButton style:YogaPillStyleAccentSolid];
    _doneBtn.text = L(@"cust.done");
    _doneBtn.onAction = ^{ weakSelf.customizeMode = NO; };
    [_customizeGroup addSubview:_doneBtn];
}

- (void)setLaunchAtLogin:(BOOL)launchAtLogin {
    _launchAtLogin = launchAtLogin;
    _chkLaunchAtLogin.state = launchAtLogin ? NSControlStateValueOn : NSControlStateValueOff;
}

#pragma mark - Preferences

- (void)prefsChanged {
    if (!self.isViewLoaded) return;
    [self syncCustomize];
    [self relayout];
}

- (void)syncCustomize {
    YogaPrefs prefs = _store.prefs;
    for (NSButton *box in _flagBoxes) {
        box.state = prefs.flags[box.tag] ? NSControlStateValueOn : NSControlStateValueOff;
        if (box.tag == YogaFlagBarPowerOnBattery) box.enabled = prefs.flags[YogaFlagBarPower];
    }
    _segNetStyle.selectedSegment = prefs.flags[YogaFlagBarNetDualStacked] ? 1 : 0;
    for (NSUInteger i = 0; i < kYogaRefreshChoiceCount; ++i) {
        if (kYogaRefreshChoices[i] == prefs.refreshSec) _segRefresh.selectedSegment = (NSInteger)i;
    }
    for (NSUInteger i = 0; i < _model.controls.count; ++i) {
        NSString *identifier = _model.controls[i].identifier;
        _chkControlPanel[i].state = [_store control:identifier inBar:NO] ? NSControlStateValueOn : NSControlStateValueOff;
        _chkControlBar[i].state = [_store control:identifier inBar:YES] ? NSControlStateValueOn : NSControlStateValueOff;
    }
    _chkLaunchAtLogin.state = _launchAtLogin ? NSControlStateValueOn : NSControlStateValueOff;
}

- (void)onFlagBox:(NSButton *)box {
    YogaPrefs prefs = _store.prefs;
    BOOL on = box.state == NSControlStateValueOn;
    prefs.flags[box.tag] = on;
    if (box.tag == YogaFlagExpandByDefault) self.expanded = on;
    [self.delegate popoverDidChangePrefs:prefs];
}

- (void)onNetStyle:(NSSegmentedControl *)seg {
    YogaPrefs prefs = _store.prefs;
    prefs.flags[YogaFlagBarNetDualStacked] = seg.selectedSegment == 1;
    [self.delegate popoverDidChangePrefs:prefs];
}

- (void)onRefresh:(NSSegmentedControl *)seg {
    YogaPrefs prefs = _store.prefs;
    prefs.refreshSec = kYogaRefreshChoices[MAX(0, seg.selectedSegment)];
    [self.delegate popoverDidChangePrefs:prefs];
}

- (void)onPlaceControl:(NSButton *)box {
    [self.delegate popoverDidPlaceControl:_model.controls[box.tag] inBar:[_chkControlBar containsObject:box]
                                    shown:box.state == NSControlStateValueOn];
}

- (void)onLaunchAtLogin:(NSButton *)box {
    [self.delegate popoverRequestLaunchAtLogin:box.state == NSControlStateValueOn];
}

#pragma mark - Layout

- (void)setCustomizeMode:(BOOL)customizeMode {
    if (_customizeMode == customizeMode) return;
    _customizeMode = customizeMode;
    if (!self.isViewLoaded) return;
    [self syncCustomize];
    [self relayout];
}

- (void)setExpanded:(BOOL)expanded {
    if (_expanded == expanded) return;
    _expanded = expanded;
    if (self.isViewLoaded) [self relayout];
}

// Stacks the visible cards, each laid out by its own method, and sizes the popover to them.
- (void)relayout {
    [self layoutHeader];
    CGFloat bodyH = _customizeMode ? [self layoutCustomize] : [self layoutDashboard];
    _dashboardGroup.hidden = _customizeMode;
    _customizeGroup.hidden = !_customizeMode;
    (_customizeMode ? _customizeGroup : _dashboardGroup).frame = NSMakeRect(kPadX, kContentTop, kInnerWidth, bodyH);
    NSSize size = NSMakeSize(kPopoverWidth, kContentTop + bodyH + kPadX);
    // NSPopover resizes its window and content view itself; resizing the content view first leaves it believing the
    // size already matches, so expanding would clip the top.
    self.preferredContentSize = size;
    if (self.owningPopover) {
        self.owningPopover.contentSize = size;
    } else {
        [_effectView setFrameSize:size];
    }
}

- (CGFloat)layoutCustomize {
    CGFloat y = 0.0;
    for (NSView *card in @[_barPrefCard, _panelPrefCard, _controlsPrefCard, _refreshCard]) {
        if (card.hidden) continue;
        card.frame = NSMakeRect(0, y, kInnerWidth, card.frame.size.height);
        y += card.frame.size.height + kGap;
    }
    y += 2.0;
    _resetBtn.frame = NSMakeRect(0, y, MAX(102.0, _resetBtn.fittedWidth), kToggleHeight);
    _doneBtn.frame = NSMakeRect(kInnerWidth - 94.0, y, 94.0, kToggleHeight);
    return y + kToggleHeight;
}

- (CGFloat)layoutDashboard {
    YogaPrefs prefs = _store.prefs;
    NSArray<NSView *> *cards = @[_computeRow, _netCard, _powerCard, _hwCard, _expandToggleBtn, _controlsCard,
                                 _emptyHintCard];
    CGFloat heights[7] = {
        prefs.flags[YogaFlagPanelCompute] ? [self layoutComputeRow] : 0.0,
        prefs.flags[YogaFlagPanelNetwork] ? [self layoutNetCard] : 0.0,
        prefs.flags[YogaFlagPanelPower] ? [self layoutPowerCard] : 0.0,
        _expanded ? [self layoutHardwareCard] : 0.0,
        [self layoutExpandToggle],
        [self layoutControlsCard],
        0.0,
    };
    // The hint stands for the modules the Customize page turns on and off.
    BOOL anyCard = NO;
    for (unsigned i = 0; i < 6; ++i) anyCard |= (i < 4 || i == 5) && heights[i] > 0.0;
    if (!anyCard) heights[6] = [self layoutEmptyHint];
    CGFloat y = 0.0;
    for (unsigned i = 0; i < 7; ++i) {
        cards[i].hidden = heights[i] <= 0.0;
        if (cards[i].hidden) continue;
        if (y > 0.0) y += kGap;
        cards[i].frame = NSMakeRect(0, y, kInnerWidth, heights[i]);
        y += heights[i];
    }
    return y;
}

// A card's details below its summary, overlapping its bottom padding.
- (CGFloat)heightWithDetail:(YogaDetailList *)list base:(CGFloat)base width:(CGFloat)width {
    list.hidden = !_expanded;
    if (!_expanded) return base;
    CGFloat h = [list layoutWithWidth:width];
    list.frame = NSMakeRect(0, base - 2.0, width, h);
    return h > 0.0 ? base - 2.0 + h + kListBottom : base;
}

- (CGFloat)layoutComputeRow {
    CGFloat h = MAX([self heightWithDetail:_cpuDetail base:kTileHeight width:kTileWidth],
                    [self heightWithDetail:_memDetail base:kTileHeight width:kTileWidth]);
    _cpuCard.frame = NSMakeRect(0, 0, kTileWidth, h);
    _memCard.frame = NSMakeRect(kTileWidth + kGap, 0, kTileWidth, h);
    CGFloat right = kTileWidth - kInset;
    CGFloat pW = labelWidth(_memPressureLabel, _memPressureLabel.stringValue);
    _memPressureLabel.frame = NSMakeRect(right - pW, 64.0, pW, 15.0);
    _memPressureDot.frame = NSMakeRect(NSMinX(_memPressureLabel.frame) - 8.5, 68.0, 6.5, 6.5);
    _memUsedLabel.frame = NSMakeRect(kInset, 64.0, MAX(0.0, NSMinX(_memPressureDot.frame) - 2.0 - kInset), 15.0);
    return h;
}

- (CGFloat)layoutNetCard {
    return [self heightWithDetail:_netDetail base:kNetHeight width:kInnerWidth];
}

// Expanded, the battery's temperature is in its own row.
- (NSString *)thermalSummary {
    return !_expanded && _batteryTemp ? [NSString stringWithFormat:L(@"panel.thermal.withTemp"), _thermalState, _batteryTemp]
                                      : [NSString stringWithFormat:L(@"panel.thermal.only"), _thermalState ?: @""];
}

// The battery's bar and time row, or for a Mac without a battery only the thermal row.
- (CGFloat)layoutPowerCard {
    CGFloat right = kInnerWidth - kInset;
    _powerBarView.hidden = _powerTimeLabel.hidden = !_batteryInstalled;
    CGFloat badgeW = MIN(_powerBadgePill.fittedWidth, kInnerWidth / 2.0 - kInset);
    _powerBadgePill.frame = NSMakeRect(right - badgeW, 11.0, badgeW, 16.0);
    _powerStateLabel.frame = NSMakeRect(34.0, 10.0, NSMinX(_powerBadgePill.frame) - 4.0 - 34.0, 18.0);
    CGFloat rowY = _batteryInstalled ? 53.0 : 36.0;
    _thermalLabel.stringValue = [self thermalSummary];
    CGFloat thW = MIN(labelWidth(_thermalLabel, _thermalLabel.stringValue), kInnerWidth / 2.0);
    _thermalLabel.frame = NSMakeRect(right - thW, rowY, thW, 16.0);
    _thermalDot.frame = NSMakeRect(NSMinX(_thermalLabel.frame) - 9.0, rowY + 4.5, 6.5, 6.5);
    _powerTimeLabel.frame = NSMakeRect(kInset, rowY, NSMinX(_thermalDot.frame) - 4.0 - kInset, 16.0);
    return [self heightWithDetail:_powerDetail base:rowY + 27.0 width:kInnerWidth];
}

- (CGFloat)layoutHardwareCard {
    CGFloat h = [self heightWithDetail:_hwDetail base:kHardwareHeader width:kInnerWidth];
    return h > kHardwareHeader ? h : 0.0;
}

- (CGFloat)layoutExpandToggle {
    _expandToggleBtn.text = L(_expanded ? @"panel.expand.less" : @"panel.expand.more");
    _expandToggleBtn.symbolName = _expanded ? @"chevron.up" : @"chevron.down";
    return kToggleHeight;
}

// Up to four buttons a row, evenly spread across the card.
- (CGFloat)layoutControlsCard {
    NSMutableArray<YogaControlButton *> *visible = [NSMutableArray array];
    for (YogaControlButton *b in _controlButtons) {
        b.hidden = ![_store control:b.control.identifier inBar:NO];
        if (!b.hidden) [visible addObject:b];
    }
    if (visible.count == 0) return 0.0;
    CGFloat columnW = floor((kInnerWidth - 2 * kGap) / (CGFloat)kControlsPerRow);
    for (NSUInteger i = 0; i < visible.count; ++i) {
        NSUInteger row = i / kControlsPerRow, col = i % kControlsPerRow;
        NSUInteger inRow = MIN((NSUInteger)kControlsPerRow, visible.count - row * kControlsPerRow);
        CGFloat x0 = floor((kInnerWidth - columnW * (CGFloat)inRow) / 2.0);
        visible[i].frame = NSMakeRect(x0 + columnW * (CGFloat)col, kInset + (kControlHeight + 10.0) * (CGFloat)row,
                                      columnW, kControlHeight);
    }
    NSUInteger rows = (visible.count + kControlsPerRow - 1) / kControlsPerRow;
    return kInset + (kControlHeight + 10.0) * (CGFloat)rows;
}

- (CGFloat)layoutEmptyHint {
    _emptyHintLabel.frame = NSMakeRect(kInset, 20.0, kInnerWidth - 2 * kInset, 18.0);
    return 58.0;
}

- (YogaDetail)detailsNeeded {
    if (_customizeMode) return 0;
    YogaPrefs prefs = _store.prefs;
    YogaDetail d = 0;
    if (prefs.flags[YogaFlagPanelCompute]) {
        d |= YogaDetailMemory;
        if ((_available & YogaAvailableClusterFreq) || _expanded) d |= YogaDetailClusters;
        d |= YogaDetailCpuTemp;
        if (_expanded) d |= YogaDetailLoad;
    }
    if (prefs.flags[YogaFlagPanelPower]) {
        d |= YogaDetailThermalState;
        if (_expanded) {
            d |= YogaDetailSpeedLimit;
            d |= YogaDetailCpuTemp;
        }
    }
    if (_expanded) {
        d |= YogaDetailHardware;
        if (prefs.flags[YogaFlagPanelNetwork]) d |= YogaDetailAddresses;
    }
    return d;
}

#pragma mark - Updates

- (void)updateControls {
    for (YogaControlButton *b in _controlButtons) [b refresh];
}

- (void)setToolUpdateAvailable:(BOOL)available {
    _moreBtn.badge = available;
}

- (void)updatePlatformRelease:(YogaUpdateState)state latestVersion:(NSString *)latestVersion {
    _updateState = state;
    _latestVersion = [latestVersion copy];
    if (!self.isViewLoaded) return;
    [self refreshVersionPill];
    [self layoutHeader];
}

- (void)refreshVersionPill {
    BOOL newer = _updateState == YogaUpdateStateAvailable && _latestVersion.length > 0;
    _versionPill.text = newer ? [@"↑ " stringByAppendingString:YogaVersionLabel(_latestVersion, nil)]
                              : YogaVersionLabel(_model.platformVersion, nil);
    _versionPill.style = newer ? YogaPillStyleAccentSolid : YogaPillStylePlain;
}

// A name from the profile or the system, localized here once; a cluster without one is numbered.
- (NSString *)clusterName:(unsigned)index {
    NSString *raw = index < _model.clusterNames.count ? _model.clusterNames[index] : @"";
    if (raw.length == 0) return [NSString stringWithFormat:L(@"panel.cpu.cluster"), index + 1];
    return [NSBundle.mainBundle localizedStringForKey:[@"cluster." stringByAppendingString:raw] value:raw table:nil];
}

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
         thermalState:(NSProcessInfoThermalState)thermalState {
    if (!self.isViewLoaded) return;
    BOOL reshape = details.available != _available;
    _available = details.available;
    reshape |= [self refreshCpu:cpu history:cpuHistory count:cpuCount details:details];
    reshape |= [self refreshMemory:mem details:details];
    reshape |= [self refreshNetwork:net details:details rx:rxHistory tx:txHistory count:netCount];
    reshape |= [self refreshPower:power details:details thermalState:thermalState];
    reshape |= [self refreshHardware:details];
    if (reshape) [self relayout];
}

// Each refresh returns whether a row appeared or went, so the cards must be stacked again.
- (BOOL)refreshCpu:(YogaCpuSample)cpu history:(const double *)history count:(unsigned)count
           details:(YogaPanelDetails)details {
    setText(_cpuPctLabel, cpu.valid ? YogaPercent(cpu.totalPercent) : @"--");
    [_cpuSparkView setPrimary:history secondary:NULL count:count maxScale:100.0];

    NSString *split = cpu.valid ? [NSString stringWithFormat:L(@"panel.cpu.userSys"), (int)llround(cpu.userPercent),
                                   (int)llround(cpu.systemPercent)] : @"--";
    NSMutableArray<NSString *> *footer = [NSMutableArray array];
    // Cluster 0 is the fastest current clock; expanded rows list every cluster, while the card footer
    // must fit the half-width tile for three clusters.
    if (details.clusterCount > 0 && details.clusters[0].freqValid) {
        [footer addObject:[YogaGHz(details.clusters[0].mhz) stringByAppendingString:@" GHz"]];
    } else if (cpu.valid) {
        [footer addObject:split];
    }
    if (details.cpuTempValid) [footer addObject:YogaTemp(details.cpuTempC)];
    setText(_cpuFreqLabel, footer.count ? YogaJoin(footer) : @"--");

    BOOL reshape = [_cpuDetail setValue:details.loadValid ? YogaLoad(details.load) : @"--" ofRow:_cpuLoadRow];
    reshape |= [_cpuDetail setValue:split ofRow:_cpuSplitRow];
    BOOL haveFreq = _available & YogaAvailableClusterFreq;
    for (unsigned i = 0; i < kYogaMaxClusters; ++i) {
        YogaClusterInfo c = details.clusters[i];
        NSString *value = nil;
        if (i < details.clusterCount) {
            if (!c.freqValid) value = haveFreq ? @"--" : [NSString stringWithFormat:L(@"panel.cpu.cores"), c.cores];
            else if (c.limitMhz > 0) value = YogaRatio(YogaGHz(c.mhz), YogaGHz(c.limitMhz), @"GHz");
            else value = [YogaGHz(c.mhz) stringByAppendingString:@" GHz"];
        }
        reshape |= [_cpuDetail setValue:value ofRow:_cpuClusterRow[i]];
    }
    return reshape;
}

- (BOOL)refreshMemory:(YogaMemSample)mem details:(YogaPanelDetails)details {
    int level = pressureLevel(details.pressureValid ? details.pressureLevel : 1);
    NSColor *color = levelColor(level);
    _memSymbolView.contentTintColor = color;
    _memPressureDot.dotColor = color;
    _memBarView.barColor = color;
    BOOL valid = mem.valid && mem.totalBytes > 0;
    if (valid) {
        uint64_t active = mem.usedBytes > mem.compressedBytes ? mem.usedBytes - mem.compressedBytes : 0;
        [_memBarView setPrimary:(double)active / (double)mem.totalBytes
                      secondary:(double)mem.compressedBytes / (double)mem.totalBytes];
    }
    setText(_memPctLabel, valid ? YogaPercent(mem.usedPercent) : @"--");
    setText(_memUsedLabel, valid ? YogaRatio(YogaGiB(mem.usedBytes), YogaGiB(mem.totalBytes), @"GB") : @"--");
    if (setText(_memPressureLabel, pressureText(level)) && !_computeRow.hidden) [self layoutComputeRow];

    BOOL reshape = [_memDetail setValue:valid ? YogaBytes(mem.appBytes) : @"--" ofRow:_memAppRow];
    reshape |= [_memDetail setValue:valid ? YogaBytes(mem.wiredBytes) : @"--" ofRow:_memWiredRow];
    reshape |= [_memDetail setValue:valid ? YogaBytes(mem.compressedBytes) : @"--" ofRow:_memCompRow];
    reshape |= [_memDetail setValue:details.swapValid ? YogaBytes(details.swapUsedBytes) : @"--" ofRow:_memSwapRow];
    return reshape;
}

- (BOOL)refreshNetwork:(YogaNetSample)net details:(YogaPanelDetails)details rx:(const double *)rx
                    tx:(const double *)tx count:(unsigned)count {
    setText(_netDownValueLabel, YogaRate(net.valid ? net.rxBytesPerSec : 0));
    setText(_netUpValueLabel, YogaRate(net.valid ? net.txBytesPerSec : 0));

    NSString *symbol = @"network", *kind = L(@"panel.net.offline");
    if (net.activeLink) {
        switch (net.primaryKind) {
            case YogaNetLinkWiFi:
                symbol = @"wifi";
                kind = L(@"panel.net.wifi");
                break;
            case YogaNetLinkCellular:
                symbol = @"antenna.radiowaves.left.and.right";
                kind = L(@"panel.net.cellular");
                break;
            case YogaNetLinkUSB:
                kind = L(@"panel.net.usb");
                break;
            case YogaNetLinkEthernet:
            case YogaNetLinkNone:
                kind = L(@"panel.net.ethernet");
                break;
        }
    }
    setSymbol(_netSymbolView, symbol, 12.0);
    _netSymbolView.contentTintColor = net.activeLink ? [NSColor controlAccentColor] : [NSColor tertiaryLabelColor];
    setText(_netTitleLabel, kind);
    setText(_netSessionLabel, [NSString stringWithFormat:L(@"panel.net.session"), YogaBytes(net.sessionRxBytes),
                               YogaBytes(net.sessionTxBytes)]);
    double peak = MAX(yoga_sparkline_peak(rx, count, 65536.0), yoga_sparkline_peak(tx, count, 65536.0));
    [_netSparkView setPrimary:rx secondary:tx count:count maxScale:peak];

    NSString *iface = details.address[0] ? YogaJoin(@[@(details.addressInterface), @(details.address)]) : @"--";
    BOOL reshape = [_netDetail setValue:iface ofRow:_netIfaceRow];
    reshape |= [_netDetail setValue:[NSString stringWithFormat:L(@"panel.net.packets.val"), YogaCount(net.totalRxPackets),
                                     YogaCount(net.totalTxPackets), YogaCount(net.totalErrors)]
                              ofRow:_netPacketsRow];
    return reshape;
}

- (BOOL)refreshPower:(YogaPowerSample)power details:(YogaPanelDetails)details
        thermalState:(NSProcessInfoThermalState)thermalState {
    BOOL battery = power.valid ? power.batteryInstalled : _batteryInstalled;
    BOOL reshape = battery != _batteryInstalled;
    _batteryInstalled = battery;
    int level = thermalLevel(thermalState);
    NSString *state = thermalText(thermalState);
    if (details.thermalStateValid) {
        int kernelLevel = kernelThermalLevel(details.thermalState);
        if (kernelLevel > level) {
            level = kernelLevel;
            state = kernelThermalText(details.thermalState);
        }
    }
    _thermalDot.dotColor = levelColor(level);
    _thermalState = state;
    _batteryTemp = power.valid && power.temperatureValid ? YogaTemp(power.temperatureC) : nil;
    BOOL relayoutCard = ![_thermalLabel.stringValue isEqualToString:[self thermalSummary]];

    NSMutableArray<NSString *> *thermal = [NSMutableArray arrayWithObject:state];
    if (details.speedLimitValid) [thermal addObject:[NSString stringWithFormat:L(@"panel.power.val.limit"),
                                                     YogaPercent(details.speedLimitPct)]];
    if (details.skinTempValid) [thermal addObject:[NSString stringWithFormat:L(@"panel.power.val.body"),
                                                   YogaTemp(details.skinTempC)]];
    else if (details.cpuTempValid) [thermal addObject:YogaTemp(details.cpuTempC)];
    reshape |= [_powerDetail setValue:YogaJoin(thermal) ofRow:_powerThermalRow];

    if (!power.valid) {
        setText(_powerStateLabel, L(@"panel.power.unavailable"));
        _powerBadgePill.hidden = YES;
        [_powerBarView setPrimary:0.0 secondary:0.0];
        setText(_powerTimeLabel, @"--");
        reshape |= [_powerDetail setValue:nil ofRow:_powerInputRow];
        reshape |= [_powerDetail setValue:nil ofRow:_powerWattsRow];
        reshape |= [_powerDetail setValue:nil ofRow:_powerBatteryRow];
        if (relayoutCard && !reshape && !_powerCard.hidden) [self layoutPowerCard];
        return reshape;
    }

    NSString *symbol = @"battery.100percent";
    NSColor *color = [NSColor systemGreenColor];
    if (!power.batteryInstalled || (power.online && !power.charging)) {
        symbol = @"powerplug";
    } else if (power.charging) {
        symbol = @"battery.100percent.bolt";
        if (power.fastCharging) color = fastChargeColor();
    } else if (power.percent < 15) {
        symbol = @"battery.0percent";
        color = [NSColor systemRedColor];
    } else if (power.percent < 25) {
        symbol = @"battery.25percent";
        color = [NSColor systemOrangeColor];
    } else if (power.percent < 60) {
        symbol = @"battery.50percent";
    } else if (power.percent < 85) {
        symbol = @"battery.75percent";
    }
    setSymbol(_powerSymbolView, symbol, 13.0);
    _powerSymbolView.contentTintColor = color;
    _powerBarView.barColor = color;
    [_powerBarView setPrimary:power.percent / 100.0 secondary:0.0];

    NSString *stateText;
    if (!power.batteryInstalled) stateText = L(@"panel.power.externalOnly");
    else if (power.charging) stateText = [NSString stringWithFormat:L(@"panel.power.charging"), power.percent];
    else if (power.online && power.fullyCharged) stateText = [NSString stringWithFormat:L(@"panel.power.full"), power.percent];
    else if (power.online) stateText = [NSString stringWithFormat:L(@"panel.power.external"), power.percent];
    else stateText = [NSString stringWithFormat:L(@"panel.power.battery"), power.percent];
    setText(_powerStateLabel, stateText);

    NSString *badge;
    if (!power.batteryInstalled) {
        badge = [NSString stringWithFormat:L(@"panel.power.systemBadge"),
                 YogaWatts(power.loadW > 0.0 ? power.loadW : power.inputW)];
    } else if (power.online) {
        NSString *tag = power.adapterDescription[0] ? @(power.adapterDescription)
                      : L(power.fastCharging ? @"panel.power.fastTag" : @"panel.power.usbTag");
        NSString *value = nil;
        if (power.inputMeasured) value = YogaWatts(power.inputW);
        else if (power.adapterRatedW > 0.0)
            value = [NSString stringWithFormat:L(@"panel.power.ratedBadge"), YogaWatts(power.adapterRatedW)];
        badge = value ? YogaJoin(@[tag, value]) : tag;
    } else {
        badge = [NSString stringWithFormat:L(@"panel.power.drawBadge"), YogaWatts(power.loadW)];
    }
    _powerBadgePill.hidden = NO;
    _powerBadgePill.symbolName = power.batteryInstalled && power.online ? @"bolt.fill" : nil;
    _powerBadgePill.style = power.fastCharging ? YogaPillStyleFastCharge : YogaPillStylePlain;
    relayoutCard |= ![_powerBadgePill.text isEqualToString:badge];
    _powerBadgePill.text = badge;

    NSString *time;
    if (power.charging) time = YogaTimeLeft(power.timeToFullMin, YES) ?: L(@"panel.power.chargingSub");
    else if (power.online) time = L(@"panel.power.externalSub");
    else time = YogaTimeLeft(power.timeToEmptyMin, NO) ?: L(@"panel.power.batterySub");
    setText(_powerTimeLabel, time);

    BOOL fromInput = power.online || !power.batteryInstalled;
    [_powerDetail setKey:L(fromInput ? @"panel.power.kv.input" : @"panel.power.kv.cell") ofRow:_powerInputRow];
    NSString *input = nil;
    if (fromInput) {
        if (power.inputMv) input = YogaJoin(@[YogaVolts(power.inputMv), YogaAmps((int)power.inputMa)]);
        else if (power.inputMeasured) input = YogaWatts(power.inputW);
    } else if (power.voltageMv) {
        input = YogaJoin(@[YogaVolts((uint32_t)power.voltageMv), YogaAmps(power.amperageMa)]);
    }
    reshape |= [_powerDetail setValue:input ofRow:_powerInputRow];

    NSMutableArray<NSString *> *watts = [NSMutableArray array];
    if (power.batteryInstalled) [watts addObject:[NSString stringWithFormat:L(@"panel.power.val.batt"),
                                                  YogaWattsPrecise(power.batteryW, YES)]];
    if (power.loadW > 0.0) [watts addObject:[NSString stringWithFormat:L(@"panel.power.val.sys"),
                                             YogaWattsPrecise(power.loadW, NO)]];
    reshape |= [_powerDetail setValue:watts.count ? YogaJoin(watts) : nil ofRow:_powerWattsRow];

    NSMutableArray<NSString *> *health = [NSMutableArray array];
    if (power.healthValid) [health addObject:[NSString stringWithFormat:L(@"panel.power.val.health"),
                                              YogaPercent(power.healthPct)]];
    if (power.cyclesValid) [health addObject:[NSString stringWithFormat:L(@"panel.power.val.cycles"), power.cycleCount]];
    if (power.temperatureValid) [health addObject:YogaTemp(power.temperatureC)];
    reshape |= [_powerDetail setValue:power.batteryInstalled && health.count ? YogaJoin(health) : nil
                                ofRow:_powerBatteryRow];
    if (relayoutCard && !reshape && !_powerCard.hidden) [self layoutPowerCard];
    return reshape;
}

- (BOOL)refreshHardware:(YogaPanelDetails)details {
    NSString *gpu = nil;
    if (_model.gpuName || (_available & YogaAvailableGpuFreq)) {
        NSMutableArray<NSString *> *parts = [NSMutableArray array];
        if (_model.gpuName) [parts addObject:_model.gpuName];
        // Prefer the live clock over its ceiling; the limit/max pair remains for profiles that report only a ceiling.
        if (details.gpuCurValid && details.gpuFreqValid) {
            [parts addObject:YogaRatio(YogaMHz(details.gpuCurMhz), YogaMHz(details.gpuMaxMhz), @"MHz")];
        } else if (details.gpuCurValid) {
            [parts addObject:[YogaMHz(details.gpuCurMhz) stringByAppendingString:@" MHz"]];
        } else if (details.gpuFreqValid) {
            BOOL limited = details.gpuLimitMhz > 0 && details.gpuLimitMhz < details.gpuMaxMhz;
            [parts addObject:limited ? YogaRatio(YogaMHz(details.gpuLimitMhz), YogaMHz(details.gpuMaxMhz), @"MHz")
                                     : [YogaMHz(details.gpuMaxMhz) stringByAppendingString:@" MHz"]];
        }
        if (details.gpuTempValid) [parts addObject:YogaTemp(details.gpuTempC)];
        if (details.gpuIrqActive) [parts addObject:@"IRQ"];
        gpu = YogaJoin(parts);
    }
    BOOL reshape = [_hwDetail setValue:gpu ofRow:_hwGpuRow];

    NSMutableArray<NSString *> *display = [NSMutableArray array];
    if (details.displayValid) {
        [display addObject:YogaResolution(details.displayWidthPx, details.displayHeightPx)];
        if (details.displayRefreshHz >= 1.0) [display addObject:YogaHz(details.displayRefreshHz)];
    }
    if (details.brightnessValid) [display addObject:[NSString stringWithFormat:L(@"panel.hw.val.brightness"),
                                                     YogaPercent(details.brightnessPct)]];
    reshape |= [_hwDetail setValue:display.count ? YogaJoin(display) : @"--" ofRow:_hwDisplayRow];
    reshape |= [_hwDetail setValue:details.storageValid ? YogaRatio(YogaGiB(details.storageUsedBytes),
                                                                     YogaGiB(details.storageTotalBytes), @"GB")
                                                        : @"--"
                             ofRow:_hwStorageRow];
    reshape |= [_hwDetail setValue:details.uptimeSeconds ? YogaDuration(details.uptimeSeconds) : @"--"
                             ofRow:_hwUptimeRow];
    return reshape;
}

@end
