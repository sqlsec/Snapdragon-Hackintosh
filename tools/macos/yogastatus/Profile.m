// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "Profile.h"
#include <os/log.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>

NSString *const kYogaSlotClusterFreq = @"cluster_freq";
NSString *const kYogaSlotClusterMaxFreq = @"cluster_max_freq";
NSString *const kYogaSlotClusterLimitFreq = @"cluster_limit_freq";
NSString *const kYogaSlotCpuTemp = @"cpu_temp";
NSString *const kYogaSlotCpuSpeedLimit = @"cpu_speed_limit";
NSString *const kYogaSlotThermalState = @"thermal_state";
NSString *const kYogaSlotGpuName = @"gpu_name";
NSString *const kYogaSlotGpuFreq = @"gpu_freq";
NSString *const kYogaSlotGpuMaxFreq = @"gpu_max_freq";
NSString *const kYogaSlotGpuLimitFreq = @"gpu_limit_freq";
NSString *const kYogaSlotGpuIrq = @"gpu_irq";
NSString *const kYogaSlotGpuTemp = @"gpu_temp";
NSString *const kYogaSlotSkinTemp = @"skin_temp";
NSString *const kYogaSlotRefreshRate = @"refresh_rate";
NSString *const kYogaSlotBrightness = @"brightness";

enum { kMaxExpanded = 16 };

static os_log_t profileLog(void) {
    static os_log_t log;
    static dispatch_once_t once;
    dispatch_once(&once, ^{ log = os_log_create(NSBundle.mainBundle.bundleIdentifier.UTF8String ?: "", "profile"); });
    return log;
}

id YogaLocalized(id value) {
    if (![value isKindOfClass:[NSDictionary class]]) return value;
    NSDictionary *byLanguage = value;
    NSArray *languages = [byLanguage.allKeys filteredArrayUsingPredicate:
                          [NSPredicate predicateWithFormat:@"self isKindOfClass: %@", [NSString class]]];
    NSString *best = [NSBundle preferredLocalizationsFromArray:languages forPreferences:nil].firstObject;
    return byLanguage[best ?: @"en"] ?: byLanguage[@"en"];
}

static void warnUnknown(NSDictionary *dict, NSArray<NSString *> *known, NSString *where) {
    for (id key in dict) {
        if (![known containsObject:key]) {
            os_log(profileLog(), "ignoring unknown key %{public}@ in %{public}@", [key description], where);
        }
    }
}

static NSString *stringValue(id v) {
    return [v isKindOfClass:[NSString class]] && [v length] > 0 ? v : nil;
}

// A display parameter (an IODisplayParameters member) holds min, max and value: read as a percentage.
static BOOL numberFromRegistry(id v, double *out) {
    if (![v isKindOfClass:[NSDictionary class]]) return YogaRegDouble(v, out);
    double value = 0, max = 0, min = 0;
    if (!YogaRegDouble(v[@"value"], &value) || !YogaRegDouble(v[@"max"], &max)) return NO;
    YogaRegDouble(v[@"min"], &min);
    if (max <= min) return NO;
    *out = 100.0 * (value - min) / (max - min);
    return YES;
}

typedef NS_ENUM(uint8_t, YogaSourceKind) {
    YogaSourceLiteral,
    YogaSourceSysctl,
    YogaSourceSysctlMatch,
    YogaSourceIOKit,
};

@implementation YogaSource {
    YogaSourceKind _kind;
    double _scale;
    id _literal;
    NSString *_sysctlName;
    NSString *_match;
    int _mib[CTL_MAXNAME];
    size_t _mibLength;
    BOOL _sysctlIndexed;
    NSArray<NSString *> *_sysctlNames;
    YogaService *_service;
    NSArray<NSString *> *_template;
    NSArray<NSArray<NSString *> *> *_paths;
}

+ (instancetype)sourceFrom:(id)spec services:(NSMutableDictionary<NSString *, YogaService *> *)services
                     where:(NSString *)where {
    YogaSource *s = [[YogaSource alloc] init];
    s->_scale = 1.0;
    if ([spec isKindOfClass:[NSString class]] || [spec isKindOfClass:[NSNumber class]]) {
        s->_kind = YogaSourceLiteral;
        s->_literal = spec;
        return s;
    }
    if (![spec isKindOfClass:[NSDictionary class]]) return nil;
    warnUnknown(spec, @[@"sysctl", @"iokit", @"key", @"scale", @"match"], where);
    if ([spec[@"scale"] isKindOfClass:[NSNumber class]]) s->_scale = [spec[@"scale"] doubleValue];
    NSString *sysctlName = stringValue(spec[@"sysctl"]);
    NSString *className = stringValue(spec[@"iokit"]);
    NSString *key = stringValue(spec[@"key"]);
    if (sysctlName) {
        NSString *match = stringValue(spec[@"match"]);
        if (match) {
            s->_kind = YogaSourceSysctlMatch;
            s->_sysctlName = sysctlName;
            s->_match = match;
            return s;
        }
        s->_kind = YogaSourceSysctl;
        s->_sysctlName = sysctlName;
        s->_sysctlIndexed = [sysctlName containsString:@"{i}"];
        return s;
    }
    if (className && key) {
        s->_kind = YogaSourceIOKit;
        YogaService *service = services[className];
        if (!service) {
            service = [[YogaService alloc] initWithClass:className];
            services[className] = service;
        }
        s->_service = service;
        s->_template = [key componentsSeparatedByString:@"/"];
        return s;
    }
    os_log(profileLog(), "ignoring %{public}@: neither a sysctl nor an iokit class and key", where);
    return nil;
}

