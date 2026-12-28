/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Lenovo Legion Y700 Wuji (TB324ZC / SM8850 qcom,canoe v2) WCN7860 (Peach, 17cb:110e)
 * Stage 2 Runtime:
 *   - wuji-wifi=2 (Stage 2a, kernel-only):
 *       1. Read-only UFS LUN 4 GPT + FAT16(LFN) mount of modem_a (fallback modem_b).
 *       2. 0xB0000000..0xB8000000 (128 MiB) Normal-NC DMA arena (page 0 = iMSI sink).
 *       3. DesignWare PCIe0 group-0 iMSI (SPI 141 / INTID 173, level-triggered) +
 *          empty-IRQ storm guard (>= 128) + RP/EP Bus Master enable.
 *       4. Peach 17cb:110e Ath12kWifi bring-up (MHI BHI/SBL/BHIe AMSS -> QMI ->
 *          OTP board_id BDF -> WMI ready stage=4) + kernel-only direct AP scan.
 *   - wuji-wifi=3 (Stage 2b, full iPadOS 27.0.1 24A446):
 *       5. Synchronous /chosen/mac-address-wifi0 + /arm-io/wlan/local-mac-address.
 *       6. org.unixnu.wifi.control kern_control transport for unixnu-wpa_supplicant 2.12.
 *       7. Late-init en0 + IO80211Interface + IO80211APIUserClient (wuji_wifi_net.cpp).
 */
#include <stdarg.h>
#include <stdint.h>
#include <string.h>

#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IORegistryEntry.h>
#include <IOKit/IOService.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSMetaClass.h>
#include <mach/kmod.h>
#include <kern/clock.h>
#include <kern/cpu_data.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <sys/kern_control.h>
#include <sys/kern_control_private.h>
#include <sys/kpi_mbuf.h>

#include "wuji_ufs_fat16.h"
#include "wuji_wifi_dma.h"
#include "wuji_wifi_net.h"
#include "wuji_wifi_stage2.h"

extern "C" {
extern volatile uint32_t baldur_screen_state __attribute__((weak_import));
__attribute__((format(printf, 1, 2))) void wuji_boot_log(const char *fmt, ...);
IOReturn armcpu_spi_attach(uint32_t intid, bool edge, void (*handler)(void *), void *context,
                           uint32_t *readback, uint64_t *router) __attribute__((weak_import));
IOReturn armcpu_spi_mask(uint32_t intid, bool masked) __attribute__((weak_import));
int wuji_ufs_lun4_capacity(uint64_t *blocks_out, uint32_t *block_bytes_out);
int wuji_ufs_lun4_read(uint64_t lba, uint32_t count, void *dst);
bool wuji_wifi_pcie_link_live(uint16_t *lnksta_out, uint8_t *ltssm_out);
}

namespace {

constexpr uint32_t kMaxFwCache = 16U;

struct FwCacheEntry {
	char     path[WUJI_FAT16_MAX_PATH_BYTES];
	uint8_t *data;
	size_t   size;
};

struct ControlClient {
	uint64_t session;
	uint32_t unit;
};

struct Stage2State {
	IOLock *lock;
	IOLock *dmaLock;
	IOLock *fwLock;
	IOLock *ctlLock;

	unsigned mode;
	bool     running;
	bool     stopReq;
	bool     workerDone;
	bool     netStarted;
	bool     netStaticInited;
	bool     macPublished;
	bool     macReady;
	bool     busMasterOn;
	bool     diagLog;
	bool     stormLogged;
	bool     linkLost;

	int      lastErr;
	char     stageStr[24];
	uint8_t  mac[6];
	char     macBin[32];
	size_t   macBinLen;

	wuji_wifi_pcie_handoff handoff;

	/* Read-only UFS LUN 4 FAT16 firmware store */
	wuji_fat16_vol fatVol;
	bool           fatMounted;
	uint64_t       modemFirstLba;
	uint64_t       modemBlocks;
	char           modemSlot[12];
	FwCacheEntry   fwCache[kMaxFwCache];
	uint32_t       fwCacheCount;

	/* 0xB0000000 Normal-NC 128 MiB DMA arena */
	IOMemoryDescriptor   *dmaDesc;
	IOMemoryMap          *dmaMap;
	uint8_t              *dmaVa;
	wuji_wifi_dma_block  *dmaBlocks;
	wuji_wifi_dma_arena   dmaArena;
	bool                  dmaReady;

	/* DesignWare group-0 iMSI (INTID 173) */
	wuji_wifi_imsi    imsi;
	volatile uint32_t wakeFlag;

	/* org.unixnu.wifi.control kern_control (Stage 2b) */
	kern_ctl_ref   ctlRef;
	ControlClient *ctlClient;

	/* Stage 2a direct scan state */
	wuji_wifi_scan_ring scanRing;
	uint32_t            scanCompletions;
	bool                initialScanSent;
};

static Stage2State gS2;

void setStage(const char *name, int err) {
	strlcpy(gS2.stageStr, name ? name : "idle", sizeof(gS2.stageStr));
	gS2.lastErr = err;
}

uint64_t nowNs() {
	uint64_t ns = 0;
	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns;
}

uint64_t bootNs() {
	uint64_t ns = 0;
	absolutetime_to_nanoseconds(mach_continuous_time(), &ns);
	return ns;
}

uint64_t nowMs() {
	return nowNs() / 1000000ULL;
}

/* Clean & invalidate cache lines (used on DMA arena init/alloc for safety across SMMU bypass) */
void cacheCleanInv(const void *ptr, size_t len) {
#if defined(__aarch64__)
	uintptr_t addr = reinterpret_cast<uintptr_t>(ptr) & ~static_cast<uintptr_t>(63U);
	uintptr_t end  = reinterpret_cast<uintptr_t>(ptr) + len;
	__asm__ volatile("dsb sy" ::: "memory");
	for (; addr < end; addr += 64U) {
		__asm__ volatile("dc civac, %0" :: "r"(addr) : "memory");
	}
	__asm__ volatile("dsb sy" ::: "memory");
#else
	(void)ptr;
	(void)len;
#endif
}

inline void dsbSy() {
#if defined(__aarch64__)
	__asm__ volatile("dsb sy" ::: "memory");
#else
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
#endif
}

inline uint32_t mmioRd32(volatile uint8_t *base, uint32_t off) {
	uint32_t v = *reinterpret_cast<volatile uint32_t *>(base + off);
	dsbSy();
	return v;
}

inline void mmioWr32(volatile uint8_t *base, uint32_t off, uint32_t val) {
	dsbSy();
	*reinterpret_cast<volatile uint32_t *>(base + off) = val;
	dsbSy();
}

void ensureLocks() {
	if (!gS2.lock)    gS2.lock    = IOLockAlloc();
	if (!gS2.dmaLock) gS2.dmaLock = IOLockAlloc();
	if (!gS2.fwLock)  gS2.fwLock  = IOLockAlloc();
	if (!gS2.ctlLock) gS2.ctlLock = IOLockAlloc();
}

/* ---- Deterministic MAC Derivation & Device Tree Publication ---- */

void ensureMacDerived() {
	if (gS2.macReady) return;
	wuji_wifi_board_mac(gS2.mac);
	int r = snprintf(gS2.macBin, sizeof(gS2.macBin), "address=%02x%02x%02x%02x%02x%02x\n",
	                 gS2.mac[0], gS2.mac[1], gS2.mac[2], gS2.mac[3], gS2.mac[4], gS2.mac[5]);
	gS2.macBinLen = (r > 0 && static_cast<size_t>(r) < sizeof(gS2.macBin)) ? static_cast<size_t>(r) : 0U;
	gS2.macReady = true;
}

void publishMacToDt() {
	ensureMacDerived();
	if (gS2.macPublished) return;

	if (OSData *macData = OSData::withBytes(gS2.mac, 6U)) {
		if (IORegistryEntry *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane)) {
			chosen->setProperty("mac-address-wifi0", macData);
			chosen->release();
		}
		if (IORegistryEntry *wlan = IORegistryEntry::fromPath("/arm-io/wlan", gIODTPlane)) {
			wlan->setProperty("local-mac-address", macData);
			wlan->release();
		}
		macData->release();
	}
	gS2.macPublished = true;
	wuji_wifi_stage2_logf(6, "wuji: wifi: MAC %02x:%02x:%02x:%02x:%02x:%02x published",
	                      gS2.mac[0], gS2.mac[1], gS2.mac[2], gS2.mac[3], gS2.mac[4], gS2.mac[5]);
}

