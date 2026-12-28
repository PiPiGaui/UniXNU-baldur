/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Lenovo Legion Tab Y700 Gen 5 (TB323FU / baldur, SM8850P / Kaanapali)
 * Qualcomm CPUCP SCMI Vendor Protocol 0x80 MEMLAT (LLCC + DDR + DDR_QOS_MOBILE)
 * over CPUCP TX mailbox 0x18830000 and TX SRAM 0x1D838000.
 */
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <kern/clock.h>
#include <kern/thread_call.h>
#include <libkern/libkern.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <sys/sysctl.h>
#include <string.h>

#include "BaldurPlatformIpc.h"
#include "BaldurScmiMemlatProto.h"

namespace {

struct Window {
	IOMemoryDescriptor *d;
	IOMemoryMap *map;
	volatile uint32_t *p;
};

static Window tx, ram;
static Ml state;
static IOLock *lockML;
static thread_call_t taskML;
static thread_call_t voteML;
static int autoML, prevGoalML;
static uint64_t untilML, retryML;

/* 0 pending, 1 disabled, 2 running, 3 failed */
static int phase;
static int initRC, lastRC;

static void runML(thread_call_param_t, thread_call_param_t)
{
	IOLockLock(lockML);
	if (__atomic_load_n(&autoML, __ATOMIC_ACQUIRE)) {
		const uint64_t now = mach_absolute_time();
		const uint64_t end = __atomic_load_n(&untilML, __ATOMIC_ACQUIRE);
		const int goal = end > now ? 1 : 0;
		if (now >= retryML || goal != prevGoalML) {
			prevGoalML = goal;
			retryML = 0;
			if (lastRC || state.mode != goal) lastRC = ml_floor(&state, goal);
			if (lastRC) clock_interval_to_deadline(1000, NSEC_PER_MSEC, &retryML);
		}
		uint64_t wake = goal ? end : 0;
		if (retryML && (!wake || retryML < wake)) wake = retryML;
		if (wake) thread_call_enter_delayed(voteML, wake);
		const uint64_t fresh = __atomic_load_n(&untilML, __ATOMIC_ACQUIRE);
		if (goal != (fresh > mach_absolute_time() ? 1 : 0)) thread_call_enter(voteML);
	}
	IOLockUnlock(lockML);
}

static bool mapML(Window &w, uint64_t pa,
                  uint32_t len)
{
	w.d = IOMemoryDescriptor::withPhysicalAddress(
		(IOPhysicalAddress)pa,
		len,
		kIODirectionInOut
	);

	if (!w.d) return false;

	w.map = w.d->map(kIOMapInhibitCache);

	if (!w.map) return false;

	w.p = reinterpret_cast<volatile uint32_t *>(
		w.map->getVirtualAddress()
	);

	return w.p != nullptr;
}

static void drop(Window &w)
{
	if (w.map) w.map->release();
	if (w.d) w.d->release();
	w = {};
}

static inline void barrierML()
{
	__asm__ volatile("dsb sy" ::: "memory");
}

static int waitML(volatile uint32_t *s,
                  unsigned ms, int timeout)
{
	uint64_t until = 0;

	clock_interval_to_deadline(
		ms, NSEC_PER_MSEC, &until
	);

	for (;;) {
		uint32_t st = s[1];

		if (st & 2U) return -4;

		if (st & 1U) {
			barrierML();
			return 0;
		}

		if (mach_absolute_time() >= until)
			return timeout;

		IODelay(2);
	}
}

static int xferML(void *, uint32_t seq,
                  uint32_t h,
                  const uint32_t *w,
                  uint32_t n,
                  uint32_t *r,
                  uint32_t *nr)
{
	volatile uint32_t *s = ram.p;

	if (!s || !tx.p || !nr || !r ||
	    n > 17 || (n && !w))
		return -1;

	*nr = 0;

	int e = waitML(s, 10, -2);
	if (e) return e;

	s[1] = 0;
	barrierML();

	s[4] = 0;
	s[5] = 4U + 4U * n;
	s[6] = h;

	/* W01: keep the CPUCP SRAM destination stable. LLVM may select a
	 * post-indexed store even with its load/store peephole disabled. */
	for (uint64_t i = 0; i < n; ++i)
		__asm__ volatile("str %w0, [%1, %2, lsl #2]"
		    :: "r"(w[i]), "r"(s + 7), "r"(i) : "memory");

	barrierML();

	tx.p[0x104U / 4U] = seq;

	barrierML();

	e = waitML(s, 30, -3);

	return e ? e : ml_reply(s, h, r, nr);
}

static void initML(thread_call_param_t,
                   thread_call_param_t)
{
	lockML = IOLockAlloc();

	if (!lockML ||
	    !mapML(tx, 0x18830000ULL, 0x8000) ||
	    !mapML(ram, 0x1d838000ULL, 0x400)) {

		initRC = -100;

	} else {
		state.xfer = xferML;
		initRC = ml_start(&state);
	}

	if (initRC) {
		drop(ram);
		drop(tx);

		if (lockML) {
			IOLockFree(lockML);
			lockML = nullptr;
		}
	}

	baldur_boot_log(
		"BALDUR MEMLAT rc=%d p=%u st=%d seq=%u\n",
		initRC, state.param, state.status, state.serial
	);

	uint32_t en = 1;
	(void)PE_parse_boot_argn("baldur-memlat-auto", &en, sizeof(en));
	if (!initRC) {
		voteML = thread_call_allocate_with_options(
			runML, nullptr, THREAD_CALL_PRIORITY_KERNEL, THREAD_CALL_OPTIONS_ONCE);
	}
	__atomic_store_n(&autoML, (voteML && en == 1) ? 1 : 0, __ATOMIC_RELEASE);

	__atomic_store_n(
		&phase, initRC ? 3 : 2, __ATOMIC_RELEASE
	);
	if (voteML && en == 1) thread_call_enter(voteML);
}

} /* namespace */

