/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Minimal MAJOR.MINOR.PATCH version parser and comparator for GitHub release tags. */
#ifndef YOGA_MENUBAR_VERSION_H
#define YOGA_MENUBAR_VERSION_H

#include <stdbool.h>
#include <stdint.h>

static inline bool yoga_version_parse(const char *s, uint32_t out[3]) {
    if (!s || !out) return false;
    if (*s == 'v' || *s == 'V') ++s;
    for (int i = 0; i < 3; ++i) {
        if (*s < '0' || *s > '9') return false;
        uint64_t v = 0;
        while (*s >= '0' && *s <= '9') {
            v = v * 10u + (uint64_t)(*s++ - '0');
            if (v > UINT32_MAX) return false;
        }
        out[i] = (uint32_t)v;
        if (i < 2 && *s++ != '.') return false;
    }
    return *s == '\0';
}

static inline int yoga_version_compare_strings(const char *a, const char *b, bool *ok) {
    uint32_t va[3], vb[3];
    if (!yoga_version_parse(a, va) || !yoga_version_parse(b, vb)) {
        if (ok) *ok = false;
        return 0;
    }
    if (ok) *ok = true;
    for (int i = 0; i < 3; ++i) {
        if (va[i] != vb[i]) return va[i] < vb[i] ? -1 : 1;
    }
    return 0;
}

#endif /* YOGA_MENUBAR_VERSION_H */