- (BOOL)resolve {
    switch (_kind) {
        case YogaSourceLiteral:
            return YES;
        case YogaSourceSysctl:
            if (_sysctlIndexed) {
                if (_sysctlNames) return _sysctlNames.count > 0;
                NSMutableArray *names = [NSMutableArray array];
                for (NSUInteger i = 0; i < kMaxExpanded; ++i) {
                    NSString *name = [_sysctlName stringByReplacingOccurrencesOfString:@"{i}"
                                                                           withString:[NSString stringWithFormat:@"%lu", (unsigned long)i]];
                    int mib[CTL_MAXNAME];
                    size_t length = CTL_MAXNAME;
                    if (sysctlnametomib(name.UTF8String, mib, &length) != 0) break;
                    [names addObject:name];
                }
                _sysctlNames = [names copy];
                return _sysctlNames.count > 0;
            }
            if (_mibLength == 0) {
                size_t length = CTL_MAXNAME;
                if (sysctlnametomib(_sysctlName.UTF8String, _mib, &length) != 0) return NO;
                _mibLength = length;
            }
            return YES;
        case YogaSourceSysctlMatch: {
            char name[128];
            if (snprintf(name, sizeof(name), "%s", _sysctlName.UTF8String) >= (int)sizeof(name)) return NO;
            char buf[256] = "";
            size_t size = sizeof(buf) - 1;
            return sysctlbyname(name, buf, &size, NULL, 0) == 0;
        }
        case YogaSourceIOKit:
            if (_paths) return YES;
            io_service_t svc = _service.service;
            if (!svc) return NO;
            BOOL indexed = NO;
            for (NSString *part in _template) indexed |= [part containsString:@"{i}"];
            NSMutableArray *paths = [NSMutableArray array];
            for (NSUInteger i = 0; i < (indexed ? kMaxExpanded : 1); ++i) {
                NSMutableArray *path = [NSMutableArray arrayWithCapacity:_template.count];
                NSString *index = [NSString stringWithFormat:@"%lu", (unsigned long)i];
                for (NSString *part in _template) {
                    [path addObject:[part stringByReplacingOccurrencesOfString:@"{i}" withString:index]];
                }
                if (indexed && !YogaRegProperty(svc, path[0])) break;
                [paths addObject:[path copy]];
            }
            _paths = [paths copy];
            return YES;
    }
    return NO;
}

- (NSUInteger)count {
    if (![self resolve]) return 0;
    if (_kind == YogaSourceIOKit) return _paths.count;
    if (_kind == YogaSourceSysctl && _sysctlIndexed) return _sysctlNames.count;
    return 1;
}

- (BOOL)read:(double *)value {
    return [self read:value at:0];
}

- (id)leafAt:(NSUInteger)index {
    NSArray<NSString *> *path = _paths[index];
    id leaf = YogaRegProperty(_service.service, path[0]);
    for (NSUInteger i = 1; leaf && i < path.count; ++i) {
        leaf = [leaf isKindOfClass:[NSDictionary class]] ? leaf[path[i]] : nil;
    }
    return leaf;
}

