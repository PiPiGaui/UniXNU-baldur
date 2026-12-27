/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Lenovo Legion Y700 Wuji (TB324ZC / SM8850 qcom,canoe v2) Audio Subsystem:
 * AudioReach GPR + Primary MI2S RX SD1 + Apps-SMMU Masked Bypass +
 * Dual AW88480 SmartPA + CoreAudio HAL ("ShengAudio") Kernel Bridge.
 *
 * ZERO static C++ constructors (__DATA,__mod_init_func absent).
 * Tiny static __DATA: all DMA buffers, rings, and runtime state are heap-allocated.
 * Zero weak_import / N_WEAK_DEF: ADSP GLINK transport binds cleanly at runtime via
 * wuji_audio_register_adsp_transport() so this module compiles standalone AND merges
 * seamlessly with fix19-adsp-imu.
 */
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOService.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/libkern.h>
#include <mach/kmod.h>
#include <pexpert/pexpert.h>

#include "BaldurMicHw.h"
#include "wuji_adsp_iface.h"
#include "wuji_audio.h"
#include "wuji_audio_abi.h"
#include "wuji_audio_gpr_proto.h"
#include "wuji_aw88480.h"
#include "wuji_aw88480_proto.h"
#include "wuji_wcn_power.h"

extern "C" void wuji_audio_service_publish(void);
extern "C" __attribute__((format(printf, 1, 2))) void wuji_boot_log(const char *fmt, ...);
extern "C" int baldur_addon_fw_get_cached(const char *name,
                                          const uint8_t **out_data,
                                          uint32_t *out_len)
    __attribute__((weak_import));
extern "C" volatile int32_t wuji_audio_service_stats[8];
extern "C" volatile uint32_t baldur_screen_state __attribute__((weak_import));

namespace {

constexpr uint32_t kGlinkIntentSize       = WUJI_GPR_MAX_PACKET; /* 1024 B (Kaanapali patch 0077) */
constexpr uint32_t kGlinkIntentCount      = 20U;
constexpr uint32_t kRxRingSlots           = 16U;
constexpr uint32_t kRxSlotBytes           = WUJI_GPR_MAX_PACKET; /* 1024 B: never truncate >128 B GPR replies */
constexpr uint32_t kShengAudioOutputMuted = 1U << 4;             /* matches hal/ShengAudioPlugIn.c */
constexpr uint32_t kLeadFrames            = 2400U;               /* 50 ms initial lead */
constexpr uint32_t kIdleStopMs       = 5000U; /* 5 s idle power-down for speaker protection */
constexpr uint32_t kMicIdleStopMs    = 2000U; /* 2 s idle mic stop */
constexpr uint32_t kMicSlots         = 8U;    /* 8 * 7680 B = 61440 B <= 64 KiB */
constexpr uint32_t kMicPeriodBytes   = 7680U; /* >= 6144 B SM8850P min (40ms@2ch or 80ms@1ch) */
constexpr uint32_t kToneDurationMs   = 1500U;
constexpr uint16_t kToneGainQ15      = 8192U; /* -12 dBFS clear, safe test tone (above AW88480 NG floor) */
constexpr int64_t  kDriftLimitFrames = 3 * (int64_t)WUJI_AUDIO_PERIOD_FRAMES;

enum AudioStage : int32_t {
	kStageOff       = 0,
	kStageProbeOnly = 10,
	kStageSmmu      = 20,
	kStageDmaBuf    = 25,
	kStageSharedHal = 30,
	kStageWaitAdsp  = 40,
	kStageSpfProbe  = 45,
	kStageGraphOpen = 50,
	kStageServing   = 60,
};

struct MmioWin {
	IOMemoryMap      *map;
	volatile uint8_t *va;
};

struct RxSlot {
	uint32_t length;
	uint8_t  data[kRxSlotBytes];
};

struct AdspBinding {
	struct wuji_audio_adsp_ops ops;
	void                      *ctx;
	bool                       valid;
};

struct WujiAudioState {
	IOLock       *lock;
	IOSimpleLock *rxLock;
	thread_t      worker;

	/* Boot-arg configuration */
	uint32_t bootMode;     /* 0=off, 1=probe only, 2=full */
	uint64_t dmaPa;        /* default 0xD0000000 */
	uint16_t streamBits;   /* 16 or 24 */
	uint8_t  initVolPct;   /* default 82% (-15.875 dB; safely below -6 dB hardware cap) */
	bool     loudnessCurve;/* R169b: recover +2.25 dB mid-volume double-attenuation (baldur-audio-curve=0 rollback) */
	uint32_t apmSrcPort;   /* default WUJI_GPR_PORT_APM (1); overridable via audio-gpr-port */
	uint32_t prmSrcPort;   /* default WUJI_GPR_PORT_PRM (2); overridable via audio-gpr-port */
	uint32_t dataSrcPort;  /* default WUJI_GPR_PORT_APM (1); overridable via audio-gpr-port */

	/* Hardware mappings & SMMU */
	MmioWin                     smmuWin;
	MmioWin                     dmaWin;
	uint8_t                    *dmaVa;
	struct wuji_audio_dma_ring  dmaRing;
	struct wuji_audio_smmu_plan smmuPlan;
	bool                        smmuDone;
	bool                        dmaMapped;

	/* WCD9395 Microphone Capture (0xD0010000 64 KiB WC ring) */
	uint32_t                    micMode;         /* 0=off, 1=AMIC1 mono, 2=AMIC1+AMIC4 dual */
	uint32_t                    micChannels;     /* 1 or 2 from ADSP CODEC_DMA_TX_3 */
	uint32_t                    micPeriodFrames; /* 3840 (1ch) or 1920 (2ch) -> 7680 B */
	MmioWin                     micDmaWin;
	uint8_t                    *micDmaVa;
	uint64_t                    micDspAddr;
	uint32_t                    micMemHandle;
	bool                        micDmaMapped;
	bool                        micGraphReady;
	bool                        micGraphPrepared;
	bool                        micRunning;
	bool                        micHpfDone;
	uint32_t                    micInFlight;
	uint32_t                    micBufsDone;
	uint32_t                    micPeakL;
	uint32_t                    micPeakR;
	uint64_t                    micStartMs;
	uint64_t                    micStopAskedMs;
	uint64_t                    micFramesTotal;
	volatile uint32_t           micTestEndMs;    /* console 'audio mic' 1s self-test */

	/* CoreAudio HAL shared memory (ShengAudioAbi) */
	IOBufferMemoryDescriptor *ctlMem;
	IOBufferMemoryDescriptor *outMem;
	IOBufferMemoryDescriptor *inMem;
	ShengAudioControl        *ctl;
	int16_t                  *outRing;
	int16_t                  *inRing;
	bool                      halPublished;

	/* ADSP GLINK / AudioReach GPR state */
	void                      *glinkCh;
	volatile uint32_t          glinkUp;
	volatile uint64_t          linkEpoch;
	uint64_t                   activeEpoch;
	bool                       spfReady;
	bool                       graphReady;
	bool                       prmClkHeld;
	uint32_t                   gprToken;
	uint32_t                   memHandle;
	uint32_t                   lastDspStatus;
	uint32_t                   lastOpcode;
	uint32_t                   rxAnswers;

	/* RX packet ring from ADSP callback */
	RxSlot   rxRing[kRxRingSlots];
	uint32_t rxHead;
	uint32_t rxCount;
	uint32_t rxDropped;

	/* Playback streaming state */
	volatile uint32_t wakeSeq;     /* Monotonic event counter for zero-lost-wakeup waits */
	volatile uint32_t wantBits;    /* ShengAudioOutputRunning from HAL */
	volatile uint32_t serving;
	volatile uint32_t forceStop;   /* Immediate console 'audio stop' request */
	bool              running;
	uint64_t          nextPeriod;
	uint64_t          donePeriod;
	uint64_t          firstPeriod;
	uint32_t          inFlight;
	uint64_t          stopAskedMs;
	int64_t           baseLead;
	uint32_t          periodsSent;
	uint32_t          periodsDone;
	uint32_t          resyncCount;
	uint32_t          healthChecks;

	/* CoreAudio HAL volume / mute sync tracking (zero I2C traffic when unchanged) */
	uint32_t          lastHalVolQ24;
	uint8_t           lastHwVolPct;
	bool              lastHalMuted;
	bool              halVolSyncInit;

	/* Console test-tone request */
	bool              toneReqActive;
	uint8_t           toneChMask;  /* WUJI_AUDIO_TONE_LEFT/RIGHT/STEREO */
	bool              toneRunning;
	uint32_t          tonePhase;
	uint64_t          toneEndMs;

