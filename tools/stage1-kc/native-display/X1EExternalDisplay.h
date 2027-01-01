#pragma once

bool XnuDisplay::createExternalHead(IOService *provider)
{
    if (!fDpuSmmuReady || !fDpuMdp || !fDpuCursorReady || !fDpuCtlLock || !fDpuPtVa)
        return false;
    XnuDisplay *display = OSTypeAlloc(XnuDisplay);
    OSDictionary *properties = OSDictionary::withCapacity(8);
    const bool initialized = display && properties && display->init(properties);
    OSSafeReleaseNULL(properties);
    if (!initialized) {
        OSSafeReleaseNULL(display);
        return false;
    }
    display->fPanel = this;
    display->setProperty("IOClass", "AppleParavirtDisplay");
    display->setProperty("IOProviderClass", "AppleParavirtGPU");
    display->setProperty("IOMatchCategory", "X1EExternalDisplay");
    display->setLocation("1");
    const bool attached = display->attach(provider);
    if (!attached || !display->start(provider)) {
        if (attached) display->detach(provider);
        display->release();
        return false;
    }
    __atomic_store_n(&fExternalHead, display, __ATOMIC_RELEASE);
    IOLog("X1EExternal: registered secondary framebuffer\n");
    return true;
}

bool XnuDisplay::startExternalHead(IOService *provider)
{
    fVideo = fPanel->fVideo;
    fVideo.v_baseAddr = 0;
    fVideo.v_width = fRenderWidth = fPanelWidth = 2560u;
    fVideo.v_height = fRenderHeight = fPanelHeight = 1600u;
    fVideo.v_rowBytes = fRenderWidth * 4u;
    fHostMaxHz = fRefreshHz = 144u;
    fDpuMdp = fPanel->fDpuMdp;
    fDpuCb = fPanel->fDpuCb;
    fDpuPtVa = fPanel->fDpuPtVa;
    fDpuCtlLock = fPanel->fDpuCtlLock;
    fDpuCursorVa = fPanel->fDpuCursorVa + 16384u;
    fDpuCursorFmt = fPanel->fDpuCursorFmt;
    fDpuCursorUnpack = fPanel->fDpuCursorUnpack;
    fDpuVigOrigOp = fPanel->fDpuVigOrigOp;
    fDpuVigOrigUbwc = fPanel->fDpuVigOrigUbwc;
    fDpuVigOrigFetch = fPanel->fDpuVigOrigFetch;
    fDpuFlipMode = 2u;
    fDpuSmmuReady = fDpuCursorReady = true;
    fScanoutLock = IOLockAlloc();
    fSwCursor = static_cast<uint32_t *>(IOMalloc(65536u));
    fCopyLock = IOLockAlloc();
    thread_t copier = nullptr;
    const bool started = fCopyLock && fScanoutLock && fSwCursor &&
                         kernel_thread_start(copyThreadMain, this, &copier) == KERN_SUCCESS;
    if (started) {
        thread_precedence_policy_data_t policy = {31};
        thread_policy_set(copier, THREAD_PRECEDENCE_POLICY, reinterpret_cast<thread_policy_t>(&policy),
                          THREAD_PRECEDENCE_POLICY_COUNT);
        thread_deallocate(copier);
        setProperty("SupportRelbufInfoCb", 1ULL, 32);
        if (IOMobileFramebufferLegacy::start(provider)) return true;
        stopCopies();
    } else if (fCopyLock) {
        IOLockFree(fCopyLock);
        fCopyLock = nullptr;
    }
    if (fScanoutLock) IOLockFree(fScanoutLock);
    if (fSwCursor) IOFree(fSwCursor, 65536u);
    return false;
}

void XnuDisplay::setExternalVsync(bool enabled)
{
    const uint32_t bit = __atomic_load_n(&fExternalIrqBit, __ATOMIC_ACQUIRE);
    if (!bit || !fPanel || !fDpuMdp) return;
    enabled = enabled && fDpuVblSource && __atomic_load_n(&gX1EExternalIrq, __ATOMIC_ACQUIRE) &&
              __atomic_load_n(&fPanel->fDpuIrqActive, __ATOMIC_ACQUIRE);
    if (enabled) {
        fDpuMdp[0x18u / 4u] = bit;
        __atomic_store_n(&fDpuIrqTripped, false, __ATOMIC_RELEASE);
        __atomic_store_n(&fDpuIrqActive, true, __ATOMIC_RELEASE);
        fDpuMdp[0x10u / 4u] |= bit;
    } else {
        fDpuMdp[0x10u / 4u] &= ~bit;
        __atomic_store_n(&fDpuIrqActive, false, __ATOMIC_RELEASE);
    }
    __asm__ volatile("dsb sy" ::: "memory");
    setProperty("X1EDpuIrqEnabled", enabled);
}

