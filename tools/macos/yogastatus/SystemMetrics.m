// SPDX-License-Identifier: BSD-2-Clause-Patent
// System metrics collector for YogaStatus (ported from OPP ErhaiStatus, BSD-2-Clause-Patent).
// The menu bar reads Mach host counters, 64-bit NET_RT_IFLIST2 byte counters and AppleSmartBattery; the panel's
// details are read only while it shows them.
#import "SystemMetrics.h"
#import "StatusFormat.h"
#include <CoreGraphics/CoreGraphics.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <SystemConfiguration/SystemConfiguration.h>
#include <arpa/inet.h>
#include <errno.h>
#include <ifaddrs.h>
#include <math.h>
#include <mach/mach.h>
#include <mach/mach_host.h>
#include <net/if.h>
#include <net/if_dl.h>
#include <net/route.h>
#include <netinet/in.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/sysctl.h>
#include <sys/time.h>
#include <time.h>

enum { kYogaMaxTrackedIfs = 24 };

typedef struct {
    uint16_t index;
    char name[16];
    uint64_t ibytes;
    uint64_t obytes;
} YogaIfCounter;

typedef struct {
    uint16_t index;
    char name[16];
    YogaNetLinkKind kind;
} YogaIfKind;

static BOOL readSysctlU64(const char *name, uint64_t *out) {
    size_t sz = sizeof(*out);
    return sysctlbyname(name, out, &sz, NULL, 0) == 0 && sz == sizeof(*out);
}

static BOOL readSysctlInt(const char *name, int *out) {
    size_t sz = sizeof(*out);
    return sysctlbyname(name, out, &sz, NULL, 0) == 0 && sz == sizeof(*out);
}

static NSString *readSysctlString(const char *name) {
    char buf[64] = "";
    size_t sz = sizeof(buf) - 1;
    if (sysctlbyname(name, buf, &sz, NULL, 0) != 0 || buf[0] == '\0') return nil;
    return [NSString stringWithUTF8String:buf];
}

static NSString *readMachineName(void) {
    io_registry_entry_t product = IORegistryEntryFromPath(kIOMainPortDefault, "IODeviceTree:/product");
    NSString *name = YogaRegString(YogaRegProperty(product, @"product-name"));
    if (product) IOObjectRelease(product);
    return name ?: readSysctlString("hw.model") ?: @"Mac";
}

static NSString *readAcceleratorModel(void) {
    io_service_t accel = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("IOAccelerator"));
    NSString *model = YogaRegString(YogaRegProperty(accel, @"model"));
    if (accel) IOObjectRelease(accel);
    return model;
}

static BOOL regInt(io_service_t svc, NSString *key, int64_t *out) {
    return YogaRegInt(YogaRegProperty(svc, key), out);
}

static BOOL regBool(io_service_t svc, NSString *key, BOOL *out) {
    int64_t v = 0;
    if (!regInt(svc, key, &v)) return NO;
    *out = v != 0;
    return YES;
}

// A maximum or limit of 0 or less means none is set.
static BOOL readLimit(YogaSource *source, double *value, NSUInteger index) {
    return [source read:value at:index] && *value > 0.0;
}

// TSENS reports -100 C when no channel is valid; reject impossible readings.
static BOOL readTemperature(YogaSource *source, double *celsius) {
    double value = 0;
    if (!source || ![source read:&value] || !isfinite(value) || value < -40.0 || value > 150.0) return NO;
    *celsius = value;
    return YES;
}

