/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Lenovo Legion Tab Y700 Gen 5 (TB323FU / baldur, SM8850P / Kaanapali)
 * Native macOS System Sleep Phase 1 Coordinator (`platform-sleep=1`):
 *   - Quiesces the panel, GPU load vote, CPUFreq and ADSP at the kernel
 *     sleep boundary. The GPU's steady PERF hold is independent of this vote.
 *   - Registers ArmCpu platform-sleep board callbacks + lock-free wake poll (500 ms by default)
 *     on PMK8850 PON_HLOS (0x013 reg 0x10 bit 7) and TLMM GPIO 65 (Hall lid sensor),
 *     without enabling forbidden TLMM summary GIC INTID 240.
 *   - Exposes hw.baldur_sleep_stats, hw.baldur_sleep_wake_after, hw.baldur_sleep_psci.
 */
#include <stdint.h>
#include <string.h>

#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOBSD.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOMessage.h>
#include <IOKit/IONotifier.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <kern/clock.h>
#include <kern/thread_call.h>
#include <mach/mach_time.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <sys/sysctl.h>

#include "BaldurQcomRpmh.h"
#include "BaldurSleepStats.h"
#include "BaldurHardware.h"
#include "BaldurPlatformIpc.h"
#include "../BaldurArmCpu/ArmCpuSleep.h"

extern "C" {
/* Private osfmk/arm/machine_routines.h entry, hidden from IOKit headers. */
uint64_t ml_get_hwclock(void);
extern volatile struct armcpu_sleep_stats armcpu_sleep_stats __attribute__((weak_import));
extern volatile uint32_t armcpu_sleep_deep[ARMCPU_SLEEP_DEEP_SLOTS] __attribute__((weak_import));
extern volatile int32_t armcpu_sleep_last_cpu_off_rc __attribute__((weak_import));
extern volatile int32_t armcpu_psci_osi_rc __attribute__((weak_import));
int armcpu_sleep_register(const struct armcpu_sleep_board *board) __attribute__((weak_import));
int armcpu_sleep_register_poll(int (*poll_wake)(void), uint32_t poll_ms) __attribute__((weak_import));
int armcpu_sleep_wake_after_control(int set, uint32_t seconds) __attribute__((weak_import));
int armcpu_sleep_psci_control(int set, uint32_t value) __attribute__((weak_import));
int armcpu_sleep_is_enabled(void) __attribute__((weak_import));

int baldur_adsp_sleep_notify(bool awake, uint32_t *observed) __attribute__((weak_import));
int baldur_adsp_lp0_status(char *buf, size_t len) __attribute__((weak_import));
void baldur_dpu_sleep_quiesce(bool entering) __attribute__((weak_import));
void baldur_a840_sleep_quiesce(bool entering) __attribute__((weak_import));
}

