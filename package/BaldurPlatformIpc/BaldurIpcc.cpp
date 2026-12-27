/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Lenovo Legion Tab Y700 Gen 5 (TB323FU / baldur, SM8850P / Kaanapali)
 * Shared MPROC IPCC (0x01106000, GIC SPI 246 / INTID 278) Lock-Free ISR Demux Hub
 * and Shared AOSS QMP (0x0C300000) Synchronous Message Helper.
 *
 * Allows ADSP (LPASS=3), CDSP (CDSP=5), and AOP (AOP=0) to share SPI 246 concurrently
 * with zero missed doorbells, storm protection, and VM16K 16 KiB-aligned MMIO mappings.
 */
#include <stdint.h>
#include <string.h>

#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <sys/errno.h>

#include "BaldurHardware.h"
#include "BaldurPlatformIpc.h"
#include "BaldurQcomQmp.h"
#include "BaldurQcomScm.h"

extern "C" {
IOReturn armcpu_spi_attach(uint32_t intid, bool edge, void (*handler)(void *), void *context,
                           uint32_t *route_out, uint64_t *router_out) __attribute__((weak_import));
IOReturn armcpu_spi_mask(uint32_t intid, bool mask) __attribute__((weak_import));
}

namespace {

constexpr uint32_t kMaxSlots       = 16U;
constexpr uint32_t kMaxDrainPerIrq = 32U;
constexpr uint32_t kStormLimit     = 2000U;
constexpr uint64_t kStormWindowNs  = 100ULL * 1000ULL * 1000ULL;
constexpr uint32_t kQmpOwnerCdsp   = 0x43445350U; /* "CDSP" */

struct IpccSlot {
	volatile uint32_t     active;
	uint32_t              id;
	baldur_ipcc_handler_t fn;
	void                 *ctx;
};

static IOLock           *gIpccLock        = nullptr;
static IOMemoryMap      *gIpccMap         = nullptr;
static volatile uint8_t *gIpccVa          = nullptr;
static uint32_t          gIpccInited      = 0U;
static IpccSlot          gSlots[kMaxSlots];
static volatile uint32_t gStatIrqs        = 0U;
static volatile uint32_t gStatUnhandled   = 0U;
static volatile uint32_t gStatStormMasked = 0U;
static uint64_t          gStormWinStart   = 0ULL;
static uint32_t          gStormWinCount   = 0U;

inline IOLock *getIpccLock()
{
	IOLock *l = __atomic_load_n(&gIpccLock, __ATOMIC_ACQUIRE);
	if (l) return l;
	IOLock *fresh = IOLockAlloc();
	if (!fresh) return nullptr;
	IOLock *exp = nullptr;
	if (!__atomic_compare_exchange_n(&gIpccLock, &exp, fresh, false,
	                                 __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
		IOLockFree(fresh);
		return exp;
	}
	return fresh;
}

inline uint32_t ipccRd32(uint32_t off)
{
	volatile uint8_t *va = __atomic_load_n(&gIpccVa, __ATOMIC_ACQUIRE);
	if (!va) return QCOM_IPCC_NONE;
	const uint32_t v = *reinterpret_cast<volatile uint32_t *>(va + off);
	__asm__ volatile("dsb ld" ::: "memory");
	return v;
}

inline void ipccWr32(uint32_t off, uint32_t val)
{
	volatile uint8_t *va = __atomic_load_n(&gIpccVa, __ATOMIC_ACQUIRE);
	if (!va) return;
	__asm__ volatile("dsb st" ::: "memory");
	*reinterpret_cast<volatile uint32_t *>(va + off) = val;
	__asm__ volatile("dsb sy" ::: "memory");
}

/* Lock-free GIC SPI 246 (INTID 278) ISR: zero locks, zero allocs, zero prints. */
void ipccDemuxIrq(void *)
{
	volatile uint8_t *va = __atomic_load_n(&gIpccVa, __ATOMIC_ACQUIRE);
	if (!va) return;

	uint64_t now = 0ULL, ns = 0ULL;
	clock_get_uptime(&now);
	absolutetime_to_nanoseconds(now - gStormWinStart, &ns);
	if (gStormWinStart == 0ULL || ns >= kStormWindowNs) {
		gStormWinStart = now;
		gStormWinCount = 1U;
	} else if (++gStormWinCount > kStormLimit) {
		__atomic_store_n(&gStatStormMasked, 1U, __ATOMIC_RELEASE);
		if (armcpu_spi_mask) (void)armcpu_spi_mask(BALDUR_IPCC_INTID, true);
		return;
	}

	uint32_t ids[kMaxDrainPerIrq];
	uint32_t count = 0U;
	for (; count < kMaxDrainPerIrq; ++count) {
		const uint32_t id = *reinterpret_cast<volatile uint32_t *>(va + QCOM_IPCC_RECV_ID);
		__asm__ volatile("dsb ld" ::: "memory");
		if (id == QCOM_IPCC_NONE) break;
		*reinterpret_cast<volatile uint32_t *>(va + QCOM_IPCC_RECV_CLEAR) = id;
		ids[count] = id;
	}
	__asm__ volatile("dsb sy" ::: "memory");
	__atomic_fetch_add(&gStatIrqs, 1U, __ATOMIC_RELAXED);

	for (uint32_t k = 0U; k < count; ++k) {
		const uint32_t id = ids[k];
		const uint16_t client = static_cast<uint16_t>(id >> 16);
		const uint16_t signal = static_cast<uint16_t>(id & 0xFFFFU);
		bool handled = false;
		for (uint32_t s = 0U; s < kMaxSlots; ++s) {
			if (__atomic_load_n(&gSlots[s].active, __ATOMIC_ACQUIRE) == 0U) continue;
			if (gSlots[s].id != id) continue;
			baldur_ipcc_handler_t fn = gSlots[s].fn;
			if (fn) {
				fn(gSlots[s].ctx, client, signal);
				handled = true;
			}
		}
		if (!handled) {
			__atomic_fetch_add(&gStatUnhandled, 1U, __ATOMIC_RELAXED);
		}
	}
}

struct QmpWaitCtx {
	volatile uint32_t evt;
};

void qmpAopDoorbell(void *ctx, uint16_t, uint16_t)
{
	auto *w = static_cast<QmpWaitCtx *>(ctx);
	if (!w) return;
	__atomic_fetch_add(&w->evt, 1U, __ATOMIC_RELEASE);
	thread_wakeup(reinterpret_cast<event_t>(const_cast<uint32_t *>(&w->evt)));
}

void qmpKickAop(void *)
{
	(void)baldur_ipcc_send(QCOM_IPCC_CLIENT_AOP, QCOM_IPCC_SIGNAL_GLINK_QMP);
}

} /* namespace */

extern "C" int
baldur_ipcc_ensure_init(void)
{
	if (__atomic_load_n(&gIpccInited, __ATOMIC_ACQUIRE) != 0U) {
		return 0;
	}
	IOLock *l = getIpccLock();
	if (!l) return -ENOMEM;
	IOLockLock(l);
	if (__atomic_load_n(&gIpccInited, __ATOMIC_ACQUIRE) != 0U) {
		IOLockUnlock(l);
		return 0;
	}
	if (!armcpu_spi_attach) {
		IOLockUnlock(l);
		return -ENOSYS;
	}

	/* VM16K-aligned 16 KiB mapping around 0x01106000 (base 0x01104000, sub-offset 0x2000). */
	const uint64_t pageBase = BALDUR_IPCC_PA & ~0x3FFFULL;
	const uint32_t pageOff  = static_cast<uint32_t>(BALDUR_IPCC_PA & 0x3FFFULL);
	IODeviceMemory *mem = IODeviceMemory::withRange(pageBase, 0x4000ULL);
	if (!mem) {
		IOLockUnlock(l);
		return -ENOMEM;
	}
	IOMemoryMap *map = mem->map(kIOMapAnywhere | kIOMapInhibitCache);
	mem->release();
	if (!map) {
		IOLockUnlock(l);
		return -ENOMEM;
	}
	gIpccMap = map;
	volatile uint8_t *va = reinterpret_cast<volatile uint8_t *>(map->getVirtualAddress()) + pageOff;
	__atomic_store_n(&gIpccVa, va, __ATOMIC_RELEASE);

	/* Critical SM8850 IPCC requirement: enable client output in CLIENT_CONFIG (+0x08). */
	ipccWr32(QCOM_IPCC_CLIENT_CONFIG, ipccRd32(QCOM_IPCC_CLIENT_CONFIG) | 1U);

	uint32_t rb = 0U;
	uint64_t router = 0ULL;
	const IOReturn ir = armcpu_spi_attach(BALDUR_IPCC_INTID, false, &ipccDemuxIrq, nullptr, &rb, &router);
	if (ir != kIOReturnSuccess) {
		__atomic_store_n(&gIpccVa, static_cast<volatile uint8_t *>(nullptr), __ATOMIC_RELEASE);
		gIpccMap->release();
		gIpccMap = nullptr;
		IOLockUnlock(l);
		return -EIO;
	}
	__atomic_store_n(&gIpccInited, 1U, __ATOMIC_RELEASE);
	IOLockUnlock(l);
	baldur_boot_log("BALDUR-IPCC: shared SPI %u (INTID %u) demux ready route=0x%x\n",
	                (unsigned)BALDUR_IPCC_SPI, (unsigned)BALDUR_IPCC_INTID, rb);
	return 0;
}

extern "C" int
baldur_ipcc_register(uint16_t client, uint16_t signal,
                     baldur_ipcc_handler_t fn, void *ctx)
{
	if (!fn) return -EINVAL;
	const int rc = baldur_ipcc_ensure_init();
	if (rc != 0) return rc;

	IOLock *l = getIpccLock();
	if (!l) return -ENOMEM;
	IOLockLock(l);

	const uint32_t id = qcom_ipcc_id(client, signal);
	int freeIdx = -1;
	for (uint32_t i = 0U; i < kMaxSlots; ++i) {
		if (__atomic_load_n(&gSlots[i].active, __ATOMIC_ACQUIRE) != 0U) {
			if (gSlots[i].id == id && gSlots[i].fn == fn && gSlots[i].ctx == ctx) {
				ipccWr32(QCOM_IPCC_RECV_ENABLE, id);
				IOLockUnlock(l);
				return 0;
			}
		} else if (freeIdx < 0) {
			freeIdx = static_cast<int>(i);
		}
	}
	if (freeIdx < 0) {
		IOLockUnlock(l);
		return -ENOSPC;
	}

	gSlots[freeIdx].id  = id;
	gSlots[freeIdx].fn  = fn;
	gSlots[freeIdx].ctx = ctx;
	__atomic_store_n(&gSlots[freeIdx].active, 1U, __ATOMIC_RELEASE);
	ipccWr32(QCOM_IPCC_RECV_ENABLE, id);
	IOLockUnlock(l);
	return 0;
}

extern "C" void
baldur_ipcc_unregister(uint16_t client, uint16_t signal,
                       baldur_ipcc_handler_t fn, void *ctx)
{
	if (!fn || __atomic_load_n(&gIpccInited, __ATOMIC_ACQUIRE) == 0U) return;
	IOLock *l = getIpccLock();
	if (!l) return;
	IOLockLock(l);

	const uint32_t id = qcom_ipcc_id(client, signal);
	uint32_t remaining = 0U;
	bool removed = false;
	for (uint32_t i = 0U; i < kMaxSlots; ++i) {
		if (__atomic_load_n(&gSlots[i].active, __ATOMIC_ACQUIRE) == 0U) continue;
		if (gSlots[i].id == id && gSlots[i].fn == fn && gSlots[i].ctx == ctx) {
			__atomic_store_n(&gSlots[i].active, 0U, __ATOMIC_RELEASE);
			removed = true;
		} else if (gSlots[i].id == id) {
			++remaining;
		}
	}
	if (removed && remaining == 0U) {
		ipccWr32(QCOM_IPCC_RECV_DISABLE, id);
	}
	IOLockUnlock(l);
	if (removed) {
		/* Allow any in-flight lock-free ISR invocation on CPU0 to finish before ctx teardown. */
		IOSleep(2);
	}
}

extern "C" int
baldur_ipcc_send(uint16_t client, uint16_t signal)
{
	if (__atomic_load_n(&gIpccInited, __ATOMIC_ACQUIRE) == 0U) {
		const int rc = baldur_ipcc_ensure_init();
		if (rc != 0) return rc;
	}
	ipccWr32(QCOM_IPCC_SEND, qcom_ipcc_id(client, signal));
	return 0;
}

extern "C" void
baldur_ipcc_get_stats(uint32_t *irqs, uint32_t *unhandled, uint32_t *storm_masked)
{
	if (irqs)         *irqs         = __atomic_load_n(&gStatIrqs, __ATOMIC_RELAXED);
	if (unhandled)    *unhandled    = __atomic_load_n(&gStatUnhandled, __ATOMIC_RELAXED);
	if (storm_masked) *storm_masked = __atomic_load_n(&gStatStormMasked, __ATOMIC_RELAXED);
}

extern "C" int
baldur_aoss_qmp_send_msg(const char *msg, uint32_t timeout_ms)
{
	if (!msg || msg[0] == '\0') return -EINVAL;
	if (timeout_ms == 0U) timeout_ms = 1000U;

	bool locked = false;
	for (uint32_t i = 0U; i < 3000U; ++i) {
		uint32_t exp = 0U;
		if (__atomic_compare_exchange_n(&baldur_aoss_qmp_owner, &exp, kQmpOwnerCdsp, false,
		                                __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
			locked = true;
			break;
		}
		IOSleep(1);
	}
	if (!locked) return -EBUSY;

	int rc = baldur_ipcc_ensure_init();
	if (rc != 0) {
		uint32_t exp = kQmpOwnerCdsp;
		(void)__atomic_compare_exchange_n(&baldur_aoss_qmp_owner, &exp, 0U, false,
		                                  __ATOMIC_RELEASE, __ATOMIC_RELAXED);
		return rc;
	}

	IODeviceMemory *mem = IODeviceMemory::withRange(BALDUR_AOSS_QMP_PA, BALDUR_AOSS_QMP_SIZE);
	IOMemoryMap *map = mem ? mem->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
	if (mem) mem->release();
	if (!map) {
		uint32_t exp = kQmpOwnerCdsp;
		(void)__atomic_compare_exchange_n(&baldur_aoss_qmp_owner, &exp, 0U, false,
		                                  __ATOMIC_RELEASE, __ATOMIC_RELAXED);
		return -ENOMEM;
	}

	QmpWaitCtx waitCtx = { 0U };
	rc = baldur_ipcc_register(QCOM_IPCC_CLIENT_AOP, QCOM_IPCC_SIGNAL_GLINK_QMP,
	                          &qmpAopDoorbell, &waitCtx);
	if (rc == 0) {
		QcomQmp qmp = {};
		qcom_qmp_init(&qmp, reinterpret_cast<volatile uint32_t *>(map->getVirtualAddress()),
		              0x400U, &qmpKickAop, nullptr);

		uint64_t tStart = 0ULL;
		clock_get_uptime(&tStart);
		auto waitStep = [&](bool wantSendDone) -> bool {
			for (;;) {
				const int st = qcom_qmp_step(&qmp);
				if (st < 0) return false;
				if (st == QcomQmpOpen) return true;
				uint64_t now = 0ULL, ns = 0ULL;
				clock_get_uptime(&now);
				absolutetime_to_nanoseconds(now - tStart, &ns);
				if (ns / 1000000ULL >= timeout_ms) return false;
				const uint32_t seen = __atomic_load_n(&waitCtx.evt, __ATOMIC_ACQUIRE);
				uint64_t dl = 0ULL;
				clock_interval_to_deadline(20U, NSEC_PER_MSEC, &dl);
				if (assert_wait_deadline(reinterpret_cast<event_t>(const_cast<uint32_t *>(&waitCtx.evt)),
				                         THREAD_UNINT, dl) == THREAD_WAITING) {
					if (__atomic_load_n(&waitCtx.evt, __ATOMIC_ACQUIRE) != seen) {
						clear_wait(current_thread(), THREAD_AWAKENED);
					} else {
						thread_block(THREAD_CONTINUE_NULL);
					}
				}
				(void)wantSendDone;
			}
		};

		if (!waitStep(false)) {
			rc = (qmp.state < 0) ? qmp.state : -ETIMEDOUT;
		} else if (qcom_qmp_send(&qmp, msg) != QcomQmpSending) {
			rc = -EBUSY;
		} else {
			clock_get_uptime(&tStart);
			if (!waitStep(true)) {
				qcom_qmp_abandon(&qmp);
				rc = -ETIMEDOUT;
			} else {
				rc = 0;
			}
		}
		baldur_ipcc_unregister(QCOM_IPCC_CLIENT_AOP, QCOM_IPCC_SIGNAL_GLINK_QMP,
		                       &qmpAopDoorbell, &waitCtx);
	}

	map->release();
	uint32_t exp = kQmpOwnerCdsp;
	(void)__atomic_compare_exchange_n(&baldur_aoss_qmp_owner, &exp, 0U, false,
	                                  __ATOMIC_RELEASE, __ATOMIC_RELAXED);
	return rc;
}
