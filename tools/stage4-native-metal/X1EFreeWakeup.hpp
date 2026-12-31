// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, UniXNU contributors. All rights reserved.
// ca-free-wakeup=1, adapted from UniXNU NativeAdrenoMetalPlugin.mm (see LICENSE.NativeMetal).
// Changed here: every display keeps its own update times and its own refresh rate, so an external 120 Hz panel
// beside the internal 90 Hz one is not paced by the other, and a file turns the policy off while WindowServer runs.
#pragma once

#include <atomic>
#include <cstdint>
#include <initializer_list>

// The 83ED can have two CA display objects even when only the built-in panel
// is online. ID 1 was observed on this model, not assumed to identify a panel
// in general. Require both the measured topology and this object's own grid.
namespace x1e_panel {

constexpr unsigned builtinId = 1;
constexpr int missing = -1;  // An existing property of the wrong type returns -2.

struct Probe {
    unsigned internal = 0, secondary = 0, rate = 0;
    bool bad = false;

    void observe(int external, int64_t milliHz, int64_t flips, int online, int64_t extHz)
    {
        if (external == 0) {
            ++internal;
            if (flips <= 0 || online != missing || extHz != missing) bad = true;
            if (milliHz >= 59000 && milliHz <= 61000) rate = 60;
            else if (milliHz >= 89000 && milliHz <= 91000) rate = 90;
            else bad = true;
        } else if (external == 1) {
            ++secondary;
            if (flips != 0 || (online != missing && online != 0) || extHz != missing || milliHz != missing)
                bad = true;
        } else {
            bad = true;
        }
    }

    unsigned result() const { return !bad && internal == 1 && secondary == 1 ? rate : 0; }
};

// Publish the sample time, disable flag and measured rate in one atomic word.
constexpr uint64_t ttlMs = 1800;
constexpr unsigned offBit = 0x80, rateMask = 0x7f;
inline uint64_t ms(double now) { return uint64_t(now * 1000.0); }
inline uint64_t pack(uint64_t stamp, unsigned hz, bool off)
{
    return (stamp << 8) | (off ? offBit : 0u) | hz;
}

inline bool fresh(uint64_t word, uint64_t now)
{
    const uint64_t stamp = word >> 8;
    return stamp && now >= stamp && now - stamp <= ttlMs;
}

inline bool usable(uint64_t displayId, uint64_t frame, uint64_t word, uint64_t now)
{
    const unsigned hz = word & rateMask;
    return displayId == builtinId && !frame && fresh(word, now) && !(word & offBit) && (hz == 60 || hz == 90);
}

struct Cadence {
    // Only the successful sampler touches the history. Contenders keep the grid.
    std::atomic_flag sampling = ATOMIC_FLAG_INIT;
    double last = 0.0, seen = 0.0;
    unsigned matches = 0, rate = 0;

    bool accept(double grid, double now, unsigned hz)
    {
        if (sampling.test_and_set(std::memory_order_acquire)) return false;
        if (!hz || !(grid > 0.0 && grid < now + 1.0 && grid > now - 1.0)) {
            matches = rate = 0;
            last = 0.0;
        } else if (rate != hz || now < seen || now - seen > 0.5 || grid < last) {
            rate = hz;
            last = grid;
            seen = now;
            matches = 0;
        } else if (grid != last) {
            const double frames = (grid - last) * hz;
            last = grid;
            seen = now;
            // A missed update may span two or three frames. Only a single
            // frame counts as evidence, so a submultiple cannot qualify.
            if (frames > 0.96 && frames < 1.04) {
                if (matches < 3) ++matches;
            } else if (!((frames > 1.96 && frames < 2.04) || (frames > 2.96 && frames < 3.04))) {
                matches = 0;
            }
        }
        const bool ok = matches >= 3;
        sampling.clear(std::memory_order_release);
        return ok;
    }
};

}  // namespace x1e_panel

