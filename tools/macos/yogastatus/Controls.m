// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "Controls.h"
#import "StatusFormat.h"
#import <AppKit/AppKit.h>
#include <ApplicationServices/ApplicationServices.h>
#include <IOKit/pwr_mgt/IOPMLib.h>
#include <notify.h>
#include <stdatomic.h>

// Exported by CoreGraphics and IOKit without a header; Scroll Reverser and LinearMouse use the same calls.
typedef struct __IOHIDEvent *YogaHIDEventRef;
extern YogaHIDEventRef CGEventCopyIOHIDEvent(CGEventRef event);
extern uint64_t IOHIDEventGetSenderID(YogaHIDEventRef event);
extern double IOHIDEventGetFloatValue(YogaHIDEventRef event, uint32_t field);
extern void IOHIDEventSetFloatValue(YogaHIDEventRef event, uint32_t field, double value);
// kIOHIDEventFieldScrollX and Y: IOHIDEventFieldBase(kIOHIDEventTypeScroll = 6) | 0 and | 1.
#define HID_FIELD_SCROLL_X ((6u << 16) | 0u)
#define HID_FIELD_SCROLL_Y ((6u << 16) | 1u)

@interface YogaControl ()
@property (nonatomic, copy) NSString *identifier;
@property (nonatomic, copy) NSString *label;
@property (nonatomic, copy) NSString *symbol;
- (void)changed;
@end

@implementation YogaControl

- (YogaControlState)state {
    return YogaControlOff;
}

- (void)toggle {
}

- (void)refresh {
}

- (void)changed {
    if (self.onChange) self.onChange();
}

@end

#pragma mark - Preference toggle

@interface YogaPreferenceControl : YogaControl
@end

@implementation YogaPreferenceControl {
    YogaControlSpec *_spec;
    BOOL _value;
    int _token;
}

- (instancetype)initWithSpec:(YogaControlSpec *)spec {
    self = [super init];
    if (!self) return nil;
    _spec = spec;
    self.identifier = spec.identifier;
    self.label = spec.label;
    self.symbol = spec.symbol;
    _token = NOTIFY_TOKEN_INVALID;
    if (spec.notify) {
        __weak typeof(self) weakSelf = self;
        notify_register_dispatch(spec.notify.UTF8String, &_token, dispatch_get_main_queue(), ^(int token) {
            (void)token;
            [weakSelf refresh];
        });
    }
    [self read];
    return self;
}

- (void)dealloc {
    if (_token != NOTIFY_TOKEN_INVALID) notify_cancel(_token);
}

- (void)read {
    CFStringRef domain = (__bridge CFStringRef)_spec.domain;
    CFPreferencesAppSynchronize(domain);
    Boolean valid = false;
    BOOL stored = CFPreferencesGetAppBooleanValue((__bridge CFStringRef)_spec.key, domain, &valid) && valid;
    _value = stored != _spec.invert;
}

- (YogaControlState)state {
    return _value ? YogaControlOn : YogaControlOff;
}

- (void)refresh {
    [self read];
    [self changed];
}

- (void)toggle {
    [self read];
    BOOL stored = (!_value) != _spec.invert;
    CFStringRef domain = (__bridge CFStringRef)_spec.domain;
    CFPreferencesSetAppValue((__bridge CFStringRef)_spec.key, stored ? kCFBooleanTrue : kCFBooleanFalse, domain);
    CFPreferencesAppSynchronize(domain);
    if (_spec.notify) notify_post(_spec.notify.UTF8String);
    [self refresh];
}

@end

#pragma mark - Keep awake

@interface YogaKeepAwakeControl : YogaControl
@end

@implementation YogaKeepAwakeControl {
    IOPMAssertionID _assertion;
}

- (instancetype)init {
    self = [super init];
    if (!self) return nil;
    self.identifier = @"keep-awake";
    self.label = L(@"control.keepAwake");
    self.symbol = @"cup.and.saucer";
    return self;
}

- (void)dealloc {
    if (_assertion) IOPMAssertionRelease(_assertion);
}

- (YogaControlState)state {
    return _assertion ? YogaControlOn : YogaControlOff;
}

- (void)toggle {
    if (_assertion) {
        IOPMAssertionRelease(_assertion);
        _assertion = 0;
    } else if (IOPMAssertionCreateWithName(kIOPMAssertPreventUserIdleDisplaySleep, kIOPMAssertionLevelOn,
                                           (__bridge CFStringRef)NSProcessInfo.processInfo.processName, &_assertion) != kIOReturnSuccess) {
        _assertion = 0;
    }
    [self changed];
}

@end

#pragma mark - Scroll direction

enum {
    kReverseMouse = 1u << 0,
    kReverseTrackpad = 1u << 1,
};

typedef NS_ENUM(uint8_t, YogaScrollDevice) {
    YogaScrollUnknown = 0,
    YogaScrollMouse,
    YogaScrollTrackpad,
};

typedef struct {
    uint64_t sender;
    YogaScrollDevice device;
} YogaSenderKind;