- (BOOL)read:(double *)value at:(NSUInteger)index {
    if (![self resolve]) return NO;
    double v = 0;
    switch (_kind) {
        case YogaSourceLiteral:
            if (index > 0 || ![_literal isKindOfClass:[NSNumber class]]) return NO;
            v = [_literal doubleValue];
            break;
        case YogaSourceSysctl: {
            int64_t buf = 0;
            size_t size = sizeof(buf);
            if (_sysctlIndexed) {
                if (index >= _sysctlNames.count) return NO;
                if (sysctlbyname(_sysctlNames[index].UTF8String, &buf, &size, NULL, 0) != 0) return NO;
            } else {
                if (index > 0) return NO;
                if (sysctl(_mib, (u_int)_mibLength, &buf, &size, NULL, 0) != 0) return NO;
            }
            if (size == sizeof(int32_t)) v = (double)*(int32_t *)&buf;
            else if (size == sizeof(int64_t)) v = (double)buf;
            else return NO;
            break;
        }
        case YogaSourceSysctlMatch: {
            if (index > 0) return NO;
            char buf[256] = "";
            size_t size = sizeof(buf) - 1;
            if (sysctlbyname(_sysctlName.UTF8String, buf, &size, NULL, 0) != 0) return NO;
            const char *p = strstr(buf, _match.UTF8String);
            if (!p) return NO;
            p += strlen(_match.UTF8String);
            char *end = NULL;
            double parsed = strtod(p, &end);
            if (end == p) return NO;
            v = parsed;
            break;
        }
        case YogaSourceIOKit: {
            if (index >= _paths.count || !numberFromRegistry([self leafAt:index], &v)) return NO;
            break;
        }
    }
    *value = v * _scale;
    return YES;
}

- (NSString *)string {
    if (_kind == YogaSourceLiteral) return stringValue(_literal);
    if (_kind != YogaSourceIOKit || ![self resolve] || _paths.count == 0) return nil;
    return YogaRegString([self leafAt:0]);
}

@end

@interface YogaControlSpec ()
@property (nonatomic, copy) NSString *identifier, *label, *symbol, *domain, *key;
@property (nonatomic) BOOL invert;
@property (nonatomic, copy, nullable) NSString *notify;
@end

@implementation YogaControlSpec
@end

@implementation YogaProfile {
    NSDictionary<NSString *, YogaSource *> *_sources;
}

// -ProfilePath alone when given, so a profile can be tried, or the generic path taken with /dev/null. An image stages
// its profile at the second path (tools/build-support/desktop.py).
static NSArray<NSString *> *profileCandidates(void) {
    NSString *argument = [[NSUserDefaults standardUserDefaults] stringForKey:@"ProfilePath"];
    if (argument) return @[argument.stringByExpandingTildeInPath];
    NSMutableArray *paths = [NSMutableArray array];
    for (NSString *base in @[NSHomeDirectory(), @"/"]) {
        [paths addObject:[base stringByAppendingPathComponent:@"Library/Application Support/YogaStatus/profile.json5"]];
    }
    return paths;
}

+ (instancetype)load {
    for (NSString *path in profileCandidates()) {
        NSData *data = [NSData dataWithContentsOfFile:path];
        if (!data) continue;
        NSError *error = nil;
        id root = [NSJSONSerialization JSONObjectWithData:data options:NSJSONReadingJSON5Allowed error:&error];
        if (![root isKindOfClass:[NSDictionary class]] || ![root[@"schema"] isEqual:@1]) {
            os_log_error(profileLog(), "ignoring %{public}@: not a schema 1 profile (%{public}@)", path,
                         error.localizedDescription ?: @"");
            continue;
        }
        return [[YogaProfile alloc] initWithDictionary:root path:path];
    }
    return [[YogaProfile alloc] initWithDictionary:@{} path:nil];
}

