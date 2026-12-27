// SPDX-License-Identifier: BSD-2-Clause-Patent
// Lenovo Legion Tab Y700 Gen 5 (TB323FU / baldur)
// Zero-polling event-driven Power & Display Refresh Daemon (`baldur-powerd`):
//   1. Blocks in kernel `hw.baldur_sleep_wait` (0.0% idle CPU) for Apple Menu
//      "Sleep" (!CONFIG_SLEEP demand sleep hook) and short Power Button taps,
//      triggering `pmset displaysleepnow` cleanly via WindowServer/powerd.
//   2. Listens for macOS Low Power Mode (`com.apple.system.lowpowermode`) and
//      auto-switches the built-in panel 165 Hz <-> 60 Hz (saving >50% active
//      GPU/DPU/WindowServer wattage in Low Power Mode, restoring exact user Hz
//      immediately on exit).
//   3. Blocks in kernel `hw.baldur_pm_wait` (0.0% idle CPU) for screen/AC power
//      transitions and freezes background photo/media analysis hogs on battery
//      screen-off after a 20 s grace window, thawing instantly on wake/AC/exit.
#import <CoreFoundation/CoreFoundation.h>
#import <CoreGraphics/CoreGraphics.h>
#import <Foundation/Foundation.h>
#import <SystemConfiguration/SystemConfiguration.h>

#include <dispatch/dispatch.h>
#include <errno.h>
#include <fcntl.h>
#include <libproc.h>
#include <math.h>
#include <notify.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

static volatile sig_atomic_t gStop = 0;

static constexpr size_t kMaxFrozen = 32;
static const char *const kFrozenStatePath = "/var/run/baldur-powerd.frozen";
static const char *const kFrozenStateTmpPath = "/var/run/baldur-powerd.frozen.tmp";
static const char *const kNoFreezeOptOutPath = "/etc/baldur-no-freeze";

struct FrozenEntry {
    pid_t pid;
    uint64_t startSec;
    uint64_t startUsec;
};

static FrozenEntry gFrozen[kMaxFrozen] = {};
static size_t gFrozenCount = 0;
static volatile pid_t gCrashPids[kMaxFrozen] = {};
static dispatch_queue_t gFreezeQueue = NULL;
static dispatch_source_t gGraceTimer = NULL;
static dispatch_source_t gResweepTimer = NULL;
static dispatch_source_t gSigSources[3] = {};
static bool gLastScreenOff = false;
static bool gLastOnAc = true;
static bool gFreezeActive = false;

static void onFatalSignal(int sig) {
    /* Async-signal-safe emergency thaw so frozen daemons are never stranded. */
    for (size_t i = 0; i < kMaxFrozen; ++i) {
        pid_t p = gCrashPids[i];
        if (p > 1) {
            (void)kill(p, SIGCONT);
            gCrashPids[i] = 0;
        }
    }
    signal(sig, SIG_DFL);
    raise(sig);
}

static bool isFreezeTargetBasename(const char *name) {
    if (!name || !name[0]) return false;
    return strcmp(name, "mediaanalysisd") == 0 ||
           strcmp(name, "photoanalysisd") == 0 ||
           strcmp(name, "photolibraryd") == 0;
}

static bool matchFreezeTargetPid(pid_t pid, struct proc_bsdinfo *infoOut) {
    if (pid <= 1) return false;
    struct proc_bsdinfo info = {};
    if (proc_pidinfo(pid, PROC_PIDTBSDINFO, 0, &info, (int)sizeof(info)) != (int)sizeof(info)) {
        return false;
    }
    if (info.pbi_uid < 500) return false;
    char pathBuf[PROC_PIDPATHINFO_MAXSIZE] = {};
    const char *base = NULL;
    if (proc_pidpath(pid, pathBuf, sizeof(pathBuf)) > 0) {
        const char *slash = strrchr(pathBuf, '/');
        base = slash ? (slash + 1) : pathBuf;
    }
    if (!base || !base[0]) {
        base = info.pbi_name[0] ? info.pbi_name : info.pbi_comm;
    }
    if (!isFreezeTargetBasename(base)) return false;
    if (infoOut) *infoOut = info;
    return true;
}