static _Atomic uint32_t gReverse;
static CFMachPortRef gTap;
// A tap once installed proves the permission, whether from the user or from the app's signature.
static BOOL gTapAllowed;
// Touched only on the tap's thread.
enum { kSenderCacheSize = 16 };
static YogaSenderKind gSenders[kSenderCacheSize];
static unsigned gSenderNext;

// The sender is the registry entry ID of the HID event service. Multitouch trackpads send from a child of their
// AppleMultitouchTrackpadHIDEventDriver; a service user space created is not in the registry.
static YogaScrollDevice deviceOfSender(uint64_t sender) {
    for (unsigned i = 0; i < kSenderCacheSize; ++i) {
        if (gSenders[i].sender == sender) return gSenders[i].device;
    }
    YogaScrollDevice device = YogaScrollUnknown;
    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IORegistryEntryIDMatching(sender));
    if (svc) {
        BOOL trackpad = [YogaRegProperty(svc, @"HIDScrollAccelerationType") isEqual:@"HIDTrackpadScrollAcceleration"] ||
                        YogaRegConformsUpward(svc, "AppleMultitouchTrackpadHIDEventDriver");
        IOObjectRelease(svc);
        device = trackpad ? YogaScrollTrackpad : YogaScrollMouse;
    }
    gSenders[gSenderNext] = (YogaSenderKind){ sender, device };
    gSenderNext = (gSenderNext + 1) % kSenderCacheSize;
    return device;
}

static CGEventRef scrollTap(CGEventTapProxy proxy, CGEventType type, CGEventRef event, void *info) {
    (void)proxy;
    (void)info;
    if (type == kCGEventTapDisabledByTimeout || type == kCGEventTapDisabledByUserInput) {
        if (gTap) CGEventTapEnable(gTap, true);
        return event;
    }
    if (type != kCGEventScrollWheel) return event;
    uint32_t reverse = atomic_load_explicit(&gReverse, memory_order_relaxed);
    YogaHIDEventRef hid = CGEventCopyIOHIDEvent(event);
    YogaScrollDevice device = YogaScrollUnknown;
    if (hid) {
        uint64_t sender = IOHIDEventGetSenderID(hid);
        if (sender) device = deviceOfSender(sender);
    }
    if (device == YogaScrollUnknown) {
        BOOL continuous = CGEventGetIntegerValueField(event, kCGScrollWheelEventIsContinuous) != 0;
        BOOL phased = CGEventGetIntegerValueField(event, kCGScrollWheelEventScrollPhase) != 0 ||
                      CGEventGetIntegerValueField(event, kCGScrollWheelEventMomentumPhase) != 0;
        device = continuous && phased ? YogaScrollTrackpad : YogaScrollMouse;
    }
    if (reverse & (device == YogaScrollTrackpad ? kReverseTrackpad : kReverseMouse)) {
        int64_t d1 = CGEventGetIntegerValueField(event, kCGScrollWheelEventDeltaAxis1);
        int64_t d2 = CGEventGetIntegerValueField(event, kCGScrollWheelEventDeltaAxis2);
        double f1 = CGEventGetDoubleValueField(event, kCGScrollWheelEventFixedPtDeltaAxis1);
        double f2 = CGEventGetDoubleValueField(event, kCGScrollWheelEventFixedPtDeltaAxis2);
        int64_t p1 = CGEventGetIntegerValueField(event, kCGScrollWheelEventPointDeltaAxis1);
        int64_t p2 = CGEventGetIntegerValueField(event, kCGScrollWheelEventPointDeltaAxis2);
        // Setting a line delta recomputes the point and fixed-point deltas, so those go last (Scroll Reverser MouseTap.m).
        CGEventSetIntegerValueField(event, kCGScrollWheelEventDeltaAxis1, -d1);
        CGEventSetIntegerValueField(event, kCGScrollWheelEventDeltaAxis2, -d2);
        CGEventSetDoubleValueField(event, kCGScrollWheelEventFixedPtDeltaAxis1, -f1);
        CGEventSetDoubleValueField(event, kCGScrollWheelEventFixedPtDeltaAxis2, -f2);
        CGEventSetIntegerValueField(event, kCGScrollWheelEventPointDeltaAxis1, -p1);
        CGEventSetIntegerValueField(event, kCGScrollWheelEventPointDeltaAxis2, -p2);
        if (hid) {
            IOHIDEventSetFloatValue(hid, HID_FIELD_SCROLL_X, -IOHIDEventGetFloatValue(hid, HID_FIELD_SCROLL_X));
            IOHIDEventSetFloatValue(hid, HID_FIELD_SCROLL_Y, -IOHIDEventGetFloatValue(hid, HID_FIELD_SCROLL_Y));
        }
    }
    if (hid) CFRelease(hid);
    return event;
}