@implementation YogaMetricsCollector {
    YogaProfile *_profile;
    host_t _host;
    vm_size_t _pageSize;
    uint64_t _totalMemBytes;

    BOOL _havePrevCpu;
    uint64_t _prevUser;
    uint64_t _prevNice;
    uint64_t _prevSys;
    uint64_t _prevIdle;
    YogaCpuSample _lastCpuSample;

    uint8_t *_netBuf;
    size_t _netBufCap;
    BOOL _haveNetSample;
    uint64_t _prevNetNs;
    uint64_t _cumulativeRx;
    uint64_t _cumulativeTx;
    unsigned _prevIfCount;
    YogaIfCounter _prevIfs[kYogaMaxTrackedIfs];
    YogaNetSample _lastNetSample;
    unsigned _ifKindCount;
    YogaIfKind _ifKinds[kYogaMaxTrackedIfs];

    unsigned _perfLevelCount;
    unsigned _perfLevelCores[kYogaMaxClusters];
    time_t _bootTime;
    BOOL _displayRead;
    BOOL _displayValid;
    uint32_t _displayWidthPx;
    uint32_t _displayHeightPx;
    double _displayRefreshHz;
    int64_t _designCapacity;

    YogaSource *_clusterFreq;
    YogaSource *_clusterMaxFreq;
    YogaSource *_clusterLimitFreq;
    YogaSource *_cpuTemp;
    YogaSource *_thermalState;
    YogaSource *_speedLimit;
    YogaSource *_gpuFreq;
    YogaSource *_gpuMaxFreq;
    YogaSource *_gpuLimitFreq;
    YogaSource *_gpuIrq;
    YogaSource *_gpuTemp;
    YogaSource *_skinTemp;
    YogaSource *_refreshRate;
    YogaSource *_brightness;

    YogaService *_battery;
}

- (instancetype)initWithProfile:(YogaProfile *)profile {
    self = [super init];
    if (!self) return nil;
    _profile = profile;
    _host = mach_host_self();
    _pageSize = 4096;
    (void)host_page_size(_host, &_pageSize);
    (void)readSysctlU64("hw.memsize", &_totalMemBytes);

    NSMutableArray *names = [NSMutableArray array];
    int levels = 0;
    if (readSysctlInt("hw.nperflevels", &levels) && levels > 0) {
        if (levels > kYogaMaxClusters) levels = kYogaMaxClusters;
        for (int i = 0; i < levels; ++i) {
            char key[64];
            snprintf(key, sizeof(key), "hw.perflevel%d.physicalcpu", i);
            int cores = 0;
            if (!readSysctlInt(key, &cores) || cores <= 0) break;
            snprintf(key, sizeof(key), "hw.perflevel%d.name", i);
            [names addObject:readSysctlString(key) ?: @""];
            _perfLevelCores[_perfLevelCount++] = (unsigned)cores;
        }
    }
    _clusterNames = profile.clusterNames.count > 0 ? profile.clusterNames : [names copy];
    _machineName = readMachineName();
    _gpuName = [[profile source:kYogaSlotGpuName] string] ?: readAcceleratorModel();

    _clusterFreq = [profile source:kYogaSlotClusterFreq];
    _clusterMaxFreq = [profile source:kYogaSlotClusterMaxFreq];
    _clusterLimitFreq = [profile source:kYogaSlotClusterLimitFreq];
    _cpuTemp = [profile source:kYogaSlotCpuTemp];
    _thermalState = [profile source:kYogaSlotThermalState];
    _speedLimit = [profile source:kYogaSlotCpuSpeedLimit];
    _gpuFreq = [profile source:kYogaSlotGpuFreq];
    _gpuMaxFreq = [profile source:kYogaSlotGpuMaxFreq];
    _gpuLimitFreq = [profile source:kYogaSlotGpuLimitFreq];
    _gpuIrq = [profile source:kYogaSlotGpuIrq];
    _gpuTemp = [profile source:kYogaSlotGpuTemp];
    _skinTemp = [profile source:kYogaSlotSkinTemp];
    _refreshRate = [profile source:kYogaSlotRefreshRate];
    _brightness = [profile source:kYogaSlotBrightness];
    _battery = [[YogaService alloc] initWithClass:@"AppleSmartBattery"];
    _kernelRelease = readSysctlString("kern.osrelease");
    struct timeval bt = {0};
    size_t btSize = sizeof(bt);
    if (sysctlbyname("kern.boottime", &bt, &btSize, NULL, 0) == 0) _bootTime = bt.tv_sec;
    return self;
}

- (void)dealloc {
    if (_host) mach_port_deallocate(mach_task_self(), _host);
    free(_netBuf);
}

