/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Every number the menu bar and the panel show is formatted here: the C11 part (rates, routing message iteration,
 * interface filtering, sparklines) is tested on any host, the Objective-C part builds the localized strings. */
#ifndef YOGA_MENUBAR_STATUS_FORMAT_H
#define YOGA_MENUBAR_STATUS_FORMAT_H

#include <math.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

enum { kYogaSparklineCap = 28 };

typedef struct {
    double width;
    double scale;
    bool committed;
} YogaBarLayerState;

/* Returns true when a menu bar refresh must re-rasterize the offscreen CGImage
 * (initial commit, metric/appearance change, or backing scale change). */
static inline bool yoga_bar_should_render(const YogaBarLayerState *state,
                                           bool sig_equal,
                                           bool appearance_equal,
                                           double scale) {
    if (!state || !isfinite(scale) || scale < 1.0) return false;
    return !state->committed || !sig_equal || !appearance_equal || scale != state->scale;
}

/* Commits the rendered width and scale into *state and reports whether
 * statusItem.length must change. Steady-state same-width ticks return false so
 * callers only swap CALayer.contents without triggering an AppKit redraw. */
static inline bool yoga_bar_commit_needs_resize(YogaBarLayerState *state,
                                                 double new_width_pt,
                                                 double scale) {
    if (!state || !isfinite(new_width_pt) || new_width_pt <= 0.0 ||
        !isfinite(scale) || scale < 1.0) {
        return false;
    }
    bool resize = !state->committed || new_width_pt != state->width;
    state->width = new_width_pt;
    state->scale = scale;
    state->committed = true;
    return resize;
}

typedef struct {
    uint16_t msglen;
    uint8_t version;
    uint8_t type;
    const uint8_t *payload;
} YogaRtMsgView;

/* Steps across heterogeneous NET_RT_IFLIST2 records using only the 4-byte
 * { msglen, version, type } header common to RTM_IFINFO2, RTM_NEWADDR, and
 * RTM_NEWMADDR2, so short address records (< sizeof(struct if_msghdr)) never
 * abort iteration before reaching physical en* interfaces. */
static inline bool yoga_rtmsg_next(const uint8_t *buf, size_t len, size_t *offset, YogaRtMsgView *out) {
    if (!buf || !offset || !out || *offset + 4u > len) {
        return false;
    }
    uint16_t msglen = 0;
    memcpy(&msglen, buf + *offset, sizeof(msglen));
    if (msglen < 4u || *offset + (size_t)msglen > len) {
        return false;
    }
    out->msglen = msglen;
    out->version = buf[*offset + 2u];
    out->type = buf[*offset + 3u];
    out->payload = buf + *offset;
    *offset += (size_t)msglen;
    return true;
}

static inline bool yoga_extract_rt_ifname(const uint8_t *msg, size_t msglen,
                                           size_t hdr_size, size_t sdl_family_off,
                                           size_t sdl_nlen_off, size_t sdl_data_off,
                                           uint8_t af_link_val,
                                           char *out_name, size_t out_cap) {
    if (!msg || !out_name || out_cap < 2u) {
        return false;
    }
    if (sdl_family_off >= sdl_data_off || sdl_nlen_off >= sdl_data_off) {
        return false;
    }
    size_t min_dl_off = hdr_size + sdl_data_off;
    if (msglen < min_dl_off) {
        return false;
    }
    uint8_t family = msg[hdr_size + sdl_family_off];
    uint8_t nlen = msg[hdr_size + sdl_nlen_off];
    if (family != af_link_val || nlen == 0u || min_dl_off + (size_t)nlen > msglen) {
        return false;
    }
    size_t copy_len = (size_t)nlen < (out_cap - 1u) ? (size_t)nlen : (out_cap - 1u);
    memcpy(out_name, msg + min_dl_off, copy_len);
    out_name[copy_len] = '\0';
    return true;
}