IOReturn XnuDisplay::externalLinkGated(OSObject *owner, void *state, void *, void *, void *)
{
    auto *display = static_cast<XnuDisplay *>(owner);
    auto *link = static_cast<x1e_typec_dp::Dp0State *>(state);
    if (!display->fPanel) return kIOReturnBadArgument;
    if (!link) {
        __atomic_store_n(&display->fExternalOnline, 0u, __ATOMIC_RELEASE);
        display->setExternalVsync(false);
        __atomic_store_n(&display->fExternalIrqBit, 0u, __ATOMIC_RELEASE);
        display->fDpuPll = false;
        display->hotPlug_notify(0);
        display->setProperty("X1EExternalOnline", false);
        display->setProperty("X1EExternalFetch", false);
        return kIOReturnSuccess;
    }
    const auto &mode = link->mode;
    const uint32_t total = uint32_t(mode.htotal) * mode.vtotal;
    if (!total || !x1e_typec_dp::externalModeFits(mode, link->linkMbps, link->linkLanes) ||
        !(link->activeOptions & x1e_typec_dp::kMirOptDualFetch)) return kIOReturnBadArgument;
    display->fDpuIntfOff = link->hardware().intfBase();
    const bool rates = __atomic_load_n(&gX1EExternalRates, __ATOMIC_ACQUIRE);
    display->fExternalTimings.build(mode, link->edid, link->edidLen, rates ? link->linkMbps : 0u, link->linkLanes);
    display->setExternalPanel(*link);
    display->setExternalTiming(mode);
    display->fHostMaxHz = display->fRefreshHz;
    if (!display->createDisplayAttributes()) return kIOReturnError;
    uint8_t pubEdid[x1e_typec_dp::kMaxEdidBlocks * 128u];
    const uint32_t pubEdidLen = x1e_typec_dp::buildConsistentEdid(link->edid, link->edidLen, pubEdid, sizeof(pubEdid));
    if (pubEdidLen) display->setProperty("IODisplayEDID", pubEdid, pubEdidLen);
    display->setProperty("X1EExternalOnline", true);
    __atomic_store_n(&display->fExternalOnline, 1u, __ATOMIC_RELEASE);
    __atomic_store_n(&display->fExternalIrqBit, link->hardware().underrun << 1u, __ATOMIC_RELEASE);
    display->setExternalVsync(true);
    display->scheduleNextVBL();
    display->hotPlug_notify(1);
    IOLog("X1EExternal: hotplug port=%u %ux%u rate=%u timings=%u sink=%s\n", link->portIndex, mode.hdisplay,
          mode.vdisplay, display->fRefreshHz, display->fTimingCount,
          display->fExternalId.mfg[0] ? display->fExternalId.name : "CYS");
    return kIOReturnSuccess;
}

// Panel size and identity follow the sink. The head is offline here, so neither the copy thread nor the cursor uses them.
void XnuDisplay::setExternalPanel(const x1e_typec_dp::Dp0State &link)
{
    if (x1e_typec_dp::isCysPanel(link.edidSum) ||
        !x1e_typec_dp::externalIdentity(link.edid, link.edidLen, fExternalId)) fExternalId = {};
    IOLockLock(fScanoutLock);
    fVideo.v_width = fRenderWidth = fPanelWidth = link.mode.hdisplay;
    fVideo.v_height = fRenderHeight = fPanelHeight = link.mode.vdisplay;
    fVideo.v_rowBytes = fRenderWidth * 4u;
    fExternalWidth = fExternalHeight = 0;
    fDpuScaledW = fDpuScaledH = 0;
    IOLockUnlock(fScanoutLock);
}

