// SPDX-License-Identifier: BSD-2-Clause-Patent
// X1E named-scan policy for hidden Wi-Fi networks (portable).
//
// An access point that hides its SSID does not answer a wildcard scan and does not put its name in beacons, so macOS
// only finds it when a scan request names it ("Join Other Network", or airportd's auto-join of a saved hidden network)
// and the radio sends a probe request carrying that name.  This header holds the request-name parsing, the "is the name
// already in the held scan list" test (hidden entries do not name anything) and the band/channel selection used for the
// active probe.  It has no kernel headers and is host-tested by test_wifi_name_scan.cpp.
//
// Adapted from the OnePlus Pad 2 Pro macOS port (Sm8750Wifi/WifiNameScan.h and WifiApple80211.h scanAskProbes,
// commits 4763145b/5b5d6019 for issue #188, BSD-2-Clause-Patent, Copyright (c) 2026 yzddmr6 and contributors),
// rewritten for the Ath12kWifi cfg80211/wpa_supplicant transport used on the Lenovo Yoga Slim 7x.
#ifndef X1E_WIFI_NAME_SCAN_H
#define X1E_WIFI_NAME_SCAN_H
#include "WifiScan.h"

#define X1E_WIFI_SCAN_NAMES_MAX 9u
#define X1E_WIFI_SSID_MAX 32u
#define X1E_WIFI_SCAN_FREQ_MAX SHENG_WIFI_SCAN_FREQUENCIES
// The bounded table of networks the system has joined (X1EApple80211.cpp keeps it; the supplicant frontend also
// persists it across boots).  Only names not probed during the retry interval are offered to a wildcard scan.
constexpr uint32_t X1E_WIFI_KNOWN_MAX = 16u;
constexpr uint64_t X1E_WIFI_KNOWN_PROBE_RETRY_MS = 15000u;
struct x1e_wifi_known_network {
    uint8_t length;
    uint8_t ssid[X1E_WIFI_SSID_MAX];
    uint64_t last_probe_ms;
};

// Channel flags, mirrored from nw_abi.h (X1EApple80211.cpp static_asserts the mirror).
#define X1E_WIFI_CHAN_DISABLED  (1u << 0)
#define X1E_WIFI_CHAN_NO_IR     (1u << 1)
#define X1E_WIFI_CHAN_RADAR     (1u << 2)
#define X1E_WIFI_CHAN_NO_20MHZ  (1u << 7)

struct x1e_wifi_scan_names {
    uint32_t count;
    uint8_t length[X1E_WIFI_SCAN_NAMES_MAX];
    uint8_t ssid[X1E_WIFI_SCAN_NAMES_MAX][X1E_WIFI_SSID_MAX];
};

static inline void x1e_wifi_scan_names_clear(struct x1e_wifi_scan_names *names)
{
    memset(names, 0, sizeof *names);
}

static inline bool x1e_wifi_scan_names_equal(const uint8_t *a, uint32_t alen, const uint8_t *b, uint32_t blen)
{
    if (alen != blen || alen > X1E_WIFI_SSID_MAX)
        return false;
    if (!alen)
        return true;
    return a && b && memcmp(a, b, alen) == 0;
}

// A held access point hides its name when the SSID element is empty or all zero bytes.  Such an entry never satisfies
// a named-scan request; a probe answer with the name then replaces the nameless entry in cfg80211's BSS list.
static inline bool x1e_wifi_scan_ssid_hidden(const uint8_t *ssid, uint32_t length)
{
    if (!ssid || !length || length > X1E_WIFI_SSID_MAX)
        return true;
    for (uint32_t i = 0; i < length; ++i)
        if (ssid[i])
            return false;
    return true;
}

static inline bool x1e_wifi_scan_names_contains(const struct x1e_wifi_scan_names *names, const uint8_t *ssid,
                                                uint32_t length)
{
    for (uint32_t i = 0; i < names->count; ++i)
        if (x1e_wifi_scan_names_equal(names->ssid[i], names->length[i], ssid, length))
            return true;
    return false;
}

// Add one requested name (duplicates are folded, a zero-length wildcard entry is not a name).  Returns true when added.
static inline bool x1e_wifi_scan_names_add(struct x1e_wifi_scan_names *names, const uint8_t *ssid, uint32_t length)
{
    if (!ssid || !length || length > X1E_WIFI_SSID_MAX || names->count >= X1E_WIFI_SCAN_NAMES_MAX)
        return false;
    if (x1e_wifi_scan_names_contains(names, ssid, length))
        return false;
    const uint32_t at = names->count++;
    names->length[at] = (uint8_t)length;
    memset(names->ssid[at], 0, X1E_WIFI_SSID_MAX);
    memcpy(names->ssid[at], ssid, length);
    return true;
}

// Convert the parsed SCAN_REQ_MULTIPLE entries: zero-length wildcard entries are ignored, at most nine names kept.
static inline void x1e_wifi_scan_names_from_multiple(const struct sheng_wifi_scan_multiple *multi,
                                                     struct x1e_wifi_scan_names *names)
{
    x1e_wifi_scan_names_clear(names);
    if (!multi)
        return;
    for (uint32_t k = 0; k < multi->named && k < SHENG_WIFI_SCAN_SSID_MAX; ++k)
        x1e_wifi_scan_names_add(names, multi->ssid[k], multi->length[k]);
}

