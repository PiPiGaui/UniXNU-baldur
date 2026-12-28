/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Lenovo Legion Tab Y700 Gen 5 (TB323FU / baldur, SM8850P / Kaanapali)
 * CAMSS + CCI0/CCI2 + CSIPHY2/3 + CSID_LITE0/1 + VFE_LITE0/1 Hardware Driver:
 *   - Rear:  Samsung S5KJNS (0x38EE, CCI0 M0 @ 0x56, CSIPHY3, GRBG RAW10,
 *            GT9764 VCM @ 0x0C, PMH0110_I gpio11 RST, PMK8850 gpio1 19.2 MHz MCLK)
 *   - Front: GalaxyCore GC08A8 (0x08A8, CCI2 M1 @ 0x31, CSIPHY2, RGGB RAW10,
 *            PMH0110_I gpio12 RST, PMK8850 gpio8 19.2 MHz MCLK)
 */
#include <stdint.h>
#include <string.h>

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOService.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <mach/mach_time.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <sys/sysctl.h>

#include "../BaldurHardware.h"
#include "../BaldurPlatformIpc/BaldurPlatformIpc.h"
#include "../BaldurDpuDisplay/BaldurDpuProto.h"
#include "BaldurCamClock.h"
#include "BaldurCamFrame.h"
#include "BaldurCamRaw.h"
#include "BaldurCamera.h"
#include "BaldurGc08a8.h"
#include "BaldurS5kjns.h"
#include "QcomCamCci.h"
#include "QcomCamIsp.h"

namespace {

/* SPMI v8 PPIDs verified from baldur-camera.dtsi + BaldurHardware.h:
 *   - PMK8850 (SID 0) GPIO peripheral base is 0xB8 (gpio3 sleep clk = 0x0BA).
 *   - PMH0110_I (SID 8) GPIO peripheral base is 0x88. */
constexpr uint32_t kPmkGpio1Ppid   = 0x0B8U; /* Rear MCLK (PMK8850@0 gpio1, func2) */
constexpr uint32_t kPmkGpio8Ppid   = 0x0BFU; /* Front MCLK (PMK8850@0 gpio8, func2) */
constexpr uint32_t kPmhIGpio11Ppid = 0x892U; /* Rear RST (PMH0110_I@8 gpio11, active-low) */
constexpr uint32_t kPmhIGpio12Ppid = 0x893U; /* Front RST (PMH0110_I@8 gpio12, active-low) */

/* Sensor native RAW10 capture geometry (tb323fu-linux patch 0045) */
constexpr uint32_t kRearRawW  = 4080U;
constexpr uint32_t kRearRawH  = 3072U;
constexpr uint32_t kFrontRawW = 3264U;
constexpr uint32_t kFrontRawH = 2448U;

enum RegionId : uint32_t {
	kRegCci0 = 0U,
	kRegCci2 = 1U,
	kRegCsiphy2 = 2U,
	kRegCsiphy3 = 3U,
	kRegCsid0 = 4U,
	kRegCsid1 = 5U,
	kRegVfe0 = 6U,
	kRegVfe1 = 7U,
	kRegCamCc = 8U,
	kRegTop = 9U,
	kRegCount = 10U,
};

struct MmioWin {
	IOMemoryMap      *map = nullptr;
	volatile uint8_t *va  = nullptr;
};

struct CamState {
	IOLock  *lock = nullptr;
	MmioWin  wins[kRegCount];
	QcomCamOps ops = {};
	bool     mapped = false;
	bool     probed[BALDUR_CAM_COUNT] = {};
	uint16_t chipId[BALDUR_CAM_COUNT] = {};
	bool     streaming[BALDUR_CAM_COUNT] = {};
	uint32_t frames[BALDUR_CAM_COUNT] = {};
	bool     vcmOk = false;