namespace {

constexpr uint32_t kPonPpid       = BALDUR_SPMI_PON_PPID;
constexpr uint8_t  kPonIntRtSts   = 0x10U;
constexpr uint8_t  kPonIntLatSts  = 0x18U;
constexpr uint32_t kHallGpioPin   = 65U;

struct SleepWakePollHw {
	IOMemoryMap      *ponMap;
	volatile uint8_t *ponChVa;
	int               ponApid;
	IOMemoryMap      *hallMap;
	volatile uint8_t *hallPinVa;
	BaldurPonPoll     key;
	uint8_t           baseHallIn;
	uint32_t          lastWakeSrc; /* 0=timer, 1=PON level, 2=Hall, 3=PON latch */
	uint32_t          polls, failures;
	uint8_t           initialRt, initialLat, lastRt, lastLat;
};

static SleepWakePollHw gWakeHw = { .ponApid = -1 };
static IONotifier     *gSleepNotifier = nullptr;
static thread_call_t   gSleepRetryCall = nullptr;
static uint32_t        gSleepStarted = 0U;
static int             gPollMs = 0;
static volatile uint32_t gSystemSleeping = 0U;
static volatile uint32_t gWillSleepCount = 0U;
static volatile uint32_t gDidWakeCount = 0U;
static BaldurSleepCycle gPmCycle = {};
static uint64_t gPmStart, gPrepareTick, gRestoreTick, gPmEnd;
static uint32_t gPmCanceled;
static uint64_t        gCntFrqHz = 19200000ULL;

inline uint32_t mmioRd32(volatile uint8_t *base, uint32_t off)
{
	const uint32_t v = *reinterpret_cast<volatile uint32_t *>(base + off);
	__asm__ volatile("dsb ld" ::: "memory");
	return v;
}

inline void mmioWr32(volatile uint8_t *base, uint32_t off, uint32_t v)
{
	__asm__ volatile("dsb st" ::: "memory");
	*reinterpret_cast<volatile uint32_t *>(base + off) = v;
	__asm__ volatile("dsb sy" ::: "memory");
}

/* Lock-free, IRQ-masked-safe single-byte SPMI Observer read for sleepBootWait(). */
bool spmiObsRead8Raw(volatile uint8_t *ch, uint8_t reg, uint8_t *out)
{
	if (!ch || !out) return false;
	mmioWr32(ch, 0x00U, (1U << 27) | ((uint32_t)reg << 4));
	for (unsigned i = 0; i < 4000U; ++i) {
		const uint32_t st = mmioRd32(ch, 0x08U);
		if (st & 1U) {
			if (st & 0xEU) return false;
			*out = static_cast<uint8_t>(mmioRd32(ch, 0x18U) & 0xFFU);
			return true;
		}
	}
	return false;
}

/* Fixed-address, read-only sampling. The board callbacks run after other
 * CPUs have stopped and before they resume. No allocation, trigger, ACK
 * or read/modify/write of any TCS in either callback. */
struct SleepTcs {
	uint32_t status, wait, enable, addr, data;
};
struct SleepRsc {
	uint32_t amc[3];
	SleepTcs set[4];
};
static struct {
	IOMemoryMap *map;
	volatile uint8_t *base;
	uint32_t id, cfg, commands;
	QcomRscLayout layout;
	SleepRsc pre, post;
} gRsc;

static void prepareRsc()
{
	IODeviceMemory *mem = IODeviceMemory::withRange(BALDUR_APPS_RSC_DRV2_PA, 0x4000U);
	if (!mem) return;
	gRsc.map = mem->map(kIOMapAnywhere | kIOMapInhibitCache | kIOMapReadOnly);
	mem->release();
	if (!gRsc.map) return;
	volatile uint8_t *base = reinterpret_cast<volatile uint8_t *>(gRsc.map->getVirtualAddress());
	if (!base) return;
	gRsc.id = mmioRd32(base, 0);
	gRsc.cfg = mmioRd32(base, 0x0cU);
	gRsc.commands = baldur_rsc_commands(gRsc.id, gRsc.cfg);
	if (!gRsc.commands) return;
	gRsc.layout = qcom_rsc_layout(gRsc.id);
	__atomic_store_n(&gRsc.base, base, __ATOMIC_RELEASE);
}

static void sampleRsc(SleepRsc &r)
{
	volatile uint8_t *base = __atomic_load_n(&gRsc.base, __ATOMIC_ACQUIRE);
	if (!base) return;
	const QcomRscLayout &l = gRsc.layout;
	/* No CONTROL_TCS on this channel. Observe the three active statuses
	 * to distinguish an unfinished transfer from an empty sleep set. */
	for (unsigned i = 0; i < 3; ++i)
		r.amc[i] = mmioRd32(base, BALDUR_APPS_RSC_TCS_OFF + i * l.tcs_stride + l.status);
	for (unsigned i = 0; i < 4; ++i) {
		const uint32_t off = BALDUR_APPS_RSC_TCS_OFF + (3U + i) * l.tcs_stride;
		SleepTcs &s = r.set[i];
		s.status = mmioRd32(base, off + l.status);
		s.wait = mmioRd32(base, off + l.wait_for_cmpl);
		s.enable = mmioRd32(base, off + l.cmd_enable);
		s.addr = s.data = 0;
		/* Report only the first enabled command. Disabled slots may be stale. */
		const uint32_t active = s.enable & ((1U << gRsc.commands) - 1U);
		if (active) {
			const uint32_t cmd = off + (uint32_t)__builtin_ctz(active) * l.cmd_stride;
			s.addr = mmioRd32(base, cmd + l.cmd_addr);
			s.data = mmioRd32(base, cmd + l.cmd_data);
		}
	}
}

static void preparePeerMap();
static void resolveSleepPeers();
static void sampleSleepPeers(bool entering);
static inline uint64_t sleepSampleTick();

void baldurSleepBoardPrepare(void)
{
	__atomic_store_n(&gPrepareTick, sleepSampleTick(), __ATOMIC_RELEASE);
	sampleSleepPeers(true);
	sampleRsc(gRsc.pre);
	gWakeHw.lastWakeSrc = 0;
	gWakeHw.polls = gWakeHw.failures = 0;
	uint8_t rt = 0, lat = 0;
	const bool rtOk = spmiObsRead8Raw(gWakeHw.ponChVa, kPonIntRtSts, &rt);
	const bool latOk = spmiObsRead8Raw(gWakeHw.ponChVa, kPonIntLatSts, &lat);
	gWakeHw.initialRt = gWakeHw.lastRt = rt;
	gWakeHw.initialLat = gWakeHw.lastLat = lat;
	gWakeHw.key = {true, false};
	(void)gWakeHw.key.sample(rtOk, rt, latOk, lat);
	if (!rtOk || !latOk) ++gWakeHw.failures;
	if (gWakeHw.hallPinVa) {
		gWakeHw.baseHallIn = static_cast<uint8_t>(mmioRd32(gWakeHw.hallPinVa, 0x04U) & 1U);
	}
}

void baldurSleepBoardRestore(void)
{
	sampleSleepPeers(false);
	sampleRsc(gRsc.post);
	__atomic_store_n(&gRestoreTick, sleepSampleTick(), __ATOMIC_RELEASE);
}

int baldurSleepPollWake(void)
{
	if (gWakeHw.ponChVa) {
		++gWakeHw.polls;
		uint8_t rt = 0, lat = 0;
		const bool rtOk = spmiObsRead8Raw(gWakeHw.ponChVa, kPonIntRtSts, &rt);
		const bool latOk = spmiObsRead8Raw(gWakeHw.ponChVa, kPonIntLatSts, &lat);
		gWakeHw.lastRt = rt;
		gWakeHw.lastLat = lat;
		if (!rtOk || !latOk) ++gWakeHw.failures;
		gWakeHw.lastWakeSrc = gWakeHw.key.sample(rtOk, rt, latOk, lat);
		if (gWakeHw.lastWakeSrc) return 1;
	}
	if (gWakeHw.hallPinVa) {
		const uint8_t cur = static_cast<uint8_t>(mmioRd32(gWakeHw.hallPinVa, 0x04U) & 1U);
		if (cur != gWakeHw.baseHallIn) {
			gWakeHw.lastWakeSrc = 2U;
			return 1;
		}
	}
	return 0;
}

static const struct armcpu_sleep_board gBaldurSleepBoard = {
	.prepare        = &baldurSleepBoardPrepare,
	.should_wake    = nullptr,
	.restore        = &baldurSleepBoardRestore,
	.wake_spis      = nullptr,
	.wake_spi_count = 0U,
	.tick           = nullptr,
	.tick_s         = 0U,
};

/* A successful doorbell is not a remote acknowledgement. Record the
 * actual SMEM word and the local send result separately for each edge. */
struct AdspEdge {
	int rc;
	uint32_t value, sent;
};
static AdspEdge gAdspSuspend, gAdspResume;

static void notifyAdsp(bool awake)
{
	AdspEdge &edge = awake ? gAdspResume : gAdspSuspend;
	uint32_t value = 0;
	const int rc = baldur_adsp_sleep_notify ?
	    baldur_adsp_sleep_notify(awake, &value) : -ENODEV;
	__atomic_store_n(&edge.value, value, __ATOMIC_RELAXED);
	if (rc == 1) __atomic_fetch_add(&edge.sent, 1U, __ATOMIC_RELAXED);
	__atomic_store_n(&edge.rc, rc, __ATOMIC_RELEASE);
}

IOReturn baldurSleepWakeInterest(void *target, void *refCon, UInt32 messageType,
                                 IOService *provider, void *messageArgument, vm_size_t argSize)
{
	(void)target; (void)refCon; (void)provider; (void)messageArgument; (void)argSize;
	/* Synchronous kernel interest. IOServicePM initializes returnValue to
	 * zero and marks the reply complete on return. The argument points to
	 * a notification structure, not an asynchronous powerRef. */
	switch (messageType) {
	case kIOMessageSystemWillSleep:
		if (!gPmCycle.transition(true)) break;
		__atomic_store_n(&gSystemSleeping, 1U, __ATOMIC_RELEASE);
		__atomic_store_n(&gPmStart, sleepSampleTick(), __ATOMIC_RELAXED);
		__atomic_store_n(&gPrepareTick, 0ULL, __ATOMIC_RELAXED);
		__atomic_store_n(&gRestoreTick, 0ULL, __ATOMIC_RELAXED);
		__atomic_store_n(&gPmEnd, 0ULL, __ATOMIC_RELAXED);
		__atomic_fetch_add(&gWillSleepCount, 1U, __ATOMIC_RELAXED);
		resolveSleepPeers();
		notifyAdsp(false);
		if (baldur_dpu_sleep_quiesce) baldur_dpu_sleep_quiesce(true);
		if (baldur_a840_sleep_quiesce) baldur_a840_sleep_quiesce(true);
		baldur_cpufreq_wake_now();
		break;
	case kIOMessageSystemWillNotSleep:
	case kIOMessageSystemHasPoweredOn:
		if (!gPmCycle.transition(false)) break;
		__atomic_store_n(&gPmEnd, sleepSampleTick(), __ATOMIC_RELEASE);
		if (messageType == kIOMessageSystemWillNotSleep)
			__atomic_fetch_add(&gPmCanceled, 1U, __ATOMIC_RELAXED);
		__atomic_store_n(&gSystemSleeping, 0U, __ATOMIC_RELEASE);
		notifyAdsp(true);
		if (baldur_a840_sleep_quiesce) baldur_a840_sleep_quiesce(false);
		if (baldur_dpu_sleep_quiesce) baldur_dpu_sleep_quiesce(false);
		baldur_cpufreq_wake_now();
		__atomic_fetch_add(&gDidWakeCount, 1U, __ATOMIC_RELEASE);
		break;
	default:
		break;
	}
	return kIOReturnSuccess;
}

void prepareWakePollHardware(void)
{
	uint64_t frq = 0ULL;
	__asm__ volatile("mrs %0, cntfrq_el0" : "=r"(frq));
	if (frq >= 1000000ULL) gCntFrqHz = frq;

	/* Pre-map SPMI Observer channel for PMK8850 PON_HLOS (bus 0, PPID 0x013). */
	uint32_t apid = 0U, owner = 0xFFU;
	uint8_t ptype = 0U, psub = 0U;
	if (baldur_spmi_probe_channel(0U, kPonPpid, &apid, &owner, &ptype, &psub) == 0) {
		uint32_t stride = 0x20U;
		if (IODeviceMemory *cm = IODeviceMemory::withRange(BALDUR_SPMI_CORE_PA, 0x1000ULL)) {
			if (IOMemoryMap *cmap = cm->map(kIOMapAnywhere | kIOMapInhibitCache)) {
				const uint32_t ver = mmioRd32(reinterpret_cast<volatile uint8_t *>(cmap->getVirtualAddress()), 0x00U);
				stride = (ver >= 0x80000000U) ? 0x20U : 0x1000U;
				cmap->release();
			}
			cm->release();
		}
		const uint64_t off = (uint64_t)apid * stride;
		const uint64_t pageBase = BALDUR_SPMI_OBSRVR_PA + (off & ~0x3FFFULL);
		const uint32_t pageOff  = static_cast<uint32_t>(off & 0x3FFFULL);
		if (IODeviceMemory *pm = IODeviceMemory::withRange(pageBase, 0x4000ULL)) {
			gWakeHw.ponMap = pm->map(kIOMapAnywhere | kIOMapInhibitCache);
			pm->release();
			if (gWakeHw.ponMap) {
				gWakeHw.ponChVa = reinterpret_cast<volatile uint8_t *>(gWakeHw.ponMap->getVirtualAddress()) + pageOff;
				gWakeHw.ponApid = static_cast<int>(apid);
			}
		}
	}

	/* Pre-map TLMM GPIO 65 (Hall magnetic lid sensor), 16 KiB-aligned for VM16K. */
	const uint64_t hallOff  = (uint64_t)kHallGpioPin * BALDUR_TLMM_PIN_STRIDE;
	const uint64_t hallBase = BALDUR_TLMM_PA + (hallOff & ~0x3FFFULL);
	const uint32_t hallSub  = static_cast<uint32_t>(hallOff & 0x3FFFULL);
	if (IODeviceMemory *hm = IODeviceMemory::withRange(hallBase, 0x4000ULL)) {
		gWakeHw.hallMap = hm->map(kIOMapAnywhere | kIOMapInhibitCache);
		hm->release();
		if (gWakeHw.hallMap) {
			gWakeHw.hallPinVa = reinterpret_cast<volatile uint8_t *>(gWakeHw.hallMap->getVirtualAddress()) + hallSub;
		}
	}
}

void sleepInterestRetryWorker(thread_call_param_t, thread_call_param_t)
{
	prepareWakePollHardware();
	preparePeerMap();
	prepareRsc();
	if (!gSleepNotifier) {
		/* Legacy app notifications also fire at the start of DarkWake.
		 * Wait for kernel clients so pending users of audio and graphics
		 * can finish before we quiesce the hardware. */
		gSleepNotifier = registerPrioritySleepWakeInterest(&baldurSleepWakeInterest, nullptr, nullptr);
	}
	if (armcpu_sleep_is_enabled && armcpu_sleep_is_enabled() != 0) {
		if (armcpu_sleep_register) (void)armcpu_sleep_register(&gBaldurSleepBoard);
		if (armcpu_sleep_register_poll && (gWakeHw.ponChVa || gWakeHw.hallPinVa)) {
			if (!armcpu_sleep_register_poll(&baldurSleepPollWake, 500U))
				__atomic_store_n(&gPollMs, 500, __ATOMIC_RELEASE);
		}
	}
	baldur_boot_log("BALDUR-SLEEP: ready=%u notifier=%u pon_apid=%d hall=%u\n",
	                (armcpu_sleep_is_enabled && armcpu_sleep_is_enabled()) ? 1U : 0U,
	                gSleepNotifier ? 1U : 0U, gWakeHw.ponApid, gWakeHw.hallPinVa ? 1U : 0U);
}

/* XNU clock_initialize_calendar() and clock_wakeup_calendar_legacy() use
 * this pair to subtract active time from elapsed time.  ml_get_hwclock()
 * scales CNTVCT (19.2 MHz here) to the kernel timebase without the per-CPU
 * sleep offset.  Sample both on one core, before converting or copying out. */
static uint64_t
sleep_clock_us(uint64_t *absolute)
{
	const boolean_t irqs = ml_set_interrupts_enabled(FALSE);
	if (absolute) *absolute = mach_absolute_time();
	const uint64_t continuous = ml_get_hwclock();
	(void)ml_set_interrupts_enabled(irqs);
	uint64_t ns;
	absolutetime_to_nanoseconds(continuous, &ns);
	return ns / 1000U;
}

static int
sleep_clock_read SYSCTL_HANDLER_ARGS
{
	(void)oidp; (void)arg1;
	if (arg2 == 0) {
		const uint32_t seconds = static_cast<uint32_t>(sleep_clock_us(nullptr) / USEC_PER_SEC);
		return SYSCTL_OUT(req, &seconds, sizeof(seconds));
	}
	/* CoreTime asks for a scalar. XNU asks for the latched pair through
	 * kernel_sysctlbyname. A size query describes the scalar form. */
	struct {
		uint64_t monotonic_time_usec;
		uint64_t mach_time;
	} sample;
	const bool pair = req->oldptr && req->oldlen > sizeof(uint64_t);
	if (req->oldptr && req->oldlen < (pair ? sizeof(sample) : sizeof(uint64_t))) return ENOMEM;
	sample.monotonic_time_usec = sleep_clock_us(&sample.mach_time);
	return SYSCTL_OUT(req, &sample, pair ? sizeof(sample) : sizeof(uint64_t));
}

/* CNTVCT starts over on a cold boot. Derive its initial UTC offset from
 * the live calendar and keep subsequent CoreTime corrections in RAM only. */
static int
sleep_clock_offset SYSCTL_HANDLER_ARGS
{
	(void)oidp; (void)arg1; (void)arg2;
	if (req->newptr && !IOCurrentTaskHasEntitlement("com.apple.private.settime")) return EPERM;
	static int64_t correction = INT64_MIN;
	int64_t value = __atomic_load_n(&correction, __ATOMIC_ACQUIRE);
	if (value == INT64_MIN) {
		clock_sec_t sec;
		clock_usec_t usec;
		clock_get_calendar_microtime(&sec, &usec);
		value = static_cast<int64_t>(sec) * USEC_PER_SEC + usec - static_cast<int64_t>(sleep_clock_us(nullptr));
	}
	if (req->oldptr || !req->newptr) {
		const int err = SYSCTL_OUT(req, &value, sizeof(value));
		if (err || !req->newptr) return err;
	}
	if (req->newlen != sizeof(value)) return EINVAL;
	const int err = SYSCTL_IN(req, &value, sizeof(value));
	if (!err) __atomic_store_n(&correction, value, __ATOMIC_RELEASE);
	return err;
}

static int64_t gClockResolutionUs = 1; /* 19.2 MHz counter, exported in whole microseconds */
SYSCTL_PROC(_kern, OID_AUTO, monotonicclock, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_KERN | CTLFLAG_LOCKED,
    NULL, 0, sleep_clock_read, "IU", "Always-on seconds");
SYSCTL_PROC(_kern, OID_AUTO, monotonicclock_usecs, CTLTYPE_QUAD | CTLFLAG_RD | CTLFLAG_KERN | CTLFLAG_LOCKED,
    NULL, 1, sleep_clock_read, "Q", "Always-on microseconds and optional mach absolute ticks");
SYSCTL_QUAD(_kern, OID_AUTO, monotonicclock_rate_usecs, CTLFLAG_RD | CTLFLAG_KERN | CTLFLAG_LOCKED,
    &gClockResolutionUs, "Clock resolution in microseconds");
/* The single 'c' in monotoniclock_offset_usecs matches CoreTime. */
SYSCTL_PROC(_kern, OID_AUTO, monotoniclock_offset_usecs, CTLTYPE_QUAD | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
    NULL, 0, sleep_clock_offset, "Q", "Per-boot UTC offset for CoreTime in microseconds");

/* Kaanapali v6 exposes sleep counters through CPUCP telemetry. Its v4
 * fixed offsets do not apply. Query on demand in thread context only.
 * No SCMI access from the interrupts-masked suspend / resume path. */
struct SleepStatsView {
	IOMemoryMap *mapping = nullptr;
	volatile uint8_t *p = nullptr;

