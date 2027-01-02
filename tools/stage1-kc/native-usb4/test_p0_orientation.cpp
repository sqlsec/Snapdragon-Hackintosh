// SPDX-License-Identifier: BSD-2-Clause-Patent
// Model I/O only. No driver or hardware access.
#ifndef X1E_USB4_HANDOFF
#define X1E_USB4_HANDOFF 1
#endif
#include "../native-display/X1ETypecDp.h"
#include <initializer_list>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include "../native-display/X1ETypecPanSnapshot.h"
#include "X1EUsb4Regs.h"
#include "X1EUsb4Qmp.h"
#include "X1EUsb4Retimer.h"
using namespace x1e_usb4;
using Snapshot = x1e_typec::PanSnapshot;
static uint32_t gAllowedMask = 7;
static volatile uint32_t gAutoStop;
static x1e_typec_dp::DpConnectors display{};
static bool sleeping;
struct IOService {
    bool busyLock = false, pipeActive = false, routeSaved = false, retimerSaved = false;
    bool failTake = false, failDrop = false;
    unsigned takes = 0, drops = 0;
    // Model the display service lock and hardware, retaining real DP selection and exclusion.
    bool portClaim(unsigned port, bool take)
    {
        assert(port < 3u);
        if (take) {
            ++takes;
            return !failTake && !busyLock && !pipeActive && !routeSaved && !retimerSaved && display.claim(port);
        }
        ++drops;
        assert(display.excludes(port));
        if (failDrop)
            return false;
        display.release(port);
        return true;
    }
};
static IOService service;
namespace x1e_usb4_r1
{
struct R1Context {
    uint32_t targetPort = 0;
    bool portClaimed = false, treeValid = false, linkActive = false, hotplugMonitorEnabled = false;
    bool pathsEnabled = false, storage = false, idleRetimer = true;
    volatile bool dockDetached = false;
    uint32_t dockProfileSaved = 0;
    unsigned stops = 0;
    bool failRestore = false, expireAtStop = false;
    bool dockTraffic() const { return linkActive || pathsEnabled || storage; }
    bool retimerIdle() const { return idleRetimer && !sleeping && treeValid && portClaimed && !dockTraffic(); }
    void shutdown();
    struct {
        bool powered = false, mcuRunning = false, phyOn = false, connected = false;
        int restored = -1;
    } boot{};
    static bool isSystemSleeping() { return sleeping; }
    bool claimPort(bool take)
    {
        if (portClaimed == take)
            return true;
        if (!service.portClaim(targetPort, take))
            return false;
        portClaimed = take;
        return true;
    }
};
} // namespace x1e_usb4_r1
struct Capture {
    Snapshot port{};
    uint32_t mode = 2, cmd, sts, usb2, usb3, clocks[11]{}, com[13]{}, fw, busy, ios, irq, ps;
    int result;
};
static Snapshot pState[3]{};
static x1e_usb4_r1::R1Context ctxState[3]{};
static unsigned activePort = 0;
static bool raceLink;
static unsigned idleState[3] = {10, 20, 30};
static int xfers[3]{};
static bool failPS;
static unsigned bad, replaceAt, seen, val;
static bool automaticOK(unsigned port);
static unsigned portWrites[3]{};
static unsigned tcState[3] = {2, 2, 2};
static unsigned psState[3] = {0x21, 0x21, 0x21};
static unsigned hsState[3] = {0xe0002a0, 0xe0002a0, 0xe0002a0};
static unsigned ssState[3] = {0xe0002a0, 0xe0002a0, 0xe0002a0};
static uint64_t now = 40000000;
static uint8_t modeState[3] = {0x85, 0x85, 0x85};
static bool failMode;

// The USB4 teardown restores the old QMP selector and leaves the retimer in safe mode.
void x1e_usb4_r1::R1Context::shutdown()
{
    assert(targetPort < 3u);
    assert(treeValid && portClaimed && dockDetached && !boot.connected && retimerIdle());
    assert(display.excludes(targetPort) && hotplugMonitorEnabled);
    ++stops;
    if (expireAtStop)
        ++idleState[targetPort];
    hotplugMonitorEnabled = treeValid = dockDetached = false;
    boot.powered = boot.mcuRunning = boot.phyOn = false;
    boot.restored = failRestore ? -1 : 1;
    tcState[targetPort] = dockProfileSaved == 0x218500 ? 2 : 3;
    dockProfileSaved = 0;
    (void)claimPort(false);
}