void XnuDisplay::setExternalTiming(const x1e_typec_dp::VideoMode &mode)
{
    fDpuVTotal = mode.vtotal;
    fDpuVStart = mode.vtotal - mode.vdisplay;
    fDpuMilliHz = x1e_typec_dp::modeMilliHz(mode);
    __atomic_store_n(&fExternalPclkKhz, mode.pclkKhz, __ATOMIC_RELEASE);
    __atomic_store_n(&fExternalFast, x1e_typec_dp::externalIsFast(mode), __ATOMIC_RELEASE);
    fRefreshHz = (fDpuMilliHz + 500u) / 1000u;
    fDpuPll = true;
    fVBLDue = fPrevVblTs = fLastVSyncStamp = 0;
    fPeriodEst.reset();
    setProperty("X1EExternalHz", fRefreshHz, 32);
    setProperty("X1EDpuPanelMilliHz", fDpuMilliHz, 32);
}

IOReturn XnuDisplay::switchExternalMode(const x1e_typec_dp::VideoMode &target)
{
    using namespace x1e_typec_dp;
    auto *link = __atomic_load_n(&gDp0State, __ATOMIC_ACQUIRE);
    if (!link || !fPanel || !__atomic_load_n(&fExternalOnline, __ATOMIC_ACQUIRE) ||
        !__atomic_load_n(&gX1EExternalRates, __ATOMIC_ACQUIRE)) return kIOReturnOffline;
    if (!IOLockTryLock(link->lock)) return kIOReturnBusy;
    auto connected = [&]() {
        return link->pipeActive && link->linkTrained && link->linkMbps >= 1620u && link->linkLanes >= 1u &&
               link->activeOptions == (kDesktopOptions | kMirOptDualFetch) &&
               gX1EDpConnectors.candidate() == link->portIndex &&
               gX1EDpConnectors.changes() == link->generation &&
               desktopPort(gX1EDpConnectors.info(link->portIndex));
    };
    if (!connected() || fDpuIntfOff != link->hardware().intfBase() ||
        !externalModeFits(target, link->linkMbps, link->linkLanes)) {
        IOLockUnlock(link->lock);
        return kIOReturnOffline;
    }
    if (!gX1EWdogLock || !IOLockTryLock(gX1EWdogLock)) {
        IOLockUnlock(link->lock);
        return kIOReturnBusy;
    }
    const bool ownTimer = !__atomic_load_n(&gX1EHwWdogState, __ATOMIC_ACQUIRE);
    if (ownTimer && x1eSetHardwareWatchdogLocked(1)) {
        IOLockUnlock(gX1EWdogLock);
        IOLockUnlock(link->lock);
        return kIOReturnNotReady;
    }
    const auto &hardware = link->hardware();
    const VideoMode previous = link->mode;
    uint32_t activeLmW = previous.hdisplay;
    uint32_t activeLmH = previous.vdisplay;
    const uint32_t counter = (fDpuIntfOff + x1e_typec_dp::kIntfFrameCount) / 4u;
    setExternalVsync(false);
    fVBL->cancelTimeout();
    IOLockLock(fDpuCtlLock);
    __atomic_fetch_or(&gX1EDp0Mirror, kRetiming, __ATOMIC_RELEASE);
    const uint32_t vigSrcReg = fDpuMdp[(kMdpVig2 + kSsppSrcSize) / 4u];
    const uint32_t mappedSrcW = fExternalWidth ? fExternalWidth : ((vigSrcReg & 0xFFFFu) * 2u);
    const uint32_t mappedSrcH = fExternalHeight ? fExternalHeight : (vigSrcReg >> 16);
    uint32_t activeSrcW = mappedSrcW;
    uint32_t activeSrcH = mappedSrcH;
    IOLockUnlock(fDpuCtlLock);

    auto apply = [&](const VideoMode &want) {
        if (!connected()) return false;
        const uint32_t wantHz = (modeMilliHz(want) + 500u) / 1000u;
        dp0WriteStateCtrl(hardware, 0x100u);
        IOSleep(32);
        dp0WriteStateCtrl(hardware, 0u);
        IOLockLock(fDpuCtlLock);
        dpuMirrorDisable(fDpuMdp, hardware);
        IOLockUnlock(fDpuCtlLock);
        IOSleep(40);
        char clock[96] = {}, health[96] = {};
        if (!connected() || ctrlDp0ModeLocked(link, want) ||
            dp0PrepDpuSourceLocked(link, clock, sizeof(clock), link->activeOptions) || !connected()) return false;
        dp0WriteStateCtrl(hardware, kDpStateSendVideo);
        uint32_t extraFlush = 0u;
        IOLockLock(fDpuCtlLock);
        if (link->linkMbps == 8100u) dpuExternalDither(fDpuMdp, link->bpp == 18u);
        uint32_t wantSrcW = mappedSrcW, wantSrcH = mappedSrcH;
        const bool fitDirect = dpuExternalSourceFits(wantSrcW, wantSrcH, link->mode.hdisplay, link->mode.vdisplay) &&
                               (!externalIsFast(link->mode) ||
                                dpuFastSourceFits(wantSrcW, wantSrcH, link->mode.hdisplay, link->mode.vdisplay,
                                                  link->mode.pclkKhz));
        if (!fitDirect) {
            wantSrcW = (wantSrcW < link->mode.hdisplay ? wantSrcW : link->mode.hdisplay) & ~1u;
            wantSrcH = (wantSrcH < link->mode.vdisplay ? wantSrcH : link->mode.vdisplay);
        }
        const bool lmChanged  = (link->mode.hdisplay != activeLmW || link->mode.vdisplay != activeLmH);
        const bool srcChanged = (wantSrcW != activeSrcW || wantSrcH != activeSrcH);
        if (lmChanged || srcChanged) {
            if (lmChanged) {
                dpuExternalCursorLayer(fDpuMdp, link->activeOptions, false);
                const uint32_t lmSize = (uint32_t(link->mode.vdisplay) << 16) | (link->mode.hdisplay / 2u);
                fDpuMdp[(kMdpLm2 + kLmOutSize) / 4u] = lmSize;
                fDpuMdp[(kMdpLm3 + kLmOutSize) / 4u] = lmSize;
            }
            if (wantSrcW >= 640u && wantSrcH >= 400u &&
                dpuExternalGeometry(fDpuMdp, link->activeOptions, wantSrcW, wantSrcH,
                                    link->mode.hdisplay, link->mode.vdisplay)) {
                activeSrcW = wantSrcW;
                activeSrcH = wantSrcH;
            }
            activeLmW = link->mode.hdisplay;
            activeLmH = link->mode.vdisplay;
            /* Preserve CTL_CONTROL + DMA_1 cursor unstage flush alongside VIG2/3 + LM2/3. */
            extraFlush = mirrorPipeFlush(link->activeOptions) | kCtlFlushControl | kCtlFlushLm2 | (1u << 9) | (1u << 12);
        }
        dpuRetiming(fDpuMdp, link->mode, hardware, extraFlush);
        __asm__ volatile("dsb sy" ::: "memory");
        IOLockUnlock(fDpuCtlLock);
        link->desktopPrepared = false;
        link->streamReady = true;
        const uint32_t settleMs = (wantHz >= 24u && wantHz < 30u) ? (1000u / wantHz + 8u) : 38u;
        IOSleep(settleMs);
        fDpuMdp[kMdpIntrClear / 4u] = hardware.underrun;
        const uint32_t startFrame = fDpuMdp[counter];
        const uint64_t start = mach_absolute_time();
        IOSleep(125);
        const uint32_t frames = fDpuMdp[counter] - startFrame;
        uint64_t elapsed = 0;
        absolutetime_to_nanoseconds(mach_absolute_time() - start, &elapsed);
        const bool healthy = connected() && dp0HealthString(health, sizeof(health), link->linkLanes, hardware);
        const uint32_t underrun = fDpuMdp[kMdpIntrStatus / 4u] & hardware.underrun;
        const uint32_t flush = fDpuMdp[(kMdpCtl1 + kCtlFlush) / 4u] & (kCtlFlushIntf | kCtlFlushPeriph | extraFlush);
        const bool pixels = fDpuMdp[(fDpuIntfOff + 0x180u) / 4u] & fDpuMdp[(kMdpLm2 + 0x310u) / 4u] & 0x200u;
        const bool valid = healthy && !underrun && !flush && pixels &&
                           fDpuMdp[(fDpuIntfOff + kIntfTimingEn) / 4u] && !(fDpuCb[0x58u / 4u] & kDpuSmmuFaultMask) &&
                           validFrameSample(frames, elapsed, wantHz) && connected();
        snprintf(link->status, sizeof(link->status),
                 "extend %s port=%u intf=%u %ux%u@%uHz bpp=%u pclk=%u frames=%u elapsedUs=%llu under=%u flush=%x pixels=%u %s %s",
                 valid ? "on" : "failed", link->portIndex, hardware.intf, link->mode.hdisplay, link->mode.vdisplay,
                 wantHz, link->bpp, link->mode.pclkKhz, frames, (unsigned long long)(elapsed / 1000u),
                 underrun, flush, pixels, health, clock);
        IOLog("X1EExternal: %s\n", link->status);
        return valid;
    };
    const bool changed = apply(target);
    if (changed || apply(previous)) {
        IOLockLock(fScanoutLock);
        fVideo.v_width = fRenderWidth = fPanelWidth = link->mode.hdisplay;
        fVideo.v_height = fRenderHeight = fPanelHeight = link->mode.vdisplay;
        fVideo.v_rowBytes = fRenderWidth * 4u;
        fDpuScaledW = fDpuScaledH = 0u;
        fHwGlyphSrcW = fHwGlyphSrcH = 0u;
        IOLockUnlock(fScanoutLock);
        setExternalTiming(link->mode);
        IOLockLock(fDpuCtlLock);
        fExternalWidth = fExternalHeight = 0u;
        __atomic_fetch_and(&gX1EDp0Mirror, ~kRetiming, __ATOMIC_RELEASE);
        IOLockUnlock(fDpuCtlLock);
        setExternalVsync(true);
        flushSwapInfoRing_gated();
        iomfbSetDisplayRefreshProperties(this);
    } else {
        fDpuPll = false;
        __atomic_add_fetch(&gX1EDpRecoveries, 1u, __ATOMIC_RELEASE);
        IOLog("X1EExternal: mode %ux%u@%u failed, requesting guarded reconnect\n",
              target.hdisplay, target.vdisplay, (modeMilliHz(target) + 500u) / 1000u);
    }
    scheduleNextVBL();
    int disarmError = 0;
    if (ownTimer) {
        for (unsigned attempt = 0; attempt < 3u; ++attempt) {
            if (attempt) IOSleep(1);
            disarmError = x1eSetHardwareWatchdogLocked(0);
            if (!disarmError) break;
        }
        if (disarmError) {
            const size_t used = strlen(link->status);
            snprintf(link->status + used, sizeof(link->status) - used, " watchdog_disarm_error=%d", disarmError);
            IOLog("X1EExternal: hardware watchdog disarm failed after 3 attempts, error=%d\n", disarmError);
        }
    }
    fPanel->setProperty("X1EDp0Status", link->status);
    IOLockUnlock(gX1EWdogLock);
    IOLockUnlock(link->lock);
    return changed && !disarmError ? kIOReturnSuccess : kIOReturnIOError;
}

