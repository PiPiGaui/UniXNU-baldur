// SPDX-License-Identifier: BSD-2-Clause-Patent
// Lenovo Legion Tab Y700 Gen 5 (TB323FU / baldur, SM8850P / Kaanapali)
// SM8850P DPU v13.0 Zero-Copy Direct Scanout, Video-Mode Hardware VBlank IRQ Mux
// (Internal Dual-DSI CSOT NT36523 INTF_1 + External DP0 INTF_0 on GICv3 SPI 83 / INTID 115),
// and Seamless In-Place VFP Refresh Switching (30 / 60 / 90 / 120 / 144 / 164 / 165 Hz).
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOService.h>
#include <libkern/c++/OSData.h>
#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <kern/task.h>
#include <kern/thread.h>
#include <kern/thread_call.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <vm/memory_types.h>
#include <stdint.h>
#include <string.h>

#include "BaldurDpuDisplay.h"
#include "BaldurDpuProto.h"
#include "BaldurDisplayStandbyProto.h"
#include "BaldurPlatformIpc.h"

extern "C" {
boolean_t pmap_valid_page(ppnum_t);
uint64_t mach_continuous_time(void);
uint32_t baldur_dpu_panel_epoch(void);
void     baldur_gop_panel_rate_changed(uint32_t hz, uint32_t generation, int status) __attribute__((weak_import));
IOReturn armcpu_spi_attach(uint32_t intid, bool edge, void (*handler)(void *), void *context,
                           uint32_t *readback, uint64_t *router) __attribute__((weak_import));
IOReturn armcpu_spi_mask(uint32_t intid, bool masked) __attribute__((weak_import));
uint64_t armcpu_spi_count(uint32_t intid) __attribute__((weak_import));

volatile uint32_t native_ufs_dpu_state = 0U;
volatile uint32_t native_external_display_active = 0U;
}

namespace {

struct MapWin {
	IOMemoryMap *map = nullptr;
	uintptr_t va = 0;
};

bool mapMmio(MapWin &w, uint64_t pa, uint64_t sz)
{
	if (w.va) {
		return true;
	}
	IODeviceMemory *m = IODeviceMemory::withRange(pa, sz);
	w.map = m ? m->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
	if (m) {
		m->release();
	}
	w.va = w.map ? static_cast<uintptr_t>(w.map->getVirtualAddress()) : 0;
	return w.va != 0;
}

inline uint32_t rd(uintptr_t b, uint32_t o)
{
	uint32_t v;
	__asm__ volatile("ldr %w0, [%1]" : "=&r"(v) : "r"(b + o) : "memory");
	__asm__ volatile("dsb ld" ::: "memory");
	return v;
}

inline void wr(uintptr_t b, uint32_t o, uint32_t v)
{
	__asm__ volatile("str %w0, [%1]" :: "r"(v), "r"(b + o) : "memory");
	__asm__ volatile("dsb sy" ::: "memory");
}

void cleanRange(uintptr_t va, size_t size)
{
	for (uintptr_t l = va & ~63ULL; l < va + size; l += 64U) {
		__asm__ volatile("dc civac, %0" :: "r"(l) : "memory");
	}
	__asm__ volatile("dsb sy" ::: "memory");
}

struct BaldurDpuState {
	MapWin mdss;
	MapWin dispCc;
	MapWin gccDispAhb;
	MapWin smmu;
	MapWin dsi[2];
	uintptr_t cbVa = 0;
	uint32_t  lastExtFsr = 0U;
	IOBufferMemoryDescriptor *ptBuf = nullptr;
	uintptr_t ptVa = 0;
	uint64_t  ptPa = 0;
	uint32_t  panel = (uint32_t)BALDUR_SPLASH_FB_PA;
	uint32_t  stride = BALDUR_PANEL_STRIDE;
	uint32_t  width = BALDUR_PANEL_WIDTH;
	uint32_t  height = BALDUR_PANEL_HEIGHT;
	uint32_t  oldBank = 0U;
	uint32_t  newBank = 0U;
	uint32_t  smrIdx = 0U;
	uint32_t  oldS2cr = 0U;
	int       ctlIdx = -1;
	uint32_t  ctlOff = BALDUR_DPU_CTL_BASE;
	uint32_t  flushMask = BALDUR_DPU_FLUSH_VIG01;
	bool      needCtlStart = false;
	int       intfIdx = 1; /* INTF_1 = DSI0 master on TB323FU */
	uint32_t  intfOff = BALDUR_DPU_INTF1_BASE;
	bool      live = false;
	bool      tried = false;
	bool      extSmmuLive = false;
	bool      extSmmuFaulted = false;
	int       extSmmuMode = 0; /* 0=off, 1=Phase 1 CB78 takeover, 2=Phase 2A zero-copy */
	uint32_t  smmuUsers = 0U;  /* BIT(0)=ExtDP, BIT(1)=IntLayers */
	uint32_t  intSmmuActiveSlots = 0U; /* BIT(0..11) mapped Zone 1/2 slots */
	uint64_t  intTlbi = 0ULL;
	uint32_t  int2Gdsc = 0U;   /* read-only DISP_CC + 0xB000 snapshot */
	IOLock   *extSmmuLock = nullptr;
	struct baldur_dpu_zc_cache zc = {};
	uint64_t  zcTlbi = 0ULL;
	uint64_t  zcFlips = 0ULL;
	uint64_t  zcFallbacks = 0ULL;
	uint64_t  zcGuardWaits = 0ULL;
	uint64_t  zcDrainWaits = 0ULL;
	uint32_t  faults = 0U;
	uint32_t  flips = 0U;
	uint32_t  baseVtotal = BALDUR_PANEL_VTOTAL_120HZ;
	uint32_t  liveVtotal = BALDUR_PANEL_VTOTAL_120HZ;
	uint32_t  baseHz = 120U;
	uint32_t  liveHz = 120U;
	uint32_t  preSleepHz = 0U;
	/* R165: Read-only ABL timing snapshot + fixed-clock dfps_custom state */
	IOLock   *dfpsLock = nullptr;
	thread_call_t dfpsWatchCall = nullptr;
	struct baldur_dpu_dsi_timing  ablDsi[2] = {};
	struct baldur_dpu_intf_timing ablIntf[2] = {};
	bool      timingCaptured = false;
	bool      timingCalibrated = false;
	uint32_t  timingW = 0U;
	uint32_t  timingD = 0U;
	uint32_t  timingMismatch = 0U;
	uint32_t  dfpsTargetHz = 120U;
	uint32_t  dfpsMeasuredMHz = 0U;
	uint32_t  dfpsSwitches = 0U;
	uint32_t  dfpsRollbacks = 0U;
	uint32_t  dfpsGen = 0U;
	uint32_t  dfpsCommitBusy = 0U;
	bool      dfpsWatchActive = false;
	uint64_t  dfpsWatchStartAbs = 0ULL;
	uint32_t  dfpsWatchF0[2] = {};
	uint32_t  dfpsWatchUr0[2] = {};
	uint32_t  dfpsWatchFifo0[2] = {};
	char      dfpsNote[64] = "init";
	char      status[256] = "not-started";
	char      census[248] = "";
	uint32_t  censusLen = 0U;
} gDpu;

constexpr uint32_t kPaceHoldVbls = 4U;

struct BaldurVsyncIrqState {
	IOLock   *lock = nullptr;
	uint64_t  ticksPerSec = 19200000ULL;
	uint32_t  spiAttached = 0U;
	uint32_t  attachRb = 0U;
	uint64_t  attachRouter = 0ULL;
	uint32_t  isrActive = 0U;
	uint32_t  sleeping = 0U;
	uint32_t  panelEpoch = 0U;
	uint32_t  panelIrqRun = 0U;
	uint64_t  lastPanelTag = 0ULL;
	uint32_t  panelRawUr[2] = {};

	/* Internal Dual-DSI CSOT NT36523 video-mode VSync (INTF_1 BIT(27)) */
	void (*volatile intCb)(void *) = nullptr;
	void (*volatile paceCb)(void) = nullptr;
	void *volatile  intCtx = nullptr;
	volatile uint32_t intWanted = 0U;
	volatile uint32_t intReady = 0U;
	volatile uint32_t dfpsWatch = 0U;
	uint32_t  paceHoldVbls = 0U;
	bool      intf1Armed = false;
	thread_call_t paceDisarmCall = nullptr;
	struct baldur_dpu_vsync_stats stats = {};