	IOBufferMemoryDescriptor *rawBuf[BALDUR_CAM_COUNT] = {};
	uint64_t rawPa[BALDUR_CAM_COUNT] = {};
	uint8_t *rawVa[BALDUR_CAM_COUNT] = {};
	uint32_t rawStride[BALDUR_CAM_COUNT] = {};
};

CamState *volatile gCam = nullptr;
volatile uint32_t gCamStarted = 0U;

uint32_t camRd32(void *ctx, uint32_t regId, uint32_t off)
{
	CamState *st = static_cast<CamState *>(ctx);
	if (!st || regId >= kRegCount || !st->wins[regId].va) return 0U;
	uint32_t v = *reinterpret_cast<volatile const uint32_t *>(st->wins[regId].va + off);
	__asm__ volatile("dsb ld" ::: "memory");
	return v;
}

void camWr32(void *ctx, uint32_t regId, uint32_t off, uint32_t val)
{
	CamState *st = static_cast<CamState *>(ctx);
	if (!st || regId >= kRegCount || !st->wins[regId].va) return;
	*reinterpret_cast<volatile uint32_t *>(st->wins[regId].va + off) = val;
	__asm__ volatile("dsb sy" ::: "memory");
}

void camUdelay(void *, uint32_t us)
{
	if (us >= 2000U) IOSleep(us / 1000U);
	else if (us > 0U) IODelay(us);
}

bool mapWin(MmioWin &w, uint64_t pa, uint64_t sz)
{
	if (w.va) return true;
	IODeviceMemory *m = IODeviceMemory::withRange(pa, sz);
	w.map = m ? m->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
	if (m) m->release();
	w.va = w.map ? reinterpret_cast<volatile uint8_t *>(w.map->getVirtualAddress()) : nullptr;
	return w.va != nullptr;
}

bool mapAll(CamState *st)
{
	if (st->mapped) return true;
	bool ok =
	    mapWin(st->wins[kRegCci0],    BALDUR_CAMSS_CCI0_PA,       BALDUR_CAMSS_CCI0_SIZE) &&
	    mapWin(st->wins[kRegCci2],    BALDUR_CAMSS_CCI2_PA,       BALDUR_CAMSS_CCI2_SIZE) &&
	    mapWin(st->wins[kRegCsiphy2], BALDUR_CAMSS_CSIPHY2_PA,    0x2000ULL) &&
	    mapWin(st->wins[kRegCsiphy3], BALDUR_CAMSS_CSIPHY3_PA,    0x2000ULL) &&
	    mapWin(st->wins[kRegCsid0],   BALDUR_CAMSS_CSID_LITE0_PA, 0x4000ULL) &&
	    mapWin(st->wins[kRegCsid1],   BALDUR_CAMSS_CSID_LITE1_PA, 0x4000ULL) &&
	    mapWin(st->wins[kRegVfe0],    BALDUR_CAMSS_VFE_LITE0_PA,  0x4000ULL) &&
	    mapWin(st->wins[kRegVfe1],    BALDUR_CAMSS_VFE_LITE1_PA,  0x4000ULL) &&
	    mapWin(st->wins[kRegCamCc],   BALDUR_CAMCC_PA,            BALDUR_CAMCC_SIZE) &&
	    mapWin(st->wins[kRegTop],     BALDUR_CAMSS_TOP_PA,        0x4000ULL);
	if (ok) {
		st->ops = { st, camRd32, camWr32, camUdelay };
		st->mapped = true;
	}
	return ok;
}

void powerSensor(bool rear, bool on)
{
	/* Enable/disable sensor rails (C11A_E0 divclk1) + PMK8850 MCLK func2 (3) + PMH0110_I RST. */
	(void)baldur_rpmh_vote_camera_rails(rear, on);
	if (on) {
		(void)baldur_spmi_config_gpio_ex(0U, rear ? kPmkGpio1Ppid : kPmkGpio8Ppid, 0U, BALDUR_SPMI_GPIO_FUNC2, true);
		(void)baldur_spmi_config_gpio_ex(0U, rear ? kPmhIGpio11Ppid : kPmhIGpio12Ppid, 0U, 0x00U, true);
		IOSleep(2);
		(void)baldur_spmi_config_gpio_ex(0U, rear ? kPmhIGpio11Ppid : kPmhIGpio12Ppid, 0U, 0x80U, true);
		IOSleep(5);
	} else {
		(void)baldur_spmi_config_gpio_ex(0U, rear ? kPmhIGpio11Ppid : kPmhIGpio12Ppid, 0U, 0x00U, false);
		(void)baldur_spmi_config_gpio_ex(0U, rear ? kPmkGpio1Ppid : kPmkGpio8Ppid, 0U, 0x00U, false);
	}
}

bool camCciClocksAllowed(void)
{
	uint32_t unsafeCci = 0U;
	(void)PE_parse_boot_argn("cam-unsafe-cci", &unsafeCci, sizeof(unsafeCci));
	return unsafeCci != 0U;
}

bool probeSensor(CamState *st, uint32_t camIdx)
{
	const bool rear = (camIdx == BALDUR_CAM_REAR);
	if (!camCciClocksAllowed()) {
		baldur_boot_log("BALDUR-CAM: %s probe skipped (CAMCC TITAN_TOP/CCI clock driver not active; set cam-unsafe-cci=1 for lab override)\n",
		                rear ? "rear(S5KJNS)" : "front(GC08A8)");
		return false;
	}
	const uint32_t regId  = rear ? kRegCci0 : kRegCci2;
	const uint32_t master = rear ? BALDUR_CAM_REAR_CCI_MASTER : BALDUR_CAM_FRONT_CCI_MASTER;
	const uint8_t  addr7  = rear ? BALDUR_CAM_REAR_I2C_ADDR : BALDUR_CAM_FRONT_I2C_ADDR;
	const uint16_t idReg  = rear ? BALDUR_CAM_REAR_CHIP_ID_REG : BALDUR_CAM_FRONT_CHIP_ID_REG;
	const uint16_t wantId = rear ? BALDUR_CAM_REAR_CHIP_ID : BALDUR_CAM_FRONT_CHIP_ID;

	powerSensor(rear, true);
	if (!qcom_cam_cci_reset_init(&st->ops, regId, 0, QCOM_CAM_CCI_FAST)) {
		powerSensor(rear, false);
		return false;
	}
	uint8_t rx[2] = { 0, 0 };
	uint32_t rc = qcom_cam_cci_read_reg(&st->ops, regId, master, addr7, idReg, 2U, rx, 2U);
	uint16_t got = (uint16_t)(((uint16_t)rx[0] << 8) | rx[1]);
	if (rear) got = baldur_s5kjns_id(got);
	st->chipId[camIdx] = got;

	if (rc == 0U && got == wantId) {
		st->probed[camIdx] = true;
		if (rear) {
			/* Check GT9764 control register access. No reliable INFO register. */
			uint8_t vcmCtrl = 0U;
			if (qcom_cam_cci_read_reg(&st->ops, kRegCci0, 0U, BALDUR_CAM_REAR_VCM_ADDR,
			                          0x02U, 1U, &vcmCtrl, 1U) == 0U) {
				st->vcmOk = true;
			}
		}
	}
	powerSensor(rear, false);
	baldur_boot_log("BALDUR-CAM: %s probe rc=0x%x id=0x%04x (want 0x%04x) ok=%d vcm=%d\n",
	                rear ? "rear(S5KJNS)" : "front(GC08A8)", rc, got, wantId,
	                st->probed[camIdx] ? 1 : 0, rear ? (st->vcmOk ? 1 : 0) : 0);
	return st->probed[camIdx];
}

void writeSensorTable(CamState *st, uint32_t regId, uint32_t master, uint8_t addr7,
                      const struct BaldurCamReg *tbl, size_t n)
{
	for (size_t i = 0; i < n; ++i) {
		(void)qcom_cam_cci_write_reg(&st->ops, regId, master, addr7,
		                             tbl[i].reg, tbl[i].val, tbl[i].width);
	}
}

void camProbeThread(void *arg, wait_result_t)
{
	CamState *st = static_cast<CamState *>(arg);
	IOSleep(3500);
	IOLockLock(st->lock);
	if (mapAll(st)) {
		(void)probeSensor(st, BALDUR_CAM_REAR);
		(void)probeSensor(st, BALDUR_CAM_FRONT);
	}
	IOLockUnlock(st->lock);

	/* Launch macOS 27.3 pure-kernel Virtual UVC 1.1 controller */
	baldur_virtual_uvc_start();
	thread_terminate(current_thread());
}

static char gCamPhase0Report[768] = "";
static char gCamPhase1Status[1152] = "phase1=idle";
static IOLock *gCamPhase1Lock = nullptr;

IOLock *getCamLock(IOLock **slot)
{
	IOLock *l = __atomic_load_n(slot, __ATOMIC_ACQUIRE);
	if (l) return l;
	IOLock *cand = IOLockAlloc();
	if (!cand) return nullptr;
	if (!__atomic_compare_exchange_n(slot, &l, cand, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
		IOLockFree(cand);
		return l;
	}
	return cand;
}

struct Phase1Mmio {
	MmioWin gcc;
	MmioWin camcc;
	MmioWin cci;
};

void unmapWin(MmioWin &w)
{
	if (w.map) w.map->release();
	w.map = nullptr;
	w.va  = nullptr;
}

uint32_t p1GccRd32(void *ctx, uint32_t off)
{
	Phase1Mmio *m = static_cast<Phase1Mmio *>(ctx);
	uint32_t v = *reinterpret_cast<volatile const uint32_t *>(m->gcc.va + off);
	__asm__ volatile("dsb ld" ::: "memory");
	return v;
}

void p1GccWr32(void *ctx, uint32_t off, uint32_t val)
{
	Phase1Mmio *m = static_cast<Phase1Mmio *>(ctx);
	__asm__ volatile("dsb st" ::: "memory");
	*reinterpret_cast<volatile uint32_t *>(m->gcc.va + off) = val;
	__asm__ volatile("dsb sy" ::: "memory");
}

uint32_t p1CamccRd32(void *ctx, uint32_t off)
{
	Phase1Mmio *m = static_cast<Phase1Mmio *>(ctx);
	uint32_t v = *reinterpret_cast<volatile const uint32_t *>(m->camcc.va + off);
	__asm__ volatile("dsb ld" ::: "memory");
	return v;
}

void p1CamccWr32(void *ctx, uint32_t off, uint32_t val)
{
	Phase1Mmio *m = static_cast<Phase1Mmio *>(ctx);
	__asm__ volatile("dsb st" ::: "memory");
	*reinterpret_cast<volatile uint32_t *>(m->camcc.va + off) = val;
	__asm__ volatile("dsb sy" ::: "memory");
}

uint32_t p1CciRd32(void *ctx, uint32_t, uint32_t off)
{
	Phase1Mmio *m = static_cast<Phase1Mmio *>(ctx);
	uint32_t v = *reinterpret_cast<volatile const uint32_t *>(m->cci.va + off);
	__asm__ volatile("dsb ld" ::: "memory");
	return v;
}

void p1CciWr32(void *ctx, uint32_t, uint32_t off, uint32_t val)
{
	Phase1Mmio *m = static_cast<Phase1Mmio *>(ctx);
	__asm__ volatile("dsb st" ::: "memory");
	*reinterpret_cast<volatile uint32_t *>(m->cci.va + off) = val;
	__asm__ volatile("dsb sy" ::: "memory");
}

void camPhase0CensusThread(void *, wait_result_t)
{
	IOSleep(2000);
	char buf[768] = {};
	(void)baldur_cam_run_phase0_census(buf, sizeof(buf));
	thread_terminate(current_thread());
}

struct CamReceiver {
	MmioWin phy, csid, vfe;
	uint32_t phyRev, csidRev, vfeRev, reset;
};

static uint32_t rxRead(const MmioWin &w, uint32_t off)
{
	uint32_t val = *reinterpret_cast<volatile const uint32_t *>(w.va + off);
	__asm__ volatile("dsb ld" ::: "memory");
	return val;
}

static void rxWrite(const MmioWin &w, uint32_t off, uint32_t val)
{
	*reinterpret_cast<volatile uint32_t *>(w.va + off) = val;
	__asm__ volatile("dsb sy" ::: "memory");
}

static bool csidReset(CamReceiver &r)
{
	const uint32_t mask = rxRead(r.csid, 0x184);
	const uint32_t cfg = rxRead(r.csid, 0x108);
	if (mask == UINT32_MAX || cfg == UINT32_MAX) return false;
	rxWrite(r.csid, 0x188, 1U);
	rxWrite(r.csid, 0x110, 1U);
	if (rxRead(r.csid, 0x180) & 1U) return false;
	rxWrite(r.csid, 0x184, 1U);
	rxWrite(r.csid, 0x108, 0x11U);
	rxWrite(r.csid, 0x10c, 0x05U);
	for (unsigned i = 0; i < 100; ++i) {
		r.reset = rxRead(r.csid, 0x180);
		if (r.reset & 1U) break;
		IOSleep(1);
	}
	rxWrite(r.csid, 0x188, 1U);
	rxWrite(r.csid, 0x110, 1U);
	rxWrite(r.csid, 0x184, mask);
	rxWrite(r.csid, 0x108, cfg);
	return r.reset != UINT32_MAX && (r.reset & 1U) && !(rxRead(r.csid, 0x180) & 1U);
}

/* No lane enable, sensor stream or write-master programming. Read the
 * 3 nm PHY revision and check a fresh Gen4 CSID_LITE1 reset completion. */
static bool camRxReset(CamReceiver &r, bool rear, const char **step)
{
	*step = "rx-map";
	if (!mapWin(r.phy, rear ? BALDUR_CAMSS_CSIPHY3_PA : BALDUR_CAMSS_CSIPHY2_PA, 0x2000) ||
	    !mapWin(r.csid, BALDUR_CAMSS_CSID_LITE1_PA, 0x3880) ||
	    !mapWin(r.vfe, BALDUR_CAMSS_VFE_LITE1_PA, 0x1300)) return false;
	*step = "rx-version";
	const uint32_t pwr = rxRead(r.phy, 0x1018);
	if (pwr == UINT32_MAX || (pwr & 1U)) return false;
	rxWrite(r.phy, 0x1018, 2U);
	/* Fixed offsets keep the compiler from using post-indexed MMIO loads. */
	r.phyRev  =  rxRead(r.phy, 0x1168) & 0xffU;
	r.phyRev |= (rxRead(r.phy, 0x116c) & 0xffU) << 8;
	r.phyRev |= (rxRead(r.phy, 0x1170) & 0xffU) << 16;
	r.phyRev |= (rxRead(r.phy, 0x1174) & 0xffU) << 24;
	rxWrite(r.phy, 0x1018, pwr);
	r.csidRev = rxRead(r.csid, 0);
	r.vfeRev = rxRead(r.vfe, 0);
	if (!r.phyRev || r.phyRev == UINT32_MAX || !r.csidRev || r.csidRev == UINT32_MAX ||
	    !r.vfeRev || r.vfeRev == UINT32_MAX) return false;

	*step = "csid-reset";
	return csidReset(r);
}

struct RawBlock {
	IOBufferMemoryDescriptor *mem;
	uint8_t *va;
};

struct RawContext {
	MmioWin smmu;
	RawBlock pt, image[2];
	uint64_t ptPa;
	uint32_t cbOff, bank, smrIndex, oldSmr, oldRoute;
	uint32_t fault, gfsr;
	bool attached, keep;
};
static RawContext gHeldRaw = {};

static void rawClean(const uint8_t *addr, size_t bytes)
{
	uint64_t ctr = 0;
	__asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
	size_t line = 4U << ((ctr >> 16) & 15U);
	if (line > 4096U) line = 64U;
	for (size_t i = 0; i < bytes; i += line)
		__asm__ volatile("dc civac, %0" :: "r"(addr + i) : "memory");
	__asm__ volatile("dsb sy" ::: "memory");
}

static bool rawAlloc(RawBlock &b, size_t bytes, bool contiguous)
{
	IOOptionBits options = static_cast<IOOptionBits>(kIODirectionInOut) |
	    static_cast<IOOptionBits>(kIOMemoryMapperNone);
	if (contiguous) options |= kIOMemoryPhysicallyContiguous;
	b.mem = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
	    kernel_task, options, bytes, ((1ULL << 40) - 1ULL) & ~0x3fffULL);
	if (!b.mem) return false;
	if (b.mem->prepare(kIODirectionInOut) != kIOReturnSuccess) {
		b.mem->release();
		b.mem = nullptr;
		return false;
	}
	b.va = static_cast<uint8_t *>(b.mem->getBytesNoCopy());
	return b.va != nullptr;
}

static void rawFree(RawBlock &b)
{
	if (b.mem) {
		b.mem->complete(kIODirectionInOut);
		b.mem->release();
		b.mem = nullptr;
		b.va = nullptr;
	}
}

static bool rawBuildTables(RawContext &ctx, const BaldurRawLayout &l)
{
	if (!rawAlloc(ctx.pt, l.table_bytes, true)) return false;
	IOByteCount len = 0;
	ctx.ptPa = ctx.pt.mem->getPhysicalSegment(0, &len, kIOMemoryMapperNone);
	if (len < l.table_bytes) return false;
	memset(ctx.pt.va, 0, l.table_bytes);
	auto *pt = reinterpret_cast<uint64_t *>(ctx.pt.va);
	if (!baldur_raw_pt_init(pt, ctx.ptPa, &l)) return false;
	for (unsigned i = 0; i < 2; ++i) {
		auto &frame = ctx.image[i];
		if (!rawAlloc(frame, l.alloc, false)) return false;
		for (unsigned off = 0; off < l.alloc; off += 4096U) {
			uint64_t pa = frame.mem->getPhysicalSegment(off, &len, kIOMemoryMapperNone);
			if (len < 4096 || !baldur_raw_pt_map(pt, i, off, pa, &l)) return false;
		}
		memset(frame.va, 0xa5, l.alloc);
		rawClean(frame.va, l.alloc);
	}
	rawClean(ctx.pt.va, l.table_bytes);
	return true;
}

static bool rawSync(RawContext &c)
{
	rxWrite(c.smmu, c.cbOff + BALDUR_DPU_SMMU_CB_TLBIASID, c.bank);
	rxWrite(c.smmu, c.cbOff + BALDUR_DPU_SMMU_CB_TLBSYNC, 0);
	for (unsigned i = 0; i < 1000; ++i) {
		if (!(rxRead(c.smmu, c.cbOff + BALDUR_DPU_SMMU_CB_TLBSTATUS) & 1U)) return true;
		IODelay(5);
	}
	return false;
}

static bool rawDetachLocked(RawContext &c)
{
	if (!c.attached) return true;
	const uint32_t smr = 0x800 + c.smrIndex * 4, route = 0xc00 + c.smrIndex * 4;
	c.fault |= rxRead(c.smmu, c.cbOff + 0x58);
	c.gfsr = rxRead(c.smmu, 0x48);
	if (baldur_apps_smmu_cb_owner(c.bank) != BALDUR_SMMU_OWNER_CAMERA) return false;
	rxWrite(c.smmu, smr, 0);
	rxWrite(c.smmu, route, c.oldRoute);
	rxWrite(c.smmu, smr, c.oldSmr);
	if (rxRead(c.smmu, smr) != c.oldSmr || rxRead(c.smmu, route) != c.oldRoute) return false;
	rxWrite(c.smmu, c.cbOff, 0);
	if ((rxRead(c.smmu, c.cbOff) & 1U) || !rawSync(c)) return false;
	rxWrite(c.smmu, c.cbOff + 0x20, 0);
	rxWrite(c.smmu, c.cbOff + 0x24, 0);
	if (rxRead(c.smmu, c.cbOff + 0x20) || rxRead(c.smmu, c.cbOff + 0x24)) return false;
	baldur_apps_smmu_release_cb(c.bank, BALDUR_SMMU_OWNER_CAMERA);
	c.attached = false;
	return true;
}

static int rawAttachLocked(RawContext &c)
{
	auto &m = c.smmu;
	const uint32_t id0 = rxRead(m, 0x20);
	const uint32_t id1 = rxRead(m, 0x24);
	const uint32_t id2 = rxRead(m, 0x28);
	uint32_t n = id0 & 255U, banks = id1 & 255U;
	const uint32_t pages = 1U << (((id1 >> 28) & 7U) + 1);
	if (id0 == UINT32_MAX || id2 == UINT32_MAX || id1 >> 31 || !n ||
	    banks < 8 || banks > 128 || pages > 128) return ENODEV;
	if (n > 128) n = 128;
	uint32_t smr[128], route[128], ctl[128];
	unsigned slot = n, vacant = n;
	for (unsigned i = 0; i < n; ++i) {
		smr[i] = rxRead(m, 0x800 + i * 4);
		route[i] = rxRead(m, 0xc00 + i * 4);
		if (!(smr[i] & (1U << 31))) { vacant = i; continue; }
		const unsigned mask = (smr[i] >> 16) & 0x7fffU;
		if (((smr[i] ^ BALDUR_RAW_SID) & ~mask & 0x7fffU) == 0) {
			if (mask || slot < n) return EBUSY;
			const unsigned oldBank = route[i] & 255U;
			if (((route[i] >> 16) & 3U) == 0 &&
			    (oldBank >= banks || baldur_apps_smmu_cb_owner(oldBank) != BALDUR_SMMU_OWNER_FREE ||
			     (rxRead(m, (pages + oldBank) << 12) & 1U))) return EBUSY;
			slot = i;
		}
	}
	if (slot == n) slot = vacant;
	if (slot == n) return ENOSPC;
	for (unsigned i = 0; i < banks; ++i) {
		ctl[i] = rxRead(m, (pages + i) << 12);
		if (baldur_apps_smmu_cb_owner(i) != BALDUR_SMMU_OWNER_FREE) ctl[i] |= 1U;
	}
	const uint32_t bank = baldur_dpu_pick_free_bank(smr, route, n, ctl, banks);
	if (bank >= banks) return ENOSPC;
	c.bank = bank;
	c.cbOff = (pages + bank) << 12;
	c.smrIndex = slot;
	c.oldSmr = smr[slot];
	c.oldRoute = route[slot];
	c.attached = true;
	baldur_apps_smmu_reserve_cb(bank, BALDUR_SMMU_OWNER_CAMERA);
	const uint32_t cb = c.cbOff, oas = (id2 >> 4) & 7U;
	rxWrite(m, 0x1800 + bank * 4, BALDUR_DPU_SMMU_CBA2R_VA64);
	rxWrite(m, 0x1000 + bank * 4, BALDUR_DPU_SMMU_CBAR_S1_BYP);
	rxWrite(m, cb + 0x10, BALDUR_DPU_SMMU_TCR2_PA(oas <= 5U ? oas : 2U));
	rxWrite(m, cb + 0x30, BALDUR_DPU_SMMU_TCR_64GB);
	rxWrite(m, cb + 0x20, (uint32_t)c.ptPa);
	rxWrite(m, cb + 0x24, (uint32_t)(c.ptPa >> 32) | (bank << 16));
	rxWrite(m, cb + 0x28, 0);
	rxWrite(m, cb + 0x2c, 0);
	rxWrite(m, cb + 0x38, BALDUR_DPU_SMMU_MAIR0);
	rxWrite(m, cb + 0x3c, 0);
	if (!rawSync(c)) return ETIMEDOUT;
	const uint32_t fsr = rxRead(m, cb + 0x58);
	if (fsr == UINT32_MAX) return EIO;
	if (fsr & BALDUR_DPU_SMMU_FSR_FAULT) rxWrite(m, cb + 0x58, fsr);
	rxWrite(m, cb, BALDUR_DPU_SMMU_SCTLR_ON);
	if (!(rxRead(m, cb) & 1U)) return EIO;
	const uint32_t match = (1U << 31) | BALDUR_RAW_SID;
	rxWrite(m, 0xc00 + 4 * slot, bank);
	rxWrite(m, 0x800 + 4 * slot, match);
	if (rxRead(m, 0x800 + 4 * slot) != match || (rxRead(m, 0xc00 + 4 * slot) & 0x300ffU) != bank)
		return EIO;
	return 0;
}

static void rawPhyStart(CamReceiver &r, bool rear)
{
	auto &p = r.phy;
	rxWrite(p, 0x1000, 1U);
	IOSleep(6);
	rxWrite(p, 0x1000, 0U);
	rxWrite(p, 0x1018, 2U);
	rxWrite(p, 0x1014, 0xd5U);
	rxWrite(p, 0x1018, 1U);
	rxWrite(p, 0x101c, 2U);
	rxWrite(p, 0x1000, 0U);
	rxWrite(p, 0x101c, 0x7aU);
	rxWrite(p, 0x1018, 1U);
	const uint16_t lanes[] = {0, 0xe00, 0x400, 0x800, 0xc00};
	for (auto base : lanes) {
		auto put = [&](uint32_t off, uint32_t value) { rxWrite(p, base + off, value); };
		put(0x94, 0); put(0xa0, 0); put(0x90, 15); put(0x98, 8);
		put(0x94, 7); IODelay(1); put(0x30, 0);
		if (base == 0xe00) {
			put(0x28, 4); put(0, 0x80); put(0x0c, 0xff); put(0x38, 31);
		} else {
			put(0, 0x8e); put(0x38, 0xfe);
		}
		put(0x2c, 1); put(0x34, 15); put(0x1c, 10); put(0x14, 0x60);
		put(0x3c, 0xb8); put(4, 12); put(0x20, 0);
		/* (85 ns + 6 UI) / 2.5 ns - 6, 672 or 336 MHz DDR. */
		put(8, rear ? 29 : 31);
		put(0x10, 0x52);
	}
	for (unsigned off = 0x102c; off <= 0x1054; off += 4) rxWrite(p, off, 0);
}

struct CamQueue {
	static constexpr uint32_t depth = 4;
	IOLock *lock;
	BaldurCamFrame *slots;
	uint32_t session, count, published, read;
	bool overrun;
};

static IOLock *gFrameLock;
static CamQueue *gFrames; // Protected by gFrameLock, owned by the synchronous writer.

struct RawReport {
	CamQueue *queue;
	BaldurRawLayout layout;
	QcomCamBayerFmt cfaOrder;
	bool rear;
	int attachRc;
	uint32_t bank, slot, fault, global, top, done, rx, rdi, cci, stop, sampled, guard, levels;
	uint16_t bars[8];
	uint32_t frames, fresh, minUs, maxUs, spanUs, cfa, yuv[8];
	uint32_t edges, edgeMask, yErr, uvPairs, uvErr, rangeErr;
	uint32_t converted, convertUs, maxConvertUs, outputUs, changes;
	uint8_t pattern;
	bool held;
};

static bool rawTestPattern(const QcomCamOps *io, RawReport &s)
{
	if (s.rear) {
		s.cci = baldur_s5kjns_bars(io);
		return !s.cci;
	}
	for (unsigned i = 0; i < 2; ++i) {
		const uint16_t reg = i ? 0x008c : 0x008d;
		const uint8_t want = i ? 1U : s.pattern;
		s.cci = qcom_cam_cci_write_reg(io, 0, 1, 0x31, reg, want, 1);
		if (s.cci) return false;
		uint8_t got = 0;
		s.cci = qcom_cam_cci_read_reg(io, 0, 1, 0x31, reg, 2, &got, 1);
		if (s.cci || got != want) return false;
	}
	return true;
}

static bool rawInspect(RawContext &ctx, RawReport &s)
{
	const auto &l = s.layout;
	for (auto &b : ctx.image) {
		rawClean(b.va, l.alloc);
		for (unsigned j = l.bytes; j < l.alloc; ++j)
			if (b.va[j] != 0xa5) ++s.guard;
	}
	const uint8_t *a = ctx.image[0].va;
	const uint32_t lines[] = {0, l.height / 2, l.height - 1};
	for (auto y : lines) {
		const uint8_t *row = a + y * l.stride;
		for (unsigned j = 0; j < l.stride; ++j) {
			if (row[j] != 0xa5U) { ++s.sampled; break; }
		}
	}
	const uint8_t *mid = a + (l.height / 2) * l.stride;
	/* Average one Bayer cell at each bar centre, without exporting frame data. */
	for (unsigned i = 0; i < 8; ++i) {
		unsigned x = ((2 * i + 1) * l.width / 16U) & ~1U;
		s.bars[i] = (qcom_cam_raw10_px10(mid, x) + qcom_cam_raw10_px10(mid, x+1) +
		             qcom_cam_raw10_px10(mid + l.stride, x) +
		             qcom_cam_raw10_px10(mid + l.stride, x+1)) / 4U;
		bool seen = false;
		for (unsigned j = 0; j < i; ++j) if (s.bars[i] == s.bars[j]) seen = true;
		if (!seen) ++s.levels;
	}
	return s.guard == 0 && s.sampled == 3 &&
	       ((s.rear || s.pattern == 0x10) ? s.levels >= 3 : s.levels == 1);
}

/* Each completed DMA buffer must overwrite the markers we left before
 * queueing it. A stale BUF_DONE cannot validate a previous set of bars.
 * The WM only owns the opposite buffer until we submit this one again. */
static bool rawCheckRows(uint8_t *va, RawReport &s, bool requeue)
{
	const uint32_t rows[] = {0, s.layout.height / 2, s.layout.height - 1};
	for (uint32_t y : rows) {
		uint32_t off = y * s.layout.stride;
		uint8_t *p = va + off;
		uint8_t *start = va + (off & ~255U);
		rawClean(start, 512);
		if (!baldur_raw_row_fresh(p)) return false;
		++s.fresh;
		if (requeue) {
			memset(p, 0xa5, 5);
			rawClean(start, 512);
		}
	}
	return true;
}

static constexpr uint32_t kPreviewW = BALDUR_CAM_WIDTH, kPreviewH = BALDUR_CAM_HEIGHT;
static constexpr size_t kPreviewBytes = kPreviewW * kPreviewH * 2U;
static_assert(BALDUR_CAM_FRAMES == BALDUR_RAW_BURST &&
              kPreviewBytes == sizeof(BaldurCamFrame::yuy2), "frame ABI");

static bool publishFrame(CamQueue &q, const uint8_t *packed, uint64_t done)
{
	IOLockLock(q.lock);
	if (q.published - q.read >= CamQueue::depth) {
		// The reader stopped or fell behind. End this burst via the
		// normal drain and SMMU detach instead of overwriting a slot.
		q.overrun = true;
		IOLockWakeup(q.lock, &gFrames, false);
		IOLockUnlock(q.lock);
		return false;
	}
	BaldurCamFrame &f = q.slots[q.published % CamQueue::depth];
	f.id = { q.session, q.published + 1 };
	f.doneTicks = done;
	memcpy(f.yuy2, packed, kPreviewBytes);
	++q.published;
	IOLockWakeup(q.lock, &gFrames, false);
	IOLockUnlock(q.lock);
	return true;
}

/* BUF_DONE transfers this slot to the CPU. Finish reading it before
 * refreshing row markers or submitting its IOVA to the write master.
 * Compare full YUY2 frames only for the static sensor test pattern. */
static bool rawConvertBars(uint8_t *va, uint8_t *frames, RawReport &s, uint64_t &first)
{
	uint64_t start = mach_absolute_time();
	rawClean(va, s.layout.bytes);
	uint8_t *dst = frames + (s.converted ? kPreviewBytes : 0);
	memset(dst, 0, kPreviewBytes);
	if (qcom_cam_debayer_raw10_to_yuy2(va, s.layout.width, s.layout.height, s.layout.stride,
	                                    s.cfaOrder, dst, kPreviewW, kPreviewH)) return false;
	uint64_t now = mach_absolute_time(), ns = 0;
	absolutetime_to_nanoseconds(now - start, &ns);
	uint32_t us = static_cast<uint32_t>(ns / 1000ULL);
	s.convertUs += us;
	if (us > s.maxConvertUs) s.maxConvertUs = us;
	if (!s.converted) first = now;
	else if (memcmp(frames, dst, kPreviewBytes) != 0) ++s.changes;
	absolutetime_to_nanoseconds(now - first, &ns);
	s.outputUs = static_cast<uint32_t>(ns / 1000ULL);
	++s.converted;
	return true;
}

static bool rawBurst(CamReceiver &r, RawContext &c, RawReport &s, const char **step,
                     uint8_t *preview)
{
	uint64_t first = 0, last = 0, firstOutput = 0;
	const unsigned count = s.queue ? s.queue->count : BALDUR_RAW_BURST;
	// The two initial addresses have been queued. RDI0 consumes in FIFO order.
	for (unsigned i = 0; i < count; ++i) {
		*step = "burst-done";
		uint64_t limit;
		nanoseconds_to_absolutetime(250000000ULL, &limit);
		const uint64_t start = mach_absolute_time();
		do {
			s.done = rxRead(r.csid, 0x1a0);
			if (s.done == UINT32_MAX) return false;
			if (s.done & (1U << 16)) break;
			if (rxRead(c.smmu, c.cbOff + 0x58) & BALDUR_DPU_SMMU_FSR_FAULT) return false;
			IOSleep(1);
		} while (mach_absolute_time() - start < limit);
		if (!(s.done & (1U << 16))) return false;
		const uint64_t now = mach_absolute_time();
		if (i == 0) first = now;
		else {
			uint64_t ns;
			absolutetime_to_nanoseconds(now - last, &ns);
			const uint32_t us = static_cast<uint32_t>(ns / 1000ULL);
			if (!s.minUs || us < s.minUs) s.minUs = us;
			if (us > s.maxUs) s.maxUs = us;
		}
		last = now;
		// Ack before processing. The other slot may complete while the CPU
		// is converting this frame. Do not clear its completion on refill.
		if (i + 1 < count) {
			const uint32_t top = rxRead(r.csid, 0x180), rdi = rxRead(r.csid, 0x224);
			if (top == UINT32_MAX || rdi == UINT32_MAX) return false;
			rxWrite(r.csid, 0x188, top);
			rxWrite(r.csid, 0x1a8, 1U << 16);
			rxWrite(r.csid, 0x22c, rdi);
			rxWrite(r.csid, 0x110, 1);
		}
		if (preview) {
			*step = "burst-convert";
			if (!rawConvertBars(c.image[i & 1].va, preview, s, firstOutput)) return false;
		}
		*step = "burst-rows";
		const bool refill = i + 2 < count;
		if (!rawCheckRows(c.image[i & 1].va, s, refill)) return false;
		++s.frames;
		if (refill) {
			rxWrite(r.vfe, 0xd04, baldur_raw_iova(&s.layout, i & 1U) >> 8);
			rxWrite(r.csid, 0x118, 0x100);
			rxWrite(r.csid, 0x11c, 1);
		}
		// Publish the converted copy only after verifying freshness and
		// returning the DMA slot. Never stall CAMSS for a late consumer.
		if (s.queue && preview && !publishFrame(*s.queue, preview + (i ? kPreviewBytes : 0), now)) {
			*step = "reader-overrun";
			return false;
		}
	}
	uint64_t elapsed;
	absolutetime_to_nanoseconds(last - first, &elapsed);
	s.spanUs = static_cast<uint32_t>(elapsed / 1000ULL);
	return s.spanUs && s.frames == count;
}

/* YUY2 has independent luma values per pixel and averages each pair
 * for chroma. The existing NV12 path point-samples its even pixels.
 * Compare every Y. Compare UV only where the two source Bayer cells
 * are identical and both formats must give the same chroma. */
static bool rawCompare(const uint8_t *raw, const uint8_t *yuy, RawReport &s)
{
	const unsigned w = 640, h = 480;
	const size_t cap = qcom_cam_nv12_bytes(w, h);
	auto *nv12 = static_cast<uint8_t *>(IOMallocZeroData(cap));
	if (!nv12) return false;
	int rc = qcom_cam_debayer_raw10_to_nv12(raw, s.layout.width, s.layout.height, s.layout.stride,
	                                        s.cfaOrder, nv12, w, h);
	if (!rc) {
		const unsigned stepX = ((s.layout.width - 2) << 16) / w;
		const unsigned stepY = ((s.layout.height - 2) << 16) / h;
		for (unsigned y = 0; y < h; ++y) {
			const unsigned sy = ((y * stepY) >> 16) & ~1U;
			const uint8_t *row = raw + sy * s.layout.stride;
			for (unsigned x = 0; x < w; x += 2) {
				const unsigned pos = y * w + x;
				const uint8_t *p = yuy + 2 * pos;
				if (!baldur_raw_yuy_range(p)) ++s.rangeErr;
				if (p[0] != p[2]) ++s.edges;
				s.yErr += (p[0] != nv12[pos]) + (p[2] != nv12[pos + 1]);
				if (y & 1U) continue;
				const unsigned a = ((x * stepX) >> 16) & ~1U;
				const unsigned b = (((x + 1) * stepX) >> 16) & ~1U;
				bool same = true;
				for (unsigned k = 0; k < 4; ++k) {
					const uint8_t *r = row + (k >> 1) * s.layout.stride;
					if (qcom_cam_raw10_px8(r, a + (k & 1)) !=
					    qcom_cam_raw10_px8(r, b + (k & 1))) { same = false; break; }
				}
				if (!same) continue;
				const uint8_t *uv = nv12 + w * h + (y / 2) * w + x;
				++s.uvPairs;
				if (uv[0] != p[1] || uv[1] != p[3]) ++s.uvErr;
			}
		}
	}
	IOFreeData(nv12, cap);
	return !rc && !s.yErr && !s.uvErr && s.uvPairs && !s.rangeErr;
}

/* The sensor is in colour-bar mode. Record Bayer high bits and packed
 * BT.601 bar centres for diagnosis, never save a frame in the probe. */
static bool rawPreview(RawContext &ctx, RawReport &s, uint8_t *preview)
{
	// Mode 12 already converted the last completed frame, not slot zero.
	const uint8_t *a = ctx.image[preview ? ((s.frames - 1U) & 1U) : 0].va;
	const uint8_t *mid = a + (s.layout.height / 2) * s.layout.stride;
	for (unsigned i = 0; i < 8; ++i) {
		const unsigned x = ((2 * i + 1) * s.layout.width / 16U) & ~1U;
		for (unsigned j = 0; j < 4; ++j)
			s.cfa = (s.cfa << 1) | (qcom_cam_raw10_px10(
			         mid + (j >> 1) * s.layout.stride, x + (j & 1)) >> 9);
	}
	const uint32_t w = kPreviewW, h = kPreviewH;
	const size_t cap = qcom_cam_yuy2_bytes(w, h);
	auto *yuy = preview ? preview + kPreviewBytes : static_cast<uint8_t *>(IOMallocZeroData(cap));
	if (!yuy) return false;
	int rc = preview ? 0 : qcom_cam_debayer_raw10_to_yuy2(a, s.layout.width, s.layout.height, s.layout.stride,
	                                        s.cfaOrder, yuy, w, h);
	if (!rc) {
		unsigned unique = 0;
		for (unsigned i = 0; i < 8; ++i) {
			const uint8_t *p = yuy + (h / 2 * w + 80 * i + 40) * 2;
			s.yuv[i] = (uint32_t(p[0]) << 16) | (uint32_t(p[1]) << 8) | p[3];
			if (p[0] != p[2]) s.edgeMask |= 1U << i;
			bool seen = false;
			for (unsigned k = 0; k < i; ++k) if (s.yuv[k] == s.yuv[i]) seen = true;
			if (!seen) ++unique;
		}
		if (!rawCompare(a, yuy, s)) rc = -1;
		if (s.rear || s.pattern == 0x10) {
			if (unique < 4) rc = -1;
		} else if (unique != 1 || !baldur_gc08_primary(s.pattern, s.cfa, s.yuv[0])) {
			rc = -1;
		}
	}
	if (!preview) IOFreeData(yuy, cap);
	return rc == 0 && (!preview || (s.converted == s.frames && s.outputUs && !s.changes));
}

static bool rawCapture(CamReceiver &r, RawContext &c, const QcomCamOps *io,
                       RawReport &s, const char **step, bool burst, uint8_t *preview)
{
	*step = "sensor-bars";
	if (!rawTestPattern(io, s)) return false;

	auto C = [&](uint32_t off, uint32_t val) { rxWrite(r.csid, off, val); };
	auto V = [&](uint32_t off, uint32_t val) { rxWrite(r.vfe, off, val); };
	const uint32_t oldTop = rxRead(r.csid, 0x184), oldDone = rxRead(r.csid, 0x1a4);
	const uint32_t oldGating = rxRead(r.vfe, 0x808);
	const uint32_t wm = rxRead(r.vfe, 0xd00);
	*step = "rdi-idle";
	if ((wm & 1U) || oldGating == UINT32_MAX || oldDone == UINT32_MAX || oldTop == UINT32_MAX) {
		return false;
	}
	const uint32_t power = rxRead(r.phy, 0x1018);
	if (power == UINT32_MAX || (power & 1U)) return false;
	rawPhyStart(r, s.rear);
	/* CSID Lite buffer-done bit 16 belongs to RDI0. WM addresses and
	 * frame increments use units of 256 bytes. */
	C(0x188, 9); C(0x184, 9); C(0x1a8, 1U << 16); C(0x1a4, 1U << 16); C(0x110, 1);
	V(0x808, 0x07ffffff); V(0x928, 0);
	V(0xd08, s.layout.bytes >> 8); V(0xd0c, 0xffff);
	V(0xd14, 0xffff); V(0xd18, 0); V(0xd30, 0); V(0xd34, 1);
	V(0xd60, 1); V(0xd64, 0xffffffffU);
	V(0xd00, 0x10001);
	V(0xd04, baldur_raw_iova(&s.layout, 0) >> 8); V(0xd04, baldur_raw_iova(&s.layout, 1) >> 8);
	/* PHY selector = instance + 1. Four lanes, VC0, DT 0x2b, packed bypass. */
	C(0x880, s.rear ? 0x00432103 : 0x00332103); C(0x884, 1);
	C(0x3080, 0x002bf160); C(0x3094, 0x8000); C(0x3088, 0); C(0x3080, 0x802bf160);
	for (unsigned i = 0; i < 2; ++i) { C(0x118, 0x100); C(0x11c, 1); }
	C(0x114, 0x100); C(0x11c, 1); C(0x3088, 1);

	*step = "stream-on";
	s.cci = s.rear ? baldur_s5kjns_stream(io, true)
	               : qcom_cam_cci_write_reg(io, 0, 1, 0x31, 0x0100, 1, 1);
	bool complete = !s.cci;
	if (complete && burst) {
		complete = rawBurst(r, c, s, step, preview);
	} else if (complete) {
		*step = "buf-done";
		for (unsigned i = 0; i < 250; ++i) {
			s.done = rxRead(r.csid, 0x1a0);
			if (s.done & (1U << 16)) break;
			if (rxRead(c.smmu, c.cbOff + 0x58) & BALDUR_DPU_SMMU_FSR_FAULT) break;
			IOSleep(1);
		}
	}
	s.top = rxRead(r.csid, 0x180);
	s.rx = rxRead(r.csid, 0x1b0);
	s.rdi = rxRead(r.csid, 0x224);
	s.stop = s.rear ? baldur_s5kjns_stream(io, false)
	                : qcom_cam_cci_write_reg(io, 0, 1, 0x31, 0x0100, 0, 1);
	if (!s.rear) IOSleep(40);
	C(0x3088, 0); C(0x3080, 0x002bf160); C(0x114, 0x100); C(0x11c, 1);
	V(0xd00, 0); V(0x808, oldGating);
	C(0x184, oldTop); C(0x1a4, oldDone);
	if (s.top != UINT32_MAX) C(0x188, s.top);
	if (s.done != UINT32_MAX) C(0x1a8, s.done);
	if (s.rx != UINT32_MAX) C(0x1b8, s.rx);
	if (s.rdi != UINT32_MAX) C(0x22c, s.rdi);
	C(0x110, 1);
	rxWrite(r.phy, 0x1014, 0); rxWrite(r.phy, 0x1018, power);
	const bool reset = csidReset(r);
	const uint32_t stopped = rxRead(r.vfe, 0xd00);
	if (s.stop || !reset || (stopped & 1U)) {
		*step = "raw-drain";
		c.keep = true;
		return false;
	}
	__asm__ volatile("dsb sy" ::: "memory");
	if (!complete || !(s.done & (1U << 16)) || s.done == UINT32_MAX) return false;
	*step = "raw-bars";
	if (!rawInspect(c, s)) return false;
	if (!burst) return true;
	*step = "burst-yuy2";
	return rawPreview(c, s, preview);
}

static bool rawTrial(CamReceiver &r, const QcomCamOps *io, RawReport &s,
                     const char **step, int mode)
{
	*step = "raw-allocate";
	if (gHeldRaw.keep) { *step = "raw-held"; return false; }
	RawContext c = {};
	bool ok = false;
	if (rawBuildTables(c, s.layout) && mapWin(c.smmu, BALDUR_APPS_SMMU_PA, BALDUR_APPS_SMMU_SIZE)) {
		*step = "raw-smmu";
		if (!baldur_apps_smmu_lock()) {
			s.attachRc = rawAttachLocked(c);
			baldur_apps_smmu_unlock();
			ok = s.attachRc == 0;
			if (ok && mode >= 7) {
				s.pattern = s.rear ? 2U : baldur_gc08_pattern(mode);
				*step = "preview-allocate";
				uint8_t *preview = mode == 12
				    ? static_cast<uint8_t *>(IOMallocZeroData(2 * kPreviewBytes)) : nullptr;
				if (preview) baldur_cpufreq_camera_convert(true);
				ok = s.pattern != 0xff && (mode != 12 || preview) &&
				     rawCapture(r, c, io, s, step, mode >= 8, preview);
				if (preview) {
					baldur_cpufreq_camera_convert(false);
					IOFreeData(preview, 2 * kPreviewBytes);
				}
			}
			if (c.attached && !c.keep) {
				if (!baldur_apps_smmu_lock()) {
					c.keep = !rawDetachLocked(c);
					baldur_apps_smmu_unlock();
				} else c.keep = true;
			}
		}
	}
	s.bank = c.bank;
	s.slot = c.smrIndex;
	s.fault = c.fault;
	s.global = c.gfsr;
	if (c.keep || c.attached) {
		/* Keep DMA pages and translations owned until the next boot. */
		if (*step && (!strcmp(*step, "raw-bars") || !strcmp(*step, "burst-yuy2"))) *step = "raw-detach";
		gHeldRaw = c;
		gHeldRaw.keep = true;
		s.held = true;
		return false;
	}
	unmapWin(c.smmu);
	rawFree(c.image[1]); rawFree(c.image[0]); rawFree(c.pt);
	if (s.fault & BALDUR_DPU_SMMU_FSR_FAULT) { *step = "raw-fault"; return false; }
	return ok;
}

} /* namespace */

