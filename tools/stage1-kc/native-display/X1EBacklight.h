/* SPDX-License-Identifier: MIT */
/*
 * X1EBacklight: Native macOS CoreBrightness / Control Center / System Settings
 * backlight service for Lenovo Yoga Slim 7x (X1E80100, Samsung ATNA45DC02-0 eDP OLED).
 *
 * Architecture & macOS 27 BrightnessControl binding informed by Snapintosh/SnapAdreno
 * AdrenoBacklight (MIT) and UniXNU-sheng ShengBacklight (BSD-2-Clause-Patent).
 *
 * Publishes:
 *   - backlight-control = true
 *   - LminProduct / LmidProduct / LmaxProduct (16.16 nits)
 *   - IODisplayParameters { brightness (0..65536), BrightnessMilliNits (min/max/value) }
 * Accepts:
 *   - CoreAnimation swap_submit brightness (IOMobileFramebufferSwapSetBrightness, DCP path)
 *   - IOMobileFramebuffer::set_brightness_gated (parameter 1)
 *   - setProperties({"brightness-nits": Q16.16}) and setProperties({"brightness": 0..65536})
 * Coalesces hardware writes on its own IOWorkLoop (<= 30 Hz) to x1eEdpSetRaw() (11-bit DPCD 0x722/0x723).
 */
#pragma once

#ifdef X1E_BACKLIGHT_HOST_TEST
#include <stddef.h>
#include <stdint.h>
#else
#include <IOKit/IOService.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOLib.h>
#include <kern/clock.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>

extern int x1eEdpSetRaw(uint16_t raw, bool saveForWake);
extern void x1eEdpEnsureInited(uint16_t *outRaw, uint16_t *outMaxRaw);
extern int x1eEdpSetNits(uint16_t nits);
extern bool x1eEdpHdrNitsModeActive();
extern int x1eEdpSetPqHdrMilliNits(uint32_t milliNits, bool manualPin, int32_t exitSdrRaw, bool forceReinit = false);
extern void x1eEdpSetDisplayOff(bool off);
extern bool x1eEdpPqActive();
extern bool x1eEdpPqManualPinned();
#endif