/* ---- Read-Only UFS LUN 4 modem_a FAT16 Firmware Store ---- */

int lun4BlockReadCb(void *, uint64_t lba, uint32_t count, void *dst) {
	return wuji_ufs_lun4_read(lba, count, dst);
}

int mountModemPartitionLocked(bool quietEnxio = false, int *rawRcOut = nullptr,
                              uint64_t *blksOut = nullptr, uint32_t *bsOut = nullptr) {
	if (gS2.fatMounted) return 0;

	uint64_t lun4Blocks = 0;
	uint32_t lun4BlockBytes = 0;
	int rc = wuji_ufs_lun4_capacity(&lun4Blocks, &lun4BlockBytes);
	if (rawRcOut) *rawRcOut = rc;
	if (blksOut)  *blksOut  = lun4Blocks;
	if (bsOut)    *bsOut    = lun4BlockBytes;
	if (rc != 0 || lun4BlockBytes != WUJI_UFS_BLOCK_BYTES || lun4Blocks < 64ULL) {
		if (!quietEnxio) {
			wuji_wifi_stage2_logf(3, "wuji: wifi: LUN4 capacity failed rc=%d blks=%llu bs=%u",
			                      rc, static_cast<unsigned long long>(lun4Blocks), lun4BlockBytes);
		}
		return -ENXIO;
	}

	static const char *const kSlots[2] = { "modem_a", "modem_b" };
	wuji_gpt_part part{};
	const char *chosenSlot = nullptr;
	for (unsigned i = 0; i < 2U; ++i) {
		int grc = wuji_gpt_find_part(lun4BlockReadCb, nullptr, lun4BlockBytes, lun4Blocks,
		                             kSlots[i], &part);
		if (grc == WUJI_FAT16_OK) {
			chosenSlot = kSlots[i];
			break;
		}
	}
	if (!chosenSlot) {
		wuji_wifi_stage2_logf(3, "wuji: wifi: LUN4 GPT missing modem_a/modem_b");
		return -ENOENT;
	}

	int mrc = wuji_fat16_mount(&gS2.fatVol, lun4BlockReadCb, nullptr, lun4BlockBytes,
	                           part.first_lba, part.num_blocks);
	if (mrc != WUJI_FAT16_OK) {
		wuji_wifi_stage2_logf(3, "wuji: wifi: LUN4 %s FAT16 mount failed rc=%d", chosenSlot, mrc);
		return -EIO;
	}

	gS2.fatMounted    = true;
	gS2.modemFirstLba = part.first_lba;
	gS2.modemBlocks   = part.num_blocks;
	strlcpy(gS2.modemSlot, chosenSlot, sizeof(gS2.modemSlot));
	wuji_wifi_stage2_logf(6, "wuji: wifi: LUN4 %s mounted lba=%llu+%llu (%uB sec, %uB clus)",
	                      gS2.modemSlot, static_cast<unsigned long long>(part.first_lba),
	                      static_cast<unsigned long long>(part.num_blocks),
	                      gS2.fatVol.sector_bytes, gS2.fatVol.cluster_bytes);
	return 0;
}

int loadFwPathLocked(const char *path, const uint8_t **dataOut, size_t *sizeOut) {
	for (uint32_t i = 0U; i < gS2.fwCacheCount; ++i) {
		if (strcmp(gS2.fwCache[i].path, path) == 0) {
			*dataOut = gS2.fwCache[i].data;
			*sizeOut = gS2.fwCache[i].size;
			return 0;
		}
	}
	if (gS2.fwCacheCount >= kMaxFwCache) {
		return -ENOMEM;
	}

	int rc = mountModemPartitionLocked();
	if (rc != 0) return rc;

	size_t fileSize = 0;
	int frc = wuji_fat16_read_file(&gS2.fatVol, path, nullptr, 0U, &fileSize);
	if (frc != WUJI_FAT16_OK) {
		return (frc == WUJI_FAT16_ERR_NOT_FOUND) ? -ENOENT : -EIO;
	}

	uint8_t *buf = static_cast<uint8_t *>(IOMallocData(fileSize));
	if (!buf) {
		return -ENOMEM;
	}
	size_t actual = 0;
	frc = wuji_fat16_read_file(&gS2.fatVol, path, buf, fileSize, &actual);
	if (frc != WUJI_FAT16_OK || actual != fileSize) {
		IOFreeData(buf, fileSize);
		return -EIO;
	}

	FwCacheEntry &ent = gS2.fwCache[gS2.fwCacheCount++];
	strlcpy(ent.path, path, sizeof(ent.path));
	ent.data = buf;
	ent.size = fileSize;
	*dataOut = buf;
	*sizeOut = fileSize;
	wuji_wifi_stage2_logf(6, "wuji: wifi: fw loaded %s (%zu B)", path, fileSize);
	return 0;
}

void freeFwCache() {
	if (gS2.fwLock) IOLockLock(gS2.fwLock);
	for (uint32_t i = 0U; i < gS2.fwCacheCount; ++i) {
		if (gS2.fwCache[i].data && gS2.fwCache[i].size) {
			IOFreeData(gS2.fwCache[i].data, gS2.fwCache[i].size);
		}
		gS2.fwCache[i].data = nullptr;
		gS2.fwCache[i].size = 0U;
	}
	gS2.fwCacheCount = 0U;
	gS2.fatMounted   = false;
	if (gS2.fwLock) IOLockUnlock(gS2.fwLock);
}

/* ---- 0xB0000000 Normal-NC 128 MiB DMA Arena ---- */