// The profile's controller classes first, then the System Configuration type; an Ethernet below a USB host is USB.
- (YogaNetLinkKind)classifyInterface:(const char *)name {
    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOBSDNameMatching(kIOMainPortDefault, 0, name));
    __block YogaNetLinkKind kind = YogaNetLinkNone;
    if (svc) {
        [_profile.networkClasses enumerateKeysAndObjectsUsingBlock:^(NSString *cls, NSNumber *k, BOOL *stop) {
            if (YogaRegConformsUpward(svc, cls.UTF8String)) {
                kind = (YogaNetLinkKind)k.integerValue;
                *stop = YES;
            }
        }];
    }
    if (kind == YogaNetLinkNone) {
        NSString *bsd = [NSString stringWithUTF8String:name];
        NSArray *all = CFBridgingRelease(SCNetworkInterfaceCopyAll());
        for (id obj in all) {
            SCNetworkInterfaceRef iface = (__bridge SCNetworkInterfaceRef)obj;
            if (![bsd isEqualToString:(__bridge NSString *)SCNetworkInterfaceGetBSDName(iface)]) continue;
            CFStringRef type = SCNetworkInterfaceGetInterfaceType(iface);
            if (CFEqual(type, kSCNetworkInterfaceTypeIEEE80211)) kind = YogaNetLinkWiFi;
            else if (CFEqual(type, kSCNetworkInterfaceTypeWWAN)) kind = YogaNetLinkCellular;
            break;
        }
    }
    if (kind == YogaNetLinkNone) {
        kind = svc && YogaRegConformsUpward(svc, "IOUSBHostDevice") ? YogaNetLinkUSB : YogaNetLinkEthernet;
    }
    if (svc) IOObjectRelease(svc);
    return kind;
}

- (YogaNetLinkKind)kindOfInterface:(const char *)name index:(uint16_t)index {
    for (unsigned i = 0; i < _ifKindCount; ++i) {
        if (_ifKinds[i].index == index && strcmp(_ifKinds[i].name, name) == 0) return _ifKinds[i].kind;
    }
    YogaNetLinkKind kind = [self classifyInterface:name];
    YogaIfKind *slot = &_ifKinds[_ifKindCount < kYogaMaxTrackedIfs ? _ifKindCount++ : kYogaMaxTrackedIfs - 1];
    slot->index = index;
    snprintf(slot->name, sizeof(slot->name), "%s", name);
    slot->kind = kind;
    return kind;
}

- (YogaCpuSample)sampleCpu {
    YogaCpuSample out = {0};
    natural_t cpuCount = 0;
    processor_info_array_t cpuInfo = NULL;
    mach_msg_type_number_t numCpuInfo = 0;
    kern_return_t kr = host_processor_info(_host, PROCESSOR_CPU_LOAD_INFO, &cpuCount, &cpuInfo, &numCpuInfo);
    if (kr != KERN_SUCCESS || !cpuInfo || cpuCount == 0) return out;

    uint64_t user = 0, nice = 0, sys = 0, idle = 0;
    for (natural_t i = 0; i < cpuCount; ++i) {
        const integer_t *ticks = &cpuInfo[(size_t)i * CPU_STATE_MAX];
        user += (uint32_t)ticks[CPU_STATE_USER];
        nice += (uint32_t)ticks[CPU_STATE_NICE];
        sys  += (uint32_t)ticks[CPU_STATE_SYSTEM];
        idle += (uint32_t)ticks[CPU_STATE_IDLE];
    }
    vm_deallocate(mach_task_self(), (vm_address_t)cpuInfo, (vm_size_t)numCpuInfo * sizeof(integer_t));

    if (_havePrevCpu) {
        uint64_t dUser = (user - _prevUser) + (nice - _prevNice);
        uint64_t dSys  = sys - _prevSys;
        uint64_t dIdle = idle - _prevIdle;
        uint64_t dTot  = dUser + dSys + dIdle;
        if (dTot == 0) {
            return _lastCpuSample;
        }
        out.userPercent   = 100.0 * (double)dUser / (double)dTot;
        out.systemPercent = 100.0 * (double)dSys / (double)dTot;
        out.totalPercent  = 100.0 * (double)(dUser + dSys) / (double)dTot;
        out.valid = YES;
        _lastCpuSample = out;
    }
    _prevUser = user;
    _prevNice = nice;
    _prevSys  = sys;
    _prevIdle = idle;
    _havePrevCpu = YES;
    return out;
}

