// SPDX-License-Identifier: MIT
// Clean-room cross-kext power profile & battery-state bridge for X1E80100 macOS.
// Published separately from X1EPlatformShared ("X1EPowerStatePtr") to preserve
// strict binary ABI compatibility with existing kexts using X1EPlatformShared.
#pragma once

#include <stdint.h>

namespace x1e_power {

static constexpr uint64_t kPowerSharedMagic   = 0x5831455057523031ULL; // 'X1EPWR01'
static constexpr uint32_t kPowerSharedVersion = 1u;

enum PowerProfile : uint32_t {
    kProfileAuto        = 0u, // AC -> Performance, Battery -> Efficiency
    kProfilePerformance = 1u, // Force AC/Performance profile
    kProfileEfficiency  = 2u, // Force Battery/Efficiency profile
    kProfileLowPower    = 3u, // Aggressive Low-Power profile
};

enum EffectiveMode : uint32_t {
    kModePerformance = 0u,
    kModeEfficiency  = 1u,
    kModeLowPower    = 2u,
    kModeCount       = 3u,
};

static inline EffectiveMode resolveEffectiveMode(uint32_t profileOverride, bool onBattery)
{
    switch (profileOverride) {
        case kProfilePerformance: return kModePerformance;
        case kProfileEfficiency:  return kModeEfficiency;
        case kProfileLowPower:    return kModeLowPower;
        case kProfileAuto:
        default:
            return onBattery ? kModeEfficiency : kModePerformance;
    }
}

static inline const char *modeName(EffectiveMode mode)
{
    switch (mode) {
        case kModePerformance: return "perf";
        case kModeEfficiency:  return "eff";
        case kModeLowPower:    return "lowpwr";
        default:               return "perf";
    }
}

static inline const char *profileName(uint32_t profile)
{
    switch (profile) {
        case kProfileAuto:        return "auto";
        case kProfilePerformance: return "perf";
        case kProfileEfficiency:  return "eff";
        case kProfileLowPower:    return "lowpwr";
        default:                  return "auto";
    }
}

} // namespace x1e_power

#ifndef X1E_HOST_TEST

#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <libkern/c++/OSNumber.h>

struct X1EPowerShared {
    uint64_t          magic;
    volatile uint32_t version;
    volatile uint32_t onBattery;          // 0 = AC/unknown, 1 = on battery
    volatile uint32_t profileOverride;    // x1e_power::PowerProfile
    volatile uint32_t battPublishCount;
    volatile uint32_t battSuppressCount;
    volatile uint32_t battAcGlitchAbsorbed;
};

static inline X1EPowerShared *x1ePowerShared()
{
    static X1EPowerShared *sCached = nullptr;
    X1EPowerShared *p = __atomic_load_n(&sCached, __ATOMIC_ACQUIRE);
    if (p && p->magic == x1e_power::kPowerSharedMagic)
        return p;

    IOService *plat = reinterpret_cast<IOService *>(IOService::getPlatform());
    if (!plat)
        return nullptr;

    OSObject *obj = plat->copyProperty("X1EPowerStatePtr");
    OSNumber *num = OSDynamicCast(OSNumber, obj);
    if (num) {
        const uint64_t addr = num->unsigned64BitValue();
        if (addr) {
            auto *cand = reinterpret_cast<X1EPowerShared *>(static_cast<uintptr_t>(addr));
            if (cand->magic == x1e_power::kPowerSharedMagic) {
                __atomic_store_n(&sCached, cand, __ATOMIC_RELEASE);
                p = cand;
            }
        }
    }
    if (obj)
        obj->release();
    return p;
}

static inline X1EPowerShared *x1ePowerSharedInit()
{
    if (X1EPowerShared *existing = x1ePowerShared())
        return existing;

    IOService *plat = reinterpret_cast<IOService *>(IOService::getPlatform());
    if (!plat)
        return nullptr;

    auto *p = static_cast<X1EPowerShared *>(IOMallocZero(sizeof(X1EPowerShared)));
    if (!p)
        return nullptr;
    p->version = x1e_power::kPowerSharedVersion;
    p->onBattery = 0u;
    p->profileOverride = x1e_power::kProfileAuto;
    p->magic = x1e_power::kPowerSharedMagic;
    __asm__ volatile("dmb ish" ::: "memory");

    OSNumber *num = OSNumber::withNumber(static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(p)), 64u);
    if (!num) {
        IOFree(p, sizeof(X1EPowerShared));
        return nullptr;
    }
    plat->setProperty("X1EPowerStatePtr", num);
    num->release();
    return x1ePowerShared();
}

static inline x1e_power::EffectiveMode x1ePowerEffectiveMode(bool *outOnBattery = nullptr)
{
    X1EPowerShared *p = x1ePowerShared();
    if (!p) {
        if (outOnBattery) *outOnBattery = false;
        return x1e_power::kModePerformance;
    }
    const bool onBatt = __atomic_load_n(&p->onBattery, __ATOMIC_ACQUIRE) != 0u;
    const uint32_t ov = __atomic_load_n(&p->profileOverride, __ATOMIC_ACQUIRE);
    if (outOnBattery) *outOnBattery = onBatt;
    return x1e_power::resolveEffectiveMode(ov, onBatt);
}

#endif // !X1E_HOST_TEST