	/* Diagnostics */
	volatile int32_t  stage;
	int               lastErr;
};

static WujiAudioState *volatile gAud       = nullptr;
static volatile uint32_t        gAudSched  = 0U;
static volatile uint32_t        gBindSpin  = 0U;
static AdspBinding              gAdspBind  = {};

static uint64_t
now_ms(void)
{
	uint64_t ns = 0ULL;
	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns / 1000000ULL;
}

static uint32_t
mmio_rd32(volatile uint8_t *base, uint32_t off)
{
	uint32_t v = *reinterpret_cast<volatile const uint32_t *>(base + off);
#if defined(__aarch64__)
	__asm__ volatile("dsb ld" ::: "memory");
#else
	__atomic_thread_fence(__ATOMIC_ACQUIRE);
#endif
	return v;
}

static void
mmio_wr32(volatile uint8_t *base, uint32_t off, uint32_t val)
{
#if defined(__aarch64__)
	__asm__ volatile("dsb st" ::: "memory");
	*reinterpret_cast<volatile uint32_t *>(base + off) = val;
	__asm__ volatile("dsb sy" ::: "memory");
#else
	__atomic_thread_fence(__ATOMIC_RELEASE);
	*reinterpret_cast<volatile uint32_t *>(base + off) = val;
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
#endif
}

static bool
map_phys(MmioWin *w, uint64_t pa, uint64_t len, IOOptionBits cache_opts)
{
	IOMemoryDescriptor *md = IOMemoryDescriptor::withPhysicalAddress(
		(IOPhysicalAddress)pa, (IOByteCount)len, kIODirectionInOut);
	if (!md) {
		return false;
	}
	IOMemoryMap *m = md->map(kIOMapAnywhere | cache_opts);
	md->release();
	if (!m) {
		return false;
	}
	w->map = m;
	w->va  = reinterpret_cast<volatile uint8_t *>(m->getVirtualAddress());
	return w->va != nullptr;
}

static void
unmap_phys(MmioWin *w)
{
	if (w->map) {
		w->map->release();
		w->map = nullptr;
	}
	w->va = nullptr;
}

static void
bind_lock(void)
{
	while (__atomic_exchange_n(&gBindSpin, 1U, __ATOMIC_ACQ_REL) != 0U) {
#if defined(__aarch64__)
		__asm__ volatile("yield" ::: "memory");
#endif
	}
}

static void
bind_unlock(void)
{
	__atomic_store_n(&gBindSpin, 0U, __ATOMIC_RELEASE);
}

static bool
snapshot_adsp_binding(AdspBinding *out)
{
	bind_lock();
	*out = gAdspBind;
	bind_unlock();
	return out->valid && out->ops.open_channel && out->ops.send;
}

/* --- Built-in Live Hexagon ADSP GLINK Bridge (wuji_adsp_iface.h, zero weak symbols) --- */

struct LiveAdspChBridge {
	WujiAdspChannel         *ch;
	wuji_audio_adsp_state_cb on_state;
	wuji_audio_adsp_rx_cb    on_rx;
	void                    *cb_ctx;
};

static void
live_adsp_state_trampoline(void *ctx, int up)
{
	LiveAdspChBridge *br = static_cast<LiveAdspChBridge *>(ctx);
	if (br && br->on_state) {
		br->on_state(br->cb_ctx, up != 0);
	}
}

static void
live_adsp_rx_trampoline(void *ctx, const uint8_t *data, uint32_t length)
{
	LiveAdspChBridge *br = static_cast<LiveAdspChBridge *>(ctx);
	if (br && br->on_rx) {
		br->on_rx(br->cb_ctx, data, length);
	}
}

static bool
live_adsp_is_ready(void *)
{
	return wuji_adsp_is_ready();
}

static void *
live_adsp_open_channel(void *, const char *name,
                       uint32_t intent_size, uint32_t intent_count,
                       wuji_audio_adsp_state_cb on_state,
                       wuji_audio_adsp_rx_cb on_rx,
                       void *cb_ctx)
{
	LiveAdspChBridge *br = static_cast<LiveAdspChBridge *>(
		IOMallocZeroData(sizeof(LiveAdspChBridge)));
	if (!br) {
		return nullptr;
	}
	br->on_state = on_state;
	br->on_rx    = on_rx;
	br->cb_ctx   = cb_ctx;
	const WujiAdspClient cli = { live_adsp_state_trampoline, live_adsp_rx_trampoline };
	if (!name || strcmp(name, WUJI_ADSP_GPR_CHANNEL) == 0) {
		br->ch = wuji_adsp_open_gpr(intent_size, intent_count, &cli, br);
	} else {
		br->ch = wuji_adsp_channel(name, intent_size, intent_count, 0, &cli, br);
	}
	if (!br->ch) {
		IOFreeData(br, sizeof(LiveAdspChBridge));
		return nullptr;
	}
	if (wuji_adsp_channel_is_up(br->ch) && on_state) {
		on_state(cb_ctx, true);
	}
	return br;
}

static void
live_adsp_close_channel(void *, void *)
{
	/* GLINK channel persists for the ADSP session lifetime. */
}

static int
live_adsp_send(void *, void *ch, const void *data, uint32_t length)
{
	LiveAdspChBridge *br = static_cast<LiveAdspChBridge *>(ch);
	if (!br || !br->ch) {
		return -2;
	}
	return wuji_adsp_send(br->ch, data, length);
}

static const struct wuji_audio_adsp_ops kLiveAdspOps = {
	live_adsp_is_ready,
	live_adsp_open_channel,
	live_adsp_close_channel,
	live_adsp_send,
};

/* --- Zero-Lost-Wakeup Worker Event Helpers --- */

static void
wake_worker(WujiAudioState *st)
{
	if (!st) {
		return;
	}
	__atomic_fetch_add(&st->wakeSeq, 1U, __ATOMIC_RELEASE);
	thread_wakeup(reinterpret_cast<event_t>(const_cast<uint32_t *>(&st->wakeSeq)));
}

static void
wait_worker_ms(WujiAudioState *st, uint32_t seenSeq, uint32_t ms)
{
	if (!st || ms == 0U) {
		return;
	}
	assert_wait_timeout(reinterpret_cast<event_t>(const_cast<uint32_t *>(&st->wakeSeq)),
	                    THREAD_UNINT, ms, kMillisecondScale);
	if (__atomic_load_n(&st->wakeSeq, __ATOMIC_ACQUIRE) != seenSeq) {
		clear_wait(current_thread(), THREAD_AWAKENED);
	} else {
		thread_block(THREAD_CONTINUE_NULL);
	}
}

/* --- ADSP GLINK RX / State Callbacks (never sleep here!) --- */

static void
adsp_on_state_cb(void *cb_ctx, bool up)
{
	WujiAudioState *st = static_cast<WujiAudioState *>(cb_ctx);
	if (!st) {
		return;
	}
	if (!up) {
		__atomic_fetch_add(&st->linkEpoch, 1ULL, __ATOMIC_ACQ_REL);
	}
	__atomic_store_n(&st->glinkUp, up ? 1U : 0U, __ATOMIC_RELEASE);
	wake_worker(st);
}

static void
adsp_on_rx_cb(void *cb_ctx, const uint8_t *data, uint32_t length)
{
	WujiAudioState *st = static_cast<WujiAudioState *>(cb_ctx);
	if (!st || !data || length == 0U) {
		return;
	}
	IOSimpleLockLock(st->rxLock);
	if (st->rxCount < kRxRingSlots) {
		RxSlot &slot = st->rxRing[(st->rxHead + st->rxCount) % kRxRingSlots];
		slot.length = (length < kRxSlotBytes) ? length : kRxSlotBytes;
		memcpy(slot.data, data, slot.length);
		st->rxCount++;
	} else {
		st->rxDropped++;
	}
	IOSimpleLockUnlock(st->rxLock);
	wake_worker(st);
}

static bool
pop_rx_answer(WujiAudioState *st, struct wuji_ar_answer *ans_out, uint32_t wait_ms)
{
	const uint64_t end = now_ms() + wait_ms;
	for (;;) {
		const uint32_t seq = __atomic_load_n(&st->wakeSeq, __ATOMIC_ACQUIRE);
		uint8_t  buf[kRxSlotBytes];
		uint32_t len = 0U;

		IOSimpleLockLock(st->rxLock);
		if (st->rxCount > 0U) {
			RxSlot &slot = st->rxRing[st->rxHead];
			len = slot.length;
			memcpy(buf, slot.data, len);
			st->rxHead = (st->rxHead + 1U) % kRxRingSlots;
			st->rxCount--;
		}
		IOSimpleLockUnlock(st->rxLock);

		if (len > 0U) {
			if (wuji_ar_parse(buf, len, ans_out) == WUJI_AR_ANS_BAD) {
				continue;
			}
			st->rxAnswers++;
			st->lastOpcode = ans_out->opcode;
			return true;
		}

		const uint64_t now = now_ms();
		if (now >= end) {
			return false;
		}
		uint32_t rem = (uint32_t)(end - now);
		if (rem > 50U) rem = 50U;
		wait_worker_ms(st, seq, rem);
	}
}

static bool
send_gpr(WujiAudioState *st, const uint8_t *pkt, uint32_t len)
{
	if (!st || !st->glinkCh || !pkt || len == 0U) {
		return false;
	}
	AdspBinding b;
	if (!snapshot_adsp_binding(&b)) {
		return false;
	}
	return b.ops.send(b.ctx, st->glinkCh, pkt, len) == 0;
}

static void handle_async_answer(WujiAudioState *st, const struct wuji_ar_answer &a);

static bool
send_apm_cmd(WujiAudioState *st, const uint8_t *pkt, uint32_t len, uint32_t opcode,
             uint32_t *out_handle = nullptr)
{
	if (!send_gpr(st, pkt, len)) {
		return false;
	}
	struct wuji_ar_answer a;
	const uint64_t end = now_ms() + 2000ULL;
	for (;;) {
		const uint64_t now = now_ms();
		if (now >= end) {
			break;
		}
		if (!pop_rx_answer(st, &a, (uint32_t)(end - now))) {
			break;
		}
		if (a.opcode == WUJI_AR_OP_MEM_MAP_DONE && opcode == WUJI_AR_OP_MEM_MAP) {
			if (out_handle) *out_handle = a.handle;
			else st->memHandle = a.handle;
			return a.handle != 0U;
		}
		if (a.opcode == WUJI_GPR_OP_BASIC_RESULT && a.result_opcode == opcode) {
			st->lastDspStatus = a.status;
			return a.status == 0U;
		}
		if ((a.opcode == WUJI_AR_OP_PRM_REQUEST_DONE && opcode == WUJI_AR_OP_PRM_REQUEST) ||
		    (a.opcode == WUJI_AR_OP_PRM_RELEASE_DONE && opcode == WUJI_AR_OP_PRM_RELEASE)) {
			st->lastDspStatus = a.status;
			return a.status == 0U;
		}
		if (st->serving && (a.opcode == WUJI_AR_OP_WRITE_DONE || a.opcode == WUJI_AR_OP_READ_DONE)) {
			handle_async_answer(st, a);
		}
	}
	st->lastDspStatus = 0xFFFFFFC4U; /* timeout */
	return false;
}

/* --- Apps-SMMU (0x15000000) Conflict-Free Dual-SID Bypass Setup --- */

static bool
setup_smmu_bypass(WujiAudioState *st)
{
	if (st->smmuDone) {
		return true;
	}
	if (!map_phys(&st->smmuWin, WUJI_AUDIO_SMMU_PA, WUJI_AUDIO_SMMU_SIZE, kIOMapInhibitCache)) {
		st->lastErr = -5;
		return false;
	}
	if (wuji_apps_smmu_lock() != 0) {
		unmap_phys(&st->smmuWin);
		st->lastErr = -12;
		return false;
	}

	uint32_t idr0    = mmio_rd32(st->smmuWin.va, 0x20U);
	uint32_t idr1    = mmio_rd32(st->smmuWin.va, 0x24U);
	uint32_t numSmrg = idr0 & 0xFFU;
	uint32_t ncb     = idr1 & 0xFFU;
	uint32_t pages   = 1U << (((idr1 >> 28) & 7U) + 1U);
	uint32_t pgSize  = ((idr1 & (1U << 31)) != 0U) ? 65536U : 4096U;
	if (numSmrg > 128U) numSmrg = 128U;
	if (ncb > 128U)     ncb = 128U;

	uint32_t smrTbl[128]   = {};
	uint32_t s2crTbl[128]  = {};
	uint32_t sctlrTbl[128] = {};
	for (uint32_t i = 0U; i < numSmrg; ++i) {
		smrTbl[i]  = mmio_rd32(st->smmuWin.va, 0x800U + 4U * i);
		s2crTbl[i] = mmio_rd32(st->smmuWin.va, 0xC00U + 4U * i);
	}
	for (uint32_t b = 0U; b < ncb; ++b) {
		sctlrTbl[b] = mmio_rd32(st->smmuWin.va, (pages + b) * pgSize);
	}

	st->smmuPlan = wuji_audio_smmu_plan_pair(numSmrg, ncb, smrTbl, s2crTbl, sctlrTbl);
	if (!st->smmuPlan.ok) {
		wuji_apps_smmu_unlock();
		wuji_boot_log("wuji-audio: SMMU plan failed err=%u (numSmrg=%u ncb=%u)\r\n",
		              (unsigned)st->smmuPlan.err, (unsigned)numSmrg, (unsigned)ncb);
		unmap_phys(&st->smmuWin);
		st->lastErr = -28;
		return false;
	}

	/* NEVER write global sCR0 (Gunyah EL2 safe). Program bypass CB + S2CR + readback BEFORE SMR! */
	uint32_t configuredBank = 0xFFFFFFFFU;
	for (unsigned k = 0U; k < 2U; ++k) {
		const struct wuji_audio_smmu_entry &e = st->smmuPlan.entry[k];
		if (e.reuse) {
			continue;
		}
		if (e.bank != configuredBank) {
			const uint32_t cbOff = (pages + (uint32_t)e.bank) * pgSize;
			mmio_wr32(st->smmuWin.va, cbOff, 0U);                           /* SCTLR = 0 (S1 bypass) */
			mmio_wr32(st->smmuWin.va, pgSize + 0x800U + 4U * e.bank, 1U);   /* CBA2R = 64-bit */
			mmio_wr32(st->smmuWin.va, pgSize + 0x000U + 4U * e.bank, 0x10000U); /* CBAR = S1+S2 bypass */
			configuredBank = e.bank;
		}
		mmio_wr32(st->smmuWin.va, 0xC00U + 4U * e.slot, e.s2cr_val);
		(void)mmio_rd32(st->smmuWin.va, 0xC00U + 4U * e.slot); /* Read back S2CR before arming SMR */
		mmio_wr32(st->smmuWin.va, 0x800U + 4U * e.slot, e.smr_val);
	}

	uint32_t gfsr = mmio_rd32(st->smmuWin.va, 0x48U);
	wuji_apps_smmu_unlock();
	st->smmuDone = true;
	wuji_boot_log("wuji-audio: SMMU bypass SMR=%u/%u CB=%u/%u GFSR=0x%x\r\n",
	              (unsigned)st->smmuPlan.entry[0].slot, (unsigned)st->smmuPlan.entry[1].slot,
	              (unsigned)st->smmuPlan.entry[0].bank, (unsigned)st->smmuPlan.entry[1].bank,
	              (unsigned)gfsr);
	return true;
}

/* --- 0xD0000000 64 KiB Normal-NC DMA Buffer --- */

static bool
setup_dma_buffer(WujiAudioState *st)
{
	if (st->dmaMapped) {
		return true;
	}
	if (!wuji_audio_dma_ring_init(&st->dmaRing, st->dmaPa, WUJI_AR_DMA_SIZE,
	                              WUJI_AUDIO_PERIOD_FRAMES, st->streamBits,
	                              WUJI_AUDIO_CHANNELS)) {
		st->lastErr = -22;
		return false;
	}
	if (!map_phys(&st->dmaWin, st->dmaPa, WUJI_AR_DMA_SIZE, kIOMapWriteCombineCache)) {
		st->lastErr = -12;
		return false;
	}
	st->dmaVa = const_cast<uint8_t *>(st->dmaWin.va);
	memset(st->dmaVa, 0, WUJI_AR_DMA_SIZE);
	st->dmaMapped = true;

	/* Optional dedicated 64 KiB WC capture DMA ring at 0xD0010000 (non-fatal if off). */
	if (st->micMode != 0U && !st->micDmaMapped) {
		const uint64_t micPa = st->dmaPa + WUJI_AR_DMA_SIZE; /* 0xD0010000 */
		if (map_phys(&st->micDmaWin, micPa, WUJI_AR_DMA_SIZE, kIOMapWriteCombineCache)) {
			st->micDmaVa   = const_cast<uint8_t *>(st->micDmaWin.va);
			st->micDspAddr = wuji_ar_encode_dsp_addr(micPa);
			for (uint32_t off = 0U; off < WUJI_AR_DMA_SIZE; off += 8U) {
				*reinterpret_cast<volatile uint64_t *>(st->micDmaVa + off) = 0ULL;
			}
			st->micDmaMapped = true;
		}
	}
	return true;
}

/* --- CoreAudio Shared Control Page & Rings (ShengAudioAbi) --- */

static bool
setup_shared_hal(WujiAudioState *st)
{
	if (st->halPublished) {
		return true;
	}
	const IOOptionBits opts = static_cast<IOOptionBits>(kIODirectionInOut) |
	                          static_cast<IOOptionBits>(kIOMemoryKernelUserShared);
	st->ctlMem = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, opts, 4096U, 4096U);
	st->outMem = IOBufferMemoryDescriptor::inTaskWithOptions(
		kernel_task, opts, SHENG_AUDIO_RING_FRAMES * SHENG_AUDIO_OUT_CHANNELS * 2U, 4096U);
	st->inMem  = IOBufferMemoryDescriptor::inTaskWithOptions(
		kernel_task, opts, SHENG_AUDIO_RING_FRAMES * SHENG_AUDIO_IN_CHANNELS * 2U, 4096U);
	if (!st->ctlMem || !st->outMem || !st->inMem) {
		st->lastErr = -12;
		return false;
	}
	st->ctl     = static_cast<ShengAudioControl *>(st->ctlMem->getBytesNoCopy());
	st->outRing = static_cast<int16_t *>(st->outMem->getBytesNoCopy());
	st->inRing  = static_cast<int16_t *>(st->inMem->getBytesNoCopy());
	memset(st->ctl, 0, 4096U);
	memset(st->outRing, 0, SHENG_AUDIO_RING_FRAMES * SHENG_AUDIO_OUT_CHANNELS * 2U);
	memset(st->inRing, 0, SHENG_AUDIO_RING_FRAMES * SHENG_AUDIO_IN_CHANNELS * 2U);