static inline uint64_t yoga_compute_net_rate(uint64_t prev_bytes, uint64_t cur_bytes, double dt_sec) {
    if (!isfinite(dt_sec) || dt_sec <= 0.05 || cur_bytes <= prev_bytes) {
        return 0;
    }
    uint64_t delta = cur_bytes - prev_bytes;
    double rate = (double)delta / dt_sec;
    if (!isfinite(rate) || rate <= 0.0) {
        return 0;
    }
    /* Stay strictly below 2^64 in binary64 so double-to-uint64 conversion cannot overflow. */
    const double max_safe = (double)(UINT64_MAX >> 11) * 2048.0;
    if (rate >= max_safe) {
        return UINT64_MAX;
    }
    return (uint64_t)(rate + 0.5);
}

static inline const char *yoga_format_net_rate(uint64_t bytes_per_sec, char *buf, size_t cap) {
    if (!buf || cap == 0) {
        return "";
    }
    if (bytes_per_sec < 512ULL) {
        snprintf(buf, cap, "0 KB/s");
        return buf;
    }
    const uint64_t one_kib = 1024ULL;
    const uint64_t one_mib = 1024ULL * 1024ULL;
    const uint64_t one_gib = 1024ULL * 1024ULL * 1024ULL;

    if (bytes_per_sec < 1000ULL * one_kib) {
        uint64_t kb = (bytes_per_sec + 512ULL) / one_kib;
        if (kb < 1ULL) {
            kb = 1ULL;
        }
        if (kb < 1000ULL) {
            snprintf(buf, cap, "%u KB/s", (unsigned)kb);
            return buf;
        }
    }

    if (bytes_per_sec < 100ULL * one_mib) {
        double mib = (double)bytes_per_sec / (double)one_mib;
        unsigned tenths = (unsigned)(mib * 10.0 + 0.5);
        if (tenths < 10u) {
            tenths = 10u;
        }
        if (tenths < 1000u) {
            snprintf(buf, cap, "%u.%u MB/s", tenths / 10u, tenths % 10u);
            return buf;
        }
    }

    if (bytes_per_sec < one_gib) {
        unsigned mb = (unsigned)(((double)bytes_per_sec / (double)one_mib) + 0.5);
        if (mb < 100u) {
            mb = 100u;
        }
        if (mb < 1024u) {
            snprintf(buf, cap, "%u MB/s", mb);
            return buf;
        }
    }

    double gib = (double)bytes_per_sec / (double)one_gib;
    uint64_t hundredths = (uint64_t)(gib * 100.0 + 0.5);
    if (hundredths < 100ULL) {
        hundredths = 100ULL;
    }
    snprintf(buf, cap, "%llu.%02llu GB/s",
             (unsigned long long)(hundredths / 100ULL),
             (unsigned long long)(hundredths % 100ULL));
    return buf;
}

static inline double yoga_clamp_percent(double pct) {
    if (isnan(pct) || pct <= 0.0) {
        return 0.0;
    }
    if (pct >= 100.0) {
        return 100.0;
    }
    return pct;
}

static inline void yoga_sparkline_push(double *buf, unsigned cap, unsigned *count, double value) {
    if (!buf || cap == 0u || !count) {
        return;
    }
    if (!isfinite(value) || value < 0.0) {
        value = 0.0;
    }
    if (*count < cap) {
        buf[*count] = value;
        *count += 1u;
    } else {
        if (cap > 1u) {
            memmove(buf, buf + 1, (size_t)(cap - 1u) * sizeof(double));
        }
        buf[cap - 1u] = value;
        *count = cap;
    }
}

static inline double yoga_sparkline_peak(const double *buf, unsigned count, double floor_val) {
    double peak = (isfinite(floor_val) && floor_val > 0.0) ? floor_val : 1.0;
    if (!buf) {
        return peak;
    }
    for (unsigned i = 0; i < count; ++i) {
        if (isfinite(buf[i]) && buf[i] > peak) {
            peak = buf[i];
        }
    }
    return peak;
}

