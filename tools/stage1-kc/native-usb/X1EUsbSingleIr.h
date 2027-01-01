// SPDX-License-Identifier: BSD-2-Clause-Patent
// Opt-in (X1E_USB_SINGLE_IR=1): glue between AppleUSBXHCI and a DWC3 host with one hardware interrupter.
// AppleUSBXHCI insists on three interrupters. usb_2 of X1E80100 (USB 2.0 only, often the internal webcam) has one, and its
// doorbells start where the register set of interrupter 1 would be, so writes for 1 and 2 must never reach the hardware.
// The ring logic is in X1EUsbSoftIr.h and has a host test. Included once by X1EUsbXhci.cpp, inside its anonymous namespace.
#pragma once

struct SingleIr {
    softir::State st;
    IOSimpleLock *lock;
    IOBufferMemoryDescriptor *dma; // hardware event ring (16 KiB), its segment table, then the retag table
    uint64_t erstPhys;
    volatile uint32_t *mmio; // own mapping of the register window
    void *owner;             // the X1EUsbXhci instance on this controller
    uint64_t va;             // window address AppleUSBXHCI uses, 0 until it is known
    uint32_t capVer, hcs1, rts, dboff, ctxSize, ready;
    volatile uint64_t dcbaap;
    IOMemoryMap *ringMap[softir::kCount];
    IOMemoryMap *dcbaaMap;
    uint64_t dcbaaFor;
    IOMemoryMap *ctxMap[65];
    uint64_t ctxFor[65];
    softir::Retag (*tag)[32];
};
static SingleIr gSir;

static constexpr uint32_t kSirBus = 1u;
static constexpr uint32_t kSirRingBytes = 32768u, kSirTagRoom = 65536u;
static constexpr uint32_t kSirTagBytes = 65u * 32u * sizeof(softir::Retag);
static_assert(softir::kTrbs * 16u <= 16384u && kSirTagBytes <= kSirTagRoom);

struct SirLock {
    IOInterruptState state = IOSimpleLockLockDisableInterrupt(gSir.lock);
    ~SirLock() { IOSimpleLockUnlockEnableInterrupt(gSir.lock, state); }
};

static bool sirRam(uint64_t p, uint64_t len = 1)
{
    return p >= 0x80000000ULL && p + len <= 0x1000000000ULL;
}

struct SirMem {
    uint32_t rd32(uint64_t p) { return sirRam(p) ? ml_phys_read_word_64(p) : 0u; }
    uint64_t rd64(uint64_t p) { return sirRam(p) ? ml_phys_read_double_64(p) : 0u; }
    void wr32(uint64_t p, uint32_t v)
    {
        if (sirRam(p))
            ml_phys_write_word_64(p, v);
    }
};

static IOMemoryMap *sirMap(uint64_t phys, uint64_t len, IOOptionBits opt)
{
    if (!sirRam(phys, len))
        return nullptr;
    IOMemoryDescriptor *md = IOMemoryDescriptor::withPhysicalAddress(phys, len, kIODirectionInOut);
    if (!md)
        return nullptr;
    IOMemoryMap *map = md->createMappingInTask(kernel_task, 0, kIOMapAnywhere | opt);
    md->release();
    return map;
}

// The controller is halted. Only hosts that really lack interrupters are taken over.
static bool sirPrepare(const X1EDwc3Desc &desc, volatile uint32_t *base, uint32_t capVer, uint32_t hcs1)
{
    const uint32_t intrs = (hcs1 >> 8) & 0x7ffu;
    if (desc.busNum != kSirBus || (capVer & 0xffu) != 0x20u || (hcs1 >> 24) != 1u || !intrs || intrs >= softir::kCount)
        return false;
    auto &c = gSir;
    c.lock = IOSimpleLockAlloc();
    c.dma = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task, static_cast<IOOptionBits>(kIODirectionInOut) | kIOMemoryPhysicallyContiguous,
        kSirRingBytes + kSirTagRoom, 0x0000000FFFFFF000ULL);
    IOMemoryDescriptor *md = IOMemoryDescriptor::withPhysicalAddress(desc.phys, kXhciWindowBytes, kIODirectionInOut);
    IOMemoryMap *map = md ? md->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    OSSafeReleaseNULL(md);
    if (!c.lock || !c.dma || !map) {
        OSSafeReleaseNULL(map);
        OSSafeReleaseNULL(c.dma);
        if (c.lock)
            IOSimpleLockFree(c.lock);
        c.lock = nullptr;
        IOLog("[x1e-usb] %s: no memory for the software interrupters\n", desc.name);
        return false;
    }
    uint8_t *v = static_cast<uint8_t *>(c.dma->getBytesNoCopy());
    const uint64_t pa = c.dma->getPhysicalAddress();
    bzero(v, kSirRingBytes + kSirTagRoom);
    c.st.hw = reinterpret_cast<volatile softir::Trb *>(v);
    c.st.hwPhys = pa;
    uint64_t *erst = reinterpret_cast<uint64_t *>(v + 16384u);
    erst[0] = pa;
    erst[1] = softir::kTrbs;
    c.erstPhys = pa + 16384u;
    c.tag = reinterpret_cast<softir::Retag(*)[32]>(v + kSirRingBytes);
    c.mmio = reinterpret_cast<volatile uint32_t *>(map->getVirtualAddress()); // kept for good
    c.capVer = capVer;
    c.hcs1 = hcs1;
    c.rts = mmioRead32(base, 0x18u) & ~0x1fu;
    c.dboff = mmioRead32(base, 0x14u) & ~3u;
    c.ctxSize = (mmioRead32(base, 0x10u) & 4u) ? 64u : 32u;
    c.st.controllerReset();
    c.ready = 1;
    IOLog("[x1e-usb] %s: %u hardware interrupter(s), 3 provided in software\n", desc.name, intrs);
    return true;
}