- (YogaMemSample)sampleMemory {
    YogaMemSample out = {0};
    out.totalBytes = _totalMemBytes;
    vm_statistics64_data_t vm = {0};
    mach_msg_type_number_t count = HOST_VM_INFO64_COUNT;
    kern_return_t kr = host_statistics64(_host, HOST_VM_INFO64, (host_info64_t)&vm, &count);
    if (kr != KERN_SUCCESS) return out;

    uint64_t appPages = vm.internal_page_count > vm.purgeable_count
        ? (vm.internal_page_count - vm.purgeable_count) : 0;
    uint64_t wiredPages = vm.wire_count;
    uint64_t compPages = vm.compressor_page_count;

    out.appBytes = appPages * (uint64_t)_pageSize;
    out.wiredBytes = wiredPages * (uint64_t)_pageSize;
    out.compressedBytes = compPages * (uint64_t)_pageSize;
    out.usedBytes = (appPages + wiredPages + compPages) * (uint64_t)_pageSize;
    if (out.totalBytes > 0) {
        double pct = 100.0 * (double)out.usedBytes / (double)out.totalBytes;
        out.usedPercent = yoga_clamp_percent(pct);
    }
    out.valid = YES;
    return out;
}

- (YogaNetSample)sampleNetwork {
    uint64_t nowNs = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
    if (_haveNetSample && nowNs >= _prevNetNs && (nowNs - _prevNetNs) < 50000000ULL) {
        return _lastNetSample;
    }

    YogaNetSample out = {0};

    int mib[6] = { CTL_NET, PF_ROUTE, 0, 0, NET_RT_IFLIST2, 0 };
    size_t len = 0;
    BOOL sysctlOk = NO;
    for (unsigned attempt = 0; attempt < 3; ++attempt) {
        size_t needed = 0;
        if (sysctl(mib, 6, NULL, &needed, NULL, 0) != 0 || needed == 0) {
            return _haveNetSample ? _lastNetSample : out;
        }
        size_t targetCap = needed + (needed >> 2) + 2048;
        if (attempt > 0 && _netBufCap * 2 > targetCap) {
            targetCap = _netBufCap * 2;
        }
        if (targetCap > _netBufCap) {
            uint8_t *nb = (uint8_t *)realloc(_netBuf, targetCap);
            if (!nb) return _haveNetSample ? _lastNetSample : out;
            _netBuf = nb;
            _netBufCap = targetCap;
        }
        len = _netBufCap;
        if (sysctl(mib, 6, _netBuf, &len, NULL, 0) == 0 && len > 0) {
            sysctlOk = YES;
            break;
        }
        if (errno != ENOMEM) {
            return _haveNetSample ? _lastNetSample : out;
        }
    }
    if (!sysctlOk) {
        return _haveNetSample ? _lastNetSample : out;
    }

    YogaIfCounter curIfs[kYogaMaxTrackedIfs];
    unsigned curIfCount = 0;
    uint64_t tickDeltaRx = 0;
    uint64_t tickDeltaTx = 0;
    uint64_t totalRxPkts = 0;
    uint64_t totalTxPkts = 0;
    uint64_t totalErrs = 0;

    int bestRank = 0;
    uint64_t bestTraffic = 0;
    YogaNetLinkKind bestKind = YogaNetLinkNone;
    char bestName[16] = {0};

    size_t off = 0;
    const size_t minDlOffset = sizeof(struct if_msghdr2) + offsetof(struct sockaddr_dl, sdl_data);
    YogaRtMsgView view;
    while (yoga_rtmsg_next(_netBuf, len, &off, &view)) {
        if (view.type == RTM_IFINFO2 && view.msglen >= minDlOffset) {
            struct if_msghdr2 ifm2;
            memcpy(&ifm2, view.payload, sizeof(ifm2));
            const int reqFlags = IFF_UP | IFF_RUNNING;
            if ((ifm2.ifm_flags & reqFlags) == reqFlags && !(ifm2.ifm_flags & IFF_LOOPBACK)) {
                char ifname[16];
                if (yoga_extract_rt_ifname(view.payload, view.msglen,
                                            sizeof(struct if_msghdr2),
                                            offsetof(struct sockaddr_dl, sdl_family),
                                            offsetof(struct sockaddr_dl, sdl_nlen),
                                            offsetof(struct sockaddr_dl, sdl_data),
                                            AF_LINK, ifname, sizeof(ifname)) &&
                    yoga_is_counted_net_interface(ifname)) {
                    uint64_t ib = ifm2.ifm_data.ifi_ibytes;
                    uint64_t ob = ifm2.ifm_data.ifi_obytes;
                    totalRxPkts += ifm2.ifm_data.ifi_ipackets;
                    totalTxPkts += ifm2.ifm_data.ifi_opackets;
                    totalErrs += ifm2.ifm_data.ifi_ierrors + ifm2.ifm_data.ifi_oerrors;
                    uint64_t ifDelta = 0;

                    if (_haveNetSample) {
                        for (unsigned p = 0; p < _prevIfCount; ++p) {
                            if (_prevIfs[p].index == ifm2.ifm_index &&
                                strcmp(_prevIfs[p].name, ifname) == 0) {
                                uint64_t dRx = ib >= _prevIfs[p].ibytes ? (ib - _prevIfs[p].ibytes) : 0;
                                uint64_t dTx = ob >= _prevIfs[p].obytes ? (ob - _prevIfs[p].obytes) : 0;
                                tickDeltaRx += dRx;
                                tickDeltaTx += dTx;
                                ifDelta = dRx + dTx;
                                break;
                            }
                        }
                    }

                    if (curIfCount < kYogaMaxTrackedIfs) {
                        YogaIfCounter *slot = &curIfs[curIfCount++];
                        slot->index = ifm2.ifm_index;
                        memcpy(slot->name, ifname, sizeof(slot->name));
                        slot->ibytes = ib;
                        slot->obytes = ob;
                    }

                    YogaNetLinkKind kind = [self kindOfInterface:ifname index:ifm2.ifm_index];
                    // Prefer an interface carrying live packets or real received frames over an empty stub en0.
                    int rank = (ifDelta > 0) ? 4 : ((ib > 0) ? (kind == YogaNetLinkWiFi ? 3 : 2) : 1);
                    if (rank > bestRank || (rank == bestRank && ifDelta > bestTraffic)) {
                        bestRank = rank;
                        bestTraffic = ifDelta;
                        bestKind = kind;
                        memcpy(bestName, ifname, sizeof(bestName));
                    }
                }
            }
        }
    }

    uint64_t prevCumRx = _cumulativeRx;
    uint64_t prevCumTx = _cumulativeTx;
    _cumulativeRx += tickDeltaRx;
    _cumulativeTx += tickDeltaTx;

    double dtSec = (_haveNetSample && nowNs > _prevNetNs) ? (double)(nowNs - _prevNetNs) / 1e9 : 0.0;
    out.valid = YES;
    out.activeLink = curIfCount > 0;
    out.primaryKind = out.activeLink ? bestKind : YogaNetLinkNone;
    memcpy(out.primaryInterface, bestName, sizeof(out.primaryInterface));
    if (_haveNetSample && dtSec <= 15.0) {
        out.rxBytesPerSec = yoga_compute_net_rate(prevCumRx, _cumulativeRx, dtSec);
        out.txBytesPerSec = yoga_compute_net_rate(prevCumTx, _cumulativeTx, dtSec);
    } else {
        out.rxBytesPerSec = 0;
        out.txBytesPerSec = 0;
    }
    out.sessionRxBytes = _cumulativeRx;
    out.sessionTxBytes = _cumulativeTx;
    out.totalRxPackets = totalRxPkts;
    out.totalTxPackets = totalTxPkts;
    out.totalErrors = totalErrs;

    _prevIfCount = curIfCount;
    if (curIfCount > 0) {
        memcpy(_prevIfs, curIfs, (size_t)curIfCount * sizeof(YogaIfCounter));
    }
    _prevNetNs = nowNs;
    _haveNetSample = YES;
    _lastNetSample = out;
    return out;
}