static void syncCrashPidsAndFileLocked(void) {
    for (size_t i = 0; i < kMaxFrozen; ++i) {
        gCrashPids[i] = (i < gFrozenCount) ? gFrozen[i].pid : 0;
    }
    if (gFrozenCount == 0) {
        (void)unlink(kFrozenStatePath);
        return;
    }
    int fd = open(kFrozenStateTmpPath, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) return;
    FILE *fp = fdopen(fd, "w");
    if (!fp) {
        close(fd);
        return;
    }
    for (size_t i = 0; i < gFrozenCount; ++i) {
        fprintf(fp, "%d %llu %llu\n", (int)gFrozen[i].pid,
                (unsigned long long)gFrozen[i].startSec,
                (unsigned long long)gFrozen[i].startUsec);
    }
    fflush(fp);
    fsync(fileno(fp));
    fclose(fp);
    (void)rename(kFrozenStateTmpPath, kFrozenStatePath);
}

static void recoverOrphanFrozenOnStartup(void) {
    FILE *fp = fopen(kFrozenStatePath, "r");
    if (!fp) return;
    int pidInt = 0;
    unsigned long long sec = 0, usec = 0;
    unsigned recovered = 0;
    while (fscanf(fp, "%d %llu %llu", &pidInt, &sec, &usec) == 3) {
        pid_t pid = (pid_t)pidInt;
        struct proc_bsdinfo info = {};
        if (!matchFreezeTargetPid(pid, &info)) continue;
        if ((uint64_t)info.pbi_start_tvsec == sec && (uint64_t)info.pbi_start_tvusec == usec) {
            if (kill(pid, SIGCONT) == 0) ++recovered;
        }
    }
    fclose(fp);
    (void)unlink(kFrozenStatePath);
    if (recovered > 0) {
        fprintf(stderr, "baldur-powerd: recovered %u orphan frozen process(es) on startup\n", recovered);
    }
}

static void cancelFreezeTimersLocked(void) {
    if (gGraceTimer) {
        dispatch_source_cancel(gGraceTimer);
        gGraceTimer = NULL;
    }
    if (gResweepTimer) {
        dispatch_source_cancel(gResweepTimer);
        gResweepTimer = NULL;
    }
}

static void thawAllLocked(const char *reason) {
    unsigned thawed = 0;
    for (size_t i = 0; i < gFrozenCount; ++i) {
        const FrozenEntry &e = gFrozen[i];
        struct proc_bsdinfo info = {};
        if (proc_pidinfo(e.pid, PROC_PIDTBSDINFO, 0, &info, (int)sizeof(info)) == (int)sizeof(info) &&
            (uint64_t)info.pbi_start_tvsec == e.startSec &&
            (uint64_t)info.pbi_start_tvusec == e.startUsec) {
            if (kill(e.pid, SIGCONT) == 0) ++thawed;
        }
    }
    gFrozenCount = 0;
    gFreezeActive = false;
    syncCrashPidsAndFileLocked();
    if (thawed > 0) {
        fprintf(stderr, "baldur-powerd: thawed %u bg hog(s) (%s)\n", thawed, reason ? reason : "wake");
    }
}