	mach_timebase_info_data_t tb;
	clock_timebase_info(&tb);
	ShengAudioControl *c = st->ctl;
	c->rate          = SHENG_AUDIO_RATE;
	c->out_channels  = SHENG_AUDIO_OUT_CHANNELS;
	c->in_channels   = SHENG_AUDIO_IN_CHANNELS;
	c->period_frames = SHENG_AUDIO_PERIOD_FRAMES;
	c->ring_frames   = SHENG_AUDIO_RING_FRAMES;
	c->lead_frames   = kLeadFrames;
	c->in_lead_frames = (st->micPeriodFrames != 0U) ? st->micPeriodFrames : 1920U;
	/* 128-bit arithmetic prevents overflow on SM8850's 19.2 MHz timer (625/12 timebase)! */
	c->ticks_per_frame_q32 = (tb.numer != 0U)
		? (uint64_t)(((__uint128_t)1000000000ULL * tb.denom << 32) /
		             ((uint64_t)SHENG_AUDIO_RATE * tb.numer))
		: 0ULL;
	c->out_anchor_host    = mach_absolute_time();
	c->in_anchor_host     = c->out_anchor_host;
	c->effects_mode       = 0U;
	c->volume_gain_q24    = 0x1000000U;
	c->zero_period_frames = SHENG_AUDIO_RING_FRAMES;
	c->version            = SHENG_AUDIO_VERSION;
	__atomic_store_n(&c->magic, SHENG_AUDIO_MAGIC, __ATOMIC_RELEASE);

	/* ShengAudio / ShengAudioUserClient register natively via __mod_init_func */
	wuji_audio_service_publish();
	st->halPublished = (wuji_audio_service_stats[0] == 1);
	wuji_boot_log("baldur-audio: ShengAudio HAL service published=%d (stat=%d)\r\n",
	              st->halPublished ? 1 : 0, (int)wuji_audio_service_stats[0]);
	return st->halPublished;
}

static uint64_t
frames_now(const WujiAudioState *st)
{
	if (!st || !st->ctl || st->ctl->ticks_per_frame_q32 == 0ULL) {
		return 0ULL;
	}
	uint64_t now = mach_absolute_time();
	uint64_t anchor = st->ctl->out_anchor_host;
	if (now <= anchor) {
		return 0ULL;
	}
	return (uint64_t)(((__uint128_t)(now - anchor) << 32) / st->ctl->ticks_per_frame_q32);
}

static uint8_t
hal_gain_q24_to_hw_pct(uint32_t gain_q24, uint8_t max_pct, bool louder)
{
	if (gain_q24 == 0U || max_pct == 0U) {
		return 0U;
	}
	if (gain_q24 >= 0x01000000U) {
		return max_pct;
	}
	/* ShengAudioPlugIn already applies macOS's perceptual dB volume curve to PCM
	 * in gOut. With louder=true (R169b default), keep PA at max_pct for the top
	 * 2 octaves (-12 dB) so normal 50-100% listening does not double-attenuate. */
	const uint32_t bit = 31U - (uint32_t)__builtin_clz(gain_q24);
	const uint32_t octaves_down = (bit < 24U) ? (24U - bit) : 0U;
	const uint32_t drop = louder
	    ? ((octaves_down > 2U) ? ((octaves_down - 2U) * 2U) : 0U)
	    : (octaves_down * 2U);
	const uint32_t floor_pct = (max_pct > 1U) ? ((uint32_t)max_pct / 2U) : 1U;
	if (drop >= (uint32_t)max_pct || ((uint32_t)max_pct - drop) < floor_pct) {
		return (uint8_t)floor_pct;
	}
	return (uint8_t)((uint32_t)max_pct - drop);
}

static void
sync_hal_volume_mute(WujiAudioState *st)
{
	if (!st || !st->ctl || st->toneRunning) {
		return;
	}
	const uint32_t ctlState = __atomic_load_n(&st->ctl->state, __ATOMIC_ACQUIRE);
	const uint32_t volQ24   = __atomic_load_n(&st->ctl->volume_gain_q24, __ATOMIC_ACQUIRE);
	const uint8_t  targetPct = ((ctlState & kShengAudioOutputMuted) != 0U) ? 0U :
	    hal_gain_q24_to_hw_pct(volQ24, st->initVolPct, st->loudnessCurve);
	if (st->halVolSyncInit && targetPct == st->lastHwVolPct) {
		return;
	}
	if (wuji_aw88480_drv_set_volume(targetPct) != 0) {
		st->halVolSyncInit = false;
		return;
	}
	st->lastHwVolPct   = targetPct;
	st->lastHalMuted   = (targetPct == 0U);
	st->lastHalVolQ24  = volQ24;
	st->halVolSyncInit = true;
}

/* --- AudioReach Graph Bring-Up, Period Streaming & AW88480 Ordering --- */

static bool
run_graph_cmd_pair(WujiAudioState *st, uint32_t opcode)
{
	uint8_t pkt[WUJI_GPR_MAX_PACKET];
	const uint32_t sg1 = (opcode == WUJI_AR_OP_GRAPH_STOP) ? WUJI_AR_SG_PLAY : WUJI_AR_SG_SPEAKER;
	const uint32_t sg2 = (sg1 == WUJI_AR_SG_PLAY) ? WUJI_AR_SG_SPEAKER : WUJI_AR_SG_PLAY;

	uint32_t n1 = wuji_ar_graph_command(pkt, sizeof(pkt), st->apmSrcPort, ++st->gprToken, opcode, sg1);
	bool ok1 = send_apm_cmd(st, pkt, n1, opcode);
	uint32_t n2 = wuji_ar_graph_command(pkt, sizeof(pkt), st->apmSrcPort, ++st->gprToken, opcode, sg2);
	bool ok2 = send_apm_cmd(st, pkt, n2, opcode);
	return ok1 && ok2;
}