static inline bool x1e_wifi_scan_names_from_single(const uint8_t *ssid, uint32_t length, struct x1e_wifi_scan_names *names)
{
    x1e_wifi_scan_names_clear(names);
    return x1e_wifi_scan_names_add(names, ssid, length);
}

// Append known networks whose retry interval has elapsed.  A wildcard scan carries no names of its own; a named scan
// must stay exactly what airportd asked for, so out->count must be zero on entry.  Returns the number appended.
static inline uint32_t x1e_wifi_scan_known_collect(struct x1e_wifi_scan_names *out,
                                                  const struct x1e_wifi_known_network *known, uint32_t count,
                                                  uint64_t now_ms, uint64_t retry_ms)
{
    if (!out || out->count || (!known && count))
        return 0;
    const uint32_t before = out->count;
    for (uint32_t i = 0; i < count && out->count < X1E_WIFI_SCAN_NAMES_MAX; ++i) {
        const struct x1e_wifi_known_network &k = known[i];
        if (k.last_probe_ms && now_ms >= k.last_probe_ms && now_ms - k.last_probe_ms < retry_ms)
            continue;
        x1e_wifi_scan_names_add(out, k.ssid, k.length);
    }
    return out->count - before;
}

// Remove every requested name that a held, visible (not hidden / all-zero) access point already advertises.
static inline bool x1e_wifi_scan_names_drop_visible(struct x1e_wifi_scan_names *names, const uint8_t *ssid,
                                                    uint32_t length)
{
    if (x1e_wifi_scan_ssid_hidden(ssid, length))
        return false;
    bool dropped = false;
    for (uint32_t i = 0; i < names->count;) {
        if (!x1e_wifi_scan_names_equal(names->ssid[i], names->length[i], ssid, length)) {
            ++i;
            continue;
        }
        for (uint32_t k = i + 1; k < names->count; ++k) {
            names->length[k - 1] = names->length[k];
            memcpy(names->ssid[k - 1], names->ssid[k], X1E_WIFI_SSID_MAX);
        }
        --names->count;
        memset(names->length + names->count, 0, sizeof names->length - names->count);
        memset(names->ssid[names->count], 0, (X1E_WIFI_SCAN_NAMES_MAX - names->count) * X1E_WIFI_SSID_MAX);
        dropped = true;
    }
    return dropped;
}

// Whether a channel can carry an active probe request.  Only the station's plain-data bands are used (5 GHz first, then
// 2.4 GHz, as the OnePlus name scan does); disabled, no-IR/radar, 6 GHz and 20 MHz-forbidden channels are left out.
static inline bool x1e_wifi_scan_channel_probe_ok(uint32_t freq_mhz, uint32_t flags, bool five_ghz)
{
    if (five_ghz) {
        if (freq_mhz < 4900u || freq_mhz >= 5925u)
            return false;
    } else {
        if (freq_mhz < 2400u || freq_mhz >= 2500u)
            return false;
    }
    return (flags & (X1E_WIFI_CHAN_DISABLED | X1E_WIFI_CHAN_NO_IR | X1E_WIFI_CHAN_RADAR | X1E_WIFI_CHAN_NO_20MHZ)) == 0u;
}

// Append the probe channel list for the two bands, in order, with duplicates removed.  `freq`/`flags` are parallel arrays
// (for example from nw_wifi_channels_get).  Returns the number of MHz values in out, at most max_out.
static inline uint32_t x1e_wifi_scan_probe_channels(const uint32_t *freq, const uint32_t *flags, size_t count,
                                                    uint32_t *out, uint32_t max_out)
{
    uint32_t n = 0;
    if (!freq || !flags || !out || !max_out)
        return 0;
    for (unsigned pass = 0; pass < 2; ++pass) {
        const bool five = pass == 0;
        for (size_t i = 0; i < count && n < max_out; ++i) {
            if (!x1e_wifi_scan_channel_probe_ok(freq[i], flags[i], five))
                continue;
            bool seen = false;
            for (uint32_t k = 0; k < n; ++k)
                seen = seen || out[k] == freq[i];
            if (!seen)
                out[n++] = freq[i];
        }
    }
    return n;
}

// Fallback when the hardware channel snapshot is not ready yet: keep only the two bands this policy may actively probe,
// in request order, with duplicates removed.  A 6 GHz or out-of-band request is never turned into an active probe here
// (the driver only claims named probing on 5 GHz and 2.4 GHz; regulatory active-channel flags are unavailable in this
// snapshot-less path, so the caller should prefer x1e_wifi_scan_probe_channels whenever the snapshot exists).
static inline uint32_t x1e_wifi_scan_probe_request_frequencies(const uint32_t *freq, size_t count,
                                                               uint32_t *out, uint32_t max_out)
{
    uint32_t n = 0;
    if (!freq || !out || !max_out)
        return 0;
    for (size_t i = 0; i < count && n < max_out; ++i) {
        const uint32_t mhz = freq[i];
        if (!((mhz >= 2412u && mhz <= 2484u) || (mhz >= 4900u && mhz < 5925u)))
            continue;
        bool seen = false;
        for (uint32_t k = 0; k < n; ++k)
            seen = seen || out[k] == mhz;
        if (!seen)
            out[n++] = mhz;
    }
    return n;
}

#endif
