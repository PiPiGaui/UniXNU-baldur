/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Lenovo Legion Y700 Wuji (TB324ZC / SM8850 qcom,canoe v2) WCN7860 Peach/Brahma
 * Bluetooth Kernel Driver (`QUP3 SE5` HSUART0 + `QcaBluetooth` + Read-Only LUN 4 FAT12).
 *
 * Verified SM8850 hardware facts:
 *   - QUP3 wrapper 0x019C0000 (HW_VER >= 0x20050000), SE5 UART 0x01994000 (proto == 2).
 *   - Serial IRQ: GIC SPI 587 -> INTID 619 (level-high via armcpu_spi_attach).
 *   - RX Wake IRQ: INTID 240 (TLMM Summary SPI 208) is intentionally NOT attached/unmasked
 *     because 200+ GPIOs (including polled touch/PMIC/UEFI pins) share that level-high line;
 *     host QUP3 SE5 stays clocked on dedicated SPI 587 (INTID 619) with IBS clock-gating off.
 *   - TLMM 0x0F100000: GPIOs 24..27 func 1 (qup3_se5_l0..l3); GPIO 18 SW_CTRL.
 *   - GCC 0x00100000: GPLL0 vote 0x52020 bit 0; QUP3+SE5 vote 0x52018 bits 8..11,17 via
 *     lock-free 3-way CAS arbiter (shared with Touch QUP4 and Wi-Fi PCIe0 PHY AUX);
 *     dual-mode Hardware DFS (CMD_DFSR 0xA8654) vs Direct RCG2 (0xA8640..0xA8650).
 *   - Apps-SMMU 0x15000000: QUP3 SID 0x04C3/mask 0x0 high 64-bit bypass bank under
 *     wuji_apps_smmu_lock() with mandatory UFS SMR0/S2CR0/CB0 census check.
 *   - Shared WCN7860 Power: wuji_wcn_power_get/put(WUJI_WCN_BT) + wuji_wcn_set_bt_en()
 *     (6 shared VRM rails + BT-only L6K_E1 1800 mV + pmh0104@9 gpio5 PPID 0x98C).
 *   - Firmware: strictly read-only UFS LUN 4 GPT `bluetooth_a` (fallback `bluetooth_b`)
 *     FAT12 reader mapping `qca/hmt*` -> `image/brh*` (zero blobs in git).
 *
 * Static __DATA budget: < 32 bytes (all runtime structs heap-allocated via IOMallocZeroData).
 */
#include <stdarg.h>
#include <stdint.h>
#include <string.h>

#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLocks.h>
#include <libkern/c++/OSData.h>
#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <sys/systm.h>

#include "qbt.h"
#include "qbt_geni.h"
#include "qbt_transport.h"
#include "wuji_gcc_arbiter.h"
#include "wuji_wcn_power.h"
#include "wuji_wifi_proto.h"
#include "wuji_wifi_stage2.h"
#include "wuji_ufs_fat16.h"
#include "wuji_bt_proto.h"
#include "wuji_bt.h"

extern "C" {
__attribute__((format(printf, 1, 2))) void wuji_boot_log(const char *fmt, ...);
extern volatile uint32_t baldur_screen_state;
IOReturn armcpu_spi_attach(uint32_t intid, bool edge, void (*handler)(void *), void *context,
                           uint32_t *readback, uint64_t *router) __attribute__((weak_import));
IOReturn armcpu_spi_mask(uint32_t intid, bool masked) __attribute__((weak_import));
int wuji_ufs_lun4_capacity(uint64_t *blocks_out, uint32_t *block_bytes_out);
int wuji_ufs_lun4_read(uint64_t lba, uint32_t count, void *dst);
}

namespace {

constexpr uint32_t kDmaBytes = 32768U; /* 4 KiB TX + 4 * 2 KiB RX + slack */

enum BtReqKind : uint32_t {
	kReqNone   = 0U,
	kReqStage1 = 1U,
	kReqStage2 = 2U,
	kReqStage3 = 3U,
	kReqOff    = 4U,
	kReqScan   = 5U,
};

struct RegWin {
	IOMemoryMap      *map;
	volatile uint8_t *va;
};

struct WujiBtState {
	RegWin gcc, wrapper, uart, tlmm, smmu;
	IOService *radio;
	IOBufferMemoryDescriptor *dma;
	uint64_t dmaPhys;

	/* Apps-SMMU SID 0x04C3 bypass & UFS census */
	struct wuji_pcie_smmu_plan smmuPlan;
	uint32_t smmuPages;
	uint32_t ufsCbOff;
	uint32_t ufsCensus[4];
	bool     ufsCensusValid;
	uint32_t savedSmr;
	uint32_t savedS2cr;
	bool     smmuActive;

	/* GCC QUP3 SE5 state */
	uint32_t saved52018;
	uint32_t wrapperVer;
	uint32_t seFwRev;
	uint8_t  dfsEn;
	uint8_t  dfsSlot;
	uint32_t dfsHz[WUJI_GCC_DFS_SLOTS];
	uint32_t activeSeHz;
	uint32_t baud;

	/* TLMM saved GPIO 24..27 configs */
	uint32_t savedPinCfg[4];
	bool     savedPinsValid;
	uint32_t swCtrlIo;

	/* QcaBluetooth core + GENI DMA */
	struct qbt_geni geni;
	struct qbt     *core;
	bool            transportInited;

	/* Read-only UFS LUN 4 bluetooth_a FAT12 volume */
	struct wuji_fat16_vol fatVol;
	bool                  fatMounted;
	uint64_t              btPartLba;
	uint64_t              btPartBlocks;
	char                  btSlot[16];
	uint32_t              fwLoads;

	/* Executor & request synchronization (accessed via __atomic_* intrinsics) */
	uint32_t pending;
	uint32_t rxWake;
	uint32_t transportPowerReq; /* 0=none, 1=on, 2=off */
	uint32_t cmdReq;            /* BtReqKind */
	uint32_t cmdSeq;
	uint32_t cmdDoneSeq;
	int32_t  cmdResult;

	/* Runtime status */
	bool     workerStarted;
	bool     resourcesMapped;
	bool     macReady;
	bool     dtPublished;
	bool     powered;
	bool     stage1Only;
	bool     gated;
	bool     clocked;
	bool     serialIrq;
	bool     wakeIrq;
	bool     service;
	bool     loopbackMode;
	bool     rawProbeMode;
	bool     scanMode;
	bool     wifiCoexSettled;

	uint8_t  mac[6];
	unsigned bootMode;
	uint64_t rxSequence;
	uint64_t ibsWakes;
	uint64_t ibsSpurious;
	int32_t  lastErr;
	char     lastStage[32];

	/* Stage 1 loopback & raw EDL capture */
	uint8_t  loopRx[16];
	uint32_t loopRxLen;
	bool     loopOk;
	uint8_t  rawRx[128];
	uint32_t rawRxLen;
	struct wuji_bt_edl_version edlVer;
	uint16_t edlBoardId;
	bool     edlBoardIdValid;

	/* Kernel-only `bt scan` results */
	struct wuji_bt_scan_ring scanRing;

	/* Bounded auto-retry / fault latch & log suppression (0 B static __DATA) */
	uint32_t consecBootFails;
	uint64_t faultLatchUntilNs;
	uint32_t quietLog; /* non-zero on automatic retries (attempt > 1): IOLog only */

	/* In-kernel HCI TX filter (0x2001 BLE 5.x mask + 2.4 GHz coex clamp) & first-16 TX/RX trace */
	struct wuji_bt_tx_filter txFilter;
	uint32_t hciLogSession;
	uint32_t hciTxLogCount;
	uint32_t hciRxLogCount;
	uint32_t hciRxEvents;
	uint16_t lastTxOp;
	uint16_t lastRxOp;
	uint8_t  lastRxEvt;
	uint8_t  lastRxStatus;
	uint8_t  tbDiag;
	uint16_t watchOp;
	uint64_t fastPollUntil;
	uint64_t scanReplyBy;
	uint32_t scanTxCount;
	uint32_t scanReports;
	uint16_t scanWatchOp;
	uint16_t scanInterval;
	uint16_t scanWindow;
	bool     scanAnswered;