bool XnuDisplay::flipExternalLocked(uint32_t iova, uint32_t stride, uint32_t fmt, uint32_t unpack,
                                    uint32_t width, uint32_t height)
{
    using namespace x1e_typec_dp;
    const uint32_t options = __atomic_load_n(&gX1EDp0Mirror, __ATOMIC_ACQUIRE);
    if (!__atomic_load_n(&fExternalOnline, __ATOMIC_ACQUIRE) || !options || (options & kRetiming) || !fPanel->fDpuSmmuReady)
        return false;
    if (!(options & kIndependentFetch) || width != fExternalWidth || height != fExternalHeight) {
        if (__atomic_load_n(&fExternalFast, __ATOMIC_ACQUIRE) &&
            !dpuFastSourceFits(width, height, uint32_t(fVideo.v_width), uint32_t(fVideo.v_height),
                               __atomic_load_n(&fExternalPclkKhz, __ATOMIC_ACQUIRE))) return false;
        if (!dpuExternalGeometry(fDpuMdp, options, width, height, uint32_t(fVideo.v_width),
                                 uint32_t(fVideo.v_height))) return false;
        fExternalWidth = width;
        fExternalHeight = height;
        dpuExternalCursorLayer(fDpuMdp, options, false);
    }
    programVig01LinearLocked(iova, stride, fmt, unpack);
    __asm__ volatile("dsb sy" ::: "memory");
    fDpuMdp[(kMdpCtl1 + kCtlFlush) / 4u] = mirrorPipeFlush(options);
    __asm__ volatile("dsb sy" ::: "memory");
    __atomic_store_n(&gX1EDp0Mirror, options | kIndependentFetch, __ATOMIC_RELEASE);
    return true;
}