	~SleepStatsView() { if (mapping) mapping->release(); }

	bool open(uint64_t pa, uint32_t bytes, IOOptionBits cache = kIOMapInhibitCache)
	{
		if (!pa || (pa & 7U)) return false;
		const uint32_t off = pa & 0x3fffU;
		const uint64_t len = (off + bytes + 0x3fffULL) & ~0x3fffULL;
		IODeviceMemory *mem = IODeviceMemory::withRange(pa - off, len);
		if (!mem) return false;
		mapping = mem->map(kIOMapAnywhere | cache | kIOMapReadOnly);
		mem->release();
		if (!mapping || !mapping->getVirtualAddress()) return false;
		p = reinterpret_cast<volatile uint8_t *>(mapping->getVirtualAddress()) + off;
		return true;
	}

	uint64_t read64(uint32_t off) const
	{
		const uint64_t v = *reinterpret_cast<volatile uint64_t *>(p + off);
		__asm__ volatile("dsb ld" ::: "memory");
		return v;
	}
};

static bool cpuStatsRange(uint64_t pa, uint32_t bytes)
{
	/* CPUCP SRAM, CPUSS statistics and the reserved CPUCP PDP region. */
	return !(pa & 7U) && bytes <= 0x4000U &&
	    ((pa >= 0x1d838000ULL && pa <= 0x1d840000ULL - bytes) ||
	     (pa >= 0x18870000ULL && pa <= 0x18874000ULL - bytes) ||
	     (pa >= 0x81200000ULL && pa <= 0x81400000ULL - bytes));
}

struct CpuSleepCounters {
	uint64_t pa, values, names;
	uint32_t count;
	uint64_t pair[5][2];
	char ss3name[2][17];
};

static int cpuSleepCounters(CpuSleepCounters &s)
{
	const int rc = baldur_cpucp_telemetry_base(&s.pa);
	if (rc) return rc;
	SleepStatsView hdr, values, names;
	if (!cpuStatsRange(s.pa, 48) || !hdr.open(s.pa, 48)) return ENXIO;
	s.count = mmioRd32(hdr.p, 0x1c);
	s.names = hdr.read64(0x20);
	s.values = hdr.read64(0x28);
	/* v6 indices from the board driver, with a separate 64-bit tenure
	 * immediately following each entry count. Only core 0 is sampled. */
	constexpr uint32_t id[] = {16, 32, 52, 54, 60};
	constexpr uint32_t need = 62;
	if (s.count < need || s.count > 4096 || !cpuStatsRange(s.values, need * 8) ||
	    !values.open(s.values, need * 8)) return ENODATA;
	if (cpuStatsRange(s.names, need * 16) && names.open(s.names, need * 16)) {
		for (unsigned i = 0; i < 2; ++i) {
			for (unsigned j = 0; j < 4; ++j) {
				const uint32_t word = mmioRd32(names.p, (60 + i) * 16 + j * 4);
				memcpy(&s.ss3name[i][j * 4], &word, 4);
			}
			for (char &c : s.ss3name[i]) if (c && (c < '!' || c > '~')) c = '_';
		}
	}
	for (unsigned attempt = 0; attempt < 4; ++attempt) {
		if (mmioRd32(hdr.p, 8) & 1U) { IODelay(5); continue; }
		bool stable = true;
		for (unsigned i = 0; i < sizeof(id) / sizeof(id[0]); ++i) {
			const uint32_t off = id[i] * 8;
			s.pair[i][0] = values.read64(off);
			s.pair[i][1] = values.read64(off + 8);
			if (s.pair[i][0] != values.read64(off)) stable = false;
		}
		if (stable && !(mmioRd32(hdr.p, 8) & 1U)) return 0;
	}
	bzero(s.pair, sizeof(s.pair));
	return EAGAIN;
}

/* rpmh-stats-v4, three 32-byte records. Keep the firmware's raw
 * accumulated ticks separate from any currently open interval. */
static int readSleepRecord(const SleepStatsView &ram, uint32_t off, RpmhSleepCounter &r)
{
	r.tag = mmioRd32(ram.p, off);
	r.count = mmioRd32(ram.p, off + 4);
	r.entry = ram.read64(off + 8);
	r.exit = ram.read64(off + 16);
	r.ticks = ram.read64(off + 24);
	if (r.count != mmioRd32(ram.p, off + 4) ||
	    r.entry != ram.read64(off + 8) || r.exit != ram.read64(off + 16) ||
	    r.ticks != ram.read64(off + 24)) return EAGAIN;
	return 0;
}

/* The sleep window excludes powerd's DarkWake hold and userspace resume.
 * Map once on the startup worker. Resolve SMEM items in the PM thread
 * before each cycle, never in the IRQ-masked board callbacks. */
/* Keep ISB and MRS on separate lines in Darwin arm64 assembly. */
static inline uint64_t sleepSampleTick()
{
	uint64_t value;
	__asm__ volatile("isb\n\tmrs %0, cntvct_el0" : "=r"(value) :: "memory");
	return value;
}

struct PeerWindow {
	const char *name;
	uint16_t host, item;
	uint32_t off;
	int lookup;
	BaldurSleepSample before, after;
};
static PeerWindow gSleepPeers[] = {
	{"apss", QCOM_SMEM_HOST_GLOBAL, 631, 0, ENODATA, {}, {}}, {"adsp", 2, 606, 0, ENODATA, {}, {}},
	{"cdsp", 5, 607, 0, ENODATA, {}, {}}, {"soccp", 19, 607, 0, ENODATA, {}, {}},
};
static IOMemoryMap *gPeerMap;
static volatile uint8_t *gPeerBase;

static void preparePeerMap()
{
	if (gPeerMap) return;
	SleepStatsView ram;
	if (!ram.open(BALDUR_SMEM_PA, BALDUR_SMEM_SIZE, kIOMapWriteCombineCache)) return;
	gPeerMap = ram.mapping;
	ram.mapping = nullptr;
	__atomic_store_n(&gPeerBase, ram.p, __ATOMIC_RELEASE);
}

static void resolveSleepPeers()
{
	const QcomSmem smem = {__atomic_load_n(&gPeerBase, __ATOMIC_ACQUIRE), (uint32_t)BALDUR_SMEM_SIZE};
	for (PeerWindow &peer : gSleepPeers) {
		peer.lookup = smem.base ? baldur_sleep_item(smem, peer.host, peer.item, peer.off) : ENXIO;
		peer.before.when = peer.after.when = 0;
	}
}

static void sampleSleepPeers(bool entering)
{
	SleepStatsView ram;
	ram.p = __atomic_load_n(&gPeerBase, __ATOMIC_ACQUIRE);
	for (PeerWindow &peer : gSleepPeers) {
		BaldurSleepSample &s = entering ? peer.before : peer.after;
		s.rc = ram.p ? peer.lookup : ENXIO;
		if (s.rc) continue;
		s.rc = readSleepRecord(ram, peer.off, s.record);
		s.when = sleepSampleTick();
	}
}

static int
sleep_window_read SYSCTL_HANDLER_ARGS
{
	(void)oidp; (void)arg1; (void)arg2;
	char buf[640] = {};
	if (!req->oldptr) return SYSCTL_OUT(req, buf, sizeof(buf));
	if (baldur_system_is_sleeping()) return EBUSY;
	const uint32_t wake = __atomic_load_n(&gDidWakeCount, __ATOMIC_ACQUIRE);
	int n = snprintf(buf, sizeof(buf), "wake=%u hz=%llu", wake, (unsigned long long)gCntFrqHz);
	if (n < 0 || (size_t)n >= sizeof(buf)) return EOVERFLOW;
	for (const PeerWindow &peer : gSleepPeers) {
		const BaldurSleepSample &a = peer.before, &b = peer.after;
		uint64_t ticks = 0;
		const bool valid = wake && baldur_sleep_diff(a, b, ticks);
		const int rc = valid ? 0 : (!wake ? ENODATA : (a.rc ? a.rc : (b.rc ? b.rc : EAGAIN)));
		const int k = snprintf(buf + n, sizeof(buf) - n, " %s=%d/%u/%u/%u/%llu/%llu",
		    peer.name, rc, valid && a.record.entry > a.record.exit ? 1U : 0U,
		    valid && b.record.entry > b.record.exit ? 1U : 0U,
		    valid ? b.record.count - a.record.count : 0U, (unsigned long long)ticks,
		    (unsigned long long)(valid ? b.when - a.when : 0));
		if (k < 0 || (size_t)k >= sizeof(buf) - n) return EOVERFLOW;
		n += k;
	}
	if (baldur_system_is_sleeping() ||
	    __atomic_load_n(&gDidWakeCount, __ATOMIC_ACQUIRE) != wake) return EAGAIN;
	return SYSCTL_OUT(req, buf, (size_t)n + 1U);
}
SYSCTL_PROC(_hw, OID_AUTO, baldur_sleep_window, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    NULL, 0, sleep_window_read, "A", "Sleep peers: rc/open before/open after/count delta/asleep ticks/window ticks");

static int rpmhSleepCounters(RpmhSleepCounter (&out)[3])
{
	SleepStatsView ram;
	if (!ram.open(0x0c3f0000ULL, 0x400)) return ENXIO;
	for (unsigned i = 0; i < 3; ++i) {
		const uint32_t off = 0x48 + i * 32;
		RpmhSleepCounter &r = out[i];
		const int rc = readSleepRecord(ram, off, r);
		if (rc) return rc;
		if (!r.tag || r.tag == UINT32_MAX) return ENODATA;
	}
	return 0;
}

/* Consult only the seven peers declared by the board. CDSP, SOCCP and
 * DCP use the same item number in different private partitions. */
static int
sleep_subsystems_read SYSCTL_HANDLER_ARGS
{
	(void)oidp; (void)arg1; (void)arg2;
	char buf[896] = {};
	if (!req->oldptr) return SYSCTL_OUT(req, buf, sizeof(buf));
	if (baldur_system_is_sleeping()) return EBUSY;
	struct Peer { const char *name; uint16_t host, item; };
	static const Peer peers[] = {
		{"apss", QCOM_SMEM_HOST_GLOBAL, 631}, {"modem", 1, 605},
		{"adsp", 2, 606}, {"adsp_island", 2, 613}, {"cdsp", 5, 607},
		{"soccp", 19, 607}, {"dcp", 22, 607},
	};
	SleepStatsView ram;
	if (!ram.open(BALDUR_SMEM_PA, BALDUR_SMEM_SIZE, kIOMapWriteCombineCache)) return ENXIO;
	const QcomSmem smem = {ram.p, (uint32_t)BALDUR_SMEM_SIZE};
	size_t n = 0;
	for (const Peer &peer : peers) {
		uint32_t off = 0;
		int rc = baldur_sleep_item(smem, peer.host, peer.item, off);
		RpmhSleepCounter r = {};
		if (!rc) rc = readSleepRecord(ram, off, r);
		const int len = snprintf(buf + n, sizeof(buf) - n, "%s%s=%d/%08x/%u/%llu/%llu/%llu",
		    n ? " " : "", peer.name, rc, r.tag, r.count, r.entry, r.exit, r.ticks);
		if (len < 0 || (size_t)len >= sizeof(buf) - n) return EOVERFLOW;
		n += len;
	}
	return SYSCTL_OUT(req, buf, n + 1);
}

static uint32_t sleepVoteBusy;

/* qcom_stats.ko updates the 16-byte DDR rows on a freqsync request.
 * Do this only on demand, never in a board suspend/resume hook. Keep
 * the raw tag even for a row we don't recognize. */
static int
sleep_ddr_read SYSCTL_HANDLER_ARGS
{
	(void)oidp; (void)arg1; (void)arg2;
	char buf[1152] = {};
	if (!req->oldptr) return SYSCTL_OUT(req, buf, sizeof(buf));
	if (baldur_system_is_sleeping()) return EBUSY;
	SleepStatsView ram;
	if (!ram.open(0x0c3f0000ULL, 0x400)) return ENXIO;
	const uint32_t magic = mmioRd32(ram.p, kBaldurDdrStats);
	const uint32_t count = mmioRd32(ram.p, kBaldurDdrStats + 4);
	if (!baldur_vote_offset(magic, count)) return ENODATA;
	uint32_t expected = 0;
	if (!__atomic_compare_exchange_n(&sleepVoteBusy, &expected, 1U, false,
	    __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) return EBUSY;
	struct Row { uint32_t tag, count; uint64_t ticks; };
	Row rows[kBaldurDdrRows] = {};
	uint64_t begin, end;
	begin = sleepSampleTick();
	int rc = baldur_system_is_sleeping() ? EBUSY : 0;
	if (!rc && baldur_aoss_qmp_send_msg("{class: ddr, action: freqsync}", 250U)) rc = EIO;
	for (uint32_t i = 0; i < count && !rc; ++i) {
		const uint32_t off = kBaldurDdrStats + 8 + i * 16;
		Row &r = rows[i];
		r.tag = mmioRd32(ram.p, off);
		r.count = mmioRd32(ram.p, off + 4);
		r.ticks = ram.read64(off + 8);
		if (r.tag != mmioRd32(ram.p, off) || r.count != mmioRd32(ram.p, off + 4) ||
		    r.ticks != ram.read64(off + 8)) rc = EAGAIN;
	}
	if (!rc && (magic != mmioRd32(ram.p, kBaldurDdrStats) ||
	    count != mmioRd32(ram.p, kBaldurDdrStats + 4))) rc = EAGAIN;
	end = sleepSampleTick();
	__atomic_store_n(&sleepVoteBusy, 0U, __ATOMIC_RELEASE);
	if (rc) return rc;
	int n = snprintf(buf, sizeof(buf), "n=%u hz=%llu begin=%llu end=%llu", count,
	    (unsigned long long)gCntFrqHz, (unsigned long long)begin, (unsigned long long)end);
	if (n < 0 || (size_t)n >= sizeof(buf)) return EOVERFLOW;
	for (uint32_t i = 0; i < count; ++i) {
		const Row &r = rows[i];
		const int k = snprintf(buf + n, sizeof(buf) - n, " r%u=%08x/%u/%llu",
		    i, r.tag, r.count, (unsigned long long)r.ticks);
		if (k < 0 || (size_t)k >= sizeof(buf) - n) return EOVERFLOW;
		n += k;
	}
	return SYSCTL_OUT(req, buf, (size_t)n + 1);
}
SYSCTL_PROC(_hw, OID_AUTO, baldur_sleep_ddr, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    NULL, 0, sleep_ddr_read, "A", "AOP freqsync DDR rows: raw tag/count/duration");

struct AopVotes {
	uint32_t magic, count, off;
	int ddrRc, cxRc;
	uint32_t ddr[kBaldurDdrWords], cx[kBaldurCxWords];
};

/* The AOP uses one response buffer for both commands. Keep the transaction
 * serialized through the last read, including the DSP cold-boot samples. */
static int readAopVotes(AopVotes &v, bool includeCx)
{
	if (baldur_system_is_sleeping()) return EBUSY;
	SleepStatsView ram;
	if (!ram.open(0x0c3f0000ULL, 0x400)) return ENXIO;
	v.magic = mmioRd32(ram.p, kBaldurDdrStats);
	v.count = mmioRd32(ram.p, kBaldurDdrStats + 4);
	v.off = baldur_vote_offset(v.magic, v.count);
	if (!v.off) return 0;
	uint32_t expected = 0;
	if (!__atomic_compare_exchange_n(&sleepVoteBusy, &expected, 1U, false,
	    __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) return EBUSY;
	auto snapshot = [&](const char *msg, uint32_t *words, uint32_t n) -> int {
		if (baldur_system_is_sleeping()) return -EBUSY;
		const int rc = baldur_aoss_qmp_send_msg(msg, includeCx ? 250U : 50U);
		if (rc) return rc;
		if (mmioRd32(ram.p, kBaldurDdrStats) != v.magic ||
		    mmioRd32(ram.p, kBaldurDdrStats + 4) != v.count) return -EAGAIN;
		for (uint32_t i = 0; i < n; ++i) words[i] = mmioRd32(ram.p, v.off + 4 * i);
		return 0;
	};
	v.ddrRc = snapshot("{class: ddr, res: drvs_ddr_votes}", v.ddr, kBaldurDdrWords);
	if (!v.ddrRc && includeCx)
		v.cxRc = snapshot("{class: misc_debug, res: cx_vote}", v.cx, kBaldurCxWords);
	__atomic_store_n(&sleepVoteBusy, 0U, __ATOMIC_RELEASE);
	return 0;
}

struct ProxySample {
	uint32_t state;
	uint64_t begin, end;
	int rc;
	uint32_t ddr2;
};
static ProxySample gProxySamples[kBaldurProxyCount];

static int
sleep_proxy_read SYSCTL_HANDLER_ARGS
{
	(void)oidp; (void)arg1; (void)arg2;
	static const char *const labels[] = {"adsp_pre", "adsp_on", "adsp_end", "cdsp_pre", "cdsp_on", "cdsp_end"};
	static_assert(sizeof(labels) / sizeof(labels[0]) == kBaldurProxyCount, "proxy stages");
	char buf[512] = {};
	if (!req->oldptr) return SYSCTL_OUT(req, buf, sizeof(buf));
	size_t n = 0;
	for (unsigned i = 0; i < kBaldurProxyCount; ++i) {
		const ProxySample &s = gProxySamples[i];
		const bool done = __atomic_load_n(&s.state, __ATOMIC_ACQUIRE) == 2U;
		const int bytes = snprintf(buf + n, sizeof(buf) - n, "%s%s=%d/%08x/%llu/%llu",
		    i ? " " : "", labels[i], done ? s.rc : -EINPROGRESS, done ? s.ddr2 : 0U,
		    done ? s.begin : 0ULL, done ? s.end : 0ULL);
		if (bytes < 0 || (size_t)bytes >= sizeof(buf) - n) return EOVERFLOW;
		n += bytes;
	}
	if (baldur_adsp_lp0_status) {
		const int bytes = baldur_adsp_lp0_status(buf + n, sizeof(buf) - n);
		if (bytes < 0 || (size_t)bytes >= sizeof(buf) - n) return EOVERFLOW;
		n += bytes;
	}
	return SYSCTL_OUT(req, buf, n + 1);
}

/* Keep the word load separate from the formatter's induction variable.
 * Clang would otherwise fold it to ldr wN, [xM], #4 (W01). */
static __attribute__((noinline)) int
formatVoteWord(char *dst, size_t space, const uint32_t *word)
{
	return snprintf(dst, space, "/%08x", *word);
}

static int
sleep_votes_read SYSCTL_HANDLER_ARGS
{
	(void)oidp; (void)arg1; (void)arg2;
	char buf[640] = {};
	if (!req->oldptr) return SYSCTL_OUT(req, buf, sizeof(buf));
	AopVotes v = {};
	const int rc = readAopVotes(v, true);
	if (rc) return rc;
	int n = snprintf(buf, sizeof(buf), "magic=%08x n=%u off=%x", v.magic, v.count, v.off);
	if (n < 0 || (size_t)n >= sizeof(buf)) return EOVERFLOW;
	if (!v.off) return SYSCTL_OUT(req, buf, (size_t)n + 1);
	struct Result { const char *name; int error; const uint32_t *data; uint32_t words; };
	const Result rows[] = {{"ddr", v.ddrRc, v.ddr, kBaldurDdrWords}, {"cx", v.cxRc, v.cx, kBaldurCxWords}};
	for (const Result &row : rows) {
		const int len = snprintf(buf + n, sizeof(buf) - n, " %s=%d", row.name, row.error);
		if (len < 0 || (size_t)len >= sizeof(buf) - n) return EOVERFLOW;
		n += len;
		if (row.error) break;
		for (uint32_t i = 0; i < row.words; ++i) {
			const int bytes = formatVoteWord(buf + n, sizeof(buf) - n, row.data + i);
			if (bytes != 9 || (size_t)bytes >= sizeof(buf) - n) return EOVERFLOW;
			n += bytes;
		}
	}
	return SYSCTL_OUT(req, buf, (size_t)n + 1);
}

SYSCTL_PROC(_hw, OID_AUTO, baldur_sleep_proxy, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    NULL, 0, sleep_proxy_read, "A", "First DSP boot samples: status, DDR slot 2 and start/end ticks");
SYSCTL_PROC(_hw, OID_AUTO, baldur_sleep_subsystems, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    NULL, 0, sleep_subsystems_read, "A", "Per-subsystem SMEM sleep status, counts and ticks");
SYSCTL_PROC(_hw, OID_AUTO, baldur_sleep_votes, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    NULL, 0, sleep_votes_read, "A", "On-demand AOP DDR and CX vote snapshots");

static int
sleep_rsc_read SYSCTL_HANDLER_ARGS
{
	(void)oidp; (void)arg1; (void)arg2;
	char buf[1024] = {};
	if (!req->oldptr) return SYSCTL_OUT(req, buf, sizeof(buf));
	if (__atomic_load_n(&gSystemSleeping, __ATOMIC_ACQUIRE)) return EBUSY;
	SleepRsc live = {};
	sampleRsc(live);
	int n = snprintf(buf, sizeof(buf), "drv2=%08x cfg=%08x nc=%u polls=%u failed=%u key=%02x/%02x/%02x/%02x armed=%u src=%u",
	    gRsc.id, gRsc.cfg, gRsc.commands, gWakeHw.polls, gWakeHw.failures,
	    gWakeHw.initialRt, gWakeHw.initialLat, gWakeHw.lastRt, gWakeHw.lastLat,
	    gWakeHw.key.armed ? 1U : 0U, gWakeHw.lastWakeSrc);
	if (n < 0 || (size_t)n >= sizeof(buf)) return EOVERFLOW;
	const SleepRsc *samples[] = { &live, &gRsc.pre, &gRsc.post };
	for (unsigned i = 0; i < 3; ++i) {
		const SleepRsc &r = *samples[i];
		const int len = snprintf(buf + n, sizeof(buf) - n, " %s_amc=%x/%x/%x",
		    i == 0 ? "now" : (i == 1 ? "before" : "after"), r.amc[0], r.amc[1], r.amc[2]);
		if (len < 0 || (size_t)len >= sizeof(buf) - n) return EOVERFLOW;
		n += len;
		for (unsigned j = 0; j < 4; ++j) {
			const SleepTcs &s = r.set[j];
			const int m = snprintf(buf + n, sizeof(buf) - n, " t%u=%x/%x/%x/%x/%x",
			    j + 3U, s.status, s.wait, s.enable, s.addr, s.data);
			if (m < 0 || (size_t)m >= sizeof(buf) - n) return EOVERFLOW;
			n += m;
		}
	}
	return SYSCTL_OUT(req, buf, (size_t)n + 1U);
}

SYSCTL_PROC(_hw, OID_AUTO, baldur_sleep_rsc, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    NULL, 0, sleep_rsc_read, "A", "DRV2 active status, TCS status/wait/enable/first addr/data and PON samples");


static int
sleep_residency_read SYSCTL_HANDLER_ARGS
{
	(void)oidp; (void)arg1; (void)arg2;
	char buf[1024] = {};
	if (!req->oldptr) return SYSCTL_OUT(req, buf, sizeof(buf));
	if (__atomic_load_n(&gSystemSleeping, __ATOMIC_ACQUIRE)) return EBUSY;
	CpuSleepCounters cpu = {};
	RpmhSleepCounter rpmh[3] = {};
	const int cr = cpuSleepCounters(cpu);
	const int rr = rpmhSleepCounters(rpmh);
	int n = snprintf(buf, sizeof(buf),
	    "cpucp=%d base=%llx n=%u names=%llx values=%llx ids=%s/%s "
	    "c2=%llu/%llu c4=%llu/%llu cl0=%llu/%llu cl1=%llu/%llu ss3=%llu/%llu rpmh=%d",
	    cr, cpu.pa, cpu.count, cpu.names, cpu.values, cpu.ss3name[0], cpu.ss3name[1],
	    cpu.pair[0][0], cpu.pair[0][1], cpu.pair[1][0], cpu.pair[1][1],
	    cpu.pair[2][0], cpu.pair[2][1], cpu.pair[3][0], cpu.pair[3][1],
	    cpu.pair[4][0], cpu.pair[4][1], rr);
	if (n < 0 || (size_t)n >= sizeof(buf)) return EOVERFLOW;
	for (unsigned i = 0; !rr && i < 3; ++i) {
		const RpmhSleepCounter &r = rpmh[i];
		const int len = snprintf(buf + n, sizeof(buf) - n, " r%u=%08x/%u/%llu/%llu/%llu",
		    i, r.tag, r.count, r.entry, r.exit, r.ticks);
		if (len < 0 || (size_t)len >= sizeof(buf) - n) return EOVERFLOW;
		n += len;
	}
	return SYSCTL_OUT(req, buf, (size_t)n + 1U);
}

SYSCTL_PROC(_hw, OID_AUTO, baldur_sleep_residency, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    NULL, 0, sleep_residency_read, "A", "Kaanapali CPUCP v6 and RPMh v4 sleep counts and raw residency");

static int
sleep_stats_read SYSCTL_HANDLER_ARGS
{
	(void)oidp; (void)arg1; (void)arg2;
	const int en = armcpu_sleep_is_enabled ? armcpu_sleep_is_enabled() : 0;
	struct armcpu_sleep_stats st = {};
	uint32_t deep[ARMCPU_SLEEP_DEEP_SLOTS] = {};
	int32_t offRc = 0;
	if (&armcpu_sleep_stats != nullptr) {
		st.phase            = armcpu_sleep_stats.phase;
		st.entries          = armcpu_sleep_stats.entries;
		st.spurious         = armcpu_sleep_stats.spurious;
		st.last_intid       = armcpu_sleep_stats.last_intid;
		st.last_reason      = armcpu_sleep_stats.last_reason;
		st.cpu_off_failures = armcpu_sleep_stats.cpu_off_failures;
		st.asleep_ticks     = armcpu_sleep_stats.asleep_ticks;
		st.masked           = armcpu_sleep_stats.masked;
		st.ticks            = armcpu_sleep_stats.ticks;
		st.unarmed          = armcpu_sleep_stats.unarmed;
	}
	if (&armcpu_sleep_deep != nullptr) {
		for (unsigned i = 0; i < ARMCPU_SLEEP_DEEP_SLOTS; ++i) deep[i] = armcpu_sleep_deep[i];
	}
	if (&armcpu_sleep_last_cpu_off_rc != nullptr) {
		offRc = armcpu_sleep_last_cpu_off_rc;
	}
	const int32_t osiRc = (&armcpu_psci_osi_rc != nullptr) ? armcpu_psci_osi_rc : -1000;
	const uint64_t asleepMs = gCntFrqHz ? (st.asleep_ticks * 1000ULL) / gCntFrqHz : 0ULL;
	const int wakeAfter = armcpu_sleep_wake_after_control ? armcpu_sleep_wake_after_control(0, 0U) : 0;
	char buf[640];
	int n = snprintf(buf, sizeof(buf),
	    "enabled=%d notifier=%u will=%u woke=%u phase=%u entries=%u reason=%u last_intid=%u "
	    "asleep_ms=%llu ticks=%u spur=%u masked=%u unarmed=%u off_fail=%u off_rc=%d osi=%d "
	    "psci=0x%x(att=%u pd=%u in=%u err=%u rc=%d tref=%u src=%u) wake_after=%d pon_apid=%d hall=%u wake_src=%u "
	    "ss3_ret=%u short=%u last_us=%u adsp_sleep=%d/%x/%u adsp_wake=%d/%x/%u "
	    "pm_priority=1 pm_us=%llu/%llu pm_cancel=%u",
	    en, gSleepNotifier ? 1U : 0U,
	    __atomic_load_n(&gWillSleepCount, __ATOMIC_RELAXED),
	    __atomic_load_n(&gDidWakeCount, __ATOMIC_RELAXED),
	    st.phase, st.entries, st.last_reason, st.last_intid,
	    (unsigned long long)asleepMs, st.ticks, st.spurious, st.masked, st.unarmed,
	    st.cpu_off_failures, offRc, osiRc,
	    deep[ArmcpuDeepState], deep[ArmcpuDeepAttempts], deep[ArmcpuDeepPowerdowns],
	    deep[ArmcpuDeepInline], deep[ArmcpuDeepErrors], (int32_t)deep[ArmcpuDeepLastRc],
	    deep[ArmcpuDeepTickRefused], deep[ArmcpuDeepLastSource],
	    wakeAfter, gWakeHw.ponApid, gWakeHw.hallPinVa ? 1U : 0U, gWakeHw.lastWakeSrc,
	    deep[ArmcpuDeepRetained], deep[ArmcpuDeepShort], deep[ArmcpuDeepLastUs],
	    __atomic_load_n(&gAdspSuspend.rc, __ATOMIC_ACQUIRE),
	    __atomic_load_n(&gAdspSuspend.value, __ATOMIC_RELAXED),
	    __atomic_load_n(&gAdspSuspend.sent, __ATOMIC_RELAXED),
	    __atomic_load_n(&gAdspResume.rc, __ATOMIC_ACQUIRE),
	    __atomic_load_n(&gAdspResume.value, __ATOMIC_RELAXED),
	    __atomic_load_n(&gAdspResume.sent, __ATOMIC_RELAXED),
	    (unsigned long long)baldur_sleep_stage_us(__atomic_load_n(&gPmStart, __ATOMIC_ACQUIRE),
	        __atomic_load_n(&gPrepareTick, __ATOMIC_ACQUIRE), gCntFrqHz),
	    (unsigned long long)baldur_sleep_stage_us(__atomic_load_n(&gRestoreTick, __ATOMIC_ACQUIRE),
	        __atomic_load_n(&gPmEnd, __ATOMIC_ACQUIRE), gCntFrqHz),
	    __atomic_load_n(&gPmCanceled, __ATOMIC_RELAXED));
	if (n < 0 || (size_t)n >= sizeof(buf)) return EOVERFLOW;
	return SYSCTL_OUT(req, buf, (size_t)n + 1U);
}

/* Same callback, new interval for the next sleep. ArmCpu uses the earlier
 * of the input poll and the absolute wake deadline. Longer intervals are
 * opt-in: short taps depend on a fresh, unmasked PON latch. */
static int
sleep_poll_ctl SYSCTL_HANDLER_ARGS
{
	(void)arg1; (void)arg2;
	int v = __atomic_load_n(&gPollMs, __ATOMIC_ACQUIRE);
	if (req->newptr && req->newlen != sizeof(v)) return EINVAL;
	int err = sysctl_handle_int(oidp, &v, 0, req);
	if (err || !req->newptr) return err;
	if (v < 50 || v > 2000) return EINVAL;
	if (!armcpu_sleep_register_poll || !__atomic_load_n(&gPollMs, __ATOMIC_ACQUIRE)) return ENOTSUP;
	static uint32_t busy;
	uint32_t expected = 0;
	if (!__atomic_compare_exchange_n(&busy, &expected, 1U, false,
	    __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) return EBUSY;
	err = baldur_system_is_sleeping() ? EBUSY : armcpu_sleep_register_poll(&baldurSleepPollWake, v);
	if (!err) __atomic_store_n(&gPollMs, v, __ATOMIC_RELEASE);
	__atomic_store_n(&busy, 0U, __ATOMIC_RELEASE);
	return err;
}

SYSCTL_PROC(_hw, OID_AUTO, baldur_sleep_poll_ms, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    NULL, 0, sleep_poll_ctl, "I", "PON and Hall poll interval for next sleep in ms (50..2000, default 500)");

static int
sleep_wake_after_ctl SYSCTL_HANDLER_ARGS
{
	(void)arg1; (void)arg2;
	int v = armcpu_sleep_wake_after_control ? armcpu_sleep_wake_after_control(0, 0U) : 0;
	if (req->newptr && req->newlen != sizeof(v)) return EINVAL;
	int err = sysctl_handle_int(oidp, &v, 0, req);
	if (err || !req->newptr) return err;
	if (!armcpu_sleep_wake_after_control) return ENOTSUP;
	if (v < 0 || v > 86400) return EINVAL;
	int rc = armcpu_sleep_wake_after_control(1, static_cast<uint32_t>(v));
	return rc < 0 ? -rc : 0;
}

static int
sleep_psci_ctl SYSCTL_HANDLER_ARGS
{
	(void)arg1; (void)arg2;
	uint32_t v = 0U;
	if (armcpu_sleep_psci_control) {
		int cur = armcpu_sleep_psci_control(0, 0U);
		if (cur > 0) v = static_cast<uint32_t>(cur);
	}
	if (req->newptr && req->newlen != sizeof(v)) return EINVAL;
	int err = sysctl_handle_int(oidp, &v, 0, req);
	if (err || !req->newptr) return err;
	if (!armcpu_sleep_psci_control) return ENOTSUP;
	int rc = armcpu_sleep_psci_control(1, v);
	if (rc == -1) return ENOTSUP;
	if (rc < 0) return -rc;
	return 0;
}

SYSCTL_PROC(_hw, OID_AUTO, baldur_sleep_stats, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    NULL, 0, sleep_stats_read, "A", "Baldur platform-sleep (S2Idle/PSCI) phase, wake and deep-wait counters");

SYSCTL_PROC(_hw, OID_AUTO, baldur_sleep_wake_after, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    NULL, 0, sleep_wake_after_ctl, "I", "Auto-wake deadline in seconds for platform-sleep=1 (0 disables)");

SYSCTL_PROC(_hw, OID_AUTO, baldur_sleep_psci, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    NULL, 0, sleep_psci_ctl, "IU", "PSCI CPU_SUSPEND power_state for boot core during platform-sleep=1 (0=WFI)");

} /* namespace */

/* Only called by the two boot workers, outside the DRV2 and QMP locks.
 * A busy or unavailable AOP must never abort the DSP boot sequence. */
extern "C" void
baldur_sleep_proxy_record(enum BaldurProxyStage stage)
{
	if (static_cast<unsigned>(stage) >= kBaldurProxyCount) return;
	ProxySample &s = gProxySamples[stage];
	uint32_t expected = 0;
	if (!__atomic_compare_exchange_n(&s.state, &expected, 1U, false,
	    __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) return;
	s.begin = mach_absolute_time();
	AopVotes v = {};
	const int rc = __atomic_load_n(&baldur_aoss_qmp_owner, __ATOMIC_ACQUIRE) ? EBUSY : readAopVotes(v, false);
	s.rc = rc ? -rc : (!v.off ? -ENODATA : v.ddrRc);
	if (!s.rc) s.ddr2 = v.ddr[2];
	s.end = mach_absolute_time();
	__atomic_store_n(&s.state, 2U, __ATOMIC_RELEASE);
}

extern "C" bool
baldur_system_is_sleeping(void)
{
	return __atomic_load_n(&gSystemSleeping, __ATOMIC_ACQUIRE) != 0U;
}

extern "C" void
baldur_sleep_start(void)
{
	if (__atomic_exchange_n(&gSleepStarted, 1U, __ATOMIC_ACQ_REL) != 0U) {
		return;
	}
	gSleepRetryCall = thread_call_allocate(&sleepInterestRetryWorker, nullptr);
	if (gSleepRetryCall) {
		uint64_t dl = 0ULL;
		clock_interval_to_deadline(2000U, NSEC_PER_MSEC, &dl);
		(void)thread_call_enter_delayed(gSleepRetryCall, dl);
	}
}
