// SPDX-License-Identifier: BSD-2-Clause-Patent
// Lenovo Legion Tab Y700 Gen 5 (TB323FU / baldur, SM8850P / Kaanapali)
// Qualcomm Iris VPU 4.0 Phase-0 Bring-Up Kernel Driver (Opt-In).
//
// Inert by default (baldur-video=0): zero MMIO, zero SMMU writes, zero RPMh
// votes, zero PAS SMC calls until enabled via boot-arg baldur-video=1|3 OR
// triggered explicitly at runtime via root-only sysctl hw.baldur_video_probe=1|3.
//
// Phase-0 sequence:
//   1. Wait for GPU (baldur_a840_ready) and ADSP settle (baldur_adsp_boot_state != 1).
//   2. Load vpu40_2v.mbn (NGPUADD2 cache -> read-only LUN0 super/vendor_a fallback).
//   3. Parse ELF/MDT via qcom_mdt_parse & validate [0x9A600000, 0x9AE00000) (!pmap_valid_page).
//   4. Allocate 0x302000 UC buffer + 4-page Apps-SMMU Stage-1 table (L1/L2/2xL3 @ 0x25800000).
//      Map 4 SIDs {0x1940, 0x1943, 0x1944, 0x1A20} onto an unused bank (ASID=bank, WBWA+InnerSH).
//   5. Vote mmcx.lvl >= NOM + mxc.lvl + MM1 BCM via baldur_rpmh_vote_video_rails(true).
//   6. Configure GCC + VIDEO_CC (Taycan-EKO-T PLL0..3, 5 GDSCs, inverted MVS0_FREERUN_MEM).
//   7. PAS_IS_SUPPORTED(9) -> VM16K-safe WC metadata PAS_INIT_IMAGE(9) -> PAS_MEM_SETUP(9)
//      -> load segments -> PAS_AUTH_AND_RESET(9) -> 2x MP_VIDEO_VAR SMC calls.
//   8. Attach GIC INTID 206 -> boot VPU 4.0 (0xB0078=1, CTRL_INIT=1) -> hwmode sync reset
//      -> HFI_CMD_INIT + HFI_PROP_IMAGE_VERSION -> verify init_done & GFSR/CB_FSR==0.
//   9. On mode=3 (or error after PAS_INIT): clean PAS_SHUTDOWN(9) + LPI power-off + bulk ARES.
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IORegistryEntry.h>
#include <IOKit/IOService.h>
#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <libkern/c++/OSDictionary.h>
#include <mach/vm_types.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <vm/memory_types.h>

#include "BaldurHardware.h"
#include "BaldurPlatformIpc.h"
#include "BaldurDpuProto.h"
#include "BaldurAddonFw.h"
#include "BaldurPasScm.h"
#include "BaldurQcomMdt.h"
#include "BaldurVideo.h"
#include "BaldurIrisClock.h"
#include "BaldurIrisVpu4x.h"
#include "BaldurIrisHfiGen2.h"
#include "BaldurIrisMmu.h"
#include "BaldurIrisBufVpu4x.h"
#include "BaldurIrisDevice.h"
#include "BaldurIrisSession.h"
#include "BaldurIrisTestBitstreams.h"

extern "C" {
int vt_paravirt_attach(void);
int vt_paravirt_publish(void);
uint32_t vt_host_active_sessions(void) __attribute__((weak_import));
extern volatile uint32_t vt_paravirt_stage;
extern volatile uint32_t vt_host_sessions;
extern volatile uint32_t vt_host_live_sessions;
extern volatile uint32_t vt_host_dcop_miss;
extern char vt_host_last_dcop[48];
extern volatile uint32_t vt_host_dcap;
extern volatile uint32_t vt_host_dcap_hevc;
extern volatile uint32_t vt_host_dcap_vp9;
extern volatile uint32_t vt_host_dcap_av1;
extern volatile uint32_t vt_host_dcap_ok;
extern volatile uint32_t vt_host_dcap_fail;
extern volatile uint32_t vt_host_unknown;
extern volatile uint32_t vt_host_last_unknown;
extern volatile uint32_t vt_host_frames_in;
extern volatile uint32_t vt_host_frames_out;
extern volatile uint32_t vt_host_frames_dropped, vt_setup_last_us, vt_setup_av1_rearm;
extern volatile uint32_t vt_host_errors;
extern volatile uint32_t vt_host_error_stage;
extern volatile uint32_t vt_av1_finish, vt_av1_drain, vt_av1_continue;
extern volatile uint32_t vt_av1_armed, vt_av1_late, vt_av1_progress;
extern volatile int32_t  vt_host_error_value;
extern volatile uint32_t iris_media_stats[14];
}

extern "C" {
boolean_t pmap_valid_page(ppnum_t);
void pmap_set_cache_attributes(ppnum_t pn, unsigned int cacheattr);
IOReturn armcpu_spi_attach(uint32_t intid, bool edge, void (*handler)(void *),
                           void *context, uint32_t *readback, uint64_t *router)
    __attribute__((weak_import));
IOReturn armcpu_spi_mask(uint32_t intid, bool masked) __attribute__((weak_import));
int baldur_a840_ready(void) __attribute__((weak_import));
}

namespace {

struct MapWin {
	IOMemoryMap *map = nullptr;
	uintptr_t    va  = 0;
};

bool mapMmio(MapWin &w, uint64_t pa, uint64_t sz, IOOptionBits cache = kIOMapInhibitCache)
{
	if (w.va) return true;
	IODeviceMemory *m = IODeviceMemory::withRange((IOPhysicalAddress)pa, (IOByteCount)sz);
	w.map = m ? m->map(kIOMapAnywhere | cache) : nullptr;
	if (m) m->release();
	w.va = w.map ? static_cast<uintptr_t>(w.map->getVirtualAddress()) : 0;
	return w.va != 0;
}

void unmapMmio(MapWin &w)
{
	if (w.map) {
		w.map->release();
		w.map = nullptr;
	}
	w.va = 0;
}

inline uint32_t rd32(uintptr_t b, uint32_t o)
{
	uint32_t v;
	__asm__ volatile("ldr %w0, [%1]" : "=&r"(v) : "r"(b + o) : "memory");
	__asm__ volatile("dsb ld" ::: "memory");
	return v;
}

inline void wr32(uintptr_t b, uint32_t o, uint32_t v)
{
	__asm__ volatile("str %w0, [%1]" :: "r"(v), "r"(b + o) : "memory");
	__asm__ volatile("dsb sy" ::: "memory");
}

void cleanToPoc(const void *va, size_t bytes, bool invalidate)
{
	uint64_t ctr = 0ULL;
	__asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
	uintptr_t line = static_cast<uintptr_t>(4U) << ((ctr >> 16) & 15U);
	if (line == 0U || line > 4096U) line = 64U;
	uintptr_t p = reinterpret_cast<uintptr_t>(va) & ~(line - 1U);
	const uintptr_t end = reinterpret_cast<uintptr_t>(va) + bytes;
	for (; p < end; p += line) {
		if (invalidate) __asm__ volatile("dc civac, %0" :: "r"(p) : "memory");
		else __asm__ volatile("dc cvac, %0" :: "r"(p) : "memory");
	}
	__asm__ volatile("dsb sy" ::: "memory");
}

/* Iris VPU 4.0 dma-coherent Stage-1 leaf: Normal WBWA (AttrIndx=1, 0xFF) + Inner-SH (3). */
inline uint64_t irisSmmuLeafCoherent(uint64_t pa)
{
	return (pa & 0xFFFFFFFFF000ULL) | 3ULL | (1ULL << 2) | (1ULL << 6) |
	       (3ULL << 8) | (1ULL << 10) | (1ULL << 11) | (3ULL << 53);
}

struct MemReadCtx {
	const uint8_t *data;
	size_t         len;
};

int memMdtRead(void *ctx, uint64_t off, void *to, size_t length)
{
	const auto *m = static_cast<const MemReadCtx *>(ctx);
	if (!m || !m->data || off > m->len || length > m->len - off) return -1;
	memcpy(to, m->data + off, length);
	return 0;
}

struct VideoProbeState {
	IOLock   *scmLock   = nullptr;
	IOLock   *mediaLock = nullptr;
	volatile int32_t mediaBusy = 0;
	BaldurPasScm scm  = {};
	MapWin    gcc     = {};
	MapWin    vcc     = {};
	MapWin    iris    = {};
	MapWin    smmu    = {};

	/* SMMU state */
	IOBufferMemoryDescriptor *ptBuf = nullptr;
	IOBufferMemoryDescriptor *ucBuf = nullptr;
	uint64_t  ptPa     = 0ULL;
	uintptr_t ptVa     = 0;
	uintptr_t cbVa     = 0;
	uint32_t  bank     = ~0U;
	uint32_t  smrIdx[4]  = { ~0U, ~0U, ~0U, ~0U };
	uint32_t  oldSmr[4]  = {};
	uint32_t  oldS2cr[4] = {};
	bool      smrSaved[4] = {};
	bool      smmuArmed = false;
	struct baldur_iris_mmu mmu = {};
	bool      mmuInited = false;
	uint32_t  nextSessionId = 1U;
	uint32_t  decRuns = 0U;
	uint64_t  decLastUs = 0ULL;
	struct baldur_iris_decode_result decLast = {};

