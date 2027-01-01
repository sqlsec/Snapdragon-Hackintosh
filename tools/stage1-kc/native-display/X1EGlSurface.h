// SPDX-License-Identifier: MIT
// Kernel half of OpenGL windows (connection types 0 and 0x20 of the accelerator). The graphics bundle (NMV2GLDrawable) registers two
// IOSurface rights here, Apple's IOAccelSurface code asks for them. Adapted from UniXNU/Adreno740, see X1EGlTable.h.
#pragma once
#include <IOKit/IOLocks.h>
#include <string.h>
#include "X1EGlTable.h"

typedef x1e_gl::Table<OSObject> X1EGlTab;
static IOLock *gGlLock = nullptr;
static X1EGlTab *gGlTab = nullptr;
static uint32_t gGlOpens = 0, gGlRegs = 0, gGlPorts = 0, gGlFails = 0, gGlLines = 0;

class X1EGlSurfaceClient : public IOUserClient {
    OSDeclareDefaultStructors(X1EGlSurfaceClient)
public:
    bool initWithTask(task_t task, void *security, UInt32 type, OSDictionary *properties) override;
    IOReturn clientClose() override;
    void stop(IOService *provider) override;
    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *a, IOExternalMethodDispatch *, OSObject *, void *) override;
private:
    void leave();
    task_t fTask = nullptr;
    X1EGlTab::Client fC = {};
};
OSDefineMetaClassAndStructors(X1EGlSurfaceClient, IOUserClient)

static void glDrop(X1EGlTab::Drop *d) { for (uint32_t i = 0; i < d->n; i++) d->o[i]->release(); }
static IOReturn glStatus(x1e_gl::Status s)
{
    switch (s) {
    case x1e_gl::kOk:       return kIOReturnSuccess;
    case x1e_gl::kNotFound: return kIOReturnNotFound;
    case x1e_gl::kFull:     return kIOReturnNoResources;
    case x1e_gl::kClosed:   return kIOReturnNotOpen;
    default:                return kIOReturnNotReady;
    }
}
static void glSay(const char *what, uint32_t sid, IOReturn r) // a few lines are enough to follow the first windows
{
    if (r) __atomic_add_fetch(&gGlFails, 1u, __ATOMIC_RELAXED);
    if (__atomic_fetch_add(&gGlLines, 1u, __ATOMIC_RELAXED) >= 60u) return;
    IOLog("[x1e-gl] %s surface %#x -> %#x (opens %u registered %u ports %u failed %u)\n", what, sid, r, gGlOpens, gGlRegs, gGlPorts, gGlFails);
}

bool X1EGlSurfaceClient::initWithTask(task_t task, void *security, UInt32 type, OSDictionary *properties)
{
    if (!task || !IOUserClient::initWithTask(task, security, type, properties)) return false;
    fTask = task;
    fC = {};
    fC.task = task;
    return true;
}
void X1EGlSurfaceClient::leave()
{
    auto *d = static_cast<X1EGlTab::Drop *>(IOMallocZero(sizeof(X1EGlTab::Drop)));
    if (!d) return;
    IOLockLock(gGlLock);
    gGlTab->close(fC, *d);
    IOLockUnlock(gGlLock);
    glDrop(d);
    IOFree(d, sizeof(*d));
}
IOReturn X1EGlSurfaceClient::clientClose() { leave(); terminate(); return kIOReturnSuccess; }
void X1EGlSurfaceClient::stop(IOService *provider) { leave(); IOUserClient::stop(provider); }