/* Serialize with MEMLAT on CPUCP channel 0, including the SCMI token.
 * Keep the live MEMLAT floor, parameter and status intact. */
extern "C" int baldur_cpucp_telemetry_base(uint64_t *base)
{
	if (__atomic_load_n(&phase, __ATOMIC_ACQUIRE) != 2) return ENXIO;
	IOLockLock(lockML);
	const int rc = ml_telemetry_base(&state, base);
	IOLockUnlock(lockML);
	return rc;
}

extern "C" void baldur_memlat_hint(int up)
{
	if (__atomic_load_n(&phase, __ATOMIC_ACQUIRE) != 2 || !voteML) return;
	if (up && (((__atomic_load_n(&baldur_screen_state, __ATOMIC_ACQUIRE) & 1U) != 0U) ||
	           baldur_power_mode_get() == 1)) {
		up = 0;
	}
	uint64_t end = 0;
	if (up) clock_interval_to_deadline(1500, NSEC_PER_MSEC, &end);
	const uint64_t prev = __atomic_exchange_n(&untilML, end, __ATOMIC_ACQ_REL);
	if ((up ? prev <= mach_absolute_time() : prev != 0) &&
	    __atomic_load_n(&autoML, __ATOMIC_ACQUIRE)) thread_call_enter(voteML);
}

extern "C" void baldur_memlat_schedule_start(void)
{
	uint32_t enable = 1;

	PE_parse_boot_argn(
		"baldur-memlat", &enable, sizeof(enable)
	);

	if (enable != 1) {
		__atomic_store_n(&phase, 1, __ATOMIC_RELEASE);
		return;
	}

	taskML = thread_call_allocate(initML, nullptr);

	if (!taskML) {
		initRC = -101;
		__atomic_store_n(&phase, 3, __ATOMIC_RELEASE);
		return;
	}

	uint64_t at = 0;

	clock_interval_to_deadline(
		1200, NSEC_PER_MSEC, &at
	);

	thread_call_enter_delayed(taskML, at);
}

static int memlat_read SYSCTL_HANDLER_ARGS
{
	(void)oidp;
	(void)arg1;
	(void)arg2;

	char b[384] = {};

	/* Size-only queries must not issue mailbox traffic. */
	if (!req->oldptr)
		return SYSCTL_OUT(req, b, sizeof(b));

	int ph = __atomic_load_n(
		&phase, __ATOMIC_ACQUIRE
	);

	if (ph != 2) {
		snprintf(
			b, sizeof(b),
			"phase=%d init_rc=%d p=%u st=%d",
			ph,
			ph == 3 ? initRC : 0,
			ph == 3 ? state.param : 0U,
			ph == 3 ? state.status : 0
		);
	} else {
		MlVotes v = {};

		IOLockLock(lockML);

		int rc = ml_read(&state, &v);
		const int qos = v.max[2] ? 1 : ((v.valid & 0x780U) == 0x780U ? 0 : -1);

		snprintf(
			b, sizeof(b),
			"phase=2 floor=%d floor_rc=%d "
			"rollback=%d get_rc=%d st=%d "
			"valid=0x%x bad=0x%x "
			"ddr_khz=%u llcc_khz=%u qos=%d seq=%u "
			"qos_raw=%u,%u,%u,%u",
			state.mode, lastRC, state.rollback,
			rc, state.status, v.valid, v.bad,
			v.max[0], v.max[1], qos, state.serial,
			v.qos_raw[0], v.qos_raw[1], v.qos_raw[2], v.qos_raw[3]
		);

		IOLockUnlock(lockML);
	}

	return SYSCTL_OUT(req, b, strlen(b) + 1);
}

static int memlat_ctl SYSCTL_HANDLER_ARGS
{
	(void)arg1;
	(void)arg2;

	if (__atomic_load_n(
	        &phase, __ATOMIC_ACQUIRE) != 2)
		return ENXIO;

	IOLockLock(lockML);
	int mode = arg2 ? __atomic_load_n(&autoML, __ATOMIC_ACQUIRE) : state.mode;
	IOLockUnlock(lockML);

	if (req->newptr &&
	    req->newlen != sizeof(mode))
		return EINVAL;

	int e = sysctl_handle_int(oidp, &mode, 0, req);

	if (e || !req->newptr) return e;
	if ((unsigned)mode > 1) return EINVAL;

	IOLockLock(lockML);
	if (arg2 && mode) {
		if (!voteML) {
			e = ENOMEM;
		} else {
			__atomic_store_n(&autoML, 1, __ATOMIC_RELEASE);
			thread_call_enter(voteML);
		}
	} else {
		__atomic_store_n(&autoML, 0, __ATOMIC_RELEASE);
		retryML = 0;
		lastRC = ml_floor(&state, mode);
		e = lastRC ? EIO : 0;
	}
	IOLockUnlock(lockML);

	return e;
}

SYSCTL_PROC(
	_hw, OID_AUTO, baldur_memlat,
	CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
	NULL, 0, memlat_read, "A",
	"On-demand CPUCP memory votes"
);

SYSCTL_PROC(
	_hw, OID_AUTO, baldur_memlat_auto,
	CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
	NULL, 1, memlat_ctl, "I",
	"1 automatic DDR/LLCC boost, 0 manual adaptive"
);

SYSCTL_PROC(
	_hw, OID_AUTO, baldur_memlat_floor,
	CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
	NULL, 0, memlat_ctl, "I",
	"0 adaptive, 1 max test, -1 unknown"
);