- (void)sampleAddressInto:(YogaPanelDetails *)out primaryInterface:(const char *)primaryIf {
    struct ifaddrs *ifap = NULL;
    if (getifaddrs(&ifap) != 0 || !ifap) return;
    int bestRank = 0;
    for (struct ifaddrs *ifa = ifap; ifa != NULL; ifa = ifa->ifa_next) {
        if (!ifa->ifa_name || !ifa->ifa_addr || ifa->ifa_addr->sa_family != AF_INET) continue;
        if ((ifa->ifa_flags & (IFF_UP | IFF_RUNNING)) != (IFF_UP | IFF_RUNNING) || (ifa->ifa_flags & IFF_LOOPBACK)) continue;
        if (!yoga_is_counted_net_interface(ifa->ifa_name)) continue;
        char ip[INET_ADDRSTRLEN] = {0};
        if (!inet_ntop(AF_INET, &((const struct sockaddr_in *)ifa->ifa_addr)->sin_addr, ip, sizeof(ip))) continue;
        BOOL routable = strncmp(ip, "169.254.", 8) != 0;
        BOOL primary = primaryIf && strcmp(ifa->ifa_name, primaryIf) == 0;
        int rank = (primary ? 2 : 0) + (routable ? 1 : 0) + 1;
        if (rank <= bestRank) continue;
        bestRank = rank;
        snprintf(out->addressInterface, sizeof(out->addressInterface), "%s", ifa->ifa_name);
        snprintf(out->address, sizeof(out->address), "%s", ip);
    }
    freeifaddrs(ifap);
}