extern "C" size_t
baldur_cam_run_phase0_census(char *dst, size_t cap)
{
	/* Strictly zero-write census: SPMI Observer read + cmd-db read only.
	 * Never touches CAMCC, CCI, VRM writes, SPMI writes, or Virtual UVC. */
	static const struct { const char *tag; uint32_t ppid; } kPins[4] = {
		{ "pmk1",  kPmkGpio1Ppid },
		{ "pmk8",  kPmkGpio8Ppid },
		{ "pmh11", kPmhIGpio11Ppid },
		{ "pmh12", kPmhIGpio12Ppid },
	};
	char out[768];
	int pos = snprintf(out, sizeof(out), "phase0=ro");
	for (unsigned i = 0U; i < 4U && pos > 0 && (size_t)pos < sizeof(out); ++i) {
		uint32_t apid = 0U, owner = 0xFFU;
		uint8_t type = 0U, sub = 0U;
		int rc = baldur_spmi_probe_channel(0U, kPins[i].ppid, &apid, &owner, &type, &sub);
		pos += snprintf(out + pos, sizeof(out) - (size_t)pos,
		                " %s(0x%03x)=%d:a%u/e%u/t%02x.%02x",
		                kPins[i].tag, kPins[i].ppid, rc, apid, owner, type, sub);
	}
	static const struct { const char *n; const char *a; } kDb[] = {
		{ "L10B_E0", "ldob10" }, { "L18B_E0", "ldob18" }, { "L16B_E0", "ldob16" },
		{ "L11B_E0", "ldob11" }, { "L7B_E0",  "ldob7"  }, { "L6B_E0",  "ldob6"  },
		{ BALDUR_CAM_MCLK_CLK_NAME, "divclk1" }, { "mmcx.lvl", nullptr }, { "mxc.lvl", nullptr },
	};
	for (unsigned i = 0U; i < sizeof(kDb) / sizeof(kDb[0]) && pos > 0 && (size_t)pos < sizeof(out); ++i) {
		const uint32_t addr = baldur_cmddb_lookup(kDb[i].n, kDb[i].a);
		pos += snprintf(out + pos, sizeof(out) - (size_t)pos, " %s=%x", kDb[i].n, addr);
	}
	uint32_t g109c = 0U, g109io = 0U, g110c = 0U, g110io = 0U;
	(void)baldur_tlmm_read_cfg(BALDUR_CAM_REAR_CCI_SDA_GPIO, &g109c, &g109io);
	(void)baldur_tlmm_read_cfg(BALDUR_CAM_REAR_CCI_SCL_GPIO, &g110c, &g110io);
	uint8_t pmk1 = 0U, pmh11 = 0U;
	int pmkRc = baldur_spmi_read8(0U, kPmkGpio1Ppid, 0x46U, &pmk1);
	int pmhRc = baldur_spmi_read8(0U, kPmhIGpio11Ppid, 0x46U, &pmh11);
	uint32_t g115c = 0U, g115io = 0U, g116c = 0U, g116io = 0U;
	uint32_t gccAhb = 0U, gccXo = 0U;
	(void)baldur_tlmm_read_cfg(BALDUR_CAM_FRONT_CCI_SDA_GPIO, &g115c, &g115io);
	(void)baldur_tlmm_read_cfg(BALDUR_CAM_FRONT_CCI_SCL_GPIO, &g116c, &g116io);
	(void)baldur_gcc_read32(BALDUR_GCC_CAMERA_AHB_CBCR, &gccAhb);
	(void)baldur_gcc_read32(BALDUR_GCC_CAMERA_XO_CBCR, &gccXo);
	if (pos > 0 && (size_t)pos < sizeof(out)) {
		pos += snprintf(out + pos, sizeof(out) - (size_t)pos,
		                " tlmm115=%x/%x tlmm116=%x/%x gcc_cam=%x/%x"
		                " tlmm109=%x/%x tlmm110=%x/%x rear_en=%d/%02x/%d/%02x",
		                g115c, g115io, g116c, g116io, gccAhb, gccXo,
		                g109c, g109io, g110c, g110io, pmkRc, pmk1, pmhRc, pmh11);
	}
	if (pos < 0) pos = 0;
	if ((size_t)pos >= sizeof(out)) pos = (int)sizeof(out) - 1;
	out[pos] = '\0';

	const bool first = (gCamPhase0Report[0] == '\0');
	strlcpy(gCamPhase0Report, out, sizeof(gCamPhase0Report));
	if (first) {
		baldur_boot_log("BALDUR-CAM: %s\n", gCamPhase0Report);
		if (IOService *res = IOService::getResourceService()) {
			res->setProperty("BaldurCamPhase0", gCamPhase0Report);
		}
	}
	if (dst && cap > 0U) {
		return strlcpy(dst, gCamPhase0Report, cap);
	}
	return (size_t)pos;
}