	/* IBS sleep policy and post-READY wire trace. */
	bool     ibsKeepAwake;
	bool     coldHold;
	bool     btCoexClamp;
	uint64_t coldHoldUntil;
	wuji_bt_links links;
	wuji_bt_tx_filter wire;
	uint64_t resumeUntil;
	bool     ready;
	uint64_t ibsSleepSuppressed;
	uint64_t rxWakeInd;
	uint64_t rxWakeAck;
	uint64_t rxSleepInd;
	/* Zero-loss TX backpressure spill buffer between txFilter and qbt_transmit() */
	uint8_t  txSpill[2048];
	uint32_t txSpillHead;
	uint32_t txSpillLen;
	uint64_t txSpillEvents;
	/* Lightweight H4 RX framer mirroring qbt_receive() for exact controller IBS byte accounting */
	uint8_t  rxH4Type;
	uint8_t  rxH4Hdr[4];
	uint8_t  rxH4HdrLen;
	uint8_t  rxH4HdrNeed;
	uint32_t rxH4Body;
};

/* Tiny static __DATA footprint (~24 bytes total; WujiBtState is heap-allocated lazily). */
static WujiBtState *gBt          = nullptr;
static IOLock      *gBtCmdLock   = nullptr;
static uint32_t     gBtBootSched = 0U;

void wlog(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void wlog(const char *fmt, ...) {
	char buf[320];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	WujiBtState *st = __atomic_load_n(&gBt, __ATOMIC_ACQUIRE);
	if (st && __atomic_load_n(&st->quietLog, __ATOMIC_ACQUIRE) != 0U) {
		IOLog("%s", buf);
	} else {
		wuji_boot_log("%s", buf);
	}
}

inline void barrier() {
#if defined(__aarch64__)
	__asm__ volatile("dsb sy" ::: "memory");
#else
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
#endif
}

inline uint32_t rd32(volatile uint8_t *base, uint32_t off) {
	uint32_t v = *reinterpret_cast<volatile uint32_t *>(base + off);
#if defined(__aarch64__)
	__asm__ volatile("dsb ld" ::: "memory");
#else
	__atomic_thread_fence(__ATOMIC_ACQUIRE);
#endif
	return v;
}

inline void wr32(volatile uint8_t *base, uint32_t off, uint32_t val) {
#if defined(__aarch64__)
	__asm__ volatile("dsb st" ::: "memory");
#else
	__atomic_thread_fence(__ATOMIC_RELEASE);
#endif
	*reinterpret_cast<volatile uint32_t *>(base + off) = val;
	barrier();
}

uint64_t nowNs(void *) {
	uint64_t ns = 0ULL;
	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns;
}

IOLock *getCmdLock() {
	IOLock *l = __atomic_load_n(&gBtCmdLock, __ATOMIC_ACQUIRE);
	if (l) return l;
	IOLock *cand = IOLockAlloc();
	if (!cand) return nullptr;
	if (!__atomic_compare_exchange_n(&gBtCmdLock, &l, cand, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
		IOLockFree(cand);
		return l;
	}
	return cand;
}

WujiBtState *getOrAllocState() {
	WujiBtState *st = __atomic_load_n(&gBt, __ATOMIC_ACQUIRE);
	if (st) return st;
	WujiBtState *cand = static_cast<WujiBtState *>(IOMallocZeroData(sizeof(WujiBtState)));
	if (!cand) return nullptr;
	unsigned diag = 0U;
	if (PE_parse_boot_argn("tb-bt", &diag, sizeof(diag)) && diag <= 4U)
		cand->tbDiag = static_cast<uint8_t>(diag);
	/* Default to fix23-spi0 safe IBS mode (no 0xFE wire suppression); opt-in via wuji-bt-keep-awake=1. */
	cand->ibsKeepAwake = false;
	unsigned keepAwake = 0U;
	if (PE_parse_boot_argn("wuji-bt-keep-awake", &keepAwake, sizeof(keepAwake)) && keepAwake != 0U) {
		cand->ibsKeepAwake = true;
	}
	unsigned allowSleep = 0U;
	if (PE_parse_boot_argn("wuji-bt-sleep", &allowSleep, sizeof(allowSleep)) && allowSleep != 0U) {
		cand->ibsKeepAwake = false;
	}
	cand->coldHold = !allowSleep;
	unsigned coexClamp = 0U;
	if (PE_parse_boot_argn("tb-bt-coex", &coexClamp, sizeof(coexClamp)) && coexClamp != 0U) {
		cand->btCoexClamp = true;
	}
	if (!__atomic_compare_exchange_n(&gBt, &st, cand, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
		IOFreeData(cand, sizeof(WujiBtState));
		return st;
	}
	return cand;
}

void setStage(WujiBtState *st, const char *name, int32_t err) {
	if (!st) return;
	strlcpy(st->lastStage, name ? name : "idle", sizeof(st->lastStage));
	st->lastErr = err;
}

bool mapWin(RegWin &w, uint64_t phys, uint64_t size) {
	if (w.va) return true;
	IODeviceMemory *m = IODeviceMemory::withRange(phys, size);
	if (!m) return false;
	w.map = m->map(kIOMapAnywhere | kIOMapInhibitCache);
	m->release();
	if (!w.map) return false;
	w.va = reinterpret_cast<volatile uint8_t *>(w.map->getVirtualAddress());
	return w.va != nullptr;
}

/* ---- Single-Executor Wake / Wait ---- */

void wakeWorker(void *ctx) {
	WujiBtState *st = static_cast<WujiBtState *>(ctx);
	if (!st) return;
	__atomic_store_n(&st->pending, 1U, __ATOMIC_RELEASE);
	thread_wakeup(reinterpret_cast<event_t>(&st->pending));
}

void waitUntil(void *ctx, uint64_t deadline) {
	WujiBtState *st = static_cast<WujiBtState *>(ctx);
	if (!st) return;
	if (__atomic_exchange_n(&st->pending, 0U, __ATOMIC_ACQ_REL)) return;
	if (deadline == UINT64_MAX) {
		assert_wait(reinterpret_cast<event_t>(&st->pending), THREAD_UNINT);
	} else {
		uint64_t absDeadline = 0ULL;
		nanoseconds_to_absolutetime(deadline, &absDeadline);
		assert_wait_deadline(reinterpret_cast<event_t>(&st->pending), THREAD_UNINT, absDeadline);
	}
	if (__atomic_exchange_n(&st->pending, 0U, __ATOMIC_ACQ_REL)) {
		clear_wait(current_thread(), THREAD_AWAKENED);
	} else {
		thread_block(THREAD_CONTINUE_NULL);
	}
}

/* ---- Deterministic MAC & Early ADT / IOService Publication ---- */

bool ensureMacDerived(WujiBtState *st) {
	if (st->macReady) return true;
	uint8_t seed[32];
	size_t seedLen = 0U;
	memset(seed, 0, sizeof(seed));

	if (IORegistryEntry *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane)) {
		if (OSData *chipId = OSDynamicCast(OSData, chosen->getProperty("unique-chip-id"))) {
			unsigned n = chipId->getLength();
			if (n > sizeof(seed)) n = sizeof(seed);
			if (n > 0U && chipId->getBytesNoCopy()) {
				memcpy(seed, chipId->getBytesNoCopy(), n);
				seedLen = n;
			}
		}
		chosen->release();
	}
	if (!wuji_bt_derive_mac(seed, seedLen, st->mac)) {
		/* Fallback deterministic seed if unique-chip-id absent in test environment */
		static const uint8_t kFallback[8] = { 'W', 'U', 'J', 'I', 'T', 'B', '3', '2' };
		if (!wuji_bt_derive_mac(kFallback, sizeof(kFallback), st->mac)) return false;
	}
	st->macReady = true;
	return true;
}

bool publishDtAndService(WujiBtState *st) {
	if (!ensureMacDerived(st)) return false;
	if (st->dtPublished) return true;

	bool ok = false;
	IORegistryEntry *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane);
	IORegistryEntry *node   = IORegistryEntry::fromPath("/arm-io/bluetooth", gIODTPlane);

	uint32_t encVal = 1U;
	uint32_t spdVal = WUJI_BT_OPER_BAUD;
	OSData *encData = node ? OSDynamicCast(OSData, node->getProperty("transport-encoding")) : nullptr;
	OSData *spdData = node ? OSDynamicCast(OSData, node->getProperty("transport-speed")) : nullptr;
	OSData *ownedEnc = nullptr;
	OSData *ownedSpd = nullptr;

	if (!encData || encData->getLength() != 4U) {
		ownedEnc = OSData::withBytes(&encVal, sizeof(encVal));
		encData  = ownedEnc;
		if (node && encData) node->setProperty("transport-encoding", encData);
	}
	if (!spdData || spdData->getLength() != 4U) {
		ownedSpd = OSData::withBytes(&spdVal, sizeof(spdVal));
		spdData  = ownedSpd;
		if (node && spdData) node->setProperty("transport-speed", spdData);
	}

	if (chosen) {
		ok = chosen->setProperty("mac-address-bluetooth0", st->mac, 6U);
	}
	if (node) {
		ok = node->setProperty("local-mac-address", st->mac, 6U) && ok;
	}

	if (!st->radio && encData && spdData) {
		IOService *radio = new IOService;
		if (radio && radio->init()) {
			radio->setName("bluetooth");
			bool propsOk = radio->setProperty("device_type", "bluetooth") &&
			               radio->setProperty("transport-encoding", encData) &&
			               radio->setProperty("transport-speed", spdData) &&
			               radio->setProperty("local-mac-address", st->mac, 6U);
			IOService *provider = IOService::getPlatform();
			if (propsOk && provider && radio->attach(provider)) {
				st->radio = radio;
				radio->registerService();
				ok = true;
			} else {
				radio->release();
			}
		} else if (radio) {
			radio->release();
		}
	}

	if (ownedEnc) ownedEnc->release();
	if (ownedSpd) ownedSpd->release();
	if (node)     node->release();
	if (chosen)   chosen->release();

	if (ok) {
		st->dtPublished = true;
		wlog("wuji: bt: published /arm-io/bluetooth & IOService mac=%02x:%02x:%02x:%02x:%02x:%02x speed=%u\r\n",
		     st->mac[0], st->mac[1], st->mac[2], st->mac[3], st->mac[4], st->mac[5], spdVal);
	}
	return ok;
}

/* ---- Read-Only UFS LUN 4 bluetooth_a (FAT12) Loader ---- */

int lun4BlockRead(void *, uint64_t lba, uint32_t count, void *dst) {
	return wuji_ufs_lun4_read(lba, count, dst);
}

bool ensureBluetoothFatMounted(WujiBtState *st) {
	if (st->fatMounted) return true;
	uint64_t lun4Blocks = 0ULL;
	uint32_t blkBytes   = 0U;
	int rc = ENXIO;
	bool loggedWait = false;
	uint32_t waitedSec = 0U;
	for (unsigned attempt = 0U; attempt <= 120U; ++attempt) {
		rc = wuji_ufs_lun4_capacity(&lun4Blocks, &blkBytes);
		if (rc == 0 && blkBytes == WUJI_UFS_BLOCK_BYTES && lun4Blocks >= 64ULL) {
			if (loggedWait) {
				wlog("wuji: bt: UFS LUN4 ready after %us (blks=%llu)\r\n",
				     waitedSec, (unsigned long long)lun4Blocks);
			}
			break;
		}
		if (attempt == 120U) {
			wlog("wuji: bt: UFS LUN4 capacity failed after %us rc=%d blks=%llu bs=%u\r\n",
			     waitedSec, rc, (unsigned long long)lun4Blocks, blkBytes);
			return false;
		}
		if (!loggedWait) {
			loggedWait = true;
			wlog("wuji: bt: waiting for UFS LUN4 (rc=%d, up to 120s)...\r\n", rc);
		}
		IOSleep(1000);
		waitedSec++;
	}

	struct wuji_gpt_part part;
	const char *slotName = "bluetooth_a";
	rc = wuji_gpt_find_part(lun4BlockRead, nullptr, blkBytes, lun4Blocks, slotName, &part);
	if (rc != WUJI_FAT16_OK) {
		slotName = "bluetooth_b";
		rc = wuji_gpt_find_part(lun4BlockRead, nullptr, blkBytes, lun4Blocks, slotName, &part);
	}
	if (rc != WUJI_FAT16_OK) {
		wlog("wuji: bt: LUN4 GPT bluetooth_a/b lookup failed rc=%d\r\n", rc);
		return false;
	}

	rc = wuji_fat16_mount(&st->fatVol, lun4BlockRead, nullptr, blkBytes, part.first_lba, part.num_blocks);
	if (rc != WUJI_FAT16_OK) {
		wlog("wuji: bt: FAT12 mount %s (lba=%llu len=%llu) failed rc=%d\r\n",
		     slotName, (unsigned long long)part.first_lba, (unsigned long long)part.num_blocks, rc);
		return false;
	}

	st->fatMounted   = true;
	st->btPartLba    = part.first_lba;
	st->btPartBlocks = part.num_blocks;
	strlcpy(st->btSlot, slotName, sizeof(st->btSlot));
	wlog("wuji: bt: mounted LUN4 %s (%s clusters=%u lba=%llu..%llu)\r\n",
	     st->btSlot, st->fatVol.is_fat12 ? "FAT12" : "FAT16",
	     st->fatVol.clusters, (unsigned long long)part.first_lba, (unsigned long long)part.last_lba);
	return true;
}

int fwGetCb(void *ctx, const char *req, const uint8_t **dataOut, size_t *sizeOut) {
	WujiBtState *st = static_cast<WujiBtState *>(ctx);
	if (!st || !req || !dataOut || !sizeOut) return -EINVAL;
	*dataOut = nullptr;
	*sizeOut = 0U;

	char mapped[WUJI_FAT16_MAX_PATH_BYTES];
	if (!wuji_fat_map_qca_bt_fw(req, mapped, sizeof(mapped))) {
		wlog("wuji: bt: fw denied/unmapped req=%s\r\n", req);
		return -ENOENT;
	}
	if (!ensureBluetoothFatMounted(st)) {
		return -EIO;
	}

	size_t fsize = 0U;
	int rc = wuji_fat_bt_read_file(&st->fatVol, mapped, nullptr, 0U, &fsize);
	if (rc == WUJI_FAT16_ERR_NOT_FOUND) {
		wlog("wuji: bt: fw miss req=%s -> %s\r\n", req, mapped);
		return -ENOENT;
	}
	if (rc != WUJI_FAT16_OK || fsize == 0U) {
		wlog("wuji: bt: fw stat err=%d req=%s -> %s\r\n", rc, req, mapped);
		return -EIO;
	}

	uint8_t *buf = static_cast<uint8_t *>(IOMallocData(fsize));
	if (!buf) return -ENOMEM;

	rc = wuji_fat_bt_read_file(&st->fatVol, mapped, buf, fsize, &fsize);
	if (rc != WUJI_FAT16_OK) {
		IOFreeData(buf, fsize);
		wlog("wuji: bt: fw read err=%d path=%s\r\n", rc, mapped);
		return -EIO;
	}

	st->fwLoads++;
	*dataOut = buf;
	*sizeOut = fsize;
	wlog("wuji: bt: fw loaded %s -> %s (%zu B)\r\n", req, mapped, fsize);
	return 0;
}

void fwPutCb(void *, const uint8_t *data, size_t size) {
	if (data && size > 0U) {
		IOFreeData(const_cast<uint8_t *>(data), size);
	}
}

/* ---- Apps-SMMU SID 0x04C3 Bypass & UFS Census ---- */

bool ufsCensus(WujiBtState *st, const char *tag, bool compare) {
	if (!st->smmu.va) return false;
	uint32_t smr0  = rd32(st->smmu.va, 0x800U);
	uint32_t s2cr0 = rd32(st->smmu.va, 0xC00U);
	uint32_t cbSct = st->ufsCbOff ? rd32(st->smmu.va, st->ufsCbOff + 0x00U) : 0U;
	uint32_t cbTtb = st->ufsCbOff ? rd32(st->smmu.va, st->ufsCbOff + 0x20U) : 0U;
	uint32_t cur[4] = { smr0, s2cr0, cbSct, cbTtb };

	if (!compare) {
		if (smr0 == 0xFFFFFFFFU || s2cr0 == 0xFFFFFFFFU) return false;
		memcpy(st->ufsCensus, cur, sizeof(cur));
		st->ufsCensusValid = true;
		return true;
	}
	bool ok = st->ufsCensusValid && (memcmp(cur, st->ufsCensus, sizeof(cur)) == 0);
	if (!ok) {
		wlog("wuji: bt: SMMU UFS census(%s) CHANGED! SMR0=%08x S2CR0=%08x\r\n", tag, smr0, s2cr0);
	}
	return ok;
}

bool smmuProgramBypass(WujiBtState *st) {
	if (st->smmuActive) return true;
	if (!st->smmu.va) return false;
	if (wuji_apps_smmu_lock() != 0) return false;

	uint32_t idr0 = rd32(st->smmu.va, 0x20U);
	uint32_t idr1 = rd32(st->smmu.va, 0x24U);
	uint32_t numSmrg = idr0 & 0xFFU;
	uint32_t ncb     = idr1 & 0xFFU;
	st->smmuPages    = 1U << (((idr1 >> 28) & 7U) + 1U);
	if (numSmrg > 128U) numSmrg = 128U;
	if (ncb > 128U) ncb = 128U;

	uint32_t s2cr0 = rd32(st->smmu.va, 0xC00U);
	if (((s2cr0 >> 16) & 3U) == 0U && (s2cr0 & 0xFFU) < ncb) {
		st->ufsCbOff = (st->smmuPages + (s2cr0 & 0xFFU)) * 4096U;
	}
	if (!ufsCensus(st, "before", false)) {
		wuji_apps_smmu_unlock();
		return false;
	}

	uint32_t smrTbl[128] = {}, s2crTbl[128] = {}, sctlrTbl[128] = {};
	for (uint32_t i = 0U; i < numSmrg; ++i) {
		smrTbl[i]  = rd32(st->smmu.va, 0x800U + 4U * i);
		s2crTbl[i] = rd32(st->smmu.va, 0xC00U + 4U * i);
	}
	for (uint32_t b = 0U; b < ncb; ++b) {
		sctlrTbl[b] = rd32(st->smmu.va, (st->smmuPages + b) * 4096U);
	}

	st->smmuPlan = wuji_pcie_smmu_plan_masked(
	    numSmrg, ncb, smrTbl, s2crTbl, sctlrTbl,
	    WUJI_BT_QUP3_SMMU_SID, WUJI_BT_QUP3_SMMU_MASK);
	if (!st->smmuPlan.ok) {
		wlog("wuji: bt: SMMU plan failed err=%u\r\n", st->smmuPlan.err);
		wuji_apps_smmu_unlock();
		return false;
	}

	st->savedSmr  = smrTbl[st->smmuPlan.slot];
	st->savedS2cr = s2crTbl[st->smmuPlan.slot];

	if (!st->smmuPlan.reuse) {
		const uint32_t b = st->smmuPlan.bank;
		const uint32_t cbOff = (st->smmuPages + b) * 4096U;
		wr32(st->smmu.va, cbOff, 0U);                 /* SCTLR = 0 (S1 bypass) */
		wr32(st->smmu.va, 0x1800U + 4U * b, 1U);      /* CBA2R = 64-bit */
		wr32(st->smmu.va, 0x1000U + 4U * b, 0x10000U);/* CBAR  = S1 + S2 bypass */
		wr32(st->smmu.va, 0xC00U + 4U * st->smmuPlan.slot, st->smmuPlan.s2cr_val);
		wr32(st->smmu.va, 0x800U + 4U * st->smmuPlan.slot, st->smmuPlan.smr_val);
	}

	bool ok = ufsCensus(st, "after-map", true);
	wuji_apps_smmu_unlock();
	if (ok) {
		st->smmuActive = true;
		wlog("wuji: bt: smmu-ok sid=0x%04x smr=%u cb=%u reuse=%u\r\n",
		     WUJI_BT_QUP3_SMMU_SID, st->smmuPlan.slot, st->smmuPlan.bank,
		     st->smmuPlan.reuse ? 1U : 0U);
	}
	return ok;
}

void smmuRestore(WujiBtState *st) {
	if (!st->smmuActive || !st->smmu.va) return;
	if (!st->smmuPlan.reuse && st->smmuPlan.ok) {
		if (wuji_apps_smmu_lock() == 0) {
			wr32(st->smmu.va, 0x800U + 4U * st->smmuPlan.slot, st->savedSmr);
			wr32(st->smmu.va, 0xC00U + 4U * st->smmuPlan.slot, st->savedS2cr);
			(void)ufsCensus(st, "after-quiesce", true);
			wuji_apps_smmu_unlock();
		}
	}
	st->smmuActive = false;
}

/* ---- TLMM Pin Control (GPIO 24..27 + SW_CTRL GPIO 18) ---- */

uint32_t tlmmPinOff(uint32_t pin) {
	return pin * 0x1000U;
}

void setUartPins(WujiBtState *st, bool active) {
	if (!st->tlmm.va) return;
	if (!st->savedPinsValid) {
		for (uint32_t i = 0U; i < 4U; ++i) {
			st->savedPinCfg[i] = rd32(st->tlmm.va, tlmmPinOff(WUJI_BT_GPIO_CTS + i));
		}
		st->savedPinsValid = true;
	}
	for (uint32_t i = 0U; i < 4U; ++i) {
		uint32_t pin = WUJI_BT_GPIO_CTS + i;
		uint32_t oldCfg = rd32(st->tlmm.va, tlmmPinOff(pin));
		wr32(st->tlmm.va, tlmmPinOff(pin), wuji_bt_tlmm_uart_cfg(pin, oldCfg, active));
	}
}

void disarmRxWake(WujiBtState *st) {
	if (!st->tlmm.va) return;
	uint32_t off = tlmmPinOff(WUJI_BT_GPIO_RX);
	uint32_t intrCfg = rd32(st->tlmm.va, off + WUJI_TLMM_PIN_INTR_CFG_OFF);
	wr32(st->tlmm.va, off + WUJI_TLMM_PIN_INTR_CFG_OFF, intrCfg & ~1U);
	wr32(st->tlmm.va, off + WUJI_TLMM_PIN_INTR_STATUS_OFF, 0U);
	uint32_t oldCfg = rd32(st->tlmm.va, off + WUJI_TLMM_PIN_CFG_OFF);
	wr32(st->tlmm.va, off + WUJI_TLMM_PIN_CFG_OFF, wuji_bt_tlmm_uart_cfg(WUJI_BT_GPIO_RX, oldCfg, true));
}

/* NOTE: TLMM Summary IRQ (GIC SPI 208 / INTID 240) is intentionally NEVER attached on Wuji
 * SM8850 because unserviced polled/UEFI TLMM pins share that level-high summary line and
 * cause an instant infinite IRQ storm on CPU 0. Dedicated GENI SPI 587 (INTID 619) is used. */

/* ---- SM8850 GCC QUP3 SE5 Clocks (CAS 0x52018 + GPLL0 0x52020 + DFS/RCG2) ---- */

bool qup3ClocksEnable(WujiBtState *st, bool initialVote) {
	if (!st->gcc.va) return false;

	/* Vote GPLL0 (GCC+0x52020 bit 0) and wait for lock (GCC+0x00000 bit 31) */
	uint32_t gpllVote = rd32(st->gcc.va, WUJI_GCC_VOTE_REG_52020);
	if ((gpllVote & 1U) == 0U) {
		wr32(st->gcc.va, WUJI_GCC_VOTE_REG_52020, gpllVote | 1U);
	}
	bool gpllLocked = false;
	for (unsigned i = 0U; i < 1000U; ++i) {
		if ((rd32(st->gcc.va, WUJI_BT_GCC_GPLL0_MODE) & (1U << 31)) != 0U) {
			gpllLocked = true;
			break;
		}
		IODelay(1);
	}
	if (!gpllLocked) {
		wlog("wuji: bt: GPLL0 lock timeout (mode=0x%08x)\r\n", rd32(st->gcc.va, WUJI_BT_GCC_GPLL0_MODE));
		return false;
	}

	uint32_t before = 0U;
	uint32_t setMask = initialVote ? WUJI_GCC_52018_BT_ALL : WUJI_GCC_52018_QUP3_SE5_BIT;
	int rc = wuji_gcc_52018_mmio_rmw(
	    reinterpret_cast<volatile uint32_t *>(st->gcc.va + WUJI_GCC_VOTE_REG_52018),
	    WUJI_GCC_OWNER_BT, setMask, 0U, &before, nullptr);
	if (rc != 0) {
		wlog("wuji: bt: GCC+0x52018 CAS vote failed rc=%d\r\n", rc);
		return false;
	}
	if (initialVote) {
		st->saved52018 = before;
	}

	static const uint32_t kCbcrs[5] = {
		WUJI_BT_GCC_QUP3_M_AHB_CBCR,
		WUJI_BT_GCC_QUP3_S_AHB_CBCR,
		WUJI_BT_GCC_QUP3_CORE_CBCR,
		WUJI_BT_GCC_QUP3_CORE2X_CBCR,
		WUJI_BT_GCC_QUP3_S5_CBCR,
	};
	for (unsigned t = 0U; t < 2000U; ++t) {
		uint32_t halted = 0U;
		for (unsigned k = 0U; k < 5U; ++k) {
			halted |= (rd32(st->gcc.va, kCbcrs[k]) & (1U << 31));
		}
		if (halted == 0U) {
			st->clocked = true;
			return true;
		}
		IODelay(1);
	}
	wlog("wuji: bt: QUP3 CBCR timeout m=%x s=%x c=%x c2x=%x s5=%x\r\n",
	     rd32(st->gcc.va, kCbcrs[0]), rd32(st->gcc.va, kCbcrs[1]),
	     rd32(st->gcc.va, kCbcrs[2]), rd32(st->gcc.va, kCbcrs[3]),
	     rd32(st->gcc.va, kCbcrs[4]));
	return false;
}

bool qup3ClocksDisable(WujiBtState *st, bool gateOnly) {
	if (!st->gcc.va) return false;
	uint32_t live = rd32(st->gcc.va, WUJI_GCC_VOTE_REG_52018);
	uint32_t drop = wuji_gcc_52018_qup3_se5_release_mask(st->saved52018, live, gateOnly);
	if (drop != 0U) {
		int rc = wuji_gcc_52018_mmio_rmw(
		    reinterpret_cast<volatile uint32_t *>(st->gcc.va + WUJI_GCC_VOTE_REG_52018),
		    WUJI_GCC_OWNER_BT, 0U, drop, nullptr, nullptr);
		if (rc != 0) return false;
	}
	st->clocked = false;
	return true;
}

void probeDfsTable(WujiBtState *st) {
	uint32_t dfsr = rd32(st->gcc.va, WUJI_BT_GCC_QUP3_S5_CMD_DFSR);
	st->dfsEn = (dfsr & 1U) ? 1U : 0U;
	for (unsigned k = 0U; k < WUJI_GCC_DFS_SLOTS; ++k) {
		st->dfsHz[k] = 0U;
		if (st->dfsEn) {
			uint32_t pcfg = rd32(st->gcc.va, WUJI_BT_GCC_QUP3_S5_PERF_CFG + 4U * k);
			uint32_t pm   = rd32(st->gcc.va, WUJI_BT_GCC_QUP3_S5_PERF_M   + 4U * k);
			uint32_t pn   = rd32(st->gcc.va, WUJI_BT_GCC_QUP3_S5_PERF_N   + 4U * k);
			st->dfsHz[k]  = wuji_gcc_rcg2_dfs_calc_hz(pcfg, pm, pn);
		}
	}
	wlog("wuji: bt: QUP3_SE5 dfs=%u slots=%u,%u,%u,%u,%u,%u,%u,%u kHz\r\n",
	     st->dfsEn,
	     st->dfsHz[0] / 1000U, st->dfsHz[1] / 1000U, st->dfsHz[2] / 1000U, st->dfsHz[3] / 1000U,
	     st->dfsHz[4] / 1000U, st->dfsHz[5] / 1000U, st->dfsHz[6] / 1000U, st->dfsHz[7] / 1000U);
}

int programUartBaud(WujiBtState *st, uint32_t baud) {
	struct wuji_bt_clk_plan plan;
	if (st->dfsEn) {
		if (!wuji_bt_select_dfs_slot(st->dfsHz, baud, WUJI_BT_OVERSAMPLING, &plan)) {
			wlog("wuji: bt: no DFS slot matches %u baud within 1%%\r\n", baud);
			return -ERANGE;
		}
		int rc = qbt_geni_set_rate(&st->geni, baud, plan.se_hz, WUJI_BT_OVERSAMPLING);
		if (rc != 0) return rc;
		/* CRITICAL: qbt_geni_set_rate() writes SE_GENI_CLK_SEL=0; apply DFS slot AFTER it! */
		wr32(st->uart.va, WUJI_BT_GENI_CLK_SEL_OFF, plan.dfs_slot);
		st->dfsSlot    = plan.dfs_slot;
		st->activeSeHz = plan.se_hz;
		st->baud       = baud;
		return 0;
	}

	if (!wuji_bt_plan_direct_rcg2(baud, WUJI_BT_OVERSAMPLING, &plan)) {
		return -EINVAL;
	}
	wr32(st->gcc.va, WUJI_BT_GCC_QUP3_S5_M,        plan.m_reg);
	wr32(st->gcc.va, WUJI_BT_GCC_QUP3_S5_N,        plan.n_reg);
	wr32(st->gcc.va, WUJI_BT_GCC_QUP3_S5_D,        plan.d_reg);
	uint32_t oldCfg = rd32(st->gcc.va, WUJI_BT_GCC_QUP3_S5_CFG_RCGR);
	wr32(st->gcc.va, WUJI_BT_GCC_QUP3_S5_CFG_RCGR, (oldCfg & 0xFFFF0000U) | (plan.cfg_rcgr & 0xFFFFU));
	uint32_t cmd = rd32(st->gcc.va, WUJI_BT_GCC_QUP3_S5_CMD_RCGR);
	wr32(st->gcc.va, WUJI_BT_GCC_QUP3_S5_CMD_RCGR, cmd | 1U);
	bool updated = false;
	for (unsigned i = 0U; i < 1000U; ++i) {
		if ((rd32(st->gcc.va, WUJI_BT_GCC_QUP3_S5_CMD_RCGR) & 1U) == 0U) {
			updated = true;
			break;
		}
		IODelay(1);
	}
	if (!updated) {
		wlog("wuji: bt: RCG2 update timeout for %u baud\r\n", baud);
		return -ETIMEDOUT;
	}
	int rc = qbt_geni_set_rate(&st->geni, baud, plan.se_hz, WUJI_BT_OVERSAMPLING);
	if (rc != 0) return rc;
	st->dfsSlot    = 0U;
	st->activeSeHz = plan.se_hz;
	st->baud       = baud;
	return 0;
}

/* ---- QcaBluetooth GENI & Platform Callbacks ---- */

uint32_t geniRd(void *ctx, uint32_t reg) {
	WujiBtState *st = static_cast<WujiBtState *>(ctx);
	return rd32(st->uart.va, reg);
}

void geniWr(void *ctx, uint32_t reg, uint32_t val) {
	WujiBtState *st = static_cast<WujiBtState *>(ctx);
	wr32(st->uart.va, reg, val);
}

void geniBarrier(void *) {
	barrier();
}

void geniDmaSync(void *, const struct qbt_dma_buffer *buf, size_t bytes, bool forDevice, bool tx) {
#if defined(__aarch64__)
	if (bytes > 0U && (forDevice || !tx)) {
		uint64_t ctr = 0ULL;
		__asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
		size_t line = 4U << ((ctr >> 16) & 15U);
		if (line < 16U) line = 64U;
		uintptr_t at  = reinterpret_cast<uintptr_t>(buf->bytes) & ~(line - 1U);
		uintptr_t end = reinterpret_cast<uintptr_t>(buf->bytes) + bytes;
		for (; at < end; at += line) {
			if (tx) {
				__asm__ volatile("dc cvac, %0" :: "r"(at) : "memory");
			} else if (forDevice) {
				__asm__ volatile("dc civac, %0" :: "r"(at) : "memory");
			} else {
				__asm__ volatile("dc ivac, %0" :: "r"(at) : "memory");
			}
		}
	}
#else
	(void)buf; (void)bytes; (void)forDevice; (void)tx;
#endif
	barrier();
}

void geniIrqMask(void *ctx, bool masked) {
	WujiBtState *st = static_cast<WujiBtState *>(ctx);
	if (!st || !armcpu_spi_mask) return;
	/* Always allow masking (even if serialIrq fires inside armcpu_spi_attach before return). */
	if (masked || st->serialIrq) {
		(void)armcpu_spi_mask(WUJI_BT_HSUART0_INTID, masked);
	}
}

void serialIrq(void *ctx) {
	WujiBtState *st = static_cast<WujiBtState *>(ctx);
	if (st) qbt_geni_irq(&st->geni);
}

void resetRxH4Tracker(WujiBtState *st) {
	if (!st) return;
	st->rxH4Type    = 0U;
	st->rxH4HdrLen  = 0U;
	st->rxH4HdrNeed = 0U;
	st->rxH4Body    = 0U;
	memset(st->rxH4Hdr, 0, sizeof(st->rxH4Hdr));
}

void trackRxIbsBytes(WujiBtState *st, const uint8_t *bytes, size_t len) {
	size_t i = 0U;
	while (i < len) {
		if (st->rxH4HdrNeed == 0U && st->rxH4Body == 0U) {
			const uint8_t b = bytes[i++];
			if (b == WUJI_BT_IBS_WAKE_IND) {
				st->rxWakeInd++;
			} else if (b == WUJI_BT_IBS_WAKE_ACK) {
				st->rxWakeAck++;
			} else if (b == WUJI_BT_IBS_SLEEP_IND) {
				st->rxSleepInd++;
			} else if (b >= 2U && b <= 5U) {
				st->rxH4Type    = b;
				st->rxH4HdrLen  = 0U;
				st->rxH4HdrNeed = (b == 4U) ? 2U : (b == 3U) ? 3U : 4U;
			} else if (b == 0x31U || b == 0x32U) {
				st->rxH4Type    = b;
				st->rxH4HdrLen  = 0U;
				st->rxH4HdrNeed = 2U;
			} else if (b == 0x00U || b == 0xFFU) {
				/* Mirrors patched qbt_core.c: absorb single idle/wake glitch byte */
				continue;
			} else {
				/* Mirrors qbt_receive(): skip remainder of buffer on malformed leading byte */
				break;
			}
			continue;
		}
		if (st->rxH4HdrNeed > 0U) {
			st->rxH4Hdr[st->rxH4HdrLen++] = bytes[i++];
			if (--st->rxH4HdrNeed == 0U) {
				const uint8_t t = st->rxH4Type;
				if ((t == 0x31U || t == 0x32U) && st->rxH4HdrLen == 2U && st->rxH4Hdr[0] == 0x00U) {
					st->rxH4HdrNeed = (st->rxH4Hdr[1] == 0xF1U) ? 2U : 1U;
					continue;
				}
				if (t == 0x31U || t == 0x32U) {
					st->rxH4Body = st->rxH4Hdr[st->rxH4HdrLen - 1U];
				} else if (t == 4U) {
					st->rxH4Body = st->rxH4Hdr[1];
				} else if (t == 3U) {
					st->rxH4Body = st->rxH4Hdr[2];
				} else {
					uint32_t raw = static_cast<uint32_t>(st->rxH4Hdr[2]) |
					               (static_cast<uint32_t>(st->rxH4Hdr[3]) << 8);
					st->rxH4Body = raw & ((t == 5U) ? 0x3FFFU : 0xFFFFU);
				}
			}
			continue;
		}
		size_t skip = len - i;
		if (skip > st->rxH4Body) skip = st->rxH4Body;
		i += skip;
		st->rxH4Body -= static_cast<uint32_t>(skip);
	}
}

size_t geniRxCb(void *ctx, const uint8_t *bytes, size_t n) {
	WujiBtState *st = static_cast<WujiBtState *>(ctx);
	if (!st || !bytes || n == 0U) return 0U;

	if (st->loopbackMode) {
		size_t avail = sizeof(st->loopRx) - st->loopRxLen;
		size_t take  = (n < avail) ? n : avail;
		if (take > 0U) {
			memcpy(st->loopRx + st->loopRxLen, bytes, take);
			st->loopRxLen += static_cast<uint32_t>(take);
		}
		return n;
	}
	if (st->rawProbeMode) {
		size_t avail = sizeof(st->rawRx) - st->rawRxLen;
		size_t take  = (n < avail) ? n : avail;
		if (take > 0U) {
			memcpy(st->rawRx + st->rawRxLen, bytes, take);
			st->rawRxLen += static_cast<uint32_t>(take);
		}
		return n;
	}
	st->rxSequence += n;
	size_t taken = st->core ? qbt_receive(st->core, bytes, n) : n;
	if (taken > 0U) {
		trackRxIbsBytes(st, bytes, taken);
	}
	return taken;
}

void flushTxSpill(WujiBtState *st) {
	if (!st || !st->core || st->txSpillLen == 0U) return;
	while (st->txSpillLen > 0U) {
		size_t cap = qbt_transmit_capacity(st->core);
		if (cap == 0U) break;
		size_t send = (st->txSpillLen < cap) ? st->txSpillLen : cap;
		if (qbt_transmit(st->core, st->txSpill + st->txSpillHead, send) != 0) {
			break;
		}
		st->txSpillHead += static_cast<uint32_t>(send);
		st->txSpillLen  -= static_cast<uint32_t>(send);
		if (st->txSpillLen == 0U) {
			st->txSpillHead = 0U;
		}
	}
}

int txFilterEmitCb(void *ctx, const uint8_t *bytes, size_t n) {
	WujiBtState *st = static_cast<WujiBtState *>(ctx);
	if (!st || !st->core || !bytes || n == 0U) return 0;
	if (st->txSpillLen == 0U && n <= qbt_transmit_capacity(st->core)) {
		if (qbt_transmit(st->core, bytes, n) == 0) {
			return 0;
		}
	}
	/* Preserve strict FIFO H4 ordering in txSpill so ACL/GATT/SMP bytes are never dropped. */
	if (st->txSpillHead > 0U &&
	    static_cast<size_t>(st->txSpillHead) + static_cast<size_t>(st->txSpillLen) + n > sizeof(st->txSpill)) {
		if (st->txSpillLen > 0U) {
			memmove(st->txSpill, st->txSpill + st->txSpillHead, st->txSpillLen);
		}
		st->txSpillHead = 0U;
	}
	if (static_cast<size_t>(st->txSpillHead) + static_cast<size_t>(st->txSpillLen) + n > sizeof(st->txSpill)) {
		return -ENOSPC;
	}
	memcpy(st->txSpill + st->txSpillHead + st->txSpillLen, bytes, n);
	st->txSpillLen += static_cast<uint32_t>(n);
	st->txSpillEvents++;
	flushTxSpill(st);
	return 0;
}

void txFilterCmdHookCb(void *ctx, uint16_t opcode, const uint8_t *h4, size_t h4Len,
                       bool leMaskWidened, uint64_t leMaskOrig, uint64_t leMaskNew,
                       bool coexClamped) {
	WujiBtState *st = static_cast<WujiBtState *>(ctx);
	if (!st || !h4 || h4Len < 4U) return;
	st->lastTxOp = opcode;
	/* Reset and Read Local Version are the first two commands during macOS startup. */
	if (opcode == 0x0C03U || opcode == 0x1001U)
		st->fastPollUntil = nowNs(nullptr) + 1000000000ULL;
	if (st->tbDiag) {
		return; /* Trace the filter result below, without command parameters. */
	}
	const uint8_t plen = h4[3];
	if (leMaskWidened && st->hciLogSession <= 3U) {
		IOLog("wuji: bt: hci-tx widen 0x2001 mask=0x%llx->0x%llx\r\n",
		      static_cast<unsigned long long>(leMaskOrig),
		      static_cast<unsigned long long>(leMaskNew));
	}
	if ((st->hciTxLogCount < 16U || leMaskWidened || coexClamped) && st->hciLogSession <= 3U) {
		const uint32_t idx = ++st->hciTxLogCount;
		if (idx <= 32U) {
			const uint8_t b0 = (h4Len > 4U) ? h4[4] : 0U;
			const uint8_t b1 = (h4Len > 5U) ? h4[5] : 0U;
			const uint8_t b2 = (h4Len > 6U) ? h4[6] : 0U;
			const uint8_t b3 = (h4Len > 7U) ? h4[7] : 0U;
			IOLog("wuji: bt: hci-tx #%u op=0x%04x plen=%u p=[%02x %02x %02x %02x]%s%s\r\n",
			      idx, opcode, plen, b0, b1, b2, b3,
			      leMaskWidened ? " [LE_MASK]" : "",
			      coexClamped ? " [COEX_CLAMP]" : "");
		}
	}
}

/* QcaBluetooth calls this after a complete TX frame reaches uart_write, and
 * before forwarding actual controller events to the tty. No H4 prefix here. */
void traceScanCb(void *ctx, bool tx, uint8_t type, const uint8_t *p, size_t n) {
	WujiBtState *st = static_cast<WujiBtState *>(ctx);
	if (!tx && type == 4U && st->ready) wuji_bt_note_event(&st->links, p, n);
	if (!st->service || !st->ready || st->scanMode) return;
	if (tx && type == 1U && n >= 3U) {
		const uint16_t op = p[0] | (static_cast<uint16_t>(p[1]) << 8);
		const bool params = op == WUJI_BT_HCI_OP_LE_SET_EXT_SCAN_PARAMS && n >= 11U;
		const bool enable = op == 0x2042U && n >= 9U;
		/* Default self-heal watches 0x2041 & 0x2042 during cold startup (2s timeout). */
		const bool watch = (params || enable) &&
		    (st->tbDiag == 4U || !st->scanAnswered || st->hciLogSession <= 2U);
		if (watch && !st->scanReplyBy) {
			st->scanWatchOp = op;
			st->scanReplyBy = nowNs(nullptr) + 2000000000ULL;
		}
		if (params) {
			st->scanInterval = p[7] | (p[8] << 8);
			st->scanWindow = p[9] | (p[10] << 8);
			if (++st->scanTxCount <= 6U && st->tbDiag >= 3U)
				printf("[tb-bt] scan tx=2041 session=%u phy=%x type=%u interval=%u window=%u clamps=%u held=%llu\n",
				       st->hciLogSession, p[5], p[6], st->scanInterval,
				       st->scanWindow, st->txFilter.coex_clamps,
				       static_cast<unsigned long long>(st->ibsSleepSuppressed));
		} else if (enable && st->scanTxCount <= 6U && st->tbDiag >= 3U) {
			printf("[tb-bt] scan tx=2042 enable=%u\n", p[3]);
		}
	} else if (!tx && type == 4U && n >= 6U && (p[0] == 0x0EU || p[0] == 0x0FU)) {
		const unsigned i = p[0] == 0x0EU ? 3U : 4U;
		const uint16_t op = p[i] | (static_cast<uint16_t>(p[i + 1]) << 8);
		/* An explicit rejection is also a reply. Pass it through unchanged. */
		if (op == st->scanWatchOp) st->scanReplyBy = 0ULL;
		if (op == WUJI_BT_HCI_OP_LE_SET_EXT_SCAN_PARAMS) {
			st->scanAnswered = true;
		}
		const uint8_t status = p[0] == 0x0EU ? p[5] : p[2];
		if (st->tbDiag >= 3U &&
		    (op == WUJI_BT_HCI_OP_LE_SET_EXT_SCAN_PARAMS || op == 0x2042U) &&
		    (st->scanTxCount <= 6U || status))
			printf("[tb-bt] scan rx=%04x status=%02x\n", op, status);
	}
}

size_t coreReceiveCb(void *ctx, const uint8_t *bytes, size_t n) {
	WujiBtState *st = static_cast<WujiBtState *>(ctx);
	if (st && st->scanMode) {
		(void)wuji_bt_scan_ring_feed_h4(&st->scanRing, bytes, n);
		return n;
	}
	size_t taken = qbt_transport_receive(bytes, static_cast<uint32_t>(n));
	if (st && taken > 0U && bytes && n >= 3U && bytes[0] == 0x04U &&
	    static_cast<size_t>(bytes[2]) + 3U == n) {
		const uint8_t evt  = bytes[1];
		const uint8_t plen = bytes[2];
		st->hciRxEvents++;
		st->lastRxEvt = evt;
		uint16_t op = 0U;
		uint8_t  rs = 0U;
		if (evt == 0x0EU && n >= 7U) {
			op = static_cast<uint16_t>(bytes[4] | (static_cast<uint16_t>(bytes[5]) << 8));
			rs = bytes[6];
			st->lastRxOp = op;
			st->lastRxStatus = rs;
		} else if (evt == 0x0FU && n >= 7U) {
			op = static_cast<uint16_t>(bytes[5] | (static_cast<uint16_t>(bytes[6]) << 8));
			rs = bytes[3];
			st->lastRxOp = op;
			st->lastRxStatus = rs;
		}
		if (op && op == st->watchOp) st->watchOp = 0U;
		if (st->tbDiag) {
			if (st->tbDiag >= 3U && evt == 0x3EU && n >= 5U && taken == n &&
			    (bytes[3] == 0x02U || bytes[3] == 0x0DU) && bytes[4]) {
				if (!st->scanReports)
					printf("[tb-bt] first LE report sub=%02x count=%u\n", bytes[3], bytes[4]);
				st->scanReports += bytes[4];
			}
			if ((evt == 0x0EU || evt == 0x0FU) && n >= 7U && st->hciRxLogCount < 8U) {
				++st->hciRxLogCount;
				printf("[tb-bt] hci-rx evt=%02x op=%04x status=%02x taken=%u/%u\n",
				       evt, op, rs, static_cast<unsigned>(taken), static_cast<unsigned>(n));
			}
		} else if (st->hciRxLogCount < 16U && st->hciLogSession <= 3U) {
			const uint32_t idx = ++st->hciRxLogCount;
			if (evt == 0x0EU || evt == 0x0FU) {
				IOLog("wuji: bt: hci-rx #%u evt=0x%02x plen=%u op=0x%04x st=0x%02x\r\n",
				      idx, evt, plen, op, rs);
			} else if (evt == 0x3EU && n >= 4U) {
				IOLog("wuji: bt: hci-rx #%u evt=0x3e sub=0x%02x plen=%u\r\n",
				      idx, bytes[3], plen);
			} else {
				const uint8_t b0 = (n > 3U) ? bytes[3] : 0U;
				IOLog("wuji: bt: hci-rx #%u evt=0x%02x plen=%u b0=0x%02x\r\n",
				      idx, evt, plen, b0);
			}
		}
	}
	return taken;
}

size_t coreUartWriteCb(void *ctx, const uint8_t *p, size_t n) {
	WujiBtState *st = static_cast<WujiBtState *>(ctx);
	if (!st) return 0U;
	const bool screenOn = (__atomic_load_n(&baldur_screen_state, __ATOMIC_ACQUIRE) & 1U) == 0U;
	const bool keep = st->ibsKeepAwake || (st->coldHold && (st->links.count || (st->service && screenOn)));
	const bool awake = wuji_bt_wire_hold(&st->wire, keep, nowNs(nullptr), st->coldHoldUntil,
	                                     __atomic_load_n(&st->resumeUntil, __ATOMIC_ACQUIRE));
	if (wuji_bt_should_suppress_ibs_sleep(awake, st->ready && !st->stage1Only && st->powered, p, n)) {
		st->ibsSleepSuppressed++;
		return 1U;
	}
	size_t sent = qbt_geni_write(&st->geni, p, n);
	if (st->ready && sent) wuji_bt_wire_sent(&st->wire, p, sent);
	return sent;
}

bool coreUartDrainedCb(void *ctx) {
	WujiBtState *st = static_cast<WujiBtState *>(ctx);
	return st->gated || qbt_geni_drained(&st->geni);
}

int coreUartFlowCb(void *ctx, bool enabled) {
	WujiBtState *st = static_cast<WujiBtState *>(ctx);
	qbt_geni_set_flow(&st->geni, enabled);
	return 0;
}

void corePumpCb(void *ctx) {
	WujiBtState *st = static_cast<WujiBtState *>(ctx);
	if (!st) return;
	if (__atomic_exchange_n(&st->rxWake, 0U, __ATOMIC_ACQ_REL) && st->powered && st->core) {
		qbt_rx_wake(st->core);
		const uint8_t wakeByte = WUJI_BT_IBS_WAKE_IND;
		st->rxSequence++;
		(void)qbt_receive(st->core, &wakeByte, 1U);
	}
	if (!st->gated) {
		if (qbt_geni_service(&st->geni)) {
			wakeWorker(st);
		}
		if (st->geni.state == QBT_GENI_FAILED && st->core) {
			qbt_fail(st->core, st->geni.error);
		}
	}
}

int quiesceGeni(WujiBtState *st) {
	uint64_t end = nowNs(nullptr) + 40000000ULL; /* 40 ms */
	for (;;) {
		int e = qbt_geni_quiesce(&st->geni);
		if (e == 0) return 0;
		if (e != -EINPROGRESS && e != -EBUSY) return e;
		corePumpCb(st);
		if (st->geni.state == QBT_GENI_STOPPED) return 0;
		if (nowNs(nullptr) >= end) return -ETIMEDOUT;
		uint64_t next = qbt_geni_deadline(&st->geni);
		if (next > end) next = end;
		waitUntil(st, next);
	}
}

int coreClockCb(void *ctx, bool enabled) {
	WujiBtState *st = static_cast<WujiBtState *>(ctx);
	if (!st) return -EINVAL;
	if (enabled) {
		if (!st->gated) return 0;
		if (!qup3ClocksEnable(st, false)) return -EIO;
		disarmRxWake(st);
		IODelay(10);
		st->gated = false;
		return qbt_geni_resume(&st->geni);
	}
	/* Keep QUP3 SE5 continuously clocked on dedicated SPI 587 (INTID 619): TLMM summary
	 * INTID 240 is intentionally not attached on Wuji, so gating SE5 would miss 0xFD wakes.
	 * Returning -EBUSY leaves q->clock_on=true with qbt_deadline()==UINT64_MAX (zero spin). */
	return -EBUSY;
}

int coreUartSpeedCb(void *ctx, uint32_t baud) {
	WujiBtState *st = static_cast<WujiBtState *>(ctx);
	int e = quiesceGeni(st);
	if (e == 0) e = programUartBaud(st, baud);
	if (e == 0) e = qbt_geni_resume(&st->geni);
	return e;
}

void *coreAllocCb(void *, size_t n) { return IOMallocData(n); }
void  coreFreeCb(void *, void *p, size_t n) { if (p && n) IOFreeData(p, n); }
void  coreLogCb(void *, int level, const char *line) {
	if (level <= 6 && line) wlog("wuji: bt[qbt]: %s\r\n", line);
}

int stopEngine(WujiBtState *st) {
	if (!st->uart.va) return -ENODEV;
	geniIrqMask(st, true);
	wr32(st->uart.va, 0xE1CU, 0U);
	wr32(st->uart.va, 0x614U, 0U);
	wr32(st->uart.va, 0x644U, 0U);
	if ((rd32(st->uart.va, 0x40U) & 0x1001U) != 0U || (rd32(st->uart.va, 0xE40U) & 3U) != 0U) {
		/* Step 1: Graceful cancel (0x604=4 / 0x634=4) -> wait up to 1 ms */
		if (rd32(st->uart.va, 0x40U) & 0x0001U) wr32(st->uart.va, 0x604U, 4U);
		if (rd32(st->uart.va, 0x40U) & 0x1000U) wr32(st->uart.va, 0x634U, 4U);
		unsigned i = 0U;
		for (; i < 1000U && (rd32(st->uart.va, 0x40U) & 0x1001U); ++i) IODelay(1);

		/* Step 2: Force abort (0x604=2 / 0x634=2) if cancel timed out -> wait up to 1 ms */
		if ((rd32(st->uart.va, 0x40U) & 0x1001U) != 0U) {
			if (rd32(st->uart.va, 0x40U) & 0x0001U) wr32(st->uart.va, 0x604U, 2U);
			if (rd32(st->uart.va, 0x40U) & 0x1000U) wr32(st->uart.va, 0x634U, 2U);
			for (i = 0U; i < 1000U && (rd32(st->uart.va, 0x40U) & 0x1001U); ++i) IODelay(1);
			if (i == 1000U) return -ETIMEDOUT;
		}

		/* Step 3: Reset TX & RX DMA FSMs (0xC58=1, 0xD58=1) -> wait up to 1 ms */
		wr32(st->uart.va, 0xC58U, 1U);
		wr32(st->uart.va, 0xD58U, 1U);
		for (i = 0U; i < 1000U && (rd32(st->uart.va, 0xE40U) & 3U); ++i) IODelay(1);
		if (i == 1000U) return -ETIMEDOUT;
	}

	/* Step 4: Flush any residual GENI TX FIFO words (0x800 != 0) left stranded by an aborted TX.
	 * Without this, Attempt #2+ sees qbt_geni_drained()==false and never starts TX DMA (irq=0).
	 * Ensure UART pins are GPIO func=0 first so zero dummy bytes reach WCN7860. */
	if (rd32(st->uart.va, 0x800U) != 0U) {
		setUartPins(st, false);
		const uint32_t oldTxCfg   = rd32(st->uart.va, 0x25CU);
		const uint32_t oldDmaMode = rd32(st->uart.va, 0x258U);
		wr32(st->uart.va, 0x25CU, oldTxCfg | 2U); /* ignore CTS while flushing */
		wr32(st->uart.va, 0x258U, 0U);            /* FIFO mode: drain pre-loaded words only */

		const uint64_t flushEnd = nowNs(nullptr) + 50000000ULL; /* 50 ms bounded */
		while (rd32(st->uart.va, 0x800U) != 0U && nowNs(nullptr) < flushEnd) {
			uint32_t wc = rd32(st->uart.va, 0x800U) & 0x0FFFFFFFU;
			uint32_t drainBytes = (wc == 0U) ? 4U : ((wc > 16U) ? 64U : (wc * 4U));
			wr32(st->uart.va, 0x618U, UINT32_MAX);
			wr32(st->uart.va, 0x270U, drainBytes);
			wr32(st->uart.va, 0x600U, 1U << 27); /* UART_START_TX */
			for (unsigned k = 0U; k < 2000U; ++k) {
				if ((rd32(st->uart.va, 0x40U) & 1U) == 0U || rd32(st->uart.va, 0x800U) == 0U) {
					break;
				}
				IODelay(5);
			}
			if ((rd32(st->uart.va, 0x40U) & 1U) != 0U) {
				wr32(st->uart.va, 0x604U, 4U); /* cancel partial-word remainder */
				for (unsigned k = 0U; k < 500U && (rd32(st->uart.va, 0x40U) & 1U); ++k) IODelay(2);
				if ((rd32(st->uart.va, 0x40U) & 1U) != 0U) {
					wr32(st->uart.va, 0x604U, 2U); /* force abort */
					for (unsigned k = 0U; k < 500U && (rd32(st->uart.va, 0x40U) & 1U); ++k) IODelay(2);
				}
			}
		}
		wr32(st->uart.va, 0x258U, oldDmaMode);
		wr32(st->uart.va, 0x25CU, oldTxCfg);
		const uint32_t rem = rd32(st->uart.va, 0x800U);
		if (rem != 0U) {
			wlog("wuji: bt: stopEngine TX FIFO flush residual=0x%x g_st=0x%x\r\n",
			     rem, rd32(st->uart.va, 0x40U));
		}
	}

	wr32(st->uart.va, 0x618U, UINT32_MAX);
	wr32(st->uart.va, 0x648U, UINT32_MAX);
	wr32(st->uart.va, 0xC44U, UINT32_MAX);
	wr32(st->uart.va, 0xD44U, UINT32_MAX);
	st->geni.state   = QBT_GENI_OFF;
	st->geni.rx_busy = false;
	st->geni.tx_busy = false;
	return 0;
}

int ensureResources(WujiBtState *st) {
	if (st->resourcesMapped) return 0;
	if (!mapWin(st->gcc,     WUJI_BT_GCC_PA,       WUJI_BT_GCC_MAP_SIZE) ||
	    !mapWin(st->wrapper, WUJI_BT_QUP3_WRAP_PA, WUJI_BT_QUP3_WRAP_SIZE) ||
	    !mapWin(st->uart,    WUJI_BT_HSUART0_PA,   WUJI_BT_HSUART0_SIZE) ||
	    !mapWin(st->tlmm,    WUJI_BT_TLMM_PA,      0x20000ULL) ||
	    !mapWin(st->smmu,    WUJI_BT_APPS_SMMU_PA, WUJI_BT_APPS_SMMU_SIZE)) {
		return -ENOMEM;
	}
	if (!ensureMacDerived(st)) return -ENOENT;

	if (!st->dma) {
		const IOOptionBits opts = static_cast<IOOptionBits>(kIODirectionInOut) |
		                          static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous) |
		                          static_cast<IOOptionBits>(kIOMemoryMapperNone);
		st->dma = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, opts, kDmaBytes, 4096U);
		if (!st->dma) return -ENOMEM;
		IOByteCount contig = 0;
		st->dmaPhys = st->dma->getPhysicalSegment(0, &contig, kIOMemoryMapperNone);
		if (!st->dmaPhys || contig < kDmaBytes) return -EIO;
	}
	st->resourcesMapped = true;
	return 0;
}