static bool
bringup_audioreach_graph(WujiAudioState *st)
{
	uint8_t pkt[WUJI_GPR_MAX_PACKET];

	/* 1. Probe APM SPF readiness */
	st->stage = kStageSpfProbe;
	struct wuji_gpr_spf_probe spf;
	wuji_gpr_spf_init(&spf, st->apmSrcPort, 50U);
	while (spf.state != WUJI_SPF_READY && spf.state != WUJI_SPF_GAVE_UP) {
		uint8_t q[WUJI_GPR_HEADER_BYTES];
		uint32_t qlen = wuji_gpr_spf_next(&spf, q);
		if (qlen == 0U) {
			break;
		}
		if (send_gpr(st, q, qlen)) {
			const uint64_t waitEnd = now_ms() + 1000ULL;
			while (now_ms() < waitEnd && spf.state == WUJI_SPF_WAITING) {
				struct wuji_ar_answer a;
				if (!pop_rx_answer(st, &a, 200U)) {
					continue;
				}
				if (a.opcode == WUJI_GPR_OP_APM_SPF_STATE && a.token == spf.token) {
					st->lastDspStatus = a.status;
					if (a.status == 1U) {
						spf.state = WUJI_SPF_READY;
					} else {
						spf.state = WUJI_SPF_IDLE;
					}
					break;
				}
				if (a.opcode == WUJI_GPR_OP_BASIC_RESULT &&
				    a.result_opcode == WUJI_GPR_OP_APM_GET_SPF_STATE) {
					st->lastDspStatus = a.status;
					spf.state = WUJI_SPF_IDLE;
					break;
				}
			}
			if (spf.state == WUJI_SPF_WAITING) {
				(void)wuji_gpr_spf_timeout(&spf);
			}
		} else {
			(void)wuji_gpr_spf_timeout(&spf);
		}
		if (spf.state != WUJI_SPF_READY) {
			IOSleep(100U);
		}
	}
	if (spf.state != WUJI_SPF_READY) {
		wuji_boot_log("wuji-audio: APM SPF not ready (queries=%u status=0x%x)\r\n",
		              (unsigned)spf.queries, (unsigned)st->lastDspStatus);
		return false;
	}
	st->spfReady = true;

	/* 2. Map 0xD0000000 64 KiB DMA ring into ADSP via AR_OP_MEM_MAP (idempotent on retry) */
	st->stage = kStageGraphOpen;
	uint32_t n = 0U;
	if (st->memHandle == 0U) {
		n = wuji_ar_mem_map(pkt, sizeof(pkt), st->apmSrcPort, ++st->gprToken,
		                    st->dmaRing.dsp_addr, st->dmaRing.region_bytes);
		if (!send_apm_cmd(st, pkt, n, WUJI_AR_OP_MEM_MAP)) {
			wuji_boot_log("wuji-audio: AR_OP_MEM_MAP failed status=0x%x\r\n",
			              (unsigned)st->lastDspStatus);
			return false;
		}
	}

	/* 3. Open & configure Speaker Device (MI2S-LPAIF-RX-PRIMARY SD1, 48 kHz 32-bit 2ch)
	 *    and Playback Stream (WR_SHMEM -> PCM_DEC -> PCM_CNV -> I2S_SINK) */
	const struct wuji_ar_format streamFmt = { WUJI_AUDIO_RATE, st->streamBits, WUJI_AUDIO_CHANNELS };
	const struct wuji_ar_format hwEpFmt   = { WUJI_AUDIO_RATE, 32U, WUJI_AUDIO_CHANNELS };

	n = wuji_ar_open_speaker_device(pkt, sizeof(pkt), st->apmSrcPort, ++st->gprToken);
	if (!send_apm_cmd(st, pkt, n, WUJI_AR_OP_GRAPH_OPEN)) {
		wuji_boot_log("wuji-audio: open_speaker_device failed status=0x%x\r\n", (unsigned)st->lastDspStatus);
		return false;
	}

	n = wuji_ar_config_speaker_device(pkt, sizeof(pkt), st->apmSrcPort, ++st->gprToken, &hwEpFmt);
	if (!send_apm_cmd(st, pkt, n, WUJI_AR_OP_SET_CFG)) {
		wuji_boot_log("wuji-audio: config_speaker_device failed status=0x%x\r\n", (unsigned)st->lastDspStatus);
		return false;
	}

	n = wuji_ar_open_playback_stream(pkt, sizeof(pkt), st->apmSrcPort, ++st->gprToken);
	if (!send_apm_cmd(st, pkt, n, WUJI_AR_OP_GRAPH_OPEN)) {
		wuji_boot_log("wuji-audio: open_playback_stream failed status=0x%x\r\n", (unsigned)st->lastDspStatus);
		return false;
	}

	n = wuji_ar_config_playback_stream(pkt, sizeof(pkt), st->apmSrcPort, ++st->gprToken,
	                                   &streamFmt, &hwEpFmt);
	if (!send_apm_cmd(st, pkt, n, WUJI_AR_OP_SET_CFG)) {
		wuji_boot_log("wuji-audio: config_playback_stream failed status=0x%x\r\n", (unsigned)st->lastDspStatus);
		return false;
	}

	n = wuji_ar_config_playback_shmem(pkt, sizeof(pkt), st->apmSrcPort, ++st->gprToken, &streamFmt);
	if (!send_apm_cmd(st, pkt, n, WUJI_AR_OP_SET_CFG)) {
		wuji_boot_log("wuji-audio: config_playback_shmem failed status=0x%x\r\n", (unsigned)st->lastDspStatus);
		return false;
	}

	st->graphReady = true;
	wuji_boot_log("wuji-audio: AudioReach graph ready handle=0x%x (PRI MI2S SD1 48k/%ub->32b)\r\n",
	              (unsigned)st->memHandle, (unsigned)st->streamBits);
	return true;
}

static bool
bringup_mic_graph(WujiAudioState *st)
{
	if (st->micMode == 0U || st->micGraphReady || !st->micDmaMapped || !st->micDmaVa || !st->inRing) {
		return st->micGraphReady;
	}
	uint8_t pkt[WUJI_GPR_MAX_PACKET];
	const struct wuji_ar_format micFmt = {
		WUJI_AUDIO_RATE, 16U, static_cast<uint16_t>(st->micChannels)
	};
	const uint32_t dmaChMask = (st->micChannels == 2U) ? 0x3U : 0x1U;
	uint32_t n = 0U;

	/* 1. PRM votes required for LPASS TX/VA macros & SoundWire swr2 */
	n = wuji_ar_prm_vote(pkt, sizeof(pkt), st->prmSrcPort, ++st->gprToken, WUJI_AR_HW_MACRO, 1);
	if (!n || !send_apm_cmd(st, pkt, n, WUJI_AR_OP_PRM_REQUEST)) {
		wuji_boot_log("baldur-mic: PRM HW_MACRO vote failed st=0x%x\r\n", (unsigned)st->lastDspStatus);
		return false;
	}
	n = wuji_ar_prm_vote(pkt, sizeof(pkt), st->prmSrcPort, ++st->gprToken, WUJI_AR_HW_DCODEC, 1);
	if (!n || !send_apm_cmd(st, pkt, n, WUJI_AR_OP_PRM_REQUEST)) {
		wuji_boot_log("baldur-mic: PRM HW_DCODEC vote failed st=0x%x\r\n", (unsigned)st->lastDspStatus);
		return false;
	}
	n = wuji_ar_prm_clock(pkt, sizeof(pkt), st->prmSrcPort, ++st->gprToken,
	                      WUJI_AR_CLK_ID_TX_CORE_MCLK, WUJI_AR_TX_CORE_MCLK_HZ,
	                      WUJI_AR_CLK_ATTR_COUPLE_NO);
	if (!n || !send_apm_cmd(st, pkt, n, WUJI_AR_OP_PRM_REQUEST)) {
		wuji_boot_log("baldur-mic: PRM TX_CORE_MCLK 19.2MHz failed st=0x%x\r\n", (unsigned)st->lastDspStatus);
		return false;
	}

	/* 2. Map dedicated 64 KiB capture DMA ring (0xD0010000) to ADSP */
	if (st->micMemHandle == 0U) {
		n = wuji_ar_mem_map(pkt, sizeof(pkt), st->apmSrcPort, ++st->gprToken,
		                    st->micDspAddr, WUJI_AR_DMA_SIZE);
		if (!n || !send_apm_cmd(st, pkt, n, WUJI_AR_OP_MEM_MAP, &st->micMemHandle)) {
			wuji_boot_log("baldur-mic: MEM_MAP(0x%llx) failed st=0x%x\r\n",
			              (unsigned long long)st->micDspAddr, (unsigned)st->lastDspStatus);
			return false;
		}
	}

	/* 3. Open BE (CODEC_DMA_SOURCE) then FE (PCM_CNV -> PCM_ENC -> RD_SHMEM) */
	n = wuji_ar_open_mic_device(pkt, sizeof(pkt), st->apmSrcPort, ++st->gprToken);
	if (!n || !send_apm_cmd(st, pkt, n, WUJI_AR_OP_GRAPH_OPEN)) {
		wuji_boot_log("baldur-mic: open_mic_device failed st=0x%x\r\n", (unsigned)st->lastDspStatus);
		return false;
	}
	n = wuji_ar_open_capture_stream(pkt, sizeof(pkt), st->apmSrcPort, ++st->gprToken);
	if (!n || !send_apm_cmd(st, pkt, n, WUJI_AR_OP_GRAPH_OPEN)) {
		wuji_boot_log("baldur-mic: open_capture_stream failed st=0x%x\r\n", (unsigned)st->lastDspStatus);
		return false;
	}

	/* 4. Bring up WCD9395 + VA/TX macro + swr2 stream (Linux DPCM order) */
	const int hwRc = baldur_mic_hw_prepare(st->micChannels);
	if (hwRc != 0) {
		wuji_boot_log("baldur-mic: WCD9395 HW prepare failed rc=%d (speakers unaffected)\r\n", hwRc);
		return false;
	}

	/* 5. Configure BE TX_CODEC_DMA_TX_3 & prepare BE */
	n = wuji_ar_config_mic_device(pkt, sizeof(pkt), st->apmSrcPort, ++st->gprToken, &micFmt, dmaChMask);
	if (!n || !send_apm_cmd(st, pkt, n, WUJI_AR_OP_SET_CFG)) {
		wuji_boot_log("baldur-mic: config_mic_device failed st=0x%x\r\n", (unsigned)st->lastDspStatus);
		return false;
	}
	n = wuji_ar_graph_command(pkt, sizeof(pkt), st->apmSrcPort, ++st->gprToken,
	                          WUJI_AR_OP_GRAPH_PREPARE, WUJI_AR_SG_MIC);
	if (!n || !send_apm_cmd(st, pkt, n, WUJI_AR_OP_GRAPH_PREPARE)) {
		wuji_boot_log("baldur-mic: GRAPH_PREPARE SG_MIC failed st=0x%x\r\n", (unsigned)st->lastDspStatus);
		return false;
	}

	/* 6. Apply TB323FU decimator tuning, enable DEC0(/DEC1), configure FE capture stream */
	if (baldur_mic_hw_start_dec() != 0) {
		wuji_boot_log("baldur-mic: TX DEC start failed\r\n");
		return false;
	}
	n = wuji_ar_config_capture_stream(pkt, sizeof(pkt), st->apmSrcPort, ++st->gprToken, &micFmt);
	if (!n || !send_apm_cmd(st, pkt, n, WUJI_AR_OP_SET_CFG)) {
		wuji_boot_log("baldur-mic: config_capture_stream failed st=0x%x\r\n", (unsigned)st->lastDspStatus);
		return false;
	}
	baldur_mic_hw_set_mute(1); /* muted while idle */
	st->micGraphReady = true;
	if (st->ctl) {
		st->ctl->in_lead_frames = st->micPeriodFrames;
		__atomic_or_fetch(&st->ctl->state, ShengAudioInputReady, __ATOMIC_ACQ_REL);
	}
	wuji_boot_log("baldur-mic: AudioReach TX_CODEC_DMA_TX_3 (%uch 48kHz) OPEN + MEM_MAP OK handle=0x%x addr=0x%llx\r\n",
	              (unsigned)st->micChannels, (unsigned)st->micMemHandle,
	              (unsigned long long)st->micDspAddr);
	return true;
}

static bool
submit_mic_read(WujiAudioState *st, uint32_t slot)
{
	if (!st->micDmaVa || !st->micMemHandle || slot >= kMicSlots) {
		return false;
	}
	uint8_t pkt[WUJI_GPR_MAX_PACKET];
	const uint64_t addr = st->micDspAddr + static_cast<uint64_t>(slot) * kMicPeriodBytes;
	const uint32_t n = wuji_ar_read(pkt, sizeof(pkt), st->dataSrcPort, slot,
	                                addr, st->micMemHandle, kMicPeriodBytes);
	if (!n || !send_gpr(st, pkt, n)) {
		return false;
	}
	st->micInFlight++;
	return true;
}