	/* External DisplayPort 0 (INTF_0 VSync BIT(25) + Underrun BIT(24)) */
	void (*volatile extCb)(uint64_t, uint64_t, void *) = nullptr;
	void *volatile  extCtx = nullptr;
	volatile uint32_t extWanted = 0U;
	uint32_t          extOwnedByDp = 0U;
	uint32_t          extVblSeq = 0U;
	volatile uint32_t extVblankCount = 0U;
	volatile uint32_t extUnderrunCount = 0U;
	// The shared handler acknowledges raw bits even when only DSI IRQs
	// are enabled. Count a DP fault here before that evidence is lost.
	volatile uint32_t dpRawUnderruns = 0U;
	volatile uint64_t extLastAbs = 0ULL;
} gIrq;

static const uint32_t kVigRec0[2] = { BALDUR_DPU_VIG0_REC0, BALDUR_DPU_VIG1_REC0 };

struct OverlayRoute {
	uint32_t pipes, mixers, otherPipes, otherMixers;
	uint32_t size[2], bg[2], used[2], src[2], dst[2], fmt[2], unpack;
	uint32_t smr, s2cr, cbar, sctlr, match, streamIndex, cbOffset;
	bool pair;
};
static OverlayRoute gRoute = {};
static uint32_t gOverlayMode = 0U;
static bool gVigEligible;
static uint64_t gVigDeadline;

/* Offsets from SSPP common for DMA0/1. Program only on activation/update.
 * No access to disabled SSPPs during teardown, no W1C/status registers.
 * dpu_hw_sspp_v13.c REC0, dpu_hw_util.c SSPP_CMN_*_LUT. */
static constexpr uint16_t kDmaRegs[] = {
	0x10, 0x28, 0x2c, 0x30, 0x34, 0x38,
	0x1000, 0x1004, 0x1008, 0x1014, 0x1018, 0x101c, 0x1020,
	0x1024, 0x1028, 0x1040, 0x1044, 0x104c, 0x1050, 0x1054, 0x1058,
	0x105c, 0x1060, 0x1078
};
static constexpr unsigned kDmaWords = sizeof(kDmaRegs) / sizeof(kDmaRegs[0]);
/* dpu_hw_ctl.c fetch_tbl: DMA0/1 = bits 0/1, VIG0/1 = 16/17.
 * FLUSH uses a different bit layout: DMA0/1=11/12, LM0/1=6/7, CTL=17. */
static_assert((3U << BALDUR_DPU_DMA_FLUSH_SHIFT) == 0x1800U &&
              (BALDUR_DPU_FLUSH_CTL | BALDUR_DPU_FLUSH_LM01) == 0x200C0U, "DPU13 flush");
struct OverlayState {
	IOLock *lock;
	bool shared, failed, lower;
	uint32_t stage, mask, touched;
	uint32_t blend[2][3], below[2][3];
	baldur_dpu_overlay_rect rect[2];
	uint32_t stride, iova, latches;
	const char *status;
};
static OverlayState gOv = {};

constexpr uint32_t kSmmuUserExtDp     = 1U << 0;
constexpr uint32_t kSmmuUserIntLayers = 1U << 1;

struct MultiLayerState {
	IOLock *lock = nullptr;
	uint32_t mode = 0U;           /* 0=off, 4=CORE-only, 5=allow INT2 */
	uint32_t enabled = 1U;        /* runtime sysctl hw.baldur_dpu_layers_en (0|1) */
	bool     ready = false;       /* topology clean at boot */
	bool     probed = false;      /* startup transparent probe ran */
	bool     failed = false;
	bool     shared = false;
	bool     dma01Ready = false;
	bool     dma4Ready = false;
	bool     int2Ready = false;
	bool     vigInBg = false;
	bool     shifted = false;
	uint32_t baseOrig = 0U;       /* ABL VIG0/1 stage index (e.g. 5) */
	uint32_t baseStage = 0U;      /* <= 7 */
	uint32_t extraStage0 = 0U;    /* first extra layer stage index */
	uint32_t activePipeMask = 0U; /* CTL FETCH/PIPE_ACTIVE bits for active extra pipes */
	uint32_t activeIdMask = 0U;   /* 1U << sspp_id for currently staged pipes */
	uint32_t touchedMask = 0U;
	uint32_t clkForcedMask = 0U;  /* 1U << sspp_id for pipes with CLK_CTRL forced on */
	IOBufferMemoryDescriptor *heldScratch = nullptr;
	uint32_t savedClk[BALDUR_SSPP_COUNT] = {};
	bool     savedValid = false;
	uint32_t savedBlend[2][BALDUR_DPU_LM_STAGES][3] = {};
	struct baldur_dpu_scene_plan cur = {};
	uint64_t presents = 0ULL;
	uint64_t fastFlips = 0ULL;
	uint64_t noopSkips = 0ULL;
	uint64_t disables = 0ULL;
	uint64_t latches = 0ULL;
	uint32_t maxSeen = 0U;
	const char *status = "off";
};
static MultiLayerState gLayers = {};

bool mdssClocksAlive(void);
bool panelAwake(void);
bool tlbInvalidate(uintptr_t cbVa);

/* The ABL may use each LM independently, or send both VIGs through a
 * source-split pair. Mirror that exact topology. Do not infer the route
 * from dimensions alone. Only a single inherited layer is eligible. */
const char *overlayPlan(uint32_t scanout, const baldur_dpu_ctl_regs *ctls)
{
	const auto &r = gRoute;
	if (scanout != 1U || !r.pair || gDpu.panel != BALDUR_SPLASH_FB_PA ||
	    gDpu.width != BALDUR_PANEL_WIDTH || gDpu.height != BALDUR_PANEL_HEIGHT ||
	    gDpu.stride != BALDUR_PANEL_STRIDE) {
		return "base";
	}
	if (gDpu.ctlIdx < 0 || r.pipes != BALDUR_DPU_FETCH_VIG01_MASK || r.mixers != 3U ||
	    ctls[gDpu.ctlIdx].fetch_active != r.pipes || ctls[gDpu.ctlIdx].intf_active != 6U ||
	    (r.otherPipes & (r.pipes | 3U)) || (r.otherMixers & 3U)) {
		return "ctl";
	}
	/* ARM SMMU v2: bypass stream, or S1_TRANS_S2_BYPASS with M=0.
	 * The splash reservation alone cannot prove these slots are mapped. */
	const uint32_t type = (r.s2cr >> 16) & 3U;
	if (r.match != 1U || (type != 1U && !(type == 0U && ((r.cbar >> 16) & 3U) == 1U &&
	                                      !(r.sctlr & 1U)))) {
		return "smmu";
	}
	const bool base = r.bg[0] != BALDUR_DPU_LM_EMPTY;
	gOv.shared = r.dst[1] == BALDUR_PANEL_LINK_WIDTH;
	/* The Kaanapali mixer in dpu_hw_catalog.c has eleven blend stages at +40..+220.
	 * FG_SRC_SEL is +4 within each stage. ABL need not start at stage 0. */
	const uint32_t used = r.used[0];
	if (r.used[1] != used || (used & (used - 1U)) || (base == (used != 0U))) {
		return "stages";
	}
	const unsigned next = used ? (unsigned)__builtin_ctz(used) + 1U : 0U;
	gOv.lower = next == BALDUR_DPU_LM_STAGES;
	gOv.stage = BALDUR_DPU_LM_STAGE0 + (next - (unsigned)gOv.lower) * BALDUR_DPU_LM_STAGE_STEP;
	const uint32_t size = (BALDUR_PANEL_HEIGHT << 16) | BALDUR_PANEL_LINK_WIDTH;
	for (unsigned i = 0; i < 2; ++i) {
		const uint32_t vig = gOv.shared ? 0x4140U : (0xC040U | i);
		if (r.size[i] != size || r.dst[i] != (gOv.shared ? i * BALDUR_PANEL_LINK_WIDTH : 0U) ||
		    r.bg[i] != (base ? vig : BALDUR_DPU_LM_EMPTY) ||
		    (!base && r.src[i] != vig) ||
		    (r.fmt[i] & ~0x100U) != 0x236ffU || r.unpack != 0x03020001U) {
			return "mix";
		}
	}
	return nullptr;
}

/* DPU 13 uses LM selectors, not the legacy CTL_LAYERn. Take the snapshot
 * under the existing SMMU lock, before any possible context switch. */
void sampleOverlay(const baldur_dpu_ctl_regs *ctls, bool pair,
                   const uint32_t *smrs, const uint32_t *s2crs, uint32_t scan,
                   const uint32_t *sctlrs, uint32_t ncb, uint32_t cbBase, uint32_t scanout)
{
	uint32_t mode = 0;
	if (!PE_parse_boot_argn("dpu-overlay", &mode, sizeof(mode)) || mode < 1U || mode > 5U) {
		return;
	}
	uint32_t layersMode = 0U;
	if (mode == 1U) {
		/* R160b: daily dpu-overlay=1 auto-enables full 4-layer hardware compositing via SMMU Zone 2
		 * (probes DMA0/1, DMA4, and INT2 VIG2/3+DMA5 when int2_gdsc BIT(31)==1; auto-degrades cleanly;
		 * DP-coexistent, zero conflict with 0xFDF00000). Rollback: dpu-layers=4 (CORE) or dpu-layers=0. */
		layersMode = 5U;
		(void)PE_parse_boot_argn("dpu-layers", &layersMode, sizeof(layersMode));
		if (layersMode != 4U && layersMode != 5U) {
			layersMode = 0U;
		}
	} else if (mode == 4U || mode == 5U) {
		layersMode = mode;
	}
	/* Mode 3 opts in to the legacy GOP cursor contract (2-layer splash). */
	if (mode == 3U) mode = 2U;
	(void)mapMmio(gDpu.dispCc, BALDUR_DISPCC_PA, BALDUR_DISPCC_SIZE);
	(void)mapMmio(gDpu.gccDispAhb, BALDUR_GCC_PA + 0x27000ULL, 0x1000ULL);
	if (mdssClocksAlive()) {
		gDpu.int2Gdsc = rd(gDpu.dispCc.va, BALDUR_DPU_DISPCC_INT2_GDSCR);
	}
	auto &r = gRoute;
	r.pair = pair;
	const uintptr_t b = gDpu.mdss.va;
	for (unsigned c = 0; c < BALDUR_DPU_CTL_COUNT; ++c) {
		const uint32_t co = BALDUR_DPU_CTL_BASE + c * BALDUR_DPU_CTL_STEP;
		const uint32_t p = rd(b, co + BALDUR_DPU_CTL_PIPE_ACTIVE);
		const uint32_t l = rd(b, co + BALDUR_DPU_CTL_LAYER_ACTIVE);
		if ((int)c == gDpu.ctlIdx) {
			r.pipes = p;
			r.mixers = l;
		} else {
			r.otherPipes |= p | ctls[c].fetch_active;
			r.otherMixers |= l;
		}
	}
	for (unsigned i = 0; i < 2; ++i) {
		const uint32_t lm = BALDUR_DPU_LM0 + i * BALDUR_DPU_LM_STEP;
		const uint32_t fg = lm + BALDUR_DPU_LM_STAGE0 + BALDUR_DPU_LM_SRC;
		r.size[i] = rd(b, lm + BALDUR_DPU_LM_SIZE);
		r.bg[i] = rd(b, lm + BALDUR_DPU_LM_BG);
		for (unsigned j = 0; j < BALDUR_DPU_LM_STAGES; ++j) {
			const uint32_t src = rd(b, fg + j * BALDUR_DPU_LM_STAGE_STEP);
			if (src != BALDUR_DPU_LM_EMPTY) {
				r.used[i] |= 1U << j;
				r.src[i] = src;
			}
		}
		r.dst[i] = rd(b, kVigRec0[i] + BALDUR_DPU_REC_OUT_XY);
		r.fmt[i] = rd(b, kVigRec0[i]);
	}
	r.unpack = rd(b, kVigRec0[0] + 4U);
	/* Unlike direct_start, record explicit stream bypass as well. */
	for (unsigned i = 0; i < scan; ++i) {
		const uint32_t s = smrs[i];
		if ((s >> 31) && !((s ^ BALDUR_DPU_SMMU_SID) & ~(s >> 16) & 0x7FFFU)) {
			r.match++;
			r.smr = s;
			r.streamIndex = i;
			r.s2cr = s2crs[i];
			const uint32_t bank = r.s2cr & 0xFFU;
			if (!(r.s2cr & (3U << 16)) && bank < ncb) {
				r.sctlr = sctlrs[bank];
				r.cbOffset = cbBase + 0x1000U * bank;
				r.cbar = rd(gDpu.smmu.va, 0x1000U + 4U * bank);
			}
		}
	}
	const char *why = overlayPlan(scanout, ctls);
	if (!why && mode == 2U) {
		gOv.lock = IOLockAlloc();
		if (!gOv.lock) {
			why = "lock";
		}
	}
	if (!why && layersMode >= 4U) {
		const uint32_t extraOtherMask = (1U << 4) | (1U << 5) | (1U << 18) | (1U << 19);
		if ((r.otherPipes & extraOtherMask) != 0U) {
			gLayers.status = "other-pipes";
		} else {
			gLayers.lock = IOLockAlloc();
			if (!gLayers.lock) {
				gLayers.status = "lock";
			} else {
				gLayers.mode   = layersMode;
				gLayers.shared = gOv.shared;
				gLayers.vigInBg = (r.bg[0] != BALDUR_DPU_LM_EMPTY);
				if (gLayers.vigInBg) {
					gLayers.baseOrig    = 0U;
					gLayers.baseStage   = 0U;
					gLayers.extraStage0 = 0U;
					gLayers.shifted     = false;
				} else {
					gLayers.baseOrig    = (unsigned)__builtin_ctz(r.used[0]);
					gLayers.baseStage   = gLayers.baseOrig <= (BALDUR_DPU_LM_STAGES - 4U)
					                          ? gLayers.baseOrig
					                          : (BALDUR_DPU_LM_STAGES - 4U);
					gLayers.extraStage0 = gLayers.baseStage + 1U;
					gLayers.shifted     = (gLayers.baseStage != gLayers.baseOrig);
				}
				gLayers.ready  = true;
				gLayers.status = "census-ok";
			}
		}
	} else if (layersMode >= 4U) {
		gLayers.status = why;
	}
	gOv.status = why ? why : (gOv.lower ? "top" : (gOv.shared ? "split" : "local"));
	__atomic_store_n(&gOverlayMode, mode, __ATOMIC_RELEASE);
}

/* SM8850P QSMMU-v500: strictly CB_TLBIASID (0x610) + CB_TLBSYNC (0x7F0)=1. NEVER CB_TLBIALL (0x618)! */
bool tlbInvalidate(uintptr_t cbVa)
{
	if (!cbVa) {
		return false;
	}
	wr(cbVa, BALDUR_DPU_SMMU_CB_TLBIASID, BALDUR_DPU_SMMU_ASID);
	wr(cbVa, BALDUR_DPU_SMMU_CB_TLBSYNC, 1U);
	for (int i = 0; i < 1000; ++i) {
		if (!(rd(cbVa, BALDUR_DPU_SMMU_CB_TLBSTATUS) & 1U)) return true;
		IODelay(10);
	}
	return !(rd(cbVa, BALDUR_DPU_SMMU_CB_TLBSTATUS) & 1U);
}

void writePipesAndFlush(uint32_t iova, uint32_t stride)
{
	for (unsigned p = 0U; p < 2U; ++p) {
		const uint32_t r = kVigRec0[p];
		wr(gDpu.mdss.va, r + BALDUR_DPU_REC_ADDR, iova);
		const uint32_t cur_str = rd(gDpu.mdss.va, r + BALDUR_DPU_REC_STRIDE);
		if ((cur_str & 0xFFFFU) != (stride & 0xFFFFU)) {
			wr(gDpu.mdss.va, r + BALDUR_DPU_REC_STRIDE, (cur_str & ~0xFFFFU) | (stride & 0xFFFFU));
		}
	}
	wr(gDpu.mdss.va, gDpu.ctlOff + BALDUR_DPU_CTL_FLUSH, gDpu.flushMask);
	if (gDpu.needCtlStart) {
		wr(gDpu.mdss.va, gDpu.ctlOff + BALDUR_DPU_CTL_START, 1U);
	}
}

bool waitFlushClear(uint32_t mask, int maxLoops500Us)
{
	for (int i = 0; i < maxLoops500Us; ++i) {
		if ((rd(gDpu.mdss.va, gDpu.ctlOff + BALDUR_DPU_CTL_FLUSH) & mask) == 0U) {
			return true;
		}
		IODelay(500);
	}
	return (rd(gDpu.mdss.va, gDpu.ctlOff + BALDUR_DPU_CTL_FLUSH) & mask) == 0U;
}

static uint32_t dmaBase(unsigned i)
{
	return BALDUR_DPU_DMA0 + i * BALDUR_DPU_DMA_STEP;
}

static uint32_t lmStage(unsigned i)
{
	return BALDUR_DPU_LM0 + i * BALDUR_DPU_LM_STEP + gOv.stage;
}

/* Linux dpu_hw_lm.c _set_staged_sspp: each byte is type:rect:id.
 * In a shared pair both mixers see the same left-to-right source list. */
static uint32_t overlaySel(unsigned i, uint32_t mask)
{
	if (!mask) {
		return BALDUR_DPU_LM_EMPTY;
	}
	if (gOv.shared) {
		return mask == 3U ? 0x0100U : (mask == 1U ? 0xC000U : 0xC001U);
	}
	return (mask & (1U << i)) ? 0xC000U | i : BALDUR_DPU_LM_EMPTY;
}

/* This path is exclusive with direct scanout. Ownership is checked again
 * before touching shadow registers; live VIG/DSI programming is never changed. */
static const char *overlayCheck()
{
	const auto &r = gRoute;
	const uintptr_t b = gDpu.mdss.va, s = gDpu.smmu.va;
	const uint32_t co = gDpu.ctlOff, pipes = r.pipes | gOv.mask;
	if (gDpu.live || __atomic_load_n(&gIrq.sleeping, __ATOMIC_ACQUIRE)) {
		return "power";
	}
	const uint32_t flMask = __atomic_load_n(&gDpu.dfpsCommitBusy, __ATOMIC_ACQUIRE)
	    ? ~BALDUR_DPU_FLUSH_INTF_SUMMARY : ~0U;
	if ((rd(b, co + BALDUR_DPU_CTL_FLUSH) & flMask) != 0U ||
	    rd(b, co + BALDUR_DPU_CTL_PIPE_ACTIVE) != pipes ||
	    rd(b, co + BALDUR_DPU_CTL_FETCH_ACTIVE) != pipes ||
	    rd(b, co + BALDUR_DPU_CTL_LAYER_ACTIVE) != r.mixers ||
	    rd(b, co + BALDUR_DPU_CTL_INTF_ACTIVE) != 6U) {
		return "ctl";
	}
	if (__atomic_load_n(&gDpu.extSmmuLive, __ATOMIC_ACQUIRE)) {
		const uint32_t expS2cr = baldur_dpu_smmu_s2cr_for_bank(gDpu.oldS2cr, gDpu.newBank);
		if (rd(s, 0x800U + 4U * r.streamIndex) != r.smr ||
		    rd(s, 0xC00U + 4U * r.streamIndex) != expS2cr ||
		    !gDpu.cbVa || (rd(gDpu.cbVa, 0x00U) & 1U) == 0U ||
		    (rd(gDpu.cbVa, 0x58U) & BALDUR_DPU_SMMU_FSR_FAULT) != 0U) {
			return "smmu";
		}
	} else if (rd(s, 0x800U + 4U * r.streamIndex) != r.smr ||
	           rd(s, 0xC00U + 4U * r.streamIndex) != r.s2cr ||
	           (r.cbOffset && ((rd(s, r.cbOffset) & 1U) ||
	                           rd(s, 0x1000U + 4U * (r.s2cr & 0xFFU)) != r.cbar))) {
		return "smmu";
	}
	for (unsigned i = 0; i < 2; ++i) {
		const uint32_t lm = BALDUR_DPU_LM0 + i * BALDUR_DPU_LM_STEP;
		const uint32_t vig = kVigRec0[i];
		if (rd(b, lm + BALDUR_DPU_LM_SIZE) != r.size[i] || rd(b, lm + BALDUR_DPU_LM_BG) != r.bg[i] ||
		    rd(b, vig + BALDUR_DPU_REC_ADDR) != gDpu.panel ||
		    rd(b, vig + BALDUR_DPU_REC_OUT_SIZE) != r.size[i] ||
		    rd(b, vig + BALDUR_DPU_REC_OUT_XY) != r.dst[i] ||
		    rd(b, vig + 4U) != r.unpack) {
			return "base";
		}
		const uint32_t used = (gOv.mask && gOv.lower) ? r.used[i] >> 1 : r.used[i];
		for (unsigned j = 0; j < BALDUR_DPU_LM_STAGES; ++j) {
			const uint32_t off = BALDUR_DPU_LM_STAGE0 + j * BALDUR_DPU_LM_STAGE_STEP;
			uint32_t expect = (used & (1U << j)) ? r.src[i] : BALDUR_DPU_LM_EMPTY;
			if (gOv.mask && off == gOv.stage) {
				expect = overlaySel(i, gOv.mask);
			}
			if (rd(b, lm + off + BALDUR_DPU_LM_SRC) != expect) {
				return "lm";
			}
		}
	}
	for (unsigned c = 0; c < BALDUR_DPU_CTL_COUNT; ++c) {
		const uint32_t ctl = BALDUR_DPU_CTL_BASE + c * BALDUR_DPU_CTL_STEP;
		if (ctl != co && (((rd(b, ctl + BALDUR_DPU_CTL_PIPE_ACTIVE) |
		                   rd(b, ctl + BALDUR_DPU_CTL_FETCH_ACTIVE)) & (r.pipes | 3U)) ||
		                  (rd(b, ctl + BALDUR_DPU_CTL_LAYER_ACTIVE) & r.mixers))) {
			return "owned";
		}
	}
	return nullptr;
}

static void saveOverlay()
{
	for (unsigned i = 0; i < 2; ++i) {
		for (unsigned k = 0; k < 3; ++k) {
			const uint32_t off = lmStage(i) + 4U * k;
			gOv.blend[i][k] = rd(gDpu.mdss.va, off);
			if (gOv.lower) {
				gOv.below[i][k] = rd(gDpu.mdss.va, off - BALDUR_DPU_LM_STAGE_STEP);
			}
		}
	}
}

/* dpu_hw_sspp.c dpu_hw_setup_format_impl: tight, interleaved little-endian
 * ARGB8888, SRCC3_EN on. Use the active linear VIG's QoS LUT and CDP like
 * IcelandDpuDirect's Kaanapali DMA scanout. No scaler, multirect or UBWC. */
static void setupDma(unsigned i, const baldur_dpu_overlay &p, const baldur_dpu_overlay_rect &rect)
{
	const uintptr_t b = gDpu.mdss.va;
	const uint32_t vig = kVigRec0[i] - BALDUR_DPU_DMA_REC0;
	const uint32_t values[] = {
		0U, rd(b, vig + 0x28U), rd(b, vig + 0x2CU), rd(b, vig + 0x30U),
		rd(b, vig + 0x34U), rd(b, vig + 0x38U),
		0x237FFU, 0x03020001U, 1U << 31, rect.size, rect.src, rect.size, rect.dst,
		0U, 0U, 0U, 0U, p.iova, 0U, 0U, 0U, p.stride, 0U, rd(b, kVigRec0[i] + 0x78U)
	};
	static_assert(sizeof(values) == kDmaWords * sizeof(uint32_t), "DMA register/value mismatch");
	for (unsigned k = 0; k < kDmaWords; ++k) {
		wr(b, dmaBase(i) + kDmaRegs[k], values[k]);
	}
}

/* One CTL for the split panel. A retired FLUSH and the master counter alone
 * cannot tell us whether the other link is still fetching the old slot. */
static bool commitOverlay(uint32_t dma, bool route, uint32_t expected)
{
	const uintptr_t b = gDpu.mdss.va;
	const uint32_t co = gDpu.ctlOff;
	const uint32_t left = BALDUR_DPU_INTF1_BASE + BALDUR_DPU_INTF_FRAME_COUNT;
	const uint32_t right = BALDUR_DPU_INTF2_BASE + BALDUR_DPU_INTF_FRAME_COUNT;
	uint32_t bits = dma << BALDUR_DPU_DMA_FLUSH_SHIFT;
	if (route) {
		const uint32_t pipes = gRoute.pipes | gOv.mask;
		wr(b, co + BALDUR_DPU_CTL_FETCH_ACTIVE, pipes);
		wr(b, co + BALDUR_DPU_CTL_PIPE_ACTIVE, pipes);
		bits |= BALDUR_DPU_FLUSH_CTL | BALDUR_DPU_FLUSH_LM01;
	}
	wr(b, co + BALDUR_DPU_CTL_FLUSH, bits);
	const uint32_t f0 = rd(b, left), f1 = rd(b, right);
	uint32_t d0 = 0, d1 = 0, pending = bits, current[2] = {};
	bool ok = false;
	for (unsigned t = 0; t < 45U; ++t) {
		IOSleep(1);
		if (__atomic_load_n(&gIrq.sleeping, __ATOMIC_ACQUIRE)) {
			break;
		}
		pending = rd(b, co + BALDUR_DPU_CTL_FLUSH) & bits;
		d0 = rd(b, left) - f0;
		d1 = rd(b, right) - f1;
		if (pending || !d0 || !d1) continue;
		/* Disabled SSPPs may be clock-gated. On detach only check the
		 * inherited mixers and CTL in restoreOverlay(), never DMA MMIO. */
		if (dma && (rd(b, co + BALDUR_DPU_CTL_PIPE_ACTIVE) != (gRoute.pipes | dma) ||
		            rd(b, co + BALDUR_DPU_CTL_FETCH_ACTIVE) != (gRoute.pipes | dma))) break;
		ok = true;
		for (unsigned i = 0; i < 2; ++i) {
			if (!(dma & (1U << i))) continue;
			current[i] = rd(b, dmaBase(i) + BALDUR_DPU_DMA_REC0 + BALDUR_DPU_REC_CURRENT_ADDR);
			if (current[i] != expected) ok = false;
		}
		if (ok) break;
	}
	if (ok && dma) ++gOv.latches;
	if (!ok || !dma || gOv.latches <= 12U || !(gOv.latches % 120U))
		baldur_boot_log("BALDUR GopDisplay: plane2 %s mask=%x want=%x current=%x/%x steps=%u/%u pending=%x\n",
		                ok ? (dma ? "latch" : "unstage") : "incomplete", dma, expected,
		                current[0], current[1], d0, d1, pending);
	return ok;
}

static const char *restoreOverlay()
{
	const uintptr_t b = gDpu.mdss.va;
	if (const char *why = overlayCheck()) {
		return why;
	}
	if (gOv.mask) {
		for (unsigned i = 0; i < 2; ++i) {
			for (unsigned k = 0; k < 3; ++k) {
				const uint32_t off = lmStage(i) + 4U * k;
				wr(b, off, gOv.blend[i][k]);
				if (gOv.lower) {
					wr(b, off - BALDUR_DPU_LM_STAGE_STEP, gOv.below[i][k]);
				}
			}
		}
		gOv.mask = 0U;
	}
	/* R33: VIGs remain on stage 5, only stage 6 and the CTL change.
	 * Wait for the shared flush and check the complete original route.
	 * Both DMA blocks are now idle. Do not touch either block again. */
	if (!commitOverlay(0U, true, 0U)) {
		return "wait";
	}
	if (const char *why = overlayCheck()) {
		return why;
	}
	for (unsigned i = 0; i < 2; ++i) {
		for (unsigned k = 0; k < 3; ++k) {
			const uint32_t off = lmStage(i) + 4U * k;
			if (rd(b, off) != gOv.blend[i][k] ||
			    (gOv.lower && rd(b, off - BALDUR_DPU_LM_STAGE_STEP) != gOv.below[i][k])) {
				return "blend";
			}
		}
	}
	gOv.touched = 0U;
	return nullptr;
}

static bool dropOverlay()
{
	if (!gOv.touched) {
		return true;
	}
	const uint64_t start = mach_absolute_time();
	baldur_boot_log("BALDUR GopDisplay: plane2 drop mask=%x stage=%x t=%llu\n",
	                gOv.mask, gOv.stage, (unsigned long long)start);
	const char *why = restoreOverlay();
	baldur_boot_log("BALDUR GopDisplay: plane2 drop %s dt=%uus\n", why ? why : "verified",
	                baldur_dpu_ticks_to_us(mach_absolute_time() - start, gIrq.ticksPerSec));
	return !why;
}

static bool overlayReadyLocked()
{
	return !gOv.failed && (gOv.mask || !gOv.touched) &&
	       !native_external_display_active && !overlayCheck();
}

static const char *presentOverlay(const baldur_dpu_overlay *p)
{
	baldur_dpu_overlay_rect rect[2] = {};
	const uint32_t mask = baldur_dpu_split_overlay(p, gOv.shared, rect);
	if (!mask || (gOv.mask && p->iova == gOv.iova)) {
		return "buffer";
	}
	if (!overlayReadyLocked()) {
		return "busy";
	}
	if (!gOv.mask) {
		saveOverlay();
	}
	const bool route = mask != gOv.mask;
	const bool flip = !route && gOv.stride == p->stride &&
	                  !memcmp(rect, gOv.rect, sizeof(rect));
	const uintptr_t b = gDpu.mdss.va;
	for (unsigned i = 0; i < 2; ++i) {
		if (mask & (1U << i)) {
			if (flip) {
				wr(b, dmaBase(i) + BALDUR_DPU_DMA_REC0 + BALDUR_DPU_REC_ADDR, p->iova);
			} else {
				setupDma(i, *p, rect[i]);
			}
		}
		if (route) {
			/* With a lone VIG on stage 10, move its three live blend
			 * words down into empty stage 9 in the same shadow commit.
			 * Never move or modify the VIG SSPP or its framebuffer. */
			if (gOv.lower && !gOv.mask) {
				for (unsigned k = 0; k < 3; ++k) {
					wr(b, lmStage(i) - BALDUR_DPU_LM_STAGE_STEP + 4U * k, gOv.blend[i][k]);
				}
			}
			/* dpu_crtc.c PREMULTI with opaque plane alpha, dpu_hw_lm.c
			 * v12 color3: FG=1, BG=1-FG.a, ten-bit constant alpha. */
			wr(b, lmStage(i), (1U << 30) | (2U << 8) | (1U << 10));
			wr(b, lmStage(i) + 8U, 0x03FF0000U);
			wr(b, lmStage(i) + BALDUR_DPU_LM_SRC, overlaySel(i, mask));
		}
	}
	gOv.mask = mask;
	gOv.touched |= mask;
	const char *why = commitOverlay(mask, route, p->iova) ? (route ? overlayCheck() : nullptr) : "wait";
	if (why) {
		gOv.failed = true;
		baldur_boot_log("BALDUR GopDisplay: plane2 attach %s mask=%x\n", why, mask);
		return dropOverlay() ? why : "pending";
	}
	memcpy(gOv.rect, rect, sizeof(rect));
	gOv.stride = p->stride;
	gOv.iova = p->iova;
	return nullptr;
}

/* ---- R160 Multi-Layer (up to 4 layers) Hardware Compositor on CTL0 / LM0+LM1 ---- */
static uint32_t
lmStageAddr(unsigned lmIdx, unsigned stageIdx)
{
	return BALDUR_DPU_LM0 + lmIdx * BALDUR_DPU_LM_STEP +
	       BALDUR_DPU_LM_STAGE0 + stageIdx * BALDUR_DPU_LM_STAGE_STEP;
}

static const char *
layersCheckLocked(bool requireSmmu)
{
	const auto &r = gRoute;
	const uintptr_t b = gDpu.mdss.va, s = gDpu.smmu.va;
	const uint32_t co = gDpu.ctlOff;
	const uint32_t pipes = r.pipes | gLayers.activePipeMask;
	if (gDpu.live || __atomic_load_n(&gIrq.sleeping, __ATOMIC_ACQUIRE) ||
	    !panelAwake() || !mdssClocksAlive()) {
		return "power";
	}
	if ((gLayers.activePipeMask & BALDUR_DPU_DP_PIPE_MASK) != 0U) {
		return "dp-iso";
	}
	const uint32_t flMask = __atomic_load_n(&gDpu.dfpsCommitBusy, __ATOMIC_ACQUIRE)
	    ? ~BALDUR_DPU_FLUSH_INTF_SUMMARY : ~0U;
	if ((rd(b, co + BALDUR_DPU_CTL_FLUSH) & flMask) != 0U ||
	    rd(b, co + BALDUR_DPU_CTL_PIPE_ACTIVE) != pipes ||
	    rd(b, co + BALDUR_DPU_CTL_FETCH_ACTIVE) != pipes ||
	    rd(b, co + BALDUR_DPU_CTL_LAYER_ACTIVE) != r.mixers ||
	    rd(b, co + BALDUR_DPU_CTL_INTF_ACTIVE) != 6U) {
		return "ctl";
	}
	if (__atomic_load_n(&gDpu.extSmmuLive, __ATOMIC_ACQUIRE)) {
		const uint32_t expS2cr = baldur_dpu_smmu_s2cr_for_bank(gDpu.oldS2cr, gDpu.newBank);
		if (rd(s, 0x800U + 4U * r.streamIndex) != r.smr ||
		    rd(s, 0xC00U + 4U * r.streamIndex) != expS2cr ||
		    !gDpu.cbVa || (rd(gDpu.cbVa, 0x00U) & 1U) == 0U ||
		    (rd(gDpu.cbVa, 0x58U) & BALDUR_DPU_SMMU_FSR_FAULT) != 0U) {
			return "smmu";
		}
	} else {
		if (requireSmmu) return "no-smmu";
		if (rd(s, 0x800U + 4U * r.streamIndex) != r.smr ||
		    rd(s, 0xC00U + 4U * r.streamIndex) != r.s2cr ||
		    (r.cbOffset && ((rd(s, r.cbOffset) & 1U) ||
		                    rd(s, 0x1000U + 4U * (r.s2cr & 0xFFU)) != r.cbar))) {
			return "smmu";
		}
	}
	for (unsigned i = 0; i < 2; ++i) {
		const uint32_t lm = BALDUR_DPU_LM0 + i * BALDUR_DPU_LM_STEP;
		const uint32_t vig = kVigRec0[i];
		if (rd(b, lm + BALDUR_DPU_LM_SIZE) != r.size[i] ||
		    rd(b, lm + BALDUR_DPU_LM_BG) != r.bg[i] ||
		    rd(b, vig + BALDUR_DPU_REC_ADDR) != gDpu.panel ||
		    rd(b, vig + BALDUR_DPU_REC_OUT_SIZE) != r.size[i] ||
		    rd(b, vig + BALDUR_DPU_REC_OUT_XY) != r.dst[i] ||
		    rd(b, vig + 4U) != r.unpack) {
			return "base";
		}
		for (unsigned j = 0; j < BALDUR_DPU_LM_STAGES; ++j) {
			uint32_t expect = BALDUR_DPU_LM_EMPTY;
			if (!gLayers.vigInBg) {
				const uint32_t vigStage = (gLayers.activePipeMask && gLayers.shifted)
				                              ? gLayers.baseStage : gLayers.baseOrig;
				if (j == vigStage) expect = r.src[i];
			}
			if (gLayers.activePipeMask &&
			    j >= gLayers.extraStage0 && j < gLayers.extraStage0 + BALDUR_DPU_MAX_EXTRA_LAYERS) {
				expect = gLayers.cur.extra[j - gLayers.extraStage0].lm_sel[i];
			}
			if (rd(b, lmStageAddr(i, j) + BALDUR_DPU_LM_SRC) != expect) {
				return "lm";
			}
		}
	}
	/* Allow CTL1 to own External DP pipes (DMA2/3) and LM4/5 simultaneously! */
	const uint32_t ownCheck = r.pipes | gLayers.activePipeMask;
	for (unsigned c = 0; c < BALDUR_DPU_CTL_COUNT; ++c) {
		const uint32_t ctl = BALDUR_DPU_CTL_BASE + c * BALDUR_DPU_CTL_STEP;
		if (ctl != co && (((rd(b, ctl + BALDUR_DPU_CTL_PIPE_ACTIVE) |
		                   rd(b, ctl + BALDUR_DPU_CTL_FETCH_ACTIVE)) & ownCheck) ||
		                  (rd(b, ctl + BALDUR_DPU_CTL_LAYER_ACTIVE) & r.mixers))) {
			return "owned";
		}
	}
	return nullptr;
}

static bool
panelReadyWithLayers(void)
{
	if (!gLayers.lock) return !overlayCheck();
	IOLockLock(gLayers.lock);
	const bool ok = !gLayers.failed && !layersCheckLocked(false);
	IOLockUnlock(gLayers.lock);
	return ok;
}

static void
saveLayersStagesLocked(void)
{
	if (gLayers.savedValid) return;
	const uintptr_t b = gDpu.mdss.va;
	for (unsigned i = 0; i < 2; ++i) {
		for (unsigned j = 0; j < BALDUR_DPU_LM_STAGES; ++j) {
			const uint32_t off = lmStageAddr(i, j);
			for (unsigned k = 0; k < 3; ++k) {
				gLayers.savedBlend[i][j][k] = rd(b, off + 4U * k);
			}
		}
	}
	gLayers.savedValid = true;
}

static bool
ssppClockEnableLocked(uint8_t pid)
{
	if (pid >= BALDUR_SSPP_COUNT || pid == BALDUR_SSPP_DMA0 || pid == BALDUR_SSPP_DMA1) {
		return true;
	}
	if ((gLayers.clkForcedMask & (1U << pid)) != 0U) {
		return true;
	}
	const uintptr_t b = gDpu.mdss.va;
	const uint32_t base = baldur_dpu_sspp_mdss_base(pid);
	if (!base) return false;
	const uint32_t cur = rd(b, base + BALDUR_DPU_SSPP_CMN_CLK_CTRL);
	if (cur == 0xFFFFFFFFU) {
		return false;
	}
	gLayers.savedClk[pid] = cur;
	wr(b, base + BALDUR_DPU_SSPP_CMN_CLK_CTRL, cur | 1U);
	if (rd(b, base + BALDUR_DPU_SSPP_CMN_CLK_CTRL) != (cur | 1U)) {
		wr(b, base + BALDUR_DPU_SSPP_CMN_CLK_CTRL, cur);
		return false;
	}
	gLayers.clkForcedMask |= (1U << pid);
	return true;
}

static bool
int2Powered(void)
{
	if (!panelAwake() || !mdssClocksAlive() || !gDpu.dispCc.va) return false;
	const uint32_t v = rd(gDpu.dispCc.va, BALDUR_DPU_DISPCC_INT2_GDSCR);
	return v != ~0U && (v & (1U << 31)) != 0U;
}

static void
ssppClockRestoreRetiredLocked(uint32_t retiredIds)
{
	const uintptr_t b = gDpu.mdss.va;
	for (uint8_t pid = 0; pid < BALDUR_SSPP_COUNT; ++pid) {
		if (!(retiredIds & (1U << pid)) || !(gLayers.clkForcedMask & (1U << pid))) continue;
		if (baldur_dpu_sspp_needs_int2(pid) && !int2Powered()) {
			gLayers.clkForcedMask &= ~(1U << pid);
			continue;
		}
		const uint32_t base = baldur_dpu_sspp_mdss_base(pid);
		if (base) {
			wr(b, base + BALDUR_DPU_SSPP_CMN_CLK_CTRL, gLayers.savedClk[pid]);
		}
		gLayers.clkForcedMask &= ~(1U << pid);
	}
}

static void
setupSsppLocked(uint8_t pid, uint8_t lmSide, uint32_t iova, uint32_t stride,
                const baldur_dpu_overlay_rect &rect, bool opaqueRgb)
{
	const uintptr_t b = gDpu.mdss.va;
	const uint32_t base = baldur_dpu_sspp_mdss_base(pid);
	const uint32_t vigSide = lmSide < 2U ? lmSide : 0U;
	const uint32_t vig = kVigRec0[vigSide] - BALDUR_DPU_DMA_REC0;
	const uint32_t fmt = opaqueRgb ? 0x236FFU : 0x237FFU;
	const uint32_t values[] = {
		0U, rd(b, vig + 0x28U), rd(b, vig + 0x2CU), rd(b, vig + 0x30U),
		rd(b, vig + 0x34U), rd(b, vig + 0x38U),
		fmt, 0x03020001U, 1U << 31, rect.size, rect.src, rect.size, rect.dst,
		0U, 0U, 0U, 0U, iova, 0U, 0U, 0U, stride, 0U, rd(b, kVigRec0[vigSide] + 0x78U)
	};
	static_assert(sizeof(values) == kDmaWords * sizeof(uint32_t), "SSPP register/value mismatch");
	for (unsigned k = 0; k < kDmaWords; ++k) {
		wr(b, base + kDmaRegs[k], values[k]);
	}
}

static bool
commitLayersLocked(const struct baldur_dpu_scene_plan *plan, uint32_t flushBits, bool route)
{
	const uintptr_t b = gDpu.mdss.va;
	const uint32_t co = gDpu.ctlOff;
	const uint32_t left = BALDUR_DPU_INTF1_BASE + BALDUR_DPU_INTF_FRAME_COUNT;
	const uint32_t right = BALDUR_DPU_INTF2_BASE + BALDUR_DPU_INTF_FRAME_COUNT;
	const uint32_t newPipes = gRoute.pipes | (plan ? plan->active_pipe_mask : 0U);
	uint32_t bits = flushBits;
	if (route) {
		wr(b, co + BALDUR_DPU_CTL_FETCH_ACTIVE, newPipes);
		wr(b, co + BALDUR_DPU_CTL_PIPE_ACTIVE, newPipes);
		bits |= BALDUR_DPU_FLUSH_CTL | BALDUR_DPU_FLUSH_LM01;
	}
	if (!bits) return true;
	wr(b, co + BALDUR_DPU_CTL_FLUSH, bits);
	const uint32_t f0 = rd(b, left), f1 = rd(b, right);
	uint32_t d0 = 0, d1 = 0, pending = bits;
	bool ok = false;
	for (unsigned t = 0; t < 45U; ++t) {
		IOSleep(1);
		if (__atomic_load_n(&gIrq.sleeping, __ATOMIC_ACQUIRE) || !mdssClocksAlive()) {
			break;
		}
		if (plan && plan->used_int2 && !int2Powered()) {
			break;
		}
		if (gDpu.cbVa && (rd(gDpu.cbVa, 0x58U) & BALDUR_DPU_SMMU_FSR_FAULT) != 0U) {
			break;
		}
		pending = rd(b, co + BALDUR_DPU_CTL_FLUSH) & bits;
		d0 = rd(b, left) - f0;
		d1 = rd(b, right) - f1;
		if (pending || !d0 || !d1) continue;
		if (rd(b, co + BALDUR_DPU_CTL_PIPE_ACTIVE) != newPipes ||
		    rd(b, co + BALDUR_DPU_CTL_FETCH_ACTIVE) != newPipes) {
			break;
		}
		ok = true;
		if (plan && plan->active_pipe_mask) {
			for (unsigned e = 0; e < BALDUR_DPU_MAX_EXTRA_LAYERS && ok; ++e) {
				const auto &lp = plan->extra[e];
				for (unsigned p = 0; p < lp.pipe_count; ++p) {
					const uint32_t pbase = baldur_dpu_sspp_mdss_base(lp.pipe[p]);
					const uint32_t curAddr = rd(b, pbase + BALDUR_DPU_SSPP_REC0 + BALDUR_DPU_REC_CURRENT_ADDR);
					if (curAddr != lp.iova) {
						ok = false;
						break;
					}
				}
			}
		}
		if (ok) break;
	}
	if (ok && plan && plan->active_pipe_mask) {
		++gLayers.latches;
	}
	if (!ok || !plan || !plan->active_pipe_mask || gLayers.latches <= 8U || !(gLayers.latches % 240U)) {
		baldur_boot_log("baldur-dpu: layers %s mask=%x n=%u steps=%u/%u pending=%x\r\n",
		                ok ? ((plan && plan->active_pipe_mask) ? "latch" : "unstage") : "incomplete",
		                plan ? plan->active_pipe_mask : 0U,
		                plan ? (unsigned)plan->extra_count : 0U,
		                d0, d1, pending);
	}
	return ok;
}

static bool
dropLayersLocked(void)
{
	if (!gLayers.touchedMask && !gLayers.activePipeMask) {
		return true;
	}
	const uintptr_t b = gDpu.mdss.va;
	const uint32_t prevIds = gLayers.activeIdMask;
	const uint32_t epoch = baldur_dpu_panel_epoch();
	if (!epoch || gDpu.live || !mdssClocksAlive() || __atomic_load_n(&gIrq.sleeping, __ATOMIC_ACQUIRE)) {
		return false;
	}
	for (unsigned n = 0U; ; ++n) {
		if (epoch != baldur_dpu_panel_epoch() || !mdssClocksAlive()) return false;
		if ((rd(b, gDpu.ctlOff + BALDUR_DPU_CTL_FLUSH) & ~BALDUR_DPU_FLUSH_INTF_SUMMARY) == 0U) break;
		if (n == 12U) {
			gLayers.status = "drop-busy";
			return false;
		}
		IOSleep(1);
	}
	const unsigned firstStage = gLayers.shifted ? gLayers.baseStage : gLayers.extraStage0;
	const unsigned endStage = gLayers.extraStage0 + BALDUR_DPU_MAX_EXTRA_LAYERS;
	if (gLayers.savedValid && endStage <= BALDUR_DPU_LM_STAGES) {
		for (unsigned i = 0; i < 2; ++i) {
			for (unsigned j = firstStage; j < endStage; ++j) {
				const uint32_t off = lmStageAddr(i, j);
				for (unsigned k = 0; k < 3; ++k) {
					wr(b, off + 4U * k, gLayers.savedBlend[i][j][k]);
				}
			}
		}
	}
	struct baldur_dpu_scene_plan emptyPlan = {};
	for (unsigned e = 0; e < BALDUR_DPU_MAX_EXTRA_LAYERS; ++e) {
		emptyPlan.extra[e].pipe[0] = BALDUR_SSPP_NONE;
		emptyPlan.extra[e].pipe[1] = BALDUR_SSPP_NONE;
		emptyPlan.extra[e].lm_sel[0] = BALDUR_DPU_LM_EMPTY;
		emptyPlan.extra[e].lm_sel[1] = BALDUR_DPU_LM_EMPTY;
	}
	const bool ok = commitLayersLocked(&emptyPlan, 0U, true);
	if (ok) {
		gLayers.activePipeMask = 0U;
		gLayers.activeIdMask = 0U;
		gLayers.cur = emptyPlan;
		ssppClockRestoreRetiredLocked(prevIds | gLayers.clkForcedMask);
		const char *why = layersCheckLocked(false);
		if (!why) {
			if (auto *buf = gLayers.heldScratch) {
				baldur_dpu_int_slot_unmap(0U, 0U);
				gLayers.heldScratch = nullptr;
				buf->complete(kIODirectionInOut);
				buf->release();
			}
			gLayers.touchedMask = 0U;
			gLayers.savedValid = false;
			gLayers.disables++;
			gLayers.status = "idle";
			return true;
		}
		gLayers.status = why;
		return false;
	}
	gLayers.status = "drop-wait";
	return false;
}

static const char *
presentLayersLocked(const struct baldur_dpu_layer_req *layers, unsigned count,
                    bool allowDma4, bool allowInt2)
{
	if (!gLayers.ready || gLayers.failed) {
		return "not-ready";
	}
	struct baldur_dpu_scene_plan plan = {};
	if (!baldur_dpu_plan_layers(layers, count, gLayers.shared, allowDma4, allowInt2, &plan)) {
		return "plan";
	}
	if (plan.extra_count == 0U) {
		return dropLayersLocked() ? nullptr : "drop";
	}
	if (const char *why = layersCheckLocked(true)) {
		return why;
	}
	if (plan.used_int2 && !int2Powered()) {
		return "int2-off";
	}
	if (!gLayers.activePipeMask) {
		saveLayersStagesLocked();
	}

	uint32_t newIdMask = 0U;
	for (unsigned e = 0; e < BALDUR_DPU_MAX_EXTRA_LAYERS; ++e) {
		for (unsigned p = 0; p < plan.extra[e].pipe_count; ++p) {
			newIdMask |= (1U << plan.extra[e].pipe[p]);
		}
	}
	const uint32_t newlyAddedIds = newIdMask & ~gLayers.activeIdMask;
	const uint32_t retiredIds    = gLayers.activeIdMask & ~newIdMask;
	for (uint8_t pid = 0; pid < BALDUR_SSPP_COUNT; ++pid) {
		if ((newlyAddedIds & (1U << pid)) != 0U) {
			if (!ssppClockEnableLocked(pid)) {
				ssppClockRestoreRetiredLocked(newlyAddedIds);
				return "clk";
			}
		}
	}

	bool route = (plan.active_pipe_mask != gLayers.activePipeMask);
	for (unsigned e = 0; e < BALDUR_DPU_MAX_EXTRA_LAYERS && !route; ++e) {
		if (plan.extra[e].lm_sel[0] != gLayers.cur.extra[e].lm_sel[0] ||
		    plan.extra[e].lm_sel[1] != gLayers.cur.extra[e].lm_sel[1] ||
		    plan.extra[e].lm_op     != gLayers.cur.extra[e].lm_op     ||
		    plan.extra[e].lm_alpha  != gLayers.cur.extra[e].lm_alpha) {
			route = true;
		}
	}

	const uintptr_t b = gDpu.mdss.va;
	uint32_t flushBits = 0U;
	bool anyFullSetup = false;
	for (unsigned e = 0; e < BALDUR_DPU_MAX_EXTRA_LAYERS; ++e) {
		const auto &np = plan.extra[e];
		const auto &op = gLayers.cur.extra[e];
		for (unsigned p = 0; p < np.pipe_count; ++p) {
			const uint8_t pid = np.pipe[p];
			const bool samePipe = !route && (e < BALDUR_DPU_MAX_EXTRA_LAYERS) &&
			                      (p < op.pipe_count) && (op.pipe[p] == pid) &&
			                      (op.lm_side[p] == np.lm_side[p]) &&
			                      (op.opaque_rgb == np.opaque_rgb) &&
			                      (op.stride == np.stride) &&
			                      op.rect[p].size == np.rect[p].size &&
			                      op.rect[p].src == np.rect[p].src &&
			                      (e == 0U || op.rect[p].dst == np.rect[p].dst);
			if (samePipe) {
				const uint32_t pbase = baldur_dpu_sspp_mdss_base(pid);
				if (op.rect[p].dst != np.rect[p].dst) {
					wr(b, pbase + BALDUR_DPU_SSPP_REC0 + BALDUR_DPU_REC_OUT_XY, np.rect[p].dst);
					flushBits |= baldur_dpu_sspp_flush_bit(pid);
				}
				if (op.iova != np.iova) {
					wr(b, pbase + BALDUR_DPU_SSPP_REC0 + BALDUR_DPU_REC_ADDR, np.iova);
					flushBits |= baldur_dpu_sspp_flush_bit(pid);
				}
			} else {
				setupSsppLocked(pid, np.lm_side[p], np.iova, np.stride, np.rect[p], np.opaque_rgb != 0U);
				flushBits |= baldur_dpu_sspp_flush_bit(pid);
				anyFullSetup = true;
			}
		}
	}

	if (!route && flushBits == 0U) {
		gLayers.noopSkips++;
		return nullptr;
	}

	if (route) {
		for (unsigned i = 0; i < 2; ++i) {
			if (!gLayers.activePipeMask && gLayers.shifted && !gLayers.vigInBg) {
				const uint32_t dstOff = lmStageAddr(i, gLayers.baseStage);
				for (unsigned k = 0; k < 3; ++k) {
					wr(b, dstOff + 4U * k, gLayers.savedBlend[i][gLayers.baseOrig][k]);
				}
			}
			for (unsigned e = 0; e < BALDUR_DPU_MAX_EXTRA_LAYERS; ++e) {
				const uint32_t sOff = lmStageAddr(i, gLayers.extraStage0 + e);
				wr(b, sOff + 0U, plan.extra[e].lm_op);
				wr(b, sOff + 8U, plan.extra[e].lm_alpha);
				wr(b, sOff + BALDUR_DPU_LM_SRC, plan.extra[e].lm_sel[i]);
			}
		}
	}

	gLayers.activePipeMask = plan.active_pipe_mask;
	gLayers.activeIdMask   = newIdMask;
	gLayers.touchedMask   |= plan.active_pipe_mask;
	gLayers.cur            = plan;

	const bool latched = commitLayersLocked(&plan, flushBits, route);
	if (!latched) {
		gLayers.failed = true;
		baldur_boot_log("baldur-dpu: layers attach failed mask=%x -> rollback\r\n", plan.active_pipe_mask);
		(void)dropLayersLocked();
		return "wait";
	}
	if (retiredIds) {
		ssppClockRestoreRetiredLocked(retiredIds);
	}
	if (route) {
		if (const char *why = layersCheckLocked(true)) {
			gLayers.failed = true;
			baldur_boot_log("baldur-dpu: layers post-check %s -> rollback\r\n", why);
			(void)dropLayersLocked();
			return why;
		}
	}
	gLayers.presents++;
	if (!route && !anyFullSetup) gLayers.fastFlips++;
	if ((uint32_t)plan.extra_count + 1U > gLayers.maxSeen) {
		gLayers.maxSeen = (uint32_t)plan.extra_count + 1U;
	}
	gLayers.status = "active";
	return nullptr;
}

void bankBackLocked(void)
{
	if (gDpu.smmu.va) {
		wr(gDpu.smmu.va, 0xC00U + 4U * gDpu.smrIdx, gDpu.oldS2cr);
	}
	if (gDpu.cbVa) {
		wr(gDpu.cbVa, 0x00U, 0U);
		if (!tlbInvalidate(gDpu.cbVa))
			baldur_boot_log("baldur-dpu: CB%u TLB sync timeout on teardown\r\n", gDpu.newBank);
		wr(gDpu.cbVa, 0x58U, rd(gDpu.cbVa, 0x58U));
	}
	baldur_apps_smmu_release_cb(gDpu.newBank, BALDUR_SMMU_OWNER_DPU);
}

void bankBack(void)
{
	if (baldur_apps_smmu_lock() == 0) {
		bankBackLocked();
		baldur_apps_smmu_unlock();
	}
}

bool probeFlushMode(uint32_t *lastFlushOut)
{
	wr(gDpu.mdss.va, gDpu.ctlOff + BALDUR_DPU_CTL_FLUSH, BALDUR_DPU_FLUSH_VIG01);
	if (waitFlushClear(BALDUR_DPU_FLUSH_VIG01, 50)) {
		gDpu.flushMask = BALDUR_DPU_FLUSH_VIG01;
		gDpu.needCtlStart = false;
		if (lastFlushOut) {
			*lastFlushOut = rd(gDpu.mdss.va, gDpu.ctlOff + BALDUR_DPU_CTL_FLUSH);
		}
		return true;
	}
	wr(gDpu.mdss.va, gDpu.ctlOff + BALDUR_DPU_CTL_FLUSH, BALDUR_DPU_FLUSH_VIG01_CTL);
	if (waitFlushClear(BALDUR_DPU_FLUSH_VIG01, 50)) {
		gDpu.flushMask = BALDUR_DPU_FLUSH_VIG01_CTL;
		gDpu.needCtlStart = false;
		if (lastFlushOut) {
			*lastFlushOut = rd(gDpu.mdss.va, gDpu.ctlOff + BALDUR_DPU_CTL_FLUSH);
		}
		return true;
	}
	wr(gDpu.mdss.va, gDpu.ctlOff + BALDUR_DPU_CTL_START, 1U);
	if (waitFlushClear(BALDUR_DPU_FLUSH_VIG01, 50)) {
		gDpu.flushMask = BALDUR_DPU_FLUSH_VIG01;
		gDpu.needCtlStart = true;
		if (lastFlushOut) {
			*lastFlushOut = rd(gDpu.mdss.va, gDpu.ctlOff + BALDUR_DPU_CTL_FLUSH);
		}
		return true;
	}
	if (lastFlushOut) {
		*lastFlushOut = rd(gDpu.mdss.va, gDpu.ctlOff + BALDUR_DPU_CTL_FLUSH);
	}
	return false;
}

void sanitizeStrayDsi(uintptr_t dsiVa, unsigned idx)
{
	if (!dsiVa) {
		return;
	}
	const uint32_t before = rd(dsiVa, BALDUR_DSI_INT_CTRL_OFF);
	wr(dsiVa, BALDUR_DSI_ERR_INT_MASK0_OFF, 0xFFFFFFFFU);
	wr(dsiVa, BALDUR_DSI_INT_CTRL_OFF, BALDUR_DSI_INT_CTRL_W1C_MASK);
	wr(dsiVa, BALDUR_DSI_INT_CTRL_OFF, 0U);
	const uint32_t after = rd(dsiVa, BALDUR_DSI_INT_CTRL_OFF);
	baldur_boot_log("baldur-dpu: sanitized DSI%u INT_CTRL 0x%x->0x%x\r\n", idx, before, after);
}

void sanitizeMdssIrqs(uintptr_t mdssVa)
{
	const uint32_t initMdssSt = rd(mdssVa, BALDUR_DPU_MDSS_HW_INTR_STATUS);
	wr(mdssVa, BALDUR_DPU_MDP_INTR_EN, 0U);
	wr(mdssVa, BALDUR_DPU_MDP_INTR2_EN, 0U);
	wr(mdssVa, BALDUR_DPU_MDP_HIST_INTR_EN, 0U);
	for (uint32_t i = 0U; i < BALDUR_DPU_INTF_COUNT; ++i) {
		const uint32_t io = BALDUR_DPU_INTF_BASE + i * BALDUR_DPU_INTF_STEP;
		wr(mdssVa, io + BALDUR_DPU_INTF_INTR_EN, 0U);
	}
	wr(mdssVa, BALDUR_DPU_INTF1_TEAR_INTR_EN, 0U);
	wr(mdssVa, BALDUR_DPU_INTF2_TEAR_INTR_EN, 0U);

	wr(mdssVa, BALDUR_DPU_MDP_INTR_CLEAR, 0xFFFFFFFFU);
	wr(mdssVa, BALDUR_DPU_MDP_INTR2_CLEAR, 0xFFFFFFFFU);
	wr(mdssVa, BALDUR_DPU_MDP_HIST_INTR_CLEAR, 0xFFFFFFFFU);
	for (uint32_t i = 0U; i < BALDUR_DPU_INTF_COUNT; ++i) {
		const uint32_t io = BALDUR_DPU_INTF_BASE + i * BALDUR_DPU_INTF_STEP;
		wr(mdssVa, io + BALDUR_DPU_INTF_INTR_CLEAR, 0xFFFFFFFFU);
	}
	wr(mdssVa, BALDUR_DPU_INTF1_TEAR_INTR_CLR, 0xFFFFFFFFU);
	wr(mdssVa, BALDUR_DPU_INTF2_TEAR_INTR_CLR, 0xFFFFFFFFU);

	if ((initMdssSt & BALDUR_DPU_MDSS_HW_INTR_DSI0) != 0U && mapMmio(gDpu.dsi[0], BALDUR_DSI0_PA, BALDUR_DSI_SIZE)) {
		sanitizeStrayDsi(gDpu.dsi[0].va, 0U);
	}
	if ((initMdssSt & BALDUR_DPU_MDSS_HW_INTR_DSI1) != 0U && mapMmio(gDpu.dsi[1], BALDUR_DSI1_PA, BALDUR_DSI_SIZE)) {
		sanitizeStrayDsi(gDpu.dsi[1].va, 1U);
	}
}

static uint32_t gIrqAttachState = 0U; /* 0=idle, 1=initing, 2=ready, 3=failed */

bool mdssClocksAlive(void)
{
	const uintptr_t cc = __atomic_load_n(&gDpu.dispCc.va, __ATOMIC_ACQUIRE);
	if (!cc) {
		return false;
	}
	const uintptr_t gcc = __atomic_load_n(&gDpu.gccDispAhb.va, __ATOMIC_ACQUIRE);
	if (gcc) {
		const uint32_t disp = rd(gcc, 0x004U);
		if ((disp & (1U << 31)) != 0U && (disp & 3U) != 3U) {
			return false;
		}
	}
	const uint32_t gdsc = rd(cc, 0x9000U);
	const uint32_t ahb  = rd(cc, 0x80C4U);
	const uint32_t mdp  = rd(cc, 0x8010U);
	return (gdsc & (1U << 31)) != 0U && ((ahb | mdp) & (1U << 31)) == 0U;
}

void updateMdssIrqMaskLocked(void)
{
	if (!gDpu.mdss.va || gIrq.spiAttached == 0U) {
		return;
	}
	uint32_t mask = 0U;
	if (__atomic_load_n(&gIrq.sleeping, __ATOMIC_ACQUIRE) == 0U &&
	    __atomic_load_n(&gIrq.stats.storm_tripped, __ATOMIC_ACQUIRE) == 0U) {
		if (__atomic_load_n(&gIrq.intWanted, __ATOMIC_ACQUIRE) != 0U ||
		    __atomic_load_n(&gIrq.paceCb, __ATOMIC_ACQUIRE) != nullptr ||
		    __atomic_load_n(&gIrq.paceHoldVbls, __ATOMIC_ACQUIRE) != 0U) {
			mask |= BALDUR_DPU_IRQ_INTF1_VSYNC;
		}
		if (__atomic_load_n(&gIrq.dfpsWatch, __ATOMIC_ACQUIRE) != 0U) {
			mask |= (BALDUR_DPU_IRQ_INTF1_VSYNC |
			         BALDUR_DPU_IRQ_INTF1_UNDERRUN |
			         BALDUR_DPU_IRQ_INTF2_UNDERRUN);
		}
		if (__atomic_load_n(&gIrq.extOwnedByDp, __ATOMIC_ACQUIRE) != 0U) {
			mask |= BALDUR_DPU_IRQ_INTF0_VSYNC;
		} else if (__atomic_load_n(&gIrq.extWanted, __ATOMIC_ACQUIRE) != 0U) {
			mask |= (BALDUR_DPU_IRQ_INTF0_VSYNC | BALDUR_DPU_IRQ_INTF0_UNDERRUN);
		}
	}
	if (mask == 0U && armcpu_spi_mask) {
		(void)armcpu_spi_mask(BALDUR_DPU_MDSS_INTID, true);
	}
	if (!mdssClocksAlive()) {
		if (mask == 0U) gIrq.intf1Armed = false;
		return;
	}
	/* A temporary panel vote must not acknowledge a pending DP event. */
	const uint32_t added = mask & ~rd(gDpu.mdss.va, BALDUR_DPU_MDP_INTR_EN);
	if (added != 0U) {
		wr(gDpu.mdss.va, BALDUR_DPU_MDP_INTR_CLEAR, added);
	}
	// A temporary vote can leave INTF1 unobserved for many frames even
	// while the display remains awake. Do not count that gap as jitter.
	if (added & BALDUR_DPU_IRQ_INTF1_VSYNC)
		__atomic_add_fetch(&gIrq.panelIrqRun, 1U, __ATOMIC_RELEASE);
	wr(gDpu.mdss.va, BALDUR_DPU_MDP_INTR_EN, mask);
	gIrq.intf1Armed = (mask & BALDUR_DPU_IRQ_INTF1_VSYNC) != 0U;
	if (mask != 0U && armcpu_spi_mask) {
		(void)armcpu_spi_mask(BALDUR_DPU_MDSS_INTID, false);
	}
}

void paceDisarmWorker(thread_call_param_t, thread_call_param_t)
{
	if (!gIrq.lock || __atomic_load_n(&gIrq.spiAttached, __ATOMIC_ACQUIRE) == 0U) {
		return;
	}
	IOLockLock(gIrq.lock);
	updateMdssIrqMaskLocked();
	IOLockUnlock(gIrq.lock);
}

// The ISR alone publishes timestamps. Power and mask updates only
// advance the tag, never clear a timestamp under a lock the ISR lacks.
uint64_t panelIrqTag()
{
	const uint32_t run = __atomic_load_n(&gIrq.panelIrqRun, __ATOMIC_ACQUIRE);
	const uint32_t epoch = baldur_dpu_panel_epoch();
	return epoch ? (uint64_t(epoch) << 32) | run : 0ULL;
}

/* Primary GICv3 SPI 83 (INTID 115) video-mode ISR: O(1), zero locks, zero allocs, zero IOLog. */
void baldurMdssVsyncIsr(void *)
{
	__atomic_fetch_add(&gIrq.isrActive, 1U, __ATOMIC_ACQ_REL);
	const uintptr_t mdssVa = gDpu.mdss.va;
	const bool asleep = __atomic_load_n(&gIrq.sleeping, __ATOMIC_ACQUIRE) != 0U;
	const bool tripped = __atomic_load_n(&gIrq.stats.storm_tripped, __ATOMIC_ACQUIRE) != 0U;
	if (!mdssVa || asleep || tripped || !mdssClocksAlive()) {
		if (armcpu_spi_mask) {
			(void)armcpu_spi_mask(BALDUR_DPU_MDSS_INTID, true);
		}
		if (mdssVa && !asleep && tripped && mdssClocksAlive()) {
			wr(mdssVa, BALDUR_DPU_MDP_INTR_EN, 0U);
		}
		__atomic_fetch_sub(&gIrq.isrActive, 1U, __ATOMIC_RELEASE);
		return;
	}

	const uint64_t tag = panelIrqTag();
	const uint32_t en = rd(mdssVa, BALDUR_DPU_MDP_INTR_EN);
	const uint32_t st = rd(mdssVa, BALDUR_DPU_MDP_INTR_STATUS);
	const uint32_t handled = st & en;
	// Piggyback on the existing raw-status test before W1C. Do not arm
	// additional IRQs. Sticky bits can coalesce and the SPI can be masked.
	constexpr uint32_t anyUr = BALDUR_DPU_IRQ_INTF0_UNDERRUN |
	    BALDUR_DPU_IRQ_INTF1_UNDERRUN | BALDUR_DPU_IRQ_INTF2_UNDERRUN;
	if (__builtin_expect((st & anyUr) != 0U, 0)) {
		if (st & BALDUR_DPU_IRQ_INTF0_UNDERRUN)
			__atomic_fetch_add(&gIrq.dpRawUnderruns, 1U, __ATOMIC_RELAXED);
		if (st & BALDUR_DPU_IRQ_INTF1_UNDERRUN)
			__atomic_fetch_add(&gIrq.panelRawUr[0], 1U, __ATOMIC_RELAXED);
		if (st & BALDUR_DPU_IRQ_INTF2_UNDERRUN)
			__atomic_fetch_add(&gIrq.panelRawUr[1], 1U, __ATOMIC_RELAXED);
	}
	if (st != 0U) {
		wr(mdssVa, BALDUR_DPU_MDP_INTR_CLEAR, st);
	}

	if (handled != 0U) {
		const uint64_t absNow  = mach_absolute_time();
		const uint64_t contNow = mach_continuous_time();
		gIrq.stats.spurious_streak = 0U;

		if ((handled & BALDUR_DPU_IRQ_INTF1_VSYNC) != 0U) {
			const uint64_t previous = __atomic_load_n(&gIrq.stats.last_abs, __ATOMIC_RELAXED);
			const bool valid = tag && tag == panelIrqTag();
			if (valid && tag == __atomic_load_n(&gIrq.lastPanelTag, __ATOMIC_RELAXED) &&
			    previous && absNow >= previous) {
				const uint32_t dtUs = baldur_dpu_ticks_to_us(absNow - previous, gIrq.ticksPerSec);
				gIrq.stats.dt_last_us = dtUs;
				if (gIrq.stats.dt_samples == 0U || dtUs < gIrq.stats.dt_min_us) {
					gIrq.stats.dt_min_us = dtUs;
				}
				if (gIrq.stats.dt_samples == 0U || dtUs > gIrq.stats.dt_max_us) {
					gIrq.stats.dt_max_us = dtUs;
				}
				gIrq.stats.dt_samples++;
			} else {
				gIrq.stats.dt_last_us = 0U;
			}
			if (valid) {
				__atomic_store_n(&gIrq.stats.last_abs, absNow, __ATOMIC_RELEASE);
				__atomic_store_n(&gIrq.lastPanelTag, tag, __ATOMIC_RELEASE);
			}
			gIrq.stats.last_cont  = contNow;
			gIrq.stats.last_frame = rd(mdssVa, BALDUR_DPU_INTF1_BASE + BALDUR_DPU_INTF_FRAME_COUNT);
			gIrq.stats.count++;
			void (*cb)(void *) = __atomic_load_n(&gIrq.intCb, __ATOMIC_ACQUIRE);
			if (cb && __atomic_load_n(&gIrq.intWanted, __ATOMIC_ACQUIRE)) {
				cb(__atomic_load_n(&gIrq.intCtx, __ATOMIC_ACQUIRE));
			}
			void (*pace)(void) = __atomic_load_n(&gIrq.paceCb, __ATOMIC_ACQUIRE);
			if (pace) {
				pace();
			} else {
				uint32_t hold = __atomic_load_n(&gIrq.paceHoldVbls, __ATOMIC_ACQUIRE);
				while (hold > 0U) {
					if (__atomic_compare_exchange_n(&gIrq.paceHoldVbls, &hold, hold - 1U,
					                                false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
						if (hold == 1U && gIrq.paceDisarmCall &&
						    !__atomic_load_n(&gIrq.intWanted, __ATOMIC_ACQUIRE)) {
							(void)thread_call_enter(gIrq.paceDisarmCall);
						}
						break;
					}
				}
			}
		}

		if ((handled & BALDUR_DPU_IRQ_INTF0_UNDERRUN) != 0U) {
			__atomic_fetch_add(&gIrq.extUnderrunCount, 1U, __ATOMIC_RELAXED);
		}
		if ((handled & BALDUR_DPU_IRQ_INTF0_VSYNC) != 0U) {
			__atomic_store_n(&gIrq.extLastAbs, absNow, __ATOMIC_RELEASE);
			__atomic_fetch_add(&gIrq.extVblankCount, 1U, __ATOMIC_RELAXED);
			if (__atomic_load_n(&gIrq.extOwnedByDp, __ATOMIC_ACQUIRE) != 0U) {
				__atomic_fetch_add(&gIrq.extVblSeq, 1U, __ATOMIC_RELEASE);
				thread_wakeup(reinterpret_cast<event_t>(&gIrq.extVblSeq));
			}
			void (*ecb)(uint64_t, uint64_t, void *) = __atomic_load_n(&gIrq.extCb, __ATOMIC_ACQUIRE);
			if (ecb && __atomic_load_n(&gIrq.extWanted, __ATOMIC_ACQUIRE) != 0U) {
				ecb(absNow, contNow, __atomic_load_n(&gIrq.extCtx, __ATOMIC_ACQUIRE));
			}
		}
	} else {
		/* Acknowledge sibling MDSS/MDP2/HIST status bits on shared level-high SPI 83. */
		const uint32_t st2 = rd(mdssVa, BALDUR_DPU_MDP_INTR2_STATUS);
		if (st2 != 0U) {
			wr(mdssVa, BALDUR_DPU_MDP_INTR2_CLEAR, st2);
		}
		const uint32_t sth = rd(mdssVa, BALDUR_DPU_MDP_HIST_INTR_STATUS);
		if (sth != 0U) {
			wr(mdssVa, BALDUR_DPU_MDP_HIST_INTR_CLEAR, sth);
		}
		gIrq.stats.spurious_total++;
		gIrq.stats.spurious_streak++;
		if (gIrq.stats.spurious_streak >= gIrq.stats.storm_limit) {
			__atomic_store_n(&gIrq.stats.storm_tripped, 1U, __ATOMIC_RELEASE);
			wr(mdssVa, BALDUR_DPU_MDP_INTR_EN, 0U);
			wr(mdssVa, BALDUR_DPU_MDP_INTR_CLEAR, 0xFFFFFFFFU);
			if (armcpu_spi_mask) {
				(void)armcpu_spi_mask(BALDUR_DPU_MDSS_INTID, true);
			}
			thread_wakeup(reinterpret_cast<event_t>(&gIrq.extVblSeq));
		}
	}

	__atomic_fetch_sub(&gIrq.isrActive, 1U, __ATOMIC_RELEASE);
}

void ensureVsyncIrqAttached(void)
{
	for (;;) {
		const uint32_t st = __atomic_load_n(&gIrqAttachState, __ATOMIC_ACQUIRE);
		if (st == 2U || st == 3U) {
			return;
		}
		if (st == 0U) {
			uint32_t exp = 0U;
			if (__atomic_compare_exchange_n(&gIrqAttachState, &exp, 1U, false,
			                                __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
				break;
			}
		}
		IODelay(50);
	}
	if (!armcpu_spi_attach || !mapMmio(gDpu.mdss, BALDUR_DPU_MDSS_PA, BALDUR_DPU_MDSS_SIZE)) {
		__atomic_store_n(&gIrqAttachState, 3U, __ATOMIC_RELEASE);
		return;
	}
	(void)mapMmio(gDpu.dispCc, BALDUR_DISPCC_PA, BALDUR_DISPCC_SIZE);
	(void)mapMmio(gDpu.gccDispAhb, BALDUR_GCC_PA + 0x27000ULL, 0x1000ULL);
	if (!gIrq.lock) {
		gIrq.lock = IOLockAlloc();
		if (!gIrq.lock) {
			__atomic_store_n(&gIrqAttachState, 3U, __ATOMIC_RELEASE);
			return;
		}
	}
	if (!gIrq.paceDisarmCall) {
		gIrq.paceDisarmCall = thread_call_allocate(&paceDisarmWorker, nullptr);
	}
	// The ISR records mach_absolute_time, not raw CNTVCT ticks.
	uint64_t freq = 0ULL;
	nanoseconds_to_absolutetime(1000000000ULL, &freq);
	gIrq.ticksPerSec       = freq ? freq : 19200000ULL;
	gIrq.stats.storm_limit = BALDUR_DPU_VSYNC_STORM_LIMIT;

	if (mdssClocksAlive()) {
		sanitizeMdssIrqs(gDpu.mdss.va);
	}

	uint32_t rb = 0U;
	uint64_t router = 0ULL;
	const IOReturn rc = armcpu_spi_attach(BALDUR_DPU_MDSS_INTID, false, &baldurMdssVsyncIsr,
	                                      nullptr, &rb, &router);
	if (rc != kIOReturnSuccess) {
		baldur_boot_log("baldur-dpu: MDSS SPI 83 attach FAILED rc=0x%x\r\n", (unsigned)rc);
		__atomic_store_n(&gIrqAttachState, 3U, __ATOMIC_RELEASE);
		return;
	}
	gIrq.attachRb     = rb;
	gIrq.attachRouter = router;
	__atomic_store_n(&gIrq.spiAttached, 1U, __ATOMIC_RELEASE);
	__atomic_store_n(&gIrq.intReady, 1U, __ATOMIC_RELEASE);

	IOLockLock(gIrq.lock);
	updateMdssIrqMaskLocked();
	IOLockUnlock(gIrq.lock);
	__atomic_store_n(&gIrqAttachState, 2U, __ATOMIC_RELEASE);
	baldur_boot_log("baldur-dpu: video-mode VSync IRQ attached INTID=%u rb=0x%x router=0x%llx\r\n",
	                BALDUR_DPU_MDSS_INTID, rb, (unsigned long long)router);
}

bool panelAwake(void)
{
	return !__atomic_load_n(&gIrq.sleeping, __ATOMIC_ACQUIRE) &&
	       !(__atomic_load_n(&baldur_screen_state, __ATOMIC_ACQUIRE) & 1U);
}

void readDsiTiming(uintptr_t va, struct baldur_dpu_dsi_timing *out)
{
	out->hw_version = rd(va, BALDUR_DSI_HW_VERSION_OFF);
	out->ctrl       = rd(va, BALDUR_DSI_CTRL_OFF);
	out->status     = rd(va, BALDUR_DSI_STATUS_OFF);
	out->fifo_status= rd(va, BALDUR_DSI_FIFO_STATUS_OFF);
	out->video_ctrl = rd(va, BALDUR_DSI_VIDEO_MODE_CTRL_OFF);
	out->data_ctrl  = rd(va, BALDUR_DSI_VIDEO_DATA_CTRL_OFF);
	out->active_h   = rd(va, BALDUR_DSI_ACTIVE_H_OFF);
	out->active_v   = rd(va, BALDUR_DSI_ACTIVE_V_OFF);
	out->total      = rd(va, BALDUR_DSI_TOTAL_OFF);
	out->hsync      = rd(va, BALDUR_DSI_HSYNC_OFF);
	out->vsync_hpos = rd(va, BALDUR_DSI_VSYNC_HPOS_OFF);
	out->vsync_vpos = rd(va, BALDUR_DSI_VSYNC_VPOS_OFF);
	out->db_mode    = rd(va, BALDUR_DSI_TIMING_DB_MODE_OFF);
	out->comp_ctrl  = rd(va, BALDUR_DSI_VIDEO_COMP_CTRL_OFF);
}

void readIntfTiming(uintptr_t mdssVa, uint32_t intfOff, struct baldur_dpu_intf_timing *out)
{
	out->timing_en        = rd(mdssVa, intfOff + BALDUR_DPU_INTF_TIMING_EN);
	out->config           = rd(mdssVa, intfOff + BALDUR_DPU_INTF_CONFIG);
	out->config2          = rd(mdssVa, intfOff + BALDUR_DPU_INTF_CONFIG2);
	out->hsync_ctl        = rd(mdssVa, intfOff + BALDUR_DPU_INTF_HSYNC_CTL);
	out->vsync_period     = rd(mdssVa, intfOff + BALDUR_DPU_INTF_VSYNC_PERIOD_F0);
	out->vsync_pulse      = rd(mdssVa, intfOff + BALDUR_DPU_INTF_VSYNC_PULSE_F0);
	out->disp_v_start     = rd(mdssVa, intfOff + BALDUR_DPU_INTF_DISP_V_START_F0);
	out->disp_v_end       = rd(mdssVa, intfOff + BALDUR_DPU_INTF_DISP_V_END_F0);
	out->act_v_start      = rd(mdssVa, intfOff + BALDUR_DPU_INTF_ACT_V_START_F0);
	out->act_v_end        = rd(mdssVa, intfOff + BALDUR_DPU_INTF_ACT_V_END_F0);
	out->disp_hctl        = rd(mdssVa, intfOff + BALDUR_DPU_INTF_DISP_HCTL);
	out->act_hctl         = rd(mdssVa, intfOff + BALDUR_DPU_INTF_ACT_HCTL);
	out->disp_data_hctl   = rd(mdssVa, intfOff + BALDUR_DPU_INTF_DISP_DATA_HCTL);
	out->act_data_hctl    = rd(mdssVa, intfOff + BALDUR_DPU_INTF_ACT_DATA_HCTL);
	out->hsync_skew       = rd(mdssVa, intfOff + BALDUR_DPU_INTF_HSYNC_SKEW);
	out->polarity_ctl     = rd(mdssVa, intfOff + BALDUR_DPU_INTF_POLARITY_CTL);
	out->prog_fetch_start = rd(mdssVa, intfOff + BALDUR_DPU_INTF_PROG_FETCH_START);
	out->prog_flush_snap  = rd(mdssVa, intfOff + BALDUR_DPU_INTF_PROG_FLUSH_SNAP);
	out->prog_dr_start    = rd(mdssVa, intfOff + BALDUR_DPU_INTF_PROG_DR_START);
	out->avr_control      = rd(mdssVa, intfOff + BALDUR_DPU_INTF_AVR_CONTROL);
}

void setDfpsWatchIrq(bool on)
{
	__atomic_store_n(&gIrq.dfpsWatch, on ? 1U : 0U, __ATOMIC_RELEASE);
	if (gIrq.lock && __atomic_load_n(&gIrq.spiAttached, __ATOMIC_ACQUIRE)) {
		IOLockLock(gIrq.lock);
		updateMdssIrqMaskLocked();
		IOLockUnlock(gIrq.lock);
	}
}

bool waitActiveScanlineWindow(uint32_t lo, uint32_t hi, uint32_t timeoutUs)
{
	const uint64_t t0 = mach_absolute_time();
	for (;;) {
		const uint32_t line = rd(gDpu.mdss.va, BALDUR_DPU_INTF1_BASE + BALDUR_DPU_INTF_LINE_COUNT) & 0xFFFFU;
		if (line >= lo && line <= hi) {
			return true;
		}
		uint64_t dtNs = 0ULL;
		absolutetime_to_nanoseconds(mach_absolute_time() - t0, &dtNs);
		if (dtNs >= (uint64_t)timeoutUs * 1000ULL) {
			return false;
		}
		IODelay(20);
	}
}

/* Stage & trigger an atomic fixed-link-clock dfps_custom update across DSI0/1 + INTF1/2.
 * Caller holds gDpu.dfpsLock (and gLayers.lock if allocated). No IOLock(gIrq.lock) held. */
bool dfpsCommitPlanLocked(const struct baldur_dpu_dfps_plan *p, bool restoreAblRaw)
{
	if (!gDpu.mdss.va || gDpu.ctlIdx < 0 || !gDpu.dsi[0].va || !gDpu.dsi[1].va) {
		return false;
	}
	if (!panelAwake() || !mdssClocksAlive()) {
		return false;
	}
	const uint32_t intfActive = rd(gDpu.mdss.va, gDpu.ctlOff + BALDUR_DPU_CTL_INTF_ACTIVE);
	if (intfActive != ((1U << 1) | (1U << 2))) {
		return false;
	}
	/* Wait for any prior CTL flush to retire before staging timing registers. */
	for (unsigned w = 0U; w < 200U; ++w) {
		if (rd(gDpu.mdss.va, gDpu.ctlOff + BALDUR_DPU_CTL_FLUSH) == 0U) break;
		IODelay(100);
	}
	if (rd(gDpu.mdss.va, gDpu.ctlOff + BALDUR_DPU_CTL_FLUSH) != 0U) {
		return false;
	}
	/* Enter common active scanline window [512..1535] well away from VBlank latch. */
	const bool slowFrame = (__atomic_load_n(&gDpu.liveHz, __ATOMIC_ACQUIRE) <= 30U) ||
	    (!restoreAblRaw && p && p->target_hz <= 30U);
	const uint32_t scanWaitUs = slowFrame ? 80000U : 40000U;
	const unsigned retireMaxMs = slowFrame ? 180U : 120U;
	if (!waitActiveScanlineWindow(512U, 1535U, scanWaitUs)) {
		return false;
	}

	const uint32_t f0_1 = rd(gDpu.mdss.va, BALDUR_DPU_INTF1_BASE + BALDUR_DPU_INTF_FRAME_COUNT);
	const uint32_t f0_2 = rd(gDpu.mdss.va, BALDUR_DPU_INTF2_BASE + BALDUR_DPU_INTF_FRAME_COUNT);
	const uint32_t intfBases[2] = { BALDUR_DPU_INTF1_BASE, BALDUR_DPU_INTF2_BASE };

	/* Phase B: Enable DSI timing double-buffer (master DSI0 first) and stage shadow banks. */
	wr(gDpu.dsi[0].va, BALDUR_DSI_TIMING_DB_MODE_OFF, 1U);
	wr(gDpu.dsi[1].va, BALDUR_DSI_TIMING_DB_MODE_OFF, 1U);

	for (unsigned i = 0U; i < 2U; ++i) {
		if (restoreAblRaw) {
			wr(gDpu.dsi[i].va, BALDUR_DSI_ACTIVE_H_OFF, gDpu.ablDsi[i].active_h);
			wr(gDpu.dsi[i].va, BALDUR_DSI_ACTIVE_V_OFF, gDpu.ablDsi[i].active_v);
			wr(gDpu.dsi[i].va, BALDUR_DSI_TOTAL_OFF,    gDpu.ablDsi[i].total);
		} else {
			wr(gDpu.dsi[i].va, BALDUR_DSI_ACTIVE_H_OFF, p->dsi_active_h);
			wr(gDpu.dsi[i].va, BALDUR_DSI_ACTIVE_V_OFF, p->dsi_active_v);
			wr(gDpu.dsi[i].va, BALDUR_DSI_TOTAL_OFF,    p->dsi_total);
		}
	}

	for (unsigned i = 0U; i < 2U; ++i) {
		const uint32_t ib = intfBases[i];
		if (restoreAblRaw) {
			const auto &a = gDpu.ablIntf[i];
			wr(gDpu.mdss.va, ib + BALDUR_DPU_INTF_HSYNC_CTL,       a.hsync_ctl);
			wr(gDpu.mdss.va, ib + BALDUR_DPU_INTF_VSYNC_PERIOD_F0, a.vsync_period);
			wr(gDpu.mdss.va, ib + BALDUR_DPU_INTF_VSYNC_PULSE_F0,  a.vsync_pulse);
			wr(gDpu.mdss.va, ib + BALDUR_DPU_INTF_DISP_V_START_F0, a.disp_v_start);
			wr(gDpu.mdss.va, ib + BALDUR_DPU_INTF_DISP_V_END_F0,   a.disp_v_end);
			if (a.config & BALDUR_INTF_CFG_ACTIVE_V) {
				wr(gDpu.mdss.va, ib + BALDUR_DPU_INTF_ACT_V_START_F0, a.act_v_start);
				wr(gDpu.mdss.va, ib + BALDUR_DPU_INTF_ACT_V_END_F0,   a.act_v_end);
			}
			wr(gDpu.mdss.va, ib + BALDUR_DPU_INTF_DISP_HCTL, a.disp_hctl);
			if (a.config & BALDUR_INTF_CFG_ACTIVE_H) {
				wr(gDpu.mdss.va, ib + BALDUR_DPU_INTF_ACT_HCTL, a.act_hctl);
			}
			if (a.config2 & (BALDUR_INTF_CFG2_WIDEBUS | BALDUR_INTF_CFG2_DATA_HCTL)) {
				wr(gDpu.mdss.va, ib + BALDUR_DPU_INTF_DISP_DATA_HCTL, a.disp_data_hctl);
				if (a.act_data_hctl != 0U) {
					wr(gDpu.mdss.va, ib + BALDUR_DPU_INTF_ACT_DATA_HCTL, a.act_data_hctl);
				}
			}
			wr(gDpu.mdss.va, ib + BALDUR_DPU_INTF_PROG_FETCH_START, a.prog_fetch_start);
			wr(gDpu.mdss.va, ib + BALDUR_DPU_INTF_PROG_DR_START,    a.prog_dr_start);
			if (a.config & BALDUR_INTF_CFG_FLUSH_SNAPSHOT) {
				wr(gDpu.mdss.va, ib + BALDUR_DPU_INTF_PROG_FLUSH_SNAP, a.prog_flush_snap);
			}
			wr(gDpu.mdss.va, ib + BALDUR_DPU_INTF_CONFIG, a.config);
		} else {
			wr(gDpu.mdss.va, ib + BALDUR_DPU_INTF_HSYNC_CTL,       p->intf_hsync_ctl);
			wr(gDpu.mdss.va, ib + BALDUR_DPU_INTF_VSYNC_PERIOD_F0, p->intf_vsync_period);
			wr(gDpu.mdss.va, ib + BALDUR_DPU_INTF_VSYNC_PULSE_F0,  p->intf_vsync_pulse);
			wr(gDpu.mdss.va, ib + BALDUR_DPU_INTF_DISP_V_START_F0, p->intf_v_start);
			wr(gDpu.mdss.va, ib + BALDUR_DPU_INTF_DISP_V_END_F0,   p->intf_v_end);
			if (p->has_active_v) {
				wr(gDpu.mdss.va, ib + BALDUR_DPU_INTF_ACT_V_START_F0, p->intf_v_start);
				wr(gDpu.mdss.va, ib + BALDUR_DPU_INTF_ACT_V_END_F0,   p->intf_v_end);
			}
			wr(gDpu.mdss.va, ib + BALDUR_DPU_INTF_DISP_HCTL, p->intf_hctl);
			if (p->has_active_h) {
				wr(gDpu.mdss.va, ib + BALDUR_DPU_INTF_ACT_HCTL, p->intf_hctl);
			}
			if (p->has_data_hctl) {
				wr(gDpu.mdss.va, ib + BALDUR_DPU_INTF_DISP_DATA_HCTL, p->intf_data_hctl);
				if (p->has_act_data_hctl) {
					wr(gDpu.mdss.va, ib + BALDUR_DPU_INTF_ACT_DATA_HCTL, p->intf_data_hctl);
				}
			}
			if (p->has_prog_fetch) {
				wr(gDpu.mdss.va, ib + BALDUR_DPU_INTF_PROG_FETCH_START, p->intf_prog_fetch_start);
				wr(gDpu.mdss.va, ib + BALDUR_DPU_INTF_PROG_DR_START,    p->intf_prog_dr_start);
			} else {
				wr(gDpu.mdss.va, ib + BALDUR_DPU_INTF_PROG_FETCH_START, gDpu.ablIntf[i].prog_fetch_start);
				wr(gDpu.mdss.va, ib + BALDUR_DPU_INTF_PROG_DR_START,    gDpu.ablIntf[i].prog_dr_start);
			}
			if (p->has_flush_snap) {
				wr(gDpu.mdss.va, ib + BALDUR_DPU_INTF_PROG_FLUSH_SNAP, p->intf_prog_flush_snap);
			}
			wr(gDpu.mdss.va, ib + BALDUR_DPU_INTF_CONFIG, p->intf_config);
		}
	}

	/* Recheck scanline before firing the 4-write atomic commit in case of preemption. */
	const uint32_t preTrigLine = rd(gDpu.mdss.va, BALDUR_DPU_INTF1_BASE + BALDUR_DPU_INTF_LINE_COUNT) & 0xFFFFU;
	if (preTrigLine < 256U || preTrigLine > 2400U) {
		(void)waitActiveScanlineWindow(512U, 1535U, scanWaitUs);
	}

	/* Phase C: Trigger one shared shadow commit (DSI timing flush + CTL INTF summary flush). */
	__atomic_store_n(&gDpu.dfpsCommitBusy, 1U, __ATOMIC_RELEASE);
	wr(gDpu.dsi[0].va, BALDUR_DSI_TIMING_FLUSH_OFF, 1U);
	wr(gDpu.dsi[1].va, BALDUR_DSI_TIMING_FLUSH_OFF, 1U);
	wr(gDpu.mdss.va, gDpu.ctlOff + BALDUR_DPU_CTL_INTF_FLUSH, intfActive);
	wr(gDpu.mdss.va, gDpu.ctlOff + BALDUR_DPU_CTL_FLUSH, BALDUR_DPU_FLUSH_INTF_SUMMARY);

	/* Wait for CTL_FLUSH retirement AND at least 2 frame advances on both INTF1 + INTF2. */
	bool retired = false;
	for (unsigned w = 0U; w < retireMaxMs; ++w) {
		IOSleep(1);
		if (!panelAwake() || !mdssClocksAlive()) break;
		const uint32_t fl = rd(gDpu.mdss.va, gDpu.ctlOff + BALDUR_DPU_CTL_FLUSH);
		const uint32_t f1 = rd(gDpu.mdss.va, BALDUR_DPU_INTF1_BASE + BALDUR_DPU_INTF_FRAME_COUNT);
		const uint32_t f2 = rd(gDpu.mdss.va, BALDUR_DPU_INTF2_BASE + BALDUR_DPU_INTF_FRAME_COUNT);
		if (fl == 0U && (uint32_t)(f1 - f0_1) >= 2U && (uint32_t)(f2 - f0_2) >= 2U) {
			retired = true;
			break;
		}
	}
	__atomic_store_n(&gDpu.dfpsCommitBusy, 0U, __ATOMIC_RELEASE);

	/* Wait > 1 prog-fetch interval then restore ABL's original DSI DB modes (master first). */
	IODelay(400);
	if (panelAwake() && mdssClocksAlive()) {
		wr(gDpu.dsi[0].va, BALDUR_DSI_TIMING_DB_MODE_OFF, gDpu.ablDsi[0].db_mode);
		wr(gDpu.dsi[1].va, BALDUR_DSI_TIMING_DB_MODE_OFF, gDpu.ablDsi[1].db_mode);
	}
	return retired;
}

void dfpsWatchdogWorker(thread_call_param_t, thread_call_param_t param1)
{
	const uint32_t wantGen = (uint32_t)(uintptr_t)param1;
	if (!gDpu.dfpsLock) return;
	IOLockLock(gDpu.dfpsLock);
	if (!gDpu.dfpsWatchActive || gDpu.dfpsGen != wantGen) {
		IOLockUnlock(gDpu.dfpsLock);
		return;
	}
	gDpu.dfpsWatchActive = false;

	if (!panelAwake() || !mdssClocksAlive() || !gDpu.mdss.va || !gDpu.dsi[0].va || !gDpu.dsi[1].va) {
		snprintf(gDpu.dfpsNote, sizeof(gDpu.dfpsNote), "watch-skip-sleep");
		IOLockUnlock(gDpu.dfpsLock);
		setDfpsWatchIrq(false);
		return;
	}

	const uint64_t nowAbs = mach_absolute_time();
	uint64_t dtNs = 0ULL;
	absolutetime_to_nanoseconds(nowAbs - gDpu.dfpsWatchStartAbs, &dtNs);
	const uint64_t dtUs = dtNs / 1000ULL;
	const uint32_t f1 = rd(gDpu.mdss.va, BALDUR_DPU_INTF1_BASE + BALDUR_DPU_INTF_FRAME_COUNT);
	const uint32_t f2 = rd(gDpu.mdss.va, BALDUR_DPU_INTF2_BASE + BALDUR_DPU_INTF_FRAME_COUNT);
	const uint32_t df1 = f1 - gDpu.dfpsWatchF0[0];
	const uint32_t df2 = f2 - gDpu.dfpsWatchF0[1];
	const uint32_t ur1 = __atomic_load_n(&gIrq.panelRawUr[0], __ATOMIC_RELAXED) - gDpu.dfpsWatchUr0[0];
	const uint32_t ur2 = __atomic_load_n(&gIrq.panelRawUr[1], __ATOMIC_RELAXED) - gDpu.dfpsWatchUr0[1];
	const uint32_t fifo0 = rd(gDpu.dsi[0].va, BALDUR_DSI_FIFO_STATUS_OFF);
	const uint32_t fifo1 = rd(gDpu.dsi[1].va, BALDUR_DSI_FIFO_STATUS_OFF);
	const uint32_t fifoNew = ((fifo0 & ~gDpu.dfpsWatchFifo0[0]) | (fifo1 & ~gDpu.dfpsWatchFifo0[1])) &
	                         BALDUR_DSI_FIFO_VIDEO_ERR_MASK;
	const uint32_t fl = rd(gDpu.mdss.va, gDpu.ctlOff + BALDUR_DPU_CTL_FLUSH);
	const uint32_t mhz = (dtUs >= 50000ULL) ? (uint32_t)(((uint64_t)df1 * 1000000000ULL + dtUs / 2ULL) / dtUs) : 0U;
	gDpu.dfpsMeasuredMHz = mhz;

	const bool ok = baldur_dpu_dfps_watchdog_ok(gDpu.dfpsTargetHz, dtUs, df1, df2, ur1, ur2, fifoNew, fl);
	if (ok) {
		snprintf(gDpu.dfpsNote, sizeof(gDpu.dfpsNote), "ok(df=%u/%u,%u.%03uHz,ur=%u/%u)",
		         df1, df2, mhz / 1000U, mhz % 1000U, ur1, ur2);
		baldur_boot_log("baldur-dpu: dfps verified %uHz meas=%u.%03uHz df=%u/%u ur=%u/%u fifo=%x\r\n",
		                gDpu.dfpsTargetHz, mhz / 1000U, mhz % 1000U, df1, df2, ur1, ur2, fifoNew);
		IOLockUnlock(gDpu.dfpsLock);
		setDfpsWatchIrq(false);
		return;
	}

	/* Auto-rollback to immutable ABL 120 Hz timing image! */
	gDpu.dfpsRollbacks++;
	baldur_boot_log("baldur-dpu: dfps WATCHDOG ROLLBACK target=%uHz df=%u/%u ur=%u/%u fifo=%x fl=%x -> 120Hz\r\n",
	                gDpu.dfpsTargetHz, df1, df2, ur1, ur2, fifoNew, fl);
	if (gLayers.lock) IOLockLock(gLayers.lock);
	const bool rec = dfpsCommitPlanLocked(nullptr, true);
	if (gLayers.lock) IOLockUnlock(gLayers.lock);
	if (rec) {
		gDpu.liveVtotal = BALDUR_PANEL_VTOTAL_120HZ;
		__atomic_store_n(&gDpu.liveHz, 120U, __ATOMIC_RELEASE);
		gDpu.dfpsTargetHz = 120U;
		snprintf(gDpu.dfpsNote, sizeof(gDpu.dfpsNote), "rollback-120(df=%u/%u,ur=%u/%u,f=%x)",
		         df1, df2, ur1, ur2, fifoNew);
	} else {
		snprintf(gDpu.dfpsNote, sizeof(gDpu.dfpsNote), "RECOVERY_FAILED(df=%u/%u,ur=%u/%u,f=%x)",
		         df1, df2, ur1, ur2, fifoNew);
	}
	const uint32_t notifyGen = gDpu.dfpsGen;
	const uint32_t notifyHz  = __atomic_load_n(&gDpu.liveHz, __ATOMIC_ACQUIRE);
	IOLockUnlock(gDpu.dfpsLock);
	setDfpsWatchIrq(false);
	if (rec && baldur_gop_panel_rate_changed) {
		baldur_gop_panel_rate_changed(notifyHz, notifyGen, -1);
	}
}

void capturePanelTiming(void)
{
	if (!gDpu.mdss.va || gDpu.timingCaptured) {
		return;
	}
	(void)mapMmio(gDpu.dispCc, BALDUR_DISPCC_PA, BALDUR_DISPCC_SIZE);
	(void)mapMmio(gDpu.gccDispAhb, BALDUR_GCC_PA + 0x27000ULL, 0x1000ULL);
	if (!mdssClocksAlive()) {
		return;
	}
	if (!mapMmio(gDpu.dsi[0], BALDUR_DSI0_PA, BALDUR_DSI_SIZE) ||
	    !mapMmio(gDpu.dsi[1], BALDUR_DSI1_PA, BALDUR_DSI_SIZE)) {
		return;
	}
	if (!gDpu.dfpsLock) {
		gDpu.dfpsLock = IOLockAlloc();
	}
	if (!gDpu.dfpsWatchCall) {
		gDpu.dfpsWatchCall = thread_call_allocate(&dfpsWatchdogWorker, nullptr);
	}
	readDsiTiming(gDpu.dsi[0].va, &gDpu.ablDsi[0]);
	readDsiTiming(gDpu.dsi[1].va, &gDpu.ablDsi[1]);
	readIntfTiming(gDpu.mdss.va, BALDUR_DPU_INTF1_BASE, &gDpu.ablIntf[0]);
	readIntfTiming(gDpu.mdss.va, BALDUR_DPU_INTF2_BASE, &gDpu.ablIntf[1]);
	gDpu.timingCaptured = true;
	gDpu.timingCalibrated = baldur_dpu_dfps_validate_baseline(
	    gDpu.ablDsi, gDpu.ablIntf, &gDpu.timingW, &gDpu.timingD, &gDpu.timingMismatch);
	snprintf(gDpu.dfpsNote, sizeof(gDpu.dfpsNote), "%s(bad=0x%x)",
	         gDpu.timingCalibrated ? "calibrated" : "uncalibrated", gDpu.timingMismatch);
	baldur_boot_log("baldur-dpu: ABL timing cal=%u bad=0x%x W=%u D=%u dsi0=%x/%x/%x/%x intf1=cfg:%x/%x hs:%x vp:%x vs:%x/%x hc:%x dh:%x pf:%x dr:%x\r\n",
	                (unsigned)gDpu.timingCalibrated, gDpu.timingMismatch, gDpu.timingW, gDpu.timingD,
	                gDpu.ablDsi[0].active_h, gDpu.ablDsi[0].active_v, gDpu.ablDsi[0].total, gDpu.ablDsi[0].hsync,
	                gDpu.ablIntf[0].config, gDpu.ablIntf[0].config2, gDpu.ablIntf[0].hsync_ctl,
	                gDpu.ablIntf[0].vsync_period, gDpu.ablIntf[0].disp_v_start, gDpu.ablIntf[0].disp_v_end,
	                gDpu.ablIntf[0].disp_hctl, gDpu.ablIntf[0].disp_data_hctl,
	                gDpu.ablIntf[0].prog_fetch_start, gDpu.ablIntf[0].prog_dr_start);
}

/* ---- R172 SM8850P Hardware Display Standby (Stage 1B/1C/1D) ---- */
struct DispStandbyState {
	IOLock   *lock = nullptr;
	uint32_t  mode = BALDUR_DISP_STANDBY_DCS_CLK; /* R172c: Stage 1D (mode=3) default after 6/6 live pass; boot-arg disp-standby=0..3 / runtime RW */
	uint32_t  fsm  = BALDUR_DISP_FSM_AWAKE;
	bool      initialized = false;
	bool      baselineCaptured = false;
	bool      sleptBySystem = false;
	uint32_t  dsiCtrlSaved[2] = {};
	uint32_t  dsiCmdDmaSaved[2] = {};
	uint32_t  dsiTrigSaved[2] = {};
	uint32_t  dsiClkCtrlSaved[2] = {};
	uint32_t  dsiLaneCtrlSaved[2] = {};
	uint32_t  cbcrBaseline[BALDUR_DISP_STANDBY_GATE_COUNT] = {};
	uint32_t  gatedMask = 0U;
	uint32_t  miscSaved = 0U;
	bool      miscCgApplied = false;
	IOMemoryMap *dmaMap = nullptr;
	uintptr_t dmaVa = 0;
	uint64_t  dmaPa = 0ULL;
	uint32_t  preHwSleepHz = 0U;
	uint32_t  sleeps = 0U;
	uint32_t  wakes = 0U;
	uint32_t  dcsOk = 0U;
	uint32_t  dcsFail = 0U;
	uint32_t  clkGates = 0U;
	uint32_t  clkUngates = 0U;
	uint32_t  clkGateFails = 0U;
	uint32_t  wakeClean = 0U;
	uint32_t  wakeStatus[2] = {};
	uint32_t  wakeReset = 0U, wakeExit = 0U, wakeVideo = 0U, wakeFifo = 0U, wakeUr = 0U;
	uint32_t  preOff = 0U, after28 = 0U, after10 = 0U, stopped = 0U, ungated = 0U;
	bool      useFifo = false;
	uint32_t  cmdBefore[4] = {}, cmdAfter[4] = {};
	uint32_t  cmdLine = 0U, missedBlank = 0U, ackError = 0U;
	uint32_t  dsiFifoSaved[2] = {};
	uint32_t  wakeFaults = 0U;
	uint32_t  consecFaults = 0U;
	char      lastErr[48] = "none";
};
static DispStandbyState gDispStandby = {};

static bool dispStandbyPaInOutsideKept(uint64_t pa, uint64_t size)
{
	const uint64_t end = pa + size;
	if (end <= pa || (pa & PAGE_MASK) != 0ULL || (size & PAGE_MASK) != 0ULL) return false;
	/* Never collide with BaldurAudio playback/mic DMA rings [0xD0000000, 0xD0020000). */
	if (pa < 0xD0020000ULL && end > 0xD0000000ULL) return false;
	auto *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane);
	if (!chosen) return false;
	auto overlaps = [&](uint64_t base, uint64_t len) {
		return len != 0ULL && base < end && (base >= pa || len > pa - base);
	};
	auto checkKey = [&](const char *key, unsigned step, bool wantContain) -> bool {
		OSData *d = OSDynamicCast(OSData, chosen->getProperty(key));
		if (!d || !d->getLength() || (d->getLength() % step) != 0U) return !wantContain;
		const auto *raw = static_cast<const uint8_t *>(d->getBytesNoCopy());
		bool contained = false;
		for (unsigned off = 0; off < d->getLength(); off += step) {
			uint64_t span[2] = {};
			memcpy(span, raw + off, sizeof(span));
			if (wantContain) {
				if (span[0] <= pa && span[1] >= size && (pa - span[0]) <= (span[1] - size)) {
					contained = true;
					break;
				}
			} else if (overlaps(span[0], span[1])) {
				return false;
			}
		}
		return wantContain ? contained : true;
	};
	const bool ok = checkKey("darwinboot-memory-outside-kept", 16U, true) &&
	                checkKey("darwinboot-loader-inputs", 32U, false) &&
	                checkKey("darwinboot-memory-outside", 16U, false) &&
	                checkKey("darwinboot-memory-excluded", 16U, false);
	chosen->release();
	return ok;
}

static bool dispStandbyTryMapDma(uint64_t pa, bool requireOutsideKept)
{
	const uint64_t size = BALDUR_DSI_CMD_DMA_MAP_SIZE;
	if (!pa || (pa >> 32) != 0ULL || (pa & PAGE_MASK) != 0ULL) return false;
	if (pa < 0xD0020000ULL && pa + size > 0xD0000000ULL) return false;
	if (requireOutsideKept && !dispStandbyPaInOutsideKept(pa, size)) return false;
	for (uint64_t p = pa; p < pa + size; p += PAGE_SIZE) {
		if (pmap_valid_page(static_cast<ppnum_t>(p >> PAGE_SHIFT))) return false;
	}
	auto *mem = IOMemoryDescriptor::withPhysicalAddress(pa, size, kIODirectionInOut);
	if (!mem) return false;
	IOByteCount contig = 0;
	IOMemoryMap *map = (mem->getPhysicalSegment(0, &contig, kIOMemoryMapperNone) == pa && contig >= size)
	    ? mem->map(kIOMapAnywhere | kIOMapWriteCombineCache) : nullptr;
	mem->release();
	if (!map) return false;
	const uintptr_t va = map->getVirtualAddress();
	if (!va || (va & PAGE_MASK) != 0U || map->getLength() != size || map->getPhysicalAddress() != pa) {
		map->release();
		return false;
	}
	/* Never use bzero()/memset() on kIOMapWriteCombineCache (Device-GRE): ARM64
	 * _bzero executes `dc zva`, which raises a synchronous Alignment Fault panic. */
	for (size_t off = 0U; off < size; off += 8U) {
		*reinterpret_cast<volatile uint64_t *>(va + off) = 0ULL;
	}
	__asm__ volatile("dsb sy" ::: "memory");
	gDispStandby.dmaMap = map;
	gDispStandby.dmaVa  = va;
	gDispStandby.dmaPa  = pa;
	return true;
}

static void dispStandbyInitOnce(void)
{
	if (__atomic_load_n(&gDispStandby.initialized, __ATOMIC_ACQUIRE)) {
		return;
	}
	if (!gDispStandby.lock) {
		gDispStandby.lock = IOLockAlloc();
		if (!gDispStandby.lock) return;
	}
	IOLockLock(gDispStandby.lock);
	if (gDispStandby.initialized) {
		IOLockUnlock(gDispStandby.lock);
		return;
	}
	uint32_t bootMode = BALDUR_DISP_STANDBY_DCS_CLK;
	if (PE_parse_boot_argn("disp-standby", &bootMode, sizeof(bootMode)) &&
	    bootMode <= BALDUR_DISP_STANDBY_DCS_CLK) {
		__atomic_store_n(&gDispStandby.mode, bootMode, __ATOMIC_RELEASE);
	}
	if (panelAwake() && mdssClocksAlive() && gDpu.dispCc.va && gDpu.dsi[0].va && gDpu.dsi[1].va) {
		for (unsigned i = 0; i < 2U; ++i) {
			gDispStandby.dsiCtrlSaved[i]     = rd(gDpu.dsi[i].va, BALDUR_DSI_V210_CTRL);
			gDispStandby.dsiCmdDmaSaved[i]   = rd(gDpu.dsi[i].va, BALDUR_DSI_V210_CMD_DMA_CTRL);
			gDispStandby.dsiTrigSaved[i]     = rd(gDpu.dsi[i].va, BALDUR_DSI_V210_TRIG_CTRL);
			gDispStandby.dsiClkCtrlSaved[i]  = rd(gDpu.dsi[i].va, BALDUR_DSI_V210_CLK_CTRL);
			gDispStandby.dsiLaneCtrlSaved[i] = rd(gDpu.dsi[i].va, BALDUR_DSI_V210_LANE_CTRL);
		}
		for (unsigned i = 0; i < BALDUR_DISP_STANDBY_GATE_COUNT; ++i) {
			gDispStandby.cbcrBaseline[i] = rd(gDpu.dispCc.va, baldur_disp_standby_cbcrs[i].offset);
		}
		gDispStandby.miscSaved = rd(gDpu.dispCc.va, BALDUR_DISPCC_MISC_CMD);
		gDispStandby.baselineCaptured = true;
	}
	uint64_t paOverride = 0ULL;
	if (PE_parse_boot_argn("disp-standby-pa", &paOverride, sizeof(paOverride)) && paOverride != 0ULL) {
		(void)dispStandbyTryMapDma(paOverride, false);
	} else if (!dispStandbyTryMapDma(BALDUR_DSI_CMD_DMA_PA_DEFAULT, true)) {
		(void)dispStandbyTryMapDma(BALDUR_DSI_CMD_DMA_PA_FALLBACK, false);
	}
	__atomic_store_n(&gDispStandby.initialized, true, __ATOMIC_RELEASE);
	baldur_boot_log("baldur-dpu: standby init mode=%u base=%u dma_pa=0x%llx trig=%x/%x misc=%x\r\n",
	                __atomic_load_n(&gDispStandby.mode, __ATOMIC_ACQUIRE),
	                (unsigned)gDispStandby.baselineCaptured,
	                (unsigned long long)gDispStandby.dmaPa,
	                gDispStandby.dsiTrigSaved[0], gDispStandby.dsiTrigSaved[1], gDispStandby.miscSaved);
	IOLockUnlock(gDispStandby.lock);
}

static uint32_t dispStandbyStatusPair(void)
{
	return rd(gDpu.dsi[0].va, BALDUR_DSI_V210_STATUS0) | rd(gDpu.dsi[1].va, BALDUR_DSI_V210_STATUS0);
}

static void dispStandbyFlushFifo(uintptr_t dv)
{
	wr(dv, BALDUR_DSI_V210_TPG_CTRL, 0U);
	wr(dv, BALDUR_DSI_V210_DMA_FIFO_RESET, 1U);
	IODelay(2);
	wr(dv, BALDUR_DSI_V210_DMA_FIFO_RESET, 0U);
}

static bool dispStandbySendDcsLocked(uint8_t cmd)
{
	const unsigned phase = (cmd == 0x28U) ? 0U : (cmd == 0x10U) ? 1U : (cmd == 0x11U) ? 2U : 3U;
	gDispStandby.cmdBefore[phase] = gDispStandby.cmdAfter[phase] = 0U;
	const bool fifo = gDispStandby.useFifo;
	if ((!fifo && (!gDispStandby.dmaVa || !gDispStandby.dmaPa)) || !gDpu.dsi[0].va || !gDpu.dsi[1].va) {
		return false;
	}
	const uint32_t pkt = baldur_dsi_pack_dcs_short(0U, cmd, false, 0U, true);
	uint32_t cfg[2] = {};
	if (!fifo) {
		*reinterpret_cast<volatile uint32_t *>(gDispStandby.dmaVa) = pkt;
		__asm__ volatile("dsb sy" ::: "memory");
	}

	for (unsigned i = 0; i < 2U; ++i) {
		const uintptr_t dv = gDpu.dsi[i].va;
		bool idle = false;
		for (unsigned w = 0; w < 200U; ++w) {
			const uint32_t st = rd(dv, BALDUR_DSI_V210_STATUS0);
			if ((st & (BALDUR_DSI_STATUS_CMD_BUSY | BALDUR_DSI_STATUS_DMA_BUSY)) == 0U) {
				idle = true;
				break;
			}
			IODelay(100);
		}
		if (!idle) {
			snprintf(gDispStandby.lastErr, sizeof(gDispStandby.lastErr), "dcs%02x-dsi%u-busy", cmd, i);
			gDispStandby.dcsFail++;
			return false;
		}
	}
	for (unsigned i = 0; i < 2U; ++i) {
		const uintptr_t dv = gDpu.dsi[i].va;
		const uint32_t trig = rd(dv, BALDUR_DSI_V210_TRIG_CTRL);
		if ((trig & BALDUR_DSI_TRIG_DMA_MASK) != BALDUR_DSI_TRIG_DMA_SW) {
			wr(dv, BALDUR_DSI_V210_TRIG_CTRL, (trig & ~BALDUR_DSI_TRIG_DMA_MASK) | BALDUR_DSI_TRIG_DMA_SW);
		}
		const uint32_t intr0 = rd(dv, BALDUR_DSI_V210_INTR_CTRL);
		wr(dv, BALDUR_DSI_V210_INTR_CTRL, (intr0 & BALDUR_DSI_INTR_ENABLE_MASK) | BALDUR_DSI_INTR_CMD_DMA_DONE);
		if (fifo) {
			/* The TB323FU host accepts an embedded four-byte short packet
			 * through the TPG FIFO. Pad the write to two words, length stays 4. */
			wr(dv, BALDUR_DSI_V210_TPG_CTRL, BALDUR_DSI_TPG_SHORT_FIFO);
			wr(dv, BALDUR_DSI_V210_TPG_DMA_DATA, pkt);
			wr(dv, BALDUR_DSI_V210_TPG_DMA_DATA, 0U);
		}
		wr(dv, BALDUR_DSI_V210_CMD_DMA_CTRL, baldur_dsi_short_dma_ctrl(gDispStandby.dsiCmdDmaSaved[i]));
		if (fifo) {
			cfg[i] = rd(dv, BALDUR_DSI_V210_CMD_CFG);
			wr(dv, BALDUR_DSI_V210_CMD_CFG, cfg[i] & ~2U);
		} else {
			wr(dv, BALDUR_DSI_V210_DMA_FIFO_CTRL, gDispStandby.dsiFifoSaved[i] | BALDUR_DSI_DMA_FIFO_NO_WATERMARKS);
			wr(dv, BALDUR_DSI_V210_DMA_BASE, static_cast<uint32_t>(gDispStandby.dmaPa));
		}
		wr(dv, BALDUR_DSI_V210_DMA_LEN, 4U);
	}
	/* Launch both halves in the same video blanking interval. Polling for
	 * completion before arming the second link can skew the panel by a frame. */
	const uintptr_t intf = gDpu.mdss.va + BALDUR_DPU_INTF1_BASE;
	if (fifo && cmd != 0x11U && (rd(intf, BALDUR_DPU_INTF_TIMING_EN) & 1U)) {
		const uint32_t h = rd(intf, BALDUR_DPU_INTF_HSYNC_CTL) >> 16;
		const uint32_t first = h ? rd(intf, BALDUR_DPU_INTF_DISP_V_START_F0) / h : 0U;
		if (first < 4U || !waitActiveScanlineWindow(0U, first / 2U, 20000U)) {
			++gDispStandby.missedBlank;
		}
		gDispStandby.cmdLine = rd(intf, BALDUR_DPU_INTF_LINE_COUNT) & 0xFFFFU;
	}
	__asm__ volatile("dsb sy" ::: "memory");
	wr(gDpu.dsi[1].va, BALDUR_DSI_V210_TRIG_DMA, 1U);
	wr(gDpu.dsi[0].va, BALDUR_DSI_V210_TRIG_DMA, 1U);

	bool completed = true;
	for (unsigned i = 0; i < 2U; ++i) {
		const uintptr_t dv = gDpu.dsi[i].va;
		bool done = false;
		for (unsigned w = 0; w < 500U; ++w) {
			const uint32_t intr = rd(dv, BALDUR_DSI_V210_INTR_CTRL);
			if ((intr & BALDUR_DSI_INTR_CMD_DMA_DONE) != 0U) {
				wr(dv, BALDUR_DSI_V210_INTR_CTRL, (intr & BALDUR_DSI_INTR_ENABLE_MASK) | BALDUR_DSI_INTR_CMD_DMA_DONE);
				done = true;
				break;
			}
			IODelay(100);
		}
		if (fifo) {
			dispStandbyFlushFifo(dv);
			wr(dv, BALDUR_DSI_V210_CMD_CFG, cfg[i]);
			const uint32_t st = rd(dv, BALDUR_DSI_V210_STATUS0);
			gDispStandby.cmdBefore[phase] |= st;
			gDispStandby.ackError |= rd(dv, 0x068U);
			/* Match the panel host driver's error-init RMW. Preserve the
			 * original status for diagnostics and verify a fresh read. */
			if (done && (st & BALDUR_DSI_WAKE_STATUS_BAD)) {
				wr(dv, BALDUR_DSI_V210_STATUS0, st | (1U << 31));
				__asm__ volatile("dsb sy" ::: "memory");
			}
			gDispStandby.cmdAfter[phase] |= rd(dv, BALDUR_DSI_V210_STATUS0);
			if (st & (1U << 31)) completed = false;
		}
		if (!done) {
			snprintf(gDispStandby.lastErr, sizeof(gDispStandby.lastErr), "dcs%02x-dsi%u-to", cmd, i);
			completed = false;
		}
	}
	if (!completed) {
		gDispStandby.dcsFail++;
		return false;
	}
	gDispStandby.dcsOk++;
	return true;
}

static void dispStandbyRestoreDsiRegsLocked(void)
{
	for (unsigned i = 0; i < 2U; ++i) {
		if (!gDpu.dsi[i].va) continue;
		wr(gDpu.dsi[i].va, BALDUR_DSI_V210_TRIG_CTRL, gDispStandby.dsiTrigSaved[i]);
		wr(gDpu.dsi[i].va, BALDUR_DSI_V210_CMD_DMA_CTRL, gDispStandby.dsiCmdDmaSaved[i]);
		wr(gDpu.dsi[i].va, BALDUR_DSI_V210_DMA_FIFO_CTRL, gDispStandby.dsiFifoSaved[i]);
		wr(gDpu.dsi[i].va, BALDUR_DSI_V210_LANE_CTRL, gDispStandby.dsiLaneCtrlSaved[i]);
		wr(gDpu.dsi[i].va, BALDUR_DSI_V210_CLK_CTRL, gDispStandby.dsiClkCtrlSaved[i]);
		wr(gDpu.dsi[i].va, BALDUR_DSI_V210_CTRL, gDispStandby.dsiCtrlSaved[i]);
	}
}

static bool dispStandbyUngateClocksLocked(void)
{
	const uintptr_t cc = gDpu.dispCc.va;
	if (!cc) return !gDispStandby.gatedMask;
	if (gDispStandby.gatedMask != 0U) {
		for (int i = (int)BALDUR_DISP_STANDBY_GATE_COUNT - 1; i >= 0; --i) {
			if ((gDispStandby.gatedMask & (1U << i)) == 0U) continue;
			const uint32_t off = baldur_disp_standby_cbcrs[i].offset;
			const uint32_t v = rd(cc, off);
			wr(cc, off, v | BALDUR_DISPCC_CBCR_ENABLE);
			for (unsigned w = 0; w < 100U; ++w) {
				if (baldur_disp_cbcr_running(rd(cc, off))) {
					gDispStandby.gatedMask &= ~(1U << i);
					break;
				}
				IODelay(50);
			}
		}
		if (gDispStandby.gatedMask) return false;
		gDispStandby.clkUngates++;
		IODelay(500);
	}
	if (gDispStandby.miscCgApplied) {
		const uint32_t v = rd(cc, BALDUR_DISPCC_MISC_CMD);
		wr(cc, BALDUR_DISPCC_MISC_CMD, v & ~BALDUR_DISPCC_MISC_MDP_HW_CG);
		gDispStandby.miscCgApplied = false;
		__asm__ volatile("dsb sy" ::: "memory");
	}
	return true;
}

static void dispStandbyRecordFaultLocked(const char *why)
{
	if (why) snprintf(gDispStandby.lastErr, sizeof(gDispStandby.lastErr), "%s", why);
	gDispStandby.consecFaults++;
	if (gDispStandby.consecFaults >= BALDUR_DISP_STANDBY_MAX_FAULTS) {
		__atomic_store_n(&gDispStandby.fsm, BALDUR_DISP_FSM_FAULTED, __ATOMIC_RELEASE);
		baldur_boot_log("baldur-dpu: standby FAULTED after %u strikes (%s) -> fallback 30Hz DFPS\r\n",
		                gDispStandby.consecFaults, gDispStandby.lastErr);
	} else {
		__atomic_store_n(&gDispStandby.fsm, BALDUR_DISP_FSM_AWAKE, __ATOMIC_RELEASE);
		baldur_boot_log("baldur-dpu: standby fault #%u (%s)\r\n",
		                gDispStandby.consecFaults, gDispStandby.lastErr);
	}
}

static bool dispStandbyEnterHwLocked(uint32_t mode)
{
	if (mode < BALDUR_DISP_STANDBY_DCS ||
	    __atomic_load_n(&gDispStandby.fsm, __ATOMIC_ACQUIRE) != BALDUR_DISP_FSM_AWAKE ||
	    !gDispStandby.baselineCaptured || (mode == BALDUR_DISP_STANDBY_DCS && !gDispStandby.dmaVa) ||
	    !mdssClocksAlive() || !gDpu.mdss.va || !gDpu.dsi[0].va || !gDpu.dsi[1].va) {
		return false;
	}
	for (unsigned i = 0; i < 2U; ++i) {
		if ((rd(gDpu.dsi[i].va, BALDUR_DSI_V210_CLK_STATUS) & BALDUR_DSI_CLK_STATUS_PLL_UNLOCK) != 0U) {
			dispStandbyRecordFaultLocked("pll-unlocked");
			return false;
		}
	}
	__atomic_store_n(&gDispStandby.fsm, BALDUR_DISP_FSM_SLEEPING, __ATOMIC_RELEASE);
	gDispStandby.useFifo = mode >= BALDUR_DISP_STANDBY_DCS_CLK;
	gDispStandby.preOff = dispStandbyStatusPair();
	gDispStandby.ackError = 0U;

	/* Snapshot current live DSI registers before mutating CMD_DMA_CTRL / CTRL. */
	for (unsigned i = 0; i < 2U; ++i) {
		gDispStandby.dsiCtrlSaved[i]     = rd(gDpu.dsi[i].va, BALDUR_DSI_V210_CTRL);
		gDispStandby.dsiCmdDmaSaved[i]   = rd(gDpu.dsi[i].va, BALDUR_DSI_V210_CMD_DMA_CTRL);
		gDispStandby.dsiFifoSaved[i]     = rd(gDpu.dsi[i].va, BALDUR_DSI_V210_DMA_FIFO_CTRL);
		gDispStandby.dsiTrigSaved[i]     = rd(gDpu.dsi[i].va, BALDUR_DSI_V210_TRIG_CTRL);
		gDispStandby.dsiClkCtrlSaved[i]  = rd(gDpu.dsi[i].va, BALDUR_DSI_V210_CLK_CTRL);
		gDispStandby.dsiLaneCtrlSaved[i] = rd(gDpu.dsi[i].va, BALDUR_DSI_V210_LANE_CTRL);
	}
	for (unsigned i = 0; i < 2U; ++i) {
		wr(gDpu.dsi[i].va, BALDUR_DSI_V210_CTRL,
		   gDispStandby.dsiCtrlSaved[i] | BALDUR_DSI_CTRL_ENABLE | BALDUR_DSI_CTRL_CMD_EN);
	}

	/* 1. LP DCS 0x28 (Display Off) + 50 ms NT36523 wait */
	if (!dispStandbySendDcsLocked(0x28U)) {
		dispStandbyRestoreDsiRegsLocked();
		dispStandbyRecordFaultLocked(nullptr);
		return false;
	}
	IOSleep(BALDUR_PANEL_DELAY_OFF_28_MS);
	gDispStandby.after28 = dispStandbyStatusPair();

	/* 2. LP DCS 0x10 (Enter Sleep) + 120 ms NT36523 wait */
	if (!dispStandbySendDcsLocked(0x10U)) {
		(void)dispStandbySendDcsLocked(0x29U);
		IOSleep(BALDUR_PANEL_DELAY_ON_29_MS);
		dispStandbyRestoreDsiRegsLocked();
		dispStandbyRecordFaultLocked(nullptr);
		return false;
	}
	IOSleep(BALDUR_PANEL_DELAY_OFF_10_MS);
	gDispStandby.after10 = dispStandbyStatusPair();

	/* 3. Stop DPU timing engines slave-before-master (tb323fu-linux patch 0097: INTF2 -> INTF1). */
	uint32_t intfOrder[2] = {};
	baldur_disp_standby_intf_order(intfOrder);
	wr(gDpu.mdss.va, intfOrder[0] + BALDUR_DPU_INTF_TIMING_EN, 0U);
	wr(gDpu.mdss.va, intfOrder[1] + BALDUR_DPU_INTF_TIMING_EN, 0U);
	bool intfStopped = false;
	for (unsigned w = 0; w < 35U; ++w) {
		const uint32_t s2 = rd(gDpu.mdss.va, intfOrder[0] + BALDUR_DPU_INTF_STATUS);
		const uint32_t s1 = rd(gDpu.mdss.va, intfOrder[1] + BALDUR_DPU_INTF_STATUS);
		if (((s2 | s1) & 1U) == 0U) {
			intfStopped = true;
			break;
		}
		IOSleep(1);
	}
	if (!intfStopped) {
		/* Rollback: restart INTF2->INTF1 and wake panel cleanly. */
		(void)dispStandbySendDcsLocked(0x11U);
		IOSleep(BALDUR_PANEL_DELAY_ON_11_MS);
		(void)dispStandbySendDcsLocked(0x29U);
		IOSleep(BALDUR_PANEL_DELAY_ON_29_MS);
		dispStandbyRestoreDsiRegsLocked();
		wr(gDpu.mdss.va, intfOrder[0] + BALDUR_DPU_INTF_TIMING_EN, 1U);
		wr(gDpu.mdss.va, intfOrder[1] + BALDUR_DPU_INTF_TIMING_EN, 1U);
		dispStandbyRecordFaultLocked("intf-stop-to");
		return false;
	}

	/* 4. Wait for DSI video idle and pause DSI0/1 controllers. */
	for (unsigned i = 0; i < 2U; ++i) {
		for (unsigned w = 0; w < 200U; ++w) {
			if ((rd(gDpu.dsi[i].va, BALDUR_DSI_V210_STATUS0) & BALDUR_DSI_STATUS_VID_BUSY) == 0U) break;
			IODelay(100);
		}
		wr(gDpu.dsi[i].va, BALDUR_DSI_V210_CTRL,
		   gDispStandby.dsiCtrlSaved[i] & ~(BALDUR_DSI_CTRL_ENABLE | BALDUR_DSI_CTRL_VID_EN | BALDUR_DSI_CTRL_CMD_EN));
	}

	gDispStandby.stopped = dispStandbyStatusPair();
	/* 5. Stage 1D (mode == 3): gate running Kaanapali DISP_CC leaf branches (never AON 0x8010/GDSC/AHB). */
	if (mode >= BALDUR_DISP_STANDBY_DCS_CLK && gDpu.dispCc.va) {
		const uintptr_t cc = gDpu.dispCc.va;
		const uint32_t misc = rd(cc, BALDUR_DISPCC_MISC_CMD);
		if ((misc & BALDUR_DISPCC_MISC_MDP_HW_CG) == 0U) {
			wr(cc, BALDUR_DISPCC_MISC_CMD, misc | BALDUR_DISPCC_MISC_MDP_HW_CG);
			gDispStandby.miscCgApplied = true;
		}
		const bool dpActive =
		    (__atomic_load_n(&native_external_display_active, __ATOMIC_ACQUIRE) != 0U) ||
		    (__atomic_load_n(&gIrq.extOwnedByDp, __ATOMIC_ACQUIRE) != 0U);
		const uint32_t wantMask = baldur_disp_standby_gate_mask(gDispStandby.cbcrBaseline, dpActive);
		uint32_t gated = 0U;
		bool gateOk = true;
		for (unsigned i = 0; i < BALDUR_DISP_STANDBY_GATE_COUNT; ++i) {
			if ((wantMask & (1U << i)) == 0U) continue;
			const uint32_t off = baldur_disp_standby_cbcrs[i].offset;
			const uint32_t cur = rd(cc, off);
			if (!baldur_disp_cbcr_running(cur)) continue;
			wr(cc, off, cur & ~BALDUR_DISPCC_CBCR_ENABLE);
			bool halted = false;
			for (unsigned w = 0; w < 100U; ++w) {
				if (baldur_disp_cbcr_halted(rd(cc, off))) {
					halted = true;
					break;
				}
				IODelay(50);
			}
			gated |= (1U << i);
			if (!halted) {
				gateOk = false;
				snprintf(gDispStandby.lastErr, sizeof(gDispStandby.lastErr), "cbcr-%s-to",
				         baldur_disp_standby_cbcrs[i].name);
				break;
			}
		}
		gDispStandby.gatedMask = gated;
		if (!gateOk) {
			/* Revert partial clock gates immediately; stay cleanly in Stage 1C sleep. */
			gDispStandby.clkGateFails++;
			dispStandbyUngateClocksLocked();
		} else if (gated != 0U) {
			gDispStandby.clkGates++;
		}
	}

	gDispStandby.consecFaults = 0U;
	gDispStandby.sleeps++;
	__atomic_store_n(&gDispStandby.fsm, BALDUR_DISP_FSM_ASLEEP, __ATOMIC_RELEASE);
	baldur_boot_log("baldur-dpu: standby HW SLEEP ok mode=%u gated=0x%x sleeps=%u\r\n",
	                mode, gDispStandby.gatedMask, gDispStandby.sleeps);
	return true;
}

/* Reset only the host engines, with INTF stopped. Preserve the bonded PHY,
 * PLL and ABL timing registers. Only documented FIFO error bits are W1C. */
static void dispStandbyResetHostLocked(unsigned i)
{
	const uintptr_t dv = gDpu.dsi[i].va;
	const uint32_t clk = gDispStandby.dsiClkCtrlSaved[i];
	wr(dv, BALDUR_DSI_V210_CTRL, gDispStandby.dsiCtrlSaved[i] & ~7U);
	wr(dv, BALDUR_DSI_V210_CLK_CTRL, clk | BALDUR_DSI_CLK_FORCE_ON);
	wr(dv, BALDUR_DSI_V210_SOFT_RESET, 1U);
	IODelay(2);
	wr(dv, BALDUR_DSI_V210_SOFT_RESET, 0U);
	IODelay(2);
	dispStandbyFlushFifo(dv);
	const uint32_t fifo = rd(dv, BALDUR_DSI_V210_FIFO_STATUS) & BALDUR_DSI_FIFO_ERRORS_W1C;
	if (fifo) wr(dv, BALDUR_DSI_V210_FIFO_STATUS, fifo);
	if (rd(dv, BALDUR_DSI_V210_STATUS0) & (1U << 31))
		wr(dv, BALDUR_DSI_V210_STATUS0, 1U << 31);
	wr(dv, BALDUR_DSI_V210_CLK_CTRL, clk);
}

static bool dispStandbyWakeHwLocked(void)
{
	if (__atomic_load_n(&gDispStandby.fsm, __ATOMIC_ACQUIRE) != BALDUR_DISP_FSM_ASLEEP) {
		return true;
	}
	__atomic_store_n(&gDispStandby.fsm, BALDUR_DISP_FSM_WAKING, __ATOMIC_RELEASE);

	/* 1. Reverse-order ungate DISP_CC clocks before touching DSI0/1. */
	if (!dispStandbyUngateClocksLocked() || !mdssClocksAlive()) {
		++gDispStandby.clkGateFails;
		snprintf(gDispStandby.lastErr, sizeof(gDispStandby.lastErr), "ungate-%x", gDispStandby.gatedMask);
		__atomic_store_n(&gDispStandby.fsm, BALDUR_DISP_FSM_ASLEEP, __ATOMIC_RELEASE);
		return false;
	}

	/* 2. Flush stale host state before enabling either command engine. */
	gDispStandby.ungated = dispStandbyStatusPair();
	for (unsigned i = 0; i < 2U; ++i) dispStandbyResetHostLocked(i);
	gDispStandby.wakeReset = dispStandbyStatusPair();
	for (unsigned i = 0; i < 2U; ++i) {
		wr(gDpu.dsi[i].va, BALDUR_DSI_V210_LANE_CTRL, gDispStandby.dsiLaneCtrlSaved[i]);
		wr(gDpu.dsi[i].va, BALDUR_DSI_V210_CTRL,
		   (gDispStandby.dsiCtrlSaved[i] & ~BALDUR_DSI_CTRL_VID_EN) | BALDUR_DSI_CTRL_ENABLE | BALDUR_DSI_CTRL_CMD_EN);
	}
	IODelay(500);

	/* 3. Exit sleep in LP command-only mode. Keep the panel dark. */
	const bool ok11 = dispStandbySendDcsLocked(0x11U);
	IOSleep(BALDUR_PANEL_DELAY_ON_11_MS);

	/* 4. The hosts are still idle here. Clear any remaining command
	 * contention before starting either video stream. */
	gDispStandby.wakeExit = dispStandbyStatusPair();
	if (gDispStandby.wakeExit & BALDUR_DSI_WAKE_STATUS_BAD) {
		for (unsigned i = 0; i < 2U; ++i) dispStandbyResetHostLocked(i);
	}
	for (unsigned i = 0; i < 2U; ++i) {
		wr(gDpu.dsi[i].va, BALDUR_DSI_V210_CTRL, gDispStandby.dsiCtrlSaved[i] |
		   BALDUR_DSI_CTRL_ENABLE | BALDUR_DSI_CTRL_CMD_EN | BALDUR_DSI_CTRL_VID_EN);
	}
	IODelay(200);
	uint32_t intfOrder[2] = {};
	baldur_disp_standby_intf_order(intfOrder);
	constexpr uint32_t urMask = BALDUR_DPU_IRQ_INTF1_UNDERRUN | BALDUR_DPU_IRQ_INTF2_UNDERRUN;
	const uint32_t priorUr = rd(gDpu.mdss.va, BALDUR_DPU_MDP_INTR_STATUS) & urMask;
	if (priorUr) wr(gDpu.mdss.va, BALDUR_DPU_MDP_INTR_CLEAR, priorUr);
	wr(gDpu.mdss.va, intfOrder[0] + BALDUR_DPU_INTF_TIMING_EN, 1U);
	wr(gDpu.mdss.va, intfOrder[1] + BALDUR_DPU_INTF_TIMING_EN, 1U);

	baldur_disp_wake_frames frames = {};
	bool framesOk = false;
	for (unsigned w = 0; w < 80U; ++w) {
		IOSleep(1);
		const uint32_t s1 = rd(gDpu.mdss.va, BALDUR_DPU_INTF1_BASE + BALDUR_DPU_INTF_STATUS);
		const uint32_t s2 = rd(gDpu.mdss.va, BALDUR_DPU_INTF2_BASE + BALDUR_DPU_INTF_STATUS);
		const uint32_t f1 = rd(gDpu.mdss.va, BALDUR_DPU_INTF1_BASE + BALDUR_DPU_INTF_FRAME_COUNT);
		const uint32_t f2 = rd(gDpu.mdss.va, BALDUR_DPU_INTF2_BASE + BALDUR_DPU_INTF_FRAME_COUNT);
		const uint32_t status = rd(gDpu.dsi[0].va, BALDUR_DSI_V210_STATUS0) |
		                        rd(gDpu.dsi[1].va, BALDUR_DSI_V210_STATUS0);
		const uint32_t fifo = rd(gDpu.dsi[0].va, BALDUR_DSI_V210_FIFO_STATUS) |
		                      rd(gDpu.dsi[1].va, BALDUR_DSI_V210_FIFO_STATUS);
		const uint32_t ur = rd(gDpu.mdss.va, BALDUR_DPU_MDP_INTR_STATUS) & urMask;
		gDispStandby.wakeVideo = status;
		gDispStandby.wakeFifo = fifo;
		gDispStandby.wakeUr = ur;
		if (baldur_disp_wake_sample(&frames, f1, f2, (s1 & s2 & 1U) != 0U, status, fifo, ur)) {
			framesOk = true;
			break;
		}
	}
	gDispStandby.wakeClean = frames.clean;
	/* 5. Only the synchronized path counts as a successful wake. On timeout
	 * still attempt panel recovery with video running, and record a fault. */
	const bool ok29 = dispStandbySendDcsLocked(0x29U);
	IOSleep(BALDUR_PANEL_DELAY_ON_29_MS);
	dispStandbyRestoreDsiRegsLocked();
	for (unsigned i = 0U; i < 2U; ++i) {
		gDispStandby.wakeStatus[i] = rd(gDpu.dsi[i].va, BALDUR_DSI_V210_STATUS0);
		if ((gDispStandby.wakeStatus[i] & BALDUR_DSI_WAKE_STATUS_BAD) ||
		    (rd(gDpu.dsi[i].va, BALDUR_DSI_V210_FIFO_STATUS) & BALDUR_DSI_FIFO_ERRORS_W1C))
			framesOk = false;
	}
	if (rd(gDpu.mdss.va, BALDUR_DPU_MDP_INTR_STATUS) & urMask) framesOk = false;
	uint32_t smmuFsr = 0U;
	if (gDpu.extSmmuLive && gDpu.cbVa) {
		smmuFsr = rd(gDpu.cbVa, 0x58U);
	}
	gDispStandby.wakes++;
	if (!ok11 || !ok29 || !framesOk || (smmuFsr & BALDUR_DPU_SMMU_FSR_FAULT) != 0U) {
		++gDispStandby.wakeFaults;
		snprintf(gDispStandby.lastErr, sizeof(gDispStandby.lastErr),
		         "wake(11=%u,29=%u,f=%u,fsr=%x)", (unsigned)ok11, (unsigned)ok29, (unsigned)framesOk, smmuFsr);
		dispStandbyRecordFaultLocked(nullptr);
		return false;
	}
	__atomic_store_n(&gDispStandby.fsm, BALDUR_DISP_FSM_AWAKE, __ATOMIC_RELEASE);
	baldur_boot_log("baldur-dpu: standby HW WAKE ok wakes=%u fsr=%x\r\n", gDispStandby.wakes, smmuFsr);
	return true;
}

void probeLiveTimingAndRefresh(void)
{
	if (!gDpu.mdss.va) {
		return;
	}
	capturePanelTiming();

	const uint64_t t0 = mach_absolute_time();
	const uint32_t f0 = rd(gDpu.mdss.va, BALDUR_DPU_INTF1_BASE + BALDUR_DPU_INTF_FRAME_COUNT);
	IOSleep(200);
	const uint32_t f1 = rd(gDpu.mdss.va, BALDUR_DPU_INTF1_BASE + BALDUR_DPU_INTF_FRAME_COUNT);
	const uint64_t t1 = mach_absolute_time();
	uint64_t dtNs = 0ULL;
	absolutetime_to_nanoseconds(t1 - t0, &dtNs);
	const uint32_t df = f1 - f0;
	const uint32_t measMHz = (dtNs >= 50000000ULL && df > 0U)
	    ? (uint32_t)(((uint64_t)df * 1000000000000ULL + dtNs / 2ULL) / dtNs) : 120000U;
	gDpu.dfpsMeasuredMHz = measMHz;
	const uint32_t snapped = baldur_dpu_dfps_snap_hz(measMHz);
	if (snapped != 0U) {
		gDpu.baseHz = snapped;
		gDpu.liveHz = snapped;
		gDpu.dfpsTargetHz = snapped;
	}
	if (gDpu.dsi[0].va) {
		const uint32_t tot = rd(gDpu.dsi[0].va, BALDUR_DSI_REG_TOTAL);
		const uint32_t vt = ((tot >> 16) & 0xFFFFU) + 1U;
		if (vt >= BALDUR_PANEL_HEIGHT + 30U && vt <= 20000U) {
			gDpu.baseVtotal = vt;
			gDpu.liveVtotal = vt;
		}
	}
	baldur_boot_log("baldur-dpu: live timing baseHz=%u meas=%u.%03uHz baseVtotal=%u (INTF1 f=%u->%u)\r\n",
	                gDpu.baseHz, measMHz / 1000U, measMHz % 1000U, gDpu.baseVtotal, f0, f1);

	/* Default directly to true 165 Hz when calibrated (with 500 ms watchdog
	 * auto-rollback to ABL 120 Hz); override with dpu-refresh=120 or dpu-refresh=0. */
	uint32_t wantHz = 165U;
	(void)PE_parse_boot_argn("dpu-refresh", &wantHz, sizeof(wantHz));
	if (wantHz != 0U && baldur_dpu_dfps_lookup(wantHz) != nullptr && wantHz != gDpu.liveHz) {
		(void)baldur_dpu_refresh_set_ex(wantHz, false);
	}
}

} /* namespace */

extern "C" int
baldur_dpu_refresh_set_ex(uint32_t target_hz, bool notify_gop)
{
	if (!baldur_dpu_dfps_lookup(target_hz)) {
		return EINVAL;
	}
	if (!gDpu.mdss.va || gDpu.ctlIdx < 0 || !gDpu.timingCaptured || !gDpu.timingCalibrated || !gDpu.dfpsLock) {
		return ENOTSUP;
	}
	if (!panelAwake() || !mdssClocksAlive()) {
		return EIO;
	}

	struct baldur_dpu_dfps_plan plan = {};
	if (!baldur_dpu_dfps_plan(&gDpu.ablDsi[0], &gDpu.ablIntf[0], target_hz, &plan)) {
		return EINVAL;
	}

	IOLockLock(gDpu.dfpsLock);
	if (gDpu.liveHz == target_hz && !gDpu.dfpsWatchActive) {
		IOLockUnlock(gDpu.dfpsLock);
		return 0;
	}
	/* Cancel any pending prior watchdog before committing the new timing. */
	const uint32_t gen = ++gDpu.dfpsGen;
	gDpu.dfpsWatchActive = false;
	if (gDpu.dfpsWatchCall) {
		(void)thread_call_cancel(gDpu.dfpsWatchCall);
	}

	setDfpsWatchIrq(true);
	const uint32_t ur0_1 = __atomic_load_n(&gIrq.panelRawUr[0], __ATOMIC_RELAXED);
	const uint32_t ur0_2 = __atomic_load_n(&gIrq.panelRawUr[1], __ATOMIC_RELAXED);
	const uint32_t fifo0_0 = rd(gDpu.dsi[0].va, BALDUR_DSI_FIFO_STATUS_OFF);
	const uint32_t fifo0_1 = rd(gDpu.dsi[1].va, BALDUR_DSI_FIFO_STATUS_OFF);

	if (gLayers.lock) IOLockLock(gLayers.lock);
	const bool restoreAbl = (target_hz == 120U);
	const bool retired = dfpsCommitPlanLocked(&plan, restoreAbl);
	if (gLayers.lock) IOLockUnlock(gLayers.lock);

	const uint32_t ur1 = __atomic_load_n(&gIrq.panelRawUr[0], __ATOMIC_RELAXED) - ur0_1;
	const uint32_t ur2 = __atomic_load_n(&gIrq.panelRawUr[1], __ATOMIC_RELAXED) - ur0_2;
	const uint32_t fifoNew = ((rd(gDpu.dsi[0].va, BALDUR_DSI_FIFO_STATUS_OFF) & ~fifo0_0) |
	                          (rd(gDpu.dsi[1].va, BALDUR_DSI_FIFO_STATUS_OFF) & ~fifo0_1)) &
	                         BALDUR_DSI_FIFO_VIDEO_ERR_MASK;

	if (!retired || ur1 != 0U || ur2 != 0U || fifoNew != 0U) {
		gDpu.dfpsRollbacks++;
		bool rec = restoreAbl && retired;
		if (!restoreAbl) {
			if (gLayers.lock) IOLockLock(gLayers.lock);
			rec = dfpsCommitPlanLocked(nullptr, true);
			if (gLayers.lock) IOLockUnlock(gLayers.lock);
		}
		if (rec) {
			gDpu.liveVtotal = BALDUR_PANEL_VTOTAL_120HZ;
			__atomic_store_n(&gDpu.liveHz, 120U, __ATOMIC_RELEASE);
			gDpu.dfpsTargetHz = 120U;
			snprintf(gDpu.dfpsNote, sizeof(gDpu.dfpsNote), "imm-rollback(ret=%u,ur=%u/%u,f=%x)",
			         (unsigned)retired, ur1, ur2, fifoNew);
		} else {
			snprintf(gDpu.dfpsNote, sizeof(gDpu.dfpsNote), "IMM_RECOVERY_FAILED(ret=%u,ur=%u/%u,f=%x)",
			         (unsigned)retired, ur1, ur2, fifoNew);
		}
		const uint32_t liveNow = __atomic_load_n(&gDpu.liveHz, __ATOMIC_ACQUIRE);
		IOLockUnlock(gDpu.dfpsLock);
		setDfpsWatchIrq(false);
		baldur_boot_log("baldur-dpu: dfps IMMEDIATE ROLLBACK target=%uHz ret=%u rec=%u ur=%u/%u fifo=%x\r\n",
		                target_hz, (unsigned)retired, (unsigned)rec, ur1, ur2, fifoNew);
		if (notify_gop && rec && baldur_gop_panel_rate_changed) {
			baldur_gop_panel_rate_changed(liveNow, gen, -1);
		}
		return EIO;
	}

	__atomic_store_n(&gDpu.liveVtotal, plan.vtotal, __ATOMIC_RELEASE);
	__atomic_store_n(&gDpu.liveHz, target_hz, __ATOMIC_RELEASE);
	if (notify_gop) {
		__atomic_store_n(&gDpu.preSleepHz, 0U, __ATOMIC_RELEASE);
	}
	gDpu.dfpsTargetHz = target_hz;
	gDpu.dfpsSwitches++;

	/* Arm 500 ms continuous soak watchdog (frame rate + zero underrun + FIFO health). */
	gDpu.dfpsWatchStartAbs = mach_absolute_time();
	gDpu.dfpsWatchF0[0] = rd(gDpu.mdss.va, BALDUR_DPU_INTF1_BASE + BALDUR_DPU_INTF_FRAME_COUNT);
	gDpu.dfpsWatchF0[1] = rd(gDpu.mdss.va, BALDUR_DPU_INTF2_BASE + BALDUR_DPU_INTF_FRAME_COUNT);
	gDpu.dfpsWatchUr0[0] = __atomic_load_n(&gIrq.panelRawUr[0], __ATOMIC_RELAXED);
	gDpu.dfpsWatchUr0[1] = __atomic_load_n(&gIrq.panelRawUr[1], __ATOMIC_RELAXED);
	gDpu.dfpsWatchFifo0[0] = rd(gDpu.dsi[0].va, BALDUR_DSI_FIFO_STATUS_OFF);
	gDpu.dfpsWatchFifo0[1] = rd(gDpu.dsi[1].va, BALDUR_DSI_FIFO_STATUS_OFF);
	gDpu.dfpsWatchActive = true;
	snprintf(gDpu.dfpsNote, sizeof(gDpu.dfpsNote), "soaking-%uHz", target_hz);
	if (gDpu.dfpsWatchCall) {
		uint64_t dl = 0ULL;
		clock_interval_to_deadline(500U, NSEC_PER_MSEC, &dl);
		(void)thread_call_enter1_delayed(gDpu.dfpsWatchCall, (thread_call_param_t)(uintptr_t)gen, dl);
	} else {
		gDpu.dfpsWatchActive = false;
		setDfpsWatchIrq(false);
	}
	IOLockUnlock(gDpu.dfpsLock);
	baldur_boot_log("baldur-dpu: dfps switched -> %uHz (H=%u V=%u pf=%u dsi_tot=%x intf_vp=%x pf_start=%x dr=%x)\r\n",
	                target_hz, plan.htotal, plan.vtotal, plan.fetch_lines,
	                plan.dsi_total, plan.intf_vsync_period, plan.intf_prog_fetch_start, plan.intf_prog_dr_start);
	if (notify_gop && baldur_gop_panel_rate_changed) {
		baldur_gop_panel_rate_changed(target_hz, gen, 0);
	}
	return 0;
}

extern "C" int
baldur_dpu_refresh_set(uint32_t target_hz)
{
	return baldur_dpu_refresh_set_ex(target_hz, true);
}

extern "C" bool
baldur_dpu_set_refresh_hz(uint32_t target_hz)
{
	return baldur_dpu_refresh_set_ex(target_hz, false) == 0;
}

extern "C" uint32_t
baldur_dpu_refresh_get(void)
{
	return __atomic_load_n(&gDpu.liveHz, __ATOMIC_ACQUIRE);
}

extern "C" bool
baldur_dpu_dfps_ready(void)
{
	return gDpu.timingCaptured && gDpu.timingCalibrated;
}

extern "C" uint32_t
baldur_dpu_dfps_gen(void)
{
	return __atomic_load_n(&gDpu.dfpsGen, __ATOMIC_ACQUIRE);
}

extern "C" uint32_t
baldur_dpu_dfps_rollbacks(void)
{
	return __atomic_load_n(&gDpu.dfpsRollbacks, __ATOMIC_ACQUIRE);
}

extern "C" uint32_t
baldur_dpu_live_hz(void)
{
	return __atomic_load_n(&gDpu.liveHz, __ATOMIC_ACQUIRE);
}

extern "C" size_t
baldur_dpu_format_timing(char *buf, size_t cap)
{
	if (!buf || !cap) return 0U;
	if (!gDpu.timingCaptured) {
		int n = snprintf(buf, cap, "uncaptured");
		return n > 0 ? ((size_t)n < cap ? (size_t)n : cap - 1U) : 0U;
	}
	const auto &d0 = gDpu.ablDsi[0];
	const auto &d1 = gDpu.ablDsi[1];
	const auto &i1 = gDpu.ablIntf[0];
	const auto &i2 = gDpu.ablIntf[1];
	int n = snprintf(buf, cap,
	    "cal=%u bad=0x%x W=%u D=%u "
	    "dsi0(ver=%x ctrl=%x st=%x fifo=%x vctl=%x ah=%x av=%x tot=%x hs=%x vs=%x/%x db=%x cmp=%x) "
	    "dsi1(ah=%x av=%x tot=%x hs=%x db=%x) "
	    "intf1(en=%x cfg=%x cfg2=%x hs=%x vp=%x vpw=%x dvs=%x dve=%x avs=%x ave=%x dhc=%x ahc=%x ddh=%x adh=%x skw=%x pf=%x snap=%x dr=%x avr=%x) "
	    "intf2(cfg=%x cfg2=%x hs=%x vp=%x dhc=%x ddh=%x pf=%x dr=%x)",
	    (unsigned)gDpu.timingCalibrated, gDpu.timingMismatch, gDpu.timingW, gDpu.timingD,
	    d0.hw_version, d0.ctrl, d0.status, d0.fifo_status, d0.video_ctrl,
	    d0.active_h, d0.active_v, d0.total, d0.hsync, d0.vsync_hpos, d0.vsync_vpos, d0.db_mode, d0.comp_ctrl,
	    d1.active_h, d1.active_v, d1.total, d1.hsync, d1.db_mode,
	    i1.timing_en, i1.config, i1.config2, i1.hsync_ctl, i1.vsync_period, i1.vsync_pulse,
	    i1.disp_v_start, i1.disp_v_end, i1.act_v_start, i1.act_v_end,
	    i1.disp_hctl, i1.act_hctl, i1.disp_data_hctl, i1.act_data_hctl,
	    i1.hsync_skew, i1.prog_fetch_start, i1.prog_flush_snap, i1.prog_dr_start, i1.avr_control,
	    i2.config, i2.config2, i2.hsync_ctl, i2.vsync_period, i2.disp_hctl, i2.disp_data_hctl,
	    i2.prog_fetch_start, i2.prog_dr_start);
	return n > 0 ? ((size_t)n < cap ? (size_t)n : cap - 1U) : 0U;
}

extern "C" size_t
baldur_dpu_format_dfps_status(char *buf, size_t cap)
{
	if (!buf || !cap) return 0U;
	int n = snprintf(buf, cap,
	    "cal=%u bad=0x%x base=%uHz live=%uHz target=%uHz meas=%u.%03uHz vt=%u sw=%u rb=%u ur=%u/%u note=%s",
	    (unsigned)gDpu.timingCalibrated, gDpu.timingMismatch, gDpu.baseHz,
	    __atomic_load_n(&gDpu.liveHz, __ATOMIC_ACQUIRE), gDpu.dfpsTargetHz,
	    gDpu.dfpsMeasuredMHz / 1000U, gDpu.dfpsMeasuredMHz % 1000U,
	    gDpu.liveVtotal, gDpu.dfpsSwitches, gDpu.dfpsRollbacks,
	    __atomic_load_n(&gIrq.panelRawUr[0], __ATOMIC_RELAXED),
	    __atomic_load_n(&gIrq.panelRawUr[1], __ATOMIC_RELAXED),
	    gDpu.dfpsNote);
	return n > 0 ? ((size_t)n < cap ? (size_t)n : cap - 1U) : 0U;
}

extern "C" bool
baldur_dpu_direct_start(uint64_t panel_pa, uint32_t width, uint32_t height, uint32_t stride, uint32_t mode)
{
	if (gDpu.live || gDpu.tried || mode == 0U) {
		return gDpu.live;
	}
	gDpu.tried = true;
	gDpu.panel = (uint32_t)panel_pa;
	gDpu.width = width;
	gDpu.height = height;
	gDpu.stride = stride;

	if (!mapMmio(gDpu.mdss, BALDUR_DPU_MDSS_PA, BALDUR_DPU_MDSS_SIZE) ||
	    !mapMmio(gDpu.smmu, BALDUR_DPU_SMMU_PA, BALDUR_DPU_SMMU_SIZE)) {
		snprintf(gDpu.status, sizeof(gDpu.status), "refused:mmio-map");
		baldur_boot_log("baldur-dpu: REFUSED MMIO map failed\r\n");
		return false;
	}

	struct baldur_dpu_vig_regs vig[2] = {};
	for (unsigned p = 0U; p < 2U; ++p) {
		const uint32_t r = kVigRec0[p];
		vig[p].addr   = rd(gDpu.mdss.va, r + BALDUR_DPU_REC_ADDR);
		vig[p].stride = rd(gDpu.mdss.va, r + BALDUR_DPU_REC_STRIDE);
		vig[p].size   = rd(gDpu.mdss.va, r + BALDUR_DPU_REC_SIZE);
		vig[p].xy     = rd(gDpu.mdss.va, r + BALDUR_DPU_REC_XY);
	}

	struct baldur_dpu_ctl_regs ctls[BALDUR_DPU_CTL_COUNT] = {};
	for (unsigned c = 0U; c < BALDUR_DPU_CTL_COUNT; ++c) {
		const uint32_t co = BALDUR_DPU_CTL_BASE + c * BALDUR_DPU_CTL_STEP;
		ctls[c].layer0       = rd(gDpu.mdss.va, co + BALDUR_DPU_CTL_LAYER0);
		ctls[c].layer1       = rd(gDpu.mdss.va, co + BALDUR_DPU_CTL_LAYER1);
		ctls[c].top          = rd(gDpu.mdss.va, co + BALDUR_DPU_CTL_TOP);
		ctls[c].flush        = rd(gDpu.mdss.va, co + BALDUR_DPU_CTL_FLUSH);
		ctls[c].intf_active  = rd(gDpu.mdss.va, co + BALDUR_DPU_CTL_INTF_ACTIVE);
		ctls[c].fetch_active = rd(gDpu.mdss.va, co + BALDUR_DPU_CTL_FETCH_ACTIVE);
	}

	gDpu.ctlIdx = baldur_dpu_pick_active_ctl(ctls);
	if (gDpu.ctlIdx >= 0) {
		gDpu.ctlOff = BALDUR_DPU_CTL_BASE + (uint32_t)gDpu.ctlIdx * BALDUR_DPU_CTL_STEP;
	}

	/* Capture both sides at boot. A programmed address alone is not evidence
	 * that a dual-DSI flip has reached scanout. Read only the inherited
	 * VIG blocks here while the panel clocks are known to be running. */
	const uint32_t current0 = rd(gDpu.mdss.va, kVigRec0[0] + BALDUR_DPU_REC_CURRENT_ADDR);
	const uint32_t current1 = rd(gDpu.mdss.va, kVigRec0[1] + BALDUR_DPU_REC_CURRENT_ADDR);
	const bool pair = baldur_dpu_validate_vig_pair(width, height, stride, gDpu.panel, vig);
	const struct baldur_dpu_ctl_regs none = {};
	const auto &ctl = gDpu.ctlIdx >= 0 ? ctls[gDpu.ctlIdx] : none;
	snprintf(gDpu.census, sizeof(gDpu.census),
	         "DPU13 route pair=%u ctl=%d size=%x/%x xy=%x/%x stride=%x/%x layer=%x/%x fetch=%x intf=%x top=%x boot=%x/%x current=%x/%x",
	         (unsigned)pair, gDpu.ctlIdx, vig[0].size, vig[1].size, vig[0].xy, vig[1].xy,
	         vig[0].stride, vig[1].stride, ctl.layer0, ctl.layer1, ctl.fetch_active, ctl.intf_active, ctl.top,
	         vig[0].addr, vig[1].addr, current0, current1);
	__atomic_store_n(&gDpu.censusLen, (uint32_t)strlen(gDpu.census), __ATOMIC_RELEASE);

	capturePanelTiming();
	dispStandbyInitOnce();
	ensureVsyncIrqAttached();
	probeLiveTimingAndRefresh();

	if (baldur_apps_smmu_lock() != 0) {
		snprintf(gDpu.status, sizeof(gDpu.status), "refused:smmu-lock");
		return false;
	}

	const uint32_t id0 = rd(gDpu.smmu.va, 0x20U);
	const uint32_t id1 = rd(gDpu.smmu.va, 0x24U);
	const uint32_t id2 = rd(gDpu.smmu.va, 0x28U);
	const uint32_t nsmr = id0 & 0xFFU;
	const uint32_t ncb  = id1 & 0xFFU;
	const uint32_t page = (id1 & (1U << 31)) ? 0x10000U : 0x1000U;
	const uint32_t numpage = 1U << (((id1 >> 28) & 7U) + 1U);
	const bool smmuGeomOk = ((id1 >> 31) == 0U && nsmr > 0U && ncb >= 3U && ncb <= 128U &&
	    numpage <= 128U && (uint64_t)(numpage + ncb) * page <= BALDUR_DPU_SMMU_SIZE);

	uint32_t smrs[128] = {}, s2crs[128] = {}, sctlrs[128] = {};
	const uint32_t scan = (nsmr < 128U) ? nsmr : 128U;
	uint32_t smrIdx = ~0U, oldS2cr = 0U, oldBank = ~0U, freeCand = ~0U;
	if (smmuGeomOk) {
		for (uint32_t i = 0U; i < scan; ++i) {
			smrs[i]  = rd(gDpu.smmu.va, 0x800U + 4U * i);
			s2crs[i] = rd(gDpu.smmu.va, 0xC00U + 4U * i);
		}
		for (uint32_t b = 0U; b < ncb; ++b) {
			sctlrs[b] = rd(gDpu.smmu.va, (numpage + b) * page);
			if (baldur_apps_smmu_cb_owner(b) != BALDUR_SMMU_OWNER_FREE) {
				sctlrs[b] |= 1U;
			}
		}
		oldBank = baldur_dpu_find_smr_bank(smrs, s2crs, scan, ncb, BALDUR_DPU_SMMU_SID, &smrIdx, &oldS2cr);
		if (oldBank == ~0U) {
			oldBank = baldur_dpu_find_smr_bank(smrs, s2crs, scan, ncb, BALDUR_DPU_SMMU_SID_ALT, &smrIdx, &oldS2cr);
		}
		freeCand = baldur_dpu_pick_free_bank(smrs, s2crs, scan, sctlrs, ncb);
	}

	sampleOverlay(ctls, pair, smrs, s2crs, smmuGeomOk ? scan : 0U, sctlrs, ncb, numpage * page, mode);
	baldur_boot_log("baldur-dpu: census %s cb%u smr=%u s2cr=%x id0=%x id1=%x id2=%x free=%u hz=%u vt=%u int2_gdsc=%08x layers=%u(%s)\r\n",
	                gDpu.census,
	                oldBank == BALDUR_DPU_SMMU_BYPASS_BANK ? 998U : (oldBank < ncb ? oldBank : 999U),
	                smrIdx < scan ? smrIdx : 999U, oldS2cr, id0, id1, id2,
	                freeCand < ncb ? freeCand : 999U, gDpu.liveHz, gDpu.liveVtotal,
	                gDpu.int2Gdsc, gLayers.mode, gLayers.status);

	if (mode < 2U) {
		baldur_apps_smmu_unlock();
		snprintf(gDpu.status, sizeof(gDpu.status), "census-only(hz=%u)", gDpu.liveHz);
		// Publish only after ruling out the direct scanout and DMA writers.
		if (mode == 1U && gDpu.ctlIdx == 0 && pair && gDpu.panel == BALDUR_SPLASH_FB_PA &&
		    __atomic_load_n(&gOverlayMode, __ATOMIC_ACQUIRE) == 1U && gLayers.mode == 0U) {
			__atomic_store_n(&gVigEligible, true, __ATOMIC_RELEASE);
		}
		int extSmmu = 0;
		if (PE_parse_boot_argn("dpu-ext-smmu", &extSmmu, sizeof(extSmmu)) &&
		    (extSmmu == 1 || extSmmu == 2)) {
			(void)baldur_dpu_ext_smmu_set(extSmmu);
		}
		return false;
	}
	if (!pair) {
		baldur_apps_smmu_unlock();
		snprintf(gDpu.status, sizeof(gDpu.status), "refused:vig-mismatch");
		baldur_boot_log("baldur-dpu: REFUSED VIG mismatch (want pa=%#x %ux%u s=%u)\r\n",
		                gDpu.panel, width, height, stride);
		return false;
	}
	const bool oldValid = (oldBank < ncb || oldBank == BALDUR_DPU_SMMU_BYPASS_BANK);
	if (gDpu.ctlIdx < 0 || !smmuGeomOk || !oldValid) {
		baldur_apps_smmu_unlock();
		snprintf(gDpu.status, sizeof(gDpu.status), "refused:ctl%d-smr%u", gDpu.ctlIdx, oldBank);
		return false;
	}

	const uint32_t newBank = freeCand;
	if (newBank >= ncb) {
		baldur_apps_smmu_unlock();
		snprintf(gDpu.status, sizeof(gDpu.status), "refused:no-free-cb");
		return false;
	}

	gDpu.oldBank = oldBank;
	gDpu.newBank = newBank;
	gDpu.smrIdx  = smrIdx;
	gDpu.oldS2cr = oldS2cr;
	gDpu.cbVa    = gDpu.smmu.va + (uintptr_t)(numpage + newBank) * page;

	const uint64_t panelBytes = (uint64_t)stride * height;
	const size_t totalBytes = (size_t)BALDUR_DPU_PT_TOTAL_PAGES * 0x1000U;
	gDpu.ptBuf = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
	    kernel_task,
	    static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous) | static_cast<IOOptionBits>(kIODirectionInOut),
	    totalBytes, ((UINT64_C(1) << 36) - 1ULL) & ~static_cast<uint64_t>(PAGE_MASK));
	if (!gDpu.ptBuf || gDpu.ptBuf->prepare(kIODirectionInOut) != kIOReturnSuccess) {
		baldur_apps_smmu_unlock();
		snprintf(gDpu.status, sizeof(gDpu.status), "refused:pt-alloc");
		return false;
	}
	IOByteCount segLen = 0;
	gDpu.ptPa = gDpu.ptBuf->getPhysicalSegment(0, &segLen, kIOMemoryMapperNone);
	gDpu.ptVa = reinterpret_cast<uintptr_t>(gDpu.ptBuf->getBytesNoCopy());
	if (!gDpu.ptPa || !gDpu.ptVa || segLen < totalBytes ||
	    !baldur_dpu_pt_init_tables(reinterpret_cast<uint64_t *>(gDpu.ptVa), gDpu.ptPa, gDpu.panel, panelBytes)) {
		baldur_apps_smmu_unlock();
		snprintf(gDpu.status, sizeof(gDpu.status), "refused:pt-init");
		return false;
	}
	cleanRange(gDpu.ptVa, totalBytes);

	/* Program fresh high context bank offline, then atomically flip S2CR[smrIdx] -> newBank. */
	const uint32_t oasCode = (id2 >> 4) & 7U;
	const uint32_t tcr2Val = BALDUR_DPU_SMMU_TCR2_PA(oasCode <= 5U ? oasCode : 2U);
	wr(gDpu.smmu.va, 0x1800U + 4U * newBank, BALDUR_DPU_SMMU_CBA2R_VA64);
	wr(gDpu.smmu.va, 0x1000U + 4U * newBank, BALDUR_DPU_SMMU_CBAR_S1_BYP);
	wr(gDpu.cbVa, 0x10U, tcr2Val);
	wr(gDpu.cbVa, 0x30U, BALDUR_DPU_SMMU_TCR_64GB);
	wr(gDpu.cbVa, 0x20U, (uint32_t)(gDpu.ptPa & 0xFFFFFFFFULL));
	wr(gDpu.cbVa, 0x24U, (uint32_t)(gDpu.ptPa >> 32));
	wr(gDpu.cbVa, 0x28U, 0U);
	wr(gDpu.cbVa, 0x2CU, 0U);
	wr(gDpu.cbVa, 0x38U, BALDUR_DPU_SMMU_MAIR0);
	wr(gDpu.cbVa, 0x3CU, 0U);
	if (!tlbInvalidate(gDpu.cbVa)) {
		/* The new bank is still disabled and the firmware stream is untouched. */
		wr(gDpu.cbVa, 0x20U, 0U);
		wr(gDpu.cbVa, 0x24U, 0U);
		baldur_apps_smmu_unlock();
		gDpu.ptBuf->complete(kIODirectionInOut);
		gDpu.ptBuf->release();
		gDpu.ptBuf = nullptr;
		gDpu.ptPa = gDpu.ptVa = 0;
		snprintf(gDpu.status, sizeof(gDpu.status), "refused:cb%u-tlb-sync", newBank);
		baldur_boot_log("baldur-dpu: %s\r\n", gDpu.status);
		return false;
	}
	wr(gDpu.cbVa, 0x58U, rd(gDpu.cbVa, 0x58U));
	wr(gDpu.cbVa, 0x00U, BALDUR_DPU_SMMU_SCTLR_ON);

	const uint32_t rbSctlr = rd(gDpu.cbVa, 0x00U);
	if ((rbSctlr & 1U) == 0U) {
		wr(gDpu.cbVa, 0x00U, 0U);
		baldur_apps_smmu_unlock();
		snprintf(gDpu.status, sizeof(gDpu.status), "refused:cb%u-rb=%x", newBank, rbSctlr);
		return false;
	}

	const uint32_t newS2cr = baldur_dpu_smmu_s2cr_for_bank(oldS2cr, newBank);
	const uint32_t f0 = rd(gDpu.mdss.va, BALDUR_DPU_INTF1_BASE + BALDUR_DPU_INTF_FRAME_COUNT);
	wr(gDpu.smmu.va, 0xC00U + 4U * smrIdx, newS2cr);
	const uint32_t rbS2cr = rd(gDpu.smmu.va, 0xC00U + 4U * smrIdx);
	baldur_apps_smmu_reserve_cb(newBank, BALDUR_SMMU_OWNER_DPU);
	baldur_apps_smmu_unlock();

	if ((rbS2cr & 0xFFU) != newBank || ((rbS2cr >> 16) & 3U) != 0U) {
		bankBack();
		snprintf(gDpu.status, sizeof(gDpu.status), "refused:s2cr%u-rb=%x", smrIdx, rbS2cr);
		return false;
	}

	for (int i = 0; i < 60; ++i) {
		IOSleep(1);
		if (rd(gDpu.cbVa, 0x58U) & BALDUR_DPU_SMMU_FSR_FAULT) {
			break;
		}
	}
	const uint32_t fsr = rd(gDpu.cbVa, 0x58U);
	const uint32_t f1 = rd(gDpu.mdss.va, BALDUR_DPU_INTF1_BASE + BALDUR_DPU_INTF_FRAME_COUNT);
	if ((fsr & BALDUR_DPU_SMMU_FSR_FAULT) != 0U || f1 == f0) {
		const uint32_t farHi = rd(gDpu.cbVa, 0x64U);
		const uint32_t farLo = rd(gDpu.cbVa, 0x60U);
		bankBack();
		snprintf(gDpu.status, sizeof(gDpu.status), "reverted:cb%u-fsr=%x-far=%x%08x-f=%u->%u",
		         newBank, fsr, farHi, farLo, f0, f1);
		baldur_boot_log("baldur-dpu: %s (reverted to CB%u)\r\n", gDpu.status, oldBank);
		return false;
	}

	uint32_t flushRem = 0U;
	if (!probeFlushMode(&flushRem) || (rd(gDpu.cbVa, 0x58U) & BALDUR_DPU_SMMU_FSR_FAULT) != 0U) {
		const uint32_t fsr2 = rd(gDpu.cbVa, 0x58U);
		bankBack();
		snprintf(gDpu.status, sizeof(gDpu.status), "reverted:ctl%d-flush=%x-fsr=%x",
		         gDpu.ctlIdx, flushRem, fsr2);
		baldur_boot_log("baldur-dpu: %s\r\n", gDpu.status);
		return false;
	}

	gDpu.live = true;
	__atomic_store_n(&native_ufs_dpu_state,
	    (1U << 31) | ((uint32_t)gDpu.ctlIdx << 16) | (gDpu.needCtlStart ? 0x100U : 0U) | gDpu.newBank,
	    __ATOMIC_RELEASE);
	snprintf(gDpu.status, sizeof(gDpu.status), "ACTIVE(cb=%u<-%u,smr=%u,ctl=%d,mask=0x%x,hz=%u,vt=%u)",
	         gDpu.newBank, gDpu.oldBank, gDpu.smrIdx, gDpu.ctlIdx, gDpu.flushMask, gDpu.liveHz, gDpu.liveVtotal);
	baldur_boot_log("baldur-dpu: %s\r\n", gDpu.status);
	return true;
}