int prepareGeni(WujiBtState *st) {
	uint8_t *bytes = static_cast<uint8_t *>(st->dma->getBytesNoCopy());
	struct qbt_dma_buffer tx = { bytes, st->dmaPhys, QBT_GENI_TX_SIZE };
	struct qbt_dma_buffer rx[QBT_GENI_RX_COUNT];
	for (unsigned i = 0U; i < QBT_GENI_RX_COUNT; ++i) {
		rx[i].bytes    = bytes + 4096U + i * QBT_GENI_RX_SIZE;
		rx[i].address  = st->dmaPhys + 4096U + i * QBT_GENI_RX_SIZE;
		rx[i].capacity = QBT_GENI_RX_SIZE;
	}
	struct qbt_geni_ops ops = {
		st, geniRd, geniWr, geniBarrier, geniDmaSync, nowNs, geniIrqMask, wakeWorker, geniRxCb
	};
	int rc = qbt_geni_prepare(&st->geni, &ops, &tx, rx);
	if (rc != 0) return rc;
	return programUartBaud(st, WUJI_BT_BOOT_BAUD);
}

int runLoopbackSelfCheck(WujiBtState *st) {
	static const uint8_t kPat[16] = {
		0x01, 0x55, 0xAA, 0x00, 0xFF, 0x04, 0x0E, 0x7E,
		0x81, 0x42, 0x24, 0x18, 0x10, 0x20, 0x40, 0x80
	};
	st->loopRxLen    = 0U;
	st->loopOk       = false;
	st->loopbackMode = true;
	wr32(st->uart.va, WUJI_BT_GENI_LOOPBACK_OFF, 3U);

	int rc = qbt_geni_start(&st->geni);
	size_t sent = (rc == 0) ? qbt_geni_write(&st->geni, kPat, sizeof(kPat)) : 0U;
	uint64_t end = nowNs(nullptr) + 50000000ULL;
	while (sent == sizeof(kPat) && st->loopRxLen < sizeof(kPat) &&
	       st->geni.state == QBT_GENI_RUN && nowNs(nullptr) < end) {
		if (!qbt_geni_service(&st->geni)) IOSleep(1);
	}
	bool match = (sent == sizeof(kPat)) && (st->loopRxLen == sizeof(kPat)) &&
	             (memcmp(st->loopRx, kPat, sizeof(kPat)) == 0) &&
	             (st->geni.stats.dma_errors == 0ULL);
	st->loopOk = match;

	int qrc = (st->geni.state == QBT_GENI_RUN) ? quiesceGeni(st) : -EIO;
	st->loopbackMode = false;
	wr32(st->uart.va, WUJI_BT_GENI_LOOPBACK_OFF, 0U);
	wlog("wuji: bt: loopback rx=%u/%zu match=%d irqs=%llu dma_err=%llu\r\n",
	     st->loopRxLen, sizeof(kPat), match ? 1 : 0,
	     (unsigned long long)st->geni.stats.interrupts,
	     (unsigned long long)st->geni.stats.dma_errors);
	if (qrc != 0 || st->geni.state != QBT_GENI_STOPPED) {
		(void)stopEngine(st);
		rc = prepareGeni(st);
		if (rc != 0) return rc;
	}
	return match ? 0 : -EIO;
}