static void freezeSweepLocked(void) {
    if (!gLastScreenOff || gLastOnAc || access(kNoFreezeOptOutPath, F_OK) == 0) {
        if (gFrozenCount > 0) thawAllLocked("policy-changed");
        return;
    }
    /* Prune entries whose process exited or whose PID was recycled. */
    size_t writeIdx = 0;
    for (size_t i = 0; i < gFrozenCount; ++i) {
        struct proc_bsdinfo info = {};
        if (proc_pidinfo(gFrozen[i].pid, PROC_PIDTBSDINFO, 0, &info, (int)sizeof(info)) == (int)sizeof(info) &&
            (uint64_t)info.pbi_start_tvsec == gFrozen[i].startSec &&
            (uint64_t)info.pbi_start_tvusec == gFrozen[i].startUsec) {
            gFrozen[writeIdx++] = gFrozen[i];
        }
    }
    gFrozenCount = writeIdx;

    int bytesNeeded = proc_listpids(PROC_ALL_PIDS, 0, NULL, 0);
    if (bytesNeeded <= 0) return;
    size_t cap = (size_t)bytesNeeded / sizeof(pid_t) + 64;
    if (cap > 8192) cap = 8192;
    pid_t *pids = (pid_t *)calloc(cap, sizeof(pid_t));
    if (!pids) return;
    int bytesGot = proc_listpids(PROC_ALL_PIDS, 0, pids, (int)(cap * sizeof(pid_t)));
    size_t count = (bytesGot > 0) ? ((size_t)bytesGot / sizeof(pid_t)) : 0;

    unsigned newlyFrozen = 0;
    for (size_t i = 0; i < count && gFrozenCount < kMaxFrozen; ++i) {
        pid_t pid = pids[i];
        if (pid <= 1) continue;
        struct proc_bsdinfo info = {};
        if (!matchFreezeTargetPid(pid, &info)) continue;
        const uint64_t sec = (uint64_t)info.pbi_start_tvsec;
        const uint64_t usec = (uint64_t)info.pbi_start_tvusec;
        bool already = false;
        for (size_t j = 0; j < gFrozenCount; ++j) {
            if (gFrozen[j].pid == pid && gFrozen[j].startSec == sec && gFrozen[j].startUsec == usec) {
                already = true;
                break;
            }
        }
        if (already) continue;
        if (kill(pid, SIGSTOP) == 0) {
            gFrozen[gFrozenCount++] = { pid, sec, usec };
            ++newlyFrozen;
        }
    }
    free(pids);
    syncCrashPidsAndFileLocked();
    if (newlyFrozen > 0) {
        fprintf(stderr, "baldur-powerd: froze %u bg hog(s) (total=%zu, battery screen-off)\n",
                newlyFrozen, gFrozenCount);
    }
}

static void applyPmStateLocked(bool screenOff, bool onAc) {
    gLastScreenOff = screenOff;
    gLastOnAc = onAc;
    const bool wantFreeze = screenOff && !onAc && (access(kNoFreezeOptOutPath, F_OK) != 0);
    if (!wantFreeze) {
        cancelFreezeTimersLocked();
        if (gFrozenCount > 0 || gFreezeActive) {
            thawAllLocked(screenOff ? "ac-connected" : "screen-on");
        }
        return;
    }
    if (gFreezeActive || gGraceTimer != NULL) return;
    /* 20 s grace period before freezing so transient screen-off/lock transitions never stall UI. */
    gGraceTimer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, gFreezeQueue);
    dispatch_source_set_timer(gGraceTimer,
                              dispatch_time(DISPATCH_TIME_NOW, 20LL * NSEC_PER_SEC),
                              DISPATCH_TIME_FOREVER, 2LL * NSEC_PER_SEC);
    dispatch_source_set_event_handler(gGraceTimer, ^{
        if (gGraceTimer) {
            dispatch_source_cancel(gGraceTimer);
            gGraceTimer = NULL;
        }
        if (!gLastScreenOff || gLastOnAc || access(kNoFreezeOptOutPath, F_OK) == 0) return;
        gFreezeActive = true;
        freezeSweepLocked();
        if (!gResweepTimer) {
            gResweepTimer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, gFreezeQueue);
            dispatch_source_set_timer(gResweepTimer,
                                      dispatch_time(DISPATCH_TIME_NOW, 300LL * NSEC_PER_SEC),
                                      300LL * NSEC_PER_SEC, 30LL * NSEC_PER_SEC);
            dispatch_source_set_event_handler(gResweepTimer, ^{
                freezeSweepLocked();
            });
            dispatch_resume(gResweepTimer);
        }
    });
    dispatch_resume(gGraceTimer);
}

static void *pmStateWatchThread(void *) {
    uint64_t seen = 0;
    size_t len = sizeof(seen);
    if (sysctlbyname("hw.baldur_pm_wait", &seen, &len, NULL, 0) == 0) {
        const bool scrOff = (seen & 1ULL) != 0ULL;
        const bool onAc = (seen & 2ULL) != 0ULL;
        dispatch_async(gFreezeQueue, ^{
            applyPmStateLocked(scrOff, onAc);
        });
    }
    while (!gStop) {
        uint64_t next = seen;
        len = sizeof(next);
        int rc = sysctlbyname("hw.baldur_pm_wait", &next, &len, &seen, sizeof(seen));
        if (gStop) break;
        if (rc != 0) {
            if (errno == EINTR) continue;
            if (errno == ENOENT) {
                /* Older kernel without hw.baldur_pm_wait; stay quiet until exit. */
                sleep(30);
                continue;
            }
            sleep(1);
            continue;
        }
        if (next != seen) {
            seen = next;
            const bool scrOff = (next & 1ULL) != 0ULL;
            const bool onAc = (next & 2ULL) != 0ULL;
            dispatch_async(gFreezeQueue, ^{
                applyPmStateLocked(scrOff, onAc);
            });
        }
    }
    return NULL;
}