static void
start_input_path(WujiAudioState *st)
{
	if (st->micRunning || !st->micGraphReady || !st->ctl) {
		return;
	}
	uint8_t pkt[WUJI_GPR_MAX_PACKET];
	uint32_t n1 = wuji_ar_graph_command(pkt, sizeof(pkt), st->apmSrcPort, ++st->gprToken,
	                                    WUJI_AR_OP_GRAPH_PREPARE, WUJI_AR_SG_MIC);
	if (!n1 || !send_apm_cmd(st, pkt, n1, WUJI_AR_OP_GRAPH_PREPARE)) {
		if (!st->micGraphPrepared) {
			wuji_boot_log("baldur-mic: startInput BE PREPARE failed st=0x%x\r\n", (unsigned)st->lastDspStatus);
			return;
		}
		wuji_boot_log("baldur-mic: startInput repeat BE PREPARE st=0x%x (already prepared, continuing)\r\n",
		              (unsigned)st->lastDspStatus);
	}
	uint32_t n2 = wuji_ar_graph_command(pkt, sizeof(pkt), st->apmSrcPort, ++st->gprToken,
	                                    WUJI_AR_OP_GRAPH_PREPARE, WUJI_AR_SG_CAPTURE);
	if (!n2 || !send_apm_cmd(st, pkt, n2, WUJI_AR_OP_GRAPH_PREPARE)) {
		if (!st->micGraphPrepared) {
			wuji_boot_log("baldur-mic: startInput FE PREPARE failed st=0x%x\r\n", (unsigned)st->lastDspStatus);
			return;
		}
		wuji_boot_log("baldur-mic: startInput repeat FE PREPARE st=0x%x (already prepared, continuing)\r\n",
		              (unsigned)st->lastDspStatus);
	}
	st->micGraphPrepared = true;
	uint32_t n3 = wuji_ar_graph_command(pkt, sizeof(pkt), st->apmSrcPort, ++st->gprToken,
	                                    WUJI_AR_OP_GRAPH_START, WUJI_AR_SG_CAPTURE);
	if (!n3 || !send_apm_cmd(st, pkt, n3, WUJI_AR_OP_GRAPH_START)) {
		wuji_boot_log("baldur-mic: startInput FE START failed st=0x%x\r\n", (unsigned)st->lastDspStatus);
		return;
	}
	uint32_t n4 = wuji_ar_graph_command(pkt, sizeof(pkt), st->apmSrcPort, ++st->gprToken,
	                                    WUJI_AR_OP_GRAPH_START, WUJI_AR_SG_MIC);
	if (!n4 || !send_apm_cmd(st, pkt, n4, WUJI_AR_OP_GRAPH_START)) {
		wuji_boot_log("baldur-mic: startInput BE START failed st=0x%x\r\n", (unsigned)st->lastDspStatus);
		uint32_t ns = wuji_ar_graph_command(pkt, sizeof(pkt), st->apmSrcPort, ++st->gprToken,
		                                    WUJI_AR_OP_GRAPH_STOP, WUJI_AR_SG_CAPTURE);
		if (ns) (void)send_apm_cmd(st, pkt, ns, WUJI_AR_OP_GRAPH_STOP);
		return;
	}
	st->micInFlight = 0U;
	for (uint32_t s = 0U; s < kMicSlots; ++s) {
		(void)submit_mic_read(st, s);
	}
	baldur_mic_hw_set_mute(0);
	st->micStartMs = now_ms();
	st->micHpfDone = false;
	st->micRunning = true;
	const uint64_t cur = frames_now(st);
	st->ctl->in_written = cur;
	st->ctl->in_frames  = 0ULL;
	__atomic_or_fetch(&st->ctl->state, ShengAudioInputRunning, __ATOMIC_ACQ_REL);
	wuji_boot_log("baldur-mic: capture STARTED (inFlight=%u ch=%u anchorNow=%llu)\r\n",
	              (unsigned)st->micInFlight, (unsigned)st->micChannels, (unsigned long long)cur);
}

static void
stop_input_path(WujiAudioState *st)
{
	if (!st->micRunning) {
		return;
	}
	st->micRunning = false;
	baldur_mic_hw_set_mute(1);
	uint8_t pkt[WUJI_GPR_MAX_PACKET];
	uint32_t n1 = wuji_ar_graph_command(pkt, sizeof(pkt), st->apmSrcPort, ++st->gprToken,
	                                    WUJI_AR_OP_GRAPH_STOP, WUJI_AR_SG_MIC);
	if (n1) (void)send_apm_cmd(st, pkt, n1, WUJI_AR_OP_GRAPH_STOP);
	uint32_t n2 = wuji_ar_graph_command(pkt, sizeof(pkt), st->apmSrcPort, ++st->gprToken,
	                                    WUJI_AR_OP_GRAPH_STOP, WUJI_AR_SG_CAPTURE);
	if (n2) (void)send_apm_cmd(st, pkt, n2, WUJI_AR_OP_GRAPH_STOP);

	struct wuji_ar_answer a;
	const uint64_t drainEnd = now_ms() + 100ULL;
	while (st->micInFlight > 0U && now_ms() < drainEnd) {
		if (!pop_rx_answer(st, &a, 20U)) break;
		if (a.opcode == WUJI_AR_OP_READ_DONE) {
			if (st->micInFlight > 0U) st->micInFlight--;
		} else if (a.opcode == WUJI_AR_OP_WRITE_DONE) {
			handle_async_answer(st, a);
		}
	}
	st->micInFlight = 0U;
	if (st->ctl) {
		__atomic_and_fetch(&st->ctl->state, ~ShengAudioInputRunning, __ATOMIC_ACQ_REL);
	}
	wuji_boot_log("baldur-mic: capture STOPPED (bufs=%u peakL=%u peakR=%u)\r\n",
	              (unsigned)st->micBufsDone, (unsigned)st->micPeakL, (unsigned)st->micPeakR);
}

static bool
submit_period(WujiAudioState *st, uint64_t period_idx, bool force_silence)
{
	uint8_t pkt[WUJI_GPR_MAX_PACKET];
	uint32_t off = wuji_audio_dma_ring_slot_offset(&st->dmaRing, period_idx);
	uint8_t *slot_va = st->dmaVa + off;

	if (force_silence) {
		memset(slot_va, 0, st->dmaRing.period_bytes);
	} else if (st->toneRunning) {
		int16_t tmp[WUJI_AUDIO_PERIOD_FRAMES * WUJI_AUDIO_CHANNELS];
		st->tonePhase = wuji_audio_gen_tone_s16(tmp, WUJI_AUDIO_PERIOD_FRAMES,
		                                        st->tonePhase, st->toneChMask, kToneGainQ15);
		if (st->streamBits == 16U) {
			memcpy(slot_va, tmp, st->dmaRing.period_bytes);
		} else {
			wuji_audio_s16_to_s24le(tmp, slot_va,
			                        WUJI_AUDIO_PERIOD_FRAMES * WUJI_AUDIO_CHANNELS);
		}
	} else if (st->outRing && st->ctl) {
		bool had_hole = false;
		uint64_t start_frame = period_idx * (uint64_t)WUJI_AUDIO_PERIOD_FRAMES;
		uint16_t peak = wuji_audio_ring_copy_period(
			st->outRing, SHENG_AUDIO_RING_FRAMES,
			start_frame, WUJI_AUDIO_PERIOD_FRAMES,
			slot_va, st->streamBits, true, &had_hole);
		if (had_hole && start_frame + WUJI_AUDIO_PERIOD_FRAMES <= st->ctl->out_written) {
			st->ctl->out_holes = st->ctl->out_holes + 1U;
		}
		if ((__atomic_load_n(&st->wantBits, __ATOMIC_ACQUIRE) & ShengAudioOutputRunning) != 0U &&
		    start_frame >= st->ctl->out_written) {
			st->ctl->out_late = st->ctl->out_late + 1U;
		}
		if (peak > (uint16_t)(wuji_audio_service_stats[7] & 0xFFFF)) {
			wuji_audio_service_stats[7] = (wuji_audio_service_stats[7] & ~0xFFFF) | (int32_t)peak;
		}
	} else {
		memset(slot_va, 0, st->dmaRing.period_bytes);
	}

	if (st->ctl && !st->toneRunning) {
		const uint64_t end_frame = (period_idx + 1ULL) * (uint64_t)WUJI_AUDIO_PERIOD_FRAMES;
		const uint64_t prev_consumed = __atomic_load_n(&st->ctl->out_consumed, __ATOMIC_ACQUIRE);
		if (end_frame > prev_consumed) {
			__atomic_store_n(&st->ctl->out_consumed, end_frame, __ATOMIC_RELEASE);
		}
	}

#if defined(__aarch64__)
	__asm__ volatile("dsb sy" ::: "memory");
#else
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
#endif

	uint64_t dsp_addr = wuji_audio_dma_ring_slot_dsp_addr(&st->dmaRing, period_idx);
	uint32_t n = wuji_ar_write(pkt, sizeof(pkt), st->dataSrcPort, (uint32_t)period_idx,
	                           dsp_addr, st->memHandle, st->dmaRing.period_bytes);
	if (!send_gpr(st, pkt, n)) {
		return false;
	}
	st->inFlight++;
	st->periodsSent++;
	if (st->ctl) {
		st->ctl->periods_sent = st->periodsSent;
	}
	return true;
}

static void
sync_playback_clock(WujiAudioState *st)
{
	if (!st->ctl || st->toneRunning) {
		return;
	}
	uint64_t now = frames_now(st);
	uint64_t played = st->donePeriod - st->firstPeriod;
	int64_t  lead = (int64_t)(st->nextPeriod * WUJI_AUDIO_PERIOD_FRAMES) - (int64_t)now;
	if (played < 2ULL * WUJI_AUDIO_INFLIGHT_TARGET) {
		return;
	}
	if (played == 2ULL * WUJI_AUDIO_INFLIGHT_TARGET) {
		st->baseLead = lead;
		int64_t want = lead + 2 * (int64_t)WUJI_AUDIO_PERIOD_FRAMES;
		if (want < (int64_t)kLeadFrames) want = (int64_t)kLeadFrames;
		if (want > 24000)                want = 24000;
		st->ctl->lead_frames = (uint32_t)want;
		return;
	}
	int64_t drift = lead - st->baseLead;
	if (drift > kDriftLimitFrames || drift < -kDriftLimitFrames) {
		int64_t target_frame = (int64_t)now + st->baseLead + (int64_t)(WUJI_AUDIO_PERIOD_FRAMES / 2U);
		if (target_frame < 0) target_frame = 0;
		st->nextPeriod = (uint64_t)target_frame / WUJI_AUDIO_PERIOD_FRAMES;
		st->resyncCount++;
	}
}

static void handle_async_answer(WujiAudioState *st, const struct wuji_ar_answer &a);