int runRawEdlProbe(WujiBtState *st) {
	st->rawProbeMode    = true;
	st->edlBoardIdValid = false;
	memset(&st->edlVer, 0, sizeof(st->edlVer));

	uint8_t cmd[8];
	size_t clen = wuji_bt_build_edl_ver_req(cmd);
	st->rawRxLen = 0U;
	size_t sent = qbt_geni_write(&st->geni, cmd, clen);
	uint64_t end = nowNs(nullptr) + 1500000000ULL; /* 1.5 s */
	while (sent == clen && nowNs(nullptr) < end) {
		(void)qbt_geni_service(&st->geni);
		if (wuji_bt_parse_edl_ver_rsp(st->rawRx, st->rawRxLen, &st->edlVer)) break;
		IOSleep(2);
	}
	wlog("wuji: bt: EDL_VER rx=%u ok=%d prod=0x%08x soc=0x%08x rom=0x%04x(0x%02x) patch=0x%04x\r\n",
	     st->rawRxLen, st->edlVer.valid ? 1 : 0,
	     st->edlVer.product_id, st->edlVer.soc_id,
	     st->edlVer.rom_ver, st->edlVer.rom_ver_byte, st->edlVer.patch_ver);

	if (st->edlVer.valid) {
		clen = wuji_bt_build_edl_boardid_req(cmd);
		st->rawRxLen = 0U;
		sent = qbt_geni_write(&st->geni, cmd, clen);
		end = nowNs(nullptr) + 500000000ULL; /* 0.5 s */
		while (sent == clen && nowNs(nullptr) < end) {
			(void)qbt_geni_service(&st->geni);
			if (wuji_bt_parse_edl_boardid_rsp(st->rawRx, st->rawRxLen, &st->edlBoardId)) {
				st->edlBoardIdValid = true;
				break;
			}
			IOSleep(2);
		}
		wlog("wuji: bt: EDL_BOARDID rx=%u ok=%d id=0x%04x\r\n",
		     st->rawRxLen, st->edlBoardIdValid ? 1 : 0, st->edlBoardId);
	}

	st->rawProbeMode = false;
	return st->edlVer.valid ? 0 : -ETIMEDOUT;
}