namespace x1e_bl {

static constexpr uint32_t kSliderMax      = 65536u;
static constexpr uint32_t kMinNitsDefault = 5u;
static constexpr uint32_t kMidNitsDefault = 140u;
static constexpr uint32_t kMaxNitsDefault = 500u;
static constexpr uint32_t kRawFloor       = 20u;     // ~1% of 2047 (~5 nits on OLED)
static constexpr uint32_t kMinIntervalMs   = 33u;    // <= ~30 DPCD AUX writes/sec in SDR mode
static constexpr uint32_t kPqMinIntervalMs = 16u;    // ~60 Hz VSync-atomic DSPP GC LUT updates in Always-On PQ mode
static constexpr uint32_t kPqDeadbandMilliNits = 50u; // ignore sub-0.05 nit jitter

// Always-On Hardware PQ target luminance (milliNits) for Stage 3 x1e-hdr=1:
//   - Avoids runtime DPCD 0x0344 (0x00 <-> 0x51) TCON EOTF switching, which cannot be
//     frame-locked to DPU VSync and causes a 1-frame flash whenever the threshold is crossed.
//   - Maps all 16 macOS CoreBrightness notches (5..667 nits) and EDR headroom (667..993 nits)
//     smoothly and continuously through the dual-bank 10-bit DSPP_GC ST 2084 PQ LUT.
static inline uint32_t targetMilliNitsForPq(uint64_t nitsQ16, uint32_t minNits, uint32_t maxNits)
{
    if (nitsQ16 == 0ULL)
        return 0u;
    uint64_t m = (nitsQ16 * 1000ULL + 32768ULL) >> 16;
    const uint64_t lo = static_cast<uint64_t>(minNits) * 1000ULL;
    const uint64_t hi = static_cast<uint64_t>(maxNits) * 1000ULL;
    if (m < lo) m = lo;
    if (m > hi) m = hi;
    return static_cast<uint32_t>(m);
}

static constexpr size_t   kSwapRecordSize        = 0x6e0u;
static constexpr size_t   kSwapBrightnessPresent = 0x354u;
static constexpr size_t   kSwapBrightnessNits    = 0x35eu;
static constexpr uint64_t kSwapNitsPending       = 1ULL << 63;

// Pure integer IEEE-754 binary64 -> Q16.16 conversion (no FPU/NEON registers in kernel).
static inline int doubleBitsToQ16(uint64_t bits, uint64_t maxQ16, uint64_t *outQ16)
{
    uint64_t sign = bits >> 63;
    int exp = (int)((bits >> 52) & 0x7FFu);
    uint64_t frac = bits & ((1ULL << 52) - 1ULL);
    if (exp == 0x7FF) return -1;               // NaN / Inf
    if (sign) {
        if (exp == 0 && frac == 0) { *outQ16 = 0; return 0; } // -0.0
        return -1;                             // negative
    }
    if (exp == 0) { *outQ16 = 0; return 0; }   // 0 or subnormal (< 2^-1022)
    int unbiased = exp - 1023;
    if (unbiased < -17) { *outQ16 = 0; return 0; }
    if (unbiased >= 32) { *outQ16 = maxQ16; return 0; }
    uint64_t sig = (1ULL << 52) | frac;
    int shift = 52 - 16 - unbiased;            // 36 - unbiased
    uint64_t q16 = 0;
    if (shift >= 0) {
        if (shift >= 64) q16 = 0;
        else q16 = (sig + (shift > 0 ? (1ULL << (shift - 1)) : 0ULL)) >> shift;
    } else {
        int lsh = -shift;
        if (lsh >= 11) q16 = maxQ16;
        else q16 = sig << lsh;
    }
    if (q16 > maxQ16) q16 = maxQ16;
    *outQ16 = q16;
    return 0;
}

static inline uint64_t q16ToMilli(uint64_t q16)
{
    return (q16 * 1000ULL + 0x8000ULL) >> 16;
}

static inline uint64_t levelToNitsQ16(uint32_t level, uint32_t maxNits, uint32_t maxRaw)
{
    if (!maxRaw) return 0;
    uint64_t num = (uint64_t)level * ((uint64_t)maxNits << 16);
    return (num + (maxRaw / 2u)) / maxRaw;
}

static inline uint32_t nitsQ16ToLevel(uint64_t nitsQ16, uint32_t maxNits, uint32_t floorRaw, uint32_t maxRaw)
{
    if (nitsQ16 == 0) return 0u;
    uint64_t topQ16 = (uint64_t)maxNits << 16;
    if (nitsQ16 >= topQ16) return maxRaw;
    uint64_t lvl = (nitsQ16 * (uint64_t)maxRaw + (topQ16 / 2u)) / topQ16;
    if (lvl < floorRaw) lvl = floorRaw;
    if (lvl > maxRaw) lvl = maxRaw;
    return (uint32_t)lvl;
}

static inline uint32_t nitsQ16ToSlider(uint64_t nitsQ16, uint64_t minQ16, uint64_t maxQ16)
{
    if (nitsQ16 <= minQ16 || maxQ16 <= minQ16) return 0u;
    if (nitsQ16 >= maxQ16) return kSliderMax;
    uint64_t span = maxQ16 - minQ16;
    uint64_t pos = nitsQ16 - minQ16;
    return (uint32_t)((pos * kSliderMax + (span / 2u)) / span);
}

static inline uint64_t clampActiveNitsQ16(uint64_t nitsQ16, uint64_t minQ16, bool displayOff)
{
    // While the display is powered on, clamp all backlight requests below minQ16
    // (including 0 nits from CoreAnimation swap_submit, IOMFB, or Control Center)
    // to minQ16 so minimum brightness never blacks out the OLED panel. True screen-off
    // goes through do_power_state_change_gated() -> setDisplayPower(false) + x1eEdpSetRaw(0, false).
    if (displayOff && nitsQ16 == 0) return 0ULL;
    return (nitsQ16 < minQ16) ? minQ16 : nitsQ16;
}

static inline uint32_t resolveRequestLevel(uint64_t nitsQ16, uint64_t minQ16,
                                           uint32_t maxNits, uint32_t floorRaw,
                                           uint32_t maxRaw, bool displayOff)
{
    return nitsQ16ToLevel(clampActiveNitsQ16(nitsQ16, minQ16, displayOff), maxNits, floorRaw, maxRaw);
}

static inline uint64_t sliderToNitsQ16(uint64_t slider, uint64_t minQ16, uint64_t maxQ16)
{
    // Clamp slider minimum to minQ16 (OLED hardware floor) so dragging to 0 never requests 0 nits.
    // True screen-off goes through do_power_state_change_gated() -> setDisplayPower(false) + x1eEdpSetRaw(0, false).
    if (slider == 0) return minQ16;
    if (slider >= kSliderMax) return maxQ16;
    uint64_t span = maxQ16 - minQ16;
    return minQ16 + (slider * span + (kSliderMax / 2u)) / kSliderMax;
}

#ifndef X1E_BACKLIGHT_HOST_TEST
static inline bool putNum(OSDictionary *d, const char *k, uint64_t v, unsigned bits = 32)
{
    OSNumber *n = OSNumber::withNumber(v, bits);
    if (!n) return false;
    bool ok = d->setObject(k, n);
    n->release();
    return ok;
}

static inline bool putDict(OSDictionary *d, const char *k, OSDictionary *sub)
{
    if (!sub) return false;
    bool ok = d->setObject(k, sub);
    sub->release();
    return ok;
}
#endif

} // namespace x1e_bl

