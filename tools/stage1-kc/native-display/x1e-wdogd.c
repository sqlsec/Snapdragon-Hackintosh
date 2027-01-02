/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * x1e-wdogd.c: Optional userspace global anti-hang watchdog feeder for Yoga Slim 7x.
 *
 * - Strictly waits until debug.x1e_boot_wdog == 0 (never treats ENOENT/-1 as disarmed,
 *   and never falls through while boot_wdog == 1, preventing deadlock with x1e-display-ready.sh).
 * - Strictly verifies debug.x1e_hb_wdog == 0 && debug.x1e_hw_wdog == 0 before claiming
 *   ownership (never steals ownership from another active tool/selftest).
 * - Arms debug.x1e_hb_wdog=75 + debug.x1e_hw_wdog=1 (below ARM SBSA GWDT 100s WS0 / 200s WS1).
 * - Every 20s performs a lightweight read-only uncached (F_NOCACHE + F_RDAHEAD=0) 4 KiB
 *   pread of a dedicated unshared probe file (/usr/local/share/x1e-wdog/probe.bin) on the
 *   root volume before renewing debug.x1e_hb_wdog=75 (which also refreshes ARM SBSA GWDT).
 * - On SIGTERM/SIGINT (clean shutdown, reboot, or launchctl bootout), disarms hw_wdog FIRST
 *   and then hb_wdog cleanly before exiting.
 * - Build (macOS arm64):
 *     clang -O2 -Wall -Wextra -o /usr/local/libexec/x1e-wdogd tools/stage1-kc/native-display/x1e-wdogd.c
 * - Setup:
 *     1. Create a root-owned 4 KiB probe file:
 *        sudo mkdir -p /usr/local/share/x1e-wdog
 *        sudo dd if=/dev/zero of=/usr/local/share/x1e-wdog/probe.bin bs=4096 count=1
 *        sudo chown root:wheel /usr/local/share/x1e-wdog/probe.bin && sudo chmod 644 /usr/local/share/x1e-wdog/probe.bin
 *     2. Set EnvironmentVariables -> X1E_DP0D_NO_WDOG=1 in /Library/LaunchDaemons/org.x1e.dp0.plist
 *        so x1e-dp0d delegates watchdog ownership cleanly instead of seeing a busy watchdog.
 * - NOTE: macOS S2Idle sleep is not supported while global GWDT is armed.
 */
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/types.h>
#include <unistd.h>

static const char kBootWdogKey[]   = "debug.x1e_boot_wdog";
static const char kHbWdogKey[]     = "debug.x1e_hb_wdog";
static const char kHwWdogKey[]     = "debug.x1e_hw_wdog";
static const char kPrimaryProbe[]  = "/usr/local/share/x1e-wdog/probe.bin";
static const char kFallbackProbe[] = "/System/Library/CoreServices/SystemVersion.plist";
static const int  kHbTimeoutSec    = 75;
static const int  kFeedPeriodSec   = 20;

static volatile sig_atomic_t gStopping = 0;

static void onSignal(int sig)
{
    (void)sig;
    gStopping = 1;
}

static int readSysctlInt(const char *name)
{
    int value = -1;
    size_t len = sizeof(value);
    if (sysctlbyname(name, &value, &len, NULL, 0) != 0 || len != sizeof(value))
        return -1;
    return value;
}

static bool writeSysctlInt(const char *name, int value)
{
    if (sysctlbyname(name, NULL, NULL, &value, sizeof(value)) == 0)
        return true;
    fprintf(stderr, "x1e-wdogd: %s=%d failed (%s)\n", name, value, strerror(errno));
    fflush(stderr);
    return false;
}

static bool probeRootDiskReadOnly(const char **usedPath)
{
    const int flags = O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC;
    const char *path = kPrimaryProbe;
    int fd = open(path, flags);
    if (fd < 0 && errno == ENOENT) {
        path = kFallbackProbe;
        fd = open(path, flags);
    }
    if (fd < 0) {
        if (!gStopping) {
            fprintf(stderr, "x1e-wdogd: open(%s) failed (%s)\n", path, strerror(errno));
            fflush(stderr);
        }
        return false;
    }
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0) {
        fprintf(stderr, "x1e-wdogd: invalid probe file %s (must be non-empty regular file)\n", path);
        fflush(stderr);
        close(fd);
        return false;
    }
#ifdef F_NOCACHE
    if (fcntl(fd, F_NOCACHE, 1) != 0 && !gStopping) {
        fprintf(stderr, "x1e-wdogd: fcntl(F_NOCACHE) failed on %s (%s)\n", path, strerror(errno));
        fflush(stderr);
    }
#endif
#ifdef F_RDAHEAD
    (void)fcntl(fd, F_RDAHEAD, 0);
#endif
    char buf[4096];
    ssize_t n = pread(fd, buf, sizeof(buf), 0);
    int savedErr = errno;
    close(fd);
    if (n < 0) {
        if (!gStopping) {
            fprintf(stderr, "x1e-wdogd: pread(%s) failed (%s)\n", path, strerror(savedErr));
            fflush(stderr);
        }
        return false;
    }
    if (n == 0) {
        fprintf(stderr, "x1e-wdogd: pread(%s) returned EOF\n", path);
        fflush(stderr);
        return false;
    }
    if (usedPath) *usedPath = path;
    return true;
}