/* ---- Symmetric Hardware Power-Down ---- */

int powerOffInternal(WujiBtState *st, const char *reason) {
	if (!st->powered) return 0;
	wlog("wuji: bt: quiesce(%s)\r\n", reason ? reason : "?");

	if (st->core) {
		qbt_set_service(st->core, false);
	}
	wuji_bt_tx_filter_reset_frame(&st->txFilter);
	st->txSpillHead = 0U;
	st->txSpillLen  = 0U;
	st->service = false;
	st->scanReplyBy = 0ULL;
	st->coldHoldUntil = 0ULL;

	int e = 0;
	if (!st->stage1Only && st->core && st->geni.state != QBT_GENI_OFF) {
		if (st->gated) {
			int r = coreClockCb(st, true);
			if (e == 0) e = r;
		}
		if (st->clocked) {
			int s = qbt_shutdown(st->core);
			if (e == 0) e = s;
		}
	}
	if (st->clocked && st->geni.state != QBT_GENI_OFF && st->geni.state != QBT_GENI_STOPPED) {
		int q = quiesceGeni(st);
		if (e == 0) e = q;
	}

	geniIrqMask(st, true);
	disarmRxWake(st);
	(void)wuji_wcn_set_bt_en(false);
	IOSleep(100);
	setUartPins(st, false);

	int retired = st->clocked ? stopEngine(st) : 0;
	if (e == 0) e = retired;
	if (retired == 0) {
		(void)qup3ClocksDisable(st, false);
	}

	smmuRestore(st);
	st->powered    = false;
	st->stage1Only = false;
	st->gated      = false;
	st->ready      = false;
	st->links = {};
	wuji_bt_tx_filter_init(&st->wire);
	resetRxH4Tracker(st);
	__atomic_store_n(&st->rxWake, 0U, __ATOMIC_RELEASE);

	int released = wuji_wcn_power_put(WUJI_WCN_BT);
	if (e == 0) e = released;

	setStage(st, "quiesced", e);
	return e;
}

/* ---- Post-LUN4 Wi-Fi Stage 2 Coexistence Serialization ---- */

void waitForWifiCoexSettle(WujiBtState *st) {
	if (!st || st->wifiCoexSettled) return;
	unsigned wifiMode = 0U;
	(void)PE_parse_boot_argn("wuji-wifi", &wifiMode, sizeof(wifiMode));
	/* Use the same board argument and precedence as wuji_wifi_init(). */
	if (wifiMode == 0U) {
		(void)PE_parse_boot_argn("wifi", &wifiMode, sizeof(wifiMode));
	}
	if (wifiMode < 2U) {
		st->wifiCoexSettled = true;
		return;
	}

	uint32_t waitedMs = 0U;
	uint32_t nwStage  = 0U;
	bool terminal     = false;
	bool loggedWait   = false;
	char sbuf[192];
	for (;;) {
		nwStage = __atomic_load_n(&nw_wifi_stats.stage, __ATOMIC_ACQUIRE);
		sbuf[0] = '\0';
		(void)wuji_wifi_stage2_format_status(sbuf, sizeof(sbuf));
		terminal = wuji_bt_wifi_status_is_terminal(sbuf);

		uint32_t sleepMs = 0U;
		enum wuji_bt_coex_action act = wuji_bt_wifi_coex_step(
		    wifiMode, nwStage, terminal, waitedMs,
		    WUJI_BT_WIFI_COEX_WAIT_MAX_MS, WUJI_BT_WIFI_COEX_STEP_MS, &sleepMs);
		if (act == WUJI_BT_COEX_PROCEED) {
			if (waitedMs > 0U && nwStage >= 4U) {
				IOSleep(WUJI_BT_WIFI_COEX_SETTLE_MS);
				waitedMs += WUJI_BT_WIFI_COEX_SETTLE_MS;
			}
			break;
		}
		if (act == WUJI_BT_COEX_TIMEOUT) {
			wlog("wuji: bt: wifi-coex timeout after %ums (nw=%u); proceeding\r\n", waitedMs, nwStage);
			break;
		}
		if (!loggedWait) {
			loggedWait = true;
			setStage(st, "wait-wifi", 0);
			wlog("wuji: bt: waiting for Wi-Fi S2 settle (mode=%u nw=%u, up to %us)...\r\n",
			     wifiMode, nwStage, WUJI_BT_WIFI_COEX_WAIT_MAX_MS / 1000U);
		}
		IOSleep(sleepMs);
		waitedMs += sleepMs;
	}
	st->wifiCoexSettled = true;
	wlog("wuji: bt: wifi-coex-ok mode=%u nw=%u term=%u wait=%ums\r\n",
	     wifiMode, nwStage, terminal ? 1U : 0U, waitedMs);
}

/* ---- Failure Telemetry & Bounded Auto-Bringup Helpers ---- */