#ifndef X1E_BACKLIGHT_HOST_TEST

class X1EBacklight : public IOService {
    OSDeclareDefaultStructors(X1EBacklight)
public:
    enum Source : uint32_t { kSourceNits = 0, kSourceSlider, kSourceIOMFB, kSourceSwap, kSources };

    static X1EBacklight *create(IOService *display)
    {
        uint16_t curRaw = 1024u, maxRaw = 2047u;
        x1eEdpEnsureInited(&curRaw, &maxRaw);
        if (maxRaw < 255u) maxRaw = 2047u;
        X1EBacklight *b = OSTypeAlloc(X1EBacklight);
        if (!b) return nullptr;
        if (!b->init(nullptr) || !b->configure(curRaw, maxRaw) || !b->attach(display)) {
            OSSafeReleaseNULL(b);
            return nullptr;
        }
        if (!b->start(display)) {
            b->detach(display);
            OSSafeReleaseNULL(b);
            return nullptr;
        }
        b->registerService();
        IOLog("X1EBacklight: published (backlight-control=true, %u..%u nits, raw=%u/%u)\n",
              b->fMinNits, b->fMaxNits, b->fLevel, b->fMaxRaw);
        return b;
    }

    uint32_t maxNits() const { return fMaxNits; }

    bool configure(uint16_t curRaw, uint16_t maxRaw)
    {
        fMaxRaw = maxRaw;
        fFloor = (x1e_bl::kRawFloor < maxRaw) ? x1e_bl::kRawFloor : 1u;
        fLevel = (curRaw <= maxRaw) ? curRaw : (maxRaw / 2u);
        fShownLevel = fLevel;
        fMinNits = x1e_bl::kMinNitsDefault;
        uint32_t hdrEn = 0;
        PE_parse_boot_argn("x1e-hdr", &hdrEn, sizeof(hdrEn));
        fMaxNits = hdrEn ? 993u : x1e_bl::kMaxNitsDefault;
        fMinQ16 = (uint64_t)fMinNits << 16;
        uint64_t floorQ16 = x1e_bl::levelToNitsQ16(fFloor, fMaxNits, fMaxRaw);
        if (floorQ16 > fMinQ16) fMinQ16 = floorQ16;

        fLock = IOLockAlloc();
        fWorkLoop = IOWorkLoop::workLoop();
        if (!fLock || !fWorkLoop) return false;
        fTimer = IOTimerEventSource::timerEventSource(
            this, OSMemberFunctionCast(IOTimerEventSource::Action, this, &X1EBacklight::apply));
        return fTimer && fWorkLoop->addEventSource(fTimer) == kIOReturnSuccess;
    }