static bool
start_output_path(WujiAudioState *st, bool for_tone)
{
	if (st->running) {
		return true;
	}
	if (!st->graphReady) {
		return false;
	}

	/* Mandatory Wuji Safe Start Order (plan_fix19_audio.md §3.3):
	 * 1. Primary MI2S pins active (GPIO 122..125 mux=1, 8 mA)
	 * 2. AR_OP_GRAPH_PREPARE + AR_OP_GRAPH_START (starts 3.072 MHz BCLK + 48 kHz WS!)
	 * 3. Queue 4 initial silent periods so BCLK/WS are continuously clocked
	 * 4. Power up & unmute dual AW88480 amps (PLL lock succeeds cleanly on live BCLK!) */
	(void)wuji_aw88480_drv_set_mi2s_pins(true);
	if (!run_graph_cmd_pair(st, WUJI_AR_OP_GRAPH_PREPARE) ||
	    !run_graph_cmd_pair(st, WUJI_AR_OP_GRAPH_START)) {
		(void)wuji_aw88480_drv_stop_amps();
		return false;
	}

	if (!for_tone && st->outRing) {
		memset(st->outRing, 0, SHENG_AUDIO_RING_FRAMES * SHENG_AUDIO_OUT_CHANNELS * 2U);
	}
	st->firstPeriod = (frames_now(st) + WUJI_AUDIO_PERIOD_FRAMES - 1U) / WUJI_AUDIO_PERIOD_FRAMES;
	st->nextPeriod  = st->firstPeriod;
	st->donePeriod  = st->firstPeriod;
	st->inFlight    = 0U;
	st->running     = true;
	st->toneRunning = for_tone;
	if (st->ctl) {
		st->ctl->out_frames = 0ULL;
		__atomic_store_n(&st->ctl->out_consumed,
		                 st->firstPeriod * (uint64_t)WUJI_AUDIO_PERIOD_FRAMES,
		                 __ATOMIC_RELEASE);
	}

	/* Queue 4 initial silent periods before powering up AW88480 amps */
	while (st->inFlight < WUJI_AUDIO_INFLIGHT_TARGET) {
		if (!submit_period(st, st->nextPeriod, true)) {
			break;
		}
		st->nextPeriod++;
	}

	int amp_rc = wuji_aw88480_drv_start_amps();
	if (amp_rc == WUJI_AWPA_ERR_TIMEDOUT && !st->prmClkHeld) {
		/* SM8850 qcom,mi2s-tdm-is-hw-vote-needed: explicitly request PRI_MI2S_IBIT 3.072 MHz via PRM */
		uint8_t pkt[WUJI_GPR_MAX_PACKET];
		static const uint32_t kAttrs[2] = { 1U /* COUPLE_NO */, WUJI_AR_CLK_ATTR_NO_COUPLE };
		bool prmOk = false;
		for (unsigned ai = 0U; ai < 2U && !prmOk; ++ai) {
			uint32_t pn = wuji_ar_prm_clock(pkt, sizeof(pkt), st->prmSrcPort, ++st->gprToken,
			                                WUJI_AR_CLK_ID_PRI_MI2S_IBIT,
			                                WUJI_AR_PRI_MI2S_IBIT_HZ, kAttrs[ai]);
			if (pn > 0U && send_apm_cmd(st, pkt, pn, WUJI_AR_OP_PRM_REQUEST)) {
				prmOk = true;
				st->prmClkHeld = true;
			}
		}
		wuji_boot_log("wuji-audio: PRM PRI_MI2S_IBIT 3.072MHz vote ok=%u status=0x%x\r\n",
		              prmOk ? 1U : 0U, (unsigned)st->lastDspStatus);
		if (prmOk) {
			IOSleep(5U);
			amp_rc = wuji_aw88480_drv_start_amps();
		}
	}
	if (amp_rc != 0) {
		struct wuji_aw88480_drv_status as;
		wuji_aw88480_drv_get_status(&as);
		wuji_boot_log("wuji-audio: AW88480 start_amps failed rc=%d L(sysst=0x%04x,flt=0x%x) R(sysst=0x%04x,flt=0x%x)\r\n",
		              amp_rc, (unsigned)as.left_sysst, (unsigned)as.left_faults,
		              (unsigned)as.right_sysst, (unsigned)as.right_faults);
		st->running     = false;
		st->toneRunning = false;
		(void)wuji_aw88480_drv_stop_amps();
		(void)run_graph_cmd_pair(st, WUJI_AR_OP_GRAPH_STOP);
		if (st->prmClkHeld) {
			uint8_t pkt[WUJI_GPR_MAX_PACKET];
			uint32_t pn = wuji_ar_prm_clock(pkt, sizeof(pkt), st->prmSrcPort, ++st->gprToken,
			                                WUJI_AR_CLK_ID_PRI_MI2S_IBIT, 0U, 0U);
			if (pn > 0U) (void)send_apm_cmd(st, pkt, pn, WUJI_AR_OP_PRM_RELEASE);
			st->prmClkHeld = false;
		}
		struct wuji_ar_answer a;
		uint64_t drainEnd = now_ms() + 100ULL;
		while (st->inFlight > 0U && now_ms() < drainEnd) {
			if (!pop_rx_answer(st, &a, 20U)) continue;
			if (a.opcode == WUJI_AR_OP_READ_DONE) handle_async_answer(st, a);
			else if (a.opcode == WUJI_AR_OP_WRITE_DONE) {
				if (st->inFlight > 0U) st->inFlight--;
				st->periodsDone++;
			}
		}
		st->inFlight    = 0U;
		return false;
	}

	if (!for_tone) {
		sync_hal_volume_mute(st);
	}
	{
		struct wuji_aw88480_drv_status as;
		wuji_aw88480_drv_get_status(&as);
		wuji_boot_log("wuji-audio: AW88480 active L(st=%u,sysst=0x%04x,att=%u) R(st=%u,sysst=0x%04x,att=%u) vol=%u%%\r\n",
		              (unsigned)as.left_state, (unsigned)as.left_sysst, (unsigned)as.left_atten,
		              (unsigned)as.right_state, (unsigned)as.right_sysst, (unsigned)as.right_atten,
		              (unsigned)as.volume_pct);
	}
	if (st->ctl) {
		__atomic_or_fetch(&st->ctl->state, ShengAudioOutputRunning, __ATOMIC_ACQ_REL);
	}
	return true;
}

static void
stop_output_path(WujiAudioState *st)
{
	if (!st->running) {
		return;
	}
	st->running     = false;
	st->toneRunning = false;

	/* Mandatory Wuji Safe Stop Order (plan_fix19_audio.md §3.3):
	 * 1. Click-free mute + power-down AW88480 amps FIRST
	 * 2. AR_OP_GRAPH_STOP (+ PRM clock release if held)
	 * 3. Drain any residual in-flight AR_OP_WRITE_DONE */
	(void)wuji_aw88480_drv_stop_amps();
	(void)run_graph_cmd_pair(st, WUJI_AR_OP_GRAPH_STOP);
	if (st->prmClkHeld) {
		uint8_t pkt[WUJI_GPR_MAX_PACKET];
		uint32_t pn = wuji_ar_prm_clock(pkt, sizeof(pkt), st->prmSrcPort, ++st->gprToken,
		                                WUJI_AR_CLK_ID_PRI_MI2S_IBIT, 0U, 0U);
		if (pn > 0U) (void)send_apm_cmd(st, pkt, pn, WUJI_AR_OP_PRM_RELEASE);
		st->prmClkHeld = false;
	}

	struct wuji_ar_answer a;
	uint64_t drainEnd = now_ms() + 100ULL;
	while (st->inFlight > 0U && now_ms() < drainEnd) {
		if (!pop_rx_answer(st, &a, 20U)) continue;
		if (a.opcode == WUJI_AR_OP_READ_DONE) handle_async_answer(st, a);
		else if (a.opcode == WUJI_AR_OP_WRITE_DONE) {
			if (st->inFlight > 0U) st->inFlight--;
		}
	}
	st->inFlight = 0U;

	if (st->ctl) {
		__atomic_and_fetch(&st->ctl->state, ~ShengAudioOutputRunning, __ATOMIC_ACQ_REL);
	}
}

static void
handle_async_answer(WujiAudioState *st, const struct wuji_ar_answer &a)
{
	if (a.opcode == WUJI_AR_OP_READ_DONE) {
		if (st->micInFlight > 0U) {
			st->micInFlight--;
		}
		const uint32_t slot = a.token;
		if (st->micRunning && a.status == 0U && slot < kMicSlots &&
		    st->micDmaVa && st->inRing && st->ctl) {
			uint32_t sz = a.data_bytes;
			if (sz > kMicPeriodBytes) sz = kMicPeriodBytes;
			const uint32_t stride = st->micChannels * (uint32_t)sizeof(int16_t);
			const uint32_t frames = stride ? (sz / stride) : 0U;
#if defined(__aarch64__)
			__asm__ volatile("dsb sy" ::: "memory");
#else
			__atomic_thread_fence(__ATOMIC_ACQUIRE);
#endif
			const volatile int16_t *src = reinterpret_cast<const volatile int16_t *>(
				st->micDmaVa + static_cast<size_t>(slot) * kMicPeriodBytes);
			uint64_t w = st->ctl->in_written;
			const uint64_t nowF = frames_now(st);
			if (w + 19200ULL < nowF || w > nowF + 19200ULL) {
				w = (nowF > frames) ? (nowF - frames) : 0ULL;
			}
			uint32_t pkL = 0U, pkR = 0U;
			if (st->micChannels == 2U) {
				for (uint32_t i = 0U; i < frames; ++i) {
					const int16_t sL = src[2U * i + 0U];
					const int16_t sR = src[2U * i + 1U];
					const int16_t mix = static_cast<int16_t>(((int32_t)sL + (int32_t)sR) >> 1);
					st->inRing[(w + i) % SHENG_AUDIO_RING_FRAMES] = mix;
					const uint32_t mL = static_cast<uint32_t>(sL < 0 ? -sL : sL);
					const uint32_t mR = static_cast<uint32_t>(sR < 0 ? -sR : sR);
					if (mL > pkL) pkL = mL;
					if (mR > pkR) pkR = mR;
				}
			} else {
				for (uint32_t i = 0U; i < frames; ++i) {
					const int16_t s = src[i];
					st->inRing[(w + i) % SHENG_AUDIO_RING_FRAMES] = s;
					const uint32_t m = static_cast<uint32_t>(s < 0 ? -s : s);
					if (m > pkL) pkL = m;
				}
			}
#if defined(__aarch64__)
			__asm__ volatile("dsb sy" ::: "memory");
#else
			__atomic_thread_fence(__ATOMIC_RELEASE);
#endif
			st->ctl->in_written = w + frames;
			st->micFramesTotal += frames;
			st->ctl->in_frames  = st->micFramesTotal;
			st->micBufsDone++;
			if (pkL > st->micPeakL) st->micPeakL = pkL;
			if (pkR > st->micPeakR) st->micPeakR = pkR;
			if (!st->micHpfDone && (now_ms() - st->micStartMs) >= 300ULL) {
				st->micHpfDone = true;
				baldur_mic_hw_hpf_settle();
			}
			(void)submit_mic_read(st, slot);
		}
		return;
	}
	if (a.opcode != WUJI_AR_OP_WRITE_DONE) {
		return;
	}
	if (st->inFlight > 0U) {
		st->inFlight--;
	}
	st->donePeriod++;
	st->periodsDone++;
	if (st->ctl) {
		st->ctl->out_frames   = (st->donePeriod - st->firstPeriod) * WUJI_AUDIO_PERIOD_FRAMES;
		st->ctl->periods_done = st->periodsDone;
		if (a.status != 0U) {
			st->ctl->dsp_status = (int32_t)a.status;
		}
	}
	if (!st->running) {
		return;
	}
	sync_playback_clock(st);
	while (st->inFlight < WUJI_AUDIO_INFLIGHT_TARGET) {
		if (!submit_period(st, st->nextPeriod, false)) {
			break;
		}
		st->nextPeriod++;
	}
}

/* --- Main Audio Worker Thread --- */