/* ---- External DP SMMU Zero-Copy Phase 1 (SID 0x0800 CB takeover) & Phase 2A (4-slot LRU) ---- */
static IOLock *
extSmmuEnsureLock(void)
{
	IOLock *l = __atomic_load_n(&gDpu.extSmmuLock, __ATOMIC_ACQUIRE);
	if (l) return l;
	IOLock *fresh = IOLockAlloc();
	if (!fresh) return nullptr;
	IOLockLock(fresh);
	IOLock *exp = nullptr;
	if (__atomic_compare_exchange_n(&gDpu.extSmmuLock, &exp, fresh, false,
	                                __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
		baldur_dpu_zc_init(&gDpu.zc);
		IOLockUnlock(fresh);
		return fresh;
	}
	IOLockUnlock(fresh);
	IOLockFree(fresh);
	return exp;
}

static bool
extSmmuTakeoverLocked(void)
{
	if (gDpu.extSmmuLive) return true;
	(void)mapMmio(gDpu.dispCc, BALDUR_DISPCC_PA, BALDUR_DISPCC_SIZE);
	(void)mapMmio(gDpu.gccDispAhb, BALDUR_GCC_PA + 0x27000ULL, 0x1000ULL);
	if (gDpu.live || !gDpu.mdss.va || !gDpu.smmu.va || !panelAwake() || !mdssClocksAlive()) {
		return false;
	}
	if (baldur_apps_smmu_lock() != 0) {
		return false;
	}

	const uint32_t id0 = rd(gDpu.smmu.va, 0x20U);
	const uint32_t id1 = rd(gDpu.smmu.va, 0x24U);
	const uint32_t id2 = rd(gDpu.smmu.va, 0x28U);
	const uint32_t nsmr = id0 & 0xFFU;
	const uint32_t ncb  = id1 & 0xFFU;
	const uint32_t page = (id1 & (1U << 31)) ? 0x10000U : 0x1000U;
	const uint32_t numpage = 1U << (((id1 >> 28) & 7U) + 1U);
	const bool smmuGeomOk = ((id1 >> 31) == 0U && nsmr > 0U && ncb >= 3U && ncb <= 128U &&
	    numpage <= 128U && (uint64_t)(numpage + ncb) * page <= BALDUR_DPU_SMMU_SIZE);
	if (!smmuGeomOk) {
		baldur_apps_smmu_unlock();
		return false;
	}

	uint32_t smrs[128] = {}, s2crs[128] = {}, sctlrs[128] = {};
	const uint32_t scan = (nsmr < 128U) ? nsmr : 128U;
	for (uint32_t i = 0U; i < scan; ++i) {
		smrs[i]  = rd(gDpu.smmu.va, 0x800U + 4U * i);
		s2crs[i] = rd(gDpu.smmu.va, 0xC00U + 4U * i);
	}
	for (uint32_t b = 0U; b < ncb; ++b) {
		sctlrs[b] = rd(gDpu.smmu.va, (numpage + b) * page);
		if (baldur_apps_smmu_cb_owner(b) != BALDUR_SMMU_OWNER_FREE) {
			sctlrs[b] |= 1U;
		}
	}
	uint32_t smrIdx = ~0U, oldS2cr = 0U;
	uint32_t oldBank = baldur_dpu_find_smr_bank(smrs, s2crs, scan, ncb, BALDUR_DPU_SMMU_SID, &smrIdx, &oldS2cr);
	if (oldBank == ~0U) {
		oldBank = baldur_dpu_find_smr_bank(smrs, s2crs, scan, ncb, BALDUR_DPU_SMMU_SID_ALT, &smrIdx, &oldS2cr);
	}
	const uint32_t newBank = baldur_dpu_pick_free_bank(smrs, s2crs, scan, sctlrs, ncb);
	const bool oldValid = (oldBank < ncb || oldBank == BALDUR_DPU_SMMU_BYPASS_BANK);
	if (!oldValid || newBank >= ncb) {
		baldur_apps_smmu_unlock();
		baldur_boot_log("baldur-dpu: ext-smmu refused old=%u free=%u\r\n", oldBank, newBank);
		return false;
	}

	const size_t totalBytes = (size_t)BALDUR_DPU_PT_TOTAL_PAGES * 0x1000U;
	if (!gDpu.ptBuf) {
		gDpu.ptBuf = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
		    kernel_task,
		    static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous) | static_cast<IOOptionBits>(kIODirectionInOut),
		    totalBytes, ((UINT64_C(1) << 36) - 1ULL) & ~static_cast<uint64_t>(PAGE_MASK));
		if (!gDpu.ptBuf || gDpu.ptBuf->prepare(kIODirectionInOut) != kIOReturnSuccess) {
			if (gDpu.ptBuf) { gDpu.ptBuf->release(); gDpu.ptBuf = nullptr; }
			baldur_apps_smmu_unlock();
			return false;
		}
		IOByteCount segLen = 0;
		gDpu.ptPa = gDpu.ptBuf->getPhysicalSegment(0, &segLen, kIOMemoryMapperNone);
		gDpu.ptVa = reinterpret_cast<uintptr_t>(gDpu.ptBuf->getBytesNoCopy());
		if (!gDpu.ptPa || !gDpu.ptVa || segLen < totalBytes) {
			gDpu.ptBuf->complete(kIODirectionInOut);
			gDpu.ptBuf->release();
			gDpu.ptBuf = nullptr;
			gDpu.ptPa = gDpu.ptVa = 0;
			baldur_apps_smmu_unlock();
			return false;
		}
	}

	const uint64_t panelBytes = (uint64_t)gDpu.stride * gDpu.height;
	if (!baldur_dpu_pt_init_tables(reinterpret_cast<uint64_t *>(gDpu.ptVa), gDpu.ptPa, gDpu.panel, panelBytes)) {
		baldur_apps_smmu_unlock();
		return false;
	}
	cleanRange(gDpu.ptVa, totalBytes);

	gDpu.oldBank = oldBank;
	gDpu.newBank = newBank;
	gDpu.smrIdx  = smrIdx;
	gDpu.oldS2cr = oldS2cr;
	gDpu.cbVa    = gDpu.smmu.va + (uintptr_t)(numpage + newBank) * page;

	const uint32_t oasCode = (id2 >> 4) & 7U;
	const uint32_t tcr2Val = BALDUR_DPU_SMMU_TCR2_PA(oasCode <= 5U ? oasCode : 2U);
	wr(gDpu.smmu.va, 0x1800U + 4U * newBank, BALDUR_DPU_SMMU_CBA2R_VA64);
	wr(gDpu.smmu.va, 0x1000U + 4U * newBank, BALDUR_DPU_SMMU_CBAR_S1_BYP);
	wr(gDpu.cbVa, 0x10U, tcr2Val);
	wr(gDpu.cbVa, 0x30U, BALDUR_DPU_SMMU_TCR_64GB);
	wr(gDpu.cbVa, 0x20U, (uint32_t)(gDpu.ptPa & 0xFFFFFFFFULL));
	wr(gDpu.cbVa, 0x24U, (uint32_t)(gDpu.ptPa >> 32));
	wr(gDpu.cbVa, 0x28U, 0U);
	wr(gDpu.cbVa, 0x2CU, 0U);
	wr(gDpu.cbVa, 0x38U, BALDUR_DPU_SMMU_MAIR0);
	wr(gDpu.cbVa, 0x3CU, 0U);
	if (!tlbInvalidate(gDpu.cbVa)) {
		wr(gDpu.cbVa, 0x20U, 0U);
		wr(gDpu.cbVa, 0x24U, 0U);
		baldur_apps_smmu_unlock();
		baldur_boot_log("baldur-dpu: ext-smmu cb%u tlb sync timeout\r\n", newBank);
		return false;
	}
	wr(gDpu.cbVa, 0x58U, rd(gDpu.cbVa, 0x58U));
	wr(gDpu.cbVa, 0x00U, BALDUR_DPU_SMMU_SCTLR_ON);
	const uint32_t rbSctlr = rd(gDpu.cbVa, 0x00U);
	if ((rbSctlr & 1U) == 0U) {
		wr(gDpu.cbVa, 0x00U, 0U);
		baldur_apps_smmu_unlock();
		baldur_boot_log("baldur-dpu: ext-smmu cb%u sctlr rb=%x\r\n", newBank, rbSctlr);
		return false;
	}

	const uint32_t newS2cr = baldur_dpu_smmu_s2cr_for_bank(oldS2cr, newBank);
	const uint32_t f0 = rd(gDpu.mdss.va, BALDUR_DPU_INTF1_BASE + BALDUR_DPU_INTF_FRAME_COUNT);
	wr(gDpu.smmu.va, 0xC00U + 4U * smrIdx, newS2cr);
	const uint32_t rbS2cr = rd(gDpu.smmu.va, 0xC00U + 4U * smrIdx);
	baldur_apps_smmu_reserve_cb(newBank, BALDUR_SMMU_OWNER_DPU);
	baldur_apps_smmu_unlock();

	if ((rbS2cr & 0xFFU) != newBank || ((rbS2cr >> 16) & 3U) != 0U) {
		if (baldur_apps_smmu_lock() == 0) {
			bankBackLocked();
			baldur_apps_smmu_unlock();
		}
		baldur_boot_log("baldur-dpu: ext-smmu s2cr%u rb=%x (want %x)\r\n", smrIdx, rbS2cr, newS2cr);
		return false;
	}

	/* Observe internal dual-DSI scanout across 60 ms without touching CTL0/VIG0/1. */
	for (int i = 0; i < 60; ++i) {
		IOSleep(1);
		if (rd(gDpu.cbVa, 0x58U) & BALDUR_DPU_SMMU_FSR_FAULT) {
			break;
		}
	}
	const uint32_t fsr = rd(gDpu.cbVa, 0x58U);
	const uint32_t f1 = rd(gDpu.mdss.va, BALDUR_DPU_INTF1_BASE + BALDUR_DPU_INTF_FRAME_COUNT);
	if ((fsr & BALDUR_DPU_SMMU_FSR_FAULT) != 0U || f1 == f0) {
		const uint32_t farHi = rd(gDpu.cbVa, 0x64U);
		const uint32_t farLo = rd(gDpu.cbVa, 0x60U);
		if (baldur_apps_smmu_lock() == 0) {
			bankBackLocked();
			baldur_apps_smmu_unlock();
		}
		baldur_boot_log("baldur-dpu: ext-smmu reverted cb%u fsr=%08x far=%08x%08x f=%u->%u\r\n",
		                newBank, fsr, farHi, farLo, f0, f1);
		return false;
	}

	baldur_dpu_zc_invalidate_all(&gDpu.zc);
	gDpu.extSmmuFaulted = false;
	__atomic_store_n(&gDpu.extSmmuLive, true, __ATOMIC_RELEASE);
	baldur_boot_log("baldur-dpu: ext-smmu ACTIVE cb%u<-cb%u smr=%u oas=%u id2=%x f=%u->%u\r\n",
	                newBank, oldBank, smrIdx, oasCode, id2, f0, f1);
	return true;
}