    bool start(IOService *provider) override
    {
        if (!IOService::start(provider)) return false;
        uint64_t mid = (uint64_t)x1e_bl::kMidNitsDefault << 16;
        uint64_t top = (uint64_t)fMaxNits << 16;
        if (mid < fMinQ16) mid = fMinQ16;
        if (mid > top) mid = top;
        setProperty("backlight-control", kOSBooleanTrue);
        setProperty("LminProduct", (unsigned long long)fMinQ16, 32);
        setProperty("LmidProduct", (unsigned long long)mid, 32);
        if (fMaxNits > x1e_bl::kMaxNitsDefault) {
            // BrightnessControl BCAppleBacklightBrtControl::initWithService: expects OSData
            // (little-endian 16.16 IOFixed: 4B for LmaxProduct/edr-max-nits/user-accessible-max-nits/
            // EDRPotentialHeadroom, 8B for EDRReferenceHeadroom) for XDR EDR headroom activation.
            auto setFixedData4 = [this](const char *key, uint32_t q16) {
                if (OSData *d = OSData::withBytes(&q16, sizeof(q16))) {
                    setProperty(key, d);
                    d->release();
                }
            };
            auto setFixedData8 = [this](const char *key, uint32_t q16) {
                uint64_t v = (uint64_t)q16;
                if (OSData *d = OSData::withBytes(&v, sizeof(v))) {
                    setProperty(key, d);
                    d->release();
                }
            };
            const uint32_t potQ16 = 16u << 16; // 16.0x max potential headroom
            const uint32_t refQ16 = (uint32_t)(((uint64_t)fMaxNits << 16) / 100ULL); // 9.93x @ 100-nit ref white
            const uint32_t sdrMaxQ16 = (uint32_t)x1e_bl::kMaxNitsDefault << 16;      // 500.0 nits SDR slider cap
            setFixedData4("LmaxProduct", (uint32_t)top);
            setFixedData4("EDRPotentialHeadroom", potQ16);
            setFixedData8("EDRReferenceHeadroom", refQ16);
            setFixedData4("edr-max-nits", (uint32_t)top);
            setFixedData4("user-accessible-max-nits", sdrMaxQ16);
        } else {
            setProperty("LmaxProduct", (unsigned long long)top, 32);
        }
        publish();
        return true;
    }

    void stop(IOService *provider) override
    {
        if (fLock) {
            IOLockLock(fLock);
            fStopped = true;
            fPending = false;
            IOLockUnlock(fLock);
        }
        if (fTimer && fWorkLoop) {
            fTimer->cancelTimeout();
            fWorkLoop->removeEventSource(fTimer);
        }
        IOService::stop(provider);
    }

    void free() override
    {
        OSSafeReleaseNULL(fTimer);
        OSSafeReleaseNULL(fWorkLoop);
        if (fLock) {
            IOLockFree(fLock);
            fLock = nullptr;
        }
        IOService::free();
    }

    IOReturn setProperties(OSObject *properties) override
    {
        OSDictionary *d = OSDynamicCast(OSDictionary, properties);
        if (!d) return kIOReturnBadArgument;
        OSNumber *n = OSDynamicCast(OSNumber, d->getObject("brightness-nits"));
        if (n) {
            int64_t v = (n->numberOfBits() > 32) ? (int64_t)n->unsigned64BitValue()
                                                 : (int64_t)(int32_t)n->unsigned32BitValue();
            return requestNits(v > 0 ? (uint64_t)v : 0ULL, kSourceNits);
        }
        n = OSDynamicCast(OSNumber, d->getObject("brightness"));
        if (n) {
            return requestNits(
                x1e_bl::sliderToNitsQ16(n->unsigned64BitValue(), fMinQ16, (uint64_t)fMaxNits << 16),
                kSourceSlider);
        }
        return kIOReturnUnsupported;
    }