namespace x1e_wake {

constexpr double updaterDelay = 0.0005;   // SkyLight adds this to every answer
constexpr double idle = 1.0;              // no update for this long: keep QuartzCore's grid
constexpr double sameUpdate = 0.003;      // SkyLight's last question belongs to the update that follows it

inline bool validHz(double hz) { return hz >= 30.0 && hz <= 240.0; }

// -minimumFrameTime is the display's own shortest frame. Host ticks (24 MHz) and nanoseconds cannot be confused in this range.
inline double refreshOf(uint64_t frame, double ticksPerSecond)
{
    for (double unit : {ticksPerSecond, 1e9})
        if (frame && unit > 0.0 && validHz(unit / (double)frame)) return (double)frame / unit;
    return 0.0;
}

// QuartzCore answers "the last VBL plus a frame", so an update a little longer than a refresh is followed by one two
// refreshes later. SkyLight updates at once only when the last start is over 1.25 frames before the answer.
inline double next(double grid, double now, double start, double refresh)
{
    if (!(grid > 0.0) || !(start > 0.0) || !(refresh > 0.0) || now < start || now - start > idle) return grid;
    const double due = start + refresh - updaterDelay;
    if (now < due) return due < grid ? due : grid;
    const double ahead = start + 1.25 * refresh + 0.001;
    return now > ahead ? now : ahead;
}

inline double startOf(double now, double asked)
{
    return asked > 0.0 && now >= asked && now - asked < sameUpdate ? asked : now;
}

struct Display {
    x1e_panel::Cadence cadence;
    std::atomic<uintptr_t> owner{0};
    std::atomic<double> asked{0.0}, began{0.0}, sampled{0.0}, refresh{0.0};
    std::atomic<uint64_t> frame{~0ull};   // last raw answer, logged when it changes
};

// CAWindowServerDisplay objects live as long as their display; a full table only means the grid is kept.
template <unsigned Count = 16>
struct Table {
    Display slots[Count];

    Display *find(const void *object)
    {
        const uintptr_t key = reinterpret_cast<uintptr_t>(object);
        if (!key) return nullptr;
        for (Display &slot : slots) {
            uintptr_t owner = slot.owner.load(std::memory_order_acquire);
            if (owner == key) return &slot;
            if (!owner && (slot.owner.compare_exchange_strong(owner, key, std::memory_order_acq_rel) || owner == key))
                return &slot;
        }
        return nullptr;
    }
};

}  // namespace x1e_wake

#ifdef __OBJC__
#import <Foundation/Foundation.h>
#include <IOKit/IOKitLib.h>
#include <dispatch/dispatch.h>
#include <errno.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <mach/mach_time.h>
#include <os/log.h>
#include <time.h>
#include <unistd.h>

static x1e_wake::Table<> gX1EWakeDisplays;

static double x1e_wake_now(void) { return (double)clock_gettime_nsec_np(CLOCK_UPTIME_RAW) * 1e-9; }

static double x1e_wake_ticks(void)
{
    mach_timebase_info_data_t base = {};
    return mach_timebase_info(&base) == KERN_SUCCESS && base.numer ? 1e9 * base.denom / base.numer : 0.0;
}

// No IOKit, CoreGraphics or filesystem queries on the CA callback.
// At most one worker, scheduled on demand at most once per second.
static std::atomic<uint64_t> panelWord{0}, panelRequested{0};
static std::atomic_flag panelBusy = ATOMIC_FLAG_INIT;
static std::atomic<uint32_t> fallbackUses{0}, fallbackChanges{0}, fallbackQueries{0};

static int64_t x1e_panel_property(io_registry_entry_t entry, CFStringRef name, bool boolean)
{
    CFTypeRef v = IORegistryEntryCreateCFProperty(entry, name, kCFAllocatorDefault, 0);
    if (!v) return x1e_panel::missing;
    int64_t n = -2;
    if (boolean && CFGetTypeID(v) == CFBooleanGetTypeID()) n = CFBooleanGetValue((CFBooleanRef)v);
    if (!boolean && CFGetTypeID(v) == CFNumberGetTypeID()) {
        int64_t value = 0;
        if (CFNumberGetValue((CFNumberRef)v, kCFNumberSInt64Type, &value) && value >= 0) n = value;
    }
    CFRelease(v);
    return n;
}