	/* Firmware & HFI runtime */
	struct baldur_iris_hfi_state hfi = {};
	volatile uint32_t irqCount = 0U;
	volatile uint32_t irqWdog  = 0U;
	volatile uint32_t irqSeq   = 0U;
	bool      irqAttached      = false;
	bool      railsVoted       = false;
	bool      ctrlOn           = false;
	bool      hwOn             = false;
	bool      pasInited        = false;
	uint32_t  efuse            = 0U;
	uint32_t  ctrlStatus       = 0U;
	uint32_t  gfsr             = 0U;
	uint32_t  cbFsr            = 0U;
	uint64_t  cbFar            = 0ULL;
	uint32_t  pwrStat          = 0U;
	uint32_t  idleStat         = 0U;
	uint32_t  mvs0Gdsc         = 0U;
	uint32_t  ctrlNow          = 0U;
	uint32_t  step             = 0U;
	int       err              = 0;
	int64_t   scmX0            = 0;
	uint64_t  scmX1            = 0ULL;
	char      fwSource[32]     = "none";
	uint32_t  fwBytes          = 0U;
	char      statusLine[768]  = "idle(opt-in: sysctl -w hw.baldur_video_probe=1|2|3)";
	uint32_t  dbgLogLines      = 0U;
	uint32_t  lastCmdWrW       = 0U;
};

volatile uint32_t gProbeState = 0U; /* 0=idle, 1=running, 2=done */
volatile uint32_t gProbeMode  = 0U;
VideoProbeState  *gVid        = nullptr;
char              gStatusSnap[768] = "idle(opt-in: sysctl -w hw.baldur_video_probe=1|2|3)";

void onIrisDbgMsg(void *ctx, uint32_t level, const char *msg)
{
	auto *v = static_cast<VideoProbeState *>(ctx);
	if (!v || !msg || !msg[0]) return;
	/* Only log firmware error/fatal messages to dmesg to keep boot log clean. */
	if ((level & 0x09U) != 0U && v->dbgLogLines < 16U) {
		v->dbgLogLines++;
		baldur_boot_log("baldur-video-dbg[0x%x]: %s\r\n", level, msg);
	}
}

void publishStatus(VideoProbeState *v, const char *note)
{
	if (!v) return;
	const char *dbgOut = v->hfi.dbg_err_msg[0] ? v->hfi.dbg_err_msg
	                     : (v->hfi.dbg_msg[0] ? v->hfi.dbg_msg
	                        : (v->hfi.sfr_msg[0] ? v->hfi.sfr_msg : "-"));
	snprintf(v->statusLine, sizeof(v->statusLine),
	         "state=%u step=%u err=%d src=%s(%uB) cb=%u efuse=0x%x ctrl=0x%x/0x%x pwr=0x%x idle=0x%x g0=0x%x init=%u fail=%u syserr=%u(0x%x) irq=%u(wd=%u) msgs=%u dbg=%u gfsr=0x%x cbfsr=0x%x dec=%s(r=%u,st=%u,us=%llu,%ux%u,y=0x%08x,uv=0x%08x,bars=%u/%u/%u/%u,crc=%u,psc=%u,raw=%u,bs=%u,dr=%u,rx=%u:%x/%x/%x/%x/%x/%x,serr=0x%x) fw='%s' dbgmsg='%s' note=%s",
	         (unsigned)__atomic_load_n(&gProbeState, __ATOMIC_ACQUIRE),
	         v->step, v->err, v->fwSource, v->fwBytes,
	         v->bank == ~0U ? 999U : v->bank,
	         v->efuse, v->ctrlStatus, v->ctrlNow, v->pwrStat, v->idleStat, v->mvs0Gdsc,
	         (unsigned)v->hfi.init_done, (unsigned)v->hfi.init_failed,
	         (unsigned)v->hfi.sys_error, v->hfi.last_error,
	         (unsigned)__atomic_load_n(&v->irqCount, __ATOMIC_RELAXED),
	         (unsigned)__atomic_load_n(&v->irqWdog, __ATOMIC_RELAXED),
	         v->hfi.msg_packets, v->hfi.dbg_packets, v->gfsr, v->cbFsr,
	         v->decRuns == 0U ? "none" : (v->decLast.ok ? "ok" : "fail"),
	         v->decRuns, v->decLast.fail_stage, (unsigned long long)v->decLastUs,
	         v->decLast.width, v->decLast.height,
	         v->decLast.y_crc32, v->decLast.uv_crc32,
	         (unsigned)v->decLast.y_samples[0], (unsigned)v->decLast.y_samples[1],
	         (unsigned)v->decLast.y_samples[2], (unsigned)v->decLast.y_samples[3],
	         (unsigned)v->decLast.crc_match,
	         v->decLast.psc_events, v->decLast.raw_done_events,
	         v->decLast.bs_returned, v->decLast.drain_done, v->decLast.rx_count,
	         v->decLast.rx_types[0], v->decLast.rx_types[1],
	         v->decLast.rx_types[2], v->decLast.rx_types[3],
	         v->decLast.rx_types[4], v->decLast.rx_types[5],
	         v->decLast.last_sess_err,
	         v->hfi.fw_version[0] ? v->hfi.fw_version : "-",
	         dbgOut,
	         note ? note : "ok");
	strlcpy(gStatusSnap, v->statusLine, sizeof(gStatusSnap));
	baldur_boot_log("baldur-video: %s\r\n", gStatusSnap);

	OSDictionary *matching = IOService::serviceMatching("IOResources");
	IOService *res = matching ? IOService::waitForMatchingService(matching, 200000000ULL) : nullptr;
	if (matching) matching->release();
	if (res) {
		res->setProperty("BaldurVideoStatus", gStatusSnap);
		res->release();
	}
}

uint32_t clkRd(void *ctx, uint32_t region, uint32_t off)
{
	auto *v = static_cast<VideoProbeState *>(ctx);
	return rd32(region == BALDUR_IRIS_REG_GCC ? v->gcc.va : v->vcc.va, off);
}

void clkWr(void *ctx, uint32_t region, uint32_t off, uint32_t val)
{
	auto *v = static_cast<VideoProbeState *>(ctx);
	wr32(region == BALDUR_IRIS_REG_GCC ? v->gcc.va : v->vcc.va, off, val);
}

void clkDelay(void *, uint32_t us) { IODelay(us); }

uint32_t vpuRd(void *ctx, uint32_t off)
{
	return rd32(static_cast<VideoProbeState *>(ctx)->iris.va, off);
}

void vpuWr(void *ctx, uint32_t off, uint32_t val)
{
	wr32(static_cast<VideoProbeState *>(ctx)->iris.va, off, val);
}

void irisIrqHandler(void *ctx)
{
	auto *v = static_cast<VideoProbeState *>(ctx);
	if (!v || !v->iris.va) return;
	struct baldur_iris_vpu_ops ops = { v, vpuRd, vpuWr, clkDelay };
	bool wdog = false;
	(void)baldur_iris_vpu4x_clear_irq(&ops, &wdog);
	__atomic_fetch_add(&v->irqCount, 1U, __ATOMIC_RELAXED);
	if (wdog) __atomic_fetch_add(&v->irqWdog, 1U, __ATOMIC_RELAXED);
	__atomic_fetch_add(&v->irqSeq, 1U, __ATOMIC_RELEASE);
	thread_wakeup(reinterpret_cast<event_t>(const_cast<uint32_t *>(&v->irqSeq)));
}

bool smmuTlbSync(uintptr_t cbVa, uint32_t asid)
{
	/* HARD INVARIANT: NEVER write CB_TLBIALL (0x618); use CB_TLBIASID (0x610) + TLBSYNC (0x7F0). */
	wr32(cbVa, BALDUR_DPU_SMMU_CB_TLBIASID, asid & 0xFFFFU);
	wr32(cbVa, BALDUR_DPU_SMMU_CB_TLBSYNC, 0U);
	for (unsigned i = 0U; i < 1000U; ++i) {
		if ((rd32(cbVa, BALDUR_DPU_SMMU_CB_TLBSTATUS) & 1U) == 0U) return true;
		IODelay(5);
	}
	return (rd32(cbVa, BALDUR_DPU_SMMU_CB_TLBSTATUS) & 1U) == 0U;
}

bool mmuAllocPtPage(void *, uint64_t **va_out, uint64_t *pa_out, void **handle_out)
{
	const uint64_t allocBytes = PAGE_SIZE > 4096U ? (uint64_t)PAGE_SIZE : 4096ULL;
	const uint64_t kPhys36 = ((UINT64_C(1) << 36) - 1ULL) & ~(uint64_t)PAGE_MASK;
	IOBufferMemoryDescriptor *d = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
	    kernel_task,
	    static_cast<IOOptionBits>(kIODirectionInOut) |
	    static_cast<IOOptionBits>(kIOMemoryMapperNone) |
	    static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous),
	    allocBytes, kPhys36);
	if (!d || d->prepare(kIODirectionInOut) != kIOReturnSuccess) {
		if (d) d->release();
		return false;
	}
	IOByteCount seg = 0;
	const uint64_t pa = d->getPhysicalSegment(0, &seg, kIOMemoryMapperNone);
	void *va = d->getBytesNoCopy();
	if (!pa || !va || (pa & 0xFFFULL) != 0ULL || seg < 4096U) {
		d->complete(kIODirectionInOut);
		d->release();
		return false;
	}
	*va_out = static_cast<uint64_t *>(va);
	*pa_out = pa;
	*handle_out = d;
	return true;
}

void mmuFreePtPage(void *, void *handle)
{
	auto *d = static_cast<IOBufferMemoryDescriptor *>(handle);
	if (!d) return;
	d->complete(kIODirectionInOut);
	d->release();
}

void mmuCleanCache(void *, const void *va, size_t bytes)
{
	cleanToPoc(va, bytes, false);
}

bool mmuTlbSyncCb(void *ctx)
{
	auto *v = static_cast<VideoProbeState *>(ctx);
	if (!v || !v->cbVa) return false;
	if (baldur_apps_smmu_lock() != 0) return false;
	const bool ok = smmuTlbSync(v->cbVa, v->bank & 0xFFFFU);
	baldur_apps_smmu_unlock();
	return ok;
}

bool sessAllocBuf(void *ctx, uint32_t bytes, struct baldur_iris_buf_mem *out)
{
	auto *v = static_cast<VideoProbeState *>(ctx);
	if (!v || !v->mmuInited || !out || bytes == 0U) return false;
	memset(out, 0, sizeof(*out));
	if (bytes > UINT32_MAX - 4095U) return false;
	const uint32_t page4kCnt = (bytes + 4095U) / 4096U;
	const uint64_t allocBytes = ((uint64_t)page4kCnt * 4096ULL + (uint64_t)PAGE_MASK) & ~(uint64_t)PAGE_MASK;
	const uint64_t kPhys40 = ((UINT64_C(1) << 40) - 1ULL) & ~(uint64_t)PAGE_MASK;
	/* Reserve large session buffers in IOKit's pageable map, then wire
	 * before walking the physical segments. Keeping every DPB in
	 * KMEM_DATA_SHARED can leave no kernel VA for a simultaneous guest.
	 * The small control allocations and the page tables stay unchanged. */
	const IOOptionBits flags = static_cast<IOOptionBits>(kIODirectionInOut) |
	    static_cast<IOOptionBits>(kIOMemoryMapperNone);
	const bool usePageable = allocBytes >= (1ULL << 20);
	IOBufferMemoryDescriptor *d = usePageable ?
	    IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task,
	        flags | static_cast<IOOptionBits>(kIOMemoryPageable), allocBytes, PAGE_SIZE) :
	    IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task, flags, allocBytes, kPhys40);
	if (!d || d->prepare(kIODirectionInOut) != kIOReturnSuccess) {
		IOLog("baldur-iris: allocation fail bytes=%u descriptor=%u live=%u pages=%u pageable=%u\n",
		      bytes, d ? 1U : 0U, v->mmu.active_maps, v->mmu.active_pages, usePageable ? 1U : 0U);
		if (d) d->release();
		return false;
	}
	auto *frames = static_cast<uint64_t *>(IOMallocZeroData((size_t)page4kCnt * sizeof(uint64_t)));
	if (!frames) {
		IOLog("baldur-iris: page list failed pages=%u\n", page4kCnt);
		d->complete(kIODirectionInOut);
		d->release();
		return false;
	}
	uint32_t idx = 0U;
	uint64_t off = 0ULL;
	const uint64_t mapBytes = (uint64_t)page4kCnt * 4096ULL;
	while (off < mapBytes && idx < page4kCnt) {
		IOByteCount segLen = 0;
		const uint64_t pa = d->getPhysicalSegment((IOByteCount)off, &segLen, kIOMemoryMapperNone);
		if (!pa || (pa & 0xFFFULL) != 0ULL || segLen < 4096U) break;
		const uint64_t rem = mapBytes - off;
		uint64_t take = ((uint64_t)segLen < rem ? (uint64_t)segLen : rem) & ~0xFFFULL;
		if (pa >= (1ULL << 40) || take > (1ULL << 40) - pa) break;
		for (uint64_t p = 0ULL; p < take && idx < page4kCnt; p += 4096ULL, ++idx) {
			frames[idx] = pa + p;
		}
		off += take;
	}
	uint32_t iova = 0U;
	if (idx == page4kCnt) {
		iova = baldur_iris_mmu_map_pages(&v->mmu, frames, page4kCnt);
	}
	IOFreeData(frames, (size_t)page4kCnt * sizeof(uint64_t));
	if (iova == 0U || !d->getBytesNoCopy()) {
		IOLog("baldur-iris: map failed pages=%u/%u live=%u pages=%u\n",
		      idx, page4kCnt, v->mmu.active_maps, v->mmu.active_pages);
		if (iova != 0U) (void)baldur_iris_mmu_unmap(&v->mmu, iova);
		d->complete(kIODirectionInOut);
		d->release();
		return false;
	}
	out->va     = static_cast<uint8_t *>(d->getBytesNoCopy());
	out->iova   = iova;
	out->size   = page4kCnt * 4096U;
	out->handle = d;
	return true;
}

