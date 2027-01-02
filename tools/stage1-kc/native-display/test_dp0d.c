#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <sys/types.h>
#include <unistd.h>

static unsigned simulatedSleep(unsigned seconds);
static int simulatedDelay(unsigned microseconds);
static int simulatedSysctl(const char *name, void *out, size_t *length, void *in, size_t size);

#define main runDaemon
#define sysctlbyname simulatedSysctl
#define sleep simulatedSleep
#define usleep simulatedDelay
#include "x1e-dp0d.c"
#undef usleep
#undef sleep
#undef sysctlbyname
#undef main

enum Scenario { replug, disconnect, failTraining, failAux, changeDuringTraining, manual, otherOwner, moveCable,
                fastest, noExtension, serviceRestart, stalledUSB, failedRateRestart, failedRateInUse,
                savedLowRate, savedLowRateRestart, bootADSP, bootNoADSP, overcurrentUSB, delegatedWdog };
static struct {
    enum Scenario scenario;
    int tick, policy, port, changes, armed, heartbeat;
    int starts, releases, probes, attempts, activations, retrains, mode;
    int recoveries, wdogArms, wdogDisarms;
} sim;

static unsigned simulatedSleep(unsigned seconds)
{
    assert(seconds == 1);
    if (sim.armed && sim.scenario != delegatedWdog) return 0;
    assert(sim.heartbeat == 0 || sim.scenario == otherOwner || sim.scenario == delegatedWdog);
    ++sim.tick;
    if (sim.scenario == bootADSP && sim.tick == 10) {
        sim.port = 0;
        ++sim.changes;
    }
    if (sim.scenario == bootADSP && sim.tick == 13) {
        sim.port = 6;
        ++sim.changes;
    }
    if (sim.tick == 5) {
        if (sim.scenario == replug) sim.changes += 2;
        if (sim.scenario == disconnect) {
            ++sim.changes;
            sim.port &= 256;
        }
        if (sim.scenario == failedRateInUse) {
            ++sim.changes;
            sim.port |= 512;
        }
    }
    if (sim.scenario == moveCable && (sim.tick == 5 || sim.tick == 10)) {
        sim.port = (sim.port & 256) | (sim.tick == 5 ? 4 : 5);
        sim.changes += 2;
    }
    if (sim.tick == 100) stopping = 1;
    return 0;
}

static int simulatedDelay(unsigned microseconds)
{
    assert(sim.armed && (sim.heartbeat == 20 || (sim.scenario == delegatedWdog && sim.heartbeat == 60)) && microseconds > 0);
    return 0;
}

static int simulatedSysctl(const char *name, void *out, size_t *length, void *in, size_t size)
{
    if (!strcmp(name, "debug.x1e_dp0_status")) return -1;
    if (!strcmp(name, touchKey) || !strcmp(name, "debug.x1e_boot_wdog") || !strcmp(name, adspKey)) {
        if (!strcmp(name, touchKey)) *(int *)out = 2;
        else if (!strcmp(name, adspKey)) *(int *)out = sim.scenario == bootADSP && sim.tick >= 10 ? 12 : 0;
        else *(int *)out = sim.scenario == bootADSP || sim.scenario == bootNoADSP;
        return 0;
    }
    if (!strcmp(name, usbKey)) {
        if (in) {
            assert(sim.scenario == stalledUSB && sim.heartbeat == 20 && sim.armed);
            assert(sim.activations == 1 && sim.port == 257);
            ++sim.recoveries;
        } else {
            *(int *)out = sim.scenario == stalledUSB ? 0xe0206e1 :
                          sim.scenario == overcurrentUSB ? 0xe1206e1 : 0xe000e03;
        }
        return 0;
    }
    if (!strcmp(name, "debug.x1e_dp0_ctrl")) {
        assert(in && size == sizeof(int) && sim.armed &&
               (sim.heartbeat == 20 || (sim.scenario == delegatedWdog && sim.heartbeat == 60)));
        switch (*(int *)in) {
        case 2:
            if (sim.scenario == bootADSP) assert(sim.tick >= 14 && sim.port == 6);
            if (sim.scenario == bootNoADSP) assert(sim.tick > 16 && sim.tick < 22);
            ++sim.starts;
            break;
        case 3:
            ++sim.probes;
            if (sim.scenario == failAux) { errno = EIO; return -1; }
            break;
        case 4:
            ++sim.attempts;
            if (sim.scenario == failTraining) { errno = EIO; return -1; }
            if (sim.scenario == changeDuringTraining && sim.attempts == 1) sim.changes += 2;
            break;
        case 5:
            ++sim.retrains;
            break;
        case 18:
            if (sim.scenario == noExtension) { errno = EINVAL; return -1; }
            sim.mode = 18;
            break;
        case 16:
        case 17:
            sim.mode = *(int *)in;
            break;
        case 13:
            assert(sim.mode && sim.port >= 1 && sim.port <= 6);
            if (sim.scenario == moveCable) {
                const int expected[] = {1, 4, 5};
                assert(sim.activations < 3 && sim.port == expected[sim.activations]);
                assert(sim.releases == sim.activations);
            }
            ++sim.activations;
            sim.port |= 256;
            if (sim.scenario == savedLowRate) sim.mode = 16;
            break;
        case 14:
            sim.port &= 255;
            sim.mode = 0;
            break;
        case 19:
            assert(!(sim.port & 256));
            ++sim.releases;
            break;
        default:
            assert(false);
        }
        return 0;
    }
    int *slot = NULL;
    if (!strcmp(name, autoKey)) slot = &sim.policy;
    if (!strcmp(name, portKey)) slot = &sim.port;
    if (!strcmp(name, changesKey)) slot = &sim.changes;
    if (!strcmp(name, heartbeatKey)) slot = &sim.heartbeat;
    if (!strcmp(name, hardwareKey)) slot = &sim.armed;
    assert(slot);
    if (sim.scenario == delegatedWdog) assert(slot != &sim.armed && slot != &sim.heartbeat);
    if (in) {
        assert(size == sizeof(int));
        if (slot == &sim.armed) {
            assert(sim.heartbeat == 20);
            if (*(int *)in) ++sim.wdogArms;
            else ++sim.wdogDisarms;
        }
        if (slot == &sim.heartbeat && !*(int *)in) assert(!sim.armed);
        *slot = *(int *)in;
    } else {
        assert(out && *length == sizeof(int));
        *(int *)out = *slot;
    }
    return 0;
}