    IOReturn requestNits(uint64_t nitsQ16, Source source)
    {
        IOLockLock(fLock);
        if (fStopped) {
            IOLockUnlock(fLock);
            return kIOReturnNotReady;
        }
        fRequests[source]++;
        uint64_t effectiveNits = x1e_bl::clampActiveNitsQ16(nitsQ16, fMinQ16, fDisplayOff);
        uint32_t level = x1e_bl::nitsQ16ToLevel(effectiveNits, fMaxNits, fFloor, fMaxRaw);
        if (fDisplayOff) {
            if (level > 0u) {
                fLevel = level;
                fLastNitsQ16 = effectiveNits;
            }
            IOLockUnlock(fLock);
            return kIOReturnSuccess;
        }
        const bool pqMode = (fMaxNits > x1e_bl::kMaxNitsDefault);
        if (!fPending && !fArmed) {
            if (pqMode) {
                const uint32_t reqMilli = x1e_bl::targetMilliNitsForPq(nitsQ16, fMinNits, fMaxNits);
                const uint32_t diff = (reqMilli > fShownMilliNits)
                    ? (reqMilli - fShownMilliNits) : (fShownMilliNits - reqMilli);
                const bool pqActive = x1eEdpPqActive();
                if (!fWakeForcePq && diff < x1e_bl::kPqDeadbandMilliNits && pqActive == (reqMilli > 0u)) {
                    fUnchanged++;
                    IOLockUnlock(fLock);
                    return kIOReturnSuccess;
                }
            } else if (level == fShownLevel) {
                fUnchanged++;
                IOLockUnlock(fLock);
                return kIOReturnSuccess;
            }
        }
        if (fPending) fCoalesced++;
        fPending = true;
        fPendingLevel = level;
        fPendingNits = effectiveNits;
        fPendingSource = source;
        bool arm = !fArmed;
        fArmed = true;
        uint64_t last = fLastApply;
        IOLockUnlock(fLock);
        if (arm && fTimer) {
            const uint32_t ms = (pqMode && x1eEdpPqActive()) ? x1e_bl::kPqMinIntervalMs : x1e_bl::kMinIntervalMs;
            uint64_t now = mach_absolute_time(), interval = 0;
            clock_interval_to_absolutetime_interval(ms, kMillisecondScale, &interval);
            fTimer->wakeAtTime((last && last + interval > now) ? (last + interval) : now);
        }
        return kIOReturnSuccess;
    }

    void syncFromRaw(uint16_t raw)
    {
        if (!fLock) return;
        IOLockLock(fLock);
        fLevel = raw;
        fShownLevel = raw;
        IOLockUnlock(fLock);
        publish();
    }

    void noteSwapRejected(uint32_t count)
    {
        if (!fLock) return;
        IOLockLock(fLock);
        fRejectedSwap += count;
        IOLockUnlock(fLock);
    }