void sessFreeBuf(void *ctx, struct baldur_iris_buf_mem *buf)
{
	auto *v = static_cast<VideoProbeState *>(ctx);
	if (!buf) return;
	if (v && v->mmuInited && buf->iova != 0U) {
		(void)baldur_iris_mmu_unmap(&v->mmu, buf->iova);
	}
	if (buf->handle) {
		auto *d = static_cast<IOBufferMemoryDescriptor *>(buf->handle);
		d->complete(kIODirectionInOut);
		d->release();
	}
	memset(buf, 0, sizeof(*buf));
}

void sessSyncDev(void *, const void *va, size_t bytes)
{
	cleanToPoc(va, bytes, false);
}

void sessSyncCpu(void *, const void *va, size_t bytes)
{
	cleanToPoc(va, bytes, true);
}

void syncHfiRingRange(uint8_t *ucVa, uint32_t qid, uint32_t startW, uint32_t endW, bool invalidate)
{
	if (!ucVa || qid >= 3U) return;
	constexpr uint32_t kQSize = BALDUR_IRIS_IFACEQ_QUEUE_SIZE;
	constexpr uint32_t kQWords = kQSize / 4U;
	if (startW >= kQWords || endW >= kQWords) {
		cleanToPoc(ucVa + BALDUR_IRIS_QTBL_BYTES + qid * kQSize, kQSize, invalidate);
		return;
	}
	if (startW == endW) return;
	uint8_t *qBase = ucVa + BALDUR_IRIS_QTBL_BYTES + qid * kQSize;
	const uint32_t rd = startW * 4U;
	const uint32_t wr = endW * 4U;
	if (wr > rd) {
		cleanToPoc(qBase + rd, wr - rd, invalidate);
	} else {
		cleanToPoc(qBase + rd, kQSize - rd, invalidate);
		if (wr > 0U) cleanToPoc(qBase, wr, invalidate);
	}
}

void syncHfiQueue(uint8_t *ucVa, uint32_t qid, bool invalidate)
{
	if (!ucVa || qid >= 3U) return;
	const uint32_t hdrOff = 288U + qid * 56U;
	uint32_t rdW = 0U, wrW = 0U;
	memcpy(&rdW, ucVa + hdrOff + 48U, sizeof(rdW));
	memcpy(&wrW, ucVa + hdrOff + 52U, sizeof(wrW));
	syncHfiRingRange(ucVa, qid, rdW, wrW, invalidate);
}

void sessRaiseIrq(void *ctx)
{
	auto *v = static_cast<VideoProbeState *>(ctx);
	if (!v || !v->iris.va) return;
	if (v->ucBuf && v->ucBuf->getBytesNoCopy()) {
		auto *ucVa = static_cast<uint8_t *>(v->ucBuf->getBytesNoCopy());
		uint32_t wrW = 0U;
		memcpy(&wrW, ucVa + 288U + 52U, sizeof(wrW));
		syncHfiRingRange(ucVa, 0U, v->lastCmdWrW, wrW, false);
		v->lastCmdWrW = wrW;
		cleanToPoc(ucVa, 4096U, false);
	}
	struct baldur_iris_vpu_ops vops = { v, vpuRd, vpuWr, clkDelay };
	baldur_iris_vpu4x_raise_irq(&vops);
}

bool sessWaitMsg(void *ctx, uint32_t timeout_ms)
{
	auto *v = static_cast<VideoProbeState *>(ctx);
	if (!v) return false;
	auto *ucVa = v->ucBuf ? static_cast<uint8_t *>(v->ucBuf->getBytesNoCopy()) : nullptr;
	const uint32_t seq = __atomic_load_n(&v->irqSeq, __ATOMIC_ACQUIRE);
	if (!v->irqAttached && v->iris.va) {
		struct baldur_iris_vpu_ops vops = { v, vpuRd, vpuWr, clkDelay };
		bool wd = false;
		(void)baldur_iris_vpu4x_clear_irq(&vops, &wd);
		if (wd) __atomic_fetch_add(&v->irqWdog, 1U, __ATOMIC_RELAXED);
	}
	if (v->irqAttached && __atomic_load_n(&v->irqSeq, __ATOMIC_ACQUIRE) == seq) {
		uint64_t dl = 0ULL;
		clock_interval_to_deadline(timeout_ms ? timeout_ms : 2U, NSEC_PER_MSEC, &dl);
		if (assert_wait_deadline(reinterpret_cast<event_t>(const_cast<uint32_t *>(&v->irqSeq)),
		                         THREAD_UNINT, dl) == THREAD_WAITING) {
			if (__atomic_load_n(&v->irqSeq, __ATOMIC_ACQUIRE) != seq) {
				clear_wait(current_thread(), THREAD_AWAKENED);
			} else {
				thread_block(THREAD_CONTINUE_NULL);
			}
		}
	} else if (!v->irqAttached) {
		IOSleep(timeout_ms ? timeout_ms : 2U);
	}
	if (ucVa) {
		cleanToPoc(ucVa, 4096U, true);
		syncHfiQueue(ucVa, 1U, true);
		syncHfiQueue(ucVa, 2U, true);
	}
	return true;
}

void runEmbeddedDecodeSelfTest(VideoProbeState *v)
{
	if (!v || !v->hfi.init_done || v->hfi.sys_error || !v->mmuInited) return;
	struct baldur_iris_session_ops sops = {
		v, sessAllocBuf, sessFreeBuf, sessSyncDev, sessSyncCpu, sessRaiseIrq, sessWaitMsg
	};
	const uint32_t sid = v->nextSessionId++;
	if (v->nextSessionId == 0U) v->nextSessionId = 1U;
	uint64_t t0 = 0ULL, t1 = 0ULL;
	clock_get_uptime(&t0);
	struct baldur_iris_decode_result res = {};
	v->dbgLogLines = 0U;
	v->hfi.dbg_err_msg[0] = '\0';
	baldur_iris_hfi_set_dbg_cb(&v->hfi, onIrisDbgMsg, v);
	const bool ok = baldur_iris_session_decode_frame(
	    &v->hfi, &sops, sid, BALDUR_IRIS_CODEC_H264,
	    BALDUR_IRIS_TEST_H264_WIDTH, BALDUR_IRIS_TEST_H264_HEIGHT,
	    baldur_iris_test_h264_128x128, (uint32_t)sizeof(baldur_iris_test_h264_128x128),
	    BALDUR_IRIS_TEST_H264_GOLDEN_Y_CRC32, BALDUR_IRIS_TEST_H264_GOLDEN_UV_CRC32,
	    &res);
	clock_get_uptime(&t1);
	uint64_t ns = 0ULL;
	absolutetime_to_nanoseconds(t1 - t0, &ns);
	v->decRuns++;
	v->decLastUs = ns / 1000ULL;
	v->decLast = res;
	if (v->ucBuf && v->ucBuf->getBytesNoCopy()) {
		auto *ucVa = static_cast<uint8_t *>(v->ucBuf->getBytesNoCopy());
		cleanToPoc(ucVa, 4096U, true);
		syncHfiQueue(ucVa, 2U, true);
		(void)baldur_iris_hfi_drain_dbgq(&v->hfi);
		cleanToPoc(ucVa, 4096U, false);
		if (!ok) {
			cleanToPoc(ucVa + BALDUR_IRIS_SFR_OFF, BALDUR_IRIS_UC_MAP_BYTES - BALDUR_IRIS_SFR_OFF, true);
			baldur_iris_hfi_read_sfr(&v->hfi);
		}
	}
	baldur_iris_hfi_set_dbg_cb(&v->hfi, nullptr, nullptr);
	if (v->iris.va) {
		v->pwrStat  = rd32(v->iris.va, BALDUR_VPU4X_WRAP_CORE_PWR_STAT);
		v->idleStat = rd32(v->iris.va, BALDUR_VPU4X_VCODEC_IDLE_STAT);
		v->ctrlNow  = rd32(v->iris.va, BALDUR_VPU4X_CPU_CTRL_STATUS);
	}
	if (v->vcc.va) {
		v->mvs0Gdsc = rd32(v->vcc.va, BALDUR_VCC_MVS0_GDSCR + 4U);
	}
}

void teardownIrisSmmu(VideoProbeState *v);