static bool
extSmmuTeardownLocked(void)
{
	if (!gDpu.extSmmuLive) return true;
	if (gDpu.smmuUsers != 0U || baldur_dpu_zc_active_count(&gDpu.zc) != 0U ||
	    gDpu.intSmmuActiveSlots != 0U) {
		return false;
	}
	__atomic_store_n(&gDpu.extSmmuLive, false, __ATOMIC_RELEASE);
	if (baldur_apps_smmu_lock() == 0) {
		bankBackLocked();
		baldur_apps_smmu_unlock();
	}
	baldur_dpu_zc_invalidate_all(&gDpu.zc);
	baldur_boot_log("baldur-dpu: ext-smmu reverted cleanly cb%u->cb%u\r\n", gDpu.newBank, gDpu.oldBank);
	return true;
}

static bool
dpuSmmuAcquireLocked(uint32_t userBit)
{
	if (__atomic_load_n(&gDpu.extSmmuFaulted, __ATOMIC_ACQUIRE)) {
		return false;
	}
	if (!gDpu.extSmmuLive && !extSmmuTakeoverLocked()) {
		return false;
	}
	gDpu.smmuUsers |= userBit;
	return true;
}

static void
dpuSmmuReleaseLocked(uint32_t userBit)
{
	gDpu.smmuUsers &= ~userBit;
	if (gDpu.smmuUsers == 0U && baldur_dpu_zc_active_count(&gDpu.zc) == 0U &&
	    gDpu.intSmmuActiveSlots == 0U) {
		(void)extSmmuTeardownLocked();
	}
}

