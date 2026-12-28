// SPDX-License-Identifier: BSD-2-Clause-Patent
// Lenovo Legion Y700 Wuji (TB324ZC / SM8850 qcom,canoe) Hexagon ADSP PAS Cold-Boot
// and SMEM GLINK Multiplexer Driver.
//
// Verified hardware parameters (canoe_v2.dts + stock modem_a.img):
//   - PAS_ID_ADSP_DTB = 36 @ 0xA1380000, size 0x00080000 (512 KiB)
//   - PAS_ID_ADSP     =  1 @ 0xA1400000, size 0x04600000 (EXACT 70.00 MiB)
//   - SMEM 0x81D00000 (2 MiB), TCSR Mutex #3 0x01F43000, cmd-db 0x81C60000 (128 KiB)
//   - IPCC 0x01106000 (SPI 246 / INTID 278, CLIENT_CONFIG[0x08] |= 1)
//   - AOSS QMP 0x0C300000 (locked via baldur_aoss_qmp_owner, tag 'ADSP')
//   - Apps RSC DRV2 0x18920000 (locked via baldur_rpmh_drv2_owner, polled TCS 1 +0xFA0)
//   - Firmware: strictly read-only UFS LUN 4 modem_a FAT16 (wuji_ufs_lun4_read + wuji_ufs_fat16)
//
// Zero static C++ constructors; all large runtime structures are heap-allocated
// only when wuji-adsp >= 1 (100% inert when wuji-adsp=0 or unset).
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <mach/vm_types.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <vm/memory_types.h>

extern "C" {
#include "BaldurPasScm.h"
#include "../BaldurPlatformIpc/BaldurPlatformIpc.h"
#include "wuji_adsp_pas.h"
#include "wuji_adsp_pas_proto.h"
#include "wuji_qcom_glink.h"
#include "wuji_qcom_mdt.h"
#include "wuji_qcom_qmp.h"
#include "wuji_qcom_rpmh.h"
#include "wuji_qcom_scm.h"
#include "wuji_qcom_smem.h"
#include "wuji_qcom_smp2p.h"
#include "wuji_ufs_fat16.h"
}

extern "C" void pmap_set_cache_attributes(ppnum_t pn, unsigned int cacheattr);
extern "C" IOReturn armcpu_spi_attach(uint32_t intid, bool edge, void (*handler)(void *),
                                      void *context, uint32_t *readback, uint64_t *router)
    __attribute__((weak_import));
extern "C" int wuji_ufs_lun4_capacity(uint64_t *blocks_out, uint32_t *block_bytes_out);
extern "C" int wuji_ufs_lun4_read(uint64_t lba, uint32_t count, void *dst);
extern "C" int baldur_a840_ready(void) __attribute__((weak_import));
extern "C" void baldur_adsp_set_boot_state(uint32_t state) __attribute__((weak_import));
extern "C" __attribute__((format(printf, 1, 2))) void wuji_boot_log(const char *fmt, ...);

/* Shared CAS lock words owned jointly with BaldurPlatformIpc & BaldurAudioGlue */
extern "C" volatile uint32_t baldur_rpmh_drv2_owner;
extern "C" volatile uint32_t baldur_aoss_qmp_owner;

namespace {

constexpr uint32_t kEvSmp2p = 1U << 0;
constexpr uint32_t kEvGlink = 1U << 1;
constexpr uint32_t kEvAop   = 1U << 2;
constexpr uint32_t kEvSend  = 1U << 3;
constexpr unsigned kQueueSlots = 12U;

struct Window {
	IOMemoryMap      *map;
	volatile uint8_t *va;
};

struct QueuedMsg {
	uint32_t length;
	uint8_t  data[WUJI_ADSP_MAX_MESSAGE];
};

struct ModemSplitImage {
	QcomMdtSplit              split;
	QcomMdtImage              mdt;
	struct wuji_fat16_file    piece[QCOM_MDT_MAX_SEGMENTS];
	uint64_t                  total_size;
	IOBufferMemoryDescriptor *meta;
	IOMemoryMap              *metaMap;
	uint64_t                  metaPhys;
	uint64_t                  metaAllocBytes;
	bool                      metaWcSet;
	bool                      metaTzLocked;
};

struct Lun4ReadCtx {
	uint64_t blocks;
	uint32_t block_bytes;
};

struct AdspRuntime {
	Window            smemW;
	Window            mutexW;
	Window            ipccW;
	Window            aossW;
	Window            rscW;

	QcomSmem          smem;
	QcomSmemPartition part;
	QcomSmp2p         p2p;
	int               sleepEntry;
	int               stopEntry;
	QcomQmp           qmp;
	QcomGlink         glink;
	bool              glinkStarted;
	QcomRscLayout     rscLayout;
	struct wuji_adsp_rpmh_plan rpmhPlan;

	IOLock           *scmLock;
	BaldurPasScm      scm;

	uint32_t          slaveBits;
	bool              handedOver;
	bool              bcmVoted;
	volatile uint32_t pendingEv;
	volatile uint32_t readySignal;

	struct wuji_adsp_boot_policy policy;
	struct wuji_adsp_diag        diag;

	uint32_t          clientCount;
	WujiAdspChannel  *clients[WUJI_ADSP_MAX_CHANNELS];
};

} /* namespace */

struct WujiAdspChannel {
	char              name[QCOM_GLINK_NAME];
	uint32_t          intent_size;
	uint32_t          intent_count;
	int               initiator;
	WujiAdspClient    client;
	void             *context;
	uint8_t          *storage;
	QcomGlinkChannel *glink;
	QueuedMsg        *queue;
	uint32_t          head;
	uint32_t          count;
	volatile uint32_t up;
};