int setupIrisSmmu(VideoProbeState *v)
{
	if (!mapMmio(v->smmu, BALDUR_DPU_SMMU_PA, BALDUR_DPU_SMMU_SIZE)) return -ENOMEM;

	/* Allocate 0x302000 (770 x 4 KiB pages) UC + SFR RAM below 40-bit PA. */
	const uint64_t kPhys40Mask = ((UINT64_C(1) << 40) - 1ULL) & ~static_cast<uint64_t>(PAGE_MASK);
	v->ucBuf = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
	    kernel_task,
	    static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMemoryMapperNone),
	    BALDUR_IRIS_UC_MAP_BYTES, kPhys40Mask);
	if (!v->ucBuf || v->ucBuf->prepare(kIODirectionInOut) != kIOReturnSuccess) {
		if (v->ucBuf) { v->ucBuf->release(); v->ucBuf = nullptr; }
		return -ENOMEM;
	}
	/* 4 x 4 KiB physically contiguous page-table pages: L1, L2, L3_0 (512p), L3_1 (258p). */
	constexpr size_t kPtBytes = 4U * 4096U;
	v->ptBuf = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
	    kernel_task,
	    static_cast<IOOptionBits>(kIODirectionInOut) |
	    static_cast<IOOptionBits>(kIOMemoryMapperNone) |
	    static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous),
	    kPtBytes, ((UINT64_C(1) << 36) - 1ULL) & ~static_cast<uint64_t>(PAGE_MASK));
	if (!v->ptBuf || v->ptBuf->prepare(kIODirectionInOut) != kIOReturnSuccess) {
		if (v->ptBuf) { v->ptBuf->release(); v->ptBuf = nullptr; }
		return -ENOMEM;
	}
	IOByteCount ptSeg = 0;
	v->ptPa = v->ptBuf->getPhysicalSegment(0, &ptSeg, kIOMemoryMapperNone);
	v->ptVa = reinterpret_cast<uintptr_t>(v->ptBuf->getBytesNoCopy());
	if (!v->ptPa || !v->ptVa || (v->ptPa & 0xFFFULL) != 0ULL || ptSeg < kPtBytes) {
		return -ENOMEM;
	}

	bzero(reinterpret_cast<void *>(v->ptVa), kPtBytes);
	auto *l1  = reinterpret_cast<uint64_t *>(v->ptVa + 0U * 4096U);
	auto *l2  = reinterpret_cast<uint64_t *>(v->ptVa + 1U * 4096U);
	auto *l3a = reinterpret_cast<uint64_t *>(v->ptVa + 2U * 4096U);
	auto *l3b = reinterpret_cast<uint64_t *>(v->ptVa + 3U * 4096U);

	/* 36-bit Stage-1 (T0SZ=28): L1[0] -> L2, L2[0x12C] (0x25800000) -> L3_0, L2[0x12D] -> L3_1. */
	const uint32_t l1Idx  = BALDUR_IRIS_IOVA_START >> 30;
	const uint32_t l2Idx0 = (BALDUR_IRIS_IOVA_START >> 21) & 0x1FFU;
	l1[l1Idx]      = (v->ptPa + 1ULL * 4096ULL) | 3ULL;
	l2[l2Idx0]     = (v->ptPa + 2ULL * 4096ULL) | 3ULL;
	l2[l2Idx0 + 1] = (v->ptPa + 3ULL * 4096ULL) | 3ULL;

	constexpr uint32_t kUcPages = BALDUR_IRIS_UC_MAP_BYTES / 4096U; /* 770 */
	uint32_t pageIdx = 0U;
	uint64_t off = 0ULL;
	while (off < BALDUR_IRIS_UC_MAP_BYTES && pageIdx < kUcPages) {
		IOByteCount segLen = 0;
		const uint64_t pa = v->ucBuf->getPhysicalSegment((IOByteCount)off, &segLen, kIOMemoryMapperNone);
		if (!pa || (pa & 0xFFFULL) != 0ULL || segLen < 4096U) return -EFAULT;
		const uint64_t rem = BALDUR_IRIS_UC_MAP_BYTES - off;
		uint64_t take = ((uint64_t)segLen < rem ? (uint64_t)segLen : rem) & ~0xFFFULL;
		for (uint64_t p = 0ULL; p < take && pageIdx < kUcPages; p += 4096ULL, ++pageIdx) {
			const uint64_t leaf = irisSmmuLeafCoherent(pa + p);
			if (pageIdx < 512U) l3a[pageIdx] = leaf;
			else l3b[pageIdx - 512U] = leaf;
		}
		off += take;
	}
	if (pageIdx != kUcPages) return -EFAULT;

	auto *ucVa = static_cast<uint8_t *>(v->ucBuf->getBytesNoCopy());
	if (!ucVa) return -ENOMEM;
	if (!baldur_iris_hfi_init_region(&v->hfi, ucVa, BALDUR_IRIS_UC_MAP_BYTES, BALDUR_IRIS_IOVA_START)) {
		return -EINVAL;
	}
	v->lastCmdWrW = 0U;
	cleanToPoc(ucVa, BALDUR_IRIS_UC_MAP_BYTES, false);
	cleanToPoc(reinterpret_cast<const void *>(v->ptVa), kPtBytes, false);

	if (baldur_apps_smmu_lock() != 0) return -EBUSY;

	const uint32_t id0 = rd32(v->smmu.va, 0x20U);
	const uint32_t id1 = rd32(v->smmu.va, 0x24U);
	const uint32_t id2 = rd32(v->smmu.va, 0x28U);
	const uint32_t nsmr = id0 & 0xFFU;
	const uint32_t ncb  = id1 & 0xFFU;
	const uint32_t page = (id1 & (1U << 31)) ? 0x10000U : 0x1000U;
	const uint32_t numpage = 1U << (((id1 >> 28) & 7U) + 1U);
	if ((id1 >> 31) != 0U || nsmr == 0U || ncb < 8U || ncb > 128U ||
	    numpage > 128U || (uint64_t)(numpage + ncb) * page > BALDUR_DPU_SMMU_SIZE) {
		baldur_apps_smmu_unlock();
		return -ENODEV;
	}

	uint32_t smrs[128] = {}, s2crs[128] = {}, sctlrs[128] = {};
	const uint32_t scan = nsmr < 128U ? nsmr : 128U;
	for (uint32_t i = 0U; i < scan; ++i) {
		smrs[i]  = rd32(v->smmu.va, 0x800U + 4U * i);
		s2crs[i] = rd32(v->smmu.va, 0xC00U + 4U * i);
	}
	for (uint32_t b = 0U; b < ncb; ++b) {
		sctlrs[b] = rd32(v->smmu.va, (numpage + b) * page);
		if (baldur_apps_smmu_cb_owner(b) != BALDUR_SMMU_OWNER_FREE) {
			sctlrs[b] |= 1U;
		}
	}

	const uint32_t bank = baldur_dpu_pick_free_bank(smrs, s2crs, scan, sctlrs, ncb);
	if (bank >= ncb) {
		baldur_apps_smmu_unlock();
		return -ENOSPC;
	}

	static const uint16_t kSids[4] = {
		BALDUR_IRIS_SID0, BALDUR_IRIS_SID1, BALDUR_IRIS_SID2, BALDUR_IRIS_SID3
	};
	bool claimed[128] = {};
	uint32_t chosenSmr[4] = { ~0U, ~0U, ~0U, ~0U };
	for (unsigned k = 0U; k < 4U; ++k) {
		uint32_t existing = ~0U;
		for (uint32_t i = 0U; i < scan; ++i) {
			if ((smrs[i] >> 31) == 0U) continue;
			const uint32_t mask = (smrs[i] >> 16) & 0x7FFFU;
			const uint32_t sid  = smrs[i] & 0x7FFFU;
			if ((((uint32_t)kSids[k] ^ sid) & ~mask & 0x7FFFU) == 0U) {
				if (mask != 0U || existing != ~0U) {
					/* Do not clobber a shared masked or duplicated SMR! */
					baldur_apps_smmu_unlock();
					return -EBUSY;
				}
				existing = i;
			}
		}
		if (existing != ~0U) {
			if (claimed[existing]) {
				baldur_apps_smmu_unlock();
				return -EBUSY;
			}
			chosenSmr[k] = existing;
			claimed[existing] = true;
		} else {
			uint32_t freeIdx = ~0U;
			for (uint32_t i = scan; i > 0U; --i) {
				const uint32_t idx = i - 1U;
				if (!claimed[idx] && (smrs[idx] >> 31) == 0U) {
					freeIdx = idx;
					break;
				}
			}
			if (freeIdx == ~0U) {
				baldur_apps_smmu_unlock();
				return -ENOSPC;
			}
			chosenSmr[k] = freeIdx;
			claimed[freeIdx] = true;
		}
	}

	const uintptr_t cbVa = v->smmu.va + (uintptr_t)(numpage + bank) * page;
	const uint32_t oasCode = (id2 >> 4) & 7U;
	const uint32_t tcr2Val = BALDUR_DPU_SMMU_TCR2_PA(oasCode <= 5U ? oasCode : 2U);
	const uint32_t asid = bank & 0xFFFFU;

	wr32(v->smmu.va, 0x1800U + 4U * bank, BALDUR_DPU_SMMU_CBA2R_VA64);
	wr32(v->smmu.va, 0x1000U + 4U * bank, BALDUR_DPU_SMMU_CBAR_S1_BYP);
	wr32(cbVa, 0x10U, tcr2Val);
	wr32(cbVa, 0x30U, BALDUR_DPU_SMMU_TCR_64GB);
	wr32(cbVa, 0x20U, (uint32_t)(v->ptPa & 0xFFFFFFFFULL));
	wr32(cbVa, 0x24U, (uint32_t)(v->ptPa >> 32) | (asid << 16));
	wr32(cbVa, 0x28U, 0U);
	wr32(cbVa, 0x2CU, 0U);
	wr32(cbVa, 0x38U, BALDUR_DPU_SMMU_MAIR0);
	wr32(cbVa, 0x3CU, 0U);
	if (!smmuTlbSync(cbVa, asid)) {
		wr32(cbVa, 0x20U, 0U);
		wr32(cbVa, 0x24U, 0U);
		baldur_apps_smmu_unlock();
		return -ETIMEDOUT;
	}
	wr32(cbVa, 0x58U, rd32(cbVa, 0x58U));
	/* SCTLR: M=1, CFIE=0 (polled FSR in Phase-0), CFRE=1, AFE=1, TRE=1 */
	wr32(cbVa, 0x00U, BALDUR_DPU_SMMU_SCTLR_ON);
	if ((rd32(cbVa, 0x00U) & 1U) == 0U) {
		wr32(cbVa, 0x00U, 0U);
		baldur_apps_smmu_unlock();
		return -EIO;
	}

	bool smrOk = true;
	for (unsigned k = 0U; k < 4U; ++k) {
		const uint32_t idx = chosenSmr[k];
		v->smrIdx[k]   = idx;
		v->oldSmr[k]   = smrs[idx];
		v->oldS2cr[k]  = s2crs[idx];
		v->smrSaved[k] = true;
		/* Program S2CR first, then enable SMR (exact ARM SMMU v2 safe ordering). */
		const uint32_t wantS2cr = bank & 0xFFU;
		const uint32_t wantSmr  = (1U << 31) | (uint32_t)kSids[k];
		wr32(v->smmu.va, 0xC00U + 4U * idx, wantS2cr);
		wr32(v->smmu.va, 0x800U + 4U * idx, wantSmr);
		if ((rd32(v->smmu.va, 0xC00U + 4U * idx) & 0x300FFU) != wantS2cr ||
		    rd32(v->smmu.va, 0x800U + 4U * idx) != wantSmr) {
			smrOk = false;
			break;
		}
	}
	if (!smrOk) {
		for (unsigned k = 0U; k < 4U; ++k) {
			if (!v->smrSaved[k] || v->smrIdx[k] == ~0U) continue;
			wr32(v->smmu.va, 0x800U + 4U * v->smrIdx[k], v->oldSmr[k]);
			wr32(v->smmu.va, 0xC00U + 4U * v->smrIdx[k], v->oldS2cr[k]);
			v->smrSaved[k] = false;
		}
		wr32(cbVa, 0x00U, 0U);
		(void)smmuTlbSync(cbVa, asid);
		baldur_apps_smmu_unlock();
		return -EIO;
	}
	baldur_apps_smmu_reserve_cb(bank, BALDUR_SMMU_OWNER_IRIS);
	v->bank = bank;
	v->cbVa = cbVa;
	v->smmuArmed = true;
	baldur_apps_smmu_unlock();

	struct baldur_iris_mmu_ops mops = {
		v, mmuAllocPtPage, mmuFreePtPage, mmuCleanCache, mmuTlbSyncCb
	};
	v->mmuInited = baldur_iris_mmu_init(&v->mmu, &mops, l1, l2);
	if (!v->mmuInited) {
		teardownIrisSmmu(v);
		return -ENOMEM;
	}
	return 0;
}