int initDmaArena() {
	if (gS2.dmaReady) return 0;

	gS2.dmaDesc = IOMemoryDescriptor::withPhysicalAddress(
	    static_cast<IOPhysicalAddress>(WUJI_WIFI_DMA_BASE_PA),
	    static_cast<IOByteCount>(WUJI_WIFI_DMA_ARENA_BYTES),
	    kIODirectionInOut);
	if (!gS2.dmaDesc) {
		wuji_wifi_stage2_logf(3, "wuji: wifi: DMA descriptor alloc failed");
		return -ENOMEM;
	}
	/* Patch 0016 maps 0xB0000000..0xB8000000 WCOMB as Normal Non-Cacheable (never Device) */
	gS2.dmaMap = gS2.dmaDesc->map(kIOMapWriteCombineCache);
	if (!gS2.dmaMap) {
		gS2.dmaDesc->release();
		gS2.dmaDesc = nullptr;
		wuji_wifi_stage2_logf(3, "wuji: wifi: DMA WCOMB map failed");
		return -ENOMEM;
	}
	gS2.dmaVa = reinterpret_cast<uint8_t *>(gS2.dmaMap->getVirtualAddress());
	gS2.dmaBlocks = static_cast<wuji_wifi_dma_block *>(
	    IOMallocData(sizeof(wuji_wifi_dma_block) * WUJI_WIFI_DMA_MAX_BLOCKS));
	if (!gS2.dmaVa || !gS2.dmaBlocks) {
		if (gS2.dmaBlocks) {
			IOFreeData(gS2.dmaBlocks, sizeof(wuji_wifi_dma_block) * WUJI_WIFI_DMA_MAX_BLOCKS);
			gS2.dmaBlocks = nullptr;
		}
		gS2.dmaMap->release();
		gS2.dmaDesc->release();
		gS2.dmaMap  = nullptr;
		gS2.dmaDesc = nullptr;
		gS2.dmaVa   = nullptr;
		return -ENOMEM;
	}

	memset(&gS2.dmaArena, 0, sizeof(gS2.dmaArena));
	int rc = wuji_wifi_dma_init(&gS2.dmaArena, gS2.dmaVa, WUJI_WIFI_DMA_BASE_PA,
	                            WUJI_WIFI_DMA_ARENA_BYTES, gS2.dmaBlocks,
	                            WUJI_WIFI_DMA_MAX_BLOCKS);
	if (rc != 0) {
		IOFreeData(gS2.dmaBlocks, sizeof(wuji_wifi_dma_block) * WUJI_WIFI_DMA_MAX_BLOCKS);
		gS2.dmaBlocks = nullptr;
		gS2.dmaMap->release();
		gS2.dmaDesc->release();
		gS2.dmaMap  = nullptr;
		gS2.dmaDesc = nullptr;
		gS2.dmaVa   = nullptr;
		return rc;
	}
	cacheCleanInv(gS2.dmaVa, WUJI_WIFI_DMA_MSI_SINK_BYTES);
	IOLockLock(gS2.dmaLock);
	gS2.dmaReady = true;
	IOLockUnlock(gS2.dmaLock);
	wuji_wifi_stage2_logf(6, "wuji: wifi: DMA arena 0x%llx (%u MiB Normal-NC) ready",
	                      static_cast<unsigned long long>(WUJI_WIFI_DMA_BASE_PA),
	                      WUJI_WIFI_DMA_ARENA_BYTES >> 20);
	return 0;
}

void teardownDmaArena() {
	if (!gS2.dmaReady) return;
	if (gS2.dmaLock) IOLockLock(gS2.dmaLock);
	(void)wuji_wifi_dma_stop(&gS2.dmaArena);
	gS2.dmaReady = false;
	if (gS2.dmaLock) IOLockUnlock(gS2.dmaLock);

	if (gS2.dmaBlocks) {
		IOFreeData(gS2.dmaBlocks, sizeof(wuji_wifi_dma_block) * WUJI_WIFI_DMA_MAX_BLOCKS);
		gS2.dmaBlocks = nullptr;
	}
	if (gS2.dmaMap)  { gS2.dmaMap->release();  gS2.dmaMap  = nullptr; }
	if (gS2.dmaDesc) { gS2.dmaDesc->release(); gS2.dmaDesc = nullptr; }
	gS2.dmaVa = nullptr;
}

/* ---- DesignWare Group-0 iMSI Ops (INTID 173) ---- */

uint32_t imsiRd32(void *, uint32_t regOff) {
	return mmioRd32(gS2.handoff.dm_core_va, regOff);
}

void imsiWr32(void *, uint32_t regOff, uint32_t val) {
	mmioWr32(gS2.handoff.dm_core_va, regOff, val);
}

int imsiAttachIrq(void *, uint32_t intid, bool edge, void (*handler)(void *), void *arg) {
	if (!armcpu_spi_attach) return -ENOSYS;
	uint32_t rb = 0;
	uint64_t router = 0;
	IOReturn rc = armcpu_spi_attach(intid, edge, handler, arg, &rb, &router);
	return (rc == kIOReturnSuccess) ? 0 : -EIO;
}

int imsiMaskIrq(void *, uint32_t intid, bool masked) {
	if (!armcpu_spi_mask) return 0;
	IOReturn rc = armcpu_spi_mask(intid, masked);
	return (rc == kIOReturnSuccess) ? 0 : -EIO;
}

void imsiWake(void *) {
	__atomic_store_n(&gS2.wakeFlag, 1U, __ATOMIC_RELEASE);
	thread_wakeup(reinterpret_cast<event_t>(const_cast<uint32_t *>(&gS2.wakeFlag)));
}

void imsiDelayUs(void *, uint32_t us) {
	IODelay(us);
}

void workerSleepMs(unsigned ms) {
	if (ms == 0U) return;
	if (__atomic_exchange_n(&gS2.wakeFlag, 0U, __ATOMIC_ACQ_REL) != 0U) return;
	const event_t ev = reinterpret_cast<event_t>(const_cast<uint32_t *>(&gS2.wakeFlag));
	if (assert_wait_timeout(ev, THREAD_UNINT, ms, NSEC_PER_MSEC) != THREAD_WAITING)
		return;
	if (__atomic_exchange_n(&gS2.wakeFlag, 0U, __ATOMIC_ACQ_REL) != 0U) {
		clear_wait(current_thread(), THREAD_AWAKENED);
		return;
	}
	thread_block(THREAD_CONTINUE_NULL);
}

/* ---- lx_platform & nw_board Callbacks ---- */

void pSleepMs(unsigned int ms) { IOSleep(ms); }
void pBusyDelayUs(unsigned int us) { IODelay(us); }

void pPoll() {
	nw_wifi_irq_mode((gS2.imsi.state == WUJI_IMSI_ARMED &&
	                  !__atomic_load_n(&gS2.imsi.storm_tripped, __ATOMIC_ACQUIRE)) ? 1 : 0);
	uint32_t vecs = wuji_wifi_imsi_take_pending(&gS2.imsi);
	if (vecs != 0U) {
		nw_wifi_irq_pending(vecs);
	}
	/* Keep TX and org.unixnu.wifi.control RPC queues serviced during nested lx_pump() waits. */
	nw_wifi_poll();
}

void pLog(int level, const char *line) {
	if (!line) return;
	if (level <= 4 || gS2.diagLog) {
		wuji_boot_log("[ath12k:%d] %s\r\n", level, line);
	}
}

void pHalt() {
	wuji_wifi_stage2_logf(3, "wuji: wifi: ath12k requested halt");
	gS2.stopReq = true;
}

void *pAlloc(size_t n) {
	if (n == 0U) n = 1U;
	size_t total = n + 16U;
	uint8_t *raw = static_cast<uint8_t *>(IOMallocData(total));
	if (!raw) return nullptr;
	memset(raw, 0, total);
	memcpy(raw, &total, sizeof(total));
	return raw + 16U;
}

void pFree(void *p) {
	if (!p) return;
	uint8_t *raw = static_cast<uint8_t *>(p) - 16U;
	size_t total = 0;
	memcpy(&total, raw, sizeof(total));
	if (total >= 16U) {
		IOFreeData(raw, total);
	}
}

wuji_wifi_dma_arena dmaSnapshot() {
	wuji_wifi_dma_arena d{};
	if (!__atomic_load_n(&gS2.running, __ATOMIC_ACQUIRE) || !gS2.dmaLock) return d;
	IOLockLock(gS2.dmaLock);
	if (gS2.dmaReady) d = gS2.dmaArena;
	IOLockUnlock(gS2.dmaLock);
	return d;
}