void logBootFailureTelemetry(WujiBtState *st, const char *tag, int rc,
                             uint32_t targetBaud, const struct qbt_info &info) {
	struct qbt_stats stats;
	memset(&stats, 0, sizeof(stats));
	if (st->core) {
		qbt_get_stats(st->core, &stats);
	}
	uint32_t gStatus = (st->uart.va && st->clocked) ? rd32(st->uart.va, 0x40U) : 0U;
	uint32_t gTxFifo = (st->uart.va && st->clocked) ? rd32(st->uart.va, 0x800U) : 0U;
	uint32_t ctsIn = st->tlmm.va ? (rd32(st->tlmm.va, tlmmPinOff(WUJI_BT_GPIO_CTS) + WUJI_TLMM_PIN_IN_OUT_OFF) & 1U) : 0U;
	uint32_t rtsIn = st->tlmm.va ? (rd32(st->tlmm.va, tlmmPinOff(WUJI_BT_GPIO_RTS) + WUJI_TLMM_PIN_IN_OUT_OFF) & 1U) : 0U;
	uint32_t txIn  = st->tlmm.va ? (rd32(st->tlmm.va, tlmmPinOff(WUJI_BT_GPIO_TX)  + WUJI_TLMM_PIN_IN_OUT_OFF) & 1U) : 0U;
	uint32_t rxIn  = st->tlmm.va ? (rd32(st->tlmm.va, tlmmPinOff(WUJI_BT_GPIO_RX)  + WUJI_TLMM_PIN_IN_OUT_OFF) & 1U) : 0U;

	wlog("wuji: bt: %s rc=%d target=%u baud=%u prod=0x%x rom=0x%x geni_err=%d "
	     "g_st=0x%x tx_fifo=0x%x pins(cts=%u rts=%u tx=%u rx=%u)\r\n",
	     tag ? tag : "fail", rc, targetBaud, info.baud, info.product, info.rom, st->geni.error,
	     gStatus, gTxFifo, ctsIn, rtsIn, txIn, rxIn);
	wlog("wuji: bt: diag fault_irq=[%08x,%08x,%08x,%08x] tlv(sent=%llu ack=%llu final=%llu) "
	     "hw_err=%llu(last=0x%llx) tx=%llu rx=%llu irq=%llu line_e=%llu dma_e=%llu\r\n",
	     st->geni.fault_irq[0], st->geni.fault_irq[1],
	     st->geni.fault_irq[2], st->geni.fault_irq[3],
	     static_cast<unsigned long long>(stats.tlv_sent),
	     static_cast<unsigned long long>(stats.tlv_acks),
	     static_cast<unsigned long long>(stats.tlv_final_status),
	     static_cast<unsigned long long>(stats.hardware_errors),
	     static_cast<unsigned long long>(stats.last_hardware_error),
	     static_cast<unsigned long long>(stats.tx_bytes),
	     static_cast<unsigned long long>(stats.rx_bytes),
	     static_cast<unsigned long long>(st->geni.stats.interrupts),
	     static_cast<unsigned long long>(st->geni.stats.line_errors),
	     static_cast<unsigned long long>(st->geni.stats.dma_errors));
}

/* ---- Hardware Bring-Up (Stage 1 or Full Stage 2/3) ---- */

int powerOnInternal(WujiBtState *st, bool stage1Only, bool runLoopback,
                    uint32_t targetBaud = WUJI_BT_SAFE_BOOT_BAUD) {
	if (st->powered) {
		if (st->stage1Only == stage1Only) return 0;
		(void)powerOffInternal(st, "mode-switch");
	}

	unsigned stopAt = 0U;
	(void)PE_parse_boot_argn("wuji-bt-stop-at", &stopAt, sizeof(stopAt));

	setStage(st, "resources", -1);
	int rc = ensureResources(st);
	if (rc != 0) { setStage(st, "resources-fail", rc); return rc; }

	/* Wait for verified-root + UFS LUN4 bluetooth_a BEFORE pulsing BT_EN so ROM bootloader never idles.
	 * Serialize post-LUN4 bring-up AFTER Wi-Fi Stage 2 finishes amss20.bin download & PCIe0 cold boot. */
	if (!stage1Only) {
		setStage(st, "wait-lun4", 0);
		if (!ensureBluetoothFatMounted(st)) {
			setStage(st, "lun4-fail", -EIO);
			return -EIO;
		}
		IOLog("wuji: bt: step=1/lun4-ok slot=%s blks=%llu\r\n",
		      st->btSlot, (unsigned long long)st->btPartBlocks);
		wlog("wuji: bt: lun4-ok slot=%s blks=%llu\r\n",
		     st->btSlot, (unsigned long long)st->btPartBlocks);
		if (stopAt == 1U) { setStage(st, "STOP-1-lun4", 0); return 0; }
		waitForWifiCoexSettle(st);
	}

	setStage(st, "wcn-pwr", -2);
	IOLog("wuji: bt: step=2/wcn-pwr-enter owners=0x%x\r\n", wuji_wcn_power_owners());
	rc = wuji_wcn_power_get(WUJI_WCN_BT);
	if (rc != 0) { setStage(st, "wcn-pwr-fail", rc); return rc; }
	st->powered    = true;
	st->stage1Only = stage1Only;
	st->gated      = true;
	st->ready      = false;
	st->links = {};
	wuji_bt_tx_filter_init(&st->wire);
	resetRxH4Tracker(st);
	IOLog("wuji: bt: step=2/wcn-pwr-ok owners=0x%x rails=0x%02x\r\n",
	      wuji_wcn_power_owners(), wuji_wcn_power_rail_mask());
	wlog("wuji: bt: wcn-pwr-ok owners=0x%x rails=0x%02x\r\n",
	     wuji_wcn_power_owners(), wuji_wcn_power_rail_mask());
	if (stopAt == 2U) { setStage(st, "STOP-2-wcn-pwr", 0); return 0; }

	/* Hold UART GPIOs 24..27 in GPIO func=0 & drive BT_EN LOW for 100 ms before clocks/release */
	setUartPins(st, false);
	rc = wuji_wcn_set_bt_en(false);
	if (rc != 0) { setStage(st, "bt-en-low-fail", rc); (void)powerOffInternal(st, "bt-en-fail"); return rc; }
	IOSleep(100);

	setStage(st, "gcc-clk", -3);
	if (!qup3ClocksEnable(st, true)) {
		setStage(st, "gcc-clk-fail", -EIO);
		(void)powerOffInternal(st, "gcc-fail");
		return -EIO;
	}
	st->gated = false;
	probeDfsTable(st);

	st->wrapperVer = rd32(st->wrapper.va, WUJI_BT_QUP3_HW_VER_OFF);
	st->seFwRev    = rd32(st->uart.va, WUJI_BT_GENI_FW_REV_OFF);
	wlog("wuji: bt: gcc-clk-ok wrap=0x%08x fw=0x%08x proto=%u dfs=%u\r\n",
	     st->wrapperVer, st->seFwRev, (st->seFwRev >> 8) & 0xFFU, st->dfsEn);
	if (st->wrapperVer < WUJI_BT_QUP3_HW_VER_MIN) {
		setStage(st, "wrap-ver-fail", -ENOTSUP);
		(void)powerOffInternal(st, "wrap-ver");
		return -ENOTSUP;
	}
	if (((st->seFwRev >> 8) & 0xFFU) != WUJI_BT_GENI_PROTO_UART) {
		setStage(st, "se-proto-fail", -ENXIO);
		(void)powerOffInternal(st, "se-proto");
		return -ENXIO;
	}

	IOLog("wuji: bt: step=3/gcc-clk-ok wrap=0x%08x fw=0x%08x dfs=%u\r\n",
	      st->wrapperVer, st->seFwRev, st->dfsEn);
	if (stopAt == 3U) { setStage(st, "STOP-3-gcc-clk", 0); return 0; }
	setStage(st, "smmu", -4);
	IOLog("wuji: bt: step=4/smmu-enter\r\n");
	if (!smmuProgramBypass(st)) {
		setStage(st, "smmu-fail", -EIO);
		(void)powerOffInternal(st, "smmu-fail");
		return -EIO;
	}

	IOLog("wuji: bt: step=4/smmu-ok smr=%u cb=%u\r\n", st->smmuPlan.slot, st->smmuPlan.bank);
	if (stopAt == 4U) { setStage(st, "STOP-4-smmu", 0); return 0; }
	setStage(st, "geni-prep", -5);
	IOLog("wuji: bt: step=5/geni-prep-enter\r\n");
	rc = stopEngine(st);
	if (rc == 0) rc = prepareGeni(st);
	if (rc != 0) {
		setStage(st, "geni-prep-fail", rc);
		(void)powerOffInternal(st, "geni-prep");
		return rc;
	}
	IOLog("wuji: bt: step=5/geni-prep-ok baud=%u se=%ukHz\r\n", st->baud, st->activeSeHz / 1000U);
	wlog("wuji: bt: geni-prep-ok baud=%u se=%ukHz slot=%u\r\n",
	     st->baud, st->activeSeHz / 1000U, st->dfsSlot);
	if (stopAt == 5U) { setStage(st, "STOP-5-geni-prep", 0); return 0; }

	if (!st->serialIrq) {
		uint32_t rb = 0U;
		uint64_t router = 0ULL;
		if (!armcpu_spi_attach ||
		    armcpu_spi_attach(WUJI_BT_HSUART0_INTID, false, serialIrq, st, &rb, &router) != kIOReturnSuccess) {
			setStage(st, "spi-attach-fail", -EIO);
			(void)powerOffInternal(st, "spi-attach");
			return -EIO;
		}
		st->serialIrq = true;
		geniIrqMask(st, true);
		IOLog("wuji: bt: step=6/spi-ok intid=%u rb=0x%x\r\n", WUJI_BT_HSUART0_INTID, rb);
		wlog("wuji: bt: spi-ok intid=%u rb=0x%x wake=0\r\n", WUJI_BT_HSUART0_INTID, rb);
	}
	if (stopAt == 6U) { setStage(st, "STOP-6-spi", 0); return 0; }

	/* Optional internal DMA loopback check while WCN7860 is still held in reset */
	if (runLoopback) {
		setStage(st, "loopback", -6);
		rc = runLoopbackSelfCheck(st);
		if (rc != 0) {
			setStage(st, "loopback-fail", rc);
			(void)powerOffInternal(st, "loopback");
			return rc;
		}
	}

	/* Mux QUP3 SE5 UART GPIOs 24..27 func 1 BEFORE asserting BT_EN HIGH so TXD is idle-high
	 * and RFR_N is deasserted (G_RFR_OFF from qbt_geni_prepare) throughout Brahma ROM reset. */
	setStage(st, "bt-en-high", -7);
	setUartPins(st, true);
	disarmRxWake(st);
	IODelay(200);
	rc = wuji_wcn_set_bt_en(true);
	if (rc != 0) {
		setStage(st, "bt-en-hi-fail", rc);
		(void)powerOffInternal(st, "bt-en-hi");
		return rc;
	}
	IOSleep(100);
	st->swCtrlIo = rd32(st->tlmm.va, tlmmPinOff(WUJI_BT_GPIO_SW_CTRL) + WUJI_TLMM_PIN_IN_OUT_OFF);
	IOLog("wuji: bt: step=7/bt-en-hi sw=%u\r\n", st->swCtrlIo & 1U);
	wlog("wuji: bt: bt-en-hi sw=%u\r\n", st->swCtrlIo & 1U);
	if (stopAt == 7U) { setStage(st, "STOP-7-bt-en-hi", 0); return 0; }
	rc = qbt_geni_start(&st->geni);
	if (rc != 0) {
		setStage(st, "geni-start-fail", rc);
		(void)powerOffInternal(st, "geni-start");
		return rc;
	}

	if (stage1Only) {
		setStage(st, "edl-probe", -8);
		rc = runRawEdlProbe(st);
		setStage(st, rc == 0 ? "S1-OK" : "S1-EDL-FAIL", rc);
		return rc;
	}

	IOLog("wuji: bt: step=8/geni-started target=%u keep=%u\r\n", targetBaud, st->ibsKeepAwake ? 1U : 0U);
	if (stopAt == 8U) { setStage(st, "STOP-8-geni-start", 0); return 0; }
	setStage(st, "qbt-boot", -9);
	rc = qbt_boot(st->core, targetBaud, st->mac);
	struct qbt_info info;
	qbt_get_info(st->core, &info);
	if (rc != 0) {
		logBootFailureTelemetry(st, "qbt_boot failed", rc, targetBaud, info);
		setStage(st, "qbt-boot-fail", rc);
		(void)powerOffInternal(st, "qbt-boot-fail");
		return rc;
	}

	__atomic_store_n(&st->consecBootFails, 0U, __ATOMIC_RELEASE);
	__atomic_store_n(&st->faultLatchUntilNs, 0ULL, __ATOMIC_RELEASE);
	/* GENI stays clocked. Keep Brahma out of the two-second IBS idle
	 * transition between cold firmware load and bluetoothd's first scan.
	 * A retry uses the normal wire policy that worked on the second boot. */
	if (st->coldHold && !st->hciLogSession)
		st->coldHoldUntil = nowNs(nullptr) + 60000000000ULL;
	/* Advertise WUJI_BT_OPER_BAUD (3200000) to Skywalk UART.SK so bluetoothd TIOCSETA
	 * matches /arm-io/bluetooth transport-speed regardless of physical UART baud. */
	qbt_transport_power_result(true, 0, info.firmware, WUJI_BT_OPER_BAUD);
	st->ready          = true;
	setStage(st, "READY", 0);
	wlog("wuji: bt: qbt-boot-ok READY uart=%u sk=%u keep=%u prod=0x%x soc=0x%x rom=0x%x patch=0x%x fw=%s owners=0x%x\r\n",
	     info.baud, WUJI_BT_OPER_BAUD, st->ibsKeepAwake ? 1U : 0U,
	     info.product, info.soc, info.rom, info.patch,
	     info.firmware, wuji_wcn_power_owners());
	return 0;
}

uint32_t requestedBtBaud() {
	unsigned reqBaud = 0U;
	if (!PE_parse_boot_argn("wuji-bt-baud", &reqBaud, sizeof(reqBaud)) || reqBaud == 0U) {
		(void)PE_parse_boot_argn("tb-bt-baud", &reqBaud, sizeof(reqBaud));
	}
	return static_cast<uint32_t>(reqBaud);
}

int autoBringupWithFallback(WujiBtState *st) {
	if (!st) return -EINVAL;
	if (st->powered && !st->stage1Only) return 0;
	if ((__atomic_load_n(&baldur_screen_state, __ATOMIC_ACQUIRE) & 1U) != 0U) {
		return -EIO;
	}

	const uint64_t now = nowNs(nullptr);
	const uint64_t latch = __atomic_load_n(&st->faultLatchUntilNs, __ATOMIC_ACQUIRE);
	if (latch != 0ULL) {
		if (now < latch) {
			return -EIO;
		}
		__atomic_store_n(&st->faultLatchUntilNs, 0ULL, __ATOMIC_RELEASE);
		__atomic_store_n(&st->consecBootFails, 0U, __ATOMIC_RELEASE);
	}

	int lastRc = -EIO;
	for (;;) {
		const uint32_t fails = __atomic_load_n(&st->consecBootFails, __ATOMIC_ACQUIRE);
		uint32_t targetBaud = 0U;
		uint32_t backoffMs  = 0U;
		const uint32_t reqBaud = requestedBtBaud();
		if (!wuji_bt_auto_retry_plan(fails, reqBaud, &targetBaud, &backoffMs)) {
			return lastRc;
		}

		/* Stepped backoff between attempts (abort immediately if screen turns off or manual cmd arrives) */
		for (uint32_t slept = 0U; slept < backoffMs; slept += 100U) {
			if ((__atomic_load_n(&baldur_screen_state, __ATOMIC_ACQUIRE) & 1U) != 0U ||
			    __atomic_load_n(&st->cmdReq, __ATOMIC_ACQUIRE) != kReqNone) {
				return -EIO;
			}
			uint32_t step = (backoffMs - slept > 100U) ? 100U : (backoffMs - slept);
			IOSleep(step);
		}
		if ((__atomic_load_n(&baldur_screen_state, __ATOMIC_ACQUIRE) & 1U) != 0U) {
			return -EIO;
		}

		/* On retries (attempt > 1), route logs to IOLog ONLY (never spam gBootLogBuf[8192]) */
		__atomic_store_n(&st->quietLog, (fails > 0U) ? 1U : 0U, __ATOMIC_RELEASE);
		if (fails > 0U) {
			IOLog("wuji: bt: retry attempt=%u/%u baud=%u\r\n",
			      fails + 1U, WUJI_BT_AUTO_MAX_ATTEMPTS, targetBaud);
		}
		int rc = powerOnInternal(st, false, false, targetBaud);
		__atomic_store_n(&st->quietLog, 0U, __ATOMIC_RELEASE);

		if (rc == 0) {
			return 0;
		}

		lastRc = rc;
		const uint32_t nextFails = fails + 1U;
		__atomic_store_n(&st->consecBootFails, nextFails, __ATOMIC_RELEASE);
		if (nextFails >= WUJI_BT_AUTO_MAX_ATTEMPTS) {
			const uint64_t until = nowNs(nullptr) +
			    static_cast<uint64_t>(WUJI_BT_FAULT_LATCH_SEC) * 1000000000ULL;
			__atomic_store_n(&st->faultLatchUntilNs, until, __ATOMIC_RELEASE);
			IOLog("wuji: bt: %u consecutive bring-up failures (last=%d); latching fault for %us\r\n",
			      nextFails, lastRc, WUJI_BT_FAULT_LATCH_SEC);
			return lastRc;
		}
	}
}