static CGDirectDisplayID findBuiltinDisplay(void) {
    CGDirectDisplayID displays[8];
    uint32_t count = 0;
    if (CGGetOnlineDisplayList(8, displays, &count) == kCGErrorSuccess) {
        for (uint32_t i = 0; i < count; ++i) {
            if (CGDisplayIsBuiltin(displays[i])) return displays[i];
        }
    }
    return CGMainDisplayID();
}

static int cmdGetHz(void) {
    CGDirectDisplayID disp = findBuiltinDisplay();
    if (CGDisplayIsAsleep(disp)) return 3;
    CGDisplayModeRef cur = CGDisplayCopyDisplayMode(disp);
    if (!cur) return 1;
    double hz = CGDisplayModeGetRefreshRate(cur);
    CFRelease(cur);
    if (hz < 1.0) hz = 165.0;
    printf("%d\n", (int)llround(hz));
    return 0;
}

static int cmdSetHz(int targetHz) {
    if (targetHz < 30 || targetHz > 240) return 2;
    CGDirectDisplayID disp = findBuiltinDisplay();
    if (CGDisplayIsAsleep(disp)) return 3;
    CGDisplayModeRef cur = CGDisplayCopyDisplayMode(disp);
    if (!cur) return 1;
    const size_t curW = CGDisplayModeGetWidth(cur);
    const size_t curH = CGDisplayModeGetHeight(cur);
    const size_t curPW = CGDisplayModeGetPixelWidth(cur);
    const size_t curPH = CGDisplayModeGetPixelHeight(cur);
    const double curHz = CGDisplayModeGetRefreshRate(cur);
    if (fabs(curHz - (double)targetHz) < 1.5) {
        CFRelease(cur);
        return 0;
    }

    NSDictionary *opts = @{ (__bridge NSString *)kCGDisplayShowDuplicateLowResolutionModes : @YES };
    CFArrayRef modes = CGDisplayCopyAllDisplayModes(disp, (__bridge CFDictionaryRef)opts);
    if (!modes) {
        CFRelease(cur);
        return 1;
    }

    CGDisplayModeRef best = NULL;
    double bestDiff = 1e9;
    const CFIndex n = CFArrayGetCount(modes);
    for (CFIndex i = 0; i < n; ++i) {
        CGDisplayModeRef m = (CGDisplayModeRef)CFArrayGetValueAtIndex(modes, i);
        if (CGDisplayModeGetWidth(m) != curW || CGDisplayModeGetHeight(m) != curH) continue;
        if (CGDisplayModeGetPixelWidth(m) != curPW || CGDisplayModeGetPixelHeight(m) != curPH) continue;
        const double hz = CGDisplayModeGetRefreshRate(m);
        if (hz < 20.0) continue;
        const double diff = fabs(hz - (double)targetHz);
        if (diff < bestDiff) {
            bestDiff = diff;
            best = m;
        }
    }

    int rc = 1;
    if (best && bestDiff <= 5.0) {
        CGError err = CGDisplaySetDisplayMode(disp, best, NULL);
        rc = (err == kCGErrorSuccess) ? 0 : (int)err;
    }
    CFRelease(modes);
    CFRelease(cur);
    return rc;
}

static int runSpawn(const char *path, char *const argv[]) {
    pid_t pid = 0;
    int rc = posix_spawn(&pid, path, NULL, NULL, argv, environ);
    if (rc != 0) return rc;
    int st = 0;
    while (waitpid(pid, &st, 0) < 0) {
        if (errno != EINTR) return errno;
    }
    return WIFEXITED(st) ? WEXITSTATUS(st) : 1;
}