extern "C" size_t
baldur_cam_format_status(char *dst, size_t cap)
{
	if (!dst || cap == 0U) return 0U;
	IOLock *l = getCamLock(&gCamPhase1Lock);
	if (!l) return strlcpy(dst, "phase1=unavailable", cap);
	IOLockLock(l);
	size_t n = strlcpy(dst, gCamPhase1Status, cap);
	IOLockUnlock(l);
	return n;
}

static int runCamProbe(int requested, CamQueue *queue)
{
	if (requested < 1 || requested > 21) return EINVAL;
	const bool rear = requested >= 13;
	/* Rear 13..20 share the eight probe stages with front 1..8. */
	const int mode = requested == 21 ? 12 : (rear ? requested - 12 : requested);
	const uint32_t sda = rear ? BALDUR_CAM_REAR_CCI_SDA_GPIO : BALDUR_CAM_FRONT_CCI_SDA_GPIO;
	const uint32_t scl = rear ? BALDUR_CAM_REAR_CCI_SCL_GPIO : BALDUR_CAM_FRONT_CCI_SCL_GPIO;
	const uint32_t rstPin = rear ? kPmhIGpio11Ppid : kPmhIGpio12Ppid;
	const uint32_t clkPin = rear ? kPmkGpio1Ppid : kPmkGpio8Ppid;
	const uint32_t master = rear ? BALDUR_CAM_REAR_CCI_MASTER : BALDUR_CAM_FRONT_CCI_MASTER;
	const uint8_t addr7 = rear ? BALDUR_CAM_REAR_I2C_ADDR : BALDUR_CAM_FRONT_I2C_ADDR;
	const uint16_t idReg = rear ? BALDUR_CAM_REAR_CHIP_ID_REG : BALDUR_CAM_FRONT_CHIP_ID_REG;
	const uint16_t wantId = rear ? BALDUR_CAM_REAR_CHIP_ID : BALDUR_CAM_FRONT_CHIP_ID;
	if (__atomic_load_n(&gCam, __ATOMIC_ACQUIRE)) return EBUSY;
	IOLock *l = getCamLock(&gCamPhase1Lock);
	if (!l) return ENOMEM;
	IOLockLock(l);

	if (gHeldRaw.keep) { IOLockUnlock(l); return EBUSY; }
	Phase1Mmio mmio = {};
	struct baldur_cam_clk_state clkSt = {};
	struct baldur_cam_clk_ops clkOps = {
		&mmio, p1GccRd32, p1GccWr32, p1CamccRd32, p1CamccWr32, camUdelay
	};
	QcomCamOps cciOps = { &mmio, p1CciRd32, p1CciWr32, camUdelay };

	const char *step = "map";
	int clkRc = 0, mmRc = 0, isoRc = 0, mclkRc = 0, rstRc = 0;
	int cciRstOk = 0;
	uint32_t hwVer = 0U, cciRc = 0U, ownMask = 0U;
	uint16_t chipId = 0U, resetId = 0U;
	BaldurSensorMode sensor = {};
	bool prepared = false;
	CamReceiver receiver = {};
	baldur_cam_rx_clocks rxClk = {};
	bool rxOn = false, resetOk = false, rawOk = false;
	RawReport raw = {};
	raw.queue = queue;
	raw.rear = rear;
	raw.layout = baldur_raw_layout(rear);
	raw.cfaOrder = rear ? QCOM_CAM_BAYER_GRBG : QCOM_CAM_BAYER_RGGB;
	uint32_t pllBack = 0;
	uint32_t pllMode = 0, pllOp = 0, pllL = 0, pllAlpha = 0, pllUser = 0;
	uint32_t savedSda = 0U, savedScl = 0U, rearMask = 0U;
	bool mmVoted = false, clksOn = false, isoTried = false, rstTried = false;
	bool sdaSet = false, sclSet = false, pinTried = false, clkTried = false;
	uint8_t vcmCtrl = 0;
	uint32_t vcmRc = 0xffffffffU;
	int cleanupRc = 0;
	auto cleanup = [&](int rc) { if (rc && !cleanupRc) cleanupRc = rc; };

	if (!mapWin(mmio.gcc, BALDUR_GCC_PA, BALDUR_GCC_SIZE) ||
	    !mapWin(mmio.camcc, BALDUR_CAMCC_PA, BALDUR_CAMCC_SIZE) ||
	    !mapWin(mmio.cci, rear ? BALDUR_CAMSS_CCI0_PA : BALDUR_CAMSS_CCI2_PA,
	            rear ? BALDUR_CAMSS_CCI0_SIZE : BALDUR_CAMSS_CCI2_SIZE)) {
		goto teardown;
	}

	step = "camcc-rails";
	mmRc = baldur_rpmh_vote_camcc_rails(true);
	if (mmRc != 0) goto teardown;
	mmVoted = true;

	step = "camcc-clks";
	clkRc = baldur_cam_clk_cci_enable(&clkOps, &clkSt, rear);
	ownMask = clkSt.owned_mask;
	if (clkRc != BALDUR_CAM_CLK_OK) goto teardown;
	clksOn = true;

	step = rear ? "tlmm-cci0" : "tlmm-cci2";
	if (baldur_tlmm_config_i2c_func(sda, 1U, 3U, 0U, true, &savedSda) != 0) goto teardown;
	sdaSet = true;
	if (baldur_tlmm_config_i2c_func(scl, 1U, 3U, 0U, true, &savedScl) != 0) goto teardown;
	sclSet = true;

	step = "sensor-power";
	rstTried = true;
	rstRc = baldur_spmi_config_gpio_ex(0U, rstPin, 0U, 0x00U, true);
	if (rstRc != 0) goto teardown;
	isoTried = true;
	isoRc = rear ? baldur_rpmh_vote_cam_rear_sensor_rails(true, &rearMask)
	             : baldur_rpmh_vote_cam_front_isolated_rails(true);
	if (isoRc != 0) goto teardown;
	if (rear) {
		/* S5KJNS needs RESET released 8-10 ms before its first MCLK edge. */
		rstRc = baldur_spmi_config_gpio_ex(0U, rstPin, 0U, 0x80U, true);
		if (rstRc != 0) goto teardown;
		IOSleep(9);
	}
	pinTried = true;
	mclkRc = baldur_spmi_config_gpio_ex(0U, clkPin, 0U, BALDUR_SPMI_GPIO_FUNC2, true);
	if (mclkRc != 0) goto teardown;
	if (rear) {
		clkTried = true;
		mclkRc = baldur_rpmh_vote_clk(BALDUR_CAM_MCLK_CLK_NAME, "divclk1", true);
		if (mclkRc != 0) goto teardown;
		IOSleep(11);
	} else {
		IOSleep(2);
		rstRc = baldur_spmi_config_gpio_ex(0U, rstPin, 0U, 0x80U, true);
		if (rstRc != 0) goto teardown;
		IOSleep(5);
	}

	step = rear ? "cci0-reset" : "cci2-reset";
	hwVer = p1CciRd32(&mmio, 0U, CCI2_HW_VERSION);
	cciRstOk = qcom_cam_cci_reset_init(&cciOps, 0U, 0 /* 19.2 MHz BI_TCXO */,
	                                   mode >= 2 ? QCOM_CAM_CCI_FAST : QCOM_CAM_CCI_STANDARD);
	if (!cciRstOk) goto teardown;

	step = rear ? "s5kjns-read" : "gc08a8-read";
	{
		uint8_t rx[2] = {};
		cciRc = qcom_cam_cci_read_reg(&cciOps, 0U, master, addr7, idReg, 2U, rx, 2U);
		resetId = (uint16_t)(((uint16_t)rx[0] << 8) | rx[1]);
		chipId = rear ? baldur_s5kjns_id(resetId) : resetId;
	}
	if (cciRc == 0U && chipId == wantId) {
		if (rear) {
			/* Read only CONTROL. GT9764 has no reliable INFO register. */
			vcmRc = qcom_cam_cci_read_reg(&cciOps, 0U, master, BALDUR_CAM_REAR_VCM_ADDR,
			                               0x02U, 1U, &vcmCtrl, 1U);
		}
		if (mode >= 3) {
			/* Sample the CAMCC PLL0 handoff with TITAN_TOP powered. */
			pllMode = p1CamccRd32(&mmio, 0x00);
			pllOp = p1CamccRd32(&mmio, 0x04);
			pllL = p1CamccRd32(&mmio, 0x10);
			pllAlpha = p1CamccRd32(&mmio, 0x14);
			pllUser = p1CamccRd32(&mmio, 0x18);
			step = rear ? "s5kjns-mode" : "gc08a8-mode";
			prepared = rear ? baldur_s5kjns_prepare(&cciOps, 0U, &sensor)
			                : baldur_gc08a8_prepare(&cciOps, 0U, &sensor);
			cciRc = sensor.bus_rc;
			if (!prepared) goto teardown;
		}
		if (mode >= 4) {
			step = "rx-clocks";
			clkRc = baldur_cam_rx_enable(&clkOps, &clkSt, &rxClk);
			ownMask = clkSt.owned_mask;
			if (clkRc != 0) goto teardown;
			rxOn = true;
			if (mode >= 5) {
				resetOk = camRxReset(receiver, rear, &step);
				if (!resetOk) goto teardown;
			}
			if (mode >= 6) {
				if (receiver.phyRev != 0x40010000U || receiver.csidRev != 0x3000000aU ||
				    receiver.vfeRev != 0x20070000U) { step = "raw-version"; goto teardown; }
				rawOk = rawTrial(receiver, &cciOps, raw, &step, mode);
				if (!rawOk) goto teardown;
			}
		}
		step = "ok";
	}

teardown:
	unmapWin(receiver.vfe);
	unmapWin(receiver.csid);
	unmapWin(receiver.phy);
	if (rxOn) baldur_cam_rx_disable(&clkOps, &clkSt, &rxClk);
	if (mode >= 4 && prepared) {
		pllBack = p1CamccRd32(&mmio, 0x00);
		if (rxOn && ((pllBack ^ pllMode) & 0x80000005U)) step = "pll-restore";
	}
	if (clkTried) cleanup(baldur_rpmh_vote_clk(BALDUR_CAM_MCLK_CLK_NAME, "divclk1", false));
	if (isoTried) {
		cleanup(baldur_spmi_config_gpio_ex(0U, rstPin, 0U, 0x00U, true));
		IOSleep(1);
	}
	if (pinTried) cleanup(baldur_spmi_config_gpio_ex(0U, clkPin, 0U, 0x00U, false));
	if (isoTried) {
		cleanup(rear ? baldur_rpmh_vote_cam_rear_sensor_rails(false, &rearMask)
		             : baldur_rpmh_vote_cam_front_isolated_rails(false));
	}
	if (rstTried) cleanup(baldur_spmi_config_gpio_ex(0U, rstPin, 0U, 0x00U, false));
	if (sclSet) cleanup(baldur_tlmm_restore_cfg(scl, savedScl));
	if (sdaSet) cleanup(baldur_tlmm_restore_cfg(sda, savedSda));
	if (clksOn) baldur_cam_clk_cci_disable(&clkOps, &clkSt);
	if (mmVoted) cleanup(baldur_rpmh_vote_camcc_rails(false));
	unmapWin(mmio.cci);
	unmapWin(mmio.camcc);
	unmapWin(mmio.gcc);

	if (cleanupRc && !strcmp(step, "ok")) step = "power-release";
	const bool ok = (cciRstOk != 0 && cciRc == 0U && chipId == wantId && !cleanupRc &&
	                 (mode < 3 || prepared) && (mode < 4 || rxOn) && (mode < 5 || resetOk) &&
	                 (mode < 6 || rawOk) &&
	                 (mode < 4 || !((pllBack ^ pllMode) & 0x80000005U)));
	snprintf(gCamPhase1Status, sizeof(gCamPhase1Status),
	         "phase1=%s mode=%d step=%s ok=%u id=0x%04x(want=0x%04x) hw_ver=0x%08x "
	         "cci_rst=%d cci_rc=0x%x clk_rc=%d own=0x%x reg=0x%x/0x%x mm_rc=%d iso_rc=%d mclk=%d rst=%d cleanup=%d",
	         rear ? "rear" : "front", requested, step, ok ? 1U : 0U, chipId, wantId, hwVer,
	         cciRstOk, cciRc, clkRc, ownMask, clkSt.last_reg, clkSt.last_val,
	         mmRc, isoRc, mclkRc, rstRc, cleanupRc);
	if (rear) {
		const size_t pos = strlen(gCamPhase1Status);
		snprintf(gCamPhase1Status + pos, sizeof(gCamPhase1Status) - pos,
		         " reset_id=0x%04x vcm_rc=0x%x vcm_ctrl=0x%02x rails_left=0x%x", resetId, vcmRc, vcmCtrl, rearMask);
	}
	if (mode >= 3) {
		const size_t pos = strlen(gCamPhase1Status);
		snprintf(gCamPhase1Status + pos, sizeof(gCamPhase1Status) - pos,
		         " writes=%u size=%ux%u lanes=%u vts=%u stream=%u failreg=0x%04x want=0x%x got=0x%x"
		         " pll0=%x/%x/%x/%x/%x",
		         sensor.completed, sensor.width, sensor.height, sensor.lanes, sensor.vts, sensor.stream, sensor.reg, sensor.expected, sensor.observed,
		         pllMode, pllOp, pllL, pllAlpha, pllUser);
	}
	if (mode >= 4) {
		const size_t pos = strlen(gCamPhase1Status);
		snprintf(gCamPhase1Status + pos, sizeof(gCamPhase1Status) - pos,
		         " rx=%u lock=%x back=%x phy=%x csid=%x vfe=%x reset=%x",
		         rxOn ? 1U : 0U, rxClk.lock_mode, pllBack, receiver.phyRev, receiver.csidRev,
		         receiver.vfeRev, receiver.reset);
	}
	if (mode >= 6) {
		const size_t pos = strlen(gCamPhase1Status);
		snprintf(gCamPhase1Status + pos, sizeof(gCamPhase1Status) - pos,
		         " stride=%u tail=%u attach_rc=%d bank=%u slot=%u fsr=%x gfsr=%x held=%u top=%x done=%x rx_irq=%x"
		         " rdi=%x pattern_rc=%x stop=%x sampled=%u guard=%u levels=%u bars=%u/%u/%u/%u/%u/%u/%u/%u",
		         raw.layout.stride, raw.layout.alloc - raw.layout.bytes, raw.attachRc, raw.bank, raw.slot,
		         raw.fault, raw.global, raw.held ? 1U : 0U, raw.top,
		         raw.done, raw.rx, raw.rdi, raw.cci, raw.stop, raw.sampled, raw.guard, raw.levels,
		         raw.bars[0], raw.bars[1], raw.bars[2], raw.bars[3], raw.bars[4], raw.bars[5],
		         raw.bars[6], raw.bars[7]);
	}
	if (mode >= 8) {
		const size_t pos = strlen(gCamPhase1Status);
		snprintf(gCamPhase1Status + pos, sizeof(gCamPhase1Status) - pos,
		         " frames=%u fresh=%u span_us=%u min_us=%u max_us=%u cfa=%08x"
		         " yuv=%06x/%06x/%06x/%06x/%06x/%06x/%06x/%06x"
		         " edges=%u edge_mask=%x y_err=%u uv_pairs=%u uv_err=%u range_err=%u pat=%x",
		         raw.frames, raw.fresh, raw.spanUs, raw.minUs, raw.maxUs, raw.cfa, raw.yuv[0],
		         raw.yuv[1], raw.yuv[2], raw.yuv[3], raw.yuv[4], raw.yuv[5], raw.yuv[6], raw.yuv[7],
		         raw.edges, raw.edgeMask, raw.yErr, raw.uvPairs, raw.uvErr, raw.rangeErr, raw.pattern);
	}
	if (mode == 12) {
		const size_t pos = strlen(gCamPhase1Status);
		snprintf(gCamPhase1Status + pos, sizeof(gCamPhase1Status) - pos,
		         " converted=%u convert_us=%u max_convert_us=%u output_us=%u changes=%u",
		         raw.converted, raw.convertUs, raw.maxConvertUs, raw.outputUs, raw.changes);
	}
	baldur_boot_log("BALDUR-CAM: %s\n", gCamPhase1Status);
	if (IOService *res = IOService::getResourceService()) {
		res->setProperty("BaldurCamPhase1", gCamPhase1Status);
	}
	const bool overrun = queue && queue->overrun && !raw.held && !strcmp(step, "reader-overrun");
	IOLockUnlock(l);
	return ok ? 0 : (overrun ? EOVERFLOW : EIO);
}