void *pDmaAlloc(size_t n, uint64_t *bus) {
	void *cpu = nullptr;
	uint64_t iova = 0ULL;
	IOLockLock(gS2.dmaLock);
	int rc = gS2.dmaReady ? wuji_wifi_dma_alloc(&gS2.dmaArena, n, &cpu, &iova) : -ENXIO;
	IOLockUnlock(gS2.dmaLock);
	if (rc != 0 || !cpu) {
		if (bus) *bus = 0ULL;
		return nullptr;
	}
	dsbSy();
	if (bus) *bus = iova;
	return cpu;
}

void pDmaFree(size_t n, void *p, uint64_t bus) {
	if (!p) return;
	IOLockLock(gS2.dmaLock);
	if (gS2.dmaReady && wuji_wifi_dma_free(&gS2.dmaArena, n, p, bus) != 0)
		++gS2.dmaArena.free_failures;
	IOLockUnlock(gS2.dmaLock);
}

uint64_t pDmaMap(void *p, size_t n, int dir) {
	if (!p) return 0ULL;
	uint64_t iova = 0ULL;
	IOLockLock(gS2.dmaLock);
	int rc = gS2.dmaReady ? wuji_wifi_dma_map(&gS2.dmaArena, p, n, dir, &iova) : -ENXIO;
	IOLockUnlock(gS2.dmaLock);
	if (rc != 0) return 0ULL;
	dsbSy();
	return iova;
}

void pDmaSync(uint64_t bus, size_t n, int) {
	if (bus && n) dsbSy();
}

int pFwGet(const char *name, const uint8_t **data, size_t *size) {
	if (!name || !data || !size) return -EINVAL;
	*data = nullptr;
	*size = 0U;

	/* Synthetic wlan_mac.bin ensures ath12k radio MAC matches en0 & /arm-io/wlan */
	const char *base = name;
	for (const char *p = name; *p != '\0'; ++p) {
		if (*p == '/') base = p + 1;
	}
	if (strcmp(base, "wlan_mac.bin") == 0) {
		ensureMacDerived();
		*data = reinterpret_cast<const uint8_t *>(gS2.macBin);
		*size = gS2.macBinLen;
		return 0;
	}

	char mapped[WUJI_FAT16_MAX_PATH_BYTES];
	if (!wuji_wifi_fw_map_name(name, mapped, sizeof(mapped))) {
		return -ENOENT;
	}

	IOLockLock(gS2.fwLock);
	int rc = loadFwPathLocked(mapped, data, size);
	/* If OTP board_id bdwlan.eXX is absent, fall back transparently to bdwlan.elf */
	if (rc == -ENOENT && strncmp(mapped, "image/peach/bdwlan.e", 20U) == 0 &&
	    strcmp(mapped, "image/peach/bdwlan.elf") != 0) {
		rc = loadFwPathLocked("image/peach/bdwlan.elf", data, size);
	}
	IOLockUnlock(gS2.fwLock);
	return rc;
}

int pCfgRead(int off, int size, uint32_t *val) {
	if (!val || !gS2.handoff.ep_cfg_va) return -EINVAL;
	uint32_t uoff = static_cast<uint32_t>(off);
	if (uoff & 0x80000000U) {
		if (gS2.handoff.ep_pcie_cap == 0U) return -ENODEV;
		uoff = gS2.handoff.ep_pcie_cap + (uoff & 0x7FFFFFFFU);
	}
	if (uoff + static_cast<uint32_t>(size) > 4096U) return -EINVAL;
	uint32_t w = mmioRd32(gS2.handoff.ep_cfg_va, uoff & ~3U);
	uint32_t shift = (uoff & 3U) * 8U;
	switch (size) {
	case 1: *val = (w >> shift) & 0xFFU;   return 0;
	case 2: *val = (w >> shift) & 0xFFFFU; return 0;
	case 4: *val = w;                      return 0;
	default: return -EINVAL;
	}
}

int pCfgWrite(int off, int size, uint32_t val) {
	if (!gS2.handoff.ep_cfg_va) return -EINVAL;
	uint32_t uoff = static_cast<uint32_t>(off);
	if (uoff & 0x80000000U) {
		if (gS2.handoff.ep_pcie_cap == 0U) return -ENODEV;
		uoff = gS2.handoff.ep_pcie_cap + (uoff & 0x7FFFFFFFU);
	}
	if (uoff + static_cast<uint32_t>(size) > 4096U) return -EINVAL;
	uint32_t aligned = uoff & ~3U;
	uint32_t shift   = (uoff & 3U) * 8U;
	if (size == 4 && (uoff & 3U) == 0U) {
		mmioWr32(gS2.handoff.ep_cfg_va, aligned, val);
		return 0;
	}
	uint32_t mask = (size == 1) ? 0xFFU : (size == 2 ? 0xFFFFU : 0U);
	if (mask == 0U) return -EINVAL;
	uint32_t cur = mmioRd32(gS2.handoff.ep_cfg_va, aligned);
	cur = (cur & ~(mask << shift)) | ((val & mask) << shift);
	mmioWr32(gS2.handoff.ep_cfg_va, aligned, cur);
	return 0;
}

int pMsiTarget(uint32_t *lo, uint32_t *hi, uint32_t *data) {
	if (!lo || !hi || !data) return -EINVAL;
	*lo   = static_cast<uint32_t>(WUJI_WIFI_DMA_BASE_PA);
	*hi   = 0U;
	*data = 0U;
	return 0;
}

/* ---- org.unixnu.wifi.control Kernel Control Socket (Stage 2b) ---- */

errno_t ctlStatusToErrno(int status) {
	switch (status) {
	case NW_CONTROL_OK:            return 0;
	case NW_CONTROL_INVALID:       return EINVAL;
	case NW_CONTROL_BUSY:          return EWOULDBLOCK;
	case NW_CONTROL_NOT_READY:     return ENXIO;
	case NW_CONTROL_AUTH_FAILED:   return EACCES;
	case NW_CONTROL_TIMED_OUT:     return ETIMEDOUT;
	case NW_CONTROL_UNSUPPORTED:   return EOPNOTSUPP;
	case NW_CONTROL_NO_MEMORY:     return ENOBUFS;
	case NW_CONTROL_NOT_FOUND:     return ENOENT;
	case NW_CONTROL_STALE:         return ESTALE;
	default:                       return EIO;
	}
}

errno_t ctlConnect(kern_ctl_ref, struct sockaddr_ctl *addr, void **unitinfo) {
	if (!wuji_wifi_ctl_ready(gS2.mode, nw_wifi_stats.stage, gS2.netStarted)) {
		return ENXIO;
	}
	auto *c = static_cast<ControlClient *>(IOMallocData(sizeof(ControlClient)));
	if (!c) return ENOMEM;
	memset(c, 0, sizeof(*c));
	int st = nw_wifi_control_attach(&c->session);
	if (st != NW_CONTROL_OK) {
		IOFreeData(c, sizeof(ControlClient));
		return ctlStatusToErrno(st);
	}
	c->unit = addr->sc_unit;
	IOLockLock(gS2.ctlLock);
	gS2.ctlClient = c;
	IOLockUnlock(gS2.ctlLock);
	*unitinfo = c;
	if (c->session <= 3U || gS2.diagLog) {
		wuji_wifi_stage2_logf(6, "wuji: wifi: control client connected session=%llu unit=%u",
		                      static_cast<unsigned long long>(c->session), c->unit);
	}
	return 0;
}