void teardownIrisSmmu(VideoProbeState *v)
{
	if (!v || !v->smmuArmed || !v->smmu.va) return;
	if (v->mmuInited) {
		baldur_iris_mmu_teardown(&v->mmu);
		v->mmuInited = false;
	}
	if (baldur_apps_smmu_lock() == 0) {
		for (unsigned k = 0U; k < 4U; ++k) {
			if (!v->smrSaved[k] || v->smrIdx[k] == ~0U) continue;
			wr32(v->smmu.va, 0x800U + 4U * v->smrIdx[k], v->oldSmr[k]);
			wr32(v->smmu.va, 0xC00U + 4U * v->smrIdx[k], v->oldS2cr[k]);
		}
		if (v->cbVa) {
			wr32(v->cbVa, 0x00U, 0U);
			(void)smmuTlbSync(v->cbVa, v->bank & 0xFFFFU);
		}
		baldur_apps_smmu_release_cb(v->bank, BALDUR_SMMU_OWNER_IRIS);
		v->smmuArmed = false;
		baldur_apps_smmu_unlock();
	}
}

int loadAndAuthFirmware(VideoProbeState *v, const uint8_t *fwData, size_t fwLen)
{
	QcomMdtImage mdt;
	MemReadCtx mctx = { fwData, fwLen };
	if (qcom_mdt_parse(&mdt, fwLen, memMdtRead, &mctx) != QcomMdtOk) return -EFTYPE;
	if (qcom_mdt_validate_region(&mdt, BALDUR_VIDEO_MEM_PA, BALDUR_VIDEO_MEM_SIZE) != QcomMdtOk) {
		return -ERANGE;
	}
	/* Confirm the entire 8 MiB video_mem carveout is unmapped from XNU pmap. */
	for (uint64_t a = BALDUR_VIDEO_MEM_PA; a < BALDUR_VIDEO_MEM_PA + BALDUR_VIDEO_MEM_SIZE; a += PAGE_SIZE) {
		if (pmap_valid_page(static_cast<ppnum_t>(a >> PAGE_SHIFT))) return -EBUSY;
	}

	/* PAS_IS_SUPPORTED(9) */
	BaldurPasSmcResult res = {};
	BaldurPasScmStatus st = baldur_pas_smc_call(&v->scm, BALDUR_SCM_FN(2U, 7U),
	                                            BALDUR_SCM_ARGS(1), BALDUR_IRIS_PAS_ID, 0, 0, 0, &res);
	v->scmX0 = res.x0;
	v->scmX1 = res.x1;
	if (st != BaldurPasScmOk || res.x1 != 1ULL) return -ENOTSUP;

	/* Allocate VM16K-safe page-aligned WC metadata buffer for TrustZone PAS_INIT_IMAGE. */
	const uint64_t metaBytes = qcom_mdt_metadata_size(&mdt);
	if (metaBytes == 0ULL || metaBytes > 256ULL * 1024ULL) return -EINVAL;
	const uint64_t allocBytes = (metaBytes + (uint64_t)PAGE_MASK) & ~(uint64_t)PAGE_MASK;
	const uint64_t kPhys40 = ((UINT64_C(1) << 40) - 1ULL) & ~(uint64_t)PAGE_MASK;

	IOBufferMemoryDescriptor *meta = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
	    kernel_task,
	    static_cast<IOOptionBits>(kIODirectionInOut) |
	    static_cast<IOOptionBits>(kIOMemoryMapperNone) |
	    static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous),
	    allocBytes, kPhys40);
	if (!meta || meta->prepare(kIODirectionInOut) != kIOReturnSuccess) {
		if (meta) meta->release();
		return -ENOMEM;
	}
	IOByteCount metaSeg = 0;
	const uint64_t metaPhys = meta->getPhysicalSegment(0, &metaSeg, kIOMemoryMapperNone);
	void *metaWb = meta->getBytesNoCopy();
	if (!metaPhys || (metaPhys & 0xFFFULL) != 0ULL || metaSeg < allocBytes || !metaWb) {
		meta->complete(kIODirectionInOut);
		meta->release();
		return -ENOMEM;
	}

	cleanToPoc(metaWb, (size_t)allocBytes, true);
	for (uint64_t off = 0ULL; off < allocBytes; off += (uint64_t)PAGE_SIZE) {
		pmap_set_cache_attributes(static_cast<ppnum_t>((metaPhys + off) >> PAGE_SHIFT), VM_WIMG_WCOMB);
	}
	IOMemoryMap *metaMap = meta->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapWriteCombineCache);
	if (!metaMap) {
		for (uint64_t off = 0ULL; off < allocBytes; off += (uint64_t)PAGE_SIZE) {
			pmap_set_cache_attributes(static_cast<ppnum_t>((metaPhys + off) >> PAGE_SHIFT), VM_WIMG_USE_DEFAULT);
		}
		meta->complete(kIODirectionInOut);
		meta->release();
		return -ENOMEM;
	}
	auto *metaWc = reinterpret_cast<uint8_t *>(metaMap->getVirtualAddress());
	bzero(metaWc, (size_t)allocBytes);
	const int mrc = qcom_mdt_metadata(&mdt, memMdtRead, &mctx, metaWc, metaBytes);
	cleanToPoc(metaWc, (size_t)allocBytes, true);
	if (mrc != QcomMdtOk) {
		metaMap->release();
		for (uint64_t off = 0ULL; off < allocBytes; off += (uint64_t)PAGE_SIZE) {
			pmap_set_cache_attributes(static_cast<ppnum_t>((metaPhys + off) >> PAGE_SHIFT), VM_WIMG_USE_DEFAULT);
		}
		meta->complete(kIODirectionInOut);
		meta->release();
		return -EIO;
	}

	res = {};
	st = baldur_pas_init_image(&v->scm, BALDUR_IRIS_PAS_ID, metaPhys, &res);
	v->scmX0 = res.x0;
	v->scmX1 = res.x1;
	if (st != BaldurPasScmOk) {
		/* Retain meta pages if TZ may hold XPU lock; do not fault XNU. */
		return -EACCES;
	}
	v->pasInited = true;

	/* PAS_MEM_SETUP(9) */
	if (mdt.relocatable) {
		const uint64_t span = qcom_mdt_span(&mdt);
		if (span > BALDUR_VIDEO_MEM_SIZE) return -ERANGE;
		res = {};
		st = baldur_pas_mem_setup(&v->scm, BALDUR_IRIS_PAS_ID, BALDUR_VIDEO_MEM_PA, span, &res);
		v->scmX0 = res.x0;
		v->scmX1 = res.x1;
		if (st != BaldurPasScmOk) return -EIO;
	}

	/* Load ELF PT_LOAD segments into 0x9A600000 (Write-Combined). */
	MapWin region = {};
	if (!mapMmio(region, BALDUR_VIDEO_MEM_PA, BALDUR_VIDEO_MEM_SIZE, kIOMapWriteCombineCache)) {
		return -ENOMEM;
	}
	for (uint32_t i = 0U; i < mdt.count; ++i) {
		const QcomMdtSegment &seg = mdt.segment[i];
		if (!seg.load) continue;
		uint64_t dstOff = 0ULL;
		if (qcom_mdt_place(&mdt, i, BALDUR_VIDEO_MEM_PA, BALDUR_VIDEO_MEM_SIZE, &dstOff) != QcomMdtOk) {
			unmapMmio(region);
			return -ERANGE;
		}
		auto *dst = reinterpret_cast<uint8_t *>(region.va + dstOff);
		if (seg.file_size) {
			if (seg.file_offset > fwLen || seg.file_size > fwLen - seg.file_offset) {
				unmapMmio(region);
				return -EFTYPE;
			}
			memcpy(dst, fwData + seg.file_offset, (size_t)seg.file_size);
		}
		if (seg.memory_size > seg.file_size) {
			bzero(dst + seg.file_size, (size_t)(seg.memory_size - seg.file_size));
		}
	}
	__asm__ volatile("dsb sy" ::: "memory");
	unmapMmio(region);

	/* PAS_AUTH_AND_RESET(9) */
	res = {};
	st = baldur_pas_auth_and_reset(&v->scm, BALDUR_IRIS_PAS_ID, &res);
	v->scmX0 = res.x0;
	v->scmX1 = res.x1;
	if (st != BaldurPasScmOk) return -EIO;

	/* Release WC metadata after TZ releases XPU lock on AUTH_AND_RESET success. */
	metaMap->release();
	for (uint64_t off = 0ULL; off < allocBytes; off += (uint64_t)PAGE_SIZE) {
		pmap_set_cache_attributes(static_cast<ppnum_t>((metaPhys + off) >> PAGE_SHIFT), VM_WIMG_USE_DEFAULT);
	}
	meta->complete(kIODirectionInOut);
	meta->release();

	/* Two mandatory Kaanapali MP_VIDEO_VAR (svc=0x0C, cmd=0x08) TZ CP calls:
	 *   Entry 0: secure NP region (id=1, cp_size=0, 0x01000000, 0x24800000)
	 *   Entry 1: non-secure NP region (id=5, cp_size=0, 0x25800000, 0xDA400000) */
	static const struct { uint64_t id, sz, npStart, npSize; } kCp[2] = {
		{ 1ULL, 0ULL, 0x01000000ULL, 0x24800000ULL },
		{ 5ULL, 0ULL, 0x25800000ULL, 0xDA400000ULL },
	};
	for (unsigned k = 0U; k < 2U; ++k) {
		res = {};
		st = baldur_pas_smc_call(&v->scm, BALDUR_SCM_FN(0x0CU, 0x08U),
		                         BALDUR_SCM_ARGS(4),
		                         kCp[k].id, kCp[k].sz, kCp[k].npStart, kCp[k].npSize, &res);
		v->scmX0 = res.x0;
		v->scmX1 = res.x1;
		if (st != BaldurPasScmOk) return -EPERM;
	}
	return 0;
}