static inline bool yoga_is_counted_net_interface(const char *name) {
    if (!name || name[0] == '\0') {
        return false;
    }
    static const char *const excluded[] = {
        "lo", "bridge", "utun", "awdl", "llw", "gif",
        "stf", "ap", "anpi", "pktap", "ipsec", "XHC",
    };
    for (size_t i = 0; i < sizeof(excluded) / sizeof(excluded[0]); ++i) {
        size_t pfx_len = strlen(excluded[i]);
        if (strncmp(name, excluded[i], pfx_len) == 0) {
            return false;
        }
    }
    return true;
}

/* Tenths of a watt below 10 W, whole watts from there, so the width stays the same. */
static inline const char *yoga_format_watts(double watts, char *buf, size_t cap) {
    if (!buf || cap == 0) return "";
    long long tenths = isfinite(watts) && watts > 0.0 ? llround(watts * 10.0) : 0;
    if (tenths < 100) {
        snprintf(buf, cap, "%lld.%lld W", tenths / 10, tenths % 10);
    } else {
        snprintf(buf, cap, "%lld W", (tenths + 5) / 10);
    }
    return buf;
}

/* AppleSmartBattery Temperature is centi-Celsius. Early YOGA kernels multiplied the
 * firmware centi-Celsius value by 10 (e.g. 30320); accept that legacy range too. */
static inline double yoga_battery_temp_c(int64_t raw) {
    if (raw >= 20000 && raw <= 40000) return ((double)raw - 27315.0) / 100.0;
    return (double)raw / 100.0;
}

/* The menu bar's power item: measured charger input, else measured battery charge power; on battery,
 * the measured discharge draw. The adapter rating is deliberately not an input to this choice. */
static inline double yoga_bar_power_w(bool online, bool input_measured, double input_w,
                                       double battery_w, double load_w) {
    if (!online) return load_w;
    if (input_measured) return input_w;
    return battery_w > 0.0 ? battery_w : 0.0;
}

#ifdef __OBJC__
#import <Foundation/Foundation.h>

static inline NSString *L(NSString *key) {
    return NSLocalizedString(key, nil);
}

/* The one separator between the values of a row. */
static inline NSString *YogaJoin(NSArray<NSString *> *parts) {
    return [parts componentsJoinedByString:@" · "];
}

/* A reading over its limit or total, in one unit. */
static inline NSString *YogaRatio(NSString *value, NSString *limit, NSString *unit) {
    return [NSString stringWithFormat:@"%@ / %@ %@", value, limit, unit];
}

static inline NSString *YogaPercent(double pct) {
    return [NSString stringWithFormat:@"%lld%%", llround(yoga_clamp_percent(pct))];
}

static inline NSString *YogaWatts(double watts) {
    char buf[24];
    return @(yoga_format_watts(watts, buf, sizeof(buf)));
}

/* A detail row's power, to a tenth; signed for power into (+) or out of (-) the battery. */
static inline NSString *YogaWattsPrecise(double watts, BOOL sign) {
    return [NSString stringWithFormat:sign ? @"%+.1f W" : @"%.1f W", fabs(watts) < 0.05 ? 0.0 : watts];
}

static inline NSString *YogaTemp(double celsius) {
    return [NSString stringWithFormat:@"%.0f°C", celsius];
}

static inline NSString *YogaGHz(double mhz) {
    return [NSString stringWithFormat:@"%.2f", mhz / 1000.0];
}

static inline NSString *YogaMHz(double mhz) {
    return [NSString stringWithFormat:@"%.0f", mhz];
}

/* GiB without a unit: whole numbers and values from 100 up without a decimal, so 127.9 of 128 reads "128 / 128". */
static inline NSString *YogaGiB(uint64_t bytes) {
    double gb = (double)bytes / (1024.0 * 1024.0 * 1024.0);
    BOOL whole = gb >= 99.95 || fabs(gb - round(gb)) < 0.05;
    return [NSString stringWithFormat:whole ? @"%.0f" : @"%.1f", gb];
}

