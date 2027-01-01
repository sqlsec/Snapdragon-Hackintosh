#pragma once
#include <stdint.h>
#include "hid-ptp.h"

struct X1EClickpad {
    uint32_t pressed = 0;
    uint32_t forwarded = 0;
    bool separate = false;

    template <typename Dispatch>
    uint32_t frame(uint32_t physical, uint32_t fingers, bool enabled, Dispatch dispatch)
    {
        if (!pressed && physical)
            separate = enabled;
        if (!separate) {
            pressed = physical;
            return physical;
        }
        if (physical != pressed) {
            forwarded = physical == 1 && fingers >= 2 ? 2 : physical;
            dispatch(forwarded);
            pressed = physical;
        }
        if (!physical)
            separate = false;
        return 0;
    }

    template <typename Dispatch>
    void reset(Dispatch dispatch)
    {
        if (forwarded)
            dispatch(0);
        *this = {};
    }
};

/*
 * Bottom-edge clickpad zone filter:
 * Contacts landing in the bottom `bottomPct` percent of [y_min, y_max] (PTP Y
 * grows downward, so bottom edge is near y_max) are held out of Apple's MT2
 * contact stream and excluded from X1EClickpad's secondary-click finger count
 * until they either cross above the zone boundary or (when moveUm > 0) move
 * at least moveUm micrometres (Chebyshev distance) from their landing point.
 * Contacts that land above the zone stay tracked even if dragged into it.
 */
struct X1EBottomZone {
    static constexpr uint32_t kMaxContacts = HID_PTP_MAX_CONTACTS;
    static constexpr uint32_t kMaxPct = 50u;
    static constexpr uint32_t kMaxMoveUm = 15000u;
    static constexpr uint32_t kJumpUm = HID_PTP_JUMP_UM;

    struct Slot {
        bool used = false;
        bool seen = false;
        bool lifting = false;
        bool promoted = false;
        uint32_t id = 0;
        int32_t x0 = 0;
        int32_t y0 = 0;
    };

    Slot slots[kMaxContacts];

    void reset()
    {
        *this = {};
    }

    static bool validLayout(const struct hid_ptp_layout &layout)
    {
        return layout.x_max > layout.x_min && layout.y_max > layout.y_min &&
               layout.width_um > 0u && layout.height_um > 0u;
    }

    static uint32_t distanceUm(const struct hid_ptp_layout &layout, int32_t x0, int32_t y0, int32_t x1, int32_t y1)
    {
        const uint64_t xr = uint64_t(int64_t(layout.x_max) - layout.x_min);
        const uint64_t yr = uint64_t(int64_t(layout.y_max) - layout.y_min);
        uint64_t dx = x1 >= x0 ? uint64_t(int64_t(x1) - x0) : uint64_t(int64_t(x0) - x1);
        uint64_t dy = y1 >= y0 ? uint64_t(int64_t(y1) - y0) : uint64_t(int64_t(y0) - y1);
        if (dx > xr)
            dx = xr;
        if (dy > yr)
            dy = yr;
        const uint64_t ux = (dx * layout.width_um) / xr;
        const uint64_t uy = (dy * layout.height_um) / yr;
        const uint64_t m = ux > uy ? ux : uy;
        return m > 0xffffffffu ? 0xffffffffu : uint32_t(m);
    }

    Slot *findSlot(uint32_t id)
    {
        for (uint32_t i = 0; i < kMaxContacts; ++i)
            if (slots[i].used && slots[i].id == id)
                return &slots[i];
        return nullptr;
    }

    Slot *allocSlot(const struct hid_ptp_contact *in, uint32_t count)
    {
        for (uint32_t i = 0; i < kMaxContacts; ++i)
            if (!slots[i].used)
                return &slots[i];
        // A complete frame can replace old IDs without sending explicit lifts.
        // Reuse only an absent ID, even if its slot has not been visited yet.
        for (auto &slot : slots) {
            uint32_t i = 0;
            while (i < count && in[i].id != slot.id)
                ++i;
            if (i == count)
                return &slot;
        }
        return nullptr;
    }

    uint32_t filter(const struct hid_ptp_layout &layout, const struct hid_ptp_contact *in, uint32_t inCount,
                    uint32_t bottomPct, uint32_t moveUm, struct hid_ptp_contact *out, uint32_t outCap,
                    uint32_t *outConfident)
    {
        uint32_t emitted = 0;
        uint32_t confident = 0;
        auto emit = [&](const struct hid_ptp_contact &c) {
            if (emitted < outCap) {
                out[emitted++] = c;
                if (c.tip && c.confident)
                    ++confident;
            }
        };

        if (bottomPct == 0u || !validLayout(layout)) {
            reset();
            for (uint32_t i = 0; in && i < inCount && i < outCap; ++i)
                emit(in[i]);
            if (outConfident)
                *outConfident = confident;
            return emitted;
        }
        if (bottomPct > kMaxPct)
            bottomPct = kMaxPct;
        if (moveUm > kMaxMoveUm)
            moveUm = kMaxMoveUm;

        const int64_t yRange = int64_t(layout.y_max) - layout.y_min;
        const int64_t zoneStartY = int64_t(layout.y_max) - (yRange * int64_t(bottomPct)) / 100;

        for (uint32_t i = 0; i < kMaxContacts; ++i) {
            slots[i].seen = false;
            slots[i].lifting = false;
        }

        for (uint32_t i = 0; in && i < inCount; ++i) {
            const struct hid_ptp_contact &c = in[i];
            Slot *s = findSlot(c.id);
            if (s && s->seen) {
                // hid_mt2_frame consumes only the first slot for this ID.
                // Retain the raw duplicate for diagnostics, never count it twice.
                if (s->promoted && emitted < outCap)
                    out[emitted++] = c;
                continue;
            }
            if (!c.tip) {
                if (s) {
                    s->seen = true;
                    s->lifting = true;
                    if (s->promoted)
                        emit(c);
                } else {
                    emit(c);
                }
                continue;
            }
            if (!s) {
                s = allocSlot(in, inCount);
                if (!s) {
                    emit(c); /* fail-open if all slots are occupied */
                    continue;
                }
                *s = {};
                s->used = true;
                s->seen = true;
                s->id = c.id;
                s->x0 = c.x;
                s->y0 = c.y;
                s->promoted = int64_t(c.y) < zoneStartY;
                if (s->promoted)
                    emit(c);
                continue;
            }
            s->seen = true;
            if (s->promoted) {
                emit(c);
                continue;
            }
            if (int64_t(c.y) < zoneStartY) {
                s->promoted = true;
                emit(c);
                continue;
            }
            const uint32_t distUm = distanceUm(layout, s->x0, s->y0, c.x, c.y);
            if (distUm > kJumpUm) {
                s->x0 = c.x;
                s->y0 = c.y;
                continue;
            }
            if (moveUm > 0u && distUm >= moveUm) {
                s->promoted = true;
                emit(c);
            }
        }

        for (uint32_t i = 0; i < kMaxContacts; ++i)
            if (slots[i].used && (!slots[i].seen || slots[i].lifting))
                slots[i] = {};

        if (outConfident)
            *outConfident = confident;
        return emitted;
    }
};