extern "C" int
baldur_cam_trigger_probe(int mode)
{
	return runCamProbe(mode, nullptr);
}

static int produceFrames(IOLock *l, uint32_t session, uint32_t count, bool rear)
{
	const size_t bytes = CamQueue::depth * sizeof(BaldurCamFrame);
	auto *slots = static_cast<BaldurCamFrame *>(IOMallocData(bytes));
	if (!slots) return ENOMEM;
	CamQueue q = {l, slots, session, count, 0, 0, false};
	IOLockLock(l);
	if (gFrames) {
		IOLockUnlock(l);
		IOFreeData(slots, bytes);
		return EBUSY;
	}
	gFrames = &q;
	IOLockUnlock(l);
	int err = runCamProbe(rear ? 21 : 12, &q);
	// Hardware teardown and DMA unmap precede this bounded drain.
	uint64_t limit;
	clock_interval_to_deadline(500, NSEC_PER_MSEC, &limit);
	IOLockLock(l);
	while (!err && q.read < q.count) {
		if (IOLockSleepDeadline(l, &gFrames, limit, THREAD_UNINT) == THREAD_TIMED_OUT &&
		    q.read < q.count) err = ETIMEDOUT;
	}
	gFrames = nullptr;
	IOLockWakeup(l, &gFrames, false);
	IOLockUnlock(l);
	IOFreeData(slots, bytes);
	return err;
}