void shutdownHardware(VideoProbeState *v, bool powerDownRails)
{
	if (!v) return;
	struct baldur_iris_clk_ops cops = { v, clkRd, clkWr, clkDelay };
	struct baldur_iris_vpu_ops vops = { v, vpuRd, vpuWr, clkDelay };

	if (v->irqAttached && armcpu_spi_mask) {
		(void)armcpu_spi_mask(BALDUR_IRIS_INTID, true);
	}
	if (v->pasInited) {
		BaldurPasSmcResult res = {};
		(void)baldur_pas_smc_call(&v->scm, BALDUR_SCM_FN(2U, 6U),
		                          BALDUR_SCM_ARGS(1), BALDUR_IRIS_PAS_ID, 0, 0, 0, &res);
		v->pasInited = false;
	}
	if (v->hwOn && v->iris.va && v->vcc.va && v->gcc.va) {
		(void)baldur_iris_clock_set_hwmode(&cops, v->efuse, false);
		baldur_iris_vpu4x_power_off_hw(&vops, v->efuse);
		baldur_iris_clock_hardware_off(&cops, v->efuse);
		v->hwOn = false;
	}
	if (v->ctrlOn && v->iris.va && v->vcc.va && v->gcc.va) {
		baldur_iris_vpu4x_power_off_controller(&vops);
		baldur_iris_clock_controller_off(&cops);
		baldur_iris_clock_bulk_ares(&cops);
		v->ctrlOn = false;
	}
	teardownIrisSmmu(v);
	if (powerDownRails && v->railsVoted) {
		(void)baldur_rpmh_vote_video_rails(false);
		v->railsVoted = false;
	}
}

static volatile uint32_t gBootDone = 0U;
static volatile int gBootRc = 0;
static bool gBootAutoPublish = false;
static IOLock *gBootLock = nullptr;

void finishBootVideo(int rc)
{
	if (gBootLock) IOLockLock(gBootLock);
	if (__atomic_load_n(&gBootDone, __ATOMIC_ACQUIRE) == 0U) {
		gBootRc = rc;
		__atomic_store_n(&gBootDone, 1U, __ATOMIC_RELEASE);
		if (gBootLock) IOLockWakeup(gBootLock, const_cast<uint32_t *>(&gBootDone), false);
	}
	if (gBootLock) IOLockUnlock(gBootLock);
}

void videoProbeThread(void *arg, wait_result_t)
{
	thread_set_thread_name(current_thread(), "baldur-iris-p0");
	const uintptr_t rawArg = reinterpret_cast<uintptr_t>(arg);
	const uint32_t mode = static_cast<uint32_t>(rawArg & 0xFFU);
	const bool isBoot = (rawArg & 0x100U) != 0U;
	auto *v = gVid;
	const char *note = "ok";
	const uint8_t *fwData = nullptr;
	uint8_t *ownedFw = nullptr;
	size_t fwLen = 0U;
	uint32_t cachedLen = 0U;

	/* Step 1: Serialize behind GPU zap and ADSP cold-boot with monotonic 15 s deadline. */
	v->step = 1U;
	unsigned a840Mode = 0U;
	(void)PE_parse_boot_argn("baldur-a840", &a840Mode, sizeof(a840Mode));
	uint64_t depDeadline = 0ULL;
	clock_interval_to_deadline(15000U, NSEC_PER_MSEC, &depDeadline);
	for (;;) {
		const bool gpuOk  = (a840Mode == 0U) || !baldur_a840_ready || baldur_a840_ready() != 0;
		const bool adspOk = baldur_adsp_boot_state() != 1U;
		if (gpuOk && adspOk) break;
		if (mach_absolute_time() >= depDeadline) {
			v->err = -ETIMEDOUT;
			note = "dependency-timeout";
			goto out;
		}
		IOSleep(10);
	}

	/* Step 2: Load vpu40_2v.mbn (NGPUADD2 cache -> read-only LUN0 super/vendor_a). */
	v->step = 2U;
	if (baldur_addon_fw_get_cached("vpu40_2v.mbn", &fwData, &cachedLen) == 0 && fwData && cachedLen > 0U) {
		fwLen = cachedLen;
		strlcpy(v->fwSource, "addon", sizeof(v->fwSource));
	} else {
		int rc = baldur_ufs_read_vendor_fw("vpu40_2v.mbn", &ownedFw, &fwLen);
		if (rc == 0 && ownedFw && fwLen > 0U) {
			fwData = ownedFw;
			strlcpy(v->fwSource, "ufs-super", sizeof(v->fwSource));
		} else {
			v->err = rc ? rc : -ENOENT;
			note = "fw-not-found";
			goto out;
		}
	}
	v->fwBytes = (uint32_t)fwLen;

	/* Step 3: Set up Apps-SMMU Stage-1 domain for all 4 Iris SIDs. */
	v->step = 3U;
	v->err = setupIrisSmmu(v);
	if (v->err != 0) { note = "smmu-setup"; goto out; }

	/* Step 4: Vote RPMh rails (mmcx.lvl >= NOM preserving DPU TURBO, mxc.lvl, MM1). */
	v->step = 4U;
	v->err = baldur_rpmh_vote_video_rails(true);
	if (v->err != 0) { note = "rpmh-rails"; goto out; }
	v->railsVoted = true;

	/* Step 5: Map GCC, VIDEO_CC, and IRIS MMIO and power on controller + hardware. */
	v->step = 5U;
	if (!mapMmio(v->gcc, BALDUR_GCC_PA, 0x40000ULL) ||
	    !mapMmio(v->vcc, BALDUR_VIDEOCC_PA, BALDUR_VIDEOCC_SIZE) ||
	    !mapMmio(v->iris, BALDUR_IRIS_PA, BALDUR_IRIS_SIZE)) {
		v->err = -ENOMEM;
		note = "mmio-map";
		goto out;
	}
	{
		struct baldur_iris_clk_ops cops = { v, clkRd, clkWr, clkDelay };
		struct baldur_iris_vpu_ops vops = { v, vpuRd, vpuWr, clkDelay };
		if (!baldur_iris_clock_configure(&cops)) { v->err = -EIO; note = "clk-cfg"; goto out; }
		if (!baldur_iris_clock_controller_on(&cops)) { v->err = -EIO; note = "clk-ctrl"; goto out; }
		v->ctrlOn = true;
		v->efuse = baldur_iris_vpu4x_read_efuse(&vops);
		if (!baldur_iris_clock_hardware_on(&cops, v->efuse)) { v->err = -EIO; note = "clk-hw"; goto out; }
		v->hwOn = true;
		baldur_iris_vpu4x_preset_and_irq_init(&vops);
	}

	/* Step 6: Attach GICv3 SPI 174 (INTID 206). */
	v->step = 6U;
	if (armcpu_spi_attach) {
		uint32_t rb = 0U;
		uint64_t router = 0ULL;
		if (armcpu_spi_attach(BALDUR_IRIS_INTID, false, irisIrqHandler, v, &rb, &router) == kIOReturnSuccess) {
			v->irqAttached = true;
			if (armcpu_spi_mask) (void)armcpu_spi_mask(BALDUR_IRIS_INTID, false);
		}
	}

	/* Step 7: Authenticate & load vpu40_2v.mbn via PAS ID 9 + 2x MP_VIDEO_VAR. */
	v->step = 7U;
	v->err = loadAndAuthFirmware(v, fwData, fwLen);
	if (v->err != 0) { note = "pas-auth"; goto out; }

	/* Step 8: Boot VPU 4.0 Xtensa controller + switch GDSCs to HW mode. */
	v->step = 8U;
	{
		struct baldur_iris_clk_ops cops = { v, clkRd, clkWr, clkDelay };
		struct baldur_iris_vpu_ops vops = { v, vpuRd, vpuWr, clkDelay };
		const bool booted = baldur_iris_vpu4x_boot_firmware(
		    &vops, BALDUR_IRIS_IOVA_START, BALDUR_IRIS_UC_REGION_SIZE,
		    BALDUR_IRIS_IOVA_START + BALDUR_IRIS_SFR_OFF, &v->ctrlStatus);
		if (!booted) {
			void *const ucVaFail = v->ucBuf ? v->ucBuf->getBytesNoCopy() : nullptr;
			if (ucVaFail) cleanToPoc(static_cast<uint8_t *>(ucVaFail) + BALDUR_IRIS_SFR_OFF, BALDUR_IRIS_UC_MAP_BYTES - BALDUR_IRIS_SFR_OFF, true);
			baldur_iris_hfi_read_sfr(&v->hfi);
			v->err = -ETIMEDOUT;
			note = "vpu-boot";
			goto out;
		}
		baldur_iris_vpu4x_sync_reset_for_hwmode(&vops, v->efuse);
		(void)baldur_iris_clock_set_hwmode(&cops, v->efuse, true);

		/* Step 9: Send HFI_CMD_INIT + HFI_PROP_IMAGE_VERSION and wait for MsgQ replies. */
		v->step = 9U;
		auto *const ucVa = v->ucBuf ? static_cast<uint8_t *>(v->ucBuf->getBytesNoCopy()) : nullptr;
		if (!baldur_iris_hfi_enqueue_sys_init(&v->hfi, 16U)) { v->err = -EIO; note = "hfi-init-enq"; goto out; }
		if (ucVa) cleanToPoc(ucVa, 16384U, false);
		baldur_iris_vpu4x_raise_irq(&vops);
		if (!baldur_iris_hfi_enqueue_get_version(&v->hfi)) { v->err = -EIO; note = "hfi-ver-enq"; goto out; }
		(void)baldur_iris_hfi_enqueue_ifpc(&v->hfi, 1U);
		(void)baldur_iris_hfi_enqueue_debug_config(&v->hfi, 0xBU);
		if (ucVa) cleanToPoc(ucVa, 16384U, false);
		baldur_iris_vpu4x_raise_irq(&vops);

		for (unsigned iter = 0U; iter < 500U; ++iter) {
			const uint32_t seq = __atomic_load_n(&v->irqSeq, __ATOMIC_ACQUIRE);
			if (!v->irqAttached) {
				bool wd = false;
				(void)baldur_iris_vpu4x_clear_irq(&vops, &wd);
				if (wd) __atomic_fetch_add(&v->irqWdog, 1U, __ATOMIC_RELAXED);
			}
			if (ucVa) {
				cleanToPoc(ucVa, 4096U, true);
				cleanToPoc(ucVa + 456U + BALDUR_IRIS_IFACEQ_QUEUE_SIZE, 65536U, true);
			}
			const uint32_t got = baldur_iris_hfi_drain_msgq(&v->hfi);
			(void)baldur_iris_hfi_drain_dbgq(&v->hfi);
			if (got && ucVa) cleanToPoc(ucVa, 4096U, false);
			if (v->hfi.sys_error || v->hfi.init_failed ||
			    __atomic_load_n(&v->irqWdog, __ATOMIC_RELAXED) != 0U) {
				break;
			}
			if (v->hfi.init_done && v->hfi.fw_version[0] != '\0') break;
			if (v->irqAttached && __atomic_load_n(&v->irqSeq, __ATOMIC_ACQUIRE) == seq) {
				uint64_t dl = 0ULL;
				clock_interval_to_deadline(2U, NSEC_PER_MSEC, &dl);
				if (assert_wait_deadline(reinterpret_cast<event_t>(const_cast<uint32_t *>(&v->irqSeq)),
				                         THREAD_UNINT, dl) == THREAD_WAITING) {
					if (__atomic_load_n(&v->irqSeq, __ATOMIC_ACQUIRE) != seq) {
						clear_wait(current_thread(), THREAD_AWAKENED);
					} else {
						thread_block(THREAD_CONTINUE_NULL);
					}
				}
			} else {
				IOSleep(2);
			}
		}
		const uint32_t wdogNow = __atomic_load_n(&v->irqWdog, __ATOMIC_ACQUIRE);
		if (v->hfi.sys_error || v->hfi.init_failed || !v->hfi.init_done ||
		    wdogNow != 0U || v->hfi.fw_version[0] == '\0') {
			if (ucVa) cleanToPoc(ucVa + BALDUR_IRIS_SFR_OFF, BALDUR_IRIS_UC_MAP_BYTES - BALDUR_IRIS_SFR_OFF, true);
			baldur_iris_hfi_read_sfr(&v->hfi);
			v->err = (v->hfi.init_done && !wdogNow) ? -EIO : -ETIMEDOUT;
			note = wdogNow ? "irq-wdog"
			     : (v->hfi.sys_error ? "hfi-syserr"
			     : (v->hfi.init_failed ? "hfi-init-fail" : "hfi-timeout"));
		} else {
			v->step = 10U;
			note = "READY";
			if (mode == 2U) {
				v->step = 11U;
				runEmbeddedDecodeSelfTest(v);
				note = v->decLast.ok ? (v->decLast.crc_match ? "READY+DEC_EXACT" : "READY+DEC_OK") : "READY+DEC_FAIL";
			}
		}
	}

out:
	if (v->smmu.va) v->gfsr = rd32(v->smmu.va, 0x48U);
	if (v->cbVa) {
		v->cbFsr = rd32(v->cbVa, 0x58U);
		v->cbFar = (uint64_t)rd32(v->cbVa, 0x60U) | ((uint64_t)rd32(v->cbVa, 0x64U) << 32);
	}
	if (ownedFw && fwLen) IOFreeData(ownedFw, fwLen);

	/* On mode=3 (full cycle test) OR any failure, cleanly power down Iris VPU & rails
	 * and release resources without transiently exposing READY state. */
	const bool tornDown = (mode == 3U || v->err != 0);
	if (tornDown) {
		shutdownHardware(v, true);
		if (v->err == 0 && mode == 3U) note = "READY+CYCLED";
		publishStatus(v, note);
		unmapMmio(v->iris);
		unmapMmio(v->vcc);
		unmapMmio(v->gcc);
		unmapMmio(v->smmu);
		if (v->ucBuf) { v->ucBuf->complete(kIODirectionInOut); v->ucBuf->release(); v->ucBuf = nullptr; }
		if (v->ptBuf) { v->ptBuf->complete(kIODirectionInOut); v->ptBuf->release(); v->ptBuf = nullptr; }
		if (v->mediaLock) { IOLockFree(v->mediaLock); v->mediaLock = nullptr; }
		if (v->scmLock) { IOLockFree(v->scmLock); v->scmLock = nullptr; }
		gVid = nullptr;
		const int errCopy = v->err;
		IOFreeData(v, sizeof(VideoProbeState));
		__atomic_store_n(&gProbeState, 0U, __ATOMIC_RELEASE);
		if (isBoot) finishBootVideo(errCopy);
	} else {
		__atomic_store_n(&gProbeState, 2U, __ATOMIC_RELEASE);
		int pubRc = 0;
		if (isBoot && gBootAutoPublish && (mode == 1U || (mode == 2U && v->decLast.ok))) {
			pubRc = vt_paravirt_publish();
			baldur_boot_log("baldur-video: auto vt_paravirt_publish rc=%d stage=%u\r\n",
			                pubRc, (unsigned)__atomic_load_n(&vt_paravirt_stage, __ATOMIC_ACQUIRE));
		}
		if (isBoot) finishBootVideo(pubRc);
		publishStatus(v, note);
	}
	thread_terminate(current_thread());
}