uint64_t mach_absolute_time()
{
    return now;
}
void absolutetime_to_nanoseconds(uint64_t a, uint64_t *b)
{
    *b = a;
}
void IOSleep(int n)
{
    now += 1000000 * n;
    if (raceLink)
        ctxState[activePort].linkActive = true;
}
static int portFromQmp(uint64_t phys)
{
    if (phys == kQmpPort0Phys) return 0;
    if (phys == kQmpPort1Phys) return 1;
    if (phys == kQmpPort2Phys) return 2;
    return -1;
}
static int portFromXhci(uint64_t phys)
{
    if (phys == 0x0a600000ULL) return 0;
    if (phys == 0x0a800000ULL) return 1;
    if (phys == 0x0a000000ULL) return 2;
    return -1;
}
static int portFromI2c(uint64_t phys)
{
    if (phys == 0x00b8c000ULL) return 0;
    if (phys == 0x00b9c000ULL) return 1;
    if (phys == 0x00b84000ULL) return 2;
    return -1;
}
struct Win {
    void wr(unsigned off, unsigned v)
    {
        const int port = portFromQmp(phys);
        assert(port >= 0 && unsigned(port) == activePort && off == 16 && v == (tcState[port] ^ 1));
        assert((!pState[port].open && automaticOK(unsigned(port))) &&
               hsState[port] == 0xe0002a0 && ssState[port] == hsState[port]);
        tcState[port] = v;
        ++portWrites[port];
    }
    uint64_t phys = 0;
    bool open(uint64_t addr, unsigned, bool = false)
    {
        phys = addr;
        return true;
    }
    unsigned rd(unsigned off)
    {
        if (phys + off == bad && ++seen == replaceAt)
            return val;
        if (phys == kGccPhys) {
            static constexpr uint32_t kExpectedOffs[3][11] = {
                {0x39004u, 0x50024u, 0x39060u, 0x39064u, 0x50000u, 0x50004u,
                 0x5000cu, 0x50010u, 0x23000u, 0x23004u, 0x423b4u},
                {0xa1004u, 0x2a024u, 0xa1060u, 0xa1064u, 0x2a000u, 0x2a004u,
                 0x2a00cu, 0x2a010u, 0x23000u, 0x23004u, 0x4289cu},
                {0xa2004u, 0xa3024u, 0xa2060u, 0xa2064u, 0xa3000u, 0xa3004u,
                 0xa300cu, 0xa3010u, 0x23000u, 0x23004u, 0x4213cu},
            };
            const auto &exp = kExpectedOffs[activePort];
            for (unsigned i = 0; i < 11u; ++i) {
                if (exp[i] == off)
                    return i < 2u ? 0x80000000u : 0u;
            }
            assert(false);
        }
        if (const int qPort = portFromQmp(phys); qPort >= 0) {
            assert(unsigned(qPort) == activePort);
            const unsigned offsets[] = {0,      16,     28,    4,      8,      12,    0x1400,
                                        0x1440, 0x1444, 0x104, 0x3400, 0x3440, 0x3444};
            unsigned ref[] = {3, tcState[qPort], 0x15, 0, 1, 0, 0, 1, 3, 1, 1, 0, 0};
            for (unsigned i = 0; i < 13; i++)
                if (offsets[i] == off)
                    return ref[i] * 0x01010101;
            assert(false);
        }
        if (const int xPort = portFromXhci(phys); xPort >= 0) {
            assert(unsigned(xPort) == activePort);
            switch (off) {
            case 0x20:
                return 1;
            case 0x24:
                return 0;
            case 0x420:
                return hsState[xPort];
            case 0x430:
                return ssState[xPort];
            case 0xc120:
                return 0x33313130;
            default:
                assert(false);
            }
        }
        if (const int iPort = portFromI2c(phys); iPort >= 0) {
            assert(unsigned(iPort) == activePort);
            return off == 0x68 ? 768 : off == 0x908 ? 3 : 0;
        }
        assert(false);
        return ~0u;
    }
};
struct IO {
    Win gcc, qmp, root, se;
    unsigned i2cRd(unsigned r) { return se.rd(r); }
};
static int geniI2cXfer(IO &io, uint8_t addr, uint8_t *reg, unsigned tx, uint8_t *dst, unsigned rx)
{
    const int port = portFromI2c(io.se.phys);
    assert(port >= 0 && unsigned(port) == activePort);
    assert(automaticOK(unsigned(port)) && addr == 8);
    if (*reg == 1) {
        assert(!pState[port].open && hsState[port] == 0xe0002a0 && ssState[port] == hsState[port]);
        assert(tx == 2 && !rx && !modeState[port] && !psState[port] && reg[1] == 0x85);
        if (failMode)
            return 1;
        modeState[port] = reg[1];
        ++portWrites[port];
        return 0;
    }
    assert(*reg == 0);
    if (tx == 2) {
        if (failPS)
            return 1;
        assert((!pState[port].open && automaticOK(unsigned(port))) &&
               hsState[port] == 0xe0002a0 && ssState[port] == hsState[port] && rx == 0);
        assert(modeState[port] == 0x85 && reg[1] == (0x21 | (pState[port].orientation << 1)) &&
               (!psState[port] || reg[1] == (psState[port] ^ 2)));
        psState[port] = reg[1];
        ++portWrites[port];
        return 0;
    }
    assert(tx == 1 && rx == 3);
    ++xfers[port];
    dst[0] = uint8_t(psState[port]);
    dst[1] = modeState[port];
    dst[2] = 0;
    return 0;
}
static bool pan(IOService *, unsigned port, Snapshot &s)
{
    assert(port < 3u);
    s = pState[port];
    return pState[port].valid;
}
static bool isIdle(IOService *, unsigned port, uint32_t &e)
{
    assert(port < 3u);
    e = idleState[port];
    return e != 0;
}
#include "X1EP0Orientation.inc"