static int nextFrame(IOLock *l, BaldurCamRequest id, BaldurCamFrame *out)
{
	uint64_t limit;
	clock_interval_to_deadline(2000, NSEC_PER_MSEC, &limit);
	IOLockLock(l);
	int err = 0;
	for (;;) {
		CamQueue *q = gFrames;
		if (!q || q->session != id.session) { err = ENOENT; break; }
		if (q->overrun) { err = EOVERFLOW; break; }
		if (id.index != q->read + 1 || id.index > q->count) { err = EINVAL; break; }
		if (q->published >= id.index) {
			const auto &f = q->slots[(id.index - 1) % CamQueue::depth];
			if (f.id.index != id.index) { err = EOVERFLOW; break; }
			memcpy(out, &f, sizeof(f));
			q->read = id.index;
			if (q->read == q->count) IOLockWakeup(l, &gFrames, false);
			break;
		}
		int rc = IOLockSleepDeadline(l, &gFrames, limit, THREAD_INTERRUPTIBLE);
		if (rc == THREAD_TIMED_OUT || rc == THREAD_INTERRUPTED) {
			err = rc == THREAD_TIMED_OUT ? ETIMEDOUT : EINTR;
			break;
		}
	}
	IOLockUnlock(l);
	return err;
}

static int cam_frame_ctl SYSCTL_HANDLER_ARGS
{
	(void)oidp; (void)arg1; (void)arg2;
	static_assert(sizeof(BaldurCamRequest) == 8 && sizeof(BaldurCamStart) == 12 &&
	              sizeof(BaldurCamSensorStart) == 16 && BALDUR_CAM_FRAME_S5KJNS == BALDUR_CAM_REAR_CHIP_ID);
	BaldurCamSensorStart request = {{{0, 0}, BALDUR_CAM_FRAMES}, 0};
	const auto &start = request.start;
	const auto &id = start.id;
	const bool rear = req->newlen == sizeof(request);
	if (!req->newptr) return req->oldptr ? EINVAL : SYSCTL_OUT(req, nullptr, sizeof(BaldurCamFrame));
	if (!rear && req->newlen != sizeof(id) && req->newlen != sizeof(start)) return EINVAL;
	int err = SYSCTL_IN(req, &request, req->newlen);
	if (err) return err;
	if ((rear && request.chipID != BALDUR_CAM_FRAME_S5KJNS) ||
	    !id.session || id.index > BALDUR_CAM_MAX_FRAMES ||
	    (id.index && req->newlen != sizeof(id)) ||
	    start.count < 2 || start.count > BALDUR_CAM_MAX_FRAMES) return EINVAL;
	IOLock *l = getCamLock(&gFrameLock);
	if (!l) return ENOMEM;
	if (!id.index) return req->oldptr ? EINVAL : produceFrames(l, id.session, start.count, rear);
	if (!req->oldptr || req->oldlen < sizeof(BaldurCamFrame)) return EINVAL;
	auto *frame = static_cast<BaldurCamFrame *>(IOMallocData(sizeof(BaldurCamFrame)));
	if (!frame) return ENOMEM;
	err = nextFrame(l, id, frame);
	if (!err) err = SYSCTL_OUT(req, frame, sizeof(*frame));
	IOFreeData(frame, sizeof(*frame));
	return err;
}
SYSCTL_PROC(_hw, OID_AUTO, baldur_cam_yuy2, CTLTYPE_OPAQUE | CTLFLAG_RW | CTLFLAG_LOCKED,
    NULL, 0, cam_frame_ctl, "S,BaldurCamFrame", "GC08A8 or S5KJNS internal colour bars, 640x480 YUY2 burst");