IOReturn X1EGlSurfaceClient::externalMethod(uint32_t selector, IOExternalMethodArguments *a, IOExternalMethodDispatch *, OSObject *, void *)
{
    if (!a) return kIOReturnBadArgument;
    if (!fTask || current_task() != fTask) return kIOReturnNotPrivileged;
    const uint64_t *in = a->scalarInput;
    uint64_t *out = a->scalarOutput;
    const uint32_t nIn = in ? a->scalarInputCount : 0u, nOut = out ? a->scalarOutputCount : 0u;
    IOReturn r = kIOReturnSuccess;
    switch (selector) {
    case 2: // state: idle
        if (nOut) { out[0] = 1; a->scalarOutputCount = 1; }
        return r;
    case 8: case 10: // scale, flush
        return r;
    case 7: { // window side: surface id and mode
        if (nIn < 2u || !(uint32_t)in[0]) return kIOReturnBadArgument;
        IOLockLock(gGlLock);
        r = glStatus(gGlTab->setId(fC, (uint32_t)in[0], (uint32_t)in[1]));
        IOLockUnlock(gGlLock);
        glSay("window", (uint32_t)in[0], r);
        return r;
    }
    case 6: case 9: case 17: { // shape: 16-bit x, y, width, height after 4 bytes
        int16_t b[4] = {};
        if (a->structureInput && a->structureInputSize >= 12u) memcpy(b, static_cast<const uint8_t *>(a->structureInput) + 4, sizeof(b));
        IOLockLock(gGlLock);
        r = glStatus(gGlTab->shape(fC, b[2], b[3]));
        IOLockUnlock(gGlLock);
        return r;
    }
    case 16: { // control: 0x14 = right for picture buffer 0 or 1
        if (nIn < 2u) return kIOReturnBadArgument;
        if ((uint32_t)in[0] != 0x14u) { if (nOut) { out[0] = 0; a->scalarOutputCount = 1; } return r; }
        if (!nOut || in[1] >= 2u) return kIOReturnBadArgument;
        OSObject *o = nullptr;
        IOLockLock(gGlLock);
        r = glStatus(gGlTab->buffer(fC, (uint32_t)in[1], &o));
        if (o) o->retain();
        IOLockUnlock(gGlLock);
        mach_port_name_t port = 0;
        if (o) {
            r = IOUserClient::copyPortNameForObjectInTask(fTask, o, &port);
            o->release();
            if (!r && !port) r = kIOReturnError;
        }
        if (r) { glSay("port", fC.sid, r); return r; }
        out[0] = port; a->scalarOutputCount = 1;
        __atomic_add_fetch(&gGlPorts, 1u, __ATOMIC_RELAXED);
        return r;
    }
    case 20: { // drawing side: size of the window surface
        if (!nIn || nOut < 4u) return kIOReturnBadArgument;
        out[0] = out[1] = out[2] = out[3] = 0;
        IOLockLock(gGlLock);
        if (fC.closed) r = kIOReturnNotOpen;
        else if (const auto *x = (uint32_t)in[0] ? gGlTab->find(fTask, (uint32_t)in[0], false) : nullptr) {
            out[0] = 1; out[1] = x->width; out[2] = x->height; out[3] = x->mode ? x->mode : x->flags;
        }
        IOLockUnlock(gGlLock);
        a->scalarOutputCount = 4;
        return r;
    }
    case 21: { // drawing side: its two buffers
        if (nIn < 4u || !nOut || !(uint32_t)in[0] || !(uint32_t)in[1] || !(uint32_t)in[2]) return kIOReturnBadArgument;
        OSObject *o[2] = {};
        for (uint32_t i = 0; i < 2u && !r; i++) {
            r = IOUserClient::copyObjectForPortNameInTask(fTask, (mach_port_name_t)in[1 + i], &o[i]);
            if (!r && (!o[i] || !o[i]->metaCast("IOSurfaceSendRight"))) r = kIOReturnBadArgument;
        }
        auto *d = static_cast<X1EGlTab::Drop *>(IOMallocZero(sizeof(X1EGlTab::Drop)));
        if (!d) r = kIOReturnNoMemory;
        uint64_t gen = 0;
        if (!r) {
            IOLockLock(gGlLock);
            r = glStatus(gGlTab->reg(fC, (uint32_t)in[0], o[0], o[1], in[3], &gen, *d));
            IOLockUnlock(gGlLock);
        }
        if (r) { for (OSObject *x : o) if (x) x->release(); }
        else { out[0] = gen; a->scalarOutputCount = 1; __atomic_add_fetch(&gGlRegs, 1u, __ATOMIC_RELAXED); }
        if (d) { glDrop(d); IOFree(d, sizeof(*d)); }
        glSay("buffers", (uint32_t)in[0], r);
        return r;
    }
    case 22: {
        if (nIn < 2u || !(uint32_t)in[0] || !in[1]) return kIOReturnBadArgument;
        X1EGlTab::Drop *d = static_cast<X1EGlTab::Drop *>(IOMallocZero(sizeof(X1EGlTab::Drop)));
        if (!d) return kIOReturnNoMemory;
        IOLockLock(gGlLock);
        gGlTab->unreg(fC, (uint32_t)in[0], in[1], *d);
        IOLockUnlock(gGlLock);
        glDrop(d);
        IOFree(d, sizeof(*d));
        return r;
    }
    default:
        return kIOReturnUnsupported;
    }
}

static void glPrepare() // from the accelerator's start, before anybody can connect. Opt-in: x1e-gl=1
{
    uint32_t on = 0u;
    (void)PE_parse_boot_argn("x1e-gl", &on, sizeof(on));
    if (!on || gGlTab) return;
    gGlLock = IOLockAlloc();
    if (gGlLock) gGlTab = static_cast<X1EGlTab *>(IOMallocZero(sizeof(X1EGlTab)));
    IOLog("[x1e-gl] OpenGL windows: %s\n", gGlTab ? "ready" : "no memory");
}
static IOReturn glOpen(IOService *provider, task_t task, void *security, UInt32 type, OSDictionary *properties, IOUserClient **handler)
{
    if (!handler) return kIOReturnBadArgument;
    *handler = nullptr;
    auto *c = new X1EGlSurfaceClient;
    if (!c) return kIOReturnNoMemory;
    if (!c->initWithTask(task, security, type, properties)) { c->release(); return kIOReturnError; }
    if (!c->attach(provider)) { c->release(); return kIOReturnError; }
    if (!c->start(provider)) { c->detach(provider); c->release(); return kIOReturnError; }
    __atomic_add_fetch(&gGlOpens, 1u, __ATOMIC_RELAXED);
    *handler = c;
    return kIOReturnSuccess;
}