static unsigned readInternalRate(unsigned &summary)
{
    auto match = IOServiceMatching("AppleParavirtDisplay");
    if (!match) return 0;
    io_iterator_t iter = IO_OBJECT_NULL;
    if (IOServiceGetMatchingServices(kIOMainPortDefault, match, &iter) != KERN_SUCCESS || !iter) return 0;
    x1e_panel::Probe p{};
    for (io_registry_entry_t e; (e = IOIteratorNext(iter));) {
        p.observe(int(x1e_panel_property(e, CFSTR("external"), true)),
                  x1e_panel_property(e, CFSTR("X1EDpuPanelMilliHz"), false),
                  x1e_panel_property(e, CFSTR("X1EDpuFlips"), false),
                  int(x1e_panel_property(e, CFSTR("X1EExternalOnline"), true)),
                  x1e_panel_property(e, CFSTR("X1EExternalHz"), false));
        IOObjectRelease(e);
        if (p.bad || p.internal > 1 || p.secondary > 1) break;
    }
    if (!IOIteratorIsValid(iter)) p.bad = true;
    IOObjectRelease(iter);
    summary = (p.internal << 8) | (p.secondary << 4) | (p.bad ? 1u : 0u);
    return p.result();
}

static void samplePanel(void *)
{
    const uint64_t stamp = x1e_panel::ms(x1e_wake_now());
    const int rc = access("/Library/GPUBundles/NativeAdrenoMetal.nofreewakeup", F_OK);
    const bool off = !rc || errno != ENOENT;
    unsigned summary = 0;
    const unsigned hz = off ? 0 : readInternalRate(summary);
    const uint64_t word = x1e_panel::pack(stamp, hz, off);
    const uint64_t prev = panelWord.exchange(word, std::memory_order_release);
    const unsigned queries = fallbackQueries.load(std::memory_order_relaxed);
    const unsigned uses = fallbackUses.load(std::memory_order_relaxed);
    const unsigned changes = fallbackChanges.load(std::memory_order_relaxed);
    static unsigned lastUses = 0, lastChanges = 0;
    static uint64_t lastLog = 0;
    if (!prev || (prev & 255) != (word & 255) || (!lastChanges && changes) || (!lastUses && uses) ||
        (stamp - lastLog >= 60000u && queries)) {
        os_log(OS_LOG_DEFAULT, "NativeAdrenoMetalV2: ca-free-wakeup internal-probe hz=%u off=%u heads=%x id1-zero=%u accepted=%u changed=%u",
               hz, unsigned(off), summary, queries, uses, changes);
        lastLog = stamp;
        lastUses = uses;
        lastChanges = changes;
    }
    panelBusy.clear(std::memory_order_release);
}

static uint64_t requestPanel(uint64_t now)
{
    const auto previous = panelRequested.load(std::memory_order_relaxed);
    if (now >= previous && now - previous >= 1000 && !panelBusy.test_and_set(std::memory_order_acquire)) {
        if (now >= panelRequested.load(std::memory_order_relaxed) + 1000) {
            panelRequested.store(now, std::memory_order_relaxed);
            dispatch_async_f(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), nullptr, samplePanel);
        } else {
            panelBusy.clear(std::memory_order_release);
        }
    }
    return panelWord.load(std::memory_order_acquire);
}