int runKernelScan(WujiBtState *st) {
	if (!st->powered || st->stage1Only || !st->core) return -ENETDOWN;
	struct qbt_info info;
	qbt_get_info(st->core, &info);
	if (info.state != 2U) return -ENETDOWN;
	if (st->links.count || qbt_transport_active()) return -EBUSY;

	wuji_bt_scan_ring_reset(&st->scanRing);
	st->scanMode = true;
	qbt_set_service(st->core, true);

	uint8_t pkt[16];
	size_t n = wuji_bt_build_hci_write_inq_mode(2U, pkt);
	(void)qbt_transmit(st->core, pkt, n);
	n = wuji_bt_build_hci_le_ext_scan_params(0x0060U, 0x0030U, pkt);
	(void)qbt_transmit(st->core, pkt, n);
	n = wuji_bt_build_hci_le_ext_scan_enable(true, pkt);
	(void)qbt_transmit(st->core, pkt, n);
	n = wuji_bt_build_hci_inquiry(4U, 0U, pkt);
	(void)qbt_transmit(st->core, pkt, n);

	uint64_t end = nowNs(nullptr) + 5000000000ULL; /* 5.0 s discovery window */
	while (nowNs(nullptr) < end && st->powered && st->geni.state != QBT_GENI_FAILED) {
		corePumpCb(st);
		qbt_step(st->core);
		uint64_t dl = qbt_deadline(st->core);
		uint64_t gdl = st->gated ? UINT64_MAX : qbt_geni_deadline(&st->geni);
		if (gdl < dl) dl = gdl;
		if (dl > end) dl = end;
		if (dl == 0ULL) {
			thread_yield_to_preemption();
		} else {
			waitUntil(st, dl);
		}
	}

	n = wuji_bt_build_hci_le_ext_scan_enable(false, pkt);
	(void)qbt_transmit(st->core, pkt, n);
	n = wuji_bt_build_hci_inquiry_cancel(pkt);
	(void)qbt_transmit(st->core, pkt, n);

	uint64_t drainEnd = nowNs(nullptr) + 200000000ULL;
	while (nowNs(nullptr) < drainEnd) {
		corePumpCb(st);
		qbt_step(st->core);
		waitUntil(st, nowNs(nullptr) + 5000000ULL);
	}

	st->scanMode = false;
	qbt_set_service(st->core, qbt_transport_active());
	wlog("wuji: bt: scan done found=%u (classic=%u le=%u total=%u)\r\n",
	     st->scanRing.count, st->scanRing.classic_reports,
	     st->scanRing.le_reports, st->scanRing.total_reports);
	return 0;
}

/* ---- QcaBluetooth Transport Power Request Callback ---- */

int transportPowerCb(void *ctx, bool enabled) {
	WujiBtState *st = static_cast<WujiBtState *>(ctx);
	if (!st) return EINVAL;
	if (enabled) {
		/* If already powered and running in Stage 2/3, never reject with EIO during
		 * screen wake/transition; let the worker reply alreadyReady cleanly. */
		if (!(st->powered && !st->stage1Only)) {
			/* Reject automatic cold power-on while screen is OFF or fault latch is active
			 * without waking the worker or toggling BT_EN / L6K_E1 (protects Wi-Fi & battery). */
			if ((__atomic_load_n(&baldur_screen_state, __ATOMIC_ACQUIRE) & 1U) != 0U) {
				return EIO;
			}
			const uint64_t latch = __atomic_load_n(&st->faultLatchUntilNs, __ATOMIC_ACQUIRE);
			if (latch != 0ULL && nowNs(nullptr) < latch) {
				return EIO;
			}
		}
	}
	uint32_t expected = 0U;
	if (!__atomic_compare_exchange_n(&st->transportPowerReq, &expected,
	                                 enabled ? 1U : 2U, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
		return EBUSY;
	}
	wakeWorker(st);
	return 0;
}

/* ---- Single-Executor Worker Thread ---- */

void btWorkerThread(void *arg, wait_result_t) {
	WujiBtState *st = static_cast<WujiBtState *>(arg);
	thread_set_thread_name(current_thread(), "wuji-bluetooth");

	struct qbt_platform ops = {
		st,
		coreAllocCb,
		coreFreeCb,
		nowNs,
		coreUartWriteCb,
		coreUartDrainedCb,
		coreUartSpeedCb,
		coreUartFlowCb,
		coreClockCb,
		corePumpCb,
		waitUntil,
		coreReceiveCb,
		fwGetCb,
		fwPutCb,
		coreLogCb,
		traceScanCb
	};
	st->core = qbt_create(&ops);
	if (!st->core) {
		setStage(st, "qbt-create-fail", -ENOMEM);
		return;
	}

	wuji_bt_tx_filter_init(&st->txFilter);
	uint32_t btMaskPol = 2U;
	(void)PE_parse_boot_argn("tb-bt-mask", &btMaskPol, sizeof(btMaskPol));
	st->txFilter.mask_policy = (btMaskPol <= 2U) ? (uint8_t)btMaskPol : 2U;
	struct qbt_transport_ops tops = { st, wakeWorker, transportPowerCb };
	if (qbt_transport_init(&tops) == 0) {
		st->transportInited = true;
	}

	/* Auto-run boot mode if configured via boot-arg `wuji-bt=1|2|3` or `bluetooth=1`.
	 * Wait briefly for UFS LUN 4 (needed for bluetooth_a FAT12 FW in mode >= 2) and
	 * Wi-Fi initial settle so early display-init scheduling never races storage. */
	if (st->bootMode == WUJI_BT_MODE_STAGE1) {
		IOSleep(4500);
		(void)powerOnInternal(st, true, true);
	} else if (st->bootMode >= WUJI_BT_MODE_STAGE2) {
		if (st->bootMode >= WUJI_BT_MODE_STAGE3) {
			(void)publishDtAndService(st);
		}
		IOSleep(4500);
		int brc = autoBringupWithFallback(st);
		if (brc != 0 && st->core) {
			struct qbt_info info;
			qbt_get_info(st->core, &info);
			qbt_transport_power_result(false, brc < 0 ? -brc : brc, info.firmware, WUJI_BT_OPER_BAUD);
		}
	}

	uint64_t closeAt = 0ULL;
	uint64_t checkReplyAt = 0ULL, openDma = 0ULL;
	uint32_t openRx = 0U;
	uint16_t slowTx = 0U, slowRx = 0U;
	bool resetBlocked = false;
	unsigned recoveriesLeft = st->tbDiag == 4U ? 2U : 1U;
	for (;;) {
		/* 1. Service console commands serialized onto this single executor */
		uint32_t req = __atomic_exchange_n(&st->cmdReq, kReqNone, __ATOMIC_ACQ_REL);
		if (req != kReqNone) {
			int rc = 0;
			if (req == kReqStage1 || req == kReqStage2 || req == kReqStage3) {
				/* Manual console bring-up explicitly clears fault latch & retry counter */
				__atomic_store_n(&st->consecBootFails, 0U, __ATOMIC_RELEASE);
				__atomic_store_n(&st->faultLatchUntilNs, 0ULL, __ATOMIC_RELEASE);
				__atomic_store_n(&st->quietLog, 0U, __ATOMIC_RELEASE);
			}
			if (req == kReqStage1) {
				rc = powerOnInternal(st, true, true);
			} else if (req == kReqStage2) {
				uint32_t targetBaud = WUJI_BT_OPER_BAUD;
				(void)wuji_bt_auto_retry_plan(0U, requestedBtBaud(), &targetBaud, nullptr);
				rc = powerOnInternal(st, false, false, targetBaud);
			} else if (req == kReqStage3) {
				uint32_t targetBaud = WUJI_BT_OPER_BAUD;
				(void)wuji_bt_auto_retry_plan(0U, requestedBtBaud(), &targetBaud, nullptr);
				(void)publishDtAndService(st);
				rc = powerOnInternal(st, false, false, targetBaud);
			} else if (req == kReqOff) {
				rc = powerOffInternal(st, "cmd");
				struct qbt_info info;
				qbt_get_info(st->core, &info);
				qbt_transport_power_result(false, rc < 0 ? -rc : rc, info.firmware, WUJI_BT_OPER_BAUD);
			} else if (req == kReqScan) {
				rc = runKernelScan(st);
			}
			__atomic_store_n(&st->cmdResult, rc, __ATOMIC_RELEASE);
			uint32_t seq = __atomic_load_n(&st->cmdSeq, __ATOMIC_ACQUIRE);
			__atomic_store_n(&st->cmdDoneSeq, seq, __ATOMIC_RELEASE);
			thread_wakeup(reinterpret_cast<event_t>(&st->cmdDoneSeq));
		}

		/* 2. Service userland BlueTool / UART.SK power requests */
		uint32_t tp = __atomic_exchange_n(&st->transportPowerReq, 0U, __ATOMIC_ACQ_REL);
		if (tp == 1U) {
			const bool alreadyReady = st->powered && !st->stage1Only;
			int rc = alreadyReady ? 0 : autoBringupWithFallback(st);
			if (rc != 0 || alreadyReady) {
				struct qbt_info info;
				qbt_get_info(st->core, &info);
				qbt_transport_power_result(rc == 0, rc < 0 ? -rc : rc, info.firmware, WUJI_BT_OPER_BAUD);
			}
			closeAt = 0ULL;
		} else if (tp == 2U) {
			int rc = powerOffInternal(st, "userland");
			struct qbt_info info;
			qbt_get_info(st->core, &info);
			qbt_transport_power_result(false, rc < 0 ? -rc : rc, info.firmware, WUJI_BT_OPER_BAUD);
			closeAt = 0ULL;
		}

		/* 3. Pump active QcaBluetooth protocol + Skywalk UART.SK transport */
		if (st->powered && !st->stage1Only) {
			corePumpCb(st);
			bool active = qbt_transport_active();
			if (st->scanReplyBy && nowNs(nullptr) >= st->scanReplyBy) {
				/* The WCN7860 can keep acknowledging IBS wakes while all HCI
				 * commands time out. Let the normal fault path drop BT_EN and
				 * the next tty open load firmware, without waiting for CTS to stall. */
				st->scanReplyBy = 0ULL;
				if (active && !st->links.count && recoveriesLeft && st->service && st->clocked && !st->gated &&
				    st->geni.state == QBT_GENI_RUN && (st->tbDiag == 4U || qbt_geni_drained(&st->geni))) {
					--recoveriesLeft;
					struct qbt_stats stats;
					qbt_get_stats(st->core, &stats);
					printf("[tb-bt] scan timeout op=%04x prev_rx=%04x evt=%02x params=%u/%u reports=%u reset=1 left=%u\n",
					       st->scanWatchOp, st->lastRxOp, st->lastRxEvt, st->scanInterval,
					       st->scanWindow, st->scanReports, recoveriesLeft);
					printf("[tb-bt] ibs=%llu/%llu/%llu dma=%llu/%llu busy=%u errors=%llu/%llu malformed=%llu hw=%llu h4=%u/%u\n",
					       st->rxWakeInd, st->rxWakeAck, st->rxSleepInd,
					       st->geni.stats.tx_dma, st->geni.stats.rx_dma, st->geni.tx_busy ? 1U : 0U,
					       st->geni.stats.line_errors, st->geni.stats.dma_errors, stats.malformed,
					       stats.hardware_errors, st->rxH4HdrNeed, st->rxH4Body);
					qbt_fail(st->core, -ETIMEDOUT);
				}
			}
			if (st->service && st->watchOp && checkReplyAt && nowNs(nullptr) >= checkReplyAt) {
				checkReplyAt = 0ULL; /* Expired; keep watchOp for close-time recovery. */
				/* Keep the first slow command visible even after bluetoothd has restarted. */
				if (!slowTx) {
					slowTx = st->watchOp;
					slowRx = st->lastRxOp;
				}
				if (st->watchOp == 0x0C03U && st->clocked && !st->gated &&
				    (st->tbDiag == 4U || !qbt_geni_drained(&st->geni)))
					resetBlocked = true;
			}
			if (active != st->service) {
				st->scanReplyBy = 0ULL;
				if (active) {
					openDma = st->geni.stats.tx_dma;
					openRx = st->hciRxEvents;
					resetBlocked = false;
					st->watchOp = 0U;
				} else if (st->clocked && !st->gated && st->geni.state == QBT_GENI_RUN) {
					/* Sample before qbt_set_service(false) discards unsent host bytes. */
					const uint32_t status = rd32(st->uart.va, 0x40U);
					const uint32_t fifo = rd32(st->uart.va, 0x800U);
					const uint32_t cts = rd32(st->tlmm.va, tlmmPinOff(WUJI_BT_GPIO_CTS) + WUJI_TLMM_PIN_IN_OUT_OFF) & 1U;
					const bool stuck = st->geni.tx_busy || (status & 1U) || fifo;
					/* An empty UART is not proof of HCI health. If neither Reset nor
					 * Read Local Version received a reply, restart at this close. */
					const bool reset = recoveriesLeft && resetBlocked && st->watchOp == 0x1001U &&
					    nowNs(nullptr) >= checkReplyAt && openRx == st->hciRxEvents &&
					    (st->tbDiag == 4U || (stuck && openDma == st->geni.stats.tx_dma));
					if (st->tbDiag >= 2U || reset) {
						printf("[tb-bt] slow=%04x prev_rx=%04x last=%04x/%04x room=%u busy=%u status=%x fifo=%x cts=%u reset=%u\n",
						       slowTx, slowRx, st->lastTxOp, st->lastRxOp, static_cast<unsigned>(qbt_transmit_capacity(st->core)),
						       st->geni.tx_busy ? 1U : 0U, status, fifo, cts, reset ? 1U : 0U);
					}
					if (reset) {
						/* Reuse normal fault shutdown. Next client starts real firmware again. */
						--recoveriesLeft;
						qbt_fail(st->core, -ETIMEDOUT);
					}
				}
				st->service = active;
				wuji_bt_tx_filter_reset_frame(&st->txFilter);
				st->txSpillHead = 0U;
				st->txSpillLen  = 0U;
				qbt_set_service(st->core, active);
				if (active && (st->tbDiag || st->hciLogSession < 3U)) {
					st->hciLogSession++;
					st->hciTxLogCount = 0U;
					st->hciRxLogCount = 0U;
					if (!st->tbDiag)
						IOLog("wuji: bt: session #%u active (uart=%u sk=%u)\r\n",
						      st->hciLogSession, st->baud, WUJI_BT_OPER_BAUD);
				}
				if (st->tbDiag) {
					st->fastPollUntil = 0ULL;
					const auto &s = st->geni.stats;
					printf("[tb-bt] session=%u active=%u uart=%u hci=%u/%u dma=%llu/%llu irq=%llu ack=%llu line_err=%llu\n",
					       st->hciLogSession, active ? 1U : 0U, st->baud, st->txFilter.cmds_seen,
					       st->hciRxEvents, s.tx_dma, s.rx_dma, s.interrupts, st->rxWakeAck, s.line_errors);
				}
				closeAt = active ? 0ULL : (nowNs(nullptr) + 2000000000ULL);
			}
			flushTxSpill(st);
			uint8_t txBuf[512];
			for (unsigned iter = 0U; iter < 8U && st->txSpillLen == 0U; ++iter) {
				size_t room = qbt_transmit_capacity(st->core);
				if (room <= st->txFilter.cmd_len) break;
				size_t avail = room - st->txFilter.cmd_len;
				if (avail > sizeof(txBuf)) avail = sizeof(txBuf);
				uint32_t n = qbt_transport_tx_take(txBuf, static_cast<uint32_t>(avail));
				if (n == 0U) break;
				/* R159: Disable aggressive 2.4 GHz scan clamp when awake so 5/6 GHz Wi-Fi
				 * never starves BLE HID pairing/reconnect; R171 auto-enables LE scan clamp
				 * while screen is OFF (never affects connected ACL/HID/SCO links). */
				const bool screenOff = (__atomic_load_n(&baldur_screen_state, __ATOMIC_ACQUIRE) & 1U) != 0U;
				const bool wifiCoex = screenOff || (st->btCoexClamp && st->tbDiag != 4U &&
				    ((wuji_wcn_power_owners() & WUJI_WCN_OWNER_WLAN) != 0U) &&
				    (__atomic_load_n(&nw_wifi_stats.stage, __ATOMIC_ACQUIRE) >= 4U));
				const uint32_t before = st->txFilter.cmds_seen;
				const int rc = wuji_bt_tx_filter_feed(&st->txFilter, txBuf, n, wifiCoex,
				                                      txFilterEmitCb, txFilterCmdHookCb, st);
				flushTxSpill(st);
				if (!rc && st->txFilter.cmds_seen != before && st->lastTxOp != 0x0C35U) {
					/* Host Number Of Completed Packets has no success event. */
					st->watchOp = st->lastTxOp;
					checkReplyAt = nowNs(nullptr) + 2000000000ULL;
				}
				if (st->tbDiag && (st->hciTxLogCount < 8U || (rc && st->hciTxLogCount < 12U))) {
					++st->hciTxLogCount;
					const uint32_t cmds = st->txFilter.cmds_seen - before;
					printf("[tb-bt] hci-tx bytes=%u cmds=%u last=%04x filter_rc=%d\n",
					       n, cmds, cmds ? st->lastTxOp : 0U, rc);
				}
				if (n < avail) break;
			}
			qbt_step(st->core);

			struct qbt_info info;
			qbt_get_info(st->core, &info);
			if (info.state == 3U || st->geni.state == QBT_GENI_FAILED) {
				int err = (info.state == 3U) ? info.error : st->geni.error;
				logBootFailureTelemetry(st, "runtime fault", err, st->baud, info);
				(void)powerOffInternal(st, "fault");
#if defined(BALDUR_QBT_RUNTIME_FAULT)
				/* A runtime failure belongs to the old tty. BlueTool may already
				 * be waiting on a new power request queued during shutdown. */
				baldur_qbt_runtime_fault(err < 0 ? -err : err);
#else
				qbt_transport_power_result(false, err < 0 ? -err : err, info.firmware, WUJI_BT_OPER_BAUD);
#endif
				closeAt = 0ULL;
			} else if (closeAt != 0ULL && !active && st->bootMode >= WUJI_BT_MODE_STAGE3 &&
			           nowNs(nullptr) >= closeAt) {
				/* Idle auto-close only when BlueTool/bluetoothd owns power lifecycle in Stage 3 */
				closeAt = 0ULL;
			}
		}

		uint64_t dl = (st->powered && !st->stage1Only) ? qbt_deadline(st->core) : UINT64_MAX;
		uint64_t gdl = (st->powered && !st->stage1Only && !st->gated)
		                   ? qbt_geni_deadline(&st->geni) : UINT64_MAX;
		if (gdl < dl) dl = gdl;
		if (st->scanReplyBy && st->scanReplyBy < dl) dl = st->scanReplyBy;
		if (st->service && st->watchOp && checkReplyAt && checkReplyAt < dl) dl = checkReplyAt;
		if (st->service && st->powered && !st->stage1Only) {
			/* Bound a missed completion IRQ without delaying any earlier protocol timer. */
			const uint64_t now = nowNs(nullptr);
			const bool screenOff = (__atomic_load_n(&baldur_screen_state, __ATOMIC_ACQUIRE) & 1U) != 0U;
			const uint64_t idleStep = screenOff ? (st->links.count ? 5000000000ULL : 10000000000ULL)
			                                    : 1000000000ULL;
			const uint64_t step = (st->txSpillLen > 0U) ? 5000000ULL
			                    : (now < st->fastPollUntil ? 10000000ULL : idleStep);
			const uint64_t poll = now + step;
			if (poll < dl) dl = poll;
		}
		if (dl == 0ULL) {
			thread_yield_to_preemption();
			continue;
		}
		waitUntil(st, dl);
	}
}

bool ensureWorkerStarted(WujiBtState *st) {
	if (!st) return false;
	if (__atomic_load_n(&st->workerStarted, __ATOMIC_ACQUIRE)) return true;
	IOLock *l = getCmdLock();
	if (!l) return false;
	IOLockLock(l);
	if (!st->workerStarted) {
		thread_t th = nullptr;
		if (kernel_thread_start(btWorkerThread, st, &th) == KERN_SUCCESS) {
			thread_deallocate(th);
			__atomic_store_n(&st->workerStarted, true, __ATOMIC_RELEASE);
		}
	}
	bool ok = st->workerStarted;
	IOLockUnlock(l);
	return ok;
}

int dispatchCmd(BtReqKind req, uint32_t timeoutMs) {
	WujiBtState *st = getOrAllocState();
	if (!st || !ensureWorkerStarted(st)) return -ENOMEM;

	IOLock *l = getCmdLock();
	if (!l) return -ENOMEM;
	IOLockLock(l);

	uint32_t seq = __atomic_add_fetch(&st->cmdSeq, 1U, __ATOMIC_ACQ_REL);
	__atomic_store_n(&st->cmdReq, static_cast<uint32_t>(req), __ATOMIC_RELEASE);
	wakeWorker(st);

	uint64_t deadline = nowNs(nullptr) + static_cast<uint64_t>(timeoutMs) * 1000000ULL;
	int rc = -ETIMEDOUT;
	while (__atomic_load_n(&st->cmdDoneSeq, __ATOMIC_ACQUIRE) != seq) {
		uint64_t now = nowNs(nullptr);
		if (now >= deadline) {
			rc = -ETIMEDOUT;
			break;
		}
		IOSleep(10);
	}
	if (__atomic_load_n(&st->cmdDoneSeq, __ATOMIC_ACQUIRE) == seq) {
		rc = __atomic_load_n(&st->cmdResult, __ATOMIC_ACQUIRE);
	}

	IOLockUnlock(l);
	return rc;
}

}  // namespace