extern "C" void
baldur_cam_get_info(struct BaldurCameraInfo *out)
{
	if (!out) return;
	memset(out, 0, sizeof(*out));
	CamState *st = __atomic_load_n(&gCam, __ATOMIC_ACQUIRE);
	if (!st) return;
	out->rear_probed   = st->probed[BALDUR_CAM_REAR] ? 1U : 0U;
	out->front_probed  = st->probed[BALDUR_CAM_FRONT] ? 1U : 0U;
	out->rear_chip_id  = st->chipId[BALDUR_CAM_REAR];
	out->front_chip_id = st->chipId[BALDUR_CAM_FRONT];
	out->rear_frames   = st->frames[BALDUR_CAM_REAR];
	out->front_frames  = st->frames[BALDUR_CAM_FRONT];
	out->vcm_ok        = st->vcmOk ? 1U : 0U;
}

extern "C" int
baldur_cam_start_stream(uint32_t camIdx)
{
	CamState *st = __atomic_load_n(&gCam, __ATOMIC_ACQUIRE);
	if (!st || camIdx >= BALDUR_CAM_COUNT || !st->probed[camIdx] || !camCciClocksAllowed()) return -ENODEV;
	IOLockLock(st->lock);
	if (st->streaming[camIdx]) { IOLockUnlock(st->lock); return 0; }

	const bool rear = (camIdx == BALDUR_CAM_REAR);
	const uint32_t rawW = rear ? kRearRawW : kFrontRawW;
	const uint32_t rawH = rear ? kRearRawH : kFrontRawH;
	const uint32_t stride = ((rawW * 10U / 8U) + 15U) & ~15U;
	const size_t bytes = (size_t)stride * (size_t)rawH;

	if (!st->rawBuf[camIdx]) {
		st->rawBuf[camIdx] = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
		    kernel_task, static_cast<IOOptionBits>(kIODirectionInOut) |
		    static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous), bytes, 0xFFFFFFFFULL);
		if (!st->rawBuf[camIdx]) { IOLockUnlock(st->lock); return -ENOMEM; }
		st->rawVa[camIdx] = static_cast<uint8_t *>(st->rawBuf[camIdx]->getBytesNoCopy());
		st->rawPa[camIdx] = st->rawBuf[camIdx]->getPhysicalSegment(0, nullptr);
		st->rawStride[camIdx] = stride;
		memset(st->rawVa[camIdx], 0, bytes);
	}

	powerSensor(rear, true);
	const uint32_t regId  = rear ? kRegCci0 : kRegCci2;
	const uint32_t master = rear ? BALDUR_CAM_REAR_CCI_MASTER : BALDUR_CAM_FRONT_CCI_MASTER;
	const uint8_t  addr7  = rear ? BALDUR_CAM_REAR_I2C_ADDR : BALDUR_CAM_FRONT_I2C_ADDR;
	(void)qcom_cam_cci_reset_init(&st->ops, regId, 0, QCOM_CAM_CCI_FAST);

	if (rear) {
		writeSensorTable(st, regId, master, addr7, kBaldurS5kjnsInit,
		                 sizeof(kBaldurS5kjnsInit) / sizeof(kBaldurS5kjnsInit[0]));
		/* Center GT9764 VCM lens (mid-range 512/1023) with patch 0252 settle pause */
		if (st->vcmOk) {
			(void)qcom_cam_cci_write_reg8(&st->ops, kRegCci0, 0U, BALDUR_CAM_REAR_VCM_ADDR, 0x02U, 0x02U, 1U);
			IOSleep(1);
			(void)qcom_cam_cci_write_reg8(&st->ops, kRegCci0, 0U, BALDUR_CAM_REAR_VCM_ADDR, 0x03U, 0x0200U, 2U);
		}
		/* Start S5KJNS streaming (0x0100 = 0x0100) */
		(void)qcom_cam_cci_write_reg(&st->ops, regId, master, addr7, 0x0100U, 0x0100U, 2U);
	} else {
		writeSensorTable(st, regId, master, addr7, kBaldurGc08a8Init,
		                 sizeof(kBaldurGc08a8Init) / sizeof(kBaldurGc08a8Init[0]));
		/* Start GC08A8 streaming (0x0100 = 0x01) */
		(void)qcom_cam_cci_write_reg(&st->ops, regId, master, addr7, 0x0100U, 0x01U, 1U);
	}

	/* Program VFE_LITE RDI0 write-master physical target address */
	const uint32_t vfeReg = rear ? kRegVfe0 : kRegVfe1;
	camWr32(st, vfeReg, 0x0428U, static_cast<uint32_t>(st->rawPa[camIdx]));
	camWr32(st, vfeReg, 0x042CU, stride);

	st->streaming[camIdx] = true;
	IOLockUnlock(st->lock);
	baldur_boot_log("BALDUR-CAM: stream START cam=%u (%ux%u stride=%u)\n",
	                camIdx, rawW, rawH, stride);
	return 0;
}