errno_t ctlDisconnect(kern_ctl_ref, uint32_t, void *unitinfo) {
	if (!unitinfo) return 0;
	auto *c = static_cast<ControlClient *>(unitinfo);
	uint64_t sess = c->session;
	uint32_t unit = c->unit;
	nw_wifi_control_detach(sess);
	IOLockLock(gS2.ctlLock);
	if (gS2.ctlClient == c) gS2.ctlClient = nullptr;
	IOLockUnlock(gS2.ctlLock);
	IOFreeData(c, sizeof(ControlClient));
	if (sess <= 5U || gS2.diagLog) {
		wuji_wifi_stage2_logf(6, "wuji: wifi: control client disconnected session=%llu unit=%u",
		                      static_cast<unsigned long long>(sess), unit);
	}
	return 0;
}

int ctlReadMbuf(void *src, void *dst, size_t len) {
	return mbuf_copydata(static_cast<mbuf_t>(src), 0, len, dst);
}

errno_t ctlReceive(kern_ctl_ref, uint32_t, void *unitinfo, mbuf_t m, int) {
	auto *c = static_cast<ControlClient *>(unitinfo);
	int st = nw_wifi_control_receive(c->session, mbuf_pkthdr_len(m), ctlReadMbuf, m);
	mbuf_freem(m);
	return ctlStatusToErrno(st);
}

void ctlRcvd(kern_ctl_ref, uint32_t, void *unitinfo, int) {
	auto *c = static_cast<ControlClient *>(unitinfo);
	if (c) nw_wifi_control_writable(c->session);
}

errno_t ctlGetOpt(kern_ctl_ref, uint32_t, void *unitinfo, int opt, void *data, size_t *len) {
	if (opt != NW_CONTROL_GET_SESSION) return ENOPROTOOPT;
	if (!len) return EINVAL;
	if (!data || *len < sizeof(uint64_t)) {
		*len = sizeof(uint64_t);
		return EMSGSIZE;
	}
	auto *c = static_cast<ControlClient *>(unitinfo);
	uint64_t sess = c ? c->session : 0ULL;
	memcpy(data, &sess, sizeof(sess));
	*len = sizeof(sess);
	return 0;
}

int ctlSend(void *, uint64_t session, const void *bytes, size_t length) {
	IOLockLock(gS2.ctlLock);
	bool active = gS2.ctlClient && gS2.ctlClient->session == session;
	uint32_t unit = active ? gS2.ctlClient->unit : 0U;
	IOLockUnlock(gS2.ctlLock);
	if (!active || !gS2.ctlRef) return NW_CONTROL_SEND_CLOSED;

	errno_t rc = ctl_enqueuedata(gS2.ctlRef, unit, const_cast<void *>(bytes), length, CTL_DATA_EOR);
	if (rc == 0) return NW_CONTROL_SEND_OK;
	if (rc == ENOBUFS || rc == EWOULDBLOCK) return NW_CONTROL_SEND_AGAIN;
	return NW_CONTROL_SEND_CLOSED;
}

void ctlWake(void *) {
	wuji_wifi_stage2_wake();
}

/*
 * Install the control transport callbacks BEFORE nw_wifi_start() for BOTH
 * Stage 2a and Stage 2b (nw_wifi_control_bind requires transport.send != NULL).
 * The user-visible kern_control socket itself is registered only once
 * nw_wifi_stats.stage >= 4 && en0 is up, preventing supplicant reconnect storms.
 */
int installControlTransport() {
	struct nw_control_transport tr = { nullptr, ctlSend, ctlWake };
	int st = nw_wifi_control_transport_set(&tr);
	if (st != NW_CONTROL_OK) {
		wuji_wifi_stage2_logf(3, "wuji: wifi: control transport set failed: %d", st);
		return -ctlStatusToErrno(st);
	}
	return 0;
}

int registerControlSocket() {
	if (gS2.ctlRef) return 0;
	struct kern_ctl_reg reg;
	memset(&reg, 0, sizeof(reg));
	snprintf(reg.ctl_name, sizeof(reg.ctl_name), "%s", NW_CONTROL_NAME);
	reg.ctl_flags      = CTL_FLAG_PRIVILEGED | CTL_FLAG_REG_EXTENDED;
	reg.ctl_sendsize   = 256U * 1024U;
	reg.ctl_recvsize   = 512U * 1024U;
	reg.ctl_connect    = ctlConnect;
	reg.ctl_disconnect = ctlDisconnect;
	reg.ctl_send       = ctlReceive;
	reg.ctl_getopt     = ctlGetOpt;
	reg.ctl_rcvd       = ctlRcvd;

	errno_t rc = ctl_register(&reg, &gS2.ctlRef);
	if (rc != 0) {
		wuji_wifi_stage2_logf(3, "wuji: wifi: ctl_register(%s) failed: %d", NW_CONTROL_NAME, rc);
		return -rc;
	}
	wuji_wifi_stage2_logf(6, "wuji: wifi: registered control socket %s", NW_CONTROL_NAME);
	return 0;
}

void unregisterControlSocket() {
	if (!gS2.ctlRef) return;
	ctl_deregister(gS2.ctlRef);
	gS2.ctlRef = nullptr;
}

/* ---- Stage 2a Direct Scan Callback ---- */

void stage2aOnScanDone() {
	int count = nw_wifi_bss_count();
	wuji_wifi_scan_ring_reset(&gS2.scanRing);
	struct nw_bss_info bss;
	for (int i = 0; i < count; ++i) {
		if (nw_wifi_bss_get(i, &bss) == 0) {
			wuji_wifi_scan_ring_upsert(&gS2.scanRing, bss.bssid,
			                           bss.ssid, bss.ssid_len,
			                           bss.freq_mhz, bss.signal_dbm,
			                           bss.caps, bss.ie, bss.ie_len);
		}
	}
	gS2.scanCompletions++;
	wuji_wifi_stage2_logf(6, "wuji: wifi: Stage 2a scan #%u complete: %u APs (driver bss=%d)",
	                      gS2.scanCompletions, gS2.scanRing.count, count);

	/* Log top 8 strongest APs directly to boot log for console visibility */
	char summary[640];
	if (wuji_wifi_scan_ring_format(&gS2.scanRing, summary, sizeof(summary), 8U) > 0U) {
		wuji_boot_log("%s", summary);
	}
}

/* ---- Main Wireless Worker Thread ---- */