static void
audio_worker_thread(void *arg, wait_result_t)
{
	WujiAudioState *st = static_cast<WujiAudioState *>(arg);
	if (!st) {
		return;
	}

	/* Stage 1: Probe or initialize dual AW882xx SmartPAs on QUP1 SE4 (with optional ACF tuning) */
	const bool probe_only = (st->bootMode == 1U);
	const uint8_t *acf_blob = nullptr;
	uint32_t acf_len = 0U;
	if (baldur_addon_fw_get_cached &&
	    baldur_addon_fw_get_cached("aw882xx_acf.bin", &acf_blob, &acf_len) != 0) {
		acf_blob = nullptr;
		acf_len  = 0U;
	}
	int pa_rc = wuji_aw88480_drv_init(probe_only, acf_blob, (size_t)acf_len, 32U);
	if (pa_rc == 0 && !probe_only) {
		(void)wuji_aw88480_drv_set_volume(st->initVolPct);
		(void)wuji_aw88480_drv_set_mute(false);
	}
	if (probe_only) {
		st->stage   = kStageProbeOnly;
		st->lastErr = pa_rc;
		return;
	}

	/* Stage 2: Apps-SMMU masked bypass + 0xD0000000 Normal-NC DMA ring */
	st->stage = kStageSmmu;
	if (!setup_smmu_bypass(st)) {
		st->stage = -kStageSmmu;
		return;
	}
	st->stage = kStageDmaBuf;
	if (!setup_dma_buffer(st)) {
		st->stage = -kStageDmaBuf;
		return;
	}

	/* Stage 3: Publish CoreAudio HAL service (ShengAudio) */
	st->stage = kStageSharedHal;
	(void)setup_shared_hal(st);

	/* Wait for ADSP GLINK transport registration (from fix19-adsp-imu) and bring up AudioReach */
	st->stage = kStageWaitAdsp;
	for (;;) {
		if (!st->graphReady) {
			AdspBinding b;
			if (snapshot_adsp_binding(&b) && b.ops.is_ready && b.ops.is_ready(b.ctx)) {
				if (!st->glinkCh) {
					st->glinkCh = b.ops.open_channel(
						b.ctx, "adsp_apps", kGlinkIntentSize, kGlinkIntentCount,
						adsp_on_state_cb, adsp_on_rx_cb, st);
				}
				if (st->glinkCh && __atomic_load_n(&st->glinkUp, __ATOMIC_ACQUIRE) != 0U) {
					if (bringup_audioreach_graph(st)) {
						st->stage   = kStageServing;
						st->serving = 1U;
						if (st->ctl) {
							__atomic_or_fetch(&st->ctl->state,
							                  ShengAudioOutputReady,
							                  __ATOMIC_ACQ_REL);
						}
						/* Non-fatal WCD9395 dual analog mic bring-up: speakers stay 100% live if mic fails */
						(void)bringup_mic_graph(st);
					} else {
						IOSleep(500U);
					}
				} else {
					IOSleep(50U);
				}
			} else {
				/* Wait gently for ADSP GLINK transport to become ready */
				const uint32_t seq = __atomic_load_n(&st->wakeSeq, __ATOMIC_ACQUIRE);
				wait_worker_ms(st, seq, 250U);
			}
			continue;
		}

		/* Active serving loop: sample wakeSeq before control processing, drain RX
		 * non-blocking, then sleep only when idle so StartOutput/volume never stall 100 ms. */
		const uint32_t wakeSeq = __atomic_load_n(&st->wakeSeq, __ATOMIC_ACQUIRE);
		struct wuji_ar_answer a;
		const bool gotRx = pop_rx_answer(st, &a, 0U);
		if (gotRx) {
			handle_async_answer(st, a);
		}

		const uint64_t now = now_ms();

		/* Handle console test-tone request */
		IOLockLock(st->lock);
		bool    wantTone = st->toneReqActive;
		uint8_t toneMask = st->toneChMask;
		IOLockUnlock(st->lock);

		if (wantTone && !st->toneRunning) {
			st->toneChMask = toneMask;
			st->tonePhase  = 0U;
			st->toneEndMs  = now + kToneDurationMs;
			if (!st->running) {
				if (!start_output_path(st, true)) {
					IOLockLock(st->lock);
					st->toneReqActive = false;
					IOLockUnlock(st->lock);
				}
			} else {
				st->toneRunning = true;
			}
		} else if (st->toneRunning && (!wantTone || now >= st->toneEndMs)) {
			IOLockLock(st->lock);
			st->toneReqActive = false;
			IOLockUnlock(st->lock);
			st->toneRunning = false;
			if ((__atomic_load_n(&st->wantBits, __ATOMIC_ACQUIRE) & ShengAudioOutputRunning) == 0U) {
				stop_output_path(st);
			}
		}

		/* Handle immediate console 'audio stop' cleanly on worker thread */
		if (__atomic_exchange_n(&st->forceStop, 0U, __ATOMIC_ACQ_REL) != 0U) {
			IOLockLock(st->lock);
			st->toneReqActive = false;
			IOLockUnlock(st->lock);
			st->stopAskedMs = 0ULL;
			stop_output_path(st);
		}

		/* Handle CoreAudio HAL StartOutput / StopOutput + 5 s idle power-down */
		const bool halWant =
			((__atomic_load_n(&st->wantBits, __ATOMIC_ACQUIRE) & ShengAudioOutputRunning) != 0U);
		if (halWant) {
			st->stopAskedMs = 0ULL;
			if (!st->running) {
				(void)start_output_path(st, false);
			}
		} else if (st->running && !st->toneRunning) {
			if (st->stopAskedMs == 0ULL) {
				st->stopAskedMs = now;
			} else if (now - st->stopAskedMs >= kIdleStopMs) {
				stop_output_path(st);
				st->stopAskedMs = 0ULL;
			}
		}

		/* Handle CoreAudio HAL StartInput / StopInput + console 'audio mic' test */
		const uint32_t testEnd = __atomic_load_n(&st->micTestEndMs, __ATOMIC_ACQUIRE);
		const bool micTestWant = (testEnd != 0U && (uint32_t)now < testEnd);
		if (testEnd != 0U && !micTestWant) {
			__atomic_store_n(&st->micTestEndMs, 0U, __ATOMIC_RELEASE);
		}
		const bool halMicWant =
			((__atomic_load_n(&st->wantBits, __ATOMIC_ACQUIRE) & ShengAudioInputRunning) != 0U);
		if (halMicWant || micTestWant) {
			st->micStopAskedMs = 0ULL;
			if (!st->micRunning && st->micGraphReady) {
				start_input_path(st);
			}
		} else if (st->micRunning) {
			if (st->micStopAskedMs == 0ULL) {
				st->micStopAskedMs = now;
			} else if (now - st->micStopAskedMs >= kMicIdleStopMs) {
				stop_input_path(st);
				st->micStopAskedMs = 0ULL;
			}
		}

		/* Sync CoreAudio HAL mute & volume changes to AW882xx SmartPAs */
		sync_hal_volume_mute(st);

		/* Periodic speaker health check while running (~every 100 periods = 1 s) */
		if (st->running && (st->periodsDone / 100U) > st->healthChecks) {
			st->healthChecks = st->periodsDone / 100U;
			uint16_t ls = 0U, rs = 0U;
			if (wuji_aw88480_drv_check_health(&ls, &rs) == WUJI_AWPA_ERR_FAULT) {
				wuji_boot_log("wuji-audio: AW88480 hardware fault L=0x%04x R=0x%04x -> safe stop\r\n",
				              (unsigned)ls, (unsigned)rs);
				stop_output_path(st);
			}
		}
		if (!gotRx) {
			const bool asleepIdle = !st->running && !st->micRunning &&
			    st->stopAskedMs == 0ULL && st->micStopAskedMs == 0ULL &&
			    (&baldur_screen_state != nullptr) &&
			    ((__atomic_load_n(&baldur_screen_state, __ATOMIC_ACQUIRE) & 1U) != 0U);
			const uint32_t waitMs = (st->running || st->micRunning) ? 20U
			                      : (asleepIdle ? 30000U : 100U);
			wait_worker_ms(st, wakeSeq, waitMs);
		}
	}
}

static bool
str_ieq(const char *a, const char *b)
{
	while (*a && *b) {
		char ca = *a++, cb = *b++;
		if (ca >= 'A' && ca <= 'Z') ca = (char)(ca + ('a' - 'A'));
		if (cb >= 'A' && cb <= 'Z') cb = (char)(cb + ('a' - 'A'));
		if (ca != cb) return false;
	}
	return (*a == '\0' && *b == '\0');
}

static bool
str_istarts(const char *s, const char *prefix, const char **rest_out)
{
	while (*prefix) {
		char ca = *s++, cb = *prefix++;
		if (ca >= 'A' && ca <= 'Z') ca = (char)(ca + ('a' - 'A'));
		if (cb >= 'A' && cb <= 'Z') cb = (char)(cb + ('a' - 'A'));
		if (ca != cb) return false;
	}
	if (*s != '\0' && *s != ' ' && *s != '\t') {
		return false;
	}
	while (*s == ' ' || *s == '\t') {
		s++;
	}
	if (rest_out) {
		*rest_out = s;
	}
	return true;
}

static bool
parse_u32_simple(const char *s, uint32_t *out)
{
	if (!s || *s < '0' || *s > '9') {
		return false;
	}
	uint32_t v = 0U;
	while (*s >= '0' && *s <= '9') {
		if (v > 400000000U) return false;
		v = v * 10U + (uint32_t)(*s - '0');
		s++;
	}
	while (*s == ' ' || *s == '\t') {
		s++;
	}
	if (*s != '\0') {
		return false;
	}
	*out = v;
	return true;
}

} /* namespace */

/* --- Public Hookable ADSP Transport API --- */

extern "C" void
wuji_audio_register_adsp_transport(const struct wuji_audio_adsp_ops *ops, void *ctx)
{
	bind_lock();
	if (ops) {
		gAdspBind.ops   = *ops;
		gAdspBind.ctx   = ctx;
		gAdspBind.valid = true;
	} else {
		memset(&gAdspBind, 0, sizeof(gAdspBind));
	}
	bind_unlock();

	WujiAudioState *st = __atomic_load_n(&gAud, __ATOMIC_ACQUIRE);
	if (st) {
		wake_worker(st);
	}
}

extern "C" bool
wuji_audio_adsp_ready(void)
{
	AdspBinding b;
	if (!snapshot_adsp_binding(&b) || !b.ops.is_ready) {
		return false;
	}
	return b.ops.is_ready(b.ctx);
}

/* --- Strong Callbacks for wuji_audio_service.cpp (ShengAudio IOUserClient) --- */

extern "C" IOBufferMemoryDescriptor *
wuji_audio_service_memory(uint32_t type)
{
	WujiAudioState *st = __atomic_load_n(&gAud, __ATOMIC_ACQUIRE);
	if (!st) {
		return nullptr;
	}
	IOBufferMemoryDescriptor *m = nullptr;
	switch (type) {
	case ShengAudioMemoryControl: m = st->ctlMem; break;
	case ShengAudioMemoryOutput:  m = st->outMem; break;
	case ShengAudioMemoryInput:   m = st->inMem;  break;
	default: return nullptr;
	}
	if (m) {
		m->retain();
	}
	return m;
}

extern "C" int
wuji_audio_service_request(uint32_t selector)
{
	WujiAudioState *st = __atomic_load_n(&gAud, __ATOMIC_ACQUIRE);
	if (!st || __atomic_load_n(&st->serving, __ATOMIC_ACQUIRE) == 0U) {
		return -1;
	}
	switch (selector) {
	case ShengAudioStartOutput:
		__atomic_or_fetch(&st->wantBits, ShengAudioOutputRunning, __ATOMIC_ACQ_REL);
		wake_worker(st);
		return 0;
	case ShengAudioStopOutput:
		__atomic_and_fetch(&st->wantBits, ~ShengAudioOutputRunning, __ATOMIC_ACQ_REL);
		wake_worker(st);
		return 0;
	case ShengAudioStartInput:
		if (!st->micGraphReady) {
			return 0;
		}
		__atomic_or_fetch(&st->wantBits, ShengAudioInputRunning, __ATOMIC_ACQ_REL);
		wake_worker(st);
		return 0;
	case ShengAudioStopInput:
		__atomic_and_fetch(&st->wantBits, ~ShengAudioInputRunning, __ATOMIC_ACQ_REL);
		wake_worker(st);
		return 0;
	default:
		return -1;
	}
}

/* --- Public Startup & Console Command Entry Points --- */

