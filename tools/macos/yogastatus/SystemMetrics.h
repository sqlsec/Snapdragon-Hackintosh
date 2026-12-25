// SPDX-License-Identifier: BSD-2-Clause-Patent
// System metrics for YogaStatus: Mach CPU and VM counters, NET_RT_IFLIST2 throughput, AppleSmartBattery power, and
// the details the panel shows, from the system or from the device profile's sources.
#import <Foundation/Foundation.h>
#import "Profile.h"

typedef struct {
    BOOL valid;
    double totalPercent;
    double userPercent;
    double systemPercent;
} YogaCpuSample;

typedef struct {
    BOOL valid;
    uint64_t totalBytes;
    uint64_t usedBytes;
    uint64_t appBytes;
    uint64_t wiredBytes;
    uint64_t compressedBytes;
    uint64_t availableBytes;
    double usedPercent;
} YogaMemSample;

typedef struct {
    BOOL valid;
    BOOL activeLink;
    YogaNetLinkKind primaryKind;
    char primaryInterface[16];
    uint64_t rxBytesPerSec;
    uint64_t txBytesPerSec;
    uint64_t sessionRxBytes;
    uint64_t sessionTxBytes;
    uint64_t totalRxPackets;
    uint64_t totalTxPackets;
    uint64_t totalErrors;
} YogaNetSample;

enum { kYogaMaxClusters = 4 };

// Cluster i is named by the panel model's clusterNames[i].
typedef struct {
    unsigned cores;
    BOOL freqValid;
    double mhz;
    double limitMhz;      // the ceiling, else the maximum; 0 when neither is set
} YogaClusterInfo;

// What a details sample reads; the panel asks only for what it shows.
typedef NS_OPTIONS(uint32_t, YogaDetail) {
    YogaDetailClusters = 1u << 0,
    YogaDetailCpuTemp = 1u << 1,
    YogaDetailMemory = 1u << 2,
    YogaDetailLoad = 1u << 3,
    YogaDetailAddresses = 1u << 4,
    YogaDetailSpeedLimit = 1u << 5,
    YogaDetailHardware = 1u << 6,
    YogaDetailThermalState = 1u << 7,
};

// Profile sources found on this machine; a configured source that is not found hides what it feeds.
typedef NS_OPTIONS(uint32_t, YogaAvailable) {
    YogaAvailableClusterFreq = 1u << 0,
    YogaAvailableCpuTemp = 1u << 1,
    YogaAvailableSpeedLimit = 1u << 2,
    YogaAvailableGpuFreq = 1u << 3,
    YogaAvailableThermalState = 1u << 4,
};

// The panel's details, sampled while it shows them.
typedef struct {
    YogaAvailable available;
    unsigned clusterCount;
    YogaClusterInfo clusters[kYogaMaxClusters];
    BOOL cpuTempValid;
    double cpuTempC;
    BOOL thermalStateValid;
    int thermalState;     // kernel thermal state: 0 nominal, 1 throttling, 2 critical
    BOOL speedLimitValid;
    double speedLimitPct;
    BOOL loadValid;
    double load[3];
    BOOL swapValid;
    uint64_t swapUsedBytes;
    BOOL pressureValid;
    int pressureLevel;    // kern.memorystatus_vm_pressure_level: 1 normal, 2 warn, 4 critical

    // The primary interface's IPv4 address, else the first routable one.
    char addressInterface[16];
    char address[16];

    BOOL gpuIrqActive;
    BOOL gpuTempValid;
    double gpuTempC;
    BOOL skinTempValid;
    double skinTempC;
    BOOL gpuFreqValid;
    BOOL gpuCurValid;
    double gpuCurMhz;     // current GPU clock (YOGA profile gpu_freq)
    double gpuMaxMhz;
    double gpuLimitMhz;   // the clock the GPU may run at now; 0 when not limited

    BOOL displayValid;
    uint32_t displayWidthPx;
    uint32_t displayHeightPx;
    double displayRefreshHz;
    BOOL brightnessValid;
    double brightnessPct;

    BOOL storageValid;
    uint64_t storageTotalBytes;
    uint64_t storageUsedBytes;

    uint64_t uptimeSeconds;
} YogaPanelDetails;

typedef struct {
    BOOL valid;
    BOOL batteryInstalled;
    BOOL online;          // AppleRawExternalConnected (fallback: ExternalConnected)
    BOOL charging;
    BOOL fullyCharged;
    int percent;
    int voltageMv;        // the cell
    int amperageMa;
    BOOL temperatureValid;
    double temperatureC;
    unsigned timeToFullMin;   // 0: unknown
    unsigned timeToEmptyMin;
    char adapterDescription[64];
    // AdapterDetails.Watts: the charger's rating, not a live measurement.
    double adapterRatedW;
    BOOL healthValid;
    double healthPct;     // full charge capacity over design capacity
    BOOL cyclesValid;
    unsigned cycleCount;
    uint32_t inputMv;
    uint32_t inputMa;
    // Watts: inputW is the measured charger input when inputMeasured; batteryW is the measured cell power
    // (negative while it discharges); loadW is the measured system load or the battery's discharge draw;
    // 0 when unknown.
    BOOL inputMeasured;
    double inputW;
    double loadW;
    double batteryW;
    // Charging at 18 W or more (measured), or from an adapter the profile names fast.
    BOOL fastCharging;
} YogaPowerSample;

NS_ASSUME_NONNULL_BEGIN

@interface YogaMetricsCollector : NSObject

- (instancetype)initWithProfile:(YogaProfile *)profile;

// What does not change while the app runs.
@property (nonatomic, readonly, copy) NSString *machineName;
// Names of the CPU clusters, fastest first: the profile's, else the system's.
@property (nonatomic, readonly, copy) NSArray<NSString *> *clusterNames;
@property (nonatomic, readonly, copy, nullable) NSString *gpuName;
@property (nonatomic, readonly, copy, nullable) NSString *kernelRelease;

- (YogaCpuSample)sampleCpu;
- (YogaMemSample)sampleMemory;
- (YogaNetSample)sampleNetwork;
- (YogaPanelDetails)sampleDetails:(YogaDetail)what primaryInterface:(nullable const char *)primaryIf;
- (YogaPowerSample)readPowerFull:(BOOL)full;
// The display mode is read again after the screen parameters change.
- (void)displayChanged;

@end

NS_ASSUME_NONNULL_END