extern "C" int
baldur_dpu_ext_smmu_set(int mode)
{
	if (mode < 0 || mode > 2) return EINVAL;
	IOLock *l = extSmmuEnsureLock();
	if (!l) return ENOMEM;
	IOLockLock(l);
	int rc = 0;
	if (mode == 0) {
		if (gDpu.extSmmuLive && baldur_dpu_zc_active_count(&gDpu.zc) != 0U) {
			/* Stop issuing new zero-copy flips immediately; caller retries once DMA2/3
			 * switches back to static physical slot or DP disconnects. */
			__atomic_store_n(&gDpu.extSmmuMode, 1, __ATOMIC_RELEASE);
			rc = EBUSY;
		} else {
			__atomic_store_n(&gDpu.extSmmuMode, 0, __ATOMIC_RELEASE);
			dpuSmmuReleaseLocked(kSmmuUserExtDp);
		}
	} else {
		if (!dpuSmmuAcquireLocked(kSmmuUserExtDp)) {
			__atomic_store_n(&gDpu.extSmmuMode, 0, __ATOMIC_RELEASE);
			rc = EIO;
		} else {
			__atomic_store_n(&gDpu.extSmmuMode, mode, __ATOMIC_RELEASE);
		}
	}
	IOLockUnlock(l);
	return rc;
}