static inline NSString *YogaBytes(uint64_t bytes) {
    const double kib = 1024.0, mib = kib * 1024.0, gib = mib * 1024.0;
    double b = (double)bytes;
    if (b >= gib) return [NSString stringWithFormat:b >= 100.0 * gib ? @"%.0f GB" : @"%.1f GB", b / gib];
    if (b >= mib) return [NSString stringWithFormat:b >= 10.0 * mib ? @"%.0f MB" : @"%.1f MB", b / mib];
    if (b >= kib) return [NSString stringWithFormat:@"%.0f KB", b / kib];
    return bytes ? [NSString stringWithFormat:@"%llu B", (unsigned long long)bytes] : @"0 MB";
}

static inline NSString *YogaRate(uint64_t bytesPerSec) {
    char buf[24];
    return @(yoga_format_net_rate(bytesPerSec, buf, sizeof(buf)));
}

static inline NSString *YogaCount(uint64_t n) {
    return [NSNumberFormatter localizedStringFromNumber:@(n) numberStyle:NSNumberFormatterDecimalStyle];
}

/* Days and hours, or hours and minutes, in the app's language. */
static inline NSString *YogaDuration(uint64_t seconds) {
    static NSDateComponentsFormatter *formatter;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        formatter = [[NSDateComponentsFormatter alloc] init];
        formatter.unitsStyle = NSDateComponentsFormatterUnitsStyleAbbreviated;
        formatter.allowedUnits = NSCalendarUnitDay | NSCalendarUnitHour | NSCalendarUnitMinute;
        formatter.maximumUnitCount = 2;
        NSCalendar *calendar = [NSCalendar autoupdatingCurrentCalendar].copy;
        calendar.locale = [NSLocale localeWithLocaleIdentifier:NSBundle.mainBundle.preferredLocalizations.firstObject ?: @"en"];
        formatter.calendar = calendar;
    });
    return [formatter stringFromTimeInterval:(NSTimeInterval)(seconds < 60 ? 60 : seconds)];
}

static inline NSString *YogaVolts(uint32_t millivolts) {
    return [NSString stringWithFormat:@"%.2f V", millivolts / 1000.0];
}

static inline NSString *YogaAmps(int milliamps) {
    return [NSString stringWithFormat:@"%.2f A", fabs(milliamps / 1000.0)];
}

static inline NSString *YogaHz(double hz) {
    return [NSString stringWithFormat:@"%.0f Hz", hz];
}

static inline NSString *YogaResolution(uint32_t width, uint32_t height) {
    return [NSString stringWithFormat:@"%u×%u", width, height];
}

static inline NSString *YogaLoad(const double load[3]) {
    BOOL high = load[0] >= 10.0 || load[1] >= 10.0 || load[2] >= 10.0;
    return [NSString stringWithFormat:high ? @"%.1f / %.1f / %.1f" : @"%.2f / %.2f / %.2f", load[0], load[1], load[2]];
}

/* Minutes until the battery is full or empty; nil when not known. */
static inline NSString *YogaTimeLeft(unsigned minutes, BOOL toFull) {
    if (minutes == 0) return nil;
    unsigned h = minutes / 60, m = minutes % 60;
    if (h == 0) return [NSString stringWithFormat:L(toFull ? @"power.timeToFullMin" : @"power.timeToEmptyMin"), m];
    if (m == 0) return [NSString stringWithFormat:L(toFull ? @"power.timeToFullHrExact" : @"power.timeToEmptyHrExact"), h];
    return [NSString stringWithFormat:L(toFull ? @"power.timeToFullHr" : @"power.timeToEmptyHr"), h, m];
}

/* A release's version, with its commit when known; a build without a version is a development build. */
static inline NSString *YogaVersionLabel(NSString *version, NSString *commit) {
    NSString *shortCommit = commit.length > 7 ? [commit substringToIndex:7] : commit;
    if (version) {
        NSString *v = [@"v" stringByAppendingString:version];
        return shortCommit.length ? YogaJoin(@[v, shortCommit]) : v;
    }
    return shortCommit.length ? [NSString stringWithFormat:L(@"version.devCommit"), shortCommit] : L(@"version.dev");
}
#endif

#endif /* YOGA_MENUBAR_STATUS_FORMAT_H */