extern "C" void wuji_bt_init(void) {
	unsigned mode = 0U;
	unsigned legacyBt = 0U;
	(void)PE_parse_boot_argn("wuji-bt", &mode, sizeof(mode));
	(void)PE_parse_boot_argn("bluetooth", &legacyBt, sizeof(legacyBt));
	if (mode == 0U && legacyBt != 0U) {
		mode = WUJI_BT_MODE_STAGE3;
	}
	if (mode == WUJI_BT_MODE_OFF) return;

	if (__atomic_exchange_n(&gBtBootSched, 1U, __ATOMIC_ACQ_REL) != 0U) return;
	WujiBtState *st = getOrAllocState();
	if (!st) return;

	st->bootMode = mode;
	if (mode >= WUJI_BT_MODE_STAGE3) {
		/* Synchronous early publication before launchd evaluates bluetoothd/BlueTool conditions */
		(void)publishDtAndService(st);
	}
	(void)ensureWorkerStarted(st);
}

extern "C" int wuji_bt_stage1_probe(void) {
	return dispatchCmd(kReqStage1, 10000U);
}

extern "C" int wuji_bt_bringup(unsigned mode) {
	if (mode == WUJI_BT_MODE_STAGE1) return wuji_bt_stage1_probe();
	if (mode == WUJI_BT_MODE_STAGE2) return dispatchCmd(kReqStage2, 20000U);
	if (mode >= WUJI_BT_MODE_STAGE3) return dispatchCmd(kReqStage3, 20000U);
	return -EINVAL;
}

extern "C" int wuji_bt_quiesce(const char *reason) {
	(void)reason;
	WujiBtState *st = __atomic_load_n(&gBt, __ATOMIC_ACQUIRE);
	if (!st || !st->workerStarted) return 0;
	return dispatchCmd(kReqOff, 5000U);
}

extern "C" int wuji_bt_scan(void) {
	return dispatchCmd(kReqScan, 10000U);
}

extern "C" size_t wuji_bt_format_status(char *buf, size_t len) {
	if (!buf || len == 0U) return 0U;
	WujiBtState *st = __atomic_load_n(&gBt, __ATOMIC_ACQUIRE);
	if (!st) {
		int r = snprintf(buf, len, "\r\n[wuji-bt] stage=idle owners=0x%x rails=0x%02x\r\n",
		                 wuji_wcn_power_owners(), wuji_wcn_power_rail_mask());
		return (r > 0) ? (static_cast<size_t>(r) < len ? static_cast<size_t>(r) : len - 1U) : 0U;
	}

	struct qbt_info info;
	struct qbt_stats stats;
	memset(&info, 0, sizeof(info));
	memset(&stats, 0, sizeof(stats));
	if (st->core) {
		qbt_get_info(st->core, &info);
		qbt_get_stats(st->core, &stats);
	}

	const uint32_t fails = __atomic_load_n(&st->consecBootFails, __ATOMIC_ACQUIRE);
	const uint64_t latchUntil = __atomic_load_n(&st->faultLatchUntilNs, __ATOMIC_ACQUIRE);
	const uint64_t now = nowNs(nullptr);
	const uint32_t latchRemS = (latchUntil > now)
	    ? static_cast<uint32_t>((latchUntil - now + 999999999ULL) / 1000000000ULL)
	    : 0U;

	int r = snprintf(buf, len,
	    "\r\n[wuji-bt] stage=%s err=%d pwr=%u gate=%u clk=%u baud=%u/%u dfs=%u(%ukHz) "
	    "owners=0x%x rails=0x%02x smmu=%u/%u sw=%u fails=%u latch=%us\r\n"
	    "          edl(prod=0x%x soc=0x%x rom=0x%x patch=0x%x) "
	    "qbt(st=%u fw=%s tx=%llu rx=%llu irq=%llu dma_e=%llu line_e=%llu) lun4=%s(%u)\r\n"
	    "          ibs(tx=%llu/%llu/%llu sup=%llu rx=%llu/%llu/%llu mal=%llu unm=%llu) "
	    "hci(tx=%u rx=%u mask=%u coex=%u last=%04x/%02x disc=%u/%u/%u conns=%u spill=%llu)\r\n",
	    st->lastStage[0] ? st->lastStage : "idle", static_cast<int>(st->lastErr),
	    st->powered ? 1U : 0U, st->gated ? 1U : 0U, st->clocked ? 1U : 0U,
	    st->baud, WUJI_BT_OPER_BAUD, st->dfsEn, st->activeSeHz / 1000U,
	    wuji_wcn_power_owners(), wuji_wcn_power_rail_mask(),
	    st->smmuPlan.slot, st->smmuPlan.bank,
	    st->swCtrlIo & 1U, fails, latchRemS,
	    info.product ? info.product : st->edlVer.product_id,
	    info.soc ? info.soc : st->edlVer.soc_id,
	    info.rom ? info.rom : st->edlVer.rom_ver,
	    info.patch ? info.patch : st->edlVer.patch_ver,
	    info.state, info.firmware[0] ? info.firmware : "-",
	    static_cast<unsigned long long>(stats.tx_bytes),
	    static_cast<unsigned long long>(stats.rx_bytes),
	    static_cast<unsigned long long>(st->geni.stats.interrupts),
	    static_cast<unsigned long long>(st->geni.stats.dma_errors),
	    static_cast<unsigned long long>(st->geni.stats.line_errors),
	    st->btSlot[0] ? st->btSlot : "-", st->fwLoads,
	    static_cast<unsigned long long>(stats.wake_ind),
	    static_cast<unsigned long long>(stats.wake_ack),
	    static_cast<unsigned long long>(stats.sleep_ind),
	    static_cast<unsigned long long>(st->ibsSleepSuppressed),
	    static_cast<unsigned long long>(st->rxWakeInd),
	    static_cast<unsigned long long>(st->rxWakeAck),
	    static_cast<unsigned long long>(st->rxSleepInd),
	    static_cast<unsigned long long>(stats.malformed),
	    static_cast<unsigned long long>(stats.unmatched_events),
	    st->txFilter.cmds_seen, st->hciRxEvents,
	    st->txFilter.le_mask_widens, st->txFilter.coex_clamps,
	    st->lastTxOp, st->lastRxEvt,
	    stats.discovery.inquiry_results,
	    stats.discovery.le_reports,
	    stats.discovery.le_extended_reports,
	    st->links.count,
	    static_cast<unsigned long long>(st->txSpillEvents));
	return (r > 0) ? (static_cast<size_t>(r) < len ? static_cast<size_t>(r) : len - 1U) : 0U;
}

extern "C" size_t wuji_bt_format_scan(char *buf, size_t len) {
	if (!buf || len == 0U) return 0U;
	WujiBtState *st = __atomic_load_n(&gBt, __ATOMIC_ACQUIRE);
	if (!st) return 0U;

	size_t used = 0U;
	int r = snprintf(buf, len, "\r\n[wuji-bt-scan] devices=%u (classic=%u le=%u total=%u)\r\n",
	                 st->scanRing.count, st->scanRing.classic_reports,
	                 st->scanRing.le_reports, st->scanRing.total_reports);
	if (r > 0) used = static_cast<size_t>(r) < len ? static_cast<size_t>(r) : len - 1U;

	for (uint32_t i = 0U; i < st->scanRing.count && used + 64U < len; ++i) {
		const struct wuji_bt_scan_entry &e = st->scanRing.entries[i];
		r = snprintf(buf + used, len - used,
		             "  [%2u] %s %02X:%02X:%02X:%02X:%02X:%02X rssi=%d seen=%u name=%s\r\n",
		             i, e.is_le ? "LE" : "BR",
		             e.bdaddr[0], e.bdaddr[1], e.bdaddr[2],
		             e.bdaddr[3], e.bdaddr[4], e.bdaddr[5],
		             static_cast<int>(e.rssi), e.seen_count,
		             e.name[0] ? e.name : "-");
		if (r <= 0) break;
		size_t add = static_cast<size_t>(r);
		if (used + add >= len) { used = len - 1U; break; }
		used += add;
	}
	return used;
}

extern "C" void wuji_bt_display_power_notify(bool off) {
	WujiBtState *st = __atomic_load_n(&gBt, __ATOMIC_ACQUIRE);
	if (!st || !st->workerStarted) return;
	if (!off) {
		__atomic_store_n(&st->faultLatchUntilNs, 0ULL, __ATOMIC_RELEASE);
		__atomic_store_n(&st->consecBootFails, 0U, __ATOMIC_RELEASE);
		if (st->coldHold) {
			__atomic_store_n(&st->resumeUntil, nowNs(nullptr) + 15000000000ULL, __ATOMIC_RELEASE);
		}
	}
	wakeWorker(st);
}