extern "C" bool
baldur_dpu_int_smmu_acquire(void)
{
	IOLock *l = extSmmuEnsureLock();
	if (!l) return false;
	IOLockLock(l);
	const bool ok = dpuSmmuAcquireLocked(kSmmuUserIntLayers);
	IOLockUnlock(l);
	return ok;
}

static void
releaseInternalLocked(void)
{
	IOLock *l = __atomic_load_n(&gDpu.extSmmuLock, __ATOMIC_ACQUIRE);
	if (!l) return;
	IOLockLock(l);
	if (gDpu.ptVa && gDpu.intSmmuActiveSlots != 0U) {
		for (unsigned flat = 0U; flat < BALDUR_DPU_INT_TOTAL_SLOTS; ++flat) {
			if (!(gDpu.intSmmuActiveSlots & (1U << flat))) continue;
			const uintptr_t l3Va = gDpu.ptVa +
			    (uintptr_t)(BALDUR_DPU_PT_INT_L3_FIRST_PAGE + flat * BALDUR_DPU_INT_SLOT_L3_PER_SLOT) * 0x1000U;
			memset(reinterpret_cast<void *>(l3Va), 0, (size_t)BALDUR_DPU_INT_SLOT_PAGES * sizeof(uint64_t));
			cleanRange(l3Va, (size_t)BALDUR_DPU_INT_SLOT_PAGES * sizeof(uint64_t));
		}
		gDpu.intSmmuActiveSlots = 0U;
		if (gDpu.extSmmuLive && gDpu.cbVa && panelAwake() && mdssClocksAlive()) {
			(void)tlbInvalidate(gDpu.cbVa);
			gDpu.intTlbi++;
		}
	}
	dpuSmmuReleaseLocked(kSmmuUserIntLayers);
	IOLockUnlock(l);
}

extern "C" void
baldur_dpu_int_smmu_release(void)
{
	if (!gLayers.lock) return;
	IOLockLock(gLayers.lock);
	if (dropLayersLocked()) releaseInternalLocked();
	IOLockUnlock(gLayers.lock);
}

extern "C" bool
baldur_dpu_int_slot_map(unsigned layer, unsigned slot,
                        const uint64_t *pages, uint32_t page_count,
                        uint32_t *out_iova)
{
	if (out_iova) *out_iova = 0U;
	if (!pages || !page_count || page_count > BALDUR_DPU_INT_SLOT_PAGES ||
	    layer >= BALDUR_DPU_INT_LAYERS || slot >= BALDUR_DPU_INT_SLOTS_PER_LAYER || !out_iova) {
		return false;
	}
	IOLock *l = extSmmuEnsureLock();
	if (!l) return false;
	IOLockLock(l);
	if (!gDpu.extSmmuLive || !(gDpu.smmuUsers & kSmmuUserIntLayers) ||
	    __atomic_load_n(&gDpu.extSmmuFaulted, __ATOMIC_ACQUIRE) ||
	    !gDpu.ptVa || !gDpu.cbVa || !panelAwake() || !mdssClocksAlive()) {
		IOLockUnlock(l);
		return false;
	}
	const uint32_t fsr = rd(gDpu.cbVa, 0x58U);
	if ((fsr & BALDUR_DPU_SMMU_FSR_FAULT) != 0U) {
		gDpu.faults++;
		__atomic_store_n(&gDpu.extSmmuFaulted, true, __ATOMIC_RELEASE);
		IOLockUnlock(l);
		return false;
	}
	const uint32_t iova = baldur_dpu_pt_map_int_slot(
	    reinterpret_cast<uint64_t *>(gDpu.ptVa), layer, slot, pages, page_count);
	if (!iova) {
		IOLockUnlock(l);
		return false;
	}
	const unsigned flat = layer * BALDUR_DPU_INT_SLOTS_PER_LAYER + slot;
	const uintptr_t l3Va = gDpu.ptVa +
	    (uintptr_t)(BALDUR_DPU_PT_INT_L3_FIRST_PAGE + flat * BALDUR_DPU_INT_SLOT_L3_PER_SLOT) * 0x1000U;
	cleanRange(l3Va, (size_t)BALDUR_DPU_INT_SLOT_PAGES * sizeof(uint64_t));
	if (!tlbInvalidate(gDpu.cbVa)) {
		memset(reinterpret_cast<void *>(l3Va), 0, (size_t)BALDUR_DPU_INT_SLOT_PAGES * sizeof(uint64_t));
		cleanRange(l3Va, (size_t)BALDUR_DPU_INT_SLOT_PAGES * sizeof(uint64_t));
		IOLockUnlock(l);
		return false;
	}
	gDpu.intSmmuActiveSlots |= (1U << flat);
	gDpu.intTlbi++;
	*out_iova = iova;
	IOLockUnlock(l);
	return true;
}

extern "C" void
baldur_dpu_int_slot_unmap(unsigned layer, unsigned slot)
{
	if (layer >= BALDUR_DPU_INT_LAYERS || slot >= BALDUR_DPU_INT_SLOTS_PER_LAYER) return;
	IOLock *l = __atomic_load_n(&gDpu.extSmmuLock, __ATOMIC_ACQUIRE);
	if (!l) return;
	IOLockLock(l);
	const unsigned flat = layer * BALDUR_DPU_INT_SLOTS_PER_LAYER + slot;
	if (gDpu.ptVa && (gDpu.intSmmuActiveSlots & (1U << flat)) != 0U) {
		const uintptr_t l3Va = gDpu.ptVa +
		    (uintptr_t)(BALDUR_DPU_PT_INT_L3_FIRST_PAGE + flat * BALDUR_DPU_INT_SLOT_L3_PER_SLOT) * 0x1000U;
		memset(reinterpret_cast<void *>(l3Va), 0, (size_t)BALDUR_DPU_INT_SLOT_PAGES * sizeof(uint64_t));
		cleanRange(l3Va, (size_t)BALDUR_DPU_INT_SLOT_PAGES * sizeof(uint64_t));
		gDpu.intSmmuActiveSlots &= ~(1U << flat);
		if (gDpu.extSmmuLive && gDpu.cbVa && panelAwake() && mdssClocksAlive()) {
			(void)tlbInvalidate(gDpu.cbVa);
			gDpu.intTlbi++;
		}
	}
	IOLockUnlock(l);
}

extern "C" int
baldur_dpu_ext_smmu_get(void)
{
	return __atomic_load_n(&gDpu.extSmmuMode, __ATOMIC_ACQUIRE);
}