- (void)sampleClustersInto:(YogaPanelDetails *)out {
    if (!(out->available & YogaAvailableClusterFreq)) {
        out->clusterCount = _perfLevelCount;
        for (unsigned i = 0; i < _perfLevelCount; ++i) out->clusters[i].cores = _perfLevelCores[i];
        return;
    }
    NSUInteger n = MIN([_clusterFreq count], (NSUInteger)kYogaMaxClusters);
    double order[kYogaMaxClusters];
    for (NSUInteger d = 0; d < n; ++d) {
        YogaClusterInfo *c = &out->clusters[d];
        double max = 0;
        c->freqValid = [_clusterFreq read:&c->mhz at:d];
        BOOL hasMax = readLimit(_clusterMaxFreq, &max, d);
        if (!readLimit(_clusterLimitFreq, &c->limitMhz, d)) c->limitMhz = hasMax ? max : 0.0;
        order[d] = hasMax ? max : c->mhz;
    }
    // Fastest first, the order of hw.perflevelN and of the profile's names.
    for (NSUInteger i = 0; i < n; ++i) {
        for (NSUInteger j = i + 1; j < n; ++j) {
            if (order[j] > order[i]) {
                double o = order[i]; order[i] = order[j]; order[j] = o;
                YogaClusterInfo t = out->clusters[i]; out->clusters[i] = out->clusters[j]; out->clusters[j] = t;
            }
        }
    }
    out->clusterCount = (unsigned)n;
    for (unsigned i = 0; i < n; ++i) out->clusters[i].cores = _perfLevelCount == n ? _perfLevelCores[i] : 0;
}

- (void)displayChanged {
    _displayRead = NO;
}

- (void)readDisplay {
    _displayRead = YES;
    _displayValid = NO;
    CGDisplayModeRef mode = CGDisplayCopyDisplayMode(CGMainDisplayID());
    if (!mode) return;
    _displayWidthPx = (uint32_t)CGDisplayModeGetPixelWidth(mode);
    _displayHeightPx = (uint32_t)CGDisplayModeGetPixelHeight(mode);
    _displayRefreshHz = CGDisplayModeGetRefreshRate(mode);
    _displayValid = _displayWidthPx > 0 && _displayHeightPx > 0;
    CGDisplayModeRelease(mode);
}