void stage2Worker(void *, wait_result_t) {
	static const struct lx_platform kPlat = {
		nowMs, pSleepMs, pPoll, pLog, pHalt,
		pAlloc, pFree, pDmaAlloc, pDmaFree, pDmaMap, pDmaSync,
		pFwGet, nowNs, bootNs, pBusyDelayUs,
		_disable_preemption, _enable_preemption,
	};

	struct nw_board board;
	memset(&board, 0, sizeof(board));
	board.bar         = const_cast<uint8_t *>(gS2.handoff.bar0_va);
	board.bar_len     = gS2.handoff.bar0_size;
	board.device_id   = gS2.handoff.device_id;
	board.msi_cap     = gS2.handoff.ep_msi_cap;
	board.irq_base    = 1000;
	board.cfg_read    = pCfgRead;
	board.cfg_write   = pCfgWrite;
	board.msi_target  = pMsiTarget;
	board.map_phys    = nullptr;
	board.diagnostics = gS2.diagLog ? 1U : 0U;

	setStage("s2-fw-mount", -20);
	int rc = 0;
	unsigned wifiPsBoot = 0U;
	unsigned wifiSleepPs = 1U;
	{
		int rawCapRc = 0;
		uint64_t rawBlks = 0;
		uint32_t rawBs = 0;
		uint32_t lun4WaitedMs = 0U;
		bool lun4WaitLogged = false;
		for (;;) {
			IOLockLock(gS2.fwLock);
			rc = mountModemPartitionLocked(true, &rawCapRc, &rawBlks, &rawBs);
			IOLockUnlock(gS2.fwLock);
			uint32_t sleepMs = 0U;
			enum wuji_wifi_wait_action act = wuji_wifi_lun4_wait_step(
			    rc == 0, rc == -ENXIO,
			    __atomic_load_n(&gS2.stopReq, __ATOMIC_ACQUIRE),
			    lun4WaitedMs, WUJI_WIFI_LUN4_WAIT_MAX_MS,
			    WUJI_WIFI_LUN4_WAIT_STEP_MS, &sleepMs);
			if (act == WUJI_WAIT_DONE) {
				if (lun4WaitLogged) {
					wuji_wifi_stage2_logf(6, "wuji: wifi: UFS LUN4 ready after %us",
					                      lun4WaitedMs / 1000U);
				}
				break;
			}
			if (act == WUJI_WAIT_RETRY) {
				if (!lun4WaitLogged) {
					lun4WaitLogged = true;
					setStage("s2-wait-lun4", 0);
					wuji_wifi_stage2_logf(6, "wuji: wifi: waiting for UFS LUN4 (rc=%d, up to %us)...",
					                      rawCapRc, WUJI_WIFI_LUN4_WAIT_MAX_MS / 1000U);
				}
				workerSleepMs(sleepMs);
				lun4WaitedMs += sleepMs;
				continue;
			}
			if (act == WUJI_WAIT_STOPPED) {
				setStage("stopped", 0);
				goto exit_worker;
			}
			if (act == WUJI_WAIT_TIMEOUT) {
				wuji_wifi_stage2_logf(3, "wuji: wifi: LUN4 capacity failed after %us rc=%d blks=%llu bs=%u",
				                      lun4WaitedMs / 1000U, rawCapRc,
				                      static_cast<unsigned long long>(rawBlks), rawBs);
			}
			setStage("s2-fw-fail", rc);
			goto exit_worker;
		}
	}

	setStage("s2-dma", -21);
	rc = initDmaArena();
	if (rc != 0) {
		setStage("s2-dma-fail", rc);
		goto exit_worker;
	}

	setStage("s2-imsi", -22);
	{
		struct wuji_wifi_imsi_ops iops = {
			nullptr, imsiRd32, imsiWr32, imsiAttachIrq, imsiMaskIrq, imsiWake, imsiDelayUs
		};
		rc = wuji_wifi_imsi_prepare(&gS2.imsi, WUJI_WIFI_DMA_BASE_PA, &iops);
		if (rc != 0) {
			wuji_wifi_stage2_logf(3, "wuji: wifi: iMSI prepare INTID %u failed: %d",
			                      WUJI_PCIE0_MSI_INTID, rc);
			setStage("s2-imsi-fail", rc);
			goto exit_worker;
		}
	}

	/* Verify PCIe0 link is still live in L0 before touching EP CFG0 / BAR0 */
	{
		uint16_t lnksta = 0U;
		uint8_t  ltssm  = 0U;
		if (!wuji_wifi_pcie_link_live(&lnksta, &ltssm)) {
			gS2.linkLost = true;
			wuji_wifi_stage2_logf(3, "[wuji-wifi] PCIe0 link lost (ltssm=0x%02x lnk=0x%04x)",
			                      static_cast<unsigned>(ltssm), static_cast<unsigned>(lnksta));
			setStage("s2-link-lost", -ENODEV);
			__atomic_store_n(&gS2.stopReq, true, __ATOMIC_RELEASE);
			goto exit_worker;
		}
	}

	/* Enable RP + EP Bus Master ONLY after SMMU, Normal-NC DMA arena, and iMSI are ready */
	setStage("s2-bm", -23);
	if (gS2.handoff.enable_bus_master) {
		rc = gS2.handoff.enable_bus_master(true);
		if (rc != 0) {
			setStage("s2-bm-fail", rc);
			goto exit_worker;
		}
		gS2.busMasterOn = true;
	}

	rc = wuji_wifi_imsi_arm(&gS2.imsi);
	if (rc != 0) {
		wuji_wifi_stage2_logf(3, "wuji: wifi: iMSI arm failed: %d", rc);
		setStage("s2-imsi-arm", rc);
		goto exit_worker;
	}

	nw_wifi_set_platform(&kPlat);
	(void)installControlTransport();

	if (gS2.mode >= WUJI_WIFI_MODE_STAGE3) {
		publishMacToDt();
	} else {
		static const struct nw_wifi_events kStage2aEvents = {
			stage2aOnScanDone, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr
		};
		nw_wifi_set_events(&kStage2aEvents);
	}

	setStage("s2-ath12k", -24);
	{
		(void)PE_parse_boot_argn("wifi-ps", &wifiPsBoot, sizeof(wifiPsBoot));
		(void)PE_parse_boot_argn("baldur-wifi-sleep-ps", &wifiSleepPs, sizeof(wifiSleepPs));
		nw_wifi_set_ps_default(wifiPsBoot != 0U ? 1 : 0);
	}
	rc = nw_wifi_start(&kPlat, &board);
	if (rc != 0) {
		wuji_wifi_stage2_logf(3, "wuji: wifi: nw_wifi_start failed: %d", rc);
		setStage("s2-start-fail", rc);
		goto exit_worker;
	}
	nw_wifi_irq_mode(gS2.imsi.state == WUJI_IMSI_ARMED ? 1 : 0);
	setStage("s2-booting", 0);

	{
		uint64_t sliceStart      = nowNs();
		uint64_t nextLogMs       = nowMs() + 15000ULL;
		uint64_t nextLinkChkMs   = nowMs() + 2000ULL;
		uint64_t nextAttachMs    = 0;
		uint32_t lastLoggedStage = nw_wifi_stats.stage;
		uint32_t lastLoggedMsi   = 0U;
		uint32_t lastLoggedScans = 0U;
		uint32_t lastLoggedBss   = 0U;
		bool     lastAsleep      = false;
		bool     sleepPsApplied  = false;
		unsigned psAttempts      = 0U;
		uint64_t nextPsMs        = 0ULL;

		while (!__atomic_load_n(&gS2.stopReq, __ATOMIC_ACQUIRE)) {
			uint64_t loopMs = nowMs();
			const bool screenAsleep = (&baldur_screen_state != nullptr) &&
			    ((__atomic_load_n(&baldur_screen_state, __ATOMIC_ACQUIRE) & 1U) != 0U);
			if (nw_wifi_stats.stage >= 4U) {
				const bool edge = screenAsleep != lastAsleep;
				if (edge) {
					lastAsleep = screenAsleep;
					psAttempts = 0U;
					nextPsMs = 0ULL;
				}
				// Run on the existing worker. An edge supersedes any pending retry.
				bool restored = false;
				if (wifiSleepPs && !wifiPsBoot && screenAsleep != sleepPsApplied &&
				    psAttempts < 3U && loopMs >= nextPsMs) {
					const int prc = nw_wifi_set_ps(screenAsleep ? 1 : 0, screenAsleep ? 100 : -1);
					++psAttempts;
					wuji_wifi_stage2_logf(prc ? 4 : 6, "wuji: wifi: screen-%s 802.11 PS %s attempt=%u -> %d",
					                      screenAsleep ? "off" : "on", screenAsleep ? "ON" : "OFF", psAttempts, prc);
					if (!prc) {
						sleepPsApplied = screenAsleep;
						restored = !screenAsleep;
					} else if (nw_wifi_ps_retryable(prc)) {
						nextPsMs = loopMs + (psAttempts == 1U ? 250ULL : 1000ULL);
					} else {
						psAttempts = 3U;
					}
				}
				if (!screenAsleep && (edge || restored) && gS2.netStarted) {
					wuji_wifi_net_kick_keepalive();
				}
			}
			if (loopMs >= nextLinkChkMs) {
				nextLinkChkMs = loopMs + (screenAsleep && nw_wifi_stats.stage >= 4U ? 10000ULL : 2000ULL);
				uint16_t lnksta = 0U;
				uint8_t  ltssm  = 0U;
				if (!wuji_wifi_pcie_link_live(&lnksta, &ltssm)) {
					bool recovered = false;
					for (unsigned retry = 0U; retry < 3U; ++retry) {
						IOSleep(50);
						if (wuji_wifi_pcie_link_live(&lnksta, &ltssm)) {
							recovered = true;
							break;
						}
					}
					if (!recovered) {
						if (!gS2.linkLost) {
							gS2.linkLost = true;
							wuji_wifi_stage2_logf(3, "[wuji-wifi] PCIe0 link lost (ltssm=0x%02x lnk=0x%04x)",
							                      static_cast<unsigned>(ltssm), static_cast<unsigned>(lnksta));
						}
						setStage("s2-link-lost", -ENODEV);
						__atomic_store_n(&gS2.stopReq, true, __ATOMIC_RELEASE);
						break;
					}
				}
			}
			pPoll();
			int busy = nw_wifi_step();
			if (gS2.netStarted) {
				wuji_wifi_net_poll();
			}

			if (nw_wifi_stats.stage >= 4U) {
				if (gS2.mode >= WUJI_WIFI_MODE_STAGE3 && !gS2.netStarted && loopMs >= nextAttachMs) {
					/* Keep servicing the radio while IONetworkingFamily finishes
					 * publishing en0. A missing controller is not a ready interface. */
					if (!nextAttachMs) setStage("S2b-NET", 0);
					nextAttachMs = loopMs + 250ULL;
					gS2.netStaticInited = true;
					if (wuji_wifi_net_start(gS2.mac)) {
						gS2.netStarted = true;
						(void)registerControlSocket();
						IOLog("baldur: wifi: Stage 2b en0 + Apple80211 ready\n");
					}
				} else if (gS2.mode == WUJI_WIFI_MODE_STAGE2 && !gS2.initialScanSent) {
					gS2.initialScanSent = true;
					setStage("S2a-READY", 0);
					struct nw_wifi_status st{};
					nw_wifi_status_get(&st);
					int src = nw_wifi_direct_scan();
					wuji_wifi_stage2_logf(6, "wuji: wifi: Stage 2a WMI ready (ch=%u), initial direct scan -> %d",
					                      st.channels, src);
				}
			}

			if (__atomic_load_n(&gS2.imsi.storm_tripped, __ATOMIC_ACQUIRE) && !gS2.stormLogged) {
				gS2.stormLogged = true;
				wuji_wifi_stage2_logf(3, "wuji: wifi: iMSI empty-IRQ storm guard tripped (>= %u); falling back to polling",
				                      WUJI_IMSI_EMPTY_STORM_LIMIT);
				nw_wifi_irq_mode(0);
			}

			if (!busy) {
				if (gS2.imsi.state == WUJI_IMSI_ARMED &&
				    !__atomic_load_n(&gS2.imsi.storm_tripped, __ATOMIC_ACQUIRE)) {
					const unsigned maxWait = (screenAsleep && nw_wifi_stats.stage >= 4U) ? 5000U : 1000U;
					unsigned w = nw_wifi_wait_ms(maxWait);
					if (w > 0U) workerSleepMs(w);
				} else {
					IOSleep(1);
				}
			}
			if (nowNs() - sliceStart >= 2000000ULL) {
				thread_yield_to_preemption();
				sliceStart = nowNs();
			}

			uint64_t curMs = nowMs();
			const uint32_t msiCount = __atomic_load_n(&gS2.imsi.irq_count, __ATOMIC_RELAXED);
			const uint32_t msiSeen  = __atomic_load_n(&gS2.imsi.seen_bits, __ATOMIC_RELAXED);
			bool stageChanged = (nw_wifi_stats.stage != lastLoggedStage);
			bool statsChanged = (msiCount != lastLoggedMsi ||
			                     nw_wifi_stats.scans != lastLoggedScans ||
			                     nw_wifi_stats.bss_seen != lastLoggedBss);
			if (stageChanged || (curMs >= nextLogMs && (statsChanged || lastLoggedMsi == 0U || gS2.diagLog))) {
				lastLoggedStage = nw_wifi_stats.stage;
				lastLoggedMsi   = msiCount;
				lastLoggedScans = nw_wifi_stats.scans;
				lastLoggedBss   = nw_wifi_stats.bss_seen;
				nextLogMs       = curMs + (nw_wifi_stats.stage < 4U ? 30000ULL : 120000ULL);
				const auto d = dmaSnapshot();
				nw_buffer_stats b{};
				nw_wifi_buffer_stats_get(&b);
				wuji_wifi_stage2_logf(6,
				    "wuji: wifi: stage=%u err=%d msi=%u seen=0x%08x scans=%u bss=%u dma=%u/%uKiB peak=%uKiB",
				    nw_wifi_stats.stage, nw_wifi_stats.last_err,
				    msiCount, msiSeen, nw_wifi_stats.scans, nw_wifi_stats.bss_seen,
				    d.used_bytes >> 10, d.arena_bytes >> 10, d.peak_bytes >> 10);
				wuji_wifi_stage2_logf(6,
				    "wuji: wifi: live=%u blocks=%u/%u oom=%llu badfree=%llu buf_fail=%llu cached=%llu",
				    d.live_allocs, d.block_count, d.capacity,
				    static_cast<unsigned long long>(d.alloc_failures),
				    static_cast<unsigned long long>(d.free_failures),
				    static_cast<unsigned long long>(b.allocation_failures),
				    static_cast<unsigned long long>(b.pool_cached_blocks));
			}
		}
	}

	if (gS2.netStarted) {
		wuji_wifi_net_stop();
		gS2.netStarted = false;
	}
	if (!gS2.linkLost) {
		uint16_t lnksta = 0U;
		uint8_t  ltssm  = 0U;
		if (!wuji_wifi_pcie_link_live(&lnksta, &ltssm)) {
			gS2.linkLost = true;
			wuji_wifi_stage2_logf(3, "[wuji-wifi] PCIe0 link lost (ltssm=0x%02x lnk=0x%04x)",
			                      static_cast<unsigned>(ltssm), static_cast<unsigned>(lnksta));
			setStage("s2-link-lost", -ENODEV);
		}
	}
	if (!gS2.linkLost) {
		nw_wifi_stop();
		setStage("stopped", 0);
	}

exit_worker:
	unregisterControlSocket();
	if (gS2.busMasterOn && gS2.handoff.enable_bus_master) {
		(void)gS2.handoff.enable_bus_master(false);
		gS2.busMasterOn = false;
	}
	(void)wuji_wifi_imsi_stop(&gS2.imsi);
	teardownDmaArena();
	freeFwCache();
	__atomic_store_n(&gS2.running, false, __ATOMIC_RELEASE);
	__atomic_store_n(&gS2.workerDone, true, __ATOMIC_RELEASE);
	thread_terminate(current_thread());
}

}  // namespace