extern "C" bool
baldur_dpu_ext_smmu_zc_ready(void)
{
	return __atomic_load_n(&gDpu.extSmmuMode, __ATOMIC_ACQUIRE) == 2 &&
	       __atomic_load_n(&gDpu.extSmmuLive, __ATOMIC_ACQUIRE) &&
	       !__atomic_load_n(&gDpu.extSmmuFaulted, __ATOMIC_ACQUIRE);
}

extern "C" bool
baldur_dpu_ext_zc_map(uint64_t cookie, uint64_t base_off,
                      const uint64_t *pages, uint32_t page_count,
                      uint32_t *out_iova, int *out_slot)
{
	if (out_iova) *out_iova = 0U;
	if (out_slot) *out_slot = -1;
	if (!baldur_dpu_ext_smmu_zc_ready() || !pages || !page_count ||
	    page_count > BALDUR_DPU_SLOT_PAGES || !out_iova || !out_slot) {
		return false;
	}
	IOLock *l = extSmmuEnsureLock();
	if (!l) return false;
	IOLockLock(l);
	if (!gDpu.extSmmuLive || gDpu.extSmmuMode != 2 || !gDpu.ptVa || !gDpu.cbVa) {
		gDpu.zcFallbacks++;
		IOLockUnlock(l);
		return false;
	}
	const uint32_t fsr = rd(gDpu.cbVa, 0x58U);
	if ((fsr & BALDUR_DPU_SMMU_FSR_FAULT) != 0U) {
		gDpu.faults++;
		const uint32_t farHi = rd(gDpu.cbVa, 0x64U);
		const uint32_t farLo = rd(gDpu.cbVa, 0x60U);
		__atomic_store_n(&gDpu.extSmmuFaulted, true, __ATOMIC_RELEASE);
		__atomic_store_n(&gDpu.extSmmuMode, 0, __ATOMIC_RELEASE);
		gDpu.zcFallbacks++;
		baldur_boot_log("baldur-dpu: ext-smmu FAULT #%u fsr=%08x far=%08x%08x\r\n",
		                gDpu.faults, fsr, farHi, farLo);
		IOLockUnlock(l);
		return false;
	}

	const uint64_t paHash = baldur_dpu_zc_hash_pages(pages, page_count);
	bool hit = false;
	const int slot = baldur_dpu_zc_lookup_or_pick(&gDpu.zc, cookie, base_off, page_count,
	                                              paHash, &hit);
	if (slot < 0) {
		gDpu.zcFallbacks++;
		IOLockUnlock(l);
		return false;
	}
	uint32_t iova = 0U;
	if (hit) {
		iova = gDpu.zc.slots[slot].iova;
	} else {
		iova = baldur_dpu_pt_map_slot(reinterpret_cast<uint64_t *>(gDpu.ptVa),
		                              (unsigned)slot, pages, page_count);
		if (!iova) {
			gDpu.zcFallbacks++;
			IOLockUnlock(l);
			return false;
		}
		const uintptr_t l3Va = gDpu.ptVa +
		    (uintptr_t)(BALDUR_DPU_PT_L3_FIRST_PAGE + (unsigned)slot * BALDUR_DPU_SLOT_L3_PER_SLOT) * 0x1000U;
		cleanRange(l3Va, (size_t)BALDUR_DPU_SLOT_PAGES * sizeof(uint64_t));
		if (!tlbInvalidate(gDpu.cbVa)) {
			memset(reinterpret_cast<void *>(l3Va), 0, (size_t)BALDUR_DPU_SLOT_PAGES * sizeof(uint64_t));
			cleanRange(l3Va, (size_t)BALDUR_DPU_SLOT_PAGES * sizeof(uint64_t));
			gDpu.zcFallbacks++;
			baldur_boot_log("baldur-dpu: ext-smmu slot=%d TLB sync timeout\r\n", slot);
			IOLockUnlock(l);
			return false;
		}
		gDpu.zcTlbi++;
	}
	if (!baldur_dpu_zc_commit(&gDpu.zc, slot, cookie, base_off, page_count,
	                          paHash, iova)) {
		gDpu.zcFallbacks++;
		IOLockUnlock(l);
		return false;
	}
	*out_iova = iova;
	*out_slot = slot;
	IOLockUnlock(l);
	return true;
}

extern "C" void
baldur_dpu_ext_zc_latched(int latched_slot)
{
	IOLock *l = __atomic_load_n(&gDpu.extSmmuLock, __ATOMIC_ACQUIRE);
	if (!l) return;
	IOLockLock(l);
	(void)baldur_dpu_zc_on_latched(&gDpu.zc, latched_slot);
	if (latched_slot >= 0) gDpu.zcFlips++;
	IOLockUnlock(l);
}

extern "C" void
baldur_dpu_ext_zc_cancel(void)
{
	IOLock *l = __atomic_load_n(&gDpu.extSmmuLock, __ATOMIC_ACQUIRE);
	if (!l) return;
	IOLockLock(l);
	baldur_dpu_zc_cancel_pending(&gDpu.zc);
	IOLockUnlock(l);
}

extern "C" void
baldur_dpu_ext_zc_reset_active(void)
{
	IOLock *l = __atomic_load_n(&gDpu.extSmmuLock, __ATOMIC_ACQUIRE);
	if (!l) return;
	IOLockLock(l);
	(void)baldur_dpu_zc_on_latched(&gDpu.zc, -1);
	if (gDpu.extSmmuLive && (gDpu.extSmmuFaulted || gDpu.extSmmuMode == 0)) {
		dpuSmmuReleaseLocked(kSmmuUserExtDp);
	}
	IOLockUnlock(l);
}

extern "C" size_t
baldur_dpu_ext_smmu_format(char *buf, size_t cap)
{
	if (!buf || cap < 32U) return 0U;
	uint32_t fsr = __atomic_load_n(&gDpu.lastExtFsr, __ATOMIC_RELAXED);
	IOLock *l = __atomic_load_n(&gDpu.extSmmuLock, __ATOMIC_ACQUIRE);
	if (l && IOLockTryLock(l)) {
		if (gDpu.extSmmuLive && gDpu.cbVa && panelAwake() && mdssClocksAlive()) {
			fsr = rd(gDpu.cbVa, 0x58U);
			__atomic_store_n(&gDpu.lastExtFsr, fsr, __ATOMIC_RELAXED);
		}
		IOLockUnlock(l);
	}
	int n = snprintf(buf, cap,
	    "mode=%d live=%u cb=%u old_cb=%u smr=%u fsr=%08x faults=%u zc_hits=%llu zc_misses=%llu zc_evict=%llu zc_same=%llu zc_tlbi=%llu zc_flips=%llu zc_fallback=%llu zc_guard=%llu zc_drain=%llu shown=%d pending=%d",
	    __atomic_load_n(&gDpu.extSmmuMode, __ATOMIC_ACQUIRE),
	    (unsigned)__atomic_load_n(&gDpu.extSmmuLive, __ATOMIC_ACQUIRE),
	    gDpu.newBank, gDpu.oldBank, gDpu.smrIdx, fsr, gDpu.faults,
	    (unsigned long long)gDpu.zc.hits, (unsigned long long)gDpu.zc.misses,
	    (unsigned long long)gDpu.zc.evictions, (unsigned long long)gDpu.zc.same_slot_rejects,
	    (unsigned long long)gDpu.zcTlbi,
	    (unsigned long long)gDpu.zcFlips, (unsigned long long)gDpu.zcFallbacks,
	    (unsigned long long)__atomic_load_n(&gDpu.zcGuardWaits, __ATOMIC_RELAXED),
	    (unsigned long long)__atomic_load_n(&gDpu.zcDrainWaits, __ATOMIC_RELAXED),
	    gDpu.zc.shown_slot, gDpu.zc.pending_slot);
	return n > 0 ? ((size_t)n < cap ? (size_t)n : cap - 1U) : 0U;
}

extern "C" uint32_t
native_ufs_dpu_map(unsigned slot, const uint64_t *pages, unsigned count)
{
	if (!gDpu.live || !gDpu.ptVa) {
		return 0U;
	}
	uint64_t *pt = reinterpret_cast<uint64_t *>(gDpu.ptVa);
	const uint32_t iova = baldur_dpu_pt_map_slot(pt, slot, pages, count);
	if (!iova) {
		return 0U;
	}
	const uintptr_t l3Va = gDpu.ptVa +
	    (uintptr_t)(BALDUR_DPU_PT_L3_FIRST_PAGE + slot * BALDUR_DPU_SLOT_L3_PER_SLOT) * 0x1000U;
	cleanRange(l3Va, (size_t)BALDUR_DPU_SLOT_PAGES * sizeof(uint64_t));
	if (!tlbInvalidate(gDpu.cbVa)) {
		/* Only idle slots can be remapped. The caller can now release the
		 * failed pages. A retry rewrites the slot and must sync it again. */
		memset(reinterpret_cast<void *>(l3Va), 0, (size_t)BALDUR_DPU_SLOT_PAGES * sizeof(uint64_t));
		cleanRange(l3Va, (size_t)BALDUR_DPU_SLOT_PAGES * sizeof(uint64_t));
		baldur_boot_log("baldur-dpu: CB%u slot=%u TLB sync timeout\r\n", gDpu.newBank, slot);
		return 0U;
	}
	return iova;
}

extern "C" bool
baldur_dpu_faulted(void)
{
	if (!gDpu.live || !panelAwake() || !mdssClocksAlive()) {
		return !gDpu.live;
	}
	const uint32_t fsr = rd(gDpu.cbVa, 0x58U);
	if ((fsr & BALDUR_DPU_SMMU_FSR_FAULT) == 0U) {
		return false;
	}
	gDpu.faults++;
	const uint32_t farHi = rd(gDpu.cbVa, 0x64U);
	const uint32_t farLo = rd(gDpu.cbVa, 0x60U);
	baldur_boot_log("baldur-dpu: SMMU FAULT #%u FSR=%08x FAR=%08x%08x -> reverting to CB%u\r\n",
	                gDpu.faults, fsr, farHi, farLo, gDpu.oldBank);
	snprintf(gDpu.status, sizeof(gDpu.status), "fault-reverted(#%u,fsr=%x)", gDpu.faults, fsr);
	gDpu.live = false;
	__atomic_store_n(&native_ufs_dpu_state, 0U, __ATOMIC_RELEASE);
	writePipesAndFlush(gDpu.panel, gDpu.stride);
	(void)waitFlushClear(BALDUR_DPU_FLUSH_VIG01, 60);
	bankBack();
	return true;
}

extern "C" bool
baldur_dpu_flip(uint32_t iova, uint32_t stride)
{
	if (!iova || !gDpu.live || !panelAwake() || !mdssClocksAlive() || baldur_dpu_faulted()) {
		return false;
	}
	writePipesAndFlush(iova, stride ? stride : gDpu.stride);
	gDpu.flips++;
	return true;
}

extern "C" bool
baldur_dpu_flush_pending(uint32_t *raw_flush)
{
	if (!gDpu.live || !panelAwake() || !mdssClocksAlive() || baldur_dpu_faulted()) {
		if (raw_flush) {
			*raw_flush = 0U;
		}
		return false;
	}
	const uint32_t fl = rd(gDpu.mdss.va, gDpu.ctlOff + BALDUR_DPU_CTL_FLUSH);
	if (raw_flush) {
		*raw_flush = fl;
	}
	return (fl & BALDUR_DPU_FLUSH_VIG01) != 0U;
}

extern "C" uint32_t
baldur_dpu_vig0_addr(void)
{
	return (gDpu.mdss.va && panelAwake() && mdssClocksAlive())
	    ? rd(gDpu.mdss.va, BALDUR_DPU_VIG0_REC0 + BALDUR_DPU_REC_ADDR) : 0U;
}

extern "C" uint32_t
baldur_dpu_panel_iova(void)
{
	return gDpu.panel;
}

extern "C" uint32_t
baldur_dpu_panel_stride(void)
{
	return gDpu.stride;
}

/* ---- Strong GopFramebuffer VBlank & Standby hooks ---- */
extern "C" int
sheng_dpu_vblank_register(void (*cb)(void *), void *ctx)
{
	ensureVsyncIrqAttached();
	if (__atomic_load_n(&gIrq.intReady, __ATOMIC_ACQUIRE) == 0U) {
		return -1;
	}
	__atomic_store_n(&gIrq.intCtx, ctx, __ATOMIC_RELEASE);
	__atomic_store_n(&gIrq.intCb, cb, __ATOMIC_RELEASE);
	return 0;
}

extern "C" void
sheng_dpu_vblank_arm(bool enable)
{
	ensureVsyncIrqAttached();
	if (!gIrq.lock || __atomic_load_n(&gIrq.intReady, __ATOMIC_ACQUIRE) == 0U) {
		return;
	}
	const uint32_t want = enable ? 1U : 0U;
	if (__atomic_exchange_n(&gIrq.intWanted, want, __ATOMIC_ACQ_REL) == want) {
		return;
	}
	IOLockLock(gIrq.lock);
	updateMdssIrqMaskLocked();
	IOLockUnlock(gIrq.lock);
}

extern "C" uint64_t
sheng_dpu_vblank_last_abs(void)
{
	const uint64_t tag = panelIrqTag();
	if (!tag || tag != __atomic_load_n(&gIrq.lastPanelTag, __ATOMIC_ACQUIRE)) return 0;
	const uint64_t stamp = __atomic_load_n(&gIrq.stats.last_abs, __ATOMIC_ACQUIRE);
	return tag == panelIrqTag() ? stamp : 0;
}

extern "C" bool
baldur_dpu_pacing_vote(void (*cb)(void))
{
	if (!__atomic_load_n(&gIrq.intReady, __ATOMIC_ACQUIRE) || !gIrq.lock) {
		return !cb;
	}
	IOLockLock(gIrq.lock);
	const bool alive = !__atomic_load_n(&gIrq.sleeping, __ATOMIC_ACQUIRE) &&
	                   !__atomic_load_n(&gIrq.stats.storm_tripped, __ATOMIC_ACQUIRE);
	const bool ok = !cb || alive;
	if (!ok) {
		cb = nullptr;
	}
	__atomic_store_n(&gIrq.paceCb, cb, __ATOMIC_RELEASE);
	if (cb) {
		__atomic_store_n(&gIrq.paceHoldVbls, kPaceHoldVbls, __ATOMIC_RELEASE);
		if (!gIrq.intf1Armed) {
			updateMdssIrqMaskLocked();
		}
	} else if (!alive || !gIrq.paceDisarmCall) {
		__atomic_store_n(&gIrq.paceHoldVbls, 0U, __ATOMIC_RELEASE);
		if (gIrq.intf1Armed && !__atomic_load_n(&gIrq.intWanted, __ATOMIC_ACQUIRE)) {
			updateMdssIrqMaskLocked();
		}
	} else if (gIrq.intf1Armed) {
		/* Keep INTF1_VSYNC unmasked for 4 idle VBlanks to avoid per-frame GIC churn. */
		__atomic_store_n(&gIrq.paceHoldVbls, kPaceHoldVbls, __ATOMIC_RELEASE);
	}
	IOLockUnlock(gIrq.lock);
	return ok;
}

extern "C" void baldur_dp_display_power(void) __attribute__((weak_import));
extern "C" void baldur_pacing_wake_standby(void) __attribute__((weak_import));
extern "C" void baldur_a840_display_power_notify(void) __attribute__((weak_import));
extern "C" void baldur_a840_kick_display(void) __attribute__((weak_import));
extern "C" void baldur_a840_panel_wake(void) __attribute__((weak_import));
extern "C" void wuji_bt_display_power_notify(bool off) __attribute__((weak_import));
extern "C" void baldur_memlat_hint(int up) __attribute__((weak_import));

static bool
sleepDfpsEnabled(void)
{
	static int cached = -1;
	if (cached < 0) {
		int v = 1;
		(void)PE_parse_boot_argn("baldur-sleep-dfps", &v, sizeof(v));
		cached = v != 0 ? 1 : 0;
	}
	return cached != 0;
}

extern "C" void native_ufs_set_screen_off(uint32_t off) __attribute__((weak_import));
extern "C" void baldur_touch_display_power_notify(bool off) __attribute__((weak_import));
extern "C" void wuji_wifi_display_power_notify(bool off) __attribute__((weak_import));
extern "C" void baldur_pm_state_notify(void) __attribute__((weak_import));

extern "C" void
sheng_display_standby_notify(bool off)
{
	dispStandbyInitOnce();
	const uint32_t slp = off ? 1U : 0U;
	const bool wasAsleep = (__atomic_load_n(&baldur_screen_state, __ATOMIC_ACQUIRE) & 1U) != 0U;
	bool blHandled = false;
	const uint32_t sbMode = __atomic_load_n(&gDispStandby.mode, __ATOMIC_ACQUIRE);
	const bool wantHwStandby =
	    (sbMode >= BALDUR_DISP_STANDBY_DCS) &&
	    gDispStandby.baselineCaptured &&
	    (sbMode >= BALDUR_DISP_STANDBY_DCS_CLK || gDispStandby.dmaVa != 0) &&
	    (__atomic_load_n(&gDispStandby.fsm, __ATOMIC_ACQUIRE) != BALDUR_DISP_FSM_FAULTED);

	/* Before entering sleep: blank backlight immediately, tear down multi-layers,
	 * and apply either patch-0065 pre-sleep 120 Hz guard (mode >= 2) or R171 30 Hz DFPS (mode < 2). */
	if (off && !wasAsleep) {
		(void)baldur_backlight_power(false);
		blHandled = true;
		(void)baldur_dpu_layers_disable();
		if (gDpu.dfpsLock) {
			IOLockLock(gDpu.dfpsLock);
			gDpu.dfpsWatchActive = false;
			if (gDpu.dfpsWatchCall) {
				(void)thread_call_cancel(gDpu.dfpsWatchCall);
			}
			IOLockUnlock(gDpu.dfpsLock);
			setDfpsWatchIrq(false);
		}
		if (wantHwStandby) {
			const uint32_t curHz = __atomic_load_n(&gDpu.liveHz, __ATOMIC_ACQUIRE);
			__atomic_store_n(&gDispStandby.preHwSleepHz, curHz, __ATOMIC_RELEASE);
			const uint32_t preHz = baldur_disp_standby_pre_sleep_hz(sbMode, curHz);
			if (preHz != 0U && baldur_dpu_dfps_ready() && panelAwake() && mdssClocksAlive()) {
				(void)baldur_dpu_refresh_set_ex(preHz, false);
				if (gDpu.dfpsLock) {
					IOLockLock(gDpu.dfpsLock);
					gDpu.dfpsWatchActive = false;
					if (gDpu.dfpsWatchCall) (void)thread_call_cancel(gDpu.dfpsWatchCall);
					IOLockUnlock(gDpu.dfpsLock);
					setDfpsWatchIrq(false);
				}
			}
		} else if (sleepDfpsEnabled() && baldur_dpu_dfps_ready() && panelAwake() && mdssClocksAlive()) {
			const uint32_t curHz = __atomic_load_n(&gDpu.liveHz, __ATOMIC_ACQUIRE);
			if (curHz > 30U) {
				if (baldur_dpu_refresh_set_ex(30U, false) == 0) {
					__atomic_store_n(&gDpu.preSleepHz, curHz, __ATOMIC_RELEASE);
					/* Cancel the 500 ms DFPS watchdog so it does not wake a core in sleep. */
					if (gDpu.dfpsLock) {
						IOLockLock(gDpu.dfpsLock);
						gDpu.dfpsWatchActive = false;
						if (gDpu.dfpsWatchCall) {
							(void)thread_call_cancel(gDpu.dfpsWatchCall);
						}
						snprintf(gDpu.dfpsNote, sizeof(gDpu.dfpsNote), "sleep-30(from=%u)", curHz);
						IOLockUnlock(gDpu.dfpsLock);
						setDfpsWatchIrq(false);
					}
				}
			}
		}
	}

	/* On wake from HW standby: restore clocks, LP DCS 0x11/0x29, DSI and INTF2->INTF1
	 * BEFORE exposing panelAwake() or unblanking backlight. */
	bool hwWoke = false;
	if (!off && wasAsleep && gDispStandby.lock) {
		IOLockLock(gDispStandby.lock);
		if (__atomic_load_n(&gDispStandby.fsm, __ATOMIC_ACQUIRE) == BALDUR_DISP_FSM_ASLEEP) {
			if (!dispStandbyWakeHwLocked() &&
			    __atomic_load_n(&gDispStandby.fsm, __ATOMIC_ACQUIRE) == BALDUR_DISP_FSM_ASLEEP) {
				IOLockUnlock(gDispStandby.lock);
				return; /* Do not expose MDSS with a halted leaf. Allow another wake. */
			}
			hwWoke = true;
		}
		IOLockUnlock(gDispStandby.lock);
	}

	uint32_t prior = slp;
	IOLock *lock = gIrq.lock;
	if (lock) {
		IOLockLock(lock);
	}
	// Hide the panel before standby, expose it only after the new epoch.
	if (off) {
		__atomic_store_n(&gIrq.sleeping, 1U, __ATOMIC_RELEASE);
		__atomic_store_n(&gIrq.paceHoldVbls, 0U, __ATOMIC_RELEASE);
		__atomic_store_n(&gVigDeadline, 0ULL, __ATOMIC_RELEASE);
	}
	prior = __atomic_exchange_n(&baldur_screen_state, slp, __ATOMIC_ACQ_REL);
	if (prior != slp) {
		__atomic_fetch_add(&gIrq.panelEpoch, 1U, __ATOMIC_RELEASE);
	}
	if (!off) {
		__atomic_store_n(&gIrq.sleeping, 0U, __ATOMIC_RELEASE);
	}
	if (gIrq.spiAttached) {
		updateMdssIrqMaskLocked();
	}
	if (lock) {
		IOLockUnlock(lock);
	}
	if (off) {
		/* Drain any in-flight MDSS ISR and wake any thread blocked in waitScanoutVblank/extVbl. */
		for (unsigned i = 0; i < 200U && __atomic_load_n(&gIrq.isrActive, __ATOMIC_ACQUIRE) != 0U; ++i) {
			IODelay(10);
		}
		thread_wakeup(reinterpret_cast<event_t>(&gIrq.extVblSeq));
		if (baldur_pacing_wake_standby) {
			baldur_pacing_wake_standby();
		}
		if (wantHwStandby && prior != slp && gDispStandby.lock) {
			IOLockLock(gDispStandby.lock);
			(void)dispStandbyEnterHwLocked(sbMode);
			IOLockUnlock(gDispStandby.lock);
		}
		if (baldur_memlat_hint) {
			baldur_memlat_hint(0);
		}
		baldur_cpufreq_wake_now();
	} else {
		/* Restore pre-sleep scanout Hz before unblanking backlight so wake is glitch-free. */
		if (prior != slp) {
			const bool inLowPower = baldur_power_mode_get() == 1;
			if (hwWoke) {
				const uint32_t preHz = __atomic_exchange_n(&gDispStandby.preHwSleepHz, 0U, __ATOMIC_ACQ_REL);
				const uint32_t curLive = __atomic_load_n(&gDpu.liveHz, __ATOMIC_ACQUIRE);
				const uint32_t wakeHz = inLowPower ? 60U : (preHz >= 60U ? preHz : curLive);
				if (wakeHz != 0U && wakeHz != curLive && baldur_dpu_dfps_ready()) {
					(void)baldur_dpu_refresh_set_ex(wakeHz, false);
				}
			} else {
				const uint32_t restoreHz = __atomic_exchange_n(&gDpu.preSleepHz, 0U, __ATOMIC_ACQ_REL);
				if (sleepDfpsEnabled() && baldur_dpu_dfps_ready()) {
					const uint32_t curLive = __atomic_load_n(&gDpu.liveHz, __ATOMIC_ACQUIRE);
					uint32_t wakeHz = 0U;
					if (curLive == 30U) {
						wakeHz = inLowPower ? 60U : (restoreHz > 30U ? restoreHz : 120U);
					} else if (!inLowPower && curLive == 60U && restoreHz > 60U) {
						wakeHz = restoreHz;
					}
					if (wakeHz != 0U && wakeHz != curLive) {
						(void)baldur_dpu_refresh_set_ex(wakeHz, false);
					}
				}
			}
			/* The GPU kick reads the already-published screen state. */
			if (baldur_a840_display_power_notify) baldur_a840_display_power_notify();
			if (baldur_a840_panel_wake) baldur_a840_panel_wake();
			else if (baldur_a840_kick_display) baldur_a840_kick_display();
			if (baldur_memlat_hint) baldur_memlat_hint(1);
			(void)baldur_backlight_power(true);
			blHandled = true;
		}
		baldur_cpufreq_wake_now();
	}
	if (prior != slp) {
		if (!blHandled) {
			(void)baldur_backlight_power(!off);
		}
		baldur_c4_auto_update(off, baldur_power_mode_get() == 1);
		if (native_ufs_set_screen_off) native_ufs_set_screen_off(off ? 1U : 0U);
		if (off && baldur_a840_display_power_notify) baldur_a840_display_power_notify();
		// The connector owns a separate lock. Drop the IRQ lock before notifying it.
		if (baldur_dp_display_power) baldur_dp_display_power();
		if (baldur_touch_display_power_notify) baldur_touch_display_power_notify(off);
		if (wuji_wifi_display_power_notify) wuji_wifi_display_power_notify(off);
		if (wuji_bt_display_power_notify) wuji_bt_display_power_notify(off);
		if (baldur_pm_state_notify) baldur_pm_state_notify();
	}
}

extern "C" bool
sheng_display_standby_wait_awake(void)
{
	/* Never force-wake the panel from a stale swap while sleeping (Wave64 #58 P0).
	 * Only explicit native_legacy_power_transition(true) wakes the panel. */
	return __atomic_load_n(&gIrq.sleeping, __ATOMIC_ACQUIRE) == 0U;
}

/* ---- Shared MDSS GIC SPI 83 demux for External DisplayPort 0 (INTF_0) ---- */
/* The DP worker owns the live PIXEL0 clock and checks HPD and MDSS clocks.
 * Like Iceland's dpoBusy(), inspect CTL ownership, never a gated SSPP or LM.
 * Kaanapali LM4 feeds PP4. DMA2 uses bit 2 in PIPE/FETCH (not its FLUSH bit).
 * A candidate is only a snapshot, not a reservation or an active display. */
static bool dpRouteCandidate(uint32_t generation)
{
	if (!generation || !__atomic_load_n(&gDpu.censusLen, __ATOMIC_ACQUIRE) ||
	    !__atomic_load_n(&gIrq.spiAttached, __ATOMIC_ACQUIRE) || !gDpu.mdss.va ||
	    !gIrq.lock || !IOLockTryLock(gIrq.lock)) {
		baldur_boot_log("BALDUR-DP: route gen=%u skipped (DPU unavailable)\n", generation);
		return false;
	}
	const uintptr_t b = gDpu.mdss.va;
	const auto asleep = []() {
		return __atomic_load_n(&gIrq.sleeping, __ATOMIC_ACQUIRE) ||
		       (__atomic_load_n(&baldur_screen_state, __ATOMIC_ACQUIRE) & 1U);
	};
	uint32_t intf = 0, pipe = 0, fetch = 0, lm = 0, flush = 0;
	uint32_t dma2Owners = 0, lm4Owners = 0, dpOwners = 0;
	uint32_t en = 0, mux[3] = {};
	const auto sample = [&]() -> const char * {
		for (unsigned c = 0; c < BALDUR_DPU_CTL_COUNT; ++c) {
			if (asleep()) return "sleep";
			const uint32_t co = BALDUR_DPU_CTL_BASE + c * BALDUR_DPU_CTL_STEP;
			const uint32_t i = rd(b, co + BALDUR_DPU_CTL_INTF_ACTIVE);
			const uint32_t p = rd(b, co + BALDUR_DPU_CTL_PIPE_ACTIVE);
			const uint32_t f = rd(b, co + BALDUR_DPU_CTL_FETCH_ACTIVE);
			const uint32_t l = rd(b, co + BALDUR_DPU_CTL_LAYER_ACTIVE);
			if (i == ~0U || p == ~0U || f == ~0U || l == ~0U) return "ctl";
			/* Reject an all-zero aperture or an unexpected panel route. */
			if (c == 0 && (i != 6U || l != 3U ||
			    (p & f & BALDUR_DPU_FETCH_VIG01_MASK) != BALDUR_DPU_FETCH_VIG01_MASK))
				return "panel";
			if (c == 1) {
				intf = i; pipe = p; fetch = f; lm = l;
				flush = rd(b, co + BALDUR_DPU_CTL_FLUSH);
				if (flush == ~0U) return "ctl";
			}
			if (i & ~7U) return "other-intf";
			if (i & 1U) dpOwners |= 1U << c;
			if ((p | f) & (1U << 2)) dma2Owners |= 1U << c;
			if (l & (1U << 4)) lm4Owners |= 1U << c;
		}
		/* Only PIXEL0 and the two active panel interfaces have known clocks. */
		if (asleep()) return "sleep";
		en = rd(b, BALDUR_DPU_INTF0_BASE + BALDUR_DPU_INTF_TIMING_EN);
		if (en > 1U) return "intf";
		for (unsigned i = 0; i < 3; ++i) {
			const uint32_t io = BALDUR_DPU_INTF_BASE + i * BALDUR_DPU_INTF_STEP;
			const uint32_t sel = rd(b, io + BALDUR_DPU_INTF_MUX);
			if (sel == ~0U || ((sel & 15U) > 7U && (sel & 15U) != 15U)) return "mux";
			mux[i] = sel & 15U;
		}
		if (asleep()) return "sleep";
		return nullptr;
	};
	const char *why = sample();
	IOLockUnlock(gIrq.lock);
	if (why) {
		baldur_boot_log("BALDUR-DP: route gen=%u skipped (%s)\n", generation, why);
		return false;
	}
	const bool busy = intf || pipe || fetch || lm || flush || en || dpOwners ||
	                  dma2Owners || lm4Owners || mux[0] != 15U || mux[1] || mux[2] != 1U;
	baldur_boot_log("BALDUR-DP: route gen=%u %s ctl1(i/p/f/l)=%x/%x/%x/%x flush=%x "
	                "intf0=%u pp0/1/2=%x/%x/%x owners(dp/dma2/lm4)=%x/%x/%x\n",
	                generation, busy ? "busy" : "candidate", intf, pipe, fetch, lm, flush,
	                en, mux[0], mux[1], mux[2], dpOwners, dma2Owners, lm4Owners);
	return !busy;
}

extern "C" void
baldur_dpu_log_dp_route(uint32_t generation)
{
	(void)dpRouteCandidate(generation);
}

#include "BaldurDpScanout.inc"

extern "C" void
baldur_ext_vblank_register(void (*cb)(uint64_t, uint64_t, void *), void *ctx)
{
	ensureVsyncIrqAttached();
	__atomic_store_n(&gIrq.extCtx, ctx, __ATOMIC_RELEASE);
	__atomic_store_n(&gIrq.extCb, cb, __ATOMIC_RELEASE);
}

extern "C" void
baldur_ext_vblank_enable(bool on)
{
	ensureVsyncIrqAttached();
	if (!gIrq.lock || gIrq.spiAttached == 0U) {
		return;
	}
	IOLockLock(gIrq.lock);
	if (__atomic_load_n(&gIrq.extOwnedByDp, __ATOMIC_ACQUIRE) != 0U) {
		IOLockUnlock(gIrq.lock);
		return;
	}
	if (on) {
		__atomic_store_n(&gIrq.extUnderrunCount, 0U, __ATOMIC_RELAXED);
	}
	__atomic_store_n(&gIrq.extWanted, on ? 1U : 0U, __ATOMIC_RELEASE);
	updateMdssIrqMaskLocked();
	IOLockUnlock(gIrq.lock);
}

extern "C" uint32_t
baldur_ext_vblank_count(void)
{
	return __atomic_load_n(&gIrq.extVblankCount, __ATOMIC_ACQUIRE);
}

extern "C" uint32_t
baldur_ext_underrun_count(void)
{
	return __atomic_load_n(&gIrq.extUnderrunCount, __ATOMIC_ACQUIRE);
}

extern "C" void
baldur_dpu_display_init(void)
{
	ensureVsyncIrqAttached();
	baldur_backlight_start();
}

extern "C" size_t
baldur_dpu_format_route(char *buf, size_t cap)
{
	if (!buf || !cap) {
		return 0U;
	}
	size_t n = __atomic_load_n(&gDpu.censusLen, __ATOMIC_ACQUIRE);
	if (n >= cap) {
		n = cap - 1U;
	}
	if (n) {
		memcpy(buf, gDpu.census, n);
	}
	buf[n] = '\0';
	return n;
}

extern "C" bool
baldur_dpu_overlay_ready(void)
{
	if (__atomic_load_n(&gOverlayMode, __ATOMIC_ACQUIRE) != 2U || !gOv.lock) {
		return false;
	}
	IOLockLock(gOv.lock);
	const bool ok = overlayReadyLocked();
	IOLockUnlock(gOv.lock);
	return ok;
}