namespace {

/* Tiny static footprint (< 64 bytes in __DATA) */
volatile uint32_t gInitState = 0U; /* 0=uninit, 1=initing, 2=ready */
volatile uint32_t gStartOnce = 0U;
IOLock           *gLock      = nullptr;
AdspRuntime      *gRt        = nullptr;

AdspRuntime *
ensureRuntime(void)
{
	uint32_t st = __atomic_load_n(&gInitState, __ATOMIC_ACQUIRE);
	if (st == 2U) {
		return gRt;
	}
	uint32_t expected = 0U;
	if (__atomic_compare_exchange_n(&gInitState, &expected, 1U, false,
	                                __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
		IOLock *lck = IOLockAlloc();
		IOLock *scmLck = IOLockAlloc();
		AdspRuntime *rt = static_cast<AdspRuntime *>(IOMallocData(sizeof(AdspRuntime)));
		if (!lck || !scmLck || !rt) {
			if (rt) IOFreeData(rt, sizeof(AdspRuntime));
			if (scmLck) IOLockFree(scmLck);
			if (lck) IOLockFree(lck);
			__atomic_store_n(&gInitState, 0U, __ATOMIC_RELEASE);
			return nullptr;
		}
		bzero(rt, sizeof(*rt));
		rt->scmLock   = scmLck;
		rt->sleepEntry = -1;
		rt->stopEntry = -1;
		rt->diag.slave_bits = -1;
		gLock = lck;
		gRt   = rt;
		__atomic_store_n(&gInitState, 2U, __ATOMIC_RELEASE);
		return rt;
	}
	while (__atomic_load_n(&gInitState, __ATOMIC_ACQUIRE) == 1U) {
		__asm__ volatile("yield" ::: "memory");
	}
	return gRt;
}

bool
mapWindow(Window &w, uint64_t base, uint64_t size, IOOptionBits cache = kIOMapInhibitCache)
{
	IODeviceMemory *mem = IODeviceMemory::withRange((IOPhysicalAddress)base, (IOByteCount)size);
	w.map = mem ? mem->map(kIOMapAnywhere | cache) : nullptr;
	if (mem) mem->release();
	w.va = w.map ? reinterpret_cast<volatile uint8_t *>(w.map->getVirtualAddress()) : nullptr;
	return w.va != nullptr;
}

void
unmapWindow(Window &w)
{
	if (w.map) w.map->release();
	w.map = nullptr;
	w.va  = nullptr;
}

inline uint32_t
rd32(const Window &w, uint64_t off)
{
	uint32_t v = *reinterpret_cast<volatile const uint32_t *>(w.va + off);
	__asm__ volatile("dsb ld" ::: "memory");
	return v;
}

inline void
wr32(const Window &w, uint64_t off, uint32_t val)
{
	*reinterpret_cast<volatile uint32_t *>(w.va + off) = val;
	__asm__ volatile("dsb sy" ::: "memory");
}

void
setNote(AdspRuntime *rt, const char *prefix, const char *text)
{
	if (!rt) return;
	size_t at = 0U;
	for (; prefix && prefix[at] && at + 1U < sizeof(rt->diag.note); ++at) {
		rt->diag.note[at] = prefix[at];
	}
	for (size_t i = 0U; text && text[i] && at + 1U < sizeof(rt->diag.note); ++i) {
		rt->diag.note[at++] = text[i];
	}
	rt->diag.note[at] = '\0';
}

void
setStage(AdspRuntime *rt, int32_t st)
{
	__atomic_store_n(&rt->diag.stage, st, __ATOMIC_RELEASE);
	if (st >= WUJI_ADSP_STATE_GLINK || st < 0) {
		__atomic_store_n(&rt->readySignal, 1U, __ATOMIC_RELEASE);
		thread_wakeup((event_t)&rt->readySignal);
	}
}

void
setFail(AdspRuntime *rt, int32_t step, int32_t err)
{
	rt->diag.last_err = err;
	setStage(rt, -step);
}

void
wakeThread(AdspRuntime *rt, uint32_t bits)
{
	if (!rt) return;
	__atomic_fetch_or(&rt->pendingEv, bits, __ATOMIC_RELEASE);
	thread_wakeup((event_t)&rt->pendingEv);
}

uint32_t
waitEvents(AdspRuntime *rt, uint32_t ms)
{
	uint32_t bits = __atomic_exchange_n(&rt->pendingEv, 0U, __ATOMIC_ACQ_REL);
	if (bits) return bits;
	assert_wait_timeout((event_t)&rt->pendingEv, THREAD_UNINT, ms, kMillisecondScale);
	bits = __atomic_exchange_n(&rt->pendingEv, 0U, __ATOMIC_ACQ_REL);
	if (bits) {
		clear_wait(current_thread(), THREAD_AWAKENED);
		return bits;
	}
	thread_block(THREAD_CONTINUE_NULL);
	return __atomic_exchange_n(&rt->pendingEv, 0U, __ATOMIC_ACQ_REL);
}

void
ringIpcc(AdspRuntime *rt, uint32_t client, uint32_t sig)
{
	(void)rt;
	(void)baldur_ipcc_send(static_cast<uint16_t>(client), static_cast<uint16_t>(sig));
}

void kickAop(void *ctx)   { ringIpcc(static_cast<AdspRuntime *>(ctx), QCOM_IPCC_CLIENT_AOP, QCOM_IPCC_SIGNAL_GLINK_QMP); }
void kickGlink(void *ctx) { ringIpcc(static_cast<AdspRuntime *>(ctx), QCOM_IPCC_CLIENT_LPASS, QCOM_IPCC_SIGNAL_GLINK_QMP); }
void kickSmp2p(AdspRuntime *rt) { ringIpcc(rt, QCOM_IPCC_CLIENT_LPASS, QCOM_IPCC_SIGNAL_SMP2P); }

void
adspIpccDispatch(void *ctx, uint16_t client, uint16_t signal)
{
	AdspRuntime *rt = static_cast<AdspRuntime *>(ctx);
	if (!rt) return;
	uint32_t bits = 0U;
	if (client == QCOM_IPCC_CLIENT_LPASS && signal == QCOM_IPCC_SIGNAL_SMP2P) {
		bits |= kEvSmp2p;
	} else if (client == QCOM_IPCC_CLIENT_LPASS && signal == QCOM_IPCC_SIGNAL_GLINK_QMP) {
		bits |= kEvGlink;
	} else if (client == QCOM_IPCC_CLIENT_AOP && signal == QCOM_IPCC_SIGNAL_GLINK_QMP) {
		bits |= kEvAop;
	}
	__atomic_fetch_add(&rt->diag.ipcc_irqs, 1U, __ATOMIC_RELAXED);
	if (bits) wakeThread(rt, bits);
}

/* --- Shared CAS lock helpers for GPU-safe AOSS QMP & RPMh DRV2 --- */
bool
acquireSharedLock(volatile uint32_t *word, uint32_t max_ms)
{
	if (!word) return true;
	for (uint32_t waited = 0U; waited < max_ms; ++waited) {
		uint32_t exp = 0U;
		if (__atomic_compare_exchange_n(word, &exp, WUJI_ADSP_LOCK_OWNER, false,
		                                __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
			return true;
		}
		IOSleep(1);
	}
	return false;
}

void
releaseSharedLock(volatile uint32_t *word)
{
	if (!word) return;
	uint32_t exp = WUJI_ADSP_LOCK_OWNER;
	(void)__atomic_compare_exchange_n(word, &exp, 0U, false,
	                                  __ATOMIC_RELEASE, __ATOMIC_RELAXED);
}

/* --- SMEM + TCSR Hardware Mutex #3 --- */
bool
lockSmem(AdspRuntime *rt)
{
	for (unsigned i = 0U; i < 1000U; ++i) {
		wr32(rt->mutexW, 0U, 1U);
		if (rd32(rt->mutexW, 0U) == 1U) return true;
		IODelay(10);
	}
	return false;
}

void
unlockSmem(AdspRuntime *rt)
{
	wr32(rt->mutexW, 0U, 0U);
}

int
allocSmemItem(AdspRuntime *rt, uint16_t itemId, uint32_t size)
{
	if (!lockSmem(rt)) return -EBUSY;
	const int rc = qcom_smem_alloc(&rt->smem, &rt->part, itemId, size);
	unlockSmem(rt);
	return (rc == QcomSmemExists) ? 0 : rc;
}

volatile uint8_t *
findSmemItem(AdspRuntime *rt, uint16_t itemId, uint32_t *sizeOut)
{
	uint32_t at = 0U, bytes = 0U;
	if (qcom_smem_find(&rt->smem, &rt->part, itemId, &at, &bytes) != QcomSmemOk) {
		return nullptr;
	}
	if (sizeOut) *sizeOut = bytes;
	return rt->smemW.va + at;
}

void
readCrashReason(AdspRuntime *rt)
{
	QcomSmemPartition global;
	uint32_t at = 0U, size = 0U;
	if (qcom_smem_partition(&rt->smem, QCOM_SMEM_HOST_GLOBAL, QCOM_SMEM_HOST_GLOBAL, &global) != QcomSmemOk ||
	    qcom_smem_find(&rt->smem, &global, WUJI_ADSP_ITEM_CRASH, &at, &size) != QcomSmemOk || size == 0U) {
		return;
	}
	char text[80];
	size_t n = 0U;
	for (; n + 1U < sizeof(text) && n < size; ++n) {
		const char c = (char)rt->smemW.va[at + n];
		if (c == '\0') break;
		text[n] = (c >= 32 && c < 127) ? c : '.';
	}
	text[n] = '\0';
	if (n > 0U) setNote(rt, "crash: ", text);
}

/* --- Polled RPMh Active Votes on TCS 1 (GPU + Wi-Fi Safe) --- */
int
rscSendPolledTcs1(AdspRuntime *rt, const uint32_t *addrs, const uint32_t *vals, unsigned count)
{
	if (!addrs || !vals || count == 0U || count > 4U) return -EINVAL;
	const uint32_t tcsOff = WUJI_RSC_TCS_OFFSET;
	const uint32_t tcsBase = tcsOff + rt->rscLayout.tcs_stride * WUJI_RSC_ADSP_TCS;
	const uint32_t tcsBit = 1U << WUJI_RSC_ADSP_TCS;

	QcomRpmhWrite writes[20];
	const unsigned nw = qcom_rpmh_active_request(&rt->rscLayout, WUJI_RSC_ADSP_TCS,
	                                             addrs, vals, count, writes, 20U);
	if (nw == 0U) return -EINVAL;

	bool locked = acquireSharedLock(&baldur_rpmh_drv2_owner, 2000U);
	if (!locked) return -EBUSY;

	/* Mask TCS 1 IRQ during polled active transaction so we never collide with any IRQ handler */
	const uint32_t oldIrqEn = rd32(rt->rscW, tcsOff + 0x00U);
	wr32(rt->rscW, tcsOff + 0x00U, oldIrqEn & ~tcsBit);

	bool idle = false;
	for (unsigned i = 0U; i < 4000U; ++i) {
		if (rd32(rt->rscW, tcsBase + rt->rscLayout.status) & 1U) {
			idle = true;
			break;
		}
		IODelay(5);
	}
	int rc = 0;
	if (!idle) {
		rc = -EBUSY;
		wr32(rt->rscW, tcsOff + 0x00U, (rd32(rt->rscW, tcsOff + 0x00U) & ~tcsBit) | (oldIrqEn & tcsBit));
	} else {
		for (unsigned i = 0U; i < nw; ++i) {
			wr32(rt->rscW, tcsOff + writes[i].offset, writes[i].value);
		}
		bool done = false;
		/* Poll TCS controller idle (status & 1) AND every enabled command's CMD_STATUS
		 * (issued | completed = 0x00010100, matching BaldurQcomRpmh.c). Never poll masked
		 * RSC_DRV_IRQ_STATUS which stays 0 while TCS 1 IRQ is masked in RSC_DRV_IRQ_ENABLE! */
		for (unsigned i = 0U; i < 10000U; ++i) {
			IODelay(5);
			bool ok = (rd32(rt->rscW, tcsBase + rt->rscLayout.status) & 1U) == 1U;
			for (unsigned c = 0U; ok && c < count; ++c) {
				const uint32_t v = rd32(rt->rscW,
				                        tcsBase + rt->rscLayout.cmd_msgid + 12U + c * rt->rscLayout.cmd_stride);
				ok = (v != 0xFFFFFFFFU) && ((v & 0x00010100U) == 0x00010100U);
			}
			if (ok) {
				done = true;
				break;
			}
		}
		if (done) {
			/* Clean up TCS 1 ONLY on verified completion so an active timed-out TCS is never clobbered. */
			wr32(rt->rscW, tcsBase + rt->rscLayout.control, 1U << 16); /* ACTIVE_MODE */
			wr32(rt->rscW, tcsBase + rt->rscLayout.control, 0U);
			wr32(rt->rscW, tcsBase + rt->rscLayout.cmd_enable, 0U);
			wr32(rt->rscW, tcsBase + rt->rscLayout.wait_for_cmpl, 0U);
			wr32(rt->rscW, tcsOff + rt->rscLayout.irq_clear, tcsBit);
			wr32(rt->rscW, tcsOff + 0x00U, (rd32(rt->rscW, tcsOff + 0x00U) & ~tcsBit) | (oldIrqEn & tcsBit));
		} else {
			/* Keep timed-out TCS triggered with its IRQ masked (matches BaldurQcomRpmh.c). */
			rc = -ETIMEDOUT;
		}
	}

	releaseSharedLock(&baldur_rpmh_drv2_owner);
	return rc;
}

/* One cold boot per runtime. Expose the completed command results without
 * having the diagnostic reader touch DRV2 or wake a sleeping DSP. */
static uint32_t gLp0Addr;
static int gLp0On = -EINPROGRESS;
static int gLp0Off = -EINPROGRESS;

int
voteProxyRails(AdspRuntime *rt, uint32_t lcxIdx, uint32_t lmxIdx, bool enableBcm)
{
	uint32_t addrs[4];
	uint32_t vals[4];
	unsigned n = 0U;
	addrs[n] = rt->rpmhPlan.lcx.address; vals[n++] = lcxIdx;
	addrs[n] = rt->rpmhPlan.lmx.address; vals[n++] = lmxIdx;
	if (rt->rpmhPlan.has_xo) {
		addrs[n] = rt->rpmhPlan.xo.address;
		vals[n++] = (lcxIdx || lmxIdx) ? rt->rpmhPlan.xo_max_idx : 0U;
	}
	int rc = rscSendPolledTcs1(rt, addrs, vals, n);
	if (rc != 0) return rc;

	if (enableBcm) {
		__atomic_store_n(&gLp0Addr, rt->rpmhPlan.lp0_addr, __ATOMIC_RELAXED);
		if (!rt->rpmhPlan.lp0_addr) __atomic_store_n(&gLp0On, -ENOENT, __ATOMIC_RELEASE);
	}
	if (enableBcm && rt->rpmhPlan.bcm_count > 0U) {
		unsigned bn = rt->rpmhPlan.bcm_count;
		if (bn > 4U) bn = 4U;
		for (unsigned i = 0U; i < bn; ++i) {
			addrs[i] = rt->rpmhPlan.bcm[i].address;
			vals[i]  = WUJI_ADSP_BCM_VOTE_ON;
		}
		/* Best-effort BCM interconnect vote (non-fatal if a board omits one) */
		const int bcmRc = rscSendPolledTcs1(rt, addrs, vals, bn);
		rt->bcmVoted = bcmRc == 0;
		if (rt->rpmhPlan.lp0_addr) __atomic_store_n(&gLp0On, bcmRc, __ATOMIC_RELEASE);
	}
	rt->diag.rpmh_votes = (lcxIdx & 0xFFU) | ((lmxIdx & 0xFFU) << 8) |
	                      ((uint32_t)rt->rpmhPlan.bcm_count << 16);
	return 0;
}

/* --- SM8850P TrustZone SCM (BaldurPasScm: INTERRUPTED x0=1 + WAITQ_SLEEP/GET_WQ_CTX + EBUSY) --- */
void
initScmClient(AdspRuntime *rt)
{
	baldur_pas_scm_init(&rt->scm, rt->scmLock);
}

void
recordScm(AdspRuntime *rt, BaldurPasScmStatus st, const BaldurPasSmcResult &res)
{
	rt->diag.last_scm_status = (int32_t)st;
	rt->diag.last_scm_x0     = res.x0;
	rt->diag.last_scm_x1     = res.x1;
	rt->diag.scm_calls      += res.calls;
	rt->diag.scm_waitq      += res.waitq;
}

void
cleanToPoc(const void *va, size_t bytes)
{
	uint64_t ctr = 0ULL;
	__asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
	uintptr_t line = static_cast<uintptr_t>(4U) << ((ctr >> 16) & 15U);
	if (line == 0U || line > 4096U) line = 64U;
	uintptr_t p = reinterpret_cast<uintptr_t>(va) & ~(line - 1U);
	const uintptr_t end = reinterpret_cast<uintptr_t>(va) + bytes;
	for (; p < end; p += line) {
		__asm__ volatile("dc civac, %0" :: "r"(p) : "memory");
	}
	__asm__ volatile("dsb sy" ::: "memory");
}

/* --- Read-Only UFS LUN 4 modem_a FAT16 Firmware Loader --- */
int
lun4BlockRead(void *ctx, uint64_t lba, uint32_t count, void *dst)
{
	(void)ctx;
	return wuji_ufs_lun4_read(lba, count, dst);
}

struct SplitReadCtx {
	struct wuji_fat16_vol *vol;
	ModemSplitImage       *img;
};

int
splitPieceRead(void *ctx, unsigned piece, uint64_t offset, void *to, size_t length)
{
	SplitReadCtx *sc = static_cast<SplitReadCtx *>(ctx);
	if (!sc || piece >= sc->img->split.count) return -1;
	return wuji_fat16_read(sc->vol, &sc->img->piece[piece], offset, to, length) == WUJI_FAT16_OK ? 0 : -1;
}

int
mdtVirtualRead(void *ctx, uint64_t offset, void *to, size_t length)
{
	SplitReadCtx *sc = static_cast<SplitReadCtx *>(ctx);
	return qcom_mdt_split_read(&sc->img->split, splitPieceRead, sc, offset, to, length);
}

int
mountModemFat16(struct wuji_fat16_vol *vol)
{
	uint64_t blocks = 0ULL;
	uint32_t blkBytes = 0U;
	int rc = ENXIO;
	bool loggedWait = false;
	uint32_t waitedMs = 0U;
	for (unsigned attempt = 0U; attempt <= 124U; ++attempt) {
		rc = wuji_ufs_lun4_capacity(&blocks, &blkBytes);
		if (rc == 0 && blocks > 0ULL && blkBytes == WUJI_UFS_BLOCK_BYTES) {
			/* R157: Wi-Fi boot now explicitly serializes behind baldur_adsp_boot_state(),
			 * so ADSP no longer needs the old 2500 ms blind sleep (which used to push
			 * adsp-auth directly into Wi-Fi's t=4000 ms timer!). Wait only for GPU zap
			 * ready + a brief 300 ms settle (overridable via adsp-stagger-ms). */
			uint32_t staggerMaxMs = 3000U;
			uint32_t settleMs = 300U;
			if (PE_parse_boot_argn("adsp-stagger-ms", &staggerMaxMs, sizeof(staggerMaxMs)) != 0) {
				if (staggerMaxMs > 15000U) staggerMaxMs = 15000U;
				settleMs = staggerMaxMs;
			}
			uint32_t sleptMs = 0U;
			while (sleptMs < staggerMaxMs) {
				const bool gpuDone = (!baldur_a840_ready || baldur_a840_ready() != 0);
				if (gpuDone && sleptMs >= settleMs) break;
				IOSleep(100);
				sleptMs += 100U;
			}
			wuji_boot_log("wuji: adsp: lun4-ok waited=%us blks=%llu stagger=%ums (gpu=%d)\r\n",
			              waitedMs / 1000U, (unsigned long long)blocks, sleptMs,
			              baldur_a840_ready ? baldur_a840_ready() : -1);
			break;
		}
		if (attempt == 124U) {
			wuji_boot_log("wuji: adsp: UFS LUN4 timeout after %us rc=%d\r\n",
			              waitedMs / 1000U, rc);
			return (rc != 0) ? rc : ENXIO;
		}
		if (!loggedWait && attempt >= 2U) {
			loggedWait = true;
			wuji_boot_log("wuji: adsp: waiting for UFS LUN4 (rc=%d, up to 120s)...\r\n", rc);
		}
		const uint32_t pauseMs = (attempt == 0U) ? 250U : (attempt == 1U) ? 500U : 1000U;
		IOSleep(pauseMs);
		waitedMs += pauseMs;
	}

	Lun4ReadCtx rctx = { blocks, blkBytes };
	struct wuji_gpt_part part;
	int grc = wuji_gpt_find_part(lun4BlockRead, &rctx, blkBytes, blocks, "modem_a", &part);
	if (grc != WUJI_FAT16_OK) {
		grc = wuji_gpt_find_part(lun4BlockRead, &rctx, blkBytes, blocks, "modem_b", &part);
		if (grc != WUJI_FAT16_OK) return ENOENT;
	}
	int mrc = wuji_fat16_mount(vol, lun4BlockRead, &rctx, blkBytes, part.first_lba, part.num_blocks);
	return (mrc == WUJI_FAT16_OK) ? 0 : EIO;
}

int
openSplitModemImage(struct wuji_fat16_vol *vol, const char *baseName, ModemSplitImage *out)
{
	bzero(out, sizeof(*out));
	char path[64];
	snprintf(path, sizeof(path), "image/%s.b00", baseName);
	if (!wuji_fat16_path_allowed(path)) return EACCES;

	struct wuji_fat16_file hdrFile;
	int rc = wuji_fat16_open(vol, path, &hdrFile);
	if (rc != WUJI_FAT16_OK) return ENOENT;
	if (hdrFile.size < 52U || hdrFile.size > 65536U) return EFTYPE;

	uint8_t *hdrBuf = static_cast<uint8_t *>(IOMallocData(hdrFile.size));
	if (!hdrBuf) return ENOMEM;
	rc = wuji_fat16_read(vol, &hdrFile, 0ULL, hdrBuf, hdrFile.size);
	int src = (rc == WUJI_FAT16_OK) ? qcom_mdt_split(&out->split, hdrBuf, hdrFile.size) : QcomMdtReadError;
	IOFreeData(hdrBuf, hdrFile.size);
	if (src != QcomMdtOk) return EFTYPE;

	for (unsigned i = 0U; i < out->split.count; ++i) {
		if (out->split.piece[i].size == 0ULL) continue;
		snprintf(path, sizeof(path), "image/%s.b%02u", baseName, i);
		if (!wuji_fat16_path_allowed(path)) return EACCES;
		if (wuji_fat16_open(vol, path, &out->piece[i]) != WUJI_FAT16_OK) return ENOENT;
		if (out->piece[i].size < out->split.piece[i].size) return EFTYPE;
	}

	SplitReadCtx sctx = { vol, out };
	if (qcom_mdt_parse(&out->mdt, out->split.size, mdtVirtualRead, &sctx) != QcomMdtOk) {
		return EFTYPE;
	}
	out->total_size = out->split.size;
	return 0;
}

void
releaseSplitImage(ModemSplitImage *img)
{
	if (!img) return;
	if (img->metaTzLocked) {
		/* TrustZone may still hold an XPU lock over metaPhys: intentionally retain/leak
		 * the pages (exact A830Zap.cpp rule) so XNU never touches or reclaims them! */
		if (img->meta) {
			wuji_boot_log("wuji: adsp: meta-held-xpu pa=0x%llx(%lluB) retained\r\n",
			              (unsigned long long)img->metaPhys,
			              (unsigned long long)img->metaAllocBytes);
		}
		img->metaMap        = nullptr;
		img->meta           = nullptr;
		img->metaPhys       = 0ULL;
		img->metaAllocBytes = 0ULL;
		img->metaWcSet      = false;
		return;
	}
	if (img->metaMap) {
		img->metaMap->release();
		img->metaMap = nullptr;
	}
	if (img->metaWcSet && img->metaPhys != 0ULL) {
		for (uint64_t off = 0ULL; off < img->metaAllocBytes; off += (uint64_t)PAGE_SIZE) {
			pmap_set_cache_attributes((ppnum_t)((img->metaPhys + off) >> PAGE_SHIFT), VM_WIMG_USE_DEFAULT);
		}
		img->metaWcSet = false;
	}
	if (img->meta) {
		img->meta->complete();
		img->meta->release();
		img->meta = nullptr;
	}
	img->metaPhys       = 0ULL;
	img->metaAllocBytes = 0ULL;
}

int
authenticateHeader(AdspRuntime *rt, struct wuji_fat16_vol *vol, ModemSplitImage *img,
                   uint32_t pasId, uint64_t regionBase, uint64_t regionSize, const char *tag)
{
	/* Strict bounds validation BEFORE touching TrustZone or carveout RAM! */
	if (qcom_mdt_validate_region(&img->mdt, regionBase, regionSize) != QcomMdtOk) {
		return -ERANGE;
	}

	const uint64_t metaBytes = qcom_mdt_metadata_size(&img->mdt);
	if (metaBytes == 0ULL || metaBytes > 256ULL * 1024ULL) {
		return -EINVAL;
	}
	/* VM page-aligned contiguous allocation below 40-bit PA (4 KiB or VM16K safe). */
	const uint64_t allocBytes = (metaBytes + (uint64_t)PAGE_MASK) & ~(uint64_t)PAGE_MASK;
	const uint64_t kMetaPhysMask = ((UINT64_C(1) << 40) - 1ULL) & ~(uint64_t)PAGE_MASK;
	img->meta = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
		kernel_task,
		(IOOptionBits)kIODirectionInOut |
		(IOOptionBits)kIOMemoryMapperNone |
		(IOOptionBits)kIOMemoryPhysicallyContiguous,
		(mach_vm_size_t)allocBytes,
		kMetaPhysMask);
	if (!img->meta) {
		return -ENOMEM;
	}
	if (img->meta->prepare() != kIOReturnSuccess) {
		img->meta->release();
		img->meta = nullptr;
		return -ENOMEM;
	}

	uint64_t phys = 0ULL;
	for (uint64_t off = 0ULL; off < allocBytes; off += 4096ULL) {
		IOByteCount segLen = 0;
		const uint64_t segPa = img->meta->getPhysicalSegment((IOByteCount)off, &segLen, kIOMemoryMapperNone);
		if (!segPa || (segPa & 0xFFFULL) != 0ULL || segLen < 4096U ||
		    (off != 0ULL && segPa != phys + off)) {
			releaseSplitImage(img);
			return -ENOMEM;
		}
		if (off == 0ULL) phys = segPa;
	}
	img->metaPhys       = phys;
	img->metaAllocBytes = allocBytes;

	/* Clean+invalidate default WB alias, switch pages to Write-Combined, and map WC:
	 * no dirty cache line can be written back once TrustZone applies an XPU lock. */
	void *vaWb = img->meta->getBytesNoCopy();
	if (!vaWb) {
		releaseSplitImage(img);
		return -ENOMEM;
	}
	cleanToPoc(vaWb, (size_t)allocBytes);
	for (uint64_t off = 0ULL; off < allocBytes; off += (uint64_t)PAGE_SIZE) {
		pmap_set_cache_attributes((ppnum_t)((phys + off) >> PAGE_SHIFT), VM_WIMG_WCOMB);
	}
	img->metaWcSet = true;

	img->metaMap = img->meta->createMappingInTask(kernel_task, 0,
	                                              kIOMapAnywhere | kIOMapWriteCombineCache);
	if (!img->metaMap) {
		releaseSplitImage(img);
		return -ENOMEM;
	}
	uint8_t *va = reinterpret_cast<uint8_t *>(img->metaMap->getVirtualAddress());
	bzero(va, (size_t)allocBytes); /* Zero-pad tail to 4 KiB page boundary */
	SplitReadCtx sctx = { vol, img };
	if (qcom_mdt_metadata(&img->mdt, mdtVirtualRead, &sctx, va, metaBytes) != QcomMdtOk) {
		releaseSplitImage(img);
		return -EIO;
	}
	cleanToPoc(va, (size_t)allocBytes);

	/* Once PAS_INIT_IMAGE is invoked on phys, TZ owns an XPU lock until AUTH_AND_RESET succeeds. */
	img->metaTzLocked = true;
	BaldurPasSmcResult res = {};
	BaldurPasScmStatus st = baldur_pas_init_image(&rt->scm, pasId, phys, &res);
	recordScm(rt, st, res);
	wuji_boot_log("baldur: adsp: %s-init st=%d x0=%lld x1=0x%llx c=%u wq=%u pa=0x%llx(%lluB)\r\n",
	              tag, (int)st, (long long)res.x0, (unsigned long long)res.x1,
	              (unsigned)res.calls, (unsigned)res.waitq,
	              (unsigned long long)phys, (unsigned long long)allocBytes);
	if (st != BaldurPasScmOk) {
		return -1;
	}
	if (img->mdt.relocatable) {
		const uint64_t span = qcom_mdt_span(&img->mdt);
		if (span > regionSize) return -ERANGE;
		res = {};
		st = baldur_pas_mem_setup(&rt->scm, pasId, regionBase, span, &res);
		recordScm(rt, st, res);
		wuji_boot_log("baldur: adsp: %s-mem st=%d x0=%lld x1=0x%llx c=%u wq=%u base=0x%llx span=0x%llx\r\n",
		              tag, (int)st, (long long)res.x0, (unsigned long long)res.x1,
		              (unsigned)res.calls, (unsigned)res.waitq,
		              (unsigned long long)regionBase, (unsigned long long)span);
		if (st != BaldurPasScmOk) {
			return -2;
		}
	}
	return 0;
}

int
loadSegments(struct wuji_fat16_vol *vol, ModemSplitImage *img,
             uint64_t regionBase, uint64_t regionSize)
{
	if (qcom_mdt_validate_region(&img->mdt, regionBase, regionSize) != QcomMdtOk) {
		return -ERANGE;
	}

	Window region = {};
	if (!mapWindow(region, regionBase, regionSize, kIOMapWriteCombineCache)) {
		return -ENOMEM;
	}

	constexpr size_t kChunk = 256U * 1024U;
	uint8_t *bounce = static_cast<uint8_t *>(IOMallocData(kChunk));
	int rc = bounce ? 0 : -ENOMEM;
	SplitReadCtx sctx = { vol, img };

	for (unsigned i = 0U; rc == 0 && i < img->mdt.count; ++i) {
		const QcomMdtSegment &seg = img->mdt.segment[i];
		if (!seg.load) continue;
		uint64_t at = 0ULL;
		if (qcom_mdt_place(&img->mdt, i, regionBase, regionSize, &at) != QcomMdtOk) {
			rc = -ERANGE;
			break;
		}
		uint8_t *dst = const_cast<uint8_t *>(region.va) + at;
		for (uint64_t done = 0ULL; rc == 0 && done < seg.file_size;) {
			const size_t n = (seg.file_size - done < kChunk) ? (size_t)(seg.file_size - done) : kChunk;
			if (mdtVirtualRead(&sctx, seg.file_offset + done, bounce, n) != QcomMdtOk) {
				rc = -EIO;
				break;
			}
			memcpy(dst + done, bounce, n);
			done += n;
		}
		if (rc == 0 && seg.memory_size > seg.file_size) {
			bzero(dst + seg.file_size, (size_t)(seg.memory_size - seg.file_size));
		}
	}
	__asm__ volatile("dsb sy" ::: "memory");
	if (bounce) IOFreeData(bounce, kChunk);
	unmapWindow(region);
	return rc;
}

/* --- GLINK Client Multiplexer Callbacks (ADSP thread) --- */
void
clientStateCb(void *ctx, QcomGlinkChannel *ch, int up)
{
	(void)ch;
	WujiAdspChannel *c = static_cast<WujiAdspChannel *>(ctx);
	__atomic_store_n(&c->up, up ? 1U : 0U, __ATOMIC_RELEASE);
	if (c->client.state) {
		c->client.state(c->context, up);
	}
}

void
clientReceiveCb(void *ctx, QcomGlinkChannel *ch, const uint8_t *data, uint32_t length)
{
	(void)ch;
	WujiAdspChannel *c = static_cast<WujiAdspChannel *>(ctx);
	if (c->client.receive) {
		c->client.receive(c->context, data, length);
	}
}

void
applyClients(AdspRuntime *rt)
{
	if (!rt->glinkStarted) return;
	const uint32_t count = __atomic_load_n(&rt->clientCount, __ATOMIC_ACQUIRE);
	static const QcomGlinkClient kGlinkCli = { clientStateCb, clientReceiveCb };
	for (uint32_t i = 0U; i < count; ++i) {
		WujiAdspChannel *c = rt->clients[i];
		if (c && !c->glink) {
			c->glink = qcom_glink_channel(&rt->glink, c->name, c->intent_size, c->intent_count,
			                              c->storage, &kGlinkCli, c, c->initiator);
		}
	}
}

void
pumpSends(AdspRuntime *rt)
{
	if (!rt->glinkStarted || !gLock) return;
	const uint32_t count = __atomic_load_n(&rt->clientCount, __ATOMIC_ACQUIRE);
	for (uint32_t i = 0U; i < count; ++i) {
		WujiAdspChannel *c = rt->clients[i];
		if (!c || !c->glink || !c->glink->up) continue;
		for (;;) {
			QueuedMsg msg;
			bool have = false;
			IOLockLock(gLock);
			if (c->count > 0U) {
				msg = c->queue[c->head];
				have = true;
			}
			IOLockUnlock(gLock);
			if (!have) break;
			const int rc = qcom_glink_send(&rt->glink, c->glink, msg.data, msg.length);
			if (rc == QcomGlinkAgain) break;
			IOLockLock(gLock);
			if (c->count > 0U) {
				c->head = (c->head + 1U) % kQueueSlots;
				c->count--;
			}
			IOLockUnlock(gLock);
		}
	}
}

void
serviceSmp2p(AdspRuntime *rt)
{
	if (!rt->p2p.out) return;
	if (!rt->p2p.in) {
		volatile uint8_t *in = findSmemItem(rt, WUJI_ADSP_ITEM_SMP2P_IN, nullptr);
		if (!in) return;
		rt->p2p.in = reinterpret_cast<volatile uint32_t *>(in);
	}
	uint32_t value = 0U, changed = 0U;
	if (qcom_smp2p_service(&rt->p2p, "slave-kernel", &value, &changed)) {
		kickSmp2p(rt);
	}
	rt->slaveBits = value;
	rt->diag.slave_bits = (int32_t)value;
	if (changed & value & WUJI_ADSP_SMP2P_FATAL) {
		readCrashReason(rt);
	}
	if ((value & WUJI_ADSP_SMP2P_HANDOVER) && !rt->handedOver) {
		rt->handedOver = true;
		const int arcRc = voteProxyRails(rt, 0U, 0U, false);
		/* The remote processor owns its DDR path now. Keep the shared
		 * MC0, SH0 and SN0 requests intact. Never release on a warm attach. */
		const uint32_t addr = wuji_adsp_lp0_release_addr(&rt->rpmhPlan, value, rt->bcmVoted);
		if (addr) {
			uint32_t release = 1U;
			(void)PE_parse_boot_argn("baldur-adsp-lp0-release", &release, sizeof(release));
			const uint32_t data = WUJI_ADSP_BCM_VOTE_OFF;
			const int rc = arcRc ? arcRc : (release ? rscSendPolledTcs1(rt, &addr, &data, 1U) : -ECANCELED);
			__atomic_store_n(&gLp0Off, rc, __ATOMIC_RELEASE);
		}
		baldur_sleep_proxy_record(kBaldurAdspEnd);
	}
}

void
serviceGlink(AdspRuntime *rt)
{
	if (!rt->glinkStarted) return;
	if (!rt->glink.rx.data) {
		uint32_t rxSize = 0U;
		volatile uint8_t *rx = findSmemItem(rt, WUJI_ADSP_ITEM_GLINK_RX, &rxSize);
		if (rx && rxSize > 0U) {
			qcom_glink_set_rx(&rt->glink, rx, rxSize);
			rt->diag.smem_items |= (1U << 4);
		}
	}
	qcom_glink_poll(&rt->glink);
	pumpSends(rt);

	uint32_t upMask = 0U;
	const uint32_t count = __atomic_load_n(&rt->clientCount, __ATOMIC_ACQUIRE);
	for (uint32_t i = 0U; i < count; ++i) {
		if (rt->clients[i] && rt->clients[i]->glink && rt->clients[i]->glink->up) {
			upMask |= (1U << i);
		}
	}
	rt->diag.glink_rx      = rt->glink.rx_messages;
	rt->diag.glink_tx      = rt->glink.tx_messages;
	rt->diag.glink_flags   = upMask |
	                         ((uint32_t)rt->glink.version_agreed << 14) |
	                         ((uint32_t)rt->glink.broken << 15);
	rt->diag.unknown_opens = rt->glink.unknown_opens;
	if (rt->glink.unknown_opens && strncmp(rt->diag.note, "crash: ", 7U) != 0) {
		setNote(rt, "open: ", rt->glink.unknown_names);
	}
	const int32_t cur = __atomic_load_n(&rt->diag.stage, __ATOMIC_ACQUIRE);
	if (rt->glink.version_agreed && cur >= WUJI_ADSP_STATE_READY && cur < WUJI_ADSP_STATE_GLINK) {
		setStage(rt, WUJI_ADSP_STATE_GLINK);
		wuji_boot_log("wuji: adsp: glink-up rx=%u tx=%u flags=0x%x\r\n",
		              (unsigned)rt->diag.glink_rx, (unsigned)rt->diag.glink_tx,
		              (unsigned)rt->diag.glink_flags);
	}
	if (upMask && cur >= WUJI_ADSP_STATE_GLINK && cur < WUJI_ADSP_STATE_ACTIVE) {
		setStage(rt, WUJI_ADSP_STATE_ACTIVE);
	}
}

void
serviceEvents(AdspRuntime *rt, uint32_t bits)
{
	if (bits & kEvAop) {
		qcom_qmp_step(&rt->qmp);
	}
	if (bits & (kEvSmp2p | kEvGlink)) {
		serviceSmp2p(rt);
	}
	if (bits & (kEvGlink | kEvSend)) {
		applyClients(rt);
		serviceGlink(rt);
	}
}

template <typename Pred>
bool
waitUntil(AdspRuntime *rt, uint32_t ms, Pred done)
{
	uint64_t deadline = 0ULL;
	clock_interval_to_deadline(ms, kMillisecondScale, &deadline);
	while (!done()) {
		const uint64_t now = mach_absolute_time();
		if (now >= deadline) return done();
		uint64_t leftNs = 0ULL;
		absolutetime_to_nanoseconds(deadline - now, &leftNs);
		uint32_t waitMs = (uint32_t)(leftNs / 1000000ULL) + 1U;
		if (waitMs > 50U) waitMs = 50U;
		serviceEvents(rt, waitEvents(rt, waitMs));
	}
	return true;
}

/* --- Phase 1: Strictly Read-Only Hardware Survey --- */
void
surveyHardware(AdspRuntime *rt)
{
	uint32_t bits = 0U;
	if (qcom_smem_partition(&rt->smem, QCOM_SMEM_HOST_APPS, WUJI_ADSP_REMOTE_PID, &rt->part) == QcomSmemOk) {
		bits |= (1U << 8);
		static const uint16_t kIds[5] = {
			WUJI_ADSP_ITEM_SMP2P_IN, WUJI_ADSP_ITEM_SMP2P_OUT,
			WUJI_ADSP_ITEM_GLINK_DSC, WUJI_ADSP_ITEM_GLINK_TX, WUJI_ADSP_ITEM_GLINK_RX
		};
		for (unsigned i = 0U; i < 5U; ++i) {
			if (findSmemItem(rt, kIds[i], nullptr)) bits |= (1U << i);
		}
	}
	QcomSmemPartition global;
	if (qcom_smem_partition(&rt->smem, QCOM_SMEM_HOST_GLOBAL, QCOM_SMEM_HOST_GLOBAL, &global) == QcomSmemOk) {
		bits |= (1U << 9);
	}
	rt->diag.smem_items = bits;
	rt->diag.slave_bits = -1;

	if (volatile uint8_t *in = findSmemItem(rt, WUJI_ADSP_ITEM_SMP2P_IN, nullptr)) {
		QcomSmp2p view = {};
		view.in = reinterpret_cast<volatile uint32_t *>(in);
		view.local_pid  = QCOM_SMEM_HOST_APPS;
		view.remote_pid = WUJI_ADSP_REMOTE_PID;
		if (qcom_smp2p_check_in(view.in, QCOM_SMEM_HOST_APPS, WUJI_ADSP_REMOTE_PID) == 0) {
			const int idx = qcom_smp2p_find_in(&view, "slave-kernel");
			if (idx >= 0) {
				rt->slaveBits = qcom_smp2p_in_value(&view, idx);
				rt->diag.slave_bits = (int32_t)rt->slaveBits;
			}
		}
	}

	const uint32_t up = 0xFFFFU;
	rt->diag.qmp_status =
		((rd32(rt->aossW, 0x00U) == 0x4D41494CU) ? (1U << 12) : 0U) |
		((rd32(rt->aossW, 0x0CU) == up) ? (1U << 8) : 0U) |
		((rd32(rt->aossW, 0x24U) == up) ? (1U << 9) : 0U) |
		((rd32(rt->aossW, 0x14U) == up) ? (1U << 10) : 0U) |
		((rd32(rt->aossW, 0x2CU) == up) ? (1U << 11) : 0U);
	rt->diag.rsc_drv_id = rd32(rt->rscW, 0x00U);
	readCrashReason(rt);
}

bool
attachIpccIrq(AdspRuntime *rt)
{
	int rc = baldur_ipcc_register(QCOM_IPCC_CLIENT_LPASS, QCOM_IPCC_SIGNAL_SMP2P, &adspIpccDispatch, rt);
	if (rc == 0) {
		rc = baldur_ipcc_register(QCOM_IPCC_CLIENT_LPASS, QCOM_IPCC_SIGNAL_GLINK_QMP, &adspIpccDispatch, rt);
	}
	if (rc == 0) {
		rc = baldur_ipcc_register(QCOM_IPCC_CLIENT_AOP, QCOM_IPCC_SIGNAL_GLINK_QMP, &adspIpccDispatch, rt);
	}
	if (rc != 0) {
		setFail(rt, WUJI_ADSP_STATE_DOORBELLS, rc);
		return false;
	}
	return true;
}

bool
readCmdDbAndPlan(AdspRuntime *rt)
{
	uint8_t *copy = static_cast<uint8_t *>(IOMallocData(WUJI_SZ_CMD_DB));
	if (!copy) return false;

	Window dbW = {};
	bool ok = mapWindow(dbW, WUJI_PA_CMD_DB, WUJI_SZ_CMD_DB, kIOMapWriteCombineCache);
	if (ok) {
		for (uint64_t i = 0ULL; i < WUJI_SZ_CMD_DB; i += 4ULL) {
			const uint32_t w = rd32(dbW, i);
			memcpy(copy + i, &w, 4U);
		}
		unmapWindow(dbW);
		ok = (wuji_adsp_plan_rpmh(copy, WUJI_SZ_CMD_DB, &rt->rpmhPlan) == QcomRpmhOk);
	}
	IOFreeData(copy, WUJI_SZ_CMD_DB);
	return ok;
}

bool
sendAossLoadState(AdspRuntime *rt)
{
	bool locked = acquireSharedLock(&baldur_aoss_qmp_owner, 3000U);
	if (!locked) {
		setFail(rt, WUJI_ADSP_STATE_LOADSTATE, -EBUSY);
		return false;
	}

	qcom_qmp_init(&rt->qmp, reinterpret_cast<volatile uint32_t *>(rt->aossW.va),
	              0x400U, kickAop, rt);
	for (int phase = 0; phase < 4 && qcom_qmp_step(&rt->qmp) > 0 && rt->qmp.state != QcomQmpOpen; ++phase) {
		(void)waitUntil(rt, 1000U, [rt]() {
			return qcom_qmp_step(&rt->qmp) == QcomQmpOpen || rt->qmp.state < 0;
		});
	}
	rt->diag.qmp_status = (rt->diag.qmp_status & ~0xFFU) | ((uint32_t)rt->qmp.state & 0xFFU);

	bool ok = false;
	if (rt->qmp.state == QcomQmpOpen) {
		if (qcom_qmp_send(&rt->qmp, "{class: image, res: load_state, name: adsp, val: on}") == QcomQmpSending) {
			ok = waitUntil(rt, 1000U, [rt]() {
				return qcom_qmp_step(&rt->qmp) == QcomQmpOpen;
			});
			if (!ok) {
				qcom_qmp_abandon(&rt->qmp);
				setFail(rt, WUJI_ADSP_STATE_LOADSTATE, -ETIMEDOUT);
			}
		} else {
			setFail(rt, WUJI_ADSP_STATE_LOADSTATE, -EBUSY);
		}
	} else {
		setFail(rt, WUJI_ADSP_STATE_LOADSTATE, rt->qmp.state);
	}

	releaseSharedLock(&baldur_aoss_qmp_owner);
	return ok;
}


/* Canoe (SM8850) LLCC v6 Island SCID 12 configuration for ADSP 6-axis IMU.
 * Offsets & parameters verified directly against stock llcc-qcom.ko:
 *   - Windows (Device-nGnRE, EL1-accessible under Gunyah):
 *       ch0=0x31800000, bcast_or=0x34800000, bcast_and=0x34C00000 (0x200000 each)
 *   - llcc_v6_reg_offset: HW_INFO=0x64000, STATUS0=0x6400C, ATTR0..3=0x41000/08/10/14 + 64*s,
 *       offset[9]=0x42018 (byte[43]), offset[14]=0x42040 (byte[48]).
 *   - canoe_data[19] (usecase 46, SCID 12): max_cap=0x1f01 (7937 KiB), priority=7,
 *       fixed_size=1, bonus_ways=0x7fffffff, res_ways=0, cache_mode=0, ptw=0,
 *       write_scid_en=0, write_scid_cacheable_en=0, activate_on_init=0,
 *       byte[43]=1 (0x42018 bit 12), byte[48]=1 (0x42040 bit 12).
 * Disjoint from GPU SCID 9/11; read-before-write preserves non-zero firmware values;
 * never fails ADSP cold-boot on mismatch. Boot-arg wuji-adsp-llcc=0 bypasses. */
void
configureAdspIslandScid12()
{
	unsigned enable = 1U;
	(void)PE_parse_boot_argn("wuji-adsp-llcc", &enable, sizeof(enable));
	if (enable == 0U) {
		wuji_boot_log("wuji: adsp: llcc scid12 bypassed (wuji-adsp-llcc=0)\r\n");
		return;
	}

	constexpr uint64_t kLlccCh0Pa      = 0x31800000ULL;
	constexpr uint64_t kLlccBcastOrPa  = 0x34800000ULL;
	constexpr uint64_t kLlccBcastAndPa = 0x34C00000ULL;
	constexpr uint64_t kLlccWinBytes   = 0x00200000ULL;

	constexpr uint64_t kHwInfoOff      = 0x64000ULL;
	constexpr uint64_t kStatus0Off     = 0x6400CULL;
	constexpr uint64_t kAttr0Base      = 0x41000ULL;
	constexpr uint64_t kAttr1Base      = 0x41008ULL;
	constexpr uint64_t kAttr2Base      = 0x41010ULL;
	constexpr uint64_t kAttr3Base      = 0x41014ULL;
	constexpr uint64_t kAttrStride     = 0x40ULL;
	constexpr uint64_t kOff42018       = 0x42018ULL;
	constexpr uint64_t kOff42040       = 0x42040ULL;

	constexpr uint32_t kScid           = 12U;
	constexpr uint32_t kScidBit        = (1U << kScid);
	constexpr uint32_t kMaxCapKib      = 0x1F01U;     /* 7937 KiB */
	constexpr uint32_t kWantAttr0      = 0x00000000U; /* res_ways = 0 */
	constexpr uint32_t kWantAttr1      = 0x7FFFFFFFU; /* bonus_ways */
	constexpr uint32_t kWantAttr2      = (1U << 8) | (7U << 12); /* fixed_size=1, prio=7 */

	Window ch0 = {}, bOr = {}, bAnd = {};
	if (!mapWindow(ch0, kLlccCh0Pa, kLlccWinBytes, kIOMapInhibitCache) ||
	    !mapWindow(bOr, kLlccBcastOrPa, kLlccWinBytes, kIOMapInhibitCache) ||
	    !mapWindow(bAnd, kLlccBcastAndPa, kLlccWinBytes, kIOMapInhibitCache)) {
		unmapWindow(bAnd);
		unmapWindow(bOr);
		unmapWindow(ch0);
		wuji_boot_log("wuji: adsp: llcc scid12 map failed (continuing)\r\n");
		return;
	}

	const uint32_t hwVer = rd32(bOr, kHwInfoOff);
	const uint32_t status0 = rd32(ch0, kStatus0Off);
	const uint32_t banks = status0 >> 28;
	if (hwVer < 0x06000000U || banks == 0U || banks > 15U) {
		unmapWindow(bAnd);
		unmapWindow(bOr);
		unmapWindow(ch0);
		wuji_boot_log("wuji: adsp: llcc scid12 unsupported ver=0x%08x st0=0x%08x banks=%u\r\n",
		              hwVer, status0, banks);
		return;
	}

	const uint32_t wantAttr3 = static_cast<uint32_t>(((static_cast<uint64_t>(kMaxCapKib) * 1024ULL) / banks) >> 6);
	struct RegSpec { uint64_t off; uint32_t want; uint32_t before; uint32_t after; bool wrote; bool kept; bool bad; };
	RegSpec attrs[4] = {
		{ kAttr0Base + kAttrStride * kScid, kWantAttr0, 0U, 0U, false, false, false },
		{ kAttr1Base + kAttrStride * kScid, kWantAttr1, 0U, 0U, false, false, false },
		{ kAttr2Base + kAttrStride * kScid, kWantAttr2, 0U, 0U, false, false, false },
		{ kAttr3Base + kAttrStride * kScid, wantAttr3,  0U, 0U, false, false, false },
	};

	unsigned mismatches = 0U;
	for (unsigned i = 0U; i < 4U; ++i) {
		attrs[i].before = rd32(bOr, attrs[i].off);
		if (attrs[i].before != 0U) {
			attrs[i].after = attrs[i].before;
			attrs[i].kept  = true;
			continue;
		}
		if (attrs[i].want == 0U) {
			attrs[i].after = 0U;
			continue;
		}
		wr32(bOr, attrs[i].off, attrs[i].want);
		attrs[i].wrote = true;
		attrs[i].after = rd32(bOr, attrs[i].off);
		if (attrs[i].after != attrs[i].want) {
			attrs[i].bad = true;
			mismatches++;
		}
	}

	const uint64_t bitRegs[2] = { kOff42018, kOff42040 };
	uint32_t bPre[2] = {}, bPost[2] = {};
	for (unsigned i = 0U; i < 2U; ++i) {
		bPre[i] = rd32(bOr, bitRegs[i]);
		if ((bPre[i] & kScidBit) != 0U) {
			bPost[i] = bPre[i];
			continue;
		}
		const uint32_t target = bPre[i] | kScidBit;
		wr32(bOr, bitRegs[i], target);
		bPost[i] = rd32(bOr, bitRegs[i]);
		if ((bPost[i] & kScidBit) == 0U) {
			mismatches++;
		}
	}

	const uint32_t trpOr  = rd32(bOr,  static_cast<uint64_t>(kScid) * 0x1000ULL + 4ULL);
	const uint32_t trpAnd = rd32(bAnd, static_cast<uint64_t>(kScid) * 0x1000ULL + 4ULL);

	unmapWindow(bAnd);
	unmapWindow(bOr);
	unmapWindow(ch0);

	wuji_boot_log("wuji: adsp: llcc scid12 ver=0x%08x banks=%u a0=%x->%x a1=%x->%x a2=%x->%x a3=%x->%x\r\n",
	              hwVer, banks,
	              attrs[0].before, attrs[0].after,
	              attrs[1].before, attrs[1].after,
	              attrs[2].before, attrs[2].after,
	              attrs[3].before, attrs[3].after);
	wuji_boot_log("wuji: adsp: llcc scid12 42018=%x->%x 42040=%x->%x trp=%x/%x mis=%u\r\n",
	              bPre[0], bPost[0], bPre[1], bPost[1], trpOr, trpAnd, mismatches);
}

bool
coldBootAdsp(AdspRuntime *rt)
{
	/* If ADSP is already READY (e.g. warmed by earlier stage), attach directly to GLINK! */
	if (rt->diag.slave_bits > 0 && ((uint32_t)rt->diag.slave_bits & WUJI_ADSP_SMP2P_READY)) {
		if (!attachIpccIrq(rt)) return false;
		/* A live peer may already own the other end of the link. Reuse
		 * the existing AP item only if its header and named entry match. */
		uint32_t bytes = 0;
		volatile uint8_t *ptr = findSmemItem(rt, WUJI_ADSP_ITEM_SMP2P_OUT, &bytes);
		QcomSmp2p view = {};
		view.in = reinterpret_cast<volatile uint32_t *>(ptr);
		if (bytes >= QCOM_SMP2P_ITEM_BYTES &&
		    !qcom_smp2p_check_in(view.in, WUJI_ADSP_REMOTE_PID, QCOM_SMEM_HOST_APPS)) {
			rt->p2p.out = view.in;
			rt->p2p.local_pid = QCOM_SMEM_HOST_APPS;
			rt->p2p.remote_pid = WUJI_ADSP_REMOTE_PID;
			rt->sleepEntry = qcom_smp2p_find_in(&view, "sleepstate");
			if (wuji_adsp_sleepstate(&rt->p2p, rt->sleepEntry, 1) > 0) kickSmp2p(rt);
		}
		setStage(rt, WUJI_ADSP_STATE_READY);
		return true;
	}

	/* Heap-allocate FAT16 volume + split image descriptors (zero static __DATA bloat) */
	struct wuji_fat16_vol *vol = static_cast<struct wuji_fat16_vol *>(IOMallocData(sizeof(*vol)));
	ModemSplitImage *dtbImg    = static_cast<ModemSplitImage *>(IOMallocData(sizeof(*dtbImg)));
	ModemSplitImage *adspImg   = static_cast<ModemSplitImage *>(IOMallocData(sizeof(*adspImg)));
	if (!vol || !dtbImg || !adspImg) {
		if (adspImg) IOFreeData(adspImg, sizeof(*adspImg));
		if (dtbImg)  IOFreeData(dtbImg, sizeof(*dtbImg));
		if (vol)     IOFreeData(vol, sizeof(*vol));
		setFail(rt, WUJI_ADSP_STATE_FIRMWARE, -ENOMEM);
		return false;
	}

	int rc = mountModemFat16(vol);
	if (rc == 0) rc = openSplitModemImage(vol, "adsp_dtb", dtbImg);
	if (rc == 0) rc = openSplitModemImage(vol, "adsp", adspImg);
	if (rc != 0) {
		setNote(rt, "fw: ", "lun4 modem_a open failed");
		setFail(rt, WUJI_ADSP_STATE_FIRMWARE, -rc);
		IOFreeData(adspImg, sizeof(*adspImg));
		IOFreeData(dtbImg, sizeof(*dtbImg));
		IOFreeData(vol, sizeof(*vol));
		return false;
	}

	/* Validate carveout bounds BEFORE touching any hardware registers */
	if (wuji_adsp_validate_dtb_mdt(&dtbImg->mdt) != QcomMdtOk ||
	    wuji_adsp_validate_adsp_mdt(&adspImg->mdt) != QcomMdtOk) {
		setNote(rt, "fw: ", "mdt carveout bounds violation");
		setFail(rt, WUJI_ADSP_STATE_FIRMWARE, -ERANGE);
		IOFreeData(adspImg, sizeof(*adspImg));
		IOFreeData(dtbImg, sizeof(*dtbImg));
		IOFreeData(vol, sizeof(*vol));
		return false;
	}
	rt->diag.adsp_kib = (uint32_t)(adspImg->total_size >> 10);
	setStage(rt, WUJI_ADSP_STATE_FIRMWARE);

	/* Step 2: Allocate & initialize outbound SMP2P item 429 */
	rc = allocSmemItem(rt, WUJI_ADSP_ITEM_SMP2P_OUT, QCOM_SMP2P_ITEM_BYTES);
	uint32_t p2pBytes = 0;
	volatile uint8_t *p2pOut = (rc == 0) ? findSmemItem(rt, WUJI_ADSP_ITEM_SMP2P_OUT, &p2pBytes) : nullptr;
	if (rc != 0 || !p2pOut || p2pBytes < QCOM_SMP2P_ITEM_BYTES) {
		setFail(rt, WUJI_ADSP_STATE_SMP2P, (rc != 0) ? rc : -ENOENT);
		IOFreeData(adspImg, sizeof(*adspImg));
		IOFreeData(dtbImg, sizeof(*dtbImg));
		IOFreeData(vol, sizeof(*vol));
		return false;
	}
	qcom_smp2p_init_out(&rt->p2p, reinterpret_cast<volatile uint32_t *>(p2pOut),
	                    QCOM_SMEM_HOST_APPS, WUJI_ADSP_REMOTE_PID);
	rt->stopEntry = qcom_smp2p_add_entry(&rt->p2p, "master-kernel");
	rt->sleepEntry = qcom_smp2p_add_entry(&rt->p2p, "sleepstate");
	/* Initial AP-awake value goes out with the existing boot doorbell. */
	(void)wuji_adsp_sleepstate(&rt->p2p, rt->sleepEntry, 1);
	rt->diag.smem_items |= (1U << 1);
	setStage(rt, WUJI_ADSP_STATE_SMP2P);

	/* Step 3: Attach IPCC GIC SPI 246 (INTID 278) & ring SMP2P doorbell */
	if (!attachIpccIrq(rt)) {
		IOFreeData(adspImg, sizeof(*adspImg));
		IOFreeData(dtbImg, sizeof(*dtbImg));
		IOFreeData(vol, sizeof(*vol));
		return false;
	}
	kickSmp2p(rt);
	setStage(rt, WUJI_ADSP_STATE_DOORBELLS);

	/* Step 4: AOSS QMP load_state = on (GPU-safe CAS lock) */
	if (!sendAossLoadState(rt)) {
		IOFreeData(adspImg, sizeof(*adspImg));
		IOFreeData(dtbImg, sizeof(*dtbImg));
		IOFreeData(vol, sizeof(*vol));
		return false;
	}
	setStage(rt, WUJI_ADSP_STATE_LOADSTATE);

	/* Step 5: RPMh proxy rail + BCM votes via polled TCS 1 (GPU & Wi-Fi safe) */
	if (!readCmdDbAndPlan(rt)) {
		setFail(rt, WUJI_ADSP_STATE_RAILS, -ENOENT);
		IOFreeData(adspImg, sizeof(*adspImg));
		IOFreeData(dtbImg, sizeof(*dtbImg));
		IOFreeData(vol, sizeof(*vol));
		return false;
	}
	baldur_sleep_proxy_record(kBaldurAdspPre);
	rc = voteProxyRails(rt, rt->rpmhPlan.lcx_max_idx, rt->rpmhPlan.lmx_max_idx, true);
	if (!rc) baldur_sleep_proxy_record(kBaldurAdspOn);
	if (rc != 0) {
		setFail(rt, WUJI_ADSP_STATE_RAILS, rc);
		IOFreeData(adspImg, sizeof(*adspImg));
		IOFreeData(dtbImg, sizeof(*dtbImg));
		IOFreeData(vol, sizeof(*vol));
		return false;
	}
	setStage(rt, WUJI_ADSP_STATE_RAILS);
	wuji_boot_log("wuji: adsp: votes-ok qmp=0x%x rpmh=0x%x dtb=%uKiB adsp=%uKiB\r\n",
	              (unsigned)rt->diag.qmp_status, (unsigned)rt->diag.rpmh_votes,
	              (unsigned)(dtbImg->total_size >> 10), (unsigned)rt->diag.adsp_kib);

	/* Step 6a: PAS_ID_ADSP_DTB = 36 @ 0xA1380000 (512 KiB) */
	rc = authenticateHeader(rt, vol, dtbImg, WUJI_PAS_ID_ADSP_DTB, WUJI_PA_ADSP_DTB, WUJI_SZ_ADSP_DTB, "dtb");
	if (rc == 0) rc = loadSegments(vol, dtbImg, WUJI_PA_ADSP_DTB, WUJI_SZ_ADSP_DTB);
	if (rc == 0) {
		BaldurPasSmcResult dtbAuth = {};
		BaldurPasScmStatus dtbSt = baldur_pas_auth_and_reset(&rt->scm, WUJI_PAS_ID_ADSP_DTB, &dtbAuth);
		recordScm(rt, dtbSt, dtbAuth);
		wuji_boot_log("baldur: adsp: dtb-auth st=%d x0=%lld x1=0x%llx c=%u wq=%u\r\n",
		              (int)dtbSt, (long long)dtbAuth.x0, (unsigned long long)dtbAuth.x1,
		              (unsigned)dtbAuth.calls, (unsigned)dtbAuth.waitq);
		if (dtbSt != BaldurPasScmOk) {
			rc = -3;
		} else {
			dtbImg->metaTzLocked = false;
		}
	}
	if (rc != 0) {
		setFail(rt, WUJI_ADSP_STATE_DTB, rc);
		(void)voteProxyRails(rt, 0U, 0U, false);
		releaseSplitImage(dtbImg);
		IOFreeData(adspImg, sizeof(*adspImg));
		IOFreeData(dtbImg, sizeof(*dtbImg));
		IOFreeData(vol, sizeof(*vol));
		return false;
	}
	releaseSplitImage(dtbImg); /* DTB authenticated: release metadata page cleanly */
	setStage(rt, WUJI_ADSP_STATE_DTB);

	/* Step 6b: PAS_ID_ADSP = 1 @ 0xA1400000 (exact 70.00 MiB = 0x04600000) */
	rc = authenticateHeader(rt, vol, adspImg, WUJI_PAS_ID_ADSP, WUJI_PA_ADSP, WUJI_SZ_ADSP, "adsp");
	if (rc == 0) rc = loadSegments(vol, adspImg, WUJI_PA_ADSP, WUJI_SZ_ADSP);
	if (rc != 0) {
		setFail(rt, WUJI_ADSP_STATE_LOADED, rc);
		(void)voteProxyRails(rt, 0U, 0U, false);
		releaseSplitImage(adspImg);
		IOFreeData(adspImg, sizeof(*adspImg));
		IOFreeData(dtbImg, sizeof(*dtbImg));
		IOFreeData(vol, sizeof(*vol));
		return false;
	}
	setStage(rt, WUJI_ADSP_STATE_LOADED);
	wuji_boot_log("wuji: adsp: adsp-load ok (%u KiB)\r\n", (unsigned)rt->diag.adsp_kib);

	configureAdspIslandScid12();

	const uint64_t began = mach_absolute_time();
	BaldurPasSmcResult adspAuth = {};
	BaldurPasScmStatus adspSt = baldur_pas_auth_and_reset(&rt->scm, WUJI_PAS_ID_ADSP, &adspAuth);
	recordScm(rt, adspSt, adspAuth);
	wuji_boot_log("baldur: adsp: adsp-auth st=%d x0=%lld x1=0x%llx c=%u wq=%u\r\n",
	              (int)adspSt, (long long)adspAuth.x0, (unsigned long long)adspAuth.x1,
	              (unsigned)adspAuth.calls, (unsigned)adspAuth.waitq);
	if (adspSt != BaldurPasScmOk) {
		setFail(rt, WUJI_ADSP_STATE_STARTED, -3);
		(void)voteProxyRails(rt, 0U, 0U, false);
		releaseSplitImage(adspImg); /* Retains XPU-locked metadata safely */
		IOFreeData(adspImg, sizeof(*adspImg));
		IOFreeData(dtbImg, sizeof(*dtbImg));
		IOFreeData(vol, sizeof(*vol));
		return false;
	}
	adspImg->metaTzLocked = false;
	releaseSplitImage(adspImg); /* ADSP authenticated: release metadata page cleanly */
	setStage(rt, WUJI_ADSP_STATE_STARTED);

	/* Step 6c: Wait up to 10 s for SMP2P slave-kernel READY (bit 1) or FATAL (bit 0) */
	const bool gotState = waitUntil(rt, 10000U, [rt]() {
		serviceSmp2p(rt);
		return (rt->slaveBits & (WUJI_ADSP_SMP2P_READY | WUJI_ADSP_SMP2P_FATAL)) != 0U;
	});
	uint64_t elapsedNs = 0ULL;
	absolutetime_to_nanoseconds(mach_absolute_time() - began, &elapsedNs);
	rt->diag.ready_ms = (uint32_t)(elapsedNs / 1000000ULL);

	IOFreeData(adspImg, sizeof(*adspImg));
	IOFreeData(dtbImg, sizeof(*dtbImg));
	IOFreeData(vol, sizeof(*vol));

	if (!gotState || (rt->slaveBits & WUJI_ADSP_SMP2P_FATAL)) {
		readCrashReason(rt);
		setFail(rt, WUJI_ADSP_STATE_READY, gotState ? -EIO : -ETIMEDOUT);
		if (!rt->handedOver) {
			(void)voteProxyRails(rt, 0U, 0U, false);
		}
		/* Intentionally skip PAS_SHUTDOWN during bring-up so SMEM crash item stays intact */
		return false;
	}

	setStage(rt, WUJI_ADSP_STATE_READY);
	wuji_boot_log("wuji: adsp: smp2p-up ready=%ums slave=0x%x (PAS 36+1)\r\n",
	              rt->diag.ready_ms, rt->slaveBits);
	return true;
}

bool
startGlink(AdspRuntime *rt)
{
	int rc = allocSmemItem(rt, WUJI_ADSP_ITEM_GLINK_DSC, 32U);
	if (rc == 0) rc = allocSmemItem(rt, WUJI_ADSP_ITEM_GLINK_TX, WUJI_ADSP_GLINK_FIFO_SZ);
	uint32_t txSize = 0U;
	volatile uint8_t *desc = findSmemItem(rt, WUJI_ADSP_ITEM_GLINK_DSC, nullptr);
	volatile uint8_t *txf  = findSmemItem(rt, WUJI_ADSP_ITEM_GLINK_TX, &txSize);
	if (rc != 0 || !desc || !txf || txSize == 0U) {
		setFail(rt, WUJI_ADSP_STATE_GLINK, (rc != 0) ? rc : -ENOENT);
		return false;
	}
	rt->diag.smem_items |= (1U << 2) | (1U << 3);

	volatile uint32_t *d = reinterpret_cast<volatile uint32_t *>(desc);
	const QcomGlinkFifo tx = { &d[1], &d[0], txf, txSize };
	const QcomGlinkFifo rx = { &d[3], &d[2], nullptr, 0U };
	qcom_glink_init(&rt->glink, tx, rx, kickGlink, rt);
	rt->glinkStarted = true;
	applyClients(rt);
	serviceGlink(rt);
	return true;
}

void
adspThread(void *arg, wait_result_t)
{
	AdspRuntime *rt = static_cast<AdspRuntime *>(arg);
	thread_set_thread_name(current_thread(), "wuji-adsp");

	if (!mapWindow(rt->smemW, WUJI_PA_SMEM, WUJI_SZ_SMEM, kIOMapWriteCombineCache) ||
	    !mapWindow(rt->mutexW, WUJI_PA_TCSR_MUTEX3, 0x1000ULL) ||
	    !mapWindow(rt->ipccW, WUJI_PA_IPCC, 0x1000ULL) ||
	    !mapWindow(rt->aossW, WUJI_PA_AOSS_QMP, 0x1000ULL) ||
	    !mapWindow(rt->rscW, WUJI_PA_RSC_DRV2, 0x10000ULL)) {
		setFail(rt, WUJI_ADSP_STATE_MAPPED, -ENOMEM);
		if (baldur_adsp_set_boot_state) baldur_adsp_set_boot_state(2U);
		return;
	}

	initScmClient(rt);
	rt->smem.base = rt->smemW.va;
	rt->smem.size = (uint32_t)WUJI_SZ_SMEM;
	rt->rscLayout = qcom_rsc_layout(rd32(rt->rscW, 0x00U));
	setStage(rt, WUJI_ADSP_STATE_MAPPED);

	surveyHardware(rt);
	setStage(rt, WUJI_ADSP_STATE_SURVEYED);

	if (rt->policy.read_only || !rt->policy.boot_pas) {
		if (baldur_adsp_set_boot_state) baldur_adsp_set_boot_state(2U);
		wuji_boot_log("wuji: adsp: read-only survey done (items=0x%x slave=%d qmp=0x%x rsc=0x%x)\r\n",
		              rt->diag.smem_items, rt->diag.slave_bits, rt->diag.qmp_status, rt->diag.rsc_drv_id);
		return;
	}

	const bool pasOk = coldBootAdsp(rt);
	/* Release Wi-Fi/WCN serialization gate as soon as ADSP PAS + SMP2P finishes (or fails). */
	if (baldur_adsp_set_boot_state) baldur_adsp_set_boot_state(2U);
	if (!pasOk || !startGlink(rt)) {
		wuji_boot_log("wuji: adsp: boot failed stage=%d err=%d scm=(st=%d,x0=%lld,x1=0x%llx,c=%u,wq=%u) %s\r\n",
		              rt->diag.stage, rt->diag.last_err,
		              (int)rt->diag.last_scm_status,
		              (long long)rt->diag.last_scm_x0,
		              (unsigned long long)rt->diag.last_scm_x1,
		              (unsigned)rt->diag.scm_calls, (unsigned)rt->diag.scm_waitq,
		              rt->diag.note);
		return;
	}

	/* Event-driven GLINK/SMP2P service loop */
	for (;;) {
		bool pending = false;
		const uint32_t count = __atomic_load_n(&rt->clientCount, __ATOMIC_ACQUIRE);
		for (uint32_t i = 0U; i < count; ++i) {
			if (rt->clients[i] && rt->clients[i]->count > 0U) {
				pending = true;
				break;
			}
		}
		const uint32_t timeoutMs = (!rt->glink.version_agreed || pending) ? 100U : 3600U * 1000U;
		uint32_t ev = waitEvents(rt, timeoutMs);
		if (pending || !rt->glink.version_agreed) ev |= kEvSend;
		serviceEvents(rt, ev);
	}
}

} /* namespace */

extern "C" void
wuji_adsp_start(void)
{
	uint32_t adspArg = 0U;
	if (!PE_parse_boot_argn("wuji-adsp", &adspArg, sizeof(adspArg))) {
		(void)PE_parse_boot_argn("adsp", &adspArg, sizeof(adspArg));
	}
	if (adspArg == 0U) {
		return; /* Strictly inert when adsp=0 or unset */
	}
	uint32_t roArg = 0U;
	bool hasRo = PE_parse_boot_argn("wuji-adsp-ro", &roArg, sizeof(roArg)) != 0;
	uint32_t snsArg = 0U;
	bool hasSns = PE_parse_boot_argn("wuji-sns", &snsArg, sizeof(snsArg)) != 0;

	if (__atomic_exchange_n(&gStartOnce, 1U, __ATOMIC_ACQ_REL) != 0U) {
		return;
	}

	AdspRuntime *rt = ensureRuntime();
	if (!rt) return;

	rt->policy = wuji_adsp_resolve_policy(adspArg, hasRo, roArg, hasSns, snsArg);
	if (!rt->policy.enabled) return;

	if (rt->policy.boot_pas && !rt->policy.read_only && baldur_adsp_set_boot_state) {
		baldur_adsp_set_boot_state(1U);
	}
	thread_t th = nullptr;
	if (kernel_thread_start(adspThread, rt, &th) != KERN_SUCCESS) {
		if (baldur_adsp_set_boot_state) baldur_adsp_set_boot_state(2U);
		setFail(rt, WUJI_ADSP_STATE_MAPPED, -EAGAIN);
		return;
	}
	thread_deallocate(th);
}

extern "C" int32_t
wuji_adsp_state(void)
{
	AdspRuntime *rt = (__atomic_load_n(&gInitState, __ATOMIC_ACQUIRE) == 2U) ? gRt : nullptr;
	return rt ? __atomic_load_n(&rt->diag.stage, __ATOMIC_ACQUIRE) : (int32_t)WUJI_ADSP_STATE_OFF;
}

extern "C" bool
wuji_adsp_is_ready(void)
{
	return wuji_adsp_state() >= (int32_t)WUJI_ADSP_STATE_GLINK;
}

extern "C" int
baldur_adsp_lp0_status(char *buf, size_t len)
{
	const int off = __atomic_load_n(&gLp0Off, __ATOMIC_ACQUIRE);
	const int on = __atomic_load_n(&gLp0On, __ATOMIC_ACQUIRE);
	const uint32_t addr = __atomic_load_n(&gLp0Addr, __ATOMIC_RELAXED);
	return snprintf(buf, len, " lp0=%08x/%d/%d", addr, on, off);
}

/* Normal IOPM context, never the IRQ-masked wait loop. The GLINK
 * acquire observes the initialized outbound item and permanent runtime.
 * Only the serialized PM callbacks modify this named outbound word. */
extern "C" int
baldur_adsp_sleep_notify(bool awake, uint32_t *observed)
{
	if (!wuji_adsp_is_ready()) return -ENODEV;
	AdspRuntime *rt = gRt;
	if (!rt->policy.boot_pas || rt->policy.read_only) return -ENODEV;
	const int changed = wuji_adsp_sleepstate(&rt->p2p, rt->sleepEntry, awake);
	if (changed < 0) return -ENOENT;
	*observed = qcom_smp2p_out_value(&rt->p2p, rt->sleepEntry);
	if (!changed) return 0;
	const int rc = baldur_ipcc_send(QCOM_IPCC_CLIENT_LPASS, QCOM_IPCC_SIGNAL_SMP2P);
	return rc ? rc : 1;
}

extern "C" int
wuji_adsp_wait_ready(uint32_t timeout_ms)
{
	AdspRuntime *rt = (__atomic_load_n(&gInitState, __ATOMIC_ACQUIRE) == 2U) ? gRt : nullptr;
	if (!rt) return -ENODEV;

	uint64_t deadline = 0ULL;
	clock_interval_to_deadline(timeout_ms, kMillisecondScale, &deadline);
	for (;;) {
		const int32_t st = __atomic_load_n(&rt->diag.stage, __ATOMIC_ACQUIRE);
		if (st >= (int32_t)WUJI_ADSP_STATE_GLINK) return 0;
		if (st < 0) return (rt->diag.last_err < 0) ? rt->diag.last_err : -EIO;
		const uint64_t now = mach_absolute_time();
		if (now >= deadline) return -ETIMEDOUT;
		uint64_t leftNs = 0ULL;
		absolutetime_to_nanoseconds(deadline - now, &leftNs);
		uint32_t waitMs = (uint32_t)(leftNs / 1000000ULL) + 1U;
		if (waitMs > 200U) waitMs = 200U;
		assert_wait_timeout((event_t)&rt->readySignal, THREAD_UNINT, waitMs, kMillisecondScale);
		if (__atomic_load_n(&rt->diag.stage, __ATOMIC_ACQUIRE) >= (int32_t)WUJI_ADSP_STATE_GLINK ||
		    __atomic_load_n(&rt->diag.stage, __ATOMIC_ACQUIRE) < 0) {
			clear_wait(current_thread(), THREAD_AWAKENED);
		} else {
			thread_block(THREAD_CONTINUE_NULL);
		}
	}
}

extern "C" WujiAdspChannel *
wuji_adsp_channel(const char *name, uint32_t intent_size, uint32_t intent_count,
                  int initiator, const WujiAdspClient *client, void *ctx)
{
	if (!name || !name[0] || !client || intent_size == 0U ||
	    intent_count == 0U || intent_count > QCOM_GLINK_MAX_LOCAL_INTENTS) {
		return nullptr;
	}
	AdspRuntime *rt = ensureRuntime();
	if (!rt || !gLock) return nullptr;

	const size_t storageBytes = (size_t)intent_size * (size_t)intent_count;
	WujiAdspChannel *c = static_cast<WujiAdspChannel *>(IOMallocData(sizeof(WujiAdspChannel)));
	uint8_t *storage   = static_cast<uint8_t *>(IOMallocData(storageBytes));
	QueuedMsg *queue   = static_cast<QueuedMsg *>(IOMallocData(sizeof(QueuedMsg) * kQueueSlots));
	if (!c || !storage || !queue) {
		if (queue)   IOFreeData(queue, sizeof(QueuedMsg) * kQueueSlots);
		if (storage) IOFreeData(storage, storageBytes);
		if (c)       IOFreeData(c, sizeof(WujiAdspChannel));
		return nullptr;
	}
	bzero(c, sizeof(*c));
	strlcpy(c->name, name, sizeof(c->name));
	c->intent_size  = intent_size;
	c->intent_count = intent_count;
	c->initiator    = initiator ? 1 : 0;
	c->client       = *client;
	c->context      = ctx;
	c->storage      = storage;
	c->queue        = queue;

	bool ok = false;
	IOLockLock(gLock);
	const uint32_t idx = rt->clientCount;
	if (idx < WUJI_ADSP_MAX_CHANNELS) {
		rt->clients[idx] = c;
		__atomic_store_n(&rt->clientCount, idx + 1U, __ATOMIC_RELEASE);
		ok = true;
	}
	IOLockUnlock(gLock);

	if (!ok) {
		IOFreeData(queue, sizeof(QueuedMsg) * kQueueSlots);
		IOFreeData(storage, storageBytes);
		IOFreeData(c, sizeof(WujiAdspChannel));
		return nullptr;
	}

	wakeThread(rt, kEvSend);
	return c;
}

extern "C" int
wuji_adsp_send(WujiAdspChannel *channel, const void *data, uint32_t length)
{
	if (!channel || !data || length == 0U) return -2;
	if (length > WUJI_ADSP_MAX_MESSAGE) return -1;
	AdspRuntime *rt = (__atomic_load_n(&gInitState, __ATOMIC_ACQUIRE) == 2U) ? gRt : nullptr;
	if (!rt || !gLock) return -2;

	IOLockLock(gLock);
	if (channel->count >= kQueueSlots) {
		IOLockUnlock(gLock);
		return -1;
	}
	QueuedMsg &slot = channel->queue[(channel->head + channel->count) % kQueueSlots];
	memcpy(slot.data, data, length);
	slot.length = length;
	channel->count++;
	IOLockUnlock(gLock);

	wakeThread(rt, kEvSend);
	return 0;
}

extern "C" bool
wuji_adsp_channel_is_up(const WujiAdspChannel *channel)
{
	return channel && (__atomic_load_n(&channel->up, __ATOMIC_ACQUIRE) != 0U);
}

extern "C" void
wuji_adsp_get_diag(struct wuji_adsp_diag *out)
{
	if (!out) return;
	bzero(out, sizeof(*out));
	AdspRuntime *rt = (__atomic_load_n(&gInitState, __ATOMIC_ACQUIRE) == 2U) ? gRt : nullptr;
	if (!rt) {
		out->slave_bits = -1;
		return;
	}
	*out = rt->diag;
}

extern "C" size_t
wuji_adsp_format_status(char *buf, size_t cap)
{
	if (!buf || cap == 0U) return 0U;
	struct wuji_adsp_diag d;
	wuji_adsp_get_diag(&d);
	int n = snprintf(
		buf, cap,
		"ADSP: stage=%d err=%d ipcc=%u slave=0x%x smem=0x%x qmp=0x%x rsc=0x%x "
		"fw=%uKiB ready=%ums glink=(rx=%u,tx=%u,fl=0x%x,unk=%u) scm=(st=%d,x0=%lld,x1=0x%llx,c=%u,wq=%u) votes=0x%x%s%s",
		(int)d.stage, (int)d.last_err, (unsigned)d.ipcc_irqs, (unsigned)d.slave_bits,
		(unsigned)d.smem_items, (unsigned)d.qmp_status, (unsigned)d.rsc_drv_id,
		(unsigned)d.adsp_kib, (unsigned)d.ready_ms,
		(unsigned)d.glink_rx, (unsigned)d.glink_tx, (unsigned)d.glink_flags, (unsigned)d.unknown_opens,
		(int)d.last_scm_status, (long long)d.last_scm_x0, (unsigned long long)d.last_scm_x1,
		(unsigned)d.scm_calls, (unsigned)d.scm_waitq,
		(unsigned)d.rpmh_votes,
		d.note[0] ? " " : "", d.note);
	return (n > 0) ? ((size_t)n < cap ? (size_t)n : cap - 1U) : 0U;
}