// Register set of an interrupter? AppleUSBXHCI uses the runtime base only for these; doorbells have their own base.
static bool sirRegister(const void *self, uint64_t base, uint32_t off, uint32_t *n, uint32_t *reg)
{
    if (!gSir.va || self != gSir.owner || base != gSir.va + gSir.rts || off < 0x20u || off >= 0x80u)
        return false;
    *n = (off - 0x20u) >> 5;
    *reg = off & 0x1fu;
    return true;
}

static void sirArmHardware() // lock held
{
    const uint32_t ir0 = gSir.rts + 0x20u;
    mmioWrite32(gSir.mmio, ir0 + 0x08u, 1u);
    mmioWrite64HiLo(gSir.mmio, ir0 + 0x18u, gSir.st.hwErdp());
    mmioWrite64HiLo(gSir.mmio, ir0 + 0x10u, gSir.erstPhys);
    mmioWrite32(gSir.mmio, ir0 + 0x00u, 3u);
}

static void sirReset()
{
    SirLock hold;
    gSir.st.controllerReset();
    bzero(gSir.tag, kSirTagBytes);
}

// Before the hardware sees a doorbell. AppleUSBXHCI serialises doorbells per endpoint.
static void sirDoorbell(uint32_t slot, uint32_t value)
{
    const uint32_t ep = value & 0xffu;
    if (!slot || slot > 64u || !ep || ep > 31u)
        return; // slot 0 is the command ring
    SirMem m;
    const uint64_t dcbaap = gSir.dcbaap & ~0x3fULL;
    const uint64_t ctx = dcbaap ? m.rd64(dcbaap + slot * 8u) & ~0x3fULL : 0;
    if (!ctx)
        return;
    const uint64_t e = ctx + ep * gSir.ctxSize;
    const uint32_t state = m.rd32(e) & 7u;
    const uint64_t deq = m.rd64(e + 8u);
    uint32_t changed = 0;
    {
        SirLock hold;
        gSir.tag[slot][ep].doorbell(m, deq, state, &changed);
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

static uint32_t sirEndpointType(uint32_t control) // event thread only
{
    auto &c = gSir;
    const uint32_t slot = control >> 24, ep = (control >> 16) & 0x1fu;
    const uint64_t dcbaap = c.dcbaap & ~0x3fULL;
    if (!slot || slot > 64u || !ep || !dcbaap)
        return 0;
    if (c.dcbaaFor != dcbaap) {
        OSSafeReleaseNULL(c.dcbaaMap);
        c.dcbaaMap = sirMap(dcbaap, 65u * 8u, kIOMapReadOnly);
        c.dcbaaFor = c.dcbaaMap ? dcbaap : 0;
    }
    if (!c.dcbaaMap)
        return 0;
    const uint64_t ctx =
        reinterpret_cast<volatile const uint64_t *>(c.dcbaaMap->getVirtualAddress())[slot] & ~0x3fULL;
    if (!ctx)
        return 0;
    if (c.ctxFor[slot] != ctx) {
        OSSafeReleaseNULL(c.ctxMap[slot]);
        c.ctxMap[slot] = sirMap(ctx, 32u * c.ctxSize, kIOMapReadOnly);
        c.ctxFor[slot] = c.ctxMap[slot] ? ctx : 0;
    }
    if (!c.ctxMap[slot])
        return 0;
    const auto *e =
        reinterpret_cast<volatile const uint32_t *>(c.ctxMap[slot]->getVirtualAddress() + ep * c.ctxSize);
    return (e[1] >> 3) & 7u;
}

static bool sirPending(uint32_t n)
{
    SirLock hold;
    return (gSir.st.ir[n].iman & 2u) && gSir.st.pending(n);
}

// Sorts what the hardware reported into the three rings AppleUSBXHCI reads. Event thread only.
static void sirPump()
{
    auto &c = gSir;
    for (uint32_t n = 0; n < softir::kCount; n++) {
        softir::Ring &r = c.st.ir[n];
        const uint64_t ring = r.fresh ? 0 : r.base;
        if (!ring || r.vaFor == ring)
            continue;
        IOMemoryMap *map = sirMap(ring, softir::kTrbs * 16u, 0);
        if (!map) {
            IOLog("[x1e-usb] software interrupter %u: event ring cannot be mapped\n", n);
            IOSleep(100);
            continue;
        }
        IOMemoryMap *old = c.ringMap[n];
        {
            SirLock hold;
            c.ringMap[n] = map;
            r.va = reinterpret_cast<volatile softir::Trb *>(map->getVirtualAddress());
            r.vaFor = ring;
        }
        OSSafeReleaseNULL(old);
    }
    bool moved = false;
    for (uint32_t i = 0; i < softir::kTrbs; i++) {
        softir::Trb e;
        uint32_t gen;
        {
            SirLock hold;
            if (!c.st.peek(&e))
                break;
            gen = c.st.gen;
        }
        const bool transfer = ((e.control >> 10) & 0x3fu) == 32u;
        const uint32_t n = softir::route(e.control, transfer ? sirEndpointType(e.control) : 0u);
        SirLock hold;
        if (gen != c.st.gen || !c.st.deliver(n, e))
            break; // reset in between, or no room: the event stays in the hardware ring
        moved = true;
    }
    if (moved) {
        SirLock hold;
        if (c.st.hwReady)
            mmioWrite64HiLo(c.mmio, c.rts + 0x38u, c.st.hwErdp());
    }
}