static void simulateWithEnv(enum Scenario scenario, const char *noWdogEnv)
{
    memset(&sim, 0, sizeof(sim));
    sim.scenario = scenario;
    sim.policy = scenario == manual ? 0 : 2;
    sim.heartbeat = scenario == otherOwner ? 135 : 0;
    sim.port = 1;
    if (scenario == fastest || scenario == noExtension || scenario == stalledUSB || scenario == overcurrentUSB ||
        scenario == bootADSP || scenario == bootNoADSP ||
        scenario == failedRateInUse || scenario == failedRateRestart ||
        scenario == savedLowRate || scenario == savedLowRateRestart) sim.policy = 3;
    if (scenario == serviceRestart) {
        sim.policy = 0;
        sim.port = 257;
    }
    if (scenario == failedRateRestart || scenario == savedLowRateRestart) {
        sim.port = 257 | (scenario == failedRateRestart ? 512 : 0);
        sim.changes = 4;
        sim.mode = 16;
    }
    if (scenario == delegatedWdog) {
        sim.policy = 3;
        sim.armed = 1;
        sim.heartbeat = 60;
    }
    if (noWdogEnv) {
        assert(setenv("X1E_DP0D_NO_WDOG", noWdogEnv, 1) == 0);
    } else {
        assert(unsetenv("X1E_DP0D_NO_WDOG") == 0);
    }
    stopping = 0;
    assert(runDaemon() == 0);
    assert(unsetenv("X1E_DP0D_NO_WDOG") == 0);
    if (scenario == delegatedWdog) {
        assert(sim.armed == 1 && sim.heartbeat == 60);
    } else {
        assert(!sim.armed && sim.heartbeat == (scenario == otherOwner ? 135 : 0));
    }
}

static void simulate(enum Scenario scenario)
{
    simulateWithEnv(scenario, scenario == delegatedWdog ? "1" : NULL);
}

int main(void)
{
    simulate(replug);
    assert(sim.starts == 2 && sim.releases == 1 && sim.activations == 2 && sim.mode == 17);
    simulate(disconnect);
    assert(sim.starts == 1 && sim.releases == 1 && sim.port == 0);
    simulate(failTraining);
    assert(sim.attempts == 2 && sim.retrains == 1 && sim.mode == 16 && sim.activations == 1);
    simulate(failAux);
    assert(sim.starts == 3 && sim.probes == 15 && sim.releases == 3 && !sim.activations);
    simulate(changeDuringTraining);
    assert(sim.starts == 2 && sim.releases == 1 && sim.activations == 1);
    simulate(manual);
    assert(!sim.starts);
    simulate(otherOwner);
    assert(!sim.starts);
    simulate(moveCable);
    assert(sim.starts == 3 && sim.releases == 2 && sim.activations == 3 && sim.port == 261);
    simulate(fastest);
    assert(sim.activations == 1 && sim.mode == 18);
    simulate(noExtension);
    assert(sim.activations == 1 && sim.mode == 17);
    simulate(serviceRestart);
    assert(!sim.starts && sim.releases == 1 && sim.port == 1);
    simulate(stalledUSB);
    assert(sim.recoveries == 1 && sim.releases == 0 && sim.activations == 1);
    simulate(savedLowRate);
    assert(sim.starts == 1 && !sim.releases && sim.activations == 1 && sim.mode == 16);
    simulate(savedLowRateRestart);
    assert(!sim.starts && !sim.releases && !sim.activations && sim.mode == 16);
    simulate(failedRateInUse);
    assert(sim.starts == 2 && sim.releases == 1 && sim.activations == 2 && sim.mode == 18);
    simulate(failedRateRestart);
    assert(sim.starts == 1 && sim.releases == 1 && sim.activations == 1 && sim.mode == 18 && sim.port == 257);
    simulate(bootADSP);
    assert(sim.starts == 1 && sim.releases == 0 && sim.activations == 1 && sim.port == 262);
    simulate(bootNoADSP);
    assert(sim.starts == 1 && sim.activations == 1);
    simulate(overcurrentUSB);
    assert(sim.recoveries == 0 && sim.activations == 1);
    simulate(delegatedWdog);
    assert(sim.starts == 1 && sim.releases == 0 && sim.activations == 1 && sim.mode == 18 &&
           !sim.wdogArms && !sim.wdogDisarms);
    simulateWithEnv(fastest, "0");
    assert(sim.starts == 1 && sim.activations == 1 && sim.mode == 18 &&
           sim.wdogArms == 1 && sim.wdogDisarms == 1);
    simulateWithEnv(otherOwner, "0");
    assert(!sim.starts && !sim.activations && !sim.wdogArms && !sim.wdogDisarms);
    puts("test_dp0d: ALL_PASSED");
    return 0;
}