extern "C" bool
baldur_dpu_overlay_present(const struct baldur_dpu_overlay *plane)
{
	if (__atomic_load_n(&gOverlayMode, __ATOMIC_ACQUIRE) != 2U || !gOv.lock) {
		return false;
	}
	IOLockLock(gOv.lock);
	const char *why = presentOverlay(plane);
	__atomic_store_n(&gOv.status, why ? why : "active", __ATOMIC_RELEASE);
	IOLockUnlock(gOv.lock);
	return !why;
}

extern "C" bool
baldur_dpu_overlay_disable(void)
{
	if (__atomic_load_n(&gOverlayMode, __ATOMIC_ACQUIRE) != 2U || !gOv.lock) {
		return true;
	}
	IOLockLock(gOv.lock);
	const bool ok = dropOverlay();
	__atomic_store_n(&gOv.status, ok ? "off" : "pending", __ATOMIC_RELEASE);
	IOLockUnlock(gOv.lock);
	return ok;
}

extern "C" size_t
baldur_dpu_format_overlay(char *buf, size_t cap)
{
	if (!buf || !cap || !__atomic_load_n(&gOverlayMode, __ATOMIC_ACQUIRE)) {
		return 0U;
	}
	const auto &r = gRoute;
	int n = snprintf(buf, cap,
	    "DPU13 ov %s p=%x l=%x other=%x/%x M0=%x/%x/%x/%x M1=%x/%x/%x/%x dst=%x/%x fmt=%x/%x/%x sid=%x/%x s2=%x cb=%x/%x",
	    __atomic_load_n(&gOv.status, __ATOMIC_ACQUIRE),
	    r.pipes, r.mixers, r.otherPipes, r.otherMixers, r.size[0], r.bg[0], r.used[0], r.src[0],
	    r.size[1], r.bg[1], r.used[1], r.src[1], r.dst[0], r.dst[1], r.fmt[0], r.fmt[1], r.unpack,
	    r.match, r.smr, r.s2cr, r.cbar, r.sctlr);
	return n > 0 ? ((size_t)n < cap ? (size_t)n : cap - 1U) : 0U;
}

extern "C" bool
baldur_dpu_layers_caps(struct baldur_dpu_layer_caps *out)
{
	if (!out) return false;
	*out = {};
	out->int2_gdsc   = gDpu.int2Gdsc;
	out->layers_mode = gLayers.mode;
	out->shared_lm   = gLayers.shared;
	out->smmu_ready  = __atomic_load_n(&gDpu.extSmmuLive, __ATOMIC_ACQUIRE) &&
	                   !__atomic_load_n(&gDpu.extSmmuFaulted, __ATOMIC_ACQUIRE);
	if (!gLayers.ready || gLayers.failed || gLayers.mode < 4U) {
		out->max_layers = 1U;
		out->max_straddling_layers = 1U;
		return false;
	}
	if (!gLayers.probed) {
		/* Before boot probe runs, report candidate capability so tbPlaneStart probes hardware. */
		out->max_layers = 4U;
		out->max_straddling_layers = (gLayers.mode == 5U && (gDpu.int2Gdsc & (1U << 31))) ? 4U : 2U;
		return true;
	}
	out->dma4_ready = gLayers.dma4Ready;
	out->int2_ready = gLayers.int2Ready;
	if (!gLayers.dma01Ready) {
		out->max_layers = 1U;
		out->max_straddling_layers = 1U;
		return false;
	}
	out->max_layers = (gLayers.dma4Ready || gLayers.int2Ready) ? 4U : 2U;
	out->max_straddling_layers = gLayers.int2Ready ? 4U : 2U;
	return true;
}

extern "C" bool
baldur_dpu_layers_probe_pipes(const uint64_t *probe_pages, uint32_t probe_page_count)
{
	if (!gLayers.ready || gLayers.failed || !gLayers.lock || !probe_pages || !probe_page_count) {
		return false;
	}
	IOLockLock(gLayers.lock);
	if (gLayers.probed) {
		const bool ok = gLayers.dma01Ready && !gLayers.failed && baldur_dpu_int_smmu_acquire();
		IOLockUnlock(gLayers.lock);
		return ok;
	}
	gLayers.probed = true;
	if (!baldur_dpu_int_smmu_acquire()) {
		gLayers.status = "probe-smmu";
		IOLockUnlock(gLayers.lock);
		return false;
	}
	/* Use reserved unused Layer 0 scratch slot (0,0) at 0x48000000 so probe/self-test
	 * NEVER collides with persistent Layer 1..3 desktop/cursor SMMU slots. */
	uint32_t probeIova = 0U;
	if (!baldur_dpu_int_slot_map(0U, 0U, probe_pages, probe_page_count, &probeIova)) {
		releaseInternalLocked();
		gLayers.status = "probe-map";
		IOLockUnlock(gLayers.lock);
		return false;
	}

	/* Probe 1: DMA0 + DMA1 straddling center seam (920..984). */
	struct baldur_dpu_layer_req req1 = {};
	req1.iova = probeIova; req1.stride = 256U;
	req1.dst_x = 920U; req1.dst_y = 1400U; req1.width = 64U; req1.height = 64U;
	const char *why1 = presentLayersLocked(&req1, 1U, false, false);
	bool drop1 = !why1 && dropLayersLocked();
	gLayers.dma01Ready = (!why1 && drop1);

	/* Probe 2: DMA4 single-half (100..164) — CORE GDSC. */
	const char *why2 = "skip";
	if (gLayers.dma01Ready && !gLayers.failed) {
		struct baldur_dpu_layer_req req2 = {};
		req2.iova = probeIova; req2.stride = 256U;
		req2.dst_x = 100U; req2.dst_y = 1400U; req2.width = 64U; req2.height = 64U;
		why2 = presentLayersLocked(&req2, 1U, true, false);
		bool drop2 = !why2 && dropLayersLocked();
		if (!why2 && drop2) {
			gLayers.dma4Ready = true;
		} else {
			/* DMA4 unavailable: cleanly degrade to DMA0/1 (MaxNumLayers=2) without failing. */
			gLayers.failed = false;
			(void)dropLayersLocked();
			gLayers.dma4Ready = false;
		}
	}

	/* Probe 3: INT2 (VIG2/3 + DMA5) ONLY when dpu-layers=5 AND int2_gdsc BIT(31)==1. */
	const char *why3 = "skip";
	if (gLayers.dma01Ready && gLayers.dma4Ready && !gLayers.failed &&
	    gLayers.mode == 5U && (gDpu.int2Gdsc & (1U << 31)) != 0U) {
		struct baldur_dpu_layer_req req3[3] = {};
		for (unsigned e = 0; e < 3U; ++e) {
			req3[e].iova = probeIova; req3[e].stride = 256U;
			req3[e].dst_x = 920U; req3[e].dst_y = 1200U + e * 200U;
			req3[e].width = 64U; req3[e].height = 64U;
		}
		why3 = presentLayersLocked(req3, 3U, true, true);
		bool drop3 = !why3 && dropLayersLocked();
		if (!why3 && drop3) {
			gLayers.int2Ready = true;
		} else {
			gLayers.failed = false;
			(void)dropLayersLocked();
			gLayers.int2Ready = false;
		}
	}

	if (!dropLayersLocked()) {
		gLayers.failed = true;
		gLayers.status = "probe-drop-fail";
		IOLockUnlock(gLayers.lock);
		return false;
	}
	baldur_dpu_int_slot_unmap(0U, 0U);
	if (!gLayers.dma01Ready) {
		releaseInternalLocked();
		gLayers.status = why1 ? why1 : "probe-fail";
	} else {
		/* Reset probe counters so runtime telemetry reflects real desktop frames. */
		gLayers.presents = 0ULL;
		gLayers.fastFlips = 0ULL;
		gLayers.noopSkips = 0ULL;
		gLayers.disables = 0ULL;
		gLayers.latches = 0ULL;
		gLayers.maxSeen = 0U;
		gLayers.status = "ready";
	}
	const bool ok = gLayers.dma01Ready && !gLayers.failed;
	baldur_boot_log("baldur-dpu: layers-probe mode=%u dma01=%u(%s) dma4=%u(%s) int2=%u(%s) int2_gdsc=%08x max=%u\r\n",
	                gLayers.mode, (unsigned)gLayers.dma01Ready, why1 ? why1 : "ok",
	                (unsigned)gLayers.dma4Ready, why2 ? why2 : "ok",
	                (unsigned)gLayers.int2Ready, why3 ? why3 : "ok",
	                gDpu.int2Gdsc,
	                ok ? ((gLayers.dma4Ready || gLayers.int2Ready) ? 4U : 2U) : 1U);
	IOLockUnlock(gLayers.lock);
	return ok;
}

extern "C" int
baldur_dpu_layers_try_present(const struct baldur_dpu_layer_req *layers, unsigned count)
{
	if (!gLayers.ready || !gLayers.dma01Ready || !gLayers.lock) {
		return -1;
	}
	IOLockLock(gLayers.lock);
	if (gLayers.failed) {
		IOLockUnlock(gLayers.lock);
		return -1;
	}
	if (!__atomic_load_n(&gLayers.enabled, __ATOMIC_ACQUIRE)) {
		const bool ok = dropLayersLocked();
		IOLockUnlock(gLayers.lock);
		return ok ? 0 : -1;
	}
	bool liveInt2 = gLayers.int2Ready;
	if (liveInt2 && gDpu.dispCc.va && mdssClocksAlive()) {
		const uint32_t gdsc = rd(gDpu.dispCc.va, BALDUR_DPU_DISPCC_INT2_GDSCR);
		gDpu.int2Gdsc = gdsc;
		if ((gdsc & (1U << 31)) == 0U) {
			liveInt2 = false;
		}
	}
	const char *why = presentLayersLocked(layers, count, gLayers.dma4Ready, liveInt2);
	IOLockUnlock(gLayers.lock);
	return why ? -1 : 1;
}

extern "C" bool
baldur_dpu_layers_present(const struct baldur_dpu_layer_req *layers, unsigned count)
{
	return baldur_dpu_layers_try_present(layers, count) == 1;
}

extern "C" bool
baldur_dpu_layers_disable(void)
{
	if (!gLayers.lock) return true;
	IOLockLock(gLayers.lock);
	const bool ok = dropLayersLocked();
	IOLockUnlock(gLayers.lock);
	return ok;
}

extern "C" int
baldur_dpu_layers_enable_get(void)
{
	return (int)__atomic_load_n(&gLayers.enabled, __ATOMIC_ACQUIRE);
}

extern "C" int
baldur_dpu_layers_enable_set(int enable)
{
	if (enable == 2) {
		/* Opt-in live 10-frame 4-layer simultaneous hardware self-test (VIG0/1 + DMA0/1 + DMA4 + INT2)
		 * using zeroed transparent BGRA pages mapped in SMMU Zone 2; restores en=1 and Layer 0 cleanly. */
		if (!gLayers.ready || !gLayers.dma01Ready || gLayers.failed || !gLayers.lock || !panelAwake()) {
			return EAGAIN;
		}
		const uint32_t testBytes = 16U * 0x1000U;
		auto *buf = IOBufferMemoryDescriptor::inTaskWithOptions(
		    kernel_task, kIODirectionInOut | kIOMemoryMapperNone, testBytes, PAGE_SIZE);
		if (!buf || buf->prepare(kIODirectionInOut) != kIOReturnSuccess) {
			if (buf) buf->release();
			return ENOMEM;
		}
		void *va = buf->getBytesNoCopy();
		uint64_t pages[16] = {};
		uint32_t pageCount = 0U;
		bool pagesOk = false;
		if (va) {
			bzero(va, testBytes);
			cleanRange(reinterpret_cast<uintptr_t>(va), testBytes);
			uint32_t n = 0U;
			pagesOk = true;
			for (IOByteCount off = 0; off < testBytes;) {
				IOByteCount segLen = 0;
				const addr64_t pa = buf->getPhysicalSegment(off, &segLen, kIOMemoryMapperNone);
				if (!pa || !segLen || (pa & 0xFFFU) || (pa >> 36) != 0ULL) { pagesOk = false; break; }
				IOByteCount rem = testBytes - off;
				if (segLen > rem) segLen = rem;
				if (segLen & 0xFFFU) { pagesOk = false; break; }
				for (IOByteCount pOff = 0; pOff < segLen; pOff += 0x1000U) {
					if (n >= 16U) { pagesOk = false; break; }
					pages[n++] = pa + pOff;
				}
				if (!pagesOk) break;
				off += segLen;
			}
			pageCount = n;
			if (n != 16U) pagesOk = false;
		}
		int rc = 0;
		bool keepBufPinned = false;
		if (!pagesOk) {
			rc = ENOMEM;
		} else {
			IOLockLock(gLayers.lock);
			if (gLayers.activePipeMask != 0U || gLayers.heldScratch != nullptr || gLayers.failed) {
				rc = EBUSY;
			} else {
				/* Dedicated unused Layer 0 scratch slot (0,0) at 0x48000000:
				 * never clobbers persistent Layer 1..3 desktop/cursor mappings. */
				uint32_t iova = 0U;
				if (!baldur_dpu_int_slot_map(0U, 0U, pages, pageCount, &iova)) {
					rc = ENOMEM;
				} else {
					const unsigned extraCnt = (gLayers.dma4Ready && gLayers.int2Ready) ? 3U : (gLayers.dma4Ready ? 2U : 1U);
					for (unsigned step = 0; step < 10U; ++step) {
						struct baldur_dpu_layer_req reqs[3] = {};
						for (unsigned e = 0; e < extraCnt; ++e) {
							reqs[e].iova = iova;
							reqs[e].stride = 256U;
							reqs[e].dst_x = (extraCnt == 3U || e == 0U) ? 920U : 100U;
							reqs[e].dst_y = 1100U + e * 220U + (step & 1U) * 8U;
							reqs[e].width = 64U;
							reqs[e].height = 64U;
						}
						if (presentLayersLocked(reqs, extraCnt, gLayers.dma4Ready, gLayers.int2Ready) != nullptr) {
							rc = EIO;
							break;
						}
					}
					const bool dropped = dropLayersLocked();
					if (!dropped) {
						if (rc == 0) rc = EIO;
						/* Never unmap or free backing pages while hardware may still fetch them. */
						gLayers.heldScratch = buf;
						keepBufPinned = true;
					} else {
						baldur_dpu_int_slot_unmap(0U, 0U);
					}
				}
			}
			IOLockUnlock(gLayers.lock);
		}
		if (!keepBufPinned) {
			buf->complete(kIODirectionInOut);
			buf->release();
		}
		__atomic_store_n(&gLayers.enabled, 1U, __ATOMIC_RELEASE);
		return rc;
	}
	if (enable != 0 && enable != 1) return EINVAL;
	__atomic_store_n(&gLayers.enabled, (uint32_t)enable, __ATOMIC_RELEASE);
	if (enable == 0 && gLayers.lock) {
		(void)baldur_dpu_layers_disable();
	}
	return 0;
}

extern "C" size_t
baldur_dpu_format_layers(char *buf, size_t cap)
{
	if (!buf || cap < 32U) return 0U;
	int n = snprintf(buf, cap,
	    "mode=%u en=%u status=%s ready=%u dma01=%u dma4=%u int2=%u int2_gdsc=%08x "
	    "base=%u/%u active_pipes=%x smmu_users=%x int_slots=%x int_tlbi=%llu "
	    "presents=%llu fast=%llu noop=%llu latches=%llu disables=%llu max_layers=%u",
	    gLayers.mode, __atomic_load_n(&gLayers.enabled, __ATOMIC_ACQUIRE),
	    gLayers.status ? gLayers.status : "?",
	    (unsigned)(gLayers.ready && gLayers.dma01Ready && !gLayers.failed),
	    (unsigned)gLayers.dma01Ready, (unsigned)gLayers.dma4Ready, (unsigned)gLayers.int2Ready,
	    gDpu.int2Gdsc, gLayers.baseOrig, gLayers.extraStage0,
	    gLayers.activePipeMask, gDpu.smmuUsers, gDpu.intSmmuActiveSlots,
	    (unsigned long long)gDpu.intTlbi,
	    (unsigned long long)gLayers.presents, (unsigned long long)gLayers.fastFlips,
	    (unsigned long long)gLayers.noopSkips, (unsigned long long)gLayers.latches,
	    (unsigned long long)gLayers.disables, gLayers.maxSeen);
	return n > 0 ? ((size_t)n < cap ? (size_t)n : cap - 1U) : 0U;
}
// Zero invalidates observations while sleeping. Never bridge a power cycle.
extern "C" uint32_t
baldur_dpu_panel_epoch(void)
{
	const uint32_t epoch = __atomic_load_n(&gIrq.panelEpoch, __ATOMIC_ACQUIRE);
	return panelAwake() && epoch == __atomic_load_n(&gIrq.panelEpoch, __ATOMIC_ACQUIRE) ? epoch + 1U : 0U;
}

// No MMIO in the request path. A power transition cancels the window.
extern "C" bool
baldur_dpu_request_vig(void)
{
	const uint32_t epoch = baldur_dpu_panel_epoch();
	if (!epoch || !__atomic_load_n(&gVigEligible, __ATOMIC_ACQUIRE) ||
	    !__atomic_load_n(&gIrq.spiAttached, __ATOMIC_ACQUIRE)) return false;
	uint64_t dt;
	nanoseconds_to_absolutetime(7000000000ULL, &dt);
	uint64_t until = mach_absolute_time() + dt;
	__atomic_store_n(&gVigDeadline, until, __ATOMIC_RELEASE);
	if (epoch == baldur_dpu_panel_epoch()) return true;
	__atomic_compare_exchange_n(&gVigDeadline, &until, 0ULL, false, __ATOMIC_RELEASE, __ATOMIC_RELAXED);
	return false;
}

extern "C" bool
baldur_dpu_vig_window(uint64_t start, uint32_t epoch)
{
	return epoch && start < __atomic_load_n(&gVigDeadline, __ATOMIC_ACQUIRE);
}

// Pre-rotation sample only. A stable address does not prove that a new
// frame latched. Return -1 for unavailable, -2 for a moving boundary,
// otherwise bits 0/1 = programmed mismatch, 2/3 = current mismatch.
extern "C" int
baldur_dpu_sample_vig(uint32_t epoch, uint32_t left, uint32_t right, uint32_t *addr)
{
	if (!epoch || !addr || !__atomic_load_n(&gVigEligible, __ATOMIC_ACQUIRE) ||
	    !__atomic_load_n(&gIrq.spiAttached, __ATOMIC_ACQUIRE) ||
	    !gIrq.lock || !IOLockTryLock(gIrq.lock)) return -1;
	const uintptr_t b = gDpu.mdss.va;
	const uint32_t co = BALDUR_DPU_CTL_BASE;
	const auto route = [&]() {
		return epoch == baldur_dpu_panel_epoch() &&
		       rd(b, co + BALDUR_DPU_CTL_PIPE_ACTIVE) == BALDUR_DPU_FETCH_VIG01_MASK &&
		       rd(b, co + BALDUR_DPU_CTL_FETCH_ACTIVE) == BALDUR_DPU_FETCH_VIG01_MASK &&
		       rd(b, co + BALDUR_DPU_CTL_LAYER_ACTIVE) == 3U &&
		       rd(b, co + BALDUR_DPU_CTL_INTF_ACTIVE) == 6U &&
		       !rd(b, co + BALDUR_DPU_CTL_FLUSH);
	};
	int result = -1;
	if (b && baldur_dpu_vig_window(mach_absolute_time(), epoch) && route() &&
	    epoch == baldur_dpu_panel_epoch()) {
		result = -2;
		uint32_t pair[4];
		for (unsigned i = 0; i < 2; ++i) {
			if (epoch != baldur_dpu_panel_epoch()) {
				IOLockUnlock(gIrq.lock);
				return -2;
			}
			pair[i] = rd(b, kVigRec0[i] + BALDUR_DPU_REC_ADDR);
			pair[i + 2] = rd(b, kVigRec0[i] + BALDUR_DPU_REC_CURRENT_ADDR);
		}
		if (route() && left == rd(b, BALDUR_DPU_INTF1_BASE + BALDUR_DPU_INTF_FRAME_COUNT) &&
		    right == rd(b, BALDUR_DPU_INTF2_BASE + BALDUR_DPU_INTF_FRAME_COUNT) &&
		    epoch == baldur_dpu_panel_epoch()) {
			result = 0;
			for (unsigned i = 0; i < 4; ++i) {
				addr[i] = pair[i];
				if (pair[i] != gDpu.panel) result |= 1 << i;
			}
		}
	}
	IOLockUnlock(gIrq.lock);
	return result;
}

// Called only by the primary display's periodic report. No extra polls,
// interrupt votes or per-swap timestamps. The frame counters are pre-copy
// samples, so report the observed window average, not a nominal mode.
extern "C" size_t
baldur_dpu_format_panel(char *buf, size_t cap, uint64_t us, uint32_t left, uint32_t right, bool fresh)
{
	if (!buf || !cap) return 0U;
	static uint32_t lastLeft, lastRight, lastEpoch;
	static uint64_t lastIrq;
	static bool baseline;
	const uint32_t epoch = __atomic_load_n(&gIrq.panelEpoch, __ATOMIC_ACQUIRE);
	const uint64_t irq = sheng_dpu_vblank_last_abs();
	const bool awake = panelAwake();
	const bool continuous = baseline && awake && lastEpoch == epoch && us != 0ULL;
	const bool sampled = continuous && irq != 0 && irq != lastIrq;
	// Reject stale snapshots, power transitions, counter resets and implausible
	// rates. Subtraction is modulo 2^32 so a genuine single wrap is fine.
	const uint32_t dl = left - lastLeft, dr = right - lastRight;
	const bool window = continuous && fresh && us >= 1000000ULL && us <= 30000000ULL;
	const auto milliHz = [=](uint32_t frames) -> uint64_t {
		return window ? (frames * 1000000000ULL + us / 2U) / us : 0ULL;
	};
	const uint64_t l = milliHz(dl), r = milliHz(dr);
	const bool valid = l >= 20000 && l <= 200000 && r >= 20000 && r <= 200000;
	lastLeft = left;
	lastRight = right;
	lastIrq = irq;
	lastEpoch = epoch;
	baseline = awake && fresh;

	const uint32_t lrate = valid ? (uint32_t)l : 0U;
	const uint32_t rrate = valid ? (uint32_t)r : 0U;
	// Raw cumulative observations only. A zero with no DSI VSync IRQ in
	// this window gives no underrun coverage, even if DP shared the SPI.
	int n = snprintf(buf, cap,
	    "DPU13 panel hz=%u.%03u/%u.%03u valid=%u ur_raw_total=%u/%u ur_scope=%s",
	    lrate / 1000U, lrate % 1000U, rrate / 1000U, rrate % 1000U, (unsigned)valid,
	    __atomic_load_n(&gIrq.panelRawUr[0], __ATOMIC_RELAXED),
	    __atomic_load_n(&gIrq.panelRawUr[1], __ATOMIC_RELAXED),
	    sampled ? "partial" : (continuous ? "unknown-no-dsi-irq" : "unknown-no-window"));
	return n > 0 ? ((size_t)n < cap ? (size_t)n : cap - 1U) : 0U;
}

extern "C" int
baldur_dpu_standby_mode_get(void)
{
	dispStandbyInitOnce();
	return (int)__atomic_load_n(&gDispStandby.mode, __ATOMIC_ACQUIRE);
}

extern "C" int
baldur_dpu_standby_mode_set(int mode)
{
	if (mode < BALDUR_DISP_STANDBY_OFF || mode > BALDUR_DISP_STANDBY_DCS_CLK) {
		return EINVAL;
	}
	dispStandbyInitOnce();
	if (!gDispStandby.lock) return ENOMEM;
	IOLockLock(gDispStandby.lock);
	__atomic_store_n(&gDispStandby.mode, (uint32_t)mode, __ATOMIC_RELEASE);
	if (mode <= BALDUR_DISP_STANDBY_AUDIT) {
		/* Clear fault latch when user explicitly resets mode, and wake if currently HW-asleep. */
		if (__atomic_load_n(&gDispStandby.fsm, __ATOMIC_ACQUIRE) == BALDUR_DISP_FSM_ASLEEP) {
			(void)dispStandbyWakeHwLocked();
		} else if (__atomic_load_n(&gDispStandby.fsm, __ATOMIC_ACQUIRE) == BALDUR_DISP_FSM_FAULTED) {
			gDispStandby.consecFaults = 0U;
			__atomic_store_n(&gDispStandby.fsm, BALDUR_DISP_FSM_AWAKE, __ATOMIC_RELEASE);
		}
	}
	IOLockUnlock(gDispStandby.lock);
	baldur_boot_log("baldur-dpu: standby mode -> %d (fsm=%u dma_pa=0x%llx)\r\n",
	                mode, __atomic_load_n(&gDispStandby.fsm, __ATOMIC_ACQUIRE),
	                (unsigned long long)gDispStandby.dmaPa);
	return 0;
}

extern "C" void
baldur_dpu_sleep_quiesce(bool entering)
{
	dispStandbyInitOnce();
	if (entering) {
		const bool alreadyOff = (__atomic_load_n(&baldur_screen_state, __ATOMIC_ACQUIRE) & 1U) != 0U;
		if (!alreadyOff) {
			gDispStandby.sleptBySystem = true;
			sheng_display_standby_notify(true);
		}
	} else {
		if (gDispStandby.sleptBySystem) {
			gDispStandby.sleptBySystem = false;
			sheng_display_standby_notify(false);
		}
	}
}

extern "C" size_t
baldur_dpu_format_standby_audit(char *buf, size_t cap)
{
	if (!buf || cap < 64U) return 0U;
	dispStandbyInitOnce();
	const uintptr_t cc = __atomic_load_n(&gDpu.dispCc.va, __ATOMIC_ACQUIRE);
	const bool awake = panelAwake();
	const bool clks = mdssClocksAlive();
	uint32_t gdsc = 0U, int2 = 0U, ahb = 0U, mdp = 0U, dpLink = 0U, dpAux = 0U, misc = 0U;
	uint32_t cbcr[BALDUR_DISP_STANDBY_GATE_COUNT] = {};
	if (cc) {
		gdsc   = rd(cc, BALDUR_DISPCC_MDSS_GDSC);
		int2   = rd(cc, BALDUR_DISPCC_INT2_GDSC);
		ahb    = rd(cc, BALDUR_DISPCC_AHB_CBCR);
		mdp    = rd(cc, BALDUR_DISPCC_MDP_CBCR);
		dpLink = rd(cc, BALDUR_DISPCC_DP0_LINK_CBCR);
		dpAux  = rd(cc, BALDUR_DISPCC_DP0_AUX_CBCR);
		misc   = rd(cc, BALDUR_DISPCC_MISC_CMD);
		for (unsigned i = 0; i < BALDUR_DISP_STANDBY_GATE_COUNT; ++i) {
			cbcr[i] = rd(cc, baldur_disp_standby_cbcrs[i].offset);
		}
	}
	uint32_t dsiCtrl[2] = {}, dsiSt[2] = {}, dsiDma[2] = {}, dsiTrig[2] = {}, dsiClk[2] = {}, dsiClkSt[2] = {};
	uint32_t i1En = 0U, i1St = 0U, i2En = 0U, i2St = 0U;
	const uint32_t fsm = __atomic_load_n(&gDispStandby.fsm, __ATOMIC_ACQUIRE);
	if (awake && clks && fsm == BALDUR_DISP_FSM_AWAKE && gDpu.mdss.va) {
		i1En = rd(gDpu.mdss.va, BALDUR_DPU_INTF1_BASE + 0x000U);
		i1St = rd(gDpu.mdss.va, BALDUR_DPU_INTF1_BASE + 0x26CU);
		i2En = rd(gDpu.mdss.va, BALDUR_DPU_INTF2_BASE + 0x000U);
		i2St = rd(gDpu.mdss.va, BALDUR_DPU_INTF2_BASE + 0x26CU);
		for (unsigned i = 0U; i < 2U; ++i) {
			if (!gDpu.dsi[i].va) continue;
			dsiCtrl[i]  = rd(gDpu.dsi[i].va, BALDUR_DSI_V210_CTRL);
			dsiSt[i]    = rd(gDpu.dsi[i].va, BALDUR_DSI_V210_STATUS0);
			dsiDma[i]   = rd(gDpu.dsi[i].va, BALDUR_DSI_V210_CMD_DMA_CTRL);
			dsiTrig[i]  = rd(gDpu.dsi[i].va, BALDUR_DSI_V210_TRIG_CTRL);
			dsiClk[i]   = rd(gDpu.dsi[i].va, BALDUR_DSI_V210_CLK_CTRL);
			dsiClkSt[i] = rd(gDpu.dsi[i].va, BALDUR_DSI_V210_CLK_STATUS);
		}
	}
	uint32_t runMask = 0U;
	for (unsigned i = 0; i < BALDUR_DISP_STANDBY_GATE_COUNT; ++i) {
		if (baldur_disp_cbcr_running(cbcr[i])) runMask |= (1U << i);
	}
	int n = snprintf(buf, cap,
	    "mode=%u fsm=%u awake=%u clks=%u live=%uHz dma=%llx gated=%x run=%x "
	    "slp=%u/%u dcs=%u/%u cg=%u/%u/%u err=%s clean=%u post=%x/%x bad=%u "
	    "reset=%x exit=%x vid=%x fifo=%x ur=%x tpg=%u pre=%x off=%x sleep=%x stop=%x ungate=%x "
	    "raw=%x/%x/%x/%x ack=%x/%x/%x/%x err68=%x line=%u miss=%u "
	    "dispcc(gdsc=%x int2=%x ahb=%x mdp=%x misc=%x dpl=%x dpa=%x pclk=%x/%x b=%x/%x bi=%x/%x esc=%x/%x vs=%x lut=%x) "
	    "intf=%x/%x,%x/%x dsi0(c=%x s=%x d=%x t=%x k=%x/%x) dsi1(c=%x s=%x d=%x t=%x k=%x/%x)",
	    __atomic_load_n(&gDispStandby.mode, __ATOMIC_ACQUIRE), fsm,
	    (unsigned)awake, (unsigned)clks, __atomic_load_n(&gDpu.liveHz, __ATOMIC_ACQUIRE),
	    (unsigned long long)gDispStandby.dmaPa, gDispStandby.gatedMask, runMask,
	    gDispStandby.sleeps, gDispStandby.wakes, gDispStandby.dcsOk, gDispStandby.dcsFail,
	    gDispStandby.clkGates, gDispStandby.clkUngates, gDispStandby.clkGateFails,
	    gDispStandby.lastErr, gDispStandby.wakeClean, gDispStandby.wakeStatus[0],
	    gDispStandby.wakeStatus[1], gDispStandby.wakeFaults,
	    gDispStandby.wakeReset, gDispStandby.wakeExit, gDispStandby.wakeVideo, gDispStandby.wakeFifo, gDispStandby.wakeUr,
	    (unsigned)gDispStandby.useFifo, gDispStandby.preOff, gDispStandby.after28, gDispStandby.after10,
	    gDispStandby.stopped, gDispStandby.ungated,
	    gDispStandby.cmdBefore[0], gDispStandby.cmdBefore[1], gDispStandby.cmdBefore[2], gDispStandby.cmdBefore[3],
	    gDispStandby.cmdAfter[0], gDispStandby.cmdAfter[1], gDispStandby.cmdAfter[2], gDispStandby.cmdAfter[3],
	    gDispStandby.ackError, gDispStandby.cmdLine, gDispStandby.missedBlank,
	    gdsc, int2, ahb, mdp, misc, dpLink, dpAux,
	    cbcr[0], cbcr[1], cbcr[4], cbcr[5], cbcr[2], cbcr[3], cbcr[6], cbcr[7], cbcr[11], cbcr[12],
	    i1En, i1St, i2En, i2St,
	    dsiCtrl[0], dsiSt[0], dsiDma[0], dsiTrig[0], dsiClk[0], dsiClkSt[0],
	    dsiCtrl[1], dsiSt[1], dsiDma[1], dsiTrig[1], dsiClk[1], dsiClkSt[1]);
	return (n > 0) ? ((size_t)n < cap ? (size_t)n : cap - 1U) : 0U;
}

extern "C" size_t
baldur_dpu_format_diag(char *buf, size_t cap)
{
	if (!buf || cap < 64U) {
		return 0U;
	}
	const uint64_t spiCnt = (gIrq.spiAttached && armcpu_spi_count)
	    ? armcpu_spi_count(BALDUR_DPU_MDSS_INTID) : 0ULL;
	int n = snprintf(buf, cap,
	    "DPU13 %s flips=%u faults=%u vsync=%llu(spi=%llu dt=%u/%u/%uus spur=%u storm=%u) ext=%u(ur=%u)",
	    gDpu.status, gDpu.flips, gDpu.faults,
	    (unsigned long long)gIrq.stats.count, (unsigned long long)spiCnt,
	    gIrq.stats.dt_last_us, gIrq.stats.dt_min_us, gIrq.stats.dt_max_us,
	    gIrq.stats.spurious_total, gIrq.stats.storm_tripped,
	    __atomic_load_n(&gIrq.extVblankCount, __ATOMIC_RELAXED),
	    __atomic_load_n(&gIrq.extUnderrunCount, __ATOMIC_RELAXED));
	return (n > 0) ? ((size_t)n < cap ? (size_t)n : cap - 1U) : 0U;
}