    void setDisplayPower(bool on, uint16_t wakeRaw = 0)
    {
        if (!fLock) return;
        IOLockLock(fLock);
        if (!on) {
            fDisplayOff = true;
            fPending = false;
            fArmed = false;
            fShownMilliNits = 0u;
            fWakeForcePq = false;
            const bool pqConfigured = (fMaxNits > x1e_bl::kMaxNitsDefault);
            IOLockUnlock(fLock);
            x1eEdpSetDisplayOff(true);
            if (fTimer)
                fTimer->cancelTimeout();
            if (pqConfigured || x1eEdpPqActive())
                (void)x1eEdpSetPqHdrMilliNits(0u, false, -1, false);
            return;
        }
        IOLockUnlock(fLock);
        x1eEdpSetDisplayOff(false);
        IOLockLock(fLock);
        fDisplayOff = false;
        fShownMilliNits = 0u;
        if (wakeRaw > 0u) {
            fLevel = wakeRaw;
            fShownLevel = wakeRaw;
        } else if (fLevel == 0u) {
            fLevel = 1024u;
            fShownLevel = 1024u;
        }
        bool armWakePq = false;
        if (fMaxNits > x1e_bl::kMaxNitsDefault && !fStopped && !x1eEdpPqManualPinned()) {
            const uint64_t wakeNits = (fLastNitsQ16 > 0ULL)
                ? fLastNitsQ16 : ((uint64_t)x1e_bl::kMidNitsDefault << 16);
            fWakeForcePq = true;
            fPending = true;
            fPendingLevel = fLevel;
            fPendingNits = wakeNits;
            fPendingSource = kSourceSwap;
            armWakePq = !fArmed;
            fArmed = true;
        }
        IOLockUnlock(fLock);
        if (armWakePq && fTimer)
            fTimer->wakeAtTime(mach_absolute_time());
        publish();
    }

private:
    void apply(IOTimerEventSource *)
    {
        IOLockLock(fLock);
        if (!fPending || fStopped || fDisplayOff) {
            fPending = false;
            fArmed = false;
            IOLockUnlock(fLock);
            return;
        }
        uint32_t level = fPendingLevel;
        uint64_t nits = fPendingNits;
        Source src = fPendingSource;
        const bool forceReinit = fWakeForcePq;
        fPending = false;
        IOLockUnlock(fLock);

        int rc = 0;
        uint32_t appliedMilliNits = 0u;
        const bool pqMode = (fMaxNits > x1e_bl::kMaxNitsDefault);
        if (x1eEdpPqManualPinned()) {
            rc = 0; // Manual debug.x1e_edp_pq_nits pin active
        } else if (pqMode) {
            // Stage 3 Always-On Hardware PQ mode (x1e-hdr=1):
            //   - Enters DPCD 0x0344 = 0x51 + GEN1 HDR InfoFrame once on boot/wake (forced on wake).
            //   - All brightness & EDR luminance updates (5..993 nits) happen purely via
            //     VSync-atomic dual-bank 10-bit DSPP_GC ST 2084 PQ LUT swaps (zero mode-switch flash).
            appliedMilliNits = x1e_bl::targetMilliNitsForPq(nits, fMinNits, fMaxNits);
            if (appliedMilliNits > 0u) {
                rc = x1eEdpSetPqHdrMilliNits(appliedMilliNits, false, -1, forceReinit);
            } else if (x1eEdpPqActive()) {
                rc = x1eEdpSetPqHdrMilliNits(0u, false, 0, false);
            } else {
                rc = x1eEdpSetRaw(0u, true);
            }
        } else if (x1eEdpHdrNitsModeActive()) {
            uint32_t targetNits = (uint32_t)((nits + 0x8000ULL) >> 16);
            if (targetNits < fMinNits && nits > 0) targetNits = fMinNits;
            if (targetNits > fMaxNits) targetNits = fMaxNits;
            rc = x1eEdpSetNits((uint16_t)targetNits);
        } else {
            rc = x1eEdpSetRaw((uint16_t)level, true);
        }

        IOLockLock(fLock);
        fLastApply = mach_absolute_time();
        if (rc == 0) {
            if (!fDisplayOff) {
                fLevel = level;
                fShownLevel = level;
                fShownMilliNits = appliedMilliNits;
                fLastNitsQ16 = nits;
                if (forceReinit)
                    fWakeForcePq = false;
            }
            fApplied++;
        } else {
            fErrors++;
            if (forceReinit && !fDisplayOff && !fStopped) {
                // Retry full PQ re-entry on next timer tick if wake AUX was momentarily busy.
                fPending = true;
                fPendingLevel = level;
                fPendingNits = nits;
                fPendingSource = src;
            }
        }
        bool again = fPending && !fStopped;
        if (!again) fArmed = false;
        uint64_t calls = fApplied + fErrors;
        IOLockUnlock(fLock);

        static const char *const kSrcNames[kSources] = {"brightness-nits", "brightness", "IOMFB", "swap"};
        if (rc != 0 || calls <= 16 || !(calls & 63)) {
            IOLog("X1EBacklight: apply raw=%u/%u from %s (%llu.%03llu nits) rc=%d calls=%llu\n",
                  level, fMaxRaw, kSrcNames[src], nits >> 16, x1e_bl::q16ToMilli(nits & 0xFFFFu), rc, calls);
        }
        publish();
        if (again && fTimer) {
            const uint32_t ms = (pqMode && x1eEdpPqActive()) ? x1e_bl::kPqMinIntervalMs : x1e_bl::kMinIntervalMs;
            uint64_t interval = 0;
            clock_interval_to_absolutetime_interval(ms, kMillisecondScale, &interval);
            fTimer->wakeAtTime(fLastApply + interval);
        }
    }