extern "C" void
wuji_audio_start(void)
{
	uint32_t mode = 0U;
	PE_parse_boot_argn("wuji-audio", &mode, sizeof(mode));
	if (mode == 0U) {
		PE_parse_boot_argn("audio", &mode, sizeof(mode));
	}
	if (mode == 0U) {
		return; /* Strictly inert by default */
	}
	if (mode > 2U) {
		mode = 2U;
	}
	if (__atomic_exchange_n(&gAudSched, 1U, __ATOMIC_ACQ_REL) != 0U) {
		return;
	}

	WujiAudioState *st = static_cast<WujiAudioState *>(
		IOMallocZeroData(sizeof(WujiAudioState)));
	if (!st) {
		wuji_boot_log("wuji-audio: state alloc failed\r\n");
		return;
	}
	st->lock   = IOLockAlloc();
	st->rxLock = IOSimpleLockAlloc();
	if (!st->lock || !st->rxLock) {
		if (st->lock)   IOLockFree(st->lock);
		if (st->rxLock) IOSimpleLockFree(st->rxLock);
		IOFreeData(st, sizeof(WujiAudioState));
		return;
	}

	st->bootMode    = mode;
	st->dmaPa       = WUJI_AR_DMA_PA_DEFAULT;
	st->streamBits  = 16U;
	st->initVolPct  = 82U;
	st->apmSrcPort  = WUJI_GPR_PORT_APM; /* 1U: Kaanapali ADSP APM service port (patch 0076) */
	st->prmSrcPort  = WUJI_GPR_PORT_PRM; /* 2U: Kaanapali ADSP PRM service port */
	st->dataSrcPort = WUJI_GPR_PORT_APM; /* 1U default; override via audio-gpr-port=0x2001 */
	st->micMode     = 2U;                /* Default: WCD9395 dual AMIC1+AMIC4 capture (baldur-mic=0 rollback) */

	uint32_t micArg = 2U;
	if (PE_parse_boot_argn("baldur-mic", &micArg, sizeof(micArg))) {
		st->micMode = (micArg > 2U) ? 2U : micArg;
	}
	st->micChannels     = (st->micMode == 1U) ? 1U : 2U;
	st->micPeriodFrames = kMicPeriodBytes / (st->micChannels * (uint32_t)sizeof(int16_t));

	uint64_t paArg = 0ULL;
	if (PE_parse_boot_argn("wuji-audio-pa", &paArg, sizeof(paArg)) &&
	    (paArg & 0xFFFULL) == 0ULL && paArg != 0ULL &&
	    paArg + WUJI_AR_DMA_SIZE <= 0x100000000ULL) {
		st->dmaPa = paArg;
	}
	uint32_t volArg = 0U;
	if (PE_parse_boot_argn("wuji-audio-vol", &volArg, sizeof(volArg))) {
		st->initVolPct = (volArg > 100U) ? 100U : (uint8_t)volArg;
	}
	uint32_t curveArg = 1U;
	(void)PE_parse_boot_argn("baldur-audio-curve", &curveArg, sizeof(curveArg));
	st->loudnessCurve = (curveArg != 0U);
	uint32_t bitsArg = 0U;
	if (PE_parse_boot_argn("wuji-audio-bits", &bitsArg, sizeof(bitsArg)) &&
	    (bitsArg == 16U || bitsArg == 24U)) {
		st->streamBits = (uint16_t)bitsArg;
	}
	uint32_t gprPortArg = 0U;
	if (PE_parse_boot_argn("audio-gpr-port", &gprPortArg, sizeof(gprPortArg)) &&
	    gprPortArg != 0U) {
		st->apmSrcPort  = gprPortArg;
		st->dataSrcPort = gprPortArg;
		st->prmSrcPort  = (gprPortArg == WUJI_GPR_PORT_APM) ? WUJI_GPR_PORT_PRM : gprPortArg;
	}

	__atomic_store_n(&gAud, st, __ATOMIC_RELEASE);

	/* Auto-wire live Hexagon ADSP GLINK transport (wuji_adsp_iface.h) when wuji-audio >= 2.
	 * When wuji-adsp >= 1, pre-register "adsp_apps" synchronously BEFORE wuji_adsp_start()
	 * boots ADSP so zero remote OPEN messages are lost during initial GLINK handshake. */
	if (st->bootMode >= 2U) {
		bind_lock();
		const bool hasCustom = gAdspBind.valid;
		bind_unlock();
		if (!hasCustom) {
			wuji_audio_register_adsp_transport(&kLiveAdspOps, nullptr);
		}
		uint32_t adspMode = 0U;
		if (!PE_parse_boot_argn("wuji-adsp", &adspMode, sizeof(adspMode))) {
			(void)PE_parse_boot_argn("adsp", &adspMode, sizeof(adspMode));
		}
		if (adspMode >= 1U) {
			AdspBinding b;
			if (snapshot_adsp_binding(&b) && b.ops.open_channel) {
				st->glinkCh = b.ops.open_channel(
					b.ctx, WUJI_ADSP_GPR_CHANNEL, kGlinkIntentSize, kGlinkIntentCount,
					adsp_on_state_cb, adsp_on_rx_cb, st);
			}
		}
	}

	kern_return_t kr = kernel_thread_start(audio_worker_thread, st, &st->worker);
	if (kr != KERN_SUCCESS) {
		wuji_boot_log("wuji-audio: worker start failed kr=%d\r\n", (int)kr);
		return;
	}
	thread_deallocate(st->worker);
	wuji_boot_log("wuji-audio: started mode=%u dma=0x%llx bits=%u vol=%u%% gpr=(%u/%u/0x%x) intent=%u\r\n",
	              (unsigned)st->bootMode, (unsigned long long)st->dmaPa,
	              (unsigned)st->streamBits, (unsigned)st->initVolPct,
	              (unsigned)st->apmSrcPort, (unsigned)st->prmSrcPort,
	              (unsigned)st->dataSrcPort, (unsigned)kGlinkIntentSize);
}

extern "C" size_t
wuji_audio_format_status(char *buf, size_t cap)
{
	if (!buf || cap == 0U) {
		return 0U;
	}
	char paBuf[224];
	paBuf[0] = '\0';
	(void)wuji_aw88480_drv_format_status(paBuf, sizeof(paBuf));

	WujiAudioState *st = __atomic_load_n(&gAud, __ATOMIC_ACQUIRE);
	if (!st) {
		int n = snprintf(buf, cap, "[wuji-audio] mode=0(off) adsp=%u %s",
		                 wuji_audio_adsp_ready() ? 1U : 0U, paBuf);
		return (n < 0) ? 0U : (((size_t)n >= cap) ? (cap - 1U) : (size_t)n);
	}
	struct wuji_aw88480_drv_status as;
	wuji_aw88480_drv_get_status(&as);
	int n = snprintf(buf, cap,
	                 "[wuji-audio] mode=%u stg=%d adsp=%u spf=%u grp=%u hdl=0x%x run=%u "
	                 "per=%u/%u smmu=%u(%u/%u) hal=%d att=%u/%u mic=(m=%u,rdy=%u,run=%u,dev=%u,buf=%u,pk=%u/%u) %s",
	                 (unsigned)st->bootMode, (int)st->stage,
	                 wuji_audio_adsp_ready() ? 1U : 0U,
	                 st->spfReady ? 1U : 0U,
	                 st->graphReady ? 1U : 0U,
	                 (unsigned)st->memHandle,
	                 st->running ? 1U : 0U,
	                 (unsigned)st->periodsSent, (unsigned)st->periodsDone,
	                 st->smmuDone ? 1U : 0U,
	                 (unsigned)st->smmuPlan.entry[0].slot,
	                 (unsigned)st->smmuPlan.entry[1].slot,
	                 (int)wuji_audio_service_stats[0],
	                 (unsigned)as.left_atten, (unsigned)as.right_atten,
	                 (unsigned)st->micMode,
	                 st->micGraphReady ? 1U : 0U,
	                 st->micRunning ? 1U : 0U,
	                 (unsigned)baldur_mic_hw_dev(),
	                 (unsigned)st->micBufsDone,
	                 (unsigned)st->micPeakL,
	                 (unsigned)st->micPeakR,
	                 paBuf);
	if (n < 0) {
		buf[0] = '\0';
		return 0U;
	}
	return ((size_t)n >= cap) ? (cap - 1U) : (size_t)n;
}

extern "C" int
wuji_audio_cmd_fmt(const char *arg, char *out, size_t cap)
{
	if (!out || cap == 0U) {
		return -22;
	}
	const char *s = arg ? arg : "";
	while (*s == ' ' || *s == '\t') {
		s++;
	}

	if (*s == '\0' || str_ieq(s, "status")) {
		(void)wuji_audio_format_status(out, cap);
		return 0;
	}

	if (str_ieq(s, "probe")) {
		int rc = wuji_aw88480_drv_probe();
		char stBuf[320];
		(void)wuji_audio_format_status(stBuf, sizeof(stBuf));
		(void)snprintf(out, cap, "probe rc=%d %s", rc, stBuf);
		return rc;
	}

	const char *rest = nullptr;
	if (str_istarts(s, "vol", &rest)) {
		uint32_t pct = 0U;
		if (!parse_u32_simple(rest, &pct) || pct > 100U) {
			(void)snprintf(out, cap, "[wuji-audio] usage: audio vol <0..100>");
			return -22;
		}
		int rc = wuji_aw88480_drv_set_volume((uint8_t)pct);
		uint16_t atten = wuji_aw88480_vol_pct_to_atten((uint8_t)pct);
		(void)snprintf(out, cap, "[wuji-audio] vol=%u%% atten=%u(cap>=%u) rc=%d",
		               (unsigned)pct, (unsigned)atten,
		               (unsigned)WUJI_AW88480_MIN_ATTEN_CAP, rc);
		return rc;
	}

	if (str_ieq(s, "mute")) {
		int rc = wuji_aw88480_drv_set_mute(true);
		(void)snprintf(out, cap, "[wuji-audio] mute=1 rc=%d", rc);
		return rc;
	}
	if (str_ieq(s, "unmute")) {
		int rc = wuji_aw88480_drv_set_mute(false);
		(void)snprintf(out, cap, "[wuji-audio] mute=0 rc=%d", rc);
		return rc;
	}
	if (str_ieq(s, "stop")) {
		WujiAudioState *st = __atomic_load_n(&gAud, __ATOMIC_ACQUIRE);
		if (st && st->lock) {
			__atomic_and_fetch(&st->wantBits, ~ShengAudioOutputRunning, __ATOMIC_ACQ_REL);
			IOLockLock(st->lock);
			st->toneReqActive = false;
			IOLockUnlock(st->lock);
			__atomic_store_n(&st->forceStop, 1U, __ATOMIC_RELEASE);
			wake_worker(st);
		}
		int rc = wuji_aw88480_drv_stop_amps();
		(void)snprintf(out, cap, "[wuji-audio] stopped rc=%d", rc);
		return rc;
	}

	if (str_ieq(s, "mic")) {
		WujiAudioState *st = __atomic_load_n(&gAud, __ATOMIC_ACQUIRE);
		if (!st || !st->micGraphReady) {
			(void)snprintf(out, cap, "[baldur-mic] unavailable mode=%u rdy=%u dev=%u",
			               st ? (unsigned)st->micMode : 0U,
			               (st && st->micGraphReady) ? 1U : 0U,
			               (unsigned)baldur_mic_hw_dev());
			return -19;
		}
		__atomic_store_n(&st->micTestEndMs, (uint32_t)(now_ms() + 1000ULL), __ATOMIC_RELEASE);
		wake_worker(st);
		(void)snprintf(out, cap, "[baldur-mic] 1000ms capture queued ch=%u bufs=%u peak=%u/%u",
		               (unsigned)st->micChannels, (unsigned)st->micBufsDone,
		               (unsigned)st->micPeakL, (unsigned)st->micPeakR);
		return 0;
	}

	if (str_istarts(s, "test", &rest) || str_istarts(s, "tone", &rest)) {
		WujiAudioState *st = __atomic_load_n(&gAud, __ATOMIC_ACQUIRE);
		if (!st || !st->graphReady) {
			(void)snprintf(out, cap,
			               "[wuji-audio] test unavailable: mode=%u adsp=%u graph=%u (need wuji-audio=2 + ADSP)",
			               st ? (unsigned)st->bootMode : 0U,
			               wuji_audio_adsp_ready() ? 1U : 0U,
			               (st && st->graphReady) ? 1U : 0U);
			return -19;
		}
		if (str_ieq(rest, "off") || str_ieq(rest, "stop")) {
			IOLockLock(st->lock);
			st->toneReqActive = false;
			IOLockUnlock(st->lock);
			wake_worker(st);
			(void)snprintf(out, cap, "[wuji-audio] test tone off");
			return 0;
		}
		uint8_t mask = WUJI_AUDIO_TONE_STEREO;
		if (str_ieq(rest, "l") || str_ieq(rest, "left")) {
			mask = WUJI_AUDIO_TONE_LEFT;
		} else if (str_ieq(rest, "r") || str_ieq(rest, "right")) {
			mask = WUJI_AUDIO_TONE_RIGHT;
		} else if (*rest != '\0' && !str_ieq(rest, "lr") && !str_ieq(rest, "stereo")) {
			(void)snprintf(out, cap, "[wuji-audio] usage: audio test [l|r|lr|off]");
			return -22;
		}
		IOLockLock(st->lock);
		st->toneChMask    = mask;
		st->toneReqActive = true;
		IOLockUnlock(st->lock);
		wake_worker(st);
		(void)snprintf(out, cap, "[wuji-audio] 750Hz test tone queued ch=0x%x dur=%ums",
		               (unsigned)mask, (unsigned)kToneDurationMs);
		return 0;
	}

	(void)snprintf(out, cap,
	               "[wuji-audio] cmds: audio | audio probe | audio test [l|r|lr|off] | audio vol <0..100> | audio mute|unmute|stop");
	return -22;
}

extern "C" int
wuji_audio_cmd(const char *arg)
{
	char line[384];
	int rc = wuji_audio_cmd_fmt(arg, line, sizeof(line));
	wuji_boot_log("\r\n%s\r\n", line);
	return rc;
}
