// SPDX-License-Identifier: MIT
// OpenGL windows: which window surface of which process has which two picture buffers. Adapted from UniXNU/Adreno740
// (NativeAdrenoPublish.cpp, "OpenGL-over-Metal surface broker"), Copyright (c) 2026 NativeAdreno contributors, MIT License.
// No locking and no release() in here: the caller holds the lock and drops the returned objects after it.
#pragma once
#include <stdint.h>

namespace x1e_gl {
enum { kMax = 64, kMaxPerTask = 16 };
enum Status { kOk = 0, kNotFound, kFull, kClosed, kNoSurface };
template <typename Obj> struct Table {
    struct Entry {
        bool used, registered;
        const void *task, *broker;
        uint32_t sid, width, height, flags, refs;
        uint64_t mode, gen;
        Obj *buf[2];
    } e[kMax];
    uint64_t nextGen;
    struct Client { const void *task; uint32_t sid; bool broker, closed; };
    struct Drop { Obj *o[kMax * 2]; uint32_t n; void add(Obj *p) { if (p) o[n++] = p; } };

    Entry *find(const void *task, uint32_t sid, bool create) {
        Entry *slot = nullptr;
        uint32_t mine = 0;
        for (Entry &x : e) {
            if (!x.used) { if (!slot) slot = &x; continue; }
            if (x.task != task) continue;
            if (x.sid == sid) return &x;
            mine++;
        }
        if (!create || !slot || mine >= kMaxPerTask) return nullptr;
        *slot = Entry{};
        slot->used = true; slot->task = task; slot->sid = sid;
        return slot;
    }
    void unref(const void *task, uint32_t sid) {
        Entry *x = sid ? find(task, sid, false) : nullptr;
        if (!x) return;
        if (x->refs) x->refs--;
        if (!x->refs && !x->registered) *x = Entry{};
    }
    void unregister(Entry &x, Drop &d) {
        d.add(x.buf[0]); d.add(x.buf[1]);
        x.buf[0] = x.buf[1] = nullptr;
        x.registered = false; x.gen = x.mode = 0; x.broker = nullptr;
        if (!x.refs) x = Entry{};
    }
    // The window side names its surface. The new entry is found first, so a full table never loses the old one
    Status setId(Client &c, uint32_t sid, uint32_t flags) {
        if (c.closed) return kClosed;
        if (c.sid == sid) { Entry *x = find(c.task, sid, false); if (x) x->flags = flags; return x ? kOk : kNotFound; }
        Entry *x = find(c.task, sid, true);
        if (!x) return kFull;
        x->refs++; x->flags = flags;
        const uint32_t was = c.sid;
        c.sid = sid;
        unref(c.task, was);
        return kOk;
    }
    Status shape(Client &c, int w, int h) {
        if (c.closed) return kClosed;
        if (!c.sid) return kNoSurface;
        Entry *x = w > 0 && h > 0 ? find(c.task, c.sid, false) : nullptr;
        if (x) { x->width = (uint32_t)w; x->height = (uint32_t)h; }
        return kOk;
    }
    Status buffer(Client &c, uint32_t i, Obj **o) { // valid only under the lock, retain it there
        if (c.closed) return kClosed;
        Entry *x = c.sid && i < 2u ? find(c.task, c.sid, false) : nullptr;
        if (!x || !x->registered || !x->buf[i]) return kNotFound;
        *o = x->buf[i];
        return kOk;
    }
    // The drawing side registers its two buffers. On kOk they belong to the table
    Status reg(Client &c, uint32_t sid, Obj *a, Obj *b, uint64_t mode, uint64_t *gen, Drop &d) {
        if (c.closed) return kClosed;
        Entry *x = find(c.task, sid, true);
        if (!x) return kFull;
        d.add(x->buf[0]); d.add(x->buf[1]);
        x->buf[0] = a; x->buf[1] = b;
        x->registered = true; x->broker = &c; x->mode = mode; c.broker = true;
        if (!++nextGen) nextGen = 1;
        *gen = x->gen = nextGen;
        return kOk;
    }
    void unreg(Client &c, uint32_t sid, uint64_t gen, Drop &d) {
        Entry *x = find(c.task, sid, false);
        if (x && x->registered && x->gen == gen) unregister(*x, d);
    }
    void close(Client &c, Drop &d) {
        if (c.closed) return;
        c.closed = true;
        const uint32_t sid = c.sid;
        c.sid = 0;
        unref(c.task, sid);
        if (c.broker) for (Entry &x : e) if (x.used && x.task == c.task && x.broker == &c) unregister(x, d);
    }
};
} // namespace x1e_gl