extern "C" void
baldur_cam_stop_stream(uint32_t camIdx)
{
	CamState *st = __atomic_load_n(&gCam, __ATOMIC_ACQUIRE);
	if (!st || camIdx >= BALDUR_CAM_COUNT) return;
	IOLockLock(st->lock);
	if (st->streaming[camIdx]) {
		const bool rear = (camIdx == BALDUR_CAM_REAR);
		const uint32_t regId  = rear ? kRegCci0 : kRegCci2;
		const uint32_t master = rear ? BALDUR_CAM_REAR_CCI_MASTER : BALDUR_CAM_FRONT_CCI_MASTER;
		const uint8_t  addr7  = rear ? BALDUR_CAM_REAR_I2C_ADDR : BALDUR_CAM_FRONT_I2C_ADDR;
		(void)qcom_cam_cci_write_reg(&st->ops, regId, master, addr7, 0x0100U, 0U, rear ? 2U : 1U);
		powerSensor(rear, false);
		st->streaming[camIdx] = false;
	}
	IOLockUnlock(st->lock);
}

extern "C" int
baldur_cam_grab_yuy2(uint32_t camIdx, uint8_t *dst_yuy2,
                     uint32_t dst_w, uint32_t dst_h,
                     uint32_t *seq_io, uint32_t wait_ms)
{
	CamState *st = __atomic_load_n(&gCam, __ATOMIC_ACQUIRE);
	if (!st || camIdx >= BALDUR_CAM_COUNT || !dst_yuy2 || !st->streaming[camIdx] || !st->rawVa[camIdx]) {
		return -ENODEV;
	}
	const bool rear = (camIdx == BALDUR_CAM_REAR);
	const uint32_t rawW = rear ? kRearRawW : kFrontRawW;
	const uint32_t rawH = rear ? kRearRawH : kFrontRawH;
	/* Patch 0063: S5KJNS colour filter order is GRBG; GC08A8 is RGGB */
	const QcomCamBayerFmt fmt = rear ? QCOM_CAM_BAYER_GRBG : QCOM_CAM_BAYER_RGGB;

	if (wait_ms > 0U && wait_ms <= 33U) IOSleep(wait_ms);
	else IOSleep(33U);

	int rc = qcom_cam_debayer_raw10_to_yuy2(
	    st->rawVa[camIdx], rawW, rawH, st->rawStride[camIdx], fmt,
	    dst_yuy2, dst_w, dst_h);
	if (rc == 0) {
		uint32_t s = __atomic_add_fetch(&st->frames[camIdx], 1U, __ATOMIC_RELAXED);
		if (seq_io) *seq_io = s;
	}
	return rc;
}

extern "C" void
baldur_camera_start(void)
{
	if (__atomic_exchange_n(&gCamStarted, 1U, __ATOMIC_ACQ_REL)) return;
	uint32_t probeArg = 0U;
	if (PE_parse_boot_argn("cam-probe", &probeArg, sizeof(probeArg)) && probeArg == 1U) {
		thread_t pth = nullptr;
		if (kernel_thread_start(camPhase0CensusThread, nullptr, &pth) == KERN_SUCCESS) {
			thread_deallocate(pth);
		}
		return;
	}
	uint32_t camArg = 0U;
	if (!PE_parse_boot_argn("cam", &camArg, sizeof(camArg)) || camArg == 0U) return;

	CamState *st = static_cast<CamState *>(IOMallocZeroData(sizeof(CamState)));
	if (!st) return;
	st->lock = IOLockAlloc();
	__atomic_store_n(&gCam, st, __ATOMIC_RELEASE);

	thread_t th = nullptr;
	if (kernel_thread_start(camProbeThread, st, &th) == KERN_SUCCESS) {
		thread_deallocate(th);
	}
}