    void publish()
    {
        uint64_t top = (uint64_t)fMaxNits << 16;
        uint64_t q = x1e_bl::levelToNitsQ16(fLevel, fMaxNits, fMaxRaw);
        if (q < fMinQ16 && fLevel > 0) q = fMinQ16;
        if (q > top) q = top;

        OSDictionary *params = OSDictionary::withCapacity(2);
        OSDictionary *slider = OSDictionary::withCapacity(3);
        OSDictionary *nits   = OSDictionary::withCapacity(3);
        OSDictionary *diag   = OSDictionary::withCapacity(14);
        bool ok = params && slider && nits && diag &&
                  x1e_bl::putNum(slider, "min", 0) &&
                  x1e_bl::putNum(slider, "max", x1e_bl::kSliderMax) &&
                  x1e_bl::putNum(slider, "value", x1e_bl::nitsQ16ToSlider(q, fMinQ16, top)) &&
                  x1e_bl::putNum(nits, "min", x1e_bl::q16ToMilli(fMinQ16)) &&
                  x1e_bl::putNum(nits, "max", (uint64_t)fMaxNits * 1000ULL) &&
                  x1e_bl::putNum(nits, "value", x1e_bl::q16ToMilli(q));
        if (ok) {
            ok = x1e_bl::putDict(params, "brightness", slider);
            ok = x1e_bl::putDict(params, "BrightnessMilliNits", nits) && ok;
            slider = nits = nullptr;
        }
        OSSafeReleaseNULL(slider);
        OSSafeReleaseNULL(nits);
        if (ok) setProperty("IODisplayParameters", params);
        OSSafeReleaseNULL(params);

        if (diag && fLock) {
            IOLockLock(fLock);
            uint64_t r0 = fRequests[0], r1 = fRequests[1], r2 = fRequests[2], r3 = fRequests[3];
            uint64_t app = fApplied, err = fErrors, coal = fCoalesced, unch = fUnchanged, rej = fRejectedSwap;
            uint64_t lastN = fLastNitsQ16;
            uint32_t lvl = fLevel, maxR = fMaxRaw;
            IOLockUnlock(fLock);
            x1e_bl::putNum(diag, "Level", lvl);
            x1e_bl::putNum(diag, "MaxRaw", maxR);
            x1e_bl::putNum(diag, "Applied", app, 64);
            x1e_bl::putNum(diag, "Errors", err, 64);
            x1e_bl::putNum(diag, "Coalesced", coal, 64);
            x1e_bl::putNum(diag, "Unchanged", unch, 64);
            x1e_bl::putNum(diag, "RejectedSwap", rej, 64);
            x1e_bl::putNum(diag, "RequestsNits", r0, 64);
            x1e_bl::putNum(diag, "RequestsSlider", r1, 64);
            x1e_bl::putNum(diag, "RequestsIOMFB", r2, 64);
            x1e_bl::putNum(diag, "RequestsSwap", r3, 64);
            x1e_bl::putNum(diag, "LastNitsQ16", lastN, 64);
            setProperty("X1EBacklightDiag", diag);
        }
        OSSafeReleaseNULL(diag);
    }

    IOLock *fLock = nullptr;
    IOWorkLoop *fWorkLoop = nullptr;
    IOTimerEventSource *fTimer = nullptr;
    uint32_t fFloor = 20u, fMaxRaw = 2047u, fLevel = 1024u, fShownLevel = 1024u, fShownMilliNits = 0u;
    uint32_t fMinNits = 5u, fMaxNits = 500u;
    uint64_t fMinQ16 = 5ULL << 16;
    bool fPending = false, fArmed = false, fStopped = false, fDisplayOff = false, fWakeForcePq = false;
    uint32_t fPendingLevel = 0;
    uint64_t fPendingNits = 0, fLastNitsQ16 = 0, fLastApply = 0;
    Source fPendingSource = kSourceSwap;
    uint64_t fRequests[kSources] = {};
    uint64_t fApplied = 0, fErrors = 0, fCoalesced = 0, fUnchanged = 0, fRejectedSwap = 0;
};

OSDefineMetaClassAndStructors(X1EBacklight, IOService)
#endif // !X1E_BACKLIGHT_HOST_TEST