- (YogaPanelDetails)sampleDetails:(YogaDetail)what primaryInterface:(const char *)primaryIf {
    YogaPanelDetails out = {0};
    if ([_clusterFreq count]) out.available |= YogaAvailableClusterFreq;
    if ([_cpuTemp count]) out.available |= YogaAvailableCpuTemp;
    if ([_thermalState count]) out.available |= YogaAvailableThermalState;
    if ([_speedLimit count]) out.available |= YogaAvailableSpeedLimit;
    if ([_gpuMaxFreq count] || [_gpuFreq count]) out.available |= YogaAvailableGpuFreq;

    if (what & YogaDetailClusters) [self sampleClustersInto:&out];
    if (what & YogaDetailCpuTemp) out.cpuTempValid = readTemperature(_cpuTemp, &out.cpuTempC);
    if (what & YogaDetailThermalState) {
        double v = 0;
        if ([_thermalState read:&v] && isfinite(v) && v >= 0.0 && v <= 3.0) {
            out.thermalStateValid = YES;
            out.thermalState = (int)llround(v);
        }
    }
    if (what & YogaDetailSpeedLimit) out.speedLimitValid = readLimit(_speedLimit, &out.speedLimitPct, 0);

    if (what & YogaDetailLoad) {
        out.loadValid = getloadavg(out.load, 3) >= 3;
    }

    if (what & YogaDetailMemory) {
        struct xsw_usage xsw = {0};
        size_t xswSize = sizeof(xsw);
        if (sysctlbyname("vm.swapusage", &xsw, &xswSize, NULL, 0) == 0 && xswSize >= sizeof(xsw)) {
            out.swapValid = YES;
            out.swapUsedBytes = xsw.xsu_used;
        }
        int pressure = 0;
        if (readSysctlInt("kern.memorystatus_vm_pressure_level", &pressure)) {
            out.pressureValid = YES;
            out.pressureLevel = pressure;
        }
    }

    if (what & YogaDetailAddresses) [self sampleAddressInto:&out primaryInterface:primaryIf];

    if (what & YogaDetailHardware) {
        out.gpuFreqValid = readLimit(_gpuMaxFreq, &out.gpuMaxMhz, 0);
        out.gpuCurValid = [_gpuFreq read:&out.gpuCurMhz];
        if (!readLimit(_gpuLimitFreq, &out.gpuLimitMhz, 0)) out.gpuLimitMhz = 0.0;
        double irq = 0;
        out.gpuIrqActive = [_gpuIrq read:&irq] && irq != 0;
        out.gpuTempValid = readTemperature(_gpuTemp, &out.gpuTempC);
        out.skinTempValid = readTemperature(_skinTemp, &out.skinTempC);

        if (!_displayRead) [self readDisplay];
        out.displayValid = _displayValid;
        out.displayWidthPx = _displayWidthPx;
        out.displayHeightPx = _displayHeightPx;
        out.displayRefreshHz = _displayRefreshHz;
        double hz = 0;
        if ([_refreshRate read:&hz] && hz > 0) out.displayRefreshHz = hz;
        out.brightnessValid = [_brightness read:&out.brightnessPct];

        struct statfs fs;
        if (statfs("/System/Volumes/Data", &fs) == 0 || statfs("/", &fs) == 0) {
            uint64_t total = (uint64_t)fs.f_blocks * fs.f_bsize;
            uint64_t avail = (uint64_t)fs.f_bavail * fs.f_bsize;
            out.storageValid = total > 0;
            out.storageTotalBytes = total;
            out.storageUsedBytes = total > avail ? total - avail : 0;
        }
        time_t now = time(NULL);
        if (_bootTime > 0 && now > _bootTime) out.uptimeSeconds = (uint64_t)(now - _bootTime);
    }
    return out;
}