static void triggerDisplaySleepNow(void) {
    char *argv[] = { (char *)"/usr/bin/pmset", (char *)"displaysleepnow", NULL };
    int rc = runSpawn("/usr/bin/pmset", argv);
    if (rc != 0) {
        fprintf(stderr, "baldur-powerd: pmset displaysleepnow rc=%d\n", rc);
    }
}

static bool getConsoleUid(uid_t *uidOut) {
    uid_t uid = 0;
    gid_t gid = 0;
    CFStringRef user = SCDynamicStoreCopyConsoleUser(NULL, &uid, &gid);
    if (!user) return false;
    bool ok = !CFEqual(user, CFSTR("loginwindow")) && uid >= 500;
    CFRelease(user);
    if (ok && uidOut) *uidOut = uid;
    return ok;
}

static int queryUserDisplayHz(uid_t uid, const char *selfPath) {
    char uidStr[32];
    snprintf(uidStr, sizeof(uidStr), "%u", (unsigned)uid);
    int pfd[2];
    if (pipe(pfd) != 0) return 0;

    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_adddup2(&fa, pfd[1], STDOUT_FILENO);
    posix_spawn_file_actions_addclose(&fa, pfd[0]);
    posix_spawn_file_actions_addclose(&fa, pfd[1]);

    char *argv[] = {
        (char *)"/bin/launchctl", (char *)"asuser", uidStr,
        (char *)selfPath, (char *)"--get-hz", NULL
    };
    pid_t pid = 0;
    int rc = posix_spawn(&pid, "/bin/launchctl", &fa, NULL, argv, environ);
    posix_spawn_file_actions_destroy(&fa);
    close(pfd[1]);

    int hz = 0;
    if (rc == 0) {
        char buf[64] = {};
        ssize_t n = read(pfd[0], buf, sizeof(buf) - 1);
        if (n > 0) hz = atoi(buf);
        int st = 0;
        while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
    }
    close(pfd[0]);
    return (hz >= 30 && hz <= 240) ? hz : 0;
}

static int readKernelDpuHz(void) {
    int hz = 0;
    size_t len = sizeof(hz);
    if (sysctlbyname("hw.baldur_dpu_refresh_hz", &hz, &len, NULL, 0) == 0 && hz >= 30 && hz <= 240) {
        return hz;
    }
    return 0;
}

static void writeKernelDpuHz(int targetHz) {
    int cur = readKernelDpuHz();
    if (cur == targetHz) return;
    int val = targetHz;
    (void)sysctlbyname("hw.baldur_dpu_refresh_hz", NULL, NULL, &val, sizeof(val));
}

static void setUserDisplayHz(uid_t uid, const char *selfPath, int targetHz) {
    if (uid >= 500) {
        char uidStr[32], hzStr[16];
        snprintf(uidStr, sizeof(uidStr), "%u", (unsigned)uid);
        snprintf(hzStr, sizeof(hzStr), "%d", targetHz);
        char *argv[] = {
            (char *)"/bin/launchctl", (char *)"asuser", uidStr,
            (char *)selfPath, (char *)"--set-hz", hzStr, NULL
        };
        (void)runSpawn("/bin/launchctl", argv);
    }
    /* Always ensure kernel DPU13 + IOMFB pacing match targetHz (works on Lock Screen too). */
    writeKernelDpuHz(targetHz);
}

static void *sleepWaitThread(void *) {
    uint64_t seen = 0;
    size_t len = sizeof(seen);
    (void)sysctlbyname("hw.baldur_sleep_req", &seen, &len, NULL, 0);

    while (!gStop) {
        uint64_t next = seen;
        len = sizeof(next);
        int rc = sysctlbyname("hw.baldur_sleep_wait", &next, &len, &seen, sizeof(seen));
        if (gStop) break;
        if (rc != 0) {
            if (errno == EINTR) continue;
            if (errno == ENOENT) {
                /* Older kernel without hw.baldur_sleep_wait; stay quiet until exit. */
                sleep(30);
                continue;
            }
            sleep(1);
            continue;
        }
        if (next != seen) {
            seen = next;
            if ((next & 1ULL) != 0ULL) {
                /* Power button short press: give loginwindow 180ms to process Ctrl+Cmd+Q lock
                 * before blanking the display so the screen never wakes back up on lock-UI draw. */
                usleep(180000);
            }
            triggerDisplaySleepNow();
        }
    }
    return NULL;
}