void warmDecodeThread(void *, wait_result_t)
{
	thread_set_thread_name(current_thread(), "baldur-iris-dec");
	auto *v = gVid;
	if (v && v->hfi.init_done && !v->hfi.sys_error) {
		const baldur_iris_hfi_session_cb_t savedCb = v->hfi.session_cb;
		void *const savedCtx = v->hfi.session_cb_ctx;
		v->step = 11U;
		runEmbeddedDecodeSelfTest(v);
		baldur_iris_hfi_set_session_cb(&v->hfi, savedCb, savedCtx);
		if (v->smmu.va) v->gfsr = rd32(v->smmu.va, 0x48U);
		if (v->cbVa) {
			v->cbFsr = rd32(v->cbVa, 0x58U);
			v->cbFar = (uint64_t)rd32(v->cbVa, 0x60U) | ((uint64_t)rd32(v->cbVa, 0x64U) << 32);
		}
		const char *note = v->decLast.ok
		    ? (v->decLast.crc_match ? "READY+DEC_EXACT" : "READY+DEC_OK")
		    : "READY+DEC_FAIL";
		__atomic_store_n(&gProbeState, 2U, __ATOMIC_RELEASE);
		publishStatus(v, note);
	} else {
		__atomic_store_n(&gProbeState, 2U, __ATOMIC_RELEASE);
	}
	thread_terminate(current_thread());
}