// A session tap on its own thread, so a busy main thread or a modal panel never slows scrolling for the whole system.
static BOOL installScrollTap(void) {
    if (gTap) return YES;
    CFMachPortRef port = CGEventTapCreate(kCGSessionEventTap, kCGHeadInsertEventTap, kCGEventTapOptionDefault,
                                          CGEventMaskBit(kCGEventScrollWheel), scrollTap, NULL);
    if (!port) return NO;
    gTapAllowed = YES;
    CFRunLoopSourceRef source = CFMachPortCreateRunLoopSource(kCFAllocatorDefault, port, 0);
    gTap = port;
    NSThread *thread = [[NSThread alloc] initWithBlock:^{
        CFRunLoopAddSource(CFRunLoopGetCurrent(), source, kCFRunLoopCommonModes);
        // Returns once removeScrollTap invalidates the port and the run loop has no source left.
        CFRunLoopRun();
        CFRelease(source);
    }];
    thread.name = @"scroll-tap";
    thread.qualityOfService = NSQualityOfServiceUserInteractive;
    [thread start];
    return YES;
}

static void removeScrollTap(void) {
    if (!gTap) return;
    CFMachPortRef port = gTap;
    gTap = NULL;
    CGEventTapEnable(port, false);
    CFMachPortInvalidate(port);
    CFRelease(port);
}

static NSString *const kTrustChanged = @"com.apple.accessibility.api";

@interface YogaScrollControl : YogaControl
@end

@implementation YogaScrollControl {
    uint32_t _bit;
    YogaFlag _flag;
    YogaPrefStore *_store;
    NSArray<YogaScrollControl *> *_siblings;
}

- (instancetype)initWithBit:(uint32_t)bit store:(YogaPrefStore *)store {
    self = [super init];
    if (!self) return nil;
    _bit = bit;
    _store = store;
    BOOL mouse = bit == kReverseMouse;
    _flag = mouse ? YogaFlagReverseMouse : YogaFlagReverseTrackpad;
    self.identifier = mouse ? @"reverse-mouse" : @"reverse-trackpad";
    self.label = L(mouse ? @"control.reverseMouse" : @"control.reverseTrackpad");
    self.symbol = mouse ? @"computermouse" : @"rectangle.and.hand.point.up.left";
    return self;
}

- (void)setSiblings:(NSArray<YogaScrollControl *> *)siblings {
    _siblings = siblings;
}

- (BOOL)wanted {
    return _store.prefs.flags[_flag];
}

// Installs the tap only while a direction is reversed. An app allowed or denied Accessibility posts kTrustChanged;
// the tap may then install.
- (void)apply {
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        NSArray<YogaScrollControl *> *siblings = self->_siblings;
        [[NSDistributedNotificationCenter defaultCenter] addObserverForName:kTrustChanged object:nil queue:nil
                                                                 usingBlock:^(NSNotification *note) {
            (void)note;
            for (YogaScrollControl *c in siblings) [c refresh];
        }];
    });
    uint32_t reverse = 0;
    for (YogaScrollControl *c in _siblings) {
        if ([c wanted]) reverse |= c->_bit;
    }
    atomic_store(&gReverse, reverse);
    if (reverse) installScrollTap();
    else removeScrollTap();
}

- (YogaControlState)state {
    if (!gTapAllowed && !AXIsProcessTrusted()) return YogaControlNeedsAuthorization;
    return [self wanted] ? YogaControlOn : YogaControlOff;
}

- (void)toggle {
    BOOL wanted = [self wanted];
    if ([self state] == YogaControlNeedsAuthorization && wanted) {
        NSURL *url = [NSURL URLWithString:@"x-apple.systempreferences:com.apple.preference.security?Privacy_Accessibility"];
        [[NSWorkspace sharedWorkspace] openURL:url];
        return;
    }
    YogaPrefs prefs = _store.prefs;
    prefs.flags[_flag] = !wanted;
    [_store save:prefs];
    [self apply];
    if (!wanted && !gTap) {
        AXIsProcessTrustedWithOptions((__bridge CFDictionaryRef)@{ (__bridge NSString *)kAXTrustedCheckOptionPrompt: @YES });
    }
    for (YogaScrollControl *c in _siblings) [c changed];
}

- (void)refresh {
    [self apply];
    [self changed];
}

@end

NSArray<YogaControl *> *YogaMakeControls(YogaProfile *profile, YogaPrefStore *store) {
    NSMutableArray<YogaControl *> *controls = [NSMutableArray array];
    for (YogaControlSpec *spec in profile.controls) {
        [controls addObject:[[YogaPreferenceControl alloc] initWithSpec:spec]];
    }
    [controls addObject:[[YogaKeepAwakeControl alloc] init]];
    YogaScrollControl *mouse = [[YogaScrollControl alloc] initWithBit:kReverseMouse store:store];
    YogaScrollControl *trackpad = [[YogaScrollControl alloc] initWithBit:kReverseTrackpad store:store];
    NSArray *scroll = @[mouse, trackpad];
    [mouse setSiblings:scroll];
    [trackpad setSiblings:scroll];
    [controls addObjectsFromArray:scroll];
    return controls;
}