static int readLowPowerState(int notifyToken) {
    uint64_t st = 0;
    if (notifyToken >= 0 && notify_get_state(notifyToken, &st) == NOTIFY_STATUS_OK && st <= 1) {
        return (int)st;
    }
    int pm = 0;
    size_t len = sizeof(pm);
    if (sysctlbyname("kern.unixnu_power_mode", &pm, &len, NULL, 0) == 0 && pm == 1) {
        return 1;
    }
    return 0;
}

int main(int argc, char **argv) {
    @autoreleasepool {
        if (argc >= 2 && strcmp(argv[1], "--get-hz") == 0) {
            return cmdGetHz();
        }
        if (argc >= 3 && strcmp(argv[1], "--set-hz") == 0) {
            return cmdSetHz(atoi(argv[2]));
        }

        signal(SIGABRT, onFatalSignal);
        signal(SIGSEGV, onFatalSignal);
        signal(SIGBUS, onFatalSignal);
        signal(SIGTERM, SIG_IGN);
        signal(SIGINT, SIG_IGN);
        signal(SIGHUP, SIG_IGN);

        recoverOrphanFrozenOnStartup();

        gFreezeQueue = dispatch_queue_create("org.unixnu.baldur-powerd.freeze", DISPATCH_QUEUE_SERIAL);
        const int exitSigs[3] = { SIGTERM, SIGINT, SIGHUP };
        for (int i = 0; i < 3; ++i) {
            gSigSources[i] = dispatch_source_create(DISPATCH_SOURCE_TYPE_SIGNAL,
                                                    (uintptr_t)exitSigs[i], 0, gFreezeQueue);
            dispatch_source_set_event_handler(gSigSources[i], ^{
                gStop = 1;
                cancelFreezeTimersLocked();
                thawAllLocked("daemon-exit");
                _exit(0);
            });
            dispatch_resume(gSigSources[i]);
        }

        const char *selfPath = (argc > 0 && argv[0] && argv[0][0] == '/')
            ? argv[0] : "/Library/UniXNU/baldur-powerd";

        pthread_t tid;
        if (pthread_create(&tid, NULL, sleepWaitThread, NULL) == 0) {
            pthread_detach(tid);
        }
        pthread_t pmTid;
        if (pthread_create(&pmTid, NULL, pmStateWatchThread, NULL) == 0) {
            pthread_detach(pmTid);
        }

        __block int savedHz = 165;
        __block int lastLpm = -1;
        __block int lpmToken = -1;

        dispatch_queue_t q = dispatch_queue_create("org.unixnu.baldur-powerd.lpm", DISPATCH_QUEUE_SERIAL);
        void (^applyLpm)(void) = ^{
            if (access("/etc/baldur-no-lpm-hz", F_OK) == 0) return;
            const int lpm = readLowPowerState(lpmToken);
            if (lpm == lastLpm) return;
            uid_t uid = 0;
            bool hasUser = getConsoleUid(&uid);
            if (lpm == 1) {
                int cur = hasUser ? queryUserDisplayHz(uid, selfPath) : 0;
                if (cur <= 0) cur = readKernelDpuHz();
                if (cur > 60) savedHz = cur;
                setUserDisplayHz(hasUser ? uid : 0, selfPath, 60);
            } else if (lastLpm == 1) {
                setUserDisplayHz(hasUser ? uid : 0, selfPath, savedHz > 60 ? savedHz : 165);
            }
            lastLpm = lpm;
        };

        (void)notify_register_dispatch("com.apple.system.lowpowermode", &lpmToken, q, ^(int) {
            /* Give unixnu-power-bridge 150ms to sync kern.unixnu_power_mode. */
            dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 150 * NSEC_PER_MSEC), q, applyLpm);
        });
        int pwrSrcToken = -1;
        (void)notify_register_dispatch("com.apple.system.powersources.source", &pwrSrcToken, q, ^(int) {
            dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 300 * NSEC_PER_MSEC), q, applyLpm);
        });

        /* Apply initial state shortly after WindowServer/ConsoleUser is ready. */
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 4 * NSEC_PER_SEC), q, applyLpm);

        dispatch_main();
    }
    return 0;
}
