// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "Registry.h"

@implementation YogaService {
    io_service_t _service;
}

- (instancetype)initWithClass:(NSString *)className {
    self = [super init];
    if (self) _className = [className copy];
    return self;
}

- (void)dealloc {
    if (_service) IOObjectRelease(_service);
}

- (io_service_t)service {
    if (!_service) _service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching(_className.UTF8String));
    return _service;
}

@end

id YogaRegProperty(io_registry_entry_t entry, NSString *key) {
    if (!entry) return nil;
    return CFBridgingRelease(IORegistryEntryCreateCFProperty(entry, (__bridge CFStringRef)key, kCFAllocatorDefault, 0));
}

BOOL YogaRegInt(id value, int64_t *out) {
    if (![value isKindOfClass:[NSNumber class]]) return NO;
    int64_t n = [value longLongValue];
    if (n > INT32_MAX && n <= UINT32_MAX) n = (int32_t)(uint32_t)n;
    *out = n;
    return YES;
}

BOOL YogaRegDouble(id value, double *out) {
    if ([value isKindOfClass:[NSNumber class]] && CFNumberIsFloatType((__bridge CFNumberRef)value)) {
        *out = [value doubleValue];
        return YES;
    }
    int64_t n = 0;
    if (!YogaRegInt(value, &n)) return NO;
    *out = (double)n;
    return YES;
}

NSString *YogaRegString(id value) {
    NSString *s = nil;
    if ([value isKindOfClass:[NSString class]]) {
        s = value;
    } else if ([value isKindOfClass:[NSData class]]) {
        s = [[[NSString alloc] initWithData:value encoding:NSUTF8StringEncoding]
             stringByTrimmingCharactersInSet:[NSCharacterSet characterSetWithCharactersInString:@"\0"]];
    }
    return s.length > 0 ? [s copy] : nil;
}

BOOL YogaRegConformsUpward(io_registry_entry_t entry, const char *className) {
    IOObjectRetain(entry);
    while (entry) {
        if (IOObjectConformsTo(entry, className)) {
            IOObjectRelease(entry);
            return YES;
        }
        io_registry_entry_t parent = 0;
        kern_return_t kr = IORegistryEntryGetParentEntry(entry, kIOServicePlane, &parent);
        IOObjectRelease(entry);
        entry = kr == KERN_SUCCESS ? parent : 0;
    }
    return NO;
}