static bool automaticOK(unsigned port)
{
    return port < 3u && track[port].phase == 5 && ctxState[port].portClaimed && display.excludes(port);
}

int main()
{
    for (unsigned i = 0; i < 3u; ++i)
        ctxState[i].targetPort = i;
    // Aliases for Port 0 so all original Port 0 tests stay intact verbatim in behavior.
    auto &p = pState[0];
    auto &ctx = ctxState[0];
    auto &idle = idleState[0];
    auto &writes = portWrites[0];
    auto &tc = tcState[0];
    auto &ps = psState[0];
    auto &hs = hsState[0];
    auto &ss = ssState[0];
    auto &mode = modeState[0];

    x1e_typec::PanPublisher feed{};
    Snapshot snap{};
    assert(!feed.copy(0, snap));
    feed.notify(0, 2, 0, 0xff01, 0, true);
    assert(feed.copy(0, snap) && snap.open && snap.generation == 1);
    feed.notify(0, 2, 0, 0xff01, 0, true);
    assert(feed.copy(0, snap) && snap.generation == 1);
    feed.notify(0, 1, 1, 0xff00, 0, true);
    assert(feed.copy(0, snap) && !snap.open && snap.generation == 2);
    feed.notify(0, 1, 3, 0xff01, 4, true);
    assert(feed.copy(0, snap) && snap.generation == 3 && active(0, snap));
    feed.notify(0, 1, 3, 0xff01, 0x44, true);
    assert(feed.copy(0, snap) && snap.hpd && !active(0, snap));
    feed.notify(0, 1, 3, 0xff01, 4, false);
    assert(!feed.copy(0, snap));
    feed.notify(0, 1, 3, 0xff01, 4, true);
    feed.invalidateAll();
    assert(!feed.copy(0, snap) && !feed.copy(3, snap));

    auto makeState = [](unsigned port, unsigned e, unsigned o, unsigned m) {
        Snapshot v{};
        v.port = uint8_t(port);
        v.generation = e;
        v.valid = 1;
        v.orientation = uint8_t(o);
        v.mux = uint8_t(m);
        v.open = m == 0;
        if (m == 3) {
            v.ext = v.pin = 4;
            v.svid = 0xff01;
        }
        return v;
    };
    auto goPort = [&](unsigned port) {
        activePort = port;
        Capture s{};
        return sample(port, s, &service, ctxState[port]);
    };
    auto go = [&]() { return goPort(0); };

    unsigned gen[3] = {1, 1, 1};
    auto attachPort = [&](unsigned port, unsigned o, unsigned k = 0) {
        uint64_t t0 = nowMs();
        assert(!track[port].update(port, makeState(port, gen[port]++, 2, 0), t0, idleState[port]));
        assert(!track[port].update(port, makeState(port, gen[port] - 1, 2, 0),
                                   t0 + (k == 11 ? 1000 : 1500), idleState[port]));
        assert(!track[port].update(port, makeState(port, gen[port]++, o, 1), t0 + 1750, idleState[port]));
        pState[port] = makeState(port, gen[port]++, o, 3);
        switch (k) {
        case 1:
            pState[port].valid = 0;
            break;
        case 2:
            pState[port].hpd = 1;
            break;
        case 3:
            pState[port].pin = 5;
            break;
        case 4:
            pState[port].orientation ^= 1;
            break;
        case 5:
            pState[port].generation++;
            break;
        case 6:
            pState[port].mux = 4;
            break;
        case 7:
            pState[port].svid = 0;
            break;
        case 8:
            pState[port].port = uint8_t((port + 1u) % 3u);
            break;
        case 9:
            pState[port].open = true;
            break;
        case 10:
            pState[port].ext = 1;
            break;
        }
        now += (k == 12 ? 2700ULL : k == 13 ? 1950ULL : 2450ULL) * 1000000ULL;
        return track[port].update(port, pState[port], nowMs(), k == 14 ? idleState[port] + 1 : idleState[port]);
    };
    auto attach = [&](unsigned o, unsigned k = 0) { return attachPort(0, o, k); };

    for (unsigned k = 1; k <= 14; ++k) {
        assert(!attach(1, k));
        assert(go() != 40);
    }
    assert(attach(1));
    for (unsigned bit = 0; bit < 32; ++bit) {
        hs ^= 1u << bit;
        assert(go() != 40);
        hs ^= 1u << bit;
        ss ^= 1u << bit;
        assert(go() != 40);
        ss ^= 1u << bit;
    }
    for (unsigned off : {0x39004u, 0x50024u, 0x39060u, 0x39064u, 0x50000u, 0x50004u, 0x5000cu, 0x50010u,
                         0x23000u, 0x23004u, 0x423b4u}) {
        bad = kGccPhys + off;
        replaceAt = 1;
        seen = 0;
        val = ~0u;
        assert(go() != 40);
        bad = 0;
    }
    sleeping = true;
    assert(go() != 40);
    sleeping = false;
    ++idle;
    assert(go() == 42);
    --idle;
    for (auto off : controls) {
        resetTrack(0);
        assert(attach(1));
        bad = kQmpPort0Phys + off;
        replaceAt = 2;
        seen = 0;
        val = ~0u;
        assert(go() != 40);
        bad = 0;
    }
    now += 1000000000;
    assert(go() != 40);
    resetTrack(0);
    assert(attach(1));
    ps = 0x23;
    assert(go() == 43);
    ps = 0x21;
    assert(writes == 0);
    for (unsigned i = 0; i < 100; ++i) {
        unsigned o = 1 - (i & 1);
        resetTrack(0);
        assert(attach(o));
        assert(go() == 40);
        assert(writes == 2 * (i + 1) && tc == 2 + o && ps == 0x21 + o * 2);
        resetTrack(0);
        assert(!track[0].update(0, p, nowMs(), idle));
        assert(go() != 40);
        int n = xfers[0];
        assert(attach(o));
        assert(go() == 44 && n == xfers[0] && writes == 2 * (i + 1));
    }

    auto dockPort = [&](unsigned port, unsigned o) {
        resetTrack(port);
        assert(attachPort(port, o));
    };
    auto dock = [&](unsigned o) { dockPort(0, o); };
    auto releasedPort = [](unsigned port) {
        assert(!ctxState[port].portClaimed && !display.excludes(port));
    };
    auto released = [&]() { releasedPort(0); };
    released();
    assert(service.takes == service.drops);
    const unsigned initialTakes = service.takes;
    for (bool *blocked : {&sleeping, &ctx.treeValid, &ctx.linkActive, &ctx.hotplugMonitorEnabled,
                          &ctx.pathsEnabled, &ctx.boot.powered, &ctx.boot.mcuRunning, &ctx.boot.phyOn}) {
        *blocked = true;
        dock(1);
        assert(go() != 40);
        *blocked = false;
    }
    ctx.targetPort = 1;
    dock(1);
    assert(go() != 40);
    ctx.targetPort = 0;
    gAllowedMask = 1;
    dock(1);
    assert(go() != 40);
    gAllowedMask = 7;
    gAutoStop = 1;
    dock(1);
    assert(go() != 40);
    gAutoStop = 0;
    assert(initialTakes == service.takes && writes == 200);
    // Bypassing the caller cannot make the claimed-only helper write.
    dock(1);
    Capture direct{};
    assert(sampleClaimed(0, direct, &service, ctx, nullptr, 0) == 2 && writes == 200);

    // The display can still own the DP pipeline after PAN has already reported a dock.
    const auto monitor = x1e_typec_dp::packPort(0, 2, 3, 0xff01, true);
    display.update(0, monitor);
    assert(display.candidate() == 0);
    auto denied = [&]() {
        const unsigned takes = service.takes, drops = service.drops;
        const int reads = xfers[0];
        dock(1);
        assert(go() == 45 && writes == 200 && reads == xfers[0]);
        assert(service.takes == takes + 1 && service.drops == drops);
        released();
    };
    denied();
    display.update(0, 0);
    display.update(0, x1e_typec_dp::packPort(1, 3, 4, 0xff01, false));
    display.update(1, monitor);
    for (bool *held : {&service.busyLock, &service.pipeActive, &service.routeSaved, &service.retimerSaved,
                       &service.failTake}) {
        *held = true;
        denied();
        *held = false;
    }
    raceLink = true;
    dock(1);
    assert(go() != 40 && writes == 200);
    raceLink = ctx.linkActive = false;
    released();
    dock(1);
    assert(go() == 40 && writes == 202 && display.candidate() == 1);
    released();
    display.update(1, 0);

    // A prior owner is not a successful claim by this attempt.
    assert(ctx.claimPort(true));
    const unsigned priorDrops = service.drops;
    dock(0);
    assert(go() != 40 && writes == 202 && service.drops == priorDrops);
    assert(ctx.portClaimed && display.excludes(0));
    assert(ctx.claimPort(false));

    // A failed return must stop the next attempt until the display accepts the release.
    service.failDrop = true;
    dock(0);
    assert(go() == 46 && !disabled[0] && writes == 204 && releasePending[0] && ctx.portClaimed &&
           display.excludes(0));
    const unsigned priorTakes = service.takes;
    dock(1);
    assert(go() != 40 && writes == 204 && service.takes == priorTakes);
    assert(!retryRelease(0, ctx) && releasePending[0] && ctx.portClaimed && display.excludes(0));
    service.failDrop = false;
    assert(retryRelease(0, ctx) && !releasePending[0]);
    released();

    auto freshBootPort = [&](unsigned port) {
        releasedPort(port);
        assert(!releasePending[port]);
        ctxState[port] = {};
        ctxState[port].targetPort = port;
        disabled[port] = false;
        tcState[port] = 2;
        psState[port] = 0x21;
        modeState[port] = 0x85;
    };
    auto freshBoot = [&]() { freshBootPort(0); };
    auto usb4Port = [&](unsigned port) {
        auto &c = ctxState[port];
        assert(c.claimPort(true));
        c.dockProfileSaved = (psState[port] << 16) | (modeState[port] << 8);
        c.treeValid = c.hotplugMonitorEnabled = true;
        c.boot.powered = c.boot.mcuRunning = c.boot.phyOn = true;
        c.dockDetached = true;
        psState[port] = modeState[port] = 0;
    };
    auto usb4 = [&]() { usb4Port(0); };
    usb4();
    // USB4 standby cannot yield while there is still activity or detach is unconfirmed.
    auto retained = [&](unsigned expected = 2) {
        const unsigned n = writes, stops = ctx.stops;
        dock(1);
        assert(go() == expected && !disabled[0] && ctx.stops == stops && writes == n);
        assert(ctx.portClaimed && display.excludes(0));
    };
    ctx.dockDetached = false;
    retained();
    ctx.dockDetached = true;
    for (bool *busy : {&ctx.linkActive, &ctx.storage, &ctx.pathsEnabled, &ctx.boot.connected, &sleeping}) {
        *busy = true;
        retained();
        *busy = false;
    }
    ctx.idleRetimer = false;
    retained();
    ctx.idleRetimer = true;
    for (unsigned prof : {0u, 0x218400u, 0x238501u}) {
        ctx.dockProfileSaved = prof;
        retained(47);
    }
    ctx.dockProfileSaved = 0x218500;
    bad = kGccPhys + 0x39004;
    replaceAt = 1;
    seen = 0;
    val = ~0u;
    retained(47);
    bad = 0;
    for (unsigned *portReg : {&hs, &ss}) {
        *portReg ^= 1u;
        retained(47);
        *portReg ^= 1u;
    }
    unsigned stops = ctx.stops;
    // A real handback must drop the USB4 owner's claim and obtain a new, temporary claim.
    for (unsigned o : {1u, 1u, 0u, 0u}) {
        const unsigned takes = service.takes, drops = service.drops;
        dock(o);
        assert(go() == 40 && ctx.stops == stops + 1);
        ++stops;
        assert(tc == 2 + o && ps == 0x21 + o * 2 && mode == 0x85);
        assert(service.takes == takes + 1 && service.drops == drops + 2);
        released();
        usb4();
    }
    // Never touch the selectors after a failed PHY restore.
    const unsigned beforeRestore = writes;
    ctx.failRestore = true;
    dock(1);
    assert(go() == 47 && disabled[0] && ctx.stops == stops + 1 && writes == beforeRestore);
    released();
    // New activity, a denied claim or unexpected retimer state after teardown never authorizes writes.
    for (unsigned fault = 0; fault < 4; ++fault) {
        freshBoot();
        usb4();
        ctx.expireAtStop = fault == 0;
        service.failTake = fault == 1;
        service.failDrop = fault == 2;
        if (fault == 3)
            mode = 0x85;
        dock(1);
        const unsigned failures[] = {47, 45, 46, 22};
        assert(go() == failures[fault] && disabled[0] && writes == beforeRestore);
        service.failTake = service.failDrop = false;
        if (fault == 2)
            assert(releasePending[0] && retryRelease(0, ctx));
        dock(0);
        assert(go() == 41 && writes == beforeRestore);
        released();
    }
    freshBoot();
    usb4();
    failMode = true;
    dock(1);
    assert(go() == 48 && disabled[0]);
    released();
    failMode = false;
    freshBoot();
    const unsigned baseline = writes;
    resetTrack(0);
    assert(attach(1));
    failPS = true;
    assert(go() == 32 && disabled[0]);
    failPS = false;
    resetTrack(0);
    assert(attach(0));
    assert(go() == 41 && writes == baseline + 1);
    released();

    // =========================================================================
    // Multi-port tests: Port 1 and Port 2 hardware routing, non-idle rejection,
    // per-port disabled[] isolation, and per-port releasePending[] isolation.
    // =========================================================================
    // Note: Win::rd/wr and geniI2cXfer strictly assert that EVERY MMIO and I2C
    // access matches activePort's hardware bases (QMP, xHCI, QUP I2C, and GCC
    // offsets), proving Port 1 / Port 2 never touch any other port's registers.

    // 1. Port 0 is currently disabled[0]=true from the failed PS write above.
    // Verify Port 2 (right-side Type-C, xHCI 0x0A000000, QMP 0xFDF000, I2C 0xB84000)
    // is completely unaffected by Port 0's lockout and flips o=1 and o=0 cleanly.
    assert(disabled[0] && !disabled[1] && !disabled[2]);
    const unsigned p0WritesBefore = portWrites[0];
    const unsigned p1WritesBefore = portWrites[1];
    assert(portWrites[2] == 0);

    // Port 2 non-idle xHCI (e.g., external macOS boot SSD attached) MUST be rejected with zero writes.
    ssState[2] = 0x00001203u; // Connected U0 SuperSpeed device
    dockPort(2, 1);
    assert(goPort(2) != 40 && portWrites[2] == 0 && !disabled[2]);
    releasedPort(2);
    ssState[2] = 0x0e0002a0u;

    hsState[2] = 0x00000603u; // Connected USB2 device
    dockPort(2, 1);
    assert(goPort(2) != 40 && portWrites[2] == 0 && !disabled[2]);
    releasedPort(2);
    hsState[2] = 0x0e0002a0u;

    // Port 2 idle epoch == 0 (excluded/busy bus) MUST be rejected with zero writes.
    idleState[2] = 0;
    assert(!attachPort(2, 1));
    assert(goPort(2) != 40 && portWrites[2] == 0);
    idleState[2] = 30;

    // Port 2 GCC clock/reset fault injection across all 11 Port 2 offsets.
    dockPort(2, 1);
    for (unsigned off : {0xa2004u, 0xa3024u, 0xa2060u, 0xa2064u, 0xa3000u, 0xa3004u,
                         0xa300cu, 0xa3010u, 0x23000u, 0x23004u, 0x4213cu}) {
        bad = kGccPhys + off;
        replaceAt = 1;
        seen = 0;
        val = ~0u;
        assert(goPort(2) != 40 && portWrites[2] == 0);
        bad = 0;
    }

    // Port 2 flip o=1 -> code 40, then same-orientation o=1 -> code 44 (no I2C), then flip o=0 -> code 40.
    dockPort(2, 1);
    assert(goPort(2) == 40 && portWrites[2] == 2 && tcState[2] == 3 && psState[2] == 0x23);
    releasedPort(2);
    const int p2XfersAfterFlip = xfers[2];
    dockPort(2, 1);
    assert(goPort(2) == 44 && xfers[2] == p2XfersAfterFlip && portWrites[2] == 2);
    releasedPort(2);
    dockPort(2, 0);
    assert(goPort(2) == 40 && portWrites[2] == 4 && tcState[2] == 2 && psState[2] == 0x21);
    releasedPort(2);
    assert(portWrites[0] == p0WritesBefore && portWrites[1] == p1WritesBefore);

    // Port 2 USB4 standby handback (o=1 and o=0).
    usb4Port(2);
    unsigned p2Stops = ctxState[2].stops;
    for (unsigned o : {1u, 0u}) {
        dockPort(2, o);
        assert(goPort(2) == 40 && ctxState[2].stops == p2Stops + 1);
        ++p2Stops;
        assert(tcState[2] == 2 + o && psState[2] == 0x21 + o * 2 && modeState[2] == 0x85);
        releasedPort(2);
        if (o == 1u)
            usb4Port(2);
    }

    // 2. Port 1 (xHCI 0x0A800000, QMP 0xFDA000, I2C 0xB9C000): non-idle rejection, all 11 GCC checks,
    // full orientation flip, and USB4 standby handback (symmetric with Port 0 and Port 2).
    ssState[1] = 0x00001203u; // Connected U0 SuperSpeed device
    dockPort(1, 1);
    assert(goPort(1) != 40 && portWrites[1] == p1WritesBefore && !disabled[1]);
    releasedPort(1);
    ssState[1] = 0x0e0002a0u;

    hsState[1] = 0x00000603u; // Connected USB2 device
    dockPort(1, 1);
    assert(goPort(1) != 40 && portWrites[1] == p1WritesBefore && !disabled[1]);
    releasedPort(1);
    hsState[1] = 0x0e0002a0u;

    idleState[1] = 0;
    assert(!attachPort(1, 1));
    assert(goPort(1) != 40 && portWrites[1] == p1WritesBefore);
    idleState[1] = 20;

    dockPort(1, 1);
    for (unsigned off : {0xa1004u, 0x2a024u, 0xa1060u, 0xa1064u, 0x2a000u, 0x2a004u,
                         0x2a00cu, 0x2a010u, 0x23000u, 0x23004u, 0x4289cu}) {
        bad = kGccPhys + off;
        replaceAt = 1;
        seen = 0;
        val = ~0u;
        assert(goPort(1) != 40 && portWrites[1] == p1WritesBefore);
        bad = 0;
    }
    dockPort(1, 1);
    assert(goPort(1) == 40 && portWrites[1] == p1WritesBefore + 2 && tcState[1] == 3 && psState[1] == 0x23);
    releasedPort(1);
    const int p1Xfers = xfers[1];
    dockPort(1, 1);
    assert(goPort(1) == 44 && xfers[1] == p1Xfers && portWrites[1] == p1WritesBefore + 2);
    releasedPort(1);
    dockPort(1, 0);
    assert(goPort(1) == 40 && portWrites[1] == p1WritesBefore + 4 && tcState[1] == 2 && psState[1] == 0x21);
    releasedPort(1);
    assert(portWrites[0] == p0WritesBefore);

    // Port 1 USB4 standby handback (o=1 and o=0).
    usb4Port(1);
    unsigned p1Stops = ctxState[1].stops;
    for (unsigned o : {1u, 0u}) {
        dockPort(1, o);
        assert(goPort(1) == 40 && ctxState[1].stops == p1Stops + 1);
        ++p1Stops;
        assert(tcState[1] == 2 + o && psState[1] == 0x21 + o * 2 && modeState[1] == 0x85);
        releasedPort(1);
        if (o == 1u)
            usb4Port(1);
    }

    // 3. Reverse disabled[p] isolation: fault on Port 2 locks out Port 2 only; Port 0 & Port 1 keep working.
    freshBootPort(0);
    freshBootPort(1);
    freshBootPort(2);
    dockPort(2, 1);
    failPS = true;
    assert(goPort(2) == 32 && disabled[2] && !disabled[0] && !disabled[1]);
    failPS = false;
    releasedPort(2);
    dockPort(2, 0);
    assert(goPort(2) == 41); // Port 2 locked out
    dockPort(0, 1);
    assert(goPort(0) == 40 && tcState[0] == 3 && psState[0] == 0x23);
    releasedPort(0);
    dockPort(1, 1);
    assert(goPort(1) == 40 && tcState[1] == 3 && psState[1] == 0x23);
    releasedPort(1);

    // 4. Per-port releasePending[p] isolation: deferred release on Port 0 does NOT block Port 2, and vice versa.
    freshBootPort(0);
    freshBootPort(1);
    freshBootPort(2);
    service.failDrop = true;
    dockPort(0, 1);
    assert(goPort(0) == 46 && releasePending[0] && !releasePending[2] && ctxState[0].portClaimed &&
           display.excludes(0));
    service.failDrop = false;
    // Port 2 still succeeds cleanly while Port 0 has releasePending[0]==true!
    dockPort(2, 1);
    assert(goPort(2) == 40 && tcState[2] == 3 && psState[2] == 0x23 && !releasePending[2]);
    releasedPort(2);
    assert(releasePending[0] && ctxState[0].portClaimed && display.excludes(0));
    assert(retryRelease(0, ctxState[0]) && !releasePending[0]);
    releasedPort(0);

    // Reverse: releasePending[2]==true does NOT block Port 0.
    service.failDrop = true;
    dockPort(2, 0);
    assert(goPort(2) == 46 && releasePending[2] && !releasePending[0] && ctxState[2].portClaimed &&
           display.excludes(2));
    service.failDrop = false;
    dockPort(0, 0);
    assert(goPort(0) == 40 && tcState[0] == 2 && psState[0] == 0x21 && !releasePending[0]);
    releasedPort(0);
    assert(releasePending[2] && ctxState[2].portClaimed && display.excludes(2));
    assert(retryRelease(2, ctxState[2]) && !releasePending[2]);
    releasedPort(2);

    // 5. Out-of-range port, targetPort mismatch, and resetAllTracks() verified cleanly.
    Capture oob{};
    assert(sample(3, oob, &service, ctxState[0]) == 2);
    assert(sample(2, oob, &service, ctxState[0]) == 2); // ctxState[0].targetPort == 0 != 2
    dockPort(0, 1);
    dockPort(1, 1);
    dockPort(2, 1);
    assert(track[0].phase == 5 && track[1].phase == 5 && track[2].phase == 5);
    resetAllTracks();
    assert(track[0].phase == 0 && track[1].phase == 0 && track[2].phase == 0);

    puts("PASS 100 alternations, 100 same, no replay, 14 invalid transitions, 64 root bit changes, clock and "
         "COM fault injection, DP and USB4 to dock, ownership and failure recovery, failed PS write lockout, "
         "P0/P1/P2 multi-port hardware isolation, non-idle rejection, disabled/releasePending isolation");
}