extern "C" {

void wuji_wifi_stage2_logf(int level, const char *fmt, ...) {
	if (level > 6 && !gS2.diagLog) return;
	char buf[224];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	wuji_boot_log("%s\r\n", buf);
}

void wuji_wifi_stage2_wake(void) {
	imsiWake(nullptr);
}

void wuji_wifi_board_mac(uint8_t out[6]) {
	uint8_t seed[32];
	size_t seedLen = 0;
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
	wuji_wifi_derive_mac(seed, seedLen, out);
}

void wuji_wifi_stage2_publish_mac_early(void) {
	ensureLocks();
	publishMacToDt();
}

int wuji_wifi_stage2_start(unsigned mode, const struct wuji_wifi_pcie_handoff *handoff) {
	if (mode < WUJI_WIFI_MODE_STAGE2 || !handoff || !handoff->dm_core_va ||
	    !handoff->ep_cfg_va || !handoff->bar0_va || handoff->bar0_size == 0U) {
		return -EINVAL;
	}
	ensureLocks();
	if (!gS2.lock || !gS2.dmaLock || !gS2.fwLock || !gS2.ctlLock)
		return -ENOMEM;
	IOLockLock(gS2.lock);
	if (__atomic_load_n(&gS2.running, __ATOMIC_ACQUIRE)) {
		IOLockUnlock(gS2.lock);
		return 0;
	}

	uint32_t logWifi = 0U;
	PE_parse_boot_argn("log-wifi", &logWifi, sizeof(logWifi));

	gS2.mode            = mode;
	gS2.handoff         = *handoff;
	gS2.diagLog         = logWifi != 0U;
	gS2.stormLogged     = false;
	gS2.linkLost        = false;
	gS2.initialScanSent = false;
	gS2.scanCompletions = 0U;
	wuji_wifi_scan_ring_reset(&gS2.scanRing);
	__atomic_store_n(&gS2.stopReq, false, __ATOMIC_RELEASE);
	__atomic_store_n(&gS2.workerDone, false, __ATOMIC_RELEASE);
	__atomic_store_n(&gS2.running, true, __ATOMIC_RELEASE);
	setStage("s2-starting", 0);

	thread_t th = nullptr;
	kern_return_t kr = kernel_thread_start(stage2Worker, nullptr, &th);
	if (kr != KERN_SUCCESS) {
		__atomic_store_n(&gS2.running, false, __ATOMIC_RELEASE);
		__atomic_store_n(&gS2.workerDone, true, __ATOMIC_RELEASE);
		setStage("s2-thread-fail", -ENOMEM);
		IOLockUnlock(gS2.lock);
		return -ENOMEM;
	}
	thread_deallocate(th);
	IOLockUnlock(gS2.lock);
	return 0;
}

void wuji_wifi_stage2_stop(const char *reason) {
	ensureLocks();
	if (!gS2.lock) return;
	IOLockLock(gS2.lock);
	if (!__atomic_load_n(&gS2.running, __ATOMIC_ACQUIRE)) {
		IOLockUnlock(gS2.lock);
		return;
	}
	wuji_wifi_stage2_logf(6, "wuji: wifi: Stage 2 stopping (%s)", reason ? reason : "stop");
	__atomic_store_n(&gS2.stopReq, true, __ATOMIC_RELEASE);
	wuji_wifi_stage2_wake();
	IOLockUnlock(gS2.lock);

	for (unsigned waited = 0U; waited < 5000U; waited += 10U) {
		if (__atomic_load_n(&gS2.workerDone, __ATOMIC_ACQUIRE)) break;
		IOSleep(10);
	}
}

int wuji_wifi_stage2_scan(void) {
	uint16_t lnksta = 0U;
	uint8_t  ltssm  = 0U;
	if (!wuji_wifi_pcie_link_live(&lnksta, &ltssm)) {
		wuji_wifi_stage2_logf(3, "[wuji-wifi] scan blocked: PCIe0 link down (ltssm=0x%02x lnk=0x%04x)",
		                      static_cast<unsigned>(ltssm), static_cast<unsigned>(lnksta));
		return -ENODEV;
	}
	if (!__atomic_load_n(&gS2.running, __ATOMIC_ACQUIRE)) {
		return -ENODEV;
	}
	if (nw_wifi_stats.stage < 4U) {
		return -EAGAIN;
	}
	int rc = (gS2.mode == WUJI_WIFI_MODE_STAGE2) ? nw_wifi_direct_scan()
	                                             : nw_wifi_scan(nullptr, 0U);
	if (rc == 0) {
		wuji_wifi_stage2_wake();
	}
	return rc;
}

void wuji_wifi_display_power_notify(bool off) {
	(void)off;
	if (__atomic_load_n(&gS2.running, __ATOMIC_ACQUIRE)) {
		wuji_wifi_stage2_wake();
	}
}

size_t wuji_wifi_stage2_format_status(char *buf, size_t len) {
	if (!buf || len == 0U) return 0U;
	struct nw_control_stats cs;
	memset(&cs, 0, sizeof(cs));
	if (gS2.mode >= WUJI_WIFI_MODE_STAGE3 && __atomic_load_n(&gS2.running, __ATOMIC_ACQUIRE)) {
		nw_wifi_control_stats_get(&cs);
	}
	const char *st = gS2.stageStr[0] ? gS2.stageStr : "idle";
	const auto d = dmaSnapshot();
	int r = snprintf(buf, len,
	    "\r\n[wuji-wifi-s2] m=%u st=%s err=%d nw=%u(%d) msi=%u(e=%u,s=%u,0x%x) "
	    "lun4=%s(%u) dma=%u/%uK peak=%uK sc=%u bss=%u ctl=%llu(%llu/%llu)\r\n",
	    gS2.mode, st, gS2.lastErr, nw_wifi_stats.stage, nw_wifi_stats.last_err,
	    __atomic_load_n(&gS2.imsi.irq_count, __ATOMIC_RELAXED),
	    __atomic_load_n(&gS2.imsi.empty_count, __ATOMIC_RELAXED),
	    __atomic_load_n(&gS2.imsi.storm_tripped, __ATOMIC_ACQUIRE),
	    __atomic_load_n(&gS2.imsi.seen_bits, __ATOMIC_RELAXED),
	    gS2.fatMounted ? gS2.modemSlot : "none", gS2.fwCacheCount,
	    d.used_bytes >> 10, d.arena_bytes >> 10, d.peak_bytes >> 10,
	    nw_wifi_stats.scans, nw_wifi_stats.bss_seen,
	    static_cast<unsigned long long>(cs.active_session),
	    static_cast<unsigned long long>(cs.connections),
	    static_cast<unsigned long long>(cs.disconnections));
	return (r > 0) ? (static_cast<size_t>(r) < len ? static_cast<size_t>(r) : len - 1U) : 0U;
}

size_t wuji_wifi_stage2_format_scan(char *buf, size_t len) {
	if (!buf || len == 0U) return 0U;
	if (!__atomic_load_n(&gS2.running, __ATOMIC_ACQUIRE)) {
		int r = snprintf(buf, len, "\r\n[wuji-wifi] Stage 2 not running (use 'wifi 2' or 'wifi 3')\r\n");
		return (r > 0) ? (static_cast<size_t>(r) < len ? static_cast<size_t>(r) : len - 1U) : 0U;
	}
	/* Refresh ring from driver snapshot if new BSSs arrived in Stage 2b */
	int count = nw_wifi_bss_count();
	if (count > 0 && gS2.scanRing.count == 0U) {
		struct nw_bss_info bss;
		for (int i = 0; i < count; ++i) {
			if (nw_wifi_bss_get(i, &bss) == 0) {
				wuji_wifi_scan_ring_upsert(&gS2.scanRing, bss.bssid,
				                           bss.ssid, bss.ssid_len,
				                           bss.freq_mhz, bss.signal_dbm,
				                           bss.caps, bss.ie, bss.ie_len);
			}
		}
	}
	return wuji_wifi_scan_ring_format(&gS2.scanRing, buf, len, 24U);
}

}  // extern "C"