static void disarmAll(bool hwArmed, bool hbArmed)
{
    /* CRITICAL: always disarm hardware watchdog BEFORE disarming heartbeat. */
    if (hwArmed) {
        if (!writeSysctlInt(kHwWdogKey, 0) || readSysctlInt(kHwWdogKey) != 0) {
            fprintf(stderr, "x1e-wdogd: failed to disarm hw_wdog; leaving hb_wdog armed\n");
            fflush(stderr);
            return;
        }
    }
    if (hbArmed)
        (void)writeSysctlInt(kHbWdogKey, 0);
}

int main(void)
{
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = onSignal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0; /* Do NOT set SA_RESTART so sleep() wakes promptly on SIGTERM */
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);

    /* Phase 1: wait up to 60s for X1EGopDisplay to register debug.x1e_boot_wdog. */
    int bw = -1;
    for (int i = 0; i < 60 && !gStopping; ++i) {
        bw = readSysctlInt(kBootWdogKey);
        if (bw >= 0) break;
        sleep(1);
    }
    if (gStopping) return 0;
    if (bw < 0) {
        fprintf(stderr, "x1e-wdogd: %s unavailable after 60s, exiting\n", kBootWdogKey);
        fflush(stderr);
        return 1;
    }

    /* Phase 2: strictly wait for boot watchdog to disarm (bw == 0).
     * Never fall through while bw == 1, or x1e-display-ready.sh will refuse to disarm it. */
    while (!gStopping) {
        bw = readSysctlInt(kBootWdogKey);
        if (bw == 0) break;
        if (bw < 0) {
            fprintf(stderr, "x1e-wdogd: %s became unreadable, exiting\n", kBootWdogKey);
            fflush(stderr);
            return 1;
        }
        sleep(1);
    }
    if (gStopping) return 0;

    /* Phase 3: wait up to 30s for any transient owner (e.g. dp0d before restart) to release,
     * then strictly verify ownership is free (never steal an active watchdog). */
    bool freeToOwn = false;
    for (int i = 0; i < 30 && !gStopping; ++i) {
        if (readSysctlInt(kHbWdogKey) == 0 && readSysctlInt(kHwWdogKey) == 0) {
            freeToOwn = true;
            break;
        }
        sleep(1);
    }
    if (gStopping) return 0;
    if (!freeToOwn) {
        fprintf(stderr, "x1e-wdogd: watchdog busy (hb=%d hw=%d), refusing to steal ownership\n",
                readSysctlInt(kHbWdogKey), readSysctlInt(kHwWdogKey));
        fflush(stderr);
        return 1;
    }

    /* Preflight probe BEFORE arming watchdogs so a missing/0-byte/invalid probe.bin
     * never causes an endless 75s reboot loop under launchd. */
    const char *activeProbe = NULL;
    if (!probeRootDiskReadOnly(&activeProbe)) {
        fprintf(stderr, "x1e-wdogd: preflight root disk probe failed; refusing to arm watchdogs\n");
        fflush(stderr);
        return 1;
    }
    if (activeProbe == kFallbackProbe) {
        fprintf(stderr, "x1e-wdogd: warning: %s absent, using fallback %s (create 4KiB probe.bin for strict uncached I/O)\n",
                kPrimaryProbe, kFallbackProbe);
        fflush(stderr);
    }

    if (!writeSysctlInt(kHbWdogKey, kHbTimeoutSec)) {
        fprintf(stderr, "x1e-wdogd: cannot arm heartbeat watchdog\n");
        fflush(stderr);
        return 1;
    }
    bool hbArmed = true;
    bool hwArmed = false;
    if (writeSysctlInt(kHwWdogKey, 1) && readSysctlInt(kHwWdogKey) == 1) {
        hwArmed = true;
    } else {
        fprintf(stderr, "x1e-wdogd: hw_wdog unavailable, continuing with heartbeat watchdog only\n");
        fflush(stderr);
    }
    fprintf(stderr, "x1e-wdogd: armed hb=%ds hw=%d period=%ds probe=%s\n",
            kHbTimeoutSec, hwArmed ? 1 : 0, kFeedPeriodSec, activeProbe ? activeProbe : "unknown");
    fflush(stderr);

    while (!gStopping) {
        for (int s = 0; s < kFeedPeriodSec && !gStopping; ++s)
            sleep(1);
        if (gStopping) break;

        if (!probeRootDiskReadOnly(NULL)) {
            if (gStopping) break;
            /* Do NOT feed watchdog when root disk read probe fails: allow PSCI/GWDT reboot. */
            fprintf(stderr, "x1e-wdogd: root disk probe failed, withholding heartbeat!\n");
            fflush(stderr);
            continue;
        }
        if (gStopping) break;
        (void)writeSysctlInt(kHbWdogKey, kHbTimeoutSec);
    }

    fprintf(stderr, "x1e-wdogd: stopping, disarming watchdogs\n");
    fflush(stderr);
    disarmAll(hwArmed, hbArmed);
    return 0;
}