int launchProbe(uint32_t mode, bool isBoot)
{
	if (mode != 1U && mode != 2U && mode != 3U) return EINVAL;
	uint32_t expected = 0U;
	if (!__atomic_compare_exchange_n(&gProbeState, &expected, 1U, false,
	                                 __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
		/* Allow mode=2 warm H.264 decode self-test when Iris is READY and zero media/VT sessions are live. */
		if (mode == 2U && expected == 2U && gVid && gVid->mediaLock &&
		    gVid->hfi.init_done && !gVid->hfi.sys_error) {
			IOLock *ml = gVid->mediaLock;
			IOLockLock(ml);
			const bool busy = baldur_iris_dev_has_active_media() ||
			                  (vt_host_active_sessions && vt_host_active_sessions() != 0U);
			uint32_t expReady = 2U;
			bool reserved = false;
			if (!busy) {
				reserved = __atomic_compare_exchange_n(&gProbeState, &expReady, 1U, false,
				                                       __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
			}
			IOLockUnlock(ml);
			if (!reserved) return EBUSY;
			thread_t dthr = THREAD_NULL;
			if (kernel_thread_start(warmDecodeThread, nullptr, &dthr) != KERN_SUCCESS) {
				__atomic_store_n(&gProbeState, 2U, __ATOMIC_RELEASE);
				return EAGAIN;
			}
			thread_deallocate(dthr);
			return 0;
		}
		return expected == 1U ? EBUSY : EALREADY;
	}
	auto *v = static_cast<VideoProbeState *>(IOMallocZeroData(sizeof(VideoProbeState)));
	IOLock *lck = IOLockAlloc();
	IOLock *mlck = IOLockAlloc();
	if (!v || !lck || !mlck) {
		if (v) IOFreeData(v, sizeof(VideoProbeState));
		if (lck) IOLockFree(lck);
		if (mlck) IOLockFree(mlck);
		__atomic_store_n(&gProbeState, 0U, __ATOMIC_RELEASE);
		return ENOMEM;
	}
	v->scmLock = lck;
	v->mediaLock = mlck;
	v->bank = ~0U;
	v->nextSessionId = 1U;
	for (unsigned k = 0U; k < 4U; ++k) v->smrIdx[k] = ~0U;
	baldur_pas_scm_init(&v->scm, v->scmLock);
	gVid = v;
	__atomic_store_n(&gProbeMode, mode, __ATOMIC_RELEASE);
	strlcpy(gStatusSnap, "running", sizeof(gStatusSnap));

	const uintptr_t thrArg = static_cast<uintptr_t>(mode) | (isBoot ? 0x100U : 0U);
	thread_t thr = THREAD_NULL;
	if (kernel_thread_start(videoProbeThread, reinterpret_cast<void *>(thrArg), &thr) != KERN_SUCCESS) {
		__atomic_store_n(&gProbeState, 0U, __ATOMIC_RELEASE);
		return EAGAIN;
	}
	thread_deallocate(thr);
	return 0;
}

} /* namespace */

/* ---- BaldurIrisDevice.h bridge for BaldurIrisMedia / VideoToolbox ---- */

bool baldur_iris_dev_ready(void)
{
	auto *v = gVid;
	return v != nullptr &&
	       __atomic_load_n(&gProbeState, __ATOMIC_ACQUIRE) == 2U &&
	       v->hfi.init_done && !v->hfi.sys_error && v->mmuInited;
}

IOLock *baldur_iris_dev_lock(void)
{
	auto *v = gVid;
	return v ? v->mediaLock : nullptr;
}

struct baldur_iris_hfi_state *baldur_iris_dev_hfi(void)
{
	auto *v = gVid;
	return v ? &v->hfi : nullptr;
}

bool baldur_iris_dev_alloc_buf(uint32_t bytes, struct baldur_iris_buf_mem *out)
{
	auto *v = gVid;
	return v ? sessAllocBuf(v, bytes, out) : false;
}

void baldur_iris_dev_free_buf(struct baldur_iris_buf_mem *buf)
{
	auto *v = gVid;
	if (v) sessFreeBuf(v, buf);
}

uint32_t baldur_iris_dev_map_desc(IOMemoryDescriptor *mem, uint32_t bytes, uint32_t *out_page_off)
{
	auto *v = gVid;
	if (!v || !v->mmuInited || !mem || bytes == 0U || bytes > mem->getLength()) return 0U;
	IOByteCount seg0Len = 0;
	const uint64_t pa0 = mem->getPhysicalSegment(0, &seg0Len, kIOMemoryMapperNone);
	if (!pa0) return 0U;
	const uint32_t pgOff = static_cast<uint32_t>(pa0 & 0xFFFULL);
	if (out_page_off) *out_page_off = pgOff;
	const uint32_t page4kCnt = (pgOff + bytes + 4095U) / 4096U;
	if (page4kCnt == 0U || page4kCnt > 16384U) return 0U;

	auto *frames = static_cast<uint64_t *>(IOMallocZeroData(static_cast<size_t>(page4kCnt) * sizeof(uint64_t)));
	if (!frames) return 0U;

	uint32_t idx = 0U;
	uint64_t off = 0ULL;
	const uint64_t limit = static_cast<uint64_t>(bytes);
	const uint64_t kMaxPa = (UINT64_C(1) << 40);
	while (off < limit && idx < page4kCnt) {
		IOByteCount segLen = 0;
		const uint64_t pa = mem->getPhysicalSegment(static_cast<IOByteCount>(off), &segLen, kIOMemoryMapperNone);
		if (!pa || segLen == 0U || pa >= kMaxPa) break;
		const uint64_t pagePa = pa & ~0xFFFULL;
		const uint64_t inPage = pa & 0xFFFULL;
		if (off > 0ULL && inPage != 0ULL) break;
		const uint64_t rem = limit - off;
		uint64_t take = static_cast<uint64_t>(segLen) < rem ? static_cast<uint64_t>(segLen) : rem;
		uint64_t covered = inPage + take;
		uint32_t nPages = static_cast<uint32_t>((covered + 4095ULL) / 4096ULL);
		if (off + take < limit) {
			/* Mid-buffer segments must end cleanly on a 4 KiB page boundary. */
			if ((covered & 0xFFFULL) != 0ULL) break;
		}
		for (uint32_t p = 0U; p < nPages && idx < page4kCnt; ++p, ++idx) {
			const uint64_t fpa = pagePa + static_cast<uint64_t>(p) * 4096ULL;
			if (fpa >= kMaxPa) { idx = 0U; break; }
			frames[idx] = fpa;
		}
		if (idx == 0U) break;
		off += take;
	}
	uint32_t iova = 0U;
	if (off == limit && idx == page4kCnt) {
		iova = baldur_iris_mmu_map_pages(&v->mmu, frames, page4kCnt);
	}
	IOFreeData(frames, static_cast<size_t>(page4kCnt) * sizeof(uint64_t));
	return iova;
}

bool baldur_iris_dev_unmap_iova(uint32_t iova)
{
	auto *v = gVid;
	return (v && v->mmuInited && iova != 0U) ? baldur_iris_mmu_unmap(&v->mmu, iova) : false;
}

void baldur_iris_dev_sync_kva(const void *va, size_t bytes, bool invalidate)
{
	if (va && bytes) cleanToPoc(va, bytes, invalidate);
}

void baldur_iris_dev_sync_desc(IOMemoryDescriptor *mem, uint32_t bytes)
{
	if (mem && bytes) {
		(void)mem->performOperation(kIOMemoryIncoherentIOFlush, 0, bytes);
	}
}

void baldur_iris_dev_kick(void)
{
	auto *v = gVid;
	if (v) sessRaiseIrq(v);
}

bool baldur_iris_dev_wait_irq(uint32_t timeout_ms)
{
	auto *v = gVid;
	return v ? sessWaitMsg(v, timeout_ms) : false;
}

void baldur_iris_dev_drain_queues(void)
{
	auto *v = gVid;
	if (!v) return;
	uint8_t *ucVa = (v->ucBuf && v->ucBuf->getBytesNoCopy())
	                    ? static_cast<uint8_t *>(v->ucBuf->getBytesNoCopy())
	                    : nullptr;
	if (ucVa) {
		cleanToPoc(ucVa, 4096U, true);
		syncHfiQueue(ucVa, 1U, true);
		syncHfiQueue(ucVa, 2U, true);
	}
	const uint32_t msgN = baldur_iris_hfi_drain_msgq(&v->hfi);
	const uint32_t dbgN = baldur_iris_hfi_drain_dbgq(&v->hfi);
	if (ucVa && (msgN > 0U || dbgN > 0U)) {
		cleanToPoc(ucVa, 4096U, false);
	}
}

uint32_t baldur_iris_dev_next_session_id(void)
{
	auto *v = gVid;
	if (!v) return 1U;
	uint32_t id = v->nextSessionId++;
	if (v->nextSessionId == 0U) v->nextSessionId = 1U;
	return id ? id : 1U;
}

void baldur_iris_dev_media_busy(int delta)
{
	auto *v = gVid;
	if (v) __atomic_fetch_add(&v->mediaBusy, delta, __ATOMIC_ACQ_REL);
}

bool baldur_iris_dev_has_active_media(void)
{
	auto *v = gVid;
	return v && __atomic_load_n(&v->mediaBusy, __ATOMIC_ACQUIRE) > 0;
}

extern "C" void
baldur_video_start(void)
{
	if (!gBootLock) gBootLock = IOLockAlloc();
	uint32_t mode = 1U;      /* R166 default: fast READY at boot; rollback: baldur-video=0 */
	uint32_t vtEnabled = 1U; /* R166 default: auto-publish kern.vt_paravirt=2; rollback: vt-paravirt=0 */
	(void)PE_parse_boot_argn("baldur-video", &mode, sizeof(mode));
	(void)PE_parse_boot_argn("vt-paravirt", &vtEnabled, sizeof(vtEnabled));

	const int vtrc = vt_paravirt_attach();
	baldur_boot_log("baldur-video: vt_paravirt_attach rc=%d stage=%u mode=%u vt=%u\r\n",
	                vtrc, (unsigned)__atomic_load_n(&vt_paravirt_stage, __ATOMIC_ACQUIRE),
	                mode, vtEnabled);
	gBootAutoPublish = (vtrc == 0 && vtEnabled == 1U && (mode == 1U || mode == 2U));

	if (mode == 0U || mode > 3U) {
		finishBootVideo(0);
		return;
	}
	const int rc = launchProbe(mode, true);
	if (rc != 0) {
		finishBootVideo(rc);
	}
}

extern "C" int
baldur_video_wait_boot_completion(uint32_t timeout_ms)
{
	if (__atomic_load_n(&gBootDone, __ATOMIC_ACQUIRE) != 0U) {
		return gBootRc;
	}
	uint64_t dl = 0ULL;
	clock_interval_to_deadline(timeout_ms ? timeout_ms : 12000U, NSEC_PER_MSEC, &dl);
	if (gBootLock) {
		IOLockLock(gBootLock);
		while (__atomic_load_n(&gBootDone, __ATOMIC_ACQUIRE) == 0U) {
			if (mach_absolute_time() >= dl) {
				IOLockUnlock(gBootLock);
				baldur_boot_log("baldur-video: boot barrier timeout (%u ms) state=%u vt=%u\r\n",
				                timeout_ms,
				                (unsigned)__atomic_load_n(&gProbeState, __ATOMIC_ACQUIRE),
				                (unsigned)__atomic_load_n(&vt_paravirt_stage, __ATOMIC_ACQUIRE));
				return ETIMEDOUT;
			}
			(void)IOLockSleepDeadline(gBootLock, const_cast<uint32_t *>(&gBootDone), dl, THREAD_UNINT);
		}
		const int rc = gBootRc;
		IOLockUnlock(gBootLock);
		return rc;
	}
	while (__atomic_load_n(&gBootDone, __ATOMIC_ACQUIRE) == 0U && mach_absolute_time() < dl) {
		IOSleep(10);
	}
	return __atomic_load_n(&gBootDone, __ATOMIC_ACQUIRE) ? gBootRc : ETIMEDOUT;
}

extern "C" int
baldur_video_trigger_probe(int mode)
{
	if (mode != 1 && mode != 2 && mode != 3) return EINVAL;
	return launchProbe(static_cast<uint32_t>(mode), false);
}

extern "C" size_t
baldur_video_format_status(char *dst, size_t cap)
{
	if (!dst || cap == 0U) return 0U;
	auto *v = gVid;
	const uint32_t liveIrq = v ? __atomic_load_n(&v->irqCount, __ATOMIC_RELAXED) : 0U;
	const uint32_t liveMsg = v ? v->hfi.msg_packets : 0U;
	const uint32_t liveSe  = v ? (v->hfi.sys_error ? 1U : 0U) : 0U;
	const uint32_t liveFsr = (v && v->smmuArmed && v->cbVa) ? rd32(v->cbVa, 0x58U) : 0U;
	int n = snprintf(dst, cap,
	                 "%s vt=st%u/s%u(live%u)/in%u/out%u/err%u(%u:%d)/dcop%u('%s')/dcap%u(ok%u:f%u:h%u:v%u:a%u)/unk%u(0x%x)/m%u:%u:%u:%u/me%u(0x%x)/l%u:%u:%u:%x/av1fin%u:%u:%u/av1wait%u:%u:%u/setup_us%u:rearm%u:drop%u/de='%s'",
	                 gStatusSnap,
	                 (unsigned)__atomic_load_n(&vt_paravirt_stage, __ATOMIC_ACQUIRE),
	                 (unsigned)vt_host_sessions,
	                 (unsigned)__atomic_load_n(&vt_host_live_sessions, __ATOMIC_ACQUIRE),
	                 (unsigned)vt_host_frames_in,
	                 (unsigned)vt_host_frames_out,
	                 (unsigned)vt_host_errors,
	                 (unsigned)vt_host_error_stage,
	                 (int)vt_host_error_value,
	                 (unsigned)__atomic_load_n(&vt_host_dcop_miss, __ATOMIC_RELAXED),
	                 vt_host_last_dcop,
	                 (unsigned)__atomic_load_n(&vt_host_dcap, __ATOMIC_RELAXED),
	                 (unsigned)__atomic_load_n(&vt_host_dcap_ok, __ATOMIC_RELAXED),
	                 (unsigned)__atomic_load_n(&vt_host_dcap_fail, __ATOMIC_RELAXED),
	                 (unsigned)__atomic_load_n(&vt_host_dcap_hevc, __ATOMIC_RELAXED),
	                 (unsigned)__atomic_load_n(&vt_host_dcap_vp9, __ATOMIC_RELAXED),
	                 (unsigned)__atomic_load_n(&vt_host_dcap_av1, __ATOMIC_RELAXED),
	                 (unsigned)vt_host_unknown,
	                 (unsigned)vt_host_last_unknown,
	                 (unsigned)iris_media_stats[0],
	                 (unsigned)iris_media_stats[2],
	                 (unsigned)iris_media_stats[9],
	                 (unsigned)iris_media_stats[11],
	                 (unsigned)iris_media_stats[4],
	                 (unsigned)iris_media_stats[5],
	                 (unsigned)liveIrq,
	                 (unsigned)liveMsg,
	                 (unsigned)liveSe,
	                 (unsigned)liveFsr,
	                 (unsigned)__atomic_load_n(&vt_av1_finish, __ATOMIC_RELAXED),
	                 (unsigned)__atomic_load_n(&vt_av1_drain, __ATOMIC_RELAXED),
	                 (unsigned)__atomic_load_n(&vt_av1_continue, __ATOMIC_RELAXED),
	                 (unsigned)__atomic_load_n(&vt_av1_armed, __ATOMIC_RELAXED),
	                 (unsigned)__atomic_load_n(&vt_av1_late, __ATOMIC_RELAXED),
	                 (unsigned)__atomic_load_n(&vt_av1_progress, __ATOMIC_RELAXED),
	                 (unsigned)__atomic_load_n(&vt_setup_last_us, __ATOMIC_RELAXED),
	                 (unsigned)__atomic_load_n(&vt_setup_av1_rearm, __ATOMIC_RELAXED),
	                 (unsigned)vt_host_frames_dropped,
	                 (v && v->hfi.dbg_err_msg[0]) ? v->hfi.dbg_err_msg : "");
	if (n < 0) return 0U;
	return static_cast<size_t>(n) < cap ? static_cast<size_t>(n) : cap - 1U;
}