__attribute__((constructor)) static void x1e_free_wakeup_init(void)
{
    const char *prog = getprogname();
    if (!prog || strcmp(prog, "WindowServer") != 0 || !nm_x1e_boot_arg_set("ca-free-wakeup=1")) return;
    Class display = objc_getClass("CAWindowServerDisplay");
    static SEL wakeSel = sel_registerName("nextWakeupTime");
    static SEL rateSel = sel_registerName("minimumFrameTime");   // maximumRefreshRate is a stub in macOS 27
    static SEL beginSel = sel_registerName("beginExternalUpdate:usingSoftwareRenderer:");
    static SEL idSel = sel_registerName("displayId");
    Method identity = display ? class_getInstanceMethod(display, idSel) : nullptr;
    const char *idType = identity ? method_getTypeEncoding(identity) : nullptr;
    const char type = idType && method_getNumberOfArguments(identity) == 2 ? idType[0] : 0;
    Method wake = display ? class_getInstanceMethod(display, wakeSel) : nullptr;
    Method rate = display ? class_getInstanceMethod(display, rateSel) : nullptr;
    Method begin = display ? class_getInstanceMethod(display, beginSel) : nullptr;
    const char *wakeType = wake ? method_getTypeEncoding(wake) : nullptr;
    const char *rateType = rate ? method_getTypeEncoding(rate) : nullptr;
    const char *beginType = begin ? method_getTypeEncoding(begin) : nullptr;
    if (!wakeType || wakeType[0] != 'd' || !rateType || rateType[0] != 'Q' || !beginType || beginType[0] != 'v' ||
        method_getNumberOfArguments(begin) != 4) {
        os_log(OS_LOG_DEFAULT, "NativeAdrenoMetalV2: ca-free-wakeup skipped, CAWindowServerDisplay changed");
        return;
    }
    static auto wakeGrid = reinterpret_cast<double (*)(id, SEL)>(method_getImplementation(wake));
    static auto beginOriginal = reinterpret_cast<void (*)(id, SEL, void *, bool)>(method_getImplementation(begin));
    method_setImplementation(begin, imp_implementationWithBlock(^(id self, void *update, bool software) {
        if (x1e_wake::Display *slot = gX1EWakeDisplays.find((__bridge const void *)self))
            slot->began.store(x1e_wake::startOf(x1e_wake_now(), slot->asked.load(std::memory_order_relaxed)),
                              std::memory_order_relaxed);
        beginOriginal(self, beginSel, update, software);
    }));
    method_setImplementation(wake, imp_implementationWithBlock(^double(id self) {
        const double grid = wakeGrid(self, wakeSel);
        const double now = x1e_wake_now();
        x1e_wake::Display *slot = gX1EWakeDisplays.find((__bridge const void *)self);
        if (!slot) return grid;
        slot->asked.store(now, std::memory_order_relaxed);
        const uint64_t stamp = x1e_panel::ms(now);
        const uint64_t word = requestPanel(stamp);
        const auto displayID = [&]() -> uint64_t {
            if (type == 'I') return reinterpret_cast<unsigned (*)(id, SEL)>(objc_msgSend)(self, idSel);
            if (type == 'i') return unsigned(reinterpret_cast<int (*)(id, SEL)>(objc_msgSend)(self, idSel));
            if (type == 'Q') return reinterpret_cast<uint64_t (*)(id, SEL)>(objc_msgSend)(self, idSel);
            return 0;
        };
        if (now - slot->sampled.load(std::memory_order_relaxed) > 0.5) {
            slot->sampled.store(now, std::memory_order_relaxed);
            const uint64_t frame = reinterpret_cast<uint64_t (*)(id, SEL)>(objc_msgSend)(self, rateSel);
            const double refresh = x1e_wake::refreshOf(frame, x1e_wake_ticks());
            if (slot->frame.exchange(frame, std::memory_order_relaxed) != frame)
                os_log(OS_LOG_DEFAULT, "NativeAdrenoMetalV2: ca-free-wakeup display %u frame %llu, refresh %.3f ms",
                       unsigned(displayID()),
                       (unsigned long long)frame, refresh * 1e3);
            slot->refresh.store(refresh, std::memory_order_relaxed);
        }
        if (!x1e_panel::fresh(word, stamp) || (word & x1e_panel::offBit)) return grid;
        const uint64_t raw = slot->frame.load(std::memory_order_relaxed);
        const double start = slot->began.load(std::memory_order_relaxed);
        // Never substitute the panel rate for a nonzero native answer.
        if (raw) return x1e_wake::next(grid, now, start, slot->refresh.load(std::memory_order_relaxed));
        const uint64_t did = displayID();
        if (did != x1e_panel::builtinId) return grid;
        fallbackQueries.fetch_add(1, std::memory_order_relaxed);
        const unsigned hz = x1e_panel::usable(did, raw, word, stamp) ? unsigned(word & x1e_panel::rateMask) : 0u;
        if (!slot->cadence.accept(grid, now, hz)) return grid;
        const double answer = x1e_wake::next(grid, now, start, 1.0 / hz);
        fallbackUses.fetch_add(1, std::memory_order_relaxed);
        if (answer != grid) fallbackChanges.fetch_add(1, std::memory_order_relaxed);
        return answer;
    }));
    os_log(OS_LOG_DEFAULT, "NativeAdrenoMetalV2: ca-free-wakeup on (panel guard, id ABI %u)", unsigned(type));
}
#endif