- (YogaPowerSample)readPowerFull:(BOOL)full {
    YogaPowerSample out = {0};
    io_service_t batt = _battery.service;
    if (!batt) return out;

    BOOL rawExt = NO, ext = NO;
    BOOL hasRawExt = regBool(batt, @"AppleRawExternalConnected", &rawExt);
    BOOL hasExt = regBool(batt, @kIOPMPSExternalConnectedKey, &ext);
    out.online = hasRawExt ? rawExt : ext;
    regBool(batt, @kIOPMPSIsChargingKey, &out.charging);
    regBool(batt, @"FullyCharged", &out.fullyCharged);
    BOOL installed = YES;
    out.batteryInstalled = regBool(batt, @kIOPMPSBatteryInstalledKey, &installed) ? installed : YES;

    NSDictionary *tel = YogaRegProperty(batt, @"PowerTelemetryData");
    int64_t vin = 0, iin = 0, pin = 0, pbatt = 0, load = 0;
    BOOL telemetry = NO, hasPin = NO, hasBatt = NO, hasLoad = NO;
    if ([tel isKindOfClass:[NSDictionary class]]) {
        if (YogaRegInt(tel[@"SystemVoltageIn"], &vin) && vin > 0) out.inputMv = (uint32_t)vin;
        if (YogaRegInt(tel[@"SystemCurrentIn"], &iin) && iin > 0) out.inputMa = (uint32_t)iin;
        hasPin = YogaRegInt(tel[@"SystemPowerIn"], &pin);
        hasBatt = YogaRegInt(tel[@"BatteryPower"], &pbatt);
        hasLoad = YogaRegInt(tel[@"SystemLoad"], &load);
        telemetry = hasPin || hasBatt || hasLoad;
    }
    out.valid = hasRawExt || hasExt || telemetry;

    // Cell voltage and current are what the menu bar's power item measures, so read them every tick.
    int64_t volt = 0, amp = 0;
    if (regInt(batt, @kIOPMPSVoltageKey, &volt) && volt > 0) out.voltageMv = (int)volt;
    if (regInt(batt, @"InstantAmperage", &amp) || regInt(batt, @kIOPMPSAmperageKey, &amp)) out.amperageMa = (int)amp;

    int64_t adapterWatts = 0;
    if (full) {
        int64_t cur = 0, max = 100, temp = 0, ttf = 0, tte = 0, fullCap = 0, cycles = 0;
        if (out.batteryInstalled && regInt(batt, @kIOPMPSCurrentCapacityKey, &cur)) {
            out.percent = (int)(regInt(batt, @kIOPMPSMaxCapacityKey, &max) && max > 0 && max != 100
                                ? (cur * 100 + max / 2) / max : cur);
            out.percent = MAX(0, MIN(100, out.percent));
            out.valid = YES;
        }
        if (regInt(batt, @"Temperature", &temp)) {
            out.temperatureC = yoga_battery_temp_c(temp);
            out.temperatureValid = out.temperatureC > -40.0 && out.temperatureC < 120.0;
        }
        // 65535 is the gauge's "not known".
        if (regInt(batt, @"AvgTimeToFull", &ttf) && ttf > 0 && ttf < 65535) out.timeToFullMin = (unsigned)ttf;
        if (regInt(batt, @"AvgTimeToEmpty", &tte) && tte > 0 && tte < 65535) out.timeToEmptyMin = (unsigned)tte;
        // Health: the full charge capacity over the design capacity, in mAh. Apple silicon publishes MaxCapacity as
        // a percentage, so the mAh is NominalChargeCapacity or AppleRawMaxCapacity there.
        if (out.batteryInstalled && !_designCapacity) regInt(batt, @kIOPMPSDesignCapacityKey, &_designCapacity);
        if (_designCapacity > 0 &&
            (regInt(batt, @"NominalChargeCapacity", &fullCap) || regInt(batt, @"AppleRawMaxCapacity", &fullCap) ||
             (regInt(batt, @kIOPMPSMaxCapacityKey, &fullCap) && fullCap > 100)) && fullCap > 0) {
            out.healthValid = YES;
            out.healthPct = MIN(100.0, 100.0 * (double)fullCap / (double)_designCapacity);
        }
        if (out.batteryInstalled && regInt(batt, @kIOPMPSCycleCountKey, &cycles) && cycles >= 0) {
            out.cyclesValid = YES;
            out.cycleCount = (unsigned)cycles;
        }
    }
    // Every read, so the menu bar and the panel judge fast charging alike.
    NSDictionary *adapter = out.online ? YogaRegProperty(batt, @kIOPMPSAdapterDetailsKey) : nil;
    if ([adapter isKindOfClass:[NSDictionary class]]) {
        YogaRegInt(adapter[@kIOPMPSAdapterDetailsWattsKey], &adapterWatts);
        NSString *desc = YogaRegString(adapter[@kIOPMPSAdapterDetailsDescriptionKey]);
        if (desc) snprintf(out.adapterDescription, sizeof(out.adapterDescription), "%s", desc.UTF8String);
    }
    out.adapterRatedW = adapterWatts > 0 ? (double)adapterWatts : 0.0;

    out.batteryW = hasBatt ? (double)pbatt / 1000.0
                           : (double)out.voltageMv * (double)out.amperageMa / 1e6;
    // PowerTelemetryData with a real VBUS voltage is a measurement even when the
    // charger reports zero current (full/charge-limit); never fall back to the rating.
    out.inputMeasured = out.online && hasPin && (pin > 0 || vin > 0);
    if (out.inputMeasured) out.inputW = pin > 0 ? (double)pin / 1000.0 : 0.0;
    out.loadW = hasLoad && load > 0 ? (double)load / 1000.0
              : (!out.online && out.batteryW < 0 ? -out.batteryW : 0.0);
    // The adapter rating is not a measurement: fast charging follows the measured power, with the
    // profile's marker only for sources whose measured power comes through a pump path.
    const double measured = out.inputMeasured ? out.inputW : out.batteryW;
    NSString *marker = _profile.fastChargeMarker;
    out.fastCharging = out.online && out.batteryInstalled &&
                       (measured >= 18.0 ||
                        (marker.length > 0 && measured > 0.5 &&
                         strcasestr(out.adapterDescription, marker.UTF8String)));
    return out;
}

@end