- (instancetype)initWithDictionary:(NSDictionary *)root path:(NSString *)path {
    self = [super init];
    if (!self) return nil;
    _path = [path copy];
    warnUnknown(root, @[@"schema", @"device", @"platform", @"hardware", @"controls",
                        @"default_prefs"], @"the profile");

    NSDictionary *device = [root[@"device"] isKindOfClass:[NSDictionary class]] ? root[@"device"] : @{};
    warnUnknown(device, @[@"symbol", @"name"], @"device");
    _deviceName = stringValue(YogaLocalized(device[@"name"]));
    _deviceSymbol = stringValue(device[@"symbol"]);

    NSDictionary *platform = [root[@"platform"] isKindOfClass:[NSDictionary class]] ? root[@"platform"] : @{};
    warnUnknown(platform, @[@"github", @"directory", @"upgrade", @"manages_app"], @"platform");
    NSArray<NSString *> *repository = [stringValue(platform[@"github"]) componentsSeparatedByString:@"/"];
    if (repository.count == 2) {
        _platformGithub = platform[@"github"];
        _platformAuthor = repository[0];
        _platformName = repository[1];
        _platformURL = [NSURL URLWithString:[@"https://github.com/" stringByAppendingString:_platformGithub]];
        NSString *upgrade = stringValue(YogaLocalized(platform[@"upgrade"]));
        if (upgrade) _upgradeURL = [NSURL URLWithString:[NSString stringWithFormat:@"%@/blob/main/%@", _platformURL, upgrade]];
    }
    NSString *directory = stringValue(platform[@"directory"]);
    if (directory) {
        [self readVersion:[directory stringByAppendingPathComponent:@"VERSION"]];
        _noticesURL = [NSURL fileURLWithPath:[directory stringByAppendingPathComponent:@"NOTICE"]];
    }
    _managesApp = [platform[@"manages_app"] isEqual:@YES];

    NSMutableDictionary<NSString *, YogaService *> *services = [NSMutableDictionary dictionary];
    NSDictionary *hardware = [root[@"hardware"] isKindOfClass:[NSDictionary class]] ? root[@"hardware"] : @{};
    NSArray *slots = @[kYogaSlotClusterFreq, kYogaSlotClusterMaxFreq, kYogaSlotClusterLimitFreq, kYogaSlotCpuTemp,
                       kYogaSlotCpuSpeedLimit, kYogaSlotThermalState, kYogaSlotGpuName, kYogaSlotGpuFreq, kYogaSlotGpuMaxFreq,
                       kYogaSlotGpuLimitFreq, kYogaSlotGpuIrq, kYogaSlotGpuTemp, kYogaSlotSkinTemp,
                       kYogaSlotRefreshRate, kYogaSlotBrightness];
    warnUnknown(hardware, [slots arrayByAddingObjectsFromArray:@[@"cluster_names", @"network_classes",
                                                                  @"fast_charge"]], @"hardware");
    NSMutableDictionary *sources = [NSMutableDictionary dictionary];
    for (NSString *slot in slots) {
        if (!hardware[slot]) continue;
        YogaSource *source = [YogaSource sourceFrom:hardware[slot] services:services where:slot];
        if (source) sources[slot] = source;
    }
    _sources = [sources copy];

    id names = YogaLocalized(hardware[@"cluster_names"]);
    _clusterNames = [names isKindOfClass:[NSArray class]] ? [names copy] : @[];
    NSDictionary *kinds = @{ @"wifi": @(YogaNetLinkWiFi), @"ethernet": @(YogaNetLinkEthernet),
                             @"usb": @(YogaNetLinkUSB), @"cellular": @(YogaNetLinkCellular) };
    NSMutableDictionary *classes = [NSMutableDictionary dictionary];
    NSDictionary *networkClasses = hardware[@"network_classes"];
    for (id cls in [networkClasses isKindOfClass:[NSDictionary class]] ? networkClasses : @{}) {
        NSNumber *kind = kinds[networkClasses[cls]];
        if ([cls isKindOfClass:[NSString class]] && kind) {
            classes[cls] = kind;
        } else {
            os_log(profileLog(), "ignoring network class %{public}@: not wifi, ethernet, usb or cellular", [cls description]);
        }
    }
    _networkClasses = [classes copy];
    _fastChargeMarker = stringValue(hardware[@"fast_charge"]);

    NSMutableArray *controls = [NSMutableArray array];
    for (NSDictionary *c in [root[@"controls"] isKindOfClass:[NSArray class]] ? root[@"controls"] : @[]) {
        if (![c isKindOfClass:[NSDictionary class]]) continue;
        warnUnknown(c, @[@"id", @"kind", @"label", @"symbol", @"domain", @"key", @"invert", @"notify"], @"a control");
        YogaControlSpec *spec = [[YogaControlSpec alloc] init];
        NSString *identifier = stringValue(c[@"id"]);
        NSString *label = stringValue(YogaLocalized(c[@"label"]));
        NSString *domain = stringValue(c[@"domain"]);
        NSString *key = stringValue(c[@"key"]);
        if (![c[@"kind"] isEqual:@"preference-toggle"] || !identifier || !label || !domain || !key) {
            os_log(profileLog(), "ignoring control %{public}@: not a complete preference-toggle", identifier ?: @"?");
            continue;
        }
        spec.identifier = identifier;
        spec.label = label;
        spec.symbol = stringValue(c[@"symbol"]) ?: @"switch.2";
        spec.domain = domain;
        spec.key = key;
        spec.invert = [c[@"invert"] isEqual:@YES];
        spec.notify = stringValue(c[@"notify"]);
        [controls addObject:spec];
    }
    _controls = [controls copy];

    _defaultPrefs = [root[@"default_prefs"] isKindOfClass:[NSDictionary class]] ? [root[@"default_prefs"] copy] : @{};
    return self;
}

- (void)readVersion:(NSString *)path {
    NSString *text = [NSString stringWithContentsOfFile:path encoding:NSUTF8StringEncoding error:nil];
    for (NSString *raw in [text componentsSeparatedByCharactersInSet:[NSCharacterSet newlineCharacterSet]]) {
        NSString *line = [raw stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceCharacterSet]];
        if (line.length == 0) continue;
        if (!_platformVersion) _platformVersion = line;
        else if ([line hasPrefix:@"commit="]) _platformCommit = [line substringFromIndex:7];
    }
}

- (YogaSource *)source:(NSString *)slot {
    return _sources[slot];
}

@end
