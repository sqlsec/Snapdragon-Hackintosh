/* SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 * X1EDisplayGeometry.h — single source of truth for X1E DPU scanout geometry.
 *
 * Pure, host-testable math shared by the internal panel, the DPU mirror path and
 * the independent external head: source surface -> output timing fit (no crop),
 * QSEED scaler phase, dual-pipe split, cursor coordinate mapping/hit-test and
 * display-role bookkeeping. No SM8750 register or timing constants are used.
 */
#pragma once

#include <stdint.h>

namespace x1e_display_geometry {

/* Bounds match the measured X1E DPU limits used by X1ETypecDp.h's external
 * path: two mixers of at most 2560 pixels each (wide bus), the highest
 * measured pixel clock (2560x1600@144, 644.29 MHz) and a 5120x3200 source
 * canvas. */
static constexpr uint32_t kMaxSourceWidth = 5120u;
static constexpr uint32_t kMaxSourceHeight = 3200u;
static constexpr uint32_t kMaxOutputWidth = 5120u;
static constexpr uint32_t kMaxOutputHeight = 2560u;
static constexpr uint32_t kMinExternalWidth = 640u;
static constexpr uint32_t kMaxExternalWidth = 5120u;
static constexpr uint32_t kMinExternalHeight = 480u;
static constexpr uint32_t kMaxExternalHeight = 2560u;
static constexpr uint32_t kMinSurfaceWidth = 640u;
static constexpr uint32_t kMaxSurfaceWidth = 5120u;
static constexpr uint32_t kMinSurfaceHeight = 400u;
static constexpr uint32_t kMaxSurfaceHeight = 3200u;

enum Error : uint32_t {
    kOk = 0u,
    kInvalidInput = 1u,
    kExceedsBounds = 2u,
    kUnsupportedScale = 3u,
};

struct Rect {
    uint32_t x = 0, y = 0, w = 0, h = 0;
};

struct Geometry {
    bool ok = false;
    uint32_t srcW = 0, srcH = 0, outW = 0, outH = 0;
    Rect src{};          // full source fetch rectangle (never cropped)
    Rect dst{};          // aspect-fit destination rectangle in output timing pixels
    bool scaled = false;
    bool letterbox = false;
    uint32_t borderLeft = 0, borderRight = 0, borderTop = 0, borderBottom = 0;
    uint32_t phaseX = 0, phaseY = 0;   // QSEED 21-bit phase step (source << 21 / target)
};

struct DualLayout {
    bool ok = false;
    uint32_t pipes = 0;
    Rect src[2]{};
    Rect dst[2]{};
    uint32_t imgW = 0, imgH = 0;
    uint32_t phaseX = 0, phaseY = 0;
};

static inline bool validExternalTiming(uint32_t w, uint32_t h)
{
    return w >= kMinExternalWidth && w <= kMaxExternalWidth && !(w & 1u) &&
           h >= kMinExternalHeight && h <= kMaxExternalHeight;
}

static inline bool validExternalSurface(uint32_t w, uint32_t h)
{
    return w >= kMinSurfaceWidth && w <= kMaxSurfaceWidth && !(w & 1u) &&
           h >= kMinSurfaceHeight && h <= kMaxSurfaceHeight;
}

static inline uint32_t scalePhase(uint32_t source, uint32_t target)
{
    if (!source || !target) return 0u;
    const uint64_t step = (static_cast<uint64_t>(source) << 21) / target;
    return step > 0xFFFFFFFFu ? 0xFFFFFFFFu : static_cast<uint32_t>(step);
}

/* Aspect-fit the full source into outW x outH, centred and two-pixel aligned.
 * There is no crop and no hidden fallback: if upscaling is required and
 * allowUpscale is false the caller gets kUnsupportedScale and must publish a
 * mode that matches the scanout instead of silently displaying a smaller image. */
static inline Error computeFit(uint32_t srcW, uint32_t srcH, uint32_t outW, uint32_t outH,
                               bool allowUpscale, bool requireEvenDest, Geometry &g)
{
    g = Geometry{};
    if (!srcW || !srcH || !outW || !outH || (outW & 1u) ||
        srcW > kMaxSourceWidth || srcH > kMaxSourceHeight ||
        outW > kMaxOutputWidth || outH > kMaxOutputHeight)
        return kInvalidInput;
    g.srcW = srcW; g.srcH = srcH; g.outW = outW; g.outH = outH;
    if (srcW == outW && srcH == outH) {
        g.ok = true;
        g.src = {0u, 0u, srcW, srcH};
        g.dst = {0u, 0u, outW, outH};
        g.phaseX = scalePhase(srcW, outW);
        g.phaseY = scalePhase(srcH, outH);
        return kOk;
    }
    uint32_t w = 0u, h = 0u;
    if (static_cast<uint64_t>(srcW) * outH <= static_cast<uint64_t>(srcH) * outW) {
        h = outH;
        w = static_cast<uint32_t>(static_cast<uint64_t>(srcW) * outH / srcH);
    } else {
        w = outW;
        h = static_cast<uint32_t>(static_cast<uint64_t>(srcH) * outW / srcW);
    }
    if (!w || !h) return kInvalidInput;
    if (!allowUpscale && (w > srcW || h > srcH)) return kUnsupportedScale;
    if (requireEvenDest) {
        w &= ~1u;
        h &= ~1u;
    }
    if (!w || !h || w > outW || h > outH) return kInvalidInput;
    const uint32_t x = ((outW - w) / 2u) & ~1u;
    const uint32_t y = ((outH - h) / 2u) & ~1u;
    if (x + w > outW || y + h > outH) return kInvalidInput;
    g.ok = true;
    g.src = {0u, 0u, srcW, srcH};
    g.dst = {x, y, w, h};
    g.scaled = (w != srcW || h != srcH);
    g.letterbox = (w != outW || h != outH);
    g.borderLeft = x;
    g.borderRight = outW - x - w;
    g.borderTop = y;
    g.borderBottom = outH - y - h;
    g.phaseX = scalePhase(srcW, w);
    g.phaseY = scalePhase(srcH, h);
    return kOk;
}

/* Split a fit geometry across one or two DPU pipes (dual fetch halves both the
 * source and the destination width, matching VIG_2/VIG_3 in dpuMirrorEnable). */
static inline bool splitDual(const Geometry &g, bool dual, DualLayout &out)
{
    out = DualLayout{};
    if (!g.ok) return false;
    const uint32_t pipes = dual ? 2u : 1u;
    if (dual && ((g.srcW & 1u) || (g.dst.w & 1u) || g.srcW < 2u || g.dst.w < 2u)) return false;
    for (uint32_t i = 0; i < pipes; ++i) {
        const uint32_t sw = g.srcW / pipes;
        const uint32_t dw = g.dst.w / pipes;
        out.src[i] = {g.src.x + i * sw, g.src.y, sw, g.src.h};
        out.dst[i] = {g.dst.x + i * dw, g.dst.y, dw, g.dst.h};
    }
    out.ok = true;
    out.pipes = pipes;
    out.imgW = g.srcW;
    out.imgH = g.srcH;
    out.phaseX = g.phaseX;
    out.phaseY = g.phaseY;
    return true;
}

/* Cursor mapping uses the same Geometry as frame fetch. Coordinates are source
 * pixels for x/y within the full source; the result is in output timing pixels. */
struct CursorMap {
    bool ok = false;
    uint32_t dstX = 0, dstY = 0;
    uint32_t phaseX = 0, phaseY = 0;
};

static inline CursorMap mapCursor(const Geometry &g, int32_t srcX, int32_t srcY)
{
    CursorMap m{};
    if (!g.ok) return m;
    const int64_t dx = static_cast<int64_t>(g.dst.x) +
        (srcX <= 0 ? 0 : (static_cast<int64_t>(srcX) * static_cast<int64_t>(g.dst.w)) / static_cast<int64_t>(g.srcW));
    const int64_t dy = static_cast<int64_t>(g.dst.y) +
        (srcY <= 0 ? 0 : (static_cast<int64_t>(srcY) * static_cast<int64_t>(g.dst.h)) / static_cast<int64_t>(g.srcH));
    m.ok = true;
    m.dstX = static_cast<uint32_t>(dx < 0 ? 0 : dx);
    m.dstY = static_cast<uint32_t>(dy < 0 ? 0 : dy);
    m.phaseX = g.phaseX;
    m.phaseY = g.phaseY;
    return m;
}

/* Inverse of the scanout mapping for hit-test verification: a click inside a
 * letterbox border is not part of the displayed source image. */
static inline bool hitTest(const Geometry &g, int32_t outX, int32_t outY,
                           int32_t &srcX, int32_t &srcY, bool &letterboxHit)
{
    letterboxHit = false;
    if (!g.ok || outX < 0 || outY < 0 ||
        outX >= static_cast<int32_t>(g.outW) || outY >= static_cast<int32_t>(g.outH))
        return false;
    const uint32_t relX = static_cast<uint32_t>(outX) - g.dst.x;
    const uint32_t relY = static_cast<uint32_t>(outY) - g.dst.y;
    if (outX < static_cast<int32_t>(g.dst.x) || outY < static_cast<int32_t>(g.dst.y) ||
        relX >= g.dst.w || relY >= g.dst.h) {
        letterboxHit = true;
        return false;
    }
    srcX = static_cast<int32_t>(static_cast<uint64_t>(relX) * g.srcW / g.dst.w);
    srcY = static_cast<int32_t>(static_cast<uint64_t>(relY) * g.srcH / g.dst.h);
    return true;
}

/* Role bookkeeping for the internal panel plus at most one external head. */
struct RoleTracker {
    uint32_t internalHeads = 1u;
    uint32_t externalHeads = 0u;
    uint32_t onlineExternalHeads = 0u;
    bool mirrorActive = false;
};

static inline bool roleAttachExternal(RoleTracker &t, bool mirror)
{
    if (t.externalHeads != 0u) return false;   // never register a duplicate head
    t.externalHeads = 1u;
    t.onlineExternalHeads = 1u;
    t.mirrorActive = mirror;
    return true;
}

static inline bool roleDetachExternal(RoleTracker &t)
{
    if (t.externalHeads == 0u) return false;   // idempotent unplug
    t.externalHeads = 0u;
    t.onlineExternalHeads = 0u;
    t.mirrorActive = false;
    return true;
}

static inline bool roleSetMirror(RoleTracker &t, bool mirror)
{
    if (!t.onlineExternalHeads) return false;
    t.mirrorActive = mirror;
    return true;
}

static inline uint32_t roleDisplayCount(const RoleTracker &t)
{
    return t.internalHeads + t.onlineExternalHeads;
}

} // namespace x1e_display_geometry
