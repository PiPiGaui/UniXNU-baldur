/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Lenovo Legion Tab Y700 Gen 5 (TB323FU / baldur, SM8850P / Kaanapali)
 * Unified Platform Power Manager (RPMh VRM / SPMI v8 EE0 GPIO / TLMM eGPIO),
 * Shared Apps-SMMU Mutex, Polled GENI I2C Controller Hub (I2C4 / I2C5 / I2C12),
 * and Strictly Read-Only UFS LUN 4 FAT12/16 Firmware Loader.
 */
#include <stdarg.h>
#include <stdint.h>
#include <string.h>

#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#ifdef KERNEL
#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <mach/mach_time.h>
#include <sys/sysctl.h>
#endif

#include "BaldurHardware.h"
#include "BaldurGccArbiter.h"
#include "BaldurGeniI2c.h"
#include "BaldurPlatformIpc.h"
#include "../BaldurArmCpu/BaldurVm.h"
#include "BaldurQcomRpmh.h"
#include "BaldurQcomSmem.h"
#include "BaldurUfsFat.h"
#include "BaldurUfsSuperExt4.h"

/* Read-only UFS partition exports from BaldurUfs (NativeUfs.cpp) */
extern "C" {
int native_ufs_part_find(const char *name, uint32_t *lun, uint64_t *first, uint64_t *blocks)
    __attribute__((weak_import));
int native_ufs_part_find_ab(const char *baseName, uint32_t *lun, uint64_t *first, uint64_t *blocks)
    __attribute__((weak_import));
char native_ufs_active_slot_suffix(void) __attribute__((weak_import));
int native_ufs_part_read(uint32_t lun, uint64_t lba, uint32_t blocks, void *dst)
    __attribute__((weak_import));
extern void (*baldur_demand_sleep_hook)(uint32_t) __attribute__((weak_import));
}

volatile uint32_t baldur_rpmh_drv2_owner    = 0U;
volatile uint32_t baldur_aoss_qmp_owner     = 0U;
volatile uint32_t baldur_input_touch_events = 0U;
volatile uint32_t baldur_screen_state       = 0U;

namespace {

constexpr uint32_t kPwrDrv2Owner    = 0x424C4452U; /* "BLDR" */
constexpr uint32_t kCmdDbMagic      = 0x0C0330DBU;
constexpr uint32_t kCmdDbRscHdrOff  = 0x08U;
constexpr uint32_t kCmdDbRscStride  = 0x10U;
constexpr uint32_t kCmdDbDataOff    = 0x90U;
constexpr uint32_t kCmdDbEntStride  = 0x18U;
constexpr uint32_t kCmdDbEntAddrOff = 0x10U;

/* SM8850 TLMM eGPIO bits (pinctrl-kaanapali) */
constexpr uint32_t kTlmmEgpioPresent = (1U << 11);
constexpr uint32_t kTlmmEgpioEnable  = (1U << 12);

struct RailSpec {
	const char *name;
	const char *alt_name;
	uint32_t    mv;
	uint32_t    mode;
};

/* Verified from baldur-wifi.dtsi */
static const RailSpec kSharedWcnRails[6] = {
	{ "L2G_E0", "ldog2", 1800U, 7U }, /* vdd-wlan-aon */
	{ "L3G_E0", "ldog3", 1200U, 7U }, /* vdd-wlan-io12 */
	{ "S1J_E1", "smpj1", 1000U, 7U }, /* vdd-wlan-cx (892..1000 mV) */
	{ "S2J_E1", "smpj2", 1000U, 7U }, /* vdd-wlan-dig (892..1000 mV) */
	{ "S7F_E0", "smpf7", 1340U, 7U }, /* vdd-wlan-rfa2 */
	{ "S8F_E0", "smpf8", 1960U, 7U }, /* vdd-wlan-rfa1 */
};

static const RailSpec kWlanAntRail = { "L3K_E1", "ldok3", 1200U, 7U };
static const RailSpec kBtAntRail   = { "L6K_E1", "ldok6", 1800U, 7U };

static const RailSpec kPcie0PhyRails[2] = {
	{ "L3I_E0", "ldoi3",  880U, 5U },
	{ "L1D_E0", "ldod1", 1200U, 5U },
};

/* Verified from baldur-audio.dtsi (AW882xx + WCD9395) */
static const RailSpec kAudioRails[4] = {
	{ "L12B_E0", "ldob12", 1800U, 7U }, /* AW882xx VDDIO + Panel VDDIO */
	{ "L15B_E0", "ldob15", 1800U, 7U }, /* WCD9395 buck/rxtx/io */
	{ "L1G_E0",  "ldog1",  1200U, 7U }, /* WCD9395 PX */
	{ "B1B_E0",  "bob1",      0U, 7U }, /* WCD9395 vdd-mic-bias (mode + enable only) */
};

/* Verified from baldur-usb.dtsi (M31 eUSB2 + QMP USB3-DP + PMIH0108 repeater) */
static const RailSpec kUsbRails[4] = {
	{ "L15B_E0", "ldob15", 1800U, 7U },
	{ "L5B_E0",  "ldob5",  3100U, 7U },
	{ "L4F_E0",  "ldof4",   880U, 5U },
	{ "L1D_E0",  "ldod1",  1200U, 5U },
};

/* Verified from baldur-camera.dtsi */
static const RailSpec kRearCamRails[6] = {
	{ "L10B_E0", "ldob10", 1800U, 7U }, /* VIO */
	{ "L11B_E0", "ldob11", 1072U, 7U }, /* VDIG */
	{ "L7B_E0",  "ldob7",  2848U, 7U }, /* VANA */
	{ "L6B_E0",  "ldob6",  2800U, 7U }, /* VAF */
	{ "L3I_E0",  "ldoi3",   880U, 5U }, /* CSIPHY3 0p9 */
	{ "L1D_E0",  "ldod1",  1200U, 5U }, /* CSIPHY3 1p2 */
};

static const RailSpec kFrontCamRails[5] = {
	{ "L10B_E0", "ldob10", 1800U, 7U }, /* VIO */
	{ "L18B_E0", "ldob18", 1304U, 7U }, /* VDIG */
	{ "L16B_E0", "ldob16", 2904U, 7U }, /* VANA */
	{ "L3D_E0",  "ldod3",   880U, 5U }, /* CSIPHY2 0p9 */
	{ "L1D_E0",  "ldod1",  1200U, 5U }, /* CSIPHY2 1p2 */
};

/* Isolated front GC08A8 sensor rails ONLY (ZERO shared display/PCIe/USB rails!) */
static const RailSpec kFrontCamIsolatedRails[3] = {
	{ "L16B_E0", "ldob16", 2904U, 7U }, /* VANA 2.9V (isolated) */
	{ "L18B_E0", "ldob18", 1304U, 7U }, /* VDIG 1.3V (isolated) */
	{ "L10B_E0", "ldob10", 1800U, 7U }, /* VIO  1.8V (isolated) */
};

struct RegWin {
	IOMemoryMap      *map;
	volatile uint8_t *va;
};

static IOLock  *gPwrLock  = nullptr;
static IOLock  *gSpmiLock = nullptr;
static IOLock  *gSmmuLock = nullptr;
static IOLock  *gTlmmLock = nullptr;
static IOLock  *gUfsLock  = nullptr;
static IOLock  *gSleepReqLock = nullptr;
static volatile uint64_t gSleepReqPacked = 0ULL;
static volatile uint64_t gSleepReqLastAbs = 0ULL;
static volatile uint32_t gSleepReqLastFlags = 0U;
static char     gBootResetReason[256] = {};
static uint32_t gBootResetLogged = 0U;
static uint32_t gRscTimeoutCount = 0U;
static RegWin   gTlmmWin  = {};

/* Persistent 3-replica TMR Warm-Reset Flight Recorder at 0xAF000000..0xAF030000:
 * inside UEFI NoHob DBI_Dump [0xAA980000, 0xB00F0000) (plain HLOS DDR in stock
 * /memory [0xA5A00000, 0xC2000000), never XPU-locked, never allocated by UEFI
 * DXE_Heap or ABL boot load, disjoint from darwinboot-memory-outside-kept
 * [0xB0000000+) and High_RAM). 64 KiB stride separates replicas across distinct
 * LPDDR5X banks/rows so bit-wise 2-of-3 majority voting recovers bit-exact panic
 * text even after hard-reset DRAM refresh dropout flips isolated cells. */
constexpr uint64_t kFlightRecPa         = 0xAF000000ULL;
constexpr uint32_t kFlightRecSlotSize   = 0x00004000U;
constexpr uint32_t kFlightRecStride     = 0x00010000U;
constexpr uint32_t kFlightRecReplicas   = 3U;
constexpr uint32_t kFlightRecTotalSize  = kFlightRecStride * kFlightRecReplicas;
static_assert((kFlightRecPa & 0x3FFFULL) == 0ULL, "Flight recorder PA must be VM16K-aligned");
static_assert((kFlightRecStride & 0x3FFFU) == 0U && kFlightRecSlotSize <= kFlightRecStride,
              "Flight recorder replica stride must be VM16K-aligned");
static_assert(kFlightRecPa >= 0xAA980000ULL && kFlightRecPa + kFlightRecTotalSize <= 0xB0000000ULL,
              "Flight recorder must stay in UEFI NoHob DBI_Dump below outside-kept 0xB0000000");
constexpr uint32_t kFlightMagicLive     = 0x424C4652U; /* "BLFR" */
constexpr uint32_t kFlightMagicPanic    = 0x424C504EU; /* "BLPN" */
constexpr uint32_t kFlightVersion       = 1U;
constexpr uint32_t kFlightPanicCap      = 8192U;

struct BaldurFlightRec {
	uint32_t magic;
	uint32_t version;
	uint32_t seq;
	uint32_t panic_flag;
	uint64_t uptime_ms;
	int32_t  cpu_dc;
	int32_t  gpu_dc;
	uint32_t d0_mhz;
	uint32_t d1_mhz;
	uint32_t gpu_cap_mhz;
	uint32_t cpu_tier;
	uint32_t gpu_tier;
	int32_t  batt_mv;
	int32_t  batt_ma;
	int32_t  ext_pwr;
	uint32_t eff_mode;
	uint32_t panic_len;
	uint32_t checksum;
	uint32_t reserved[10];
	char     panic_text[kFlightPanicCap];
};
static_assert(sizeof(BaldurFlightRec) <= kFlightRecSlotSize, "Flight recorder exceeds 16 KiB slot");

static RegWin              gFlightWin = {};
static volatile uint8_t   *gFlightBase = nullptr;
static volatile BaldurFlightRec *gFlightRec = nullptr;
static BaldurFlightRec     gFlightPrevCopies[kFlightRecReplicas]{};
static BaldurFlightRec     gFlightPrevScratch{};
static char                gLastFlightSummary[2048] = {};

static inline volatile BaldurFlightRec *flightReplicaAt(volatile uint8_t *base, uint32_t idx) {
	return reinterpret_cast<volatile BaldurFlightRec *>(base + (size_t)idx * kFlightRecStride);
}

static uint32_t flightChecksumParts(const BaldurFlightRec &r, const char *text, uint32_t n) {
	uint32_t h = 0x811C9DC5U;
	auto mix = [&h](uint32_t v) { h ^= v; h *= 0x01000193U; };
	mix(r.magic); mix(r.version); mix(r.seq); mix(r.panic_flag);
	mix(static_cast<uint32_t>(r.uptime_ms));
	mix(static_cast<uint32_t>(r.uptime_ms >> 32));
	mix(static_cast<uint32_t>(r.cpu_dc)); mix(static_cast<uint32_t>(r.gpu_dc));
	mix(r.d0_mhz); mix(r.d1_mhz); mix(r.gpu_cap_mhz);
	mix(r.cpu_tier); mix(r.gpu_tier);
	mix(static_cast<uint32_t>(r.batt_mv)); mix(static_cast<uint32_t>(r.batt_ma));
	mix(static_cast<uint32_t>(r.ext_pwr)); mix(r.eff_mode); mix(r.panic_len);
	for (uint32_t i = 0; i < n; ++i) {
		h ^= static_cast<uint8_t>(text[i]);
		h *= 0x01000193U;
	}
	return h;
}

static bool flightValid(const BaldurFlightRec &r) {
	return (r.magic == kFlightMagicLive || r.magic == kFlightMagicPanic) &&
	       r.version == kFlightVersion &&
	       r.panic_len <= kFlightPanicCap &&
	       flightChecksumParts(r, r.panic_text, r.panic_len) == r.checksum;
}

static void flightMajorityVote(BaldurFlightRec &out, const BaldurFlightRec copies[kFlightRecReplicas]) {
	const auto *a = reinterpret_cast<const uint8_t *>(&copies[0]);
	const auto *b = reinterpret_cast<const uint8_t *>(&copies[1]);
	const auto *c = reinterpret_cast<const uint8_t *>(&copies[2]);
	auto *dst = reinterpret_cast<uint8_t *>(&out);
	for (size_t i = 0; i < sizeof(BaldurFlightRec); ++i) {
		dst[i] = static_cast<uint8_t>((a[i] & b[i]) | (b[i] & c[i]) | (a[i] & c[i]));
	}
}

static void flightWriteReplica(volatile BaldurFlightRec *rec, const BaldurFlightRec &src, size_t copyBytes) {
	if (!rec) return;
	if (copyBytes > sizeof(BaldurFlightRec)) copyBytes = sizeof(BaldurFlightRec);
	rec->magic = 0U;
	__asm__ volatile("dsb sy" ::: "memory");
	auto *outBytes = reinterpret_cast<volatile uint8_t *>(rec);
	const auto *inBytes = reinterpret_cast<const uint8_t *>(&src);
	for (size_t i = 4U; i < copyBytes; ++i) outBytes[i] = inBytes[i];
	__asm__ volatile("dsb sy" ::: "memory");
	rec->magic = src.magic;
	__asm__ volatile("dsb sy" ::: "memory");
}

/* The previous live headers can disagree after a warm reset.
 * Spread small, alternating-polarity copies across
 * the unused tail of each existing slot. No change to the panic layout. */
constexpr uint32_t kLiveCopies = 8U;
constexpr uint32_t kLiveBytes = offsetof(BaldurFlightRec, reserved);
constexpr uint32_t kLiveBase = 0x2400U;
constexpr uint32_t kLivePitch = 0x340U;
static_assert(kLiveBase >= sizeof(BaldurFlightRec) &&
              kLiveBase + (kLiveCopies - 1) * kLivePitch +
              (kFlightRecReplicas - 1) * 0x80U + kLiveBytes <= kFlightRecSlotSize &&
              kLiveBytes <= 0x80U,
              "live redundancy must fit the existing recorder");
static inline volatile uint8_t *flightLiveAt(volatile uint8_t *base, uint32_t r, uint32_t k)
{
	return base + r * kFlightRecStride + kLiveBase + k * kLivePitch + r * 0x80U;
}
static void flightStoreLive(volatile uint8_t *base, uint32_t r, const volatile BaldurFlightRec *rec)
{
	const auto *src = reinterpret_cast<const volatile uint8_t *>(rec);
	uint8_t header[kLiveBytes];
	for (uint32_t i = 0; i < kLiveBytes; ++i) header[i] = src[i];
	for (uint32_t k = 0; k < kLiveCopies; ++k) {
		auto *out = flightLiveAt(base, r, k);
		uint8_t invert = (k & 1) ? 0xff : 0;
		for (uint32_t i = 0; i < kLiveBytes; ++i) out[i] = header[i] ^ invert;
	}
}

/* The primary three words can share a bit error. Vote the three
 * originals and the 24 staggered copies, undoing their encoding first. */
template <typename CopyAt>
static void flightSpreadVote(uint8_t *out, size_t len, CopyAt copyAt)
{
	constexpr unsigned count = kFlightRecReplicas * (1 + kLiveCopies);
	static_assert(count & 1, "live vote must be odd");
	const volatile uint8_t *src[count];
	uint8_t invert[count];
	unsigned n = 0;
	for (unsigned r = 0; r < kFlightRecReplicas; ++r) {
		for (unsigned k = 0; k <= kLiveCopies; ++k) {
			src[n] = copyAt(r, k);
			invert[n++] = k && !(k & 1) ? 0xff : 0;
		}
	}
	for (size_t i = 0; i < len; ++i) {
		uint8_t ones[8] = {};
		for (unsigned j = 0; j < count; ++j) {
			const uint8_t v = src[j][i] ^ invert[j];
			for (unsigned bit = 0; bit < 8; ++bit) ones[bit] += (v >> bit) & 1;
		}
		out[i] = 0;
		for (unsigned bit = 0; bit < 8; ++bit) if (ones[bit] > count / 2) out[i] |= 1U << bit;
	}
}

static bool flightRestoreLive(volatile uint8_t *base, BaldurFlightRec &prev)
{
	/* After a confirmed warm reset the primary majority has lost up
	 * to four magic bits. Do not reject the independent shadows on
	 * that basis. Never use them over a panic, torn panic or blank
	 * primary area. Check magic, version and checksum after voting. */
	if (prev.panic_flag || prev.panic_len || prev.magic == kFlightMagicPanic) return false;
	bool present = false;
	for (const auto &c : gFlightPrevCopies) {
		if (c.magic == kFlightMagicPanic || (c.panic_flag & 1U) ||
		    (c.panic_len && __builtin_popcount(c.magic ^ kFlightMagicPanic) <= 4)) return false;
		if (c.magic && c.magic != UINT32_MAX) present = true;
	}
	if (!present) return false;
	uint8_t header[kLiveBytes];
	flightSpreadVote(header, sizeof(header), [&](unsigned r, unsigned k) -> const volatile uint8_t * {
		return k ? flightLiveAt(base, r, k - 1) : reinterpret_cast<const uint8_t *>(&gFlightPrevCopies[r]);
	});
	uint8_t saved[kLiveBytes];
	memcpy(saved, &prev, sizeof(saved));
	memcpy(&prev, header, sizeof(header));
	if (prev.magic == kFlightMagicLive && prev.version == kFlightVersion && !prev.panic_flag && !prev.panic_len &&
	    flightValid(prev)) return true;
	memcpy(&prev, saved, sizeof(saved));
	return false;
}

/* IFPC labels are not monotonically numbered: stage 8 follows 2.
 * Keep one entry per stage, apart from the heartbeat and panic data.
 * Each GPU window is serialized by gpu_oob_lock. A reset while updating
 * one stage leaves its predecessor intact. */
constexpr uint32_t kPhaseBase = 0x2100;
constexpr uint32_t kPhaseOrder[] = {0, 1, 2, 8, 3, 4, 5, 6, 7};
constexpr unsigned kPhaseCount = sizeof(kPhaseOrder) / sizeof(kPhaseOrder[0]);
struct GpuPhase {
	uint32_t window, tag, tick, check;
};
struct GpuTrace {
	uint32_t window, tag, mask, tick[kPhaseCount], pair[kFlightRecReplicas];
};
static_assert(kFlightRecReplicas == 3 && kPhaseBase >= sizeof(BaldurFlightRec) &&
              kPhaseCount * sizeof(GpuPhase) <= 0x100 &&
              kPhaseBase + 0x100 * kFlightRecReplicas <= kLiveBase, "IFPC slot overlap");

static GpuTrace gPrevTrace;
static uint32_t gGpuWindow;
// A second region fits between each heartbeat copy and the next.
// Keep the primary positions separate from the 24 shadow copies.
constexpr unsigned kPhaseOffset = 0x100;
constexpr unsigned kPhaseEnd = kPhaseOffset + kPhaseCount * sizeof(GpuPhase);
static_assert(kPhaseOffset >= kLiveBytes && kPhaseEnd <= kLivePitch &&
              kLiveBase + (kLiveCopies - 1) * kLivePitch +
              (kFlightRecReplicas - 1) * 0x80U + kPhaseEnd <= kFlightRecSlotSize, "IFPC shadow overlap");
static volatile GpuPhase *gpuPhaseAt(volatile uint8_t *base, unsigned r, unsigned i, unsigned k = 0)
{
	auto *addr = k ? flightLiveAt(base, r, k - 1) + kPhaseOffset :
	                 base + r * kFlightRecStride + kPhaseBase + r * 0x100;
	return reinterpret_cast<volatile GpuPhase *>(addr) + i;
}
static uint32_t gpuPhaseCheck(uint32_t window, uint32_t tag, uint32_t tick)
{
	return ~(window * 16777619u + (tag ^ (tick << 8 | tick >> 24)));
}
static bool gpuTag(uint32_t word)
{
	return (word & 0xfff80000U) == 0xa8400000U && (word & 15) <= 8;
}
static void gpuTraceRead(volatile uint8_t *base, GpuTrace &out)
{
	out = {};
	for (unsigned r = 0; r < kFlightRecReplicas; ++r) {
		const auto &rec = *flightReplicaAt(base, r);
		const uint32_t tag = rec.reserved[0];
		if (gpuTag(tag) && rec.reserved[1] == ~tag) out.pair[r] = tag;
	}
	for (unsigned i = 0; i < kPhaseCount; ++i) {
		GpuPhase v;
		flightSpreadVote(reinterpret_cast<uint8_t *>(&v), sizeof(v), [&](unsigned r, unsigned k) {
			return reinterpret_cast<const volatile uint8_t *>(gpuPhaseAt(base, r, i, k));
		});
		const uint32_t window = v.window, tag = v.tag, tick = v.tick, check = v.check;
		if (!window || window < out.window || !gpuTag(tag) || (tag & 15) != kPhaseOrder[i] ||
		    check != gpuPhaseCheck(window, tag, tick)) continue;
		if (out.window != window) {
			out.window = window;
			out.mask = 0;
			memset(out.tick, 0, sizeof(out.tick));
		}
		out.tag = tag;
		out.mask |= 1U << i;
		out.tick[i] = tick;
	}
	// Older kernels only left complemented pairs. Never pick the
	// first pair if two replicas disagree with it.
	if (!out.window) {
		const auto *p = out.pair;
		if (p[0] && (p[0] == p[1] || p[0] == p[2])) out.tag = p[0];
		else if (p[1] == p[2]) out.tag = p[1];
	}
}

static void initFlightRecorderOnce() {
	if (gFlightRec) return;
	IODeviceMemory *m = IODeviceMemory::withRange(kFlightRecPa, kFlightRecTotalSize);
	if (!m) return;
	gFlightWin.map = m->map(kIOMapAnywhere | kIOMapInhibitCache);
	m->release();
	if (!gFlightWin.map) return;
	gFlightWin.va = reinterpret_cast<volatile uint8_t *>(gFlightWin.map->getVirtualAddress());
	if (!gFlightWin.va) return;

	/* Snapshot all 3 replicas into BSS (zero stack bloat) before re-arming. */
	for (uint32_t r = 0; r < kFlightRecReplicas; ++r) {
		const volatile uint8_t *src = reinterpret_cast<const volatile uint8_t *>(flightReplicaAt(gFlightWin.va, r));
		uint8_t *dst = reinterpret_cast<uint8_t *>(&gFlightPrevCopies[r]);
		for (size_t i = 0; i < sizeof(BaldurFlightRec); ++i) dst[i] = src[i];
	}

	BaldurFlightRec &prev = gFlightPrevScratch;
	memset(&prev, 0, sizeof(prev));
	const char *recoveredKind = nullptr;

	/* 1. Prefer any intact panic replica; 2. else bit-wise 2-of-3 TMR majority vote;
	 * 3. else torn-write panic replica (even if 2 other replicas hold an older heartbeat);
	 * 4. else any intact heartbeat replica; 5. else majority-voted raw panic tail. */
	int bestPanic = -1, bestLive = -1, tornPanic = -1;
	for (uint32_t r = 0; r < kFlightRecReplicas; ++r) {
		const BaldurFlightRec &c = gFlightPrevCopies[r];
		if (c.panic_flag == 1U && c.panic_len > 0U && c.panic_len <= kFlightPanicCap &&
		    __builtin_popcount(c.magic ^ kFlightMagicPanic) <= 4) {
			if (tornPanic < 0 || c.seq > gFlightPrevCopies[tornPanic].seq) tornPanic = (int)r;
		}
		if (!flightValid(c)) continue;
		if (c.magic == kFlightMagicPanic || c.panic_flag) {
			if (bestPanic < 0 || c.seq > gFlightPrevCopies[bestPanic].seq) bestPanic = (int)r;
		} else {
			if (bestLive < 0 || c.seq > gFlightPrevCopies[bestLive].seq) bestLive = (int)r;
		}
	}
	if (bestPanic >= 0) {
		prev = gFlightPrevCopies[bestPanic];
		recoveredKind = "panic";
	} else {
		flightMajorityVote(prev, gFlightPrevCopies);
		if (flightValid(prev) && (prev.magic == kFlightMagicPanic || prev.panic_flag)) {
			recoveredKind = "panic-tmr";
		} else if (tornPanic >= 0) {
			/* Torn panic write (reset cut off after replica 0): never let two older heartbeats mask a panic. */
			prev = gFlightPrevCopies[tornPanic];
		} else if (flightValid(prev)) {
			recoveredKind = "heartbeat-tmr";
		} else if (bestLive >= 0) {
			prev = gFlightPrevCopies[bestLive];
			recoveredKind = "heartbeat";
		} else if (flightRestoreLive(gFlightWin.va, prev)) {
			recoveredKind = "heartbeat-spread";
		}
	}

	gpuTraceRead(gFlightWin.va, gPrevTrace);
	const uint32_t ifpc = gPrevTrace.tag;
	const uint32_t rawA = gFlightPrevCopies[0].magic, rawB = gFlightPrevCopies[1].magic;
	const uint32_t rawC = gFlightPrevCopies[2].magic;
	const uint32_t primaryMagic = (rawA & rawB) | (rawB & rawC) | (rawA & rawC);
	const uint32_t mag = prev.magic;
	const uint32_t ver = prev.version;
	const bool maybePanic = (mag == kFlightMagicPanic) || (__builtin_popcount(mag ^ kFlightMagicPanic) <= 4) ||
	    (prev.panic_flag == 1U && prev.panic_len > 0U && prev.panic_len <= kFlightPanicCap);
	auto logFlightChunks = [](const char *s) {
		const size_t total = strlen(s);
		if (total <= 300U) {
			baldur_boot_log("BALDUR-FLIGHT: %s\n", s);
			return;
		}
		for (size_t off = 0, part = 0; off < total; off += 256U, ++part) {
			char chunk[260];
			size_t n = total - off;
			if (n > 256U) n = 256U;
			memcpy(chunk, s + off, n);
			chunk[n] = '\0';
			baldur_boot_log("BALDUR-FLIGHT[%zu]: %s\n", part, chunk);
		}
	};
	if (recoveredKind != nullptr) {
		int off = snprintf(gLastFlightSummary, sizeof(gLastFlightSummary),
		    "prev=%s seq=%u up_ms=%llu cpu_dC=%d gpu_dC=%d d0/d1=%u/%u gpu_cap=%u "
		    "tier=%u/%u batt=%dmV/%dmA ext=%d eff=%u plen=%u ifpc=%08x primary_magic=%08x",
		    recoveredKind, prev.seq, (unsigned long long)prev.uptime_ms,
		    prev.cpu_dc, prev.gpu_dc, prev.d0_mhz, prev.d1_mhz, prev.gpu_cap_mhz,
		    prev.cpu_tier, prev.gpu_tier, prev.batt_mv, prev.batt_ma,
		    prev.ext_pwr, prev.eff_mode, prev.panic_len,
		    ifpc, primaryMagic);
		if (off > 0 && static_cast<size_t>(off) + 8U < sizeof(gLastFlightSummary) &&
		    prev.panic_flag && prev.panic_len > 0U) {
			off += snprintf(gLastFlightSummary + off, sizeof(gLastFlightSummary) - static_cast<size_t>(off), " | ");
			uint32_t avail = static_cast<uint32_t>(sizeof(gLastFlightSummary) - static_cast<size_t>(off) - 1U);
			uint32_t start = prev.panic_len > avail ? (prev.panic_len - avail) : 0U;
			for (uint32_t i = start; i < prev.panic_len && static_cast<size_t>(off) + 1U < sizeof(gLastFlightSummary); ++i) {
				char ch = prev.panic_text[i];
				if (ch == '\r' || ch == '\n') ch = ' ';
				else if (ch < 0x20 || ch > 0x7e) ch = '.';
				gLastFlightSummary[off++] = ch;
			}
			gLastFlightSummary[off] = '\0';
		}
		logFlightChunks(gLastFlightSummary);
	} else if (maybePanic && prev.panic_len > 0U && prev.panic_len <= kFlightPanicCap) {
		int off = snprintf(gLastFlightSummary, sizeof(gLastFlightSummary),
		    "prev=panic-raw magic=0x%08x ver=%u seq=%u up_ms=%llu plen=%u ifpc=%08x | ",
		    mag, ver, prev.seq, (unsigned long long)prev.uptime_ms, prev.panic_len, ifpc);
		if (off > 0 && static_cast<size_t>(off) + 1U < sizeof(gLastFlightSummary)) {
			uint32_t avail = static_cast<uint32_t>(sizeof(gLastFlightSummary) - static_cast<size_t>(off) - 1U);
			uint32_t start = prev.panic_len > avail ? (prev.panic_len - avail) : 0U;
			for (uint32_t i = start; i < prev.panic_len && static_cast<size_t>(off) + 1U < sizeof(gLastFlightSummary); ++i) {
				char ch = prev.panic_text[i];
				if (ch == '\r' || ch == '\n') ch = ' ';
				else if (ch < 0x20 || ch > 0x7e) ch = '.';
				gLastFlightSummary[off++] = ch;
			}
			gLastFlightSummary[off] = '\0';
		}
		logFlightChunks(gLastFlightSummary);
	} else if ((mag == kFlightMagicLive || mag == kFlightMagicPanic) && ver == kFlightVersion) {
		/* Distinguish divergent replicas from a common warm-reset overwrite.
		 * Never interpret unverified bytes as panic text or telemetry. */
		uint32_t differing = 0;
		const auto &a = gFlightPrevCopies[0], &b = gFlightPrevCopies[1], &c = gFlightPrevCopies[2];
		for (unsigned i = 0; i < offsetof(BaldurFlightRec, reserved); ++i) {
			uint8_t x = reinterpret_cast<const uint8_t *>(&a)[i];
			if (x != reinterpret_cast<const uint8_t *>(&b)[i] ||
			    x != reinterpret_cast<const uint8_t *>(&c)[i]) differing |= 1U << (i / 4);
		}
		snprintf(gLastFlightSummary, sizeof(gLastFlightSummary),
		    "prev=corrupt magic=0x%08x ver=%u diff=%x seq=%u/%u/%u saved=%08x/%08x/%08x "
		    "computed=%08x plen=%u ifpc=%08x",
		    mag, ver, differing, a.seq, b.seq, c.seq, a.checksum, b.checksum, c.checksum,
		    prev.panic_len <= kFlightPanicCap ? flightChecksumParts(prev, prev.panic_text, prev.panic_len) : 0U,
		    prev.panic_len, ifpc);
	} else {
		snprintf(gLastFlightSummary, sizeof(gLastFlightSummary), "prev=cold magic=0x%08x ifpc=%08x", mag, ifpc);
	}

	/* Arm all 3 live replicas atomically with a valid initial checksum (BSS scratch, never stack). */
	memset(&prev, 0, sizeof(prev));
	prev.magic = kFlightMagicLive;
	prev.version = kFlightVersion;
	prev.checksum = flightChecksumParts(prev, prev.panic_text, 0U);
	for (uint32_t r = 0; r < kFlightRecReplicas; ++r) {
		for (unsigned i = 0; i < kPhaseCount; ++i)
			for (unsigned k = 0; k <= kLiveCopies; ++k)
				gpuPhaseAt(gFlightWin.va, r, i, k)->window = k && !(k & 1) ? ~0U : 0;
		flightWriteReplica(flightReplicaAt(gFlightWin.va, r), prev, sizeof(BaldurFlightRec));
		flightStoreLive(gFlightWin.va, r, flightReplicaAt(gFlightWin.va, r));
	}
	__asm__ volatile("dsb sy" ::: "memory");
	gGpuWindow = 0;
	__atomic_store_n(&gFlightBase, gFlightWin.va, __ATOMIC_RELEASE);
	__atomic_store_n(&gFlightRec, flightReplicaAt(gFlightWin.va, 0U), __ATOMIC_RELEASE);
}
static RegWin   gGccWin   = {};
static RegWin   gSpmiObsWin = {};
static bool     gSpmiObsIsV8 = false;
static uint16_t gSpmiApidCachePpid[8] = {};
static int16_t  gSpmiApidCacheVal[8]  = {-1,-1,-1,-1,-1,-1,-1,-1};
static uint8_t  gSpmiApidCacheBus[8]  = {};
static uint32_t gWcnOwners = 0U;
static uint32_t gWcnRailMask = 0U;
static uint32_t gIpcStarted = 0U;
static volatile uint32_t gAdspBootState = 0U;

struct I2cBusState {
	IOLock              *lock;
	RegWin               win;
	struct wuji_geni_i2c geni;
	uint32_t             sdaPin;
	uint32_t             sclPin;
	bool                 useGpioBb;
	bool                 ready;
};

static I2cBusState gI2cBus[BALDUR_I2C_BUS_COUNT] = {};

struct UfsFatCtx {
	uint32_t lun;
};

static struct wuji_fat16_vol gModemVol = {};
static struct wuji_fat16_vol gBtVol    = {};
static UfsFatCtx             gModemCtx = {};
static UfsFatCtx             gBtCtx    = {};
static bool                  gModemMounted = false;
static bool                  gBtMounted    = false;

IOLock *getAtomicLock(IOLock **slot)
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

bool mapWin(RegWin &w, uint64_t phys, uint64_t size)
{
	if (w.va) return true;
	IODeviceMemory *m = IODeviceMemory::withRange(phys, size);
	if (!m) return false;
	w.map = m->map(kIOMapAnywhere | kIOMapInhibitCache);
	m->release();
	if (!w.map) return false;
	w.va = reinterpret_cast<volatile uint8_t *>(w.map->getVirtualAddress());
	return w.va != nullptr;
}

void unmapWin(RegWin &w)
{
	if (w.map) w.map->release();
	w.map = nullptr;
	w.va  = nullptr;
}

inline uint32_t rd32(volatile uint8_t *b, uint32_t off)
{
	uint32_t v = *reinterpret_cast<volatile uint32_t *>(b + off);
	__asm__ volatile("dsb ld" ::: "memory");
	return v;
}

inline void wr32(volatile uint8_t *b, uint32_t off, uint32_t v)
{
	__asm__ volatile("dsb st" ::: "memory");
	*reinterpret_cast<volatile uint32_t *>(b + off) = v;
	__asm__ volatile("dsb sy" ::: "memory");
}

uint32_t cmdDbFind(volatile uint8_t *db, const char *name)
{
	if (!db || !name) return 0U;
	if (rd32(db, 0x04U) != kCmdDbMagic) return 0U;
	char key[8] = {};
	for (size_t i = 0; i < 8U && name[i]; ++i) key[i] = name[i];

	for (uint32_t r = 0; r < 8U; ++r) {
		uint32_t rh = kCmdDbRscHdrOff + r * kCmdDbRscStride;
		uint32_t w0 = rd32(db, rh);
		uint32_t w1 = rd32(db, rh + 4U);
		uint16_t slv  = (uint16_t)(w0 & 0xFFFFU);
		uint16_t hoff = (uint16_t)((w0 >> 16) & 0xFFFFU);
		uint16_t cnt  = (uint16_t)((w1 >> 16) & 0xFFFFU);
		if (slv == 0U) break;
		if (cnt == 0U || cnt > 1024U) continue;
		uint32_t base = kCmdDbDataOff + (uint32_t)hoff;
		for (uint32_t e = 0; e < cnt; ++e) {
			uint32_t eo = base + e * kCmdDbEntStride;
			if (eo + kCmdDbEntStride > BALDUR_CMD_DB_SIZE) break;
			uint32_t nw0 = rd32(db, eo);
			uint32_t nw1 = rd32(db, eo + 4U);
			char cur[8];
			memcpy(cur, &nw0, 4U);
			memcpy(cur + 4, &nw1, 4U);
			if (memcmp(cur, key, 8U) == 0) {
				return rd32(db, eo + kCmdDbEntAddrOff);
			}
		}
	}
	return 0U;
}

bool acquireDrv2Lock(uint32_t max_ms)
{
	for (uint32_t n = 0U; n < 100U; ++n) {
		uint32_t expected = 0U;
		if (__atomic_compare_exchange_n(&baldur_rpmh_drv2_owner, &expected, kPwrDrv2Owner,
		                                false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
			return true;
		}
		IODelay(10);
	}
	for (uint32_t waited = 0U; waited < max_ms; ++waited) {
		uint32_t expected = 0U;
		if (__atomic_compare_exchange_n(&baldur_rpmh_drv2_owner, &expected, kPwrDrv2Owner,
		                                false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
			return true;
		}
		IOSleep(1);
	}
	return false;
}

void releaseDrv2Lock(void)
{
	uint32_t expected = kPwrDrv2Owner;
	(void)__atomic_compare_exchange_n(&baldur_rpmh_drv2_owner, &expected, 0U,
	                                  false, __ATOMIC_RELEASE, __ATOMIC_RELAXED);
}

// The caller owns DRV2 across the entire read / change / verify operation.
// One read uses CMD0 only (Linux drivers/soc/qcom/rpmh-rsc.c).
bool rscTransferLocked(volatile uint8_t *rsc, const uint32_t *addrs, const uint32_t *datas,
                       uint32_t count, uint32_t *response = nullptr)
{
	uint32_t rscVer = rd32(rsc, 0x00U);
	uint32_t maj = (rscVer >> 16) & 0xFFU;
	uint32_t minorVer = (rscVer >> 8) & 0xFFU;
	if (response && (count != 1U || !maj || maj == 0xFFU)) return false;
	const bool shortRead = maj > 4U || (maj == 4U && minorVer >= 5U);
	const uint32_t msgId = response ? (shortRead ? 0x104U : 0x108U) : 0x10108U;
	bool isV3 = (maj == 0U || maj >= 3U);

	const uint32_t tcs        = BALDUR_APPS_RSC_TCS_OFF;
	const uint32_t offIrqEn   = 0x00U;
	const uint32_t offIrqClr  = 0x08U;
	const uint32_t offWait    = isV3 ? 0x20U : 0x10U;
	const uint32_t offCtrl    = isV3 ? 0x24U : 0x14U;
	const uint32_t offStat    = isV3 ? 0x28U : 0x18U;
	const uint32_t offEnable  = isV3 ? 0x2CU : 0x1CU;
	const uint32_t offMsgId   = isV3 ? 0x34U : 0x30U;
	const uint32_t offAddr    = isV3 ? 0x38U : 0x34U;
	const uint32_t offData    = isV3 ? 0x3CU : 0x38U;
	const uint32_t offCmdStat = isV3 ? 0x40U : 0x3CU;
	const uint32_t cmdStride  = isV3 ? 0x18U : 0x14U;
	const uint32_t cmdMask    = (1U << count) - 1U;

	bool idle = false;
	for (unsigned i = 0; i < 4000U; ++i) {
		if (rd32(rsc, tcs + offStat) == 1U) { idle = true; break; }
		IODelay(2);
	}
	if (!idle) {
		const uint32_t n = __atomic_add_fetch(&gRscTimeoutCount, 1U, __ATOMIC_RELAXED);
		if (n <= 8U || (n % 32U) == 0U) {
			baldur_boot_log("BALDUR-PWR: RSC busy #%u a0=0x%x\n", n, addrs[0]);
		}
		return false;
	}

	const uint32_t oldIrqEn = rd32(rsc, tcs + offIrqEn);
	wr32(rsc, tcs + offIrqEn, oldIrqEn & ~1U);
	wr32(rsc, tcs + offIrqClr, 1U);

	uint32_t ctrl = rd32(rsc, tcs + offCtrl);
	if (ctrl != 0U) {
		wr32(rsc, tcs + offCtrl, ctrl & ~0x01000000U);
		wr32(rsc, tcs + offCtrl, 0U);
	}
	for (uint32_t i = 0; i < count; ++i) {
		wr32(rsc, tcs + offMsgId + i * cmdStride, msgId);
		wr32(rsc, tcs + offAddr  + i * cmdStride, addrs[i]);
		if (!response) wr32(rsc, tcs + offData  + i * cmdStride, datas[i]);
	}
	wr32(rsc, tcs + offWait, cmdMask);
	wr32(rsc, tcs + offEnable, cmdMask);
	wr32(rsc, tcs + offCtrl, 0x00010000U);
	wr32(rsc, tcs + offCtrl, 0x01010000U);

	bool done = false;
	for (unsigned i = 0; i < 10000U; ++i) {
		IODelay(5);
		bool ok = (rd32(rsc, tcs + offStat) == 1U);
		for (uint32_t c = 0; ok && c < count; ++c) {
			uint32_t v = rd32(rsc, tcs + offCmdStat + c * cmdStride);
			if (v == 0xFFFFFFFFU || (v & 0x00010100U) != 0x00010100U) {
				ok = false;
			}
		}
		if (ok) { done = true; break; }
	}

	if (done) {
		if (response) *response = rd32(rsc, tcs + offCmdStat + 4U);
		wr32(rsc, tcs + offCtrl, 0x00010000U);
		wr32(rsc, tcs + offCtrl, 0U);
		wr32(rsc, tcs + offEnable, 0U);
		wr32(rsc, tcs + offWait, 0U);
		wr32(rsc, tcs + offIrqClr, 1U);
		uint32_t curIrq = rd32(rsc, tcs + offIrqEn);
		wr32(rsc, tcs + offIrqEn, (curIrq & ~1U) | (oldIrqEn & 1U));
	} else {
		const uint32_t tcsStat = rd32(rsc, tcs + offStat);
		const uint32_t cmd0Stat = rd32(rsc, tcs + offCmdStat);
		wr32(rsc, tcs + offIrqClr, 1U);
		uint32_t curIrq = rd32(rsc, tcs + offIrqEn);
		wr32(rsc, tcs + offIrqEn, (curIrq & ~1U) | (oldIrqEn & 1U));
		const uint32_t n = __atomic_add_fetch(&gRscTimeoutCount, 1U, __ATOMIC_RELAXED);
		if (n <= 8U || (n % 32U) == 0U) {
			baldur_boot_log("BALDUR-PWR: RSC timeout #%u cnt=%u rd=%u a0=0x%x tcs_stat=0x%x cmd0=0x%x\n",
			                n, count, response ? 1U : 0U, addrs[0], tcsStat, cmd0Stat);
		}
	}

	return done;
}

bool rscSendActive(volatile uint8_t *rsc, const uint32_t *addrs, const uint32_t *datas, uint32_t count)
{
	if (!rsc || count == 0U || count > 4U) return false;
	if (!acquireDrv2Lock(2000U)) {
		baldur_boot_log("BALDUR-PWR: DRV2 lock timeout (owner=0x%08x)\n",
		                __atomic_load_n(&baldur_rpmh_drv2_owner, __ATOMIC_RELAXED));
		return false;
	}
	const bool done = rscTransferLocked(rsc, addrs, datas, count);
	releaseDrv2Lock();
	return done;
}

// Kaanapali mdp_opp_table: 532 MHz requires NOM, >600 through 650 MHz
// requires TURBO. ARC accepts the cmd-db index of each level.
struct MdpRail {
	QcomRpmhResource arc;
	uint32_t nom, turbo, restore;
	bool held;
};
MdpRail gMdpRail = {};

bool resolveMdpRail(MdpRail &m)
{
	if (m.arc.address) return true;
	RegWin db = {};
	if (!mapWin(db, BALDUR_CMD_DB_PA, BALDUR_CMD_DB_SIZE)) return false;
	auto *copy = static_cast<uint8_t *>(IOMallocData(BALDUR_CMD_DB_SIZE));
	if (!copy) { unmapWin(db); return false; }
	for (uint32_t i = 0; i < BALDUR_CMD_DB_SIZE; i += 4U) {
		const uint32_t word = rd32(db.va, i);
		memcpy(copy + i, &word, sizeof(word));
	}
	unmapWin(db);
	QcomRpmhResource r = {};
	const int rc = qcom_cmd_db_find(copy, BALDUR_CMD_DB_SIZE, "mmcx.lvl", &r);
	IOFreeData(copy, BALDUR_CMD_DB_SIZE);
	if (rc || ((r.address >> 16) & 7U) != 3U || !r.level_count) return false;
	for (unsigned i = 1; i < r.level_count; ++i)
		if (r.levels[i] < r.levels[i - 1]) return false;
	// qcom_rpmh_level_index clamps a missing high corner to the last entry.
	if (qcom_rpmh_level_index(&r, 256U, &m.nom) || r.levels[m.nom] < 256U ||
	    qcom_rpmh_level_index(&r, 384U, &m.turbo) || r.levels[m.turbo] < 384U) return false;
	m.arc = r;
	return true;
}

bool mdpVoteLocked(volatile uint8_t *rsc, MdpRail &m, bool enable)
{
	const auto &r = m.arc;
	uint32_t cur = ~0U;
	if (!rscTransferLocked(rsc, &r.address, nullptr, 1U, &cur) || cur >= r.level_count) {
		baldur_boot_log("BALDUR-PWR: MDP mmcx read failed drv=%x addr=%x idx=%x count=%u\n",
		                rd32(rsc, 0U), r.address, cur, r.level_count);
		return false;
	}
	uint32_t want = cur;
	if (enable && cur < m.turbo) {
		if (!m.held) m.restore = m.nom;
		if (cur > m.restore) m.restore = cur;
		// A timed-out write may have taken effect. Keep the original vote
		// available for cleanup even if its verification read fails.
		m.held = true;
		want = m.turbo;
	} else if (!enable && (cur == m.turbo || cur < m.restore)) {
		want = m.restore;
	}
	uint32_t ack = cur;
	bool ok = true;
	if (want != cur) {
		ack = ~0U;
		ok = rscTransferLocked(rsc, &r.address, &want, 1U) &&
		     rscTransferLocked(rsc, &r.address, nullptr, 1U, &ack) && ack == want;
	}
	if (ok && !enable) m.held = false;
	baldur_boot_log("BALDUR-PWR: MDP mmcx en=%u addr=%x old=%u target=%u idx=%u ack=%x ok=%u\n",
	                unsigned(enable), r.address, unsigned(r.levels[cur]), unsigned(r.levels[want]),
	                want, ack, unsigned(ok));
	return ok;
}

/* Shared critical VRM rails supplying UFS/DSI/DP/USB/Wi-Fi/Panel/Audio.
 * APSS DRV2 is a single RPMh voter; disabling any of these without a global
 * cross-subsystem refcount drops live critical hardware and can hang the NoC. */
bool isProtectedSharedVrmRail(const char *name, const char *alt)
{
	static const char *const kProtected[] = {
		"L1D_E0",  "ldod1",  /* UFS PHY PLL + DSI0/1 + PCIe0 Wi-Fi + USB/DP QMP */
		"L11B_E0", "ldob11", /* Internal panel VDD */
		"L3D_E0",  "ldod3",  /* DSI0/1 PHY 0.9V */
		"L3I_E0",  "ldoi3",  /* PCIe0 Wi-Fi PHY 0.9V */
		"L12B_E0", "ldob12", /* Panel VDDIO + AW882xx VDDIO */
		"L15B_E0", "ldob15", /* USB/eUSB2 repeater + WCD9395 */
	};
	for (size_t i = 0; i < sizeof(kProtected) / sizeof(kProtected[0]); ++i) {
		if ((name && strcmp(name, kProtected[i]) == 0) ||
		    (alt  && strcmp(alt,  kProtected[i]) == 0)) {
			return true;
		}
	}
	return false;
}

/* Minimum safe mV for protected shared VRM rails. UINT32_MAX means never
 * overwrite voltage/mode (e.g. L11B_E0 internal panel core VDD). */
uint32_t protectedSharedVrmMinMv(const char *name, const char *alt)
{
	struct Guard { const char *n; const char *a; uint32_t minMv; };
	static const Guard kGuards[] = {
		{ "L11B_E0", "ldob11", 0xFFFFFFFFU }, /* Internal panel VDD: never mutate voltage */
		{ "L1D_E0",  "ldod1",  1200U },       /* UFS PHY PLL + DSI0/1 + PCIe0 Wi-Fi + USB/DP QMP */
		{ "L12B_E0", "ldob12", 1800U },       /* Panel VDDIO + AW882xx VDDIO */
		{ "L15B_E0", "ldob15", 1800U },       /* USB/eUSB2 repeater + WCD9395 */
		{ "L3D_E0",  "ldod3",  880U },        /* DSI0/1 PHY 0.9V */
		{ "L3I_E0",  "ldoi3",  880U },        /* PCIe0 Wi-Fi PHY 0.9V */
	};
	for (size_t i = 0; i < sizeof(kGuards) / sizeof(kGuards[0]); ++i) {
		if ((name && strcmp(name, kGuards[i].n) == 0) ||
		    (alt  && strcmp(alt,  kGuards[i].a) == 0)) {
			return kGuards[i].minMv;
		}
	}
	return 0U;
}

bool voteOneVrm(volatile uint8_t *db, volatile uint8_t *rsc,
                const char *name, const char *alt, uint32_t mv, uint32_t mode, bool enable)
{
	if (!enable && isProtectedSharedVrmRail(name, alt)) {
		static uint32_t guardLogs = 0U;
		if (__atomic_add_fetch(&guardLogs, 1U, __ATOMIC_RELAXED) <= 16U) {
			baldur_boot_log("BALDUR-PWR: refused enable=0 on shared critical rail %s (%s)\n",
			                name ? name : "?", alt ? alt : "-");
		}
		return true;
	}
	uint32_t addr = cmdDbFind(db, name);
	if (!addr && alt) addr = cmdDbFind(db, alt);
	if (!addr) {
		baldur_boot_log("BALDUR-PWR: cmd-db missing %s\n", name);
		return false;
	}
	if (enable) {
		const uint32_t minMv = protectedSharedVrmMinMv(name, alt);
		if (minMv == 0xFFFFFFFFU || (minMv != 0U && mv > 0U && mv < minMv)) {
			static uint32_t voltGuardLogs = 0U;
			if (__atomic_add_fetch(&voltGuardLogs, 1U, __ATOMIC_RELAXED) <= 16U) {
				baldur_boot_log("BALDUR-PWR: blocked voltage overwrite on shared rail %s (%s) req=%umV min=%umV (enable-only)\n",
				                name ? name : "?", alt ? alt : "-", mv, minMv);
			}
			const uint32_t a = addr + 4U, v = 1U;
			return rscSendActive(rsc, &a, &v, 1U);
		}
		if (mv == 0U) {
			/* Buck-boost / fixed rails (e.g. B1B_E0 vreg_bob1): mode + enable only. */
			const uint32_t addrs[2] = { addr + 8U, addr + 4U };
			const uint32_t datas[2] = { mode, 1U };
			return rscSendActive(rsc, addrs, datas, 2U);
		}
		const uint32_t addrs[3] = { addr + 8U, addr + 0U, addr + 4U };
		const uint32_t datas[3] = { mode, mv, 1U };
		return rscSendActive(rsc, addrs, datas, 3U);
	}
	const uint32_t a = addr + 4U, v = 0U;
	return rscSendActive(rsc, &a, &v, 1U);
}

int spmiWait(volatile uint8_t *ch)
{
	for (unsigned i = 0; i < 50000U; ++i) {
		uint32_t st = rd32(ch, 0x08U);
		if (st & 1U) return (st & 0xEU) ? -EIO : 0;
	}
	return -ETIMEDOUT;
}

int spmiRead8(volatile uint8_t *base, uint32_t stride, uint32_t apid, uint8_t reg, uint8_t *out)
{
	volatile uint8_t *ch = base + (size_t)stride * apid;
	wr32(ch, 0x00U, (1U << 27) | ((uint32_t)reg << 4));
	int rc = spmiWait(ch);
	if (rc == 0 && out) *out = (uint8_t)(rd32(ch, 0x18U) & 0xFFU);
	return rc;
}

int spmiWrite8(volatile uint8_t *base, uint32_t stride, uint32_t apid, uint8_t reg, uint8_t val)
{
	volatile uint8_t *ch = base + (size_t)stride * apid;
	wr32(ch, 0x10U, val);
	wr32(ch, 0x00U, (0U << 27) | ((uint32_t)reg << 4));
	return spmiWait(ch);
}

struct SpmiChannel {
	uint32_t apid;
	uint32_t localApid;
	uint32_t owner;
	bool     isV8;
};

/* gPwrLock held. CHNL_MAP, CHNLS and OBSRVR use global APIDs. Each v8 bus
 * has its own CHNL_OWNER window, indexed from that bus's first APID. */
int spmiFindChannelLocked(uint32_t bus, uint32_t ppid, bool writable, SpmiChannel &channel)
{
	if (bus > 1U || ppid > 0x1FFFU) return -EINVAL;
	RegWin core = {}, cmap = {}, owner = {};
	const uint64_t ownerPa = (bus == 0U) ? BALDUR_SPMI_OWNER0_PA : BALDUR_SPMI_OWNER1_PA;
	if (!mapWin(core, BALDUR_SPMI_CORE_PA, 0x3000ULL) ||
	    !mapWin(cmap, BALDUR_SPMI_CHNL_MAP_PA, 0x8000ULL) ||
	    !mapWin(owner, ownerPa, 0x8000ULL)) {
		unmapWin(owner); unmapWin(cmap); unmapWin(core);
		return -ENOMEM;
	}
	const bool isV8 = rd32(core.va, 0x00U) >= 0x80000000U;
	const uint32_t bus0Cnt = isV8 ? (rd32(core.va, 0x04U) & 0x1FFFU) : 512U;
	const uint32_t start = (isV8 && bus == 1U) ? bus0Cnt : 0U;
	const uint32_t count = (isV8 && bus == 1U) ? (rd32(core.va, 0x08U) & 0x1FFFU) : bus0Cnt;
	const uint32_t ppidMask = isV8 ? 0x1FFFU : 0xFFFU;

	bool found = false;
	for (uint32_t i = start; i < start + count && i < 8192U; ++i) {
		const uint32_t m = rd32(cmap.va, i * 4U);
		if (!m || (m & ppidMask) != ppid) continue;
		const uint32_t ee = rd32(owner.va, (i - start) * 4U) & 7U;
		/* Keep a non-EE0 match only as an observer fallback. */
		if (!found || ee == 0U) {
			channel = { i, i - start, ee, isV8 };
			found = true;
		}
		if (ee == 0U) break;
	}
	unmapWin(owner); unmapWin(cmap); unmapWin(core);

	if (writable && (!found || channel.owner != 0U)) {
		baldur_boot_log("BALDUR-PWR: spmi bus%u ppid=0x%03x not EE0 (apid=%d ow=%d)\n",
		                bus, ppid, found ? (int)channel.apid : -1, found ? (int)channel.owner : -1);
		return -EACCES;
	}
	return found ? 0 : -ENOENT;
}

int spmiConfigureGpioExLocked(uint32_t bus, uint32_t ppid, uint8_t vin, uint8_t outSrc, bool enable)
{
	SpmiChannel channel = {};
	const int lookup = spmiFindChannelLocked(bus, ppid, true, channel);
	if (lookup != 0) return lookup;
	const uint32_t apid = channel.apid;
	const bool isV8 = channel.isV8;
	RegWin chnls = {}, obs = {};
	if (!mapWin(chnls, BALDUR_SPMI_CHNLS_PA, 0x400000ULL) ||
	    !mapWin(obs, BALDUR_SPMI_OBSRVR_PA, 0x400000ULL)) {
		unmapWin(obs); unmapWin(chnls);
		return -ENOMEM;
	}

	const uint32_t rwStride  = isV8 ? 0x200U : 0x1000U;
	const uint32_t obsStride = isV8 ? 0x20U  : 0x1000U;
	if ((uint64_t)apid * rwStride + 0x20ULL > 0x400000ULL ||
	    (uint64_t)apid * obsStride + 0x20ULL > 0x400000ULL) {
		unmapWin(obs); unmapWin(chnls);
		return -ERANGE;
	}
	uint8_t oType = 0, oSub = 0, cType = 0, cSub = 0;
	int orc = spmiRead8(obs.va, obsStride, (uint32_t)apid, 0x04U, &oType);
	if (!orc) orc = spmiRead8(obs.va, obsStride, (uint32_t)apid, 0x05U, &oSub);
	int crc = spmiRead8(chnls.va, rwStride, (uint32_t)apid, 0x04U, &cType);
	if (!crc) crc = spmiRead8(chnls.va, rwStride, (uint32_t)apid, 0x05U, &cSub);
	if (orc != 0 || crc != 0 || oType != 0x10U || cType != 0x10U || oSub != cSub) {
		baldur_boot_log("BALDUR-PWR: spmi ppid=0x%03x SAFETY ABORT obs(%d,%02x/%02x) chn(%d,%02x/%02x)\n",
		                ppid, orc, oType, oSub, crc, cType, cSub);
		unmapWin(obs); unmapWin(chnls);
		return -EIO;
	}

	int rc = 0;
	if (enable) {
		rc = spmiWrite8(chnls.va, rwStride, (uint32_t)apid, 0x42U, 5U);
		if (!rc) rc = spmiWrite8(chnls.va, rwStride, (uint32_t)apid, 0x41U, vin);
		if (!rc) rc = spmiWrite8(chnls.va, rwStride, (uint32_t)apid, 0x45U, 3U);
		if (!rc) rc = spmiWrite8(chnls.va, rwStride, (uint32_t)apid, 0x40U, 1U);
		if (!rc) rc = spmiWrite8(chnls.va, rwStride, (uint32_t)apid, 0x44U, outSrc);
		if (!rc) rc = spmiWrite8(chnls.va, rwStride, (uint32_t)apid, 0x46U, 0x80U);
	} else {
		rc = spmiWrite8(chnls.va, rwStride, (uint32_t)apid, 0x44U, 0x00U);
		if (!rc) rc = spmiWrite8(chnls.va, rwStride, (uint32_t)apid, 0x46U, 0x00U);
	}
	unmapWin(obs); unmapWin(chnls);
	return rc;
}

int spmiConfigureGpioLocked(uint32_t bus, uint32_t ppid, uint8_t vin, uint8_t outSrc, bool isAltFunc)
{
	return spmiConfigureGpioExLocked(bus, ppid, vin, isAltFunc ? 2U : outSrc, true);
}

uint32_t i2cMmioRd32(void *ctx, uint32_t off)
{
	return rd32(static_cast<volatile uint8_t *>(ctx), off);
}

void i2cMmioWr32(void *ctx, uint32_t off, uint32_t val)
{
	wr32(static_cast<volatile uint8_t *>(ctx), off, val);
}

void i2cDelayUs(void *, uint32_t us)
{
	IODelay(us);
}

int ufsFatReadBlocks(void *ctx, uint64_t lba, uint32_t count, void *dst)
{
	if (!ctx || !native_ufs_part_read) return -1;
	const UfsFatCtx *u = static_cast<const UfsFatCtx *>(ctx);
	return native_ufs_part_read(u->lun, lba, count, dst) ? 0 : -1;
}

bool ensureUfsFatMountedLocked(bool isBt)
{
	if (!native_ufs_part_find_ab || !native_ufs_part_read) {
		return false;
	}
	bool &mounted = isBt ? gBtMounted : gModemMounted;
	if (mounted) return true;

	uint32_t lun = 0U;
	uint64_t first = 0ULL, blocks = 0ULL;
	const char *part = isBt ? "bluetooth" : "modem";
	if (!native_ufs_part_find_ab(part, &lun, &first, &blocks)) {
		baldur_boot_log("BALDUR-FAT: partition %s_a/b not found on UFS\n", part);
		return false;
	}
	UfsFatCtx &uctx = isBt ? gBtCtx : gModemCtx;
	struct wuji_fat16_vol &vol = isBt ? gBtVol : gModemVol;
	uctx.lun = lun;
	int rc = wuji_fat16_mount(&vol, ufsFatReadBlocks, &uctx, 4096U, first, blocks);
	if (rc != WUJI_FAT16_OK) {
		baldur_boot_log("BALDUR-FAT: mount %s (lun=%u first=%llu blocks=%llu) failed rc=%d\n",
		                part, lun, (unsigned long long)first, (unsigned long long)blocks, rc);
		return false;
	}
	mounted = true;
	baldur_boot_log("BALDUR-FAT: mounted %s (lun=%u %s clusters=%u)\n",
	                part, lun, vol.is_fat12 ? "FAT12" : "FAT16", vol.clusters);
	return true;
}

bool readSpmiBlock(uint32_t ppid, uint8_t start, uint8_t *dst, size_t n)
{
	for (size_t i = 0; i < n; ++i) {
		if (baldur_spmi_read8(0U, ppid, (uint8_t)(start + i), &dst[i]) != 0) {
			return false;
		}
	}
	return true;
}

bool readSmemPon403(uint32_t *lo, uint32_t *hi, uint32_t *szOut, const char **srcOut)
{
	*lo = *hi = *szOut = 0U;
	*srcOut = "none";
	IOMemoryDescriptor *md = IOMemoryDescriptor::withPhysicalAddress(
	    BALDUR_SMEM_PA, BALDUR_SMEM_SIZE, kIODirectionIn);
	if (!md) return false;
	IOMemoryMap *mm = md->map(kIOMapAnywhere | kIOMapWriteCombineCache);
	if (!mm) {
		md->release();
		return false;
	}
	QcomSmem smem = {
		reinterpret_cast<volatile uint8_t *>(mm->getVirtualAddress()),
		(uint32_t)BALDUR_SMEM_SIZE
	};
	QcomSmemPartition part = {};
	uint32_t off = 0U, sz = 0U;
	bool ok = false;
	if (qcom_smem_partition(&smem, QCOM_SMEM_HOST_GLOBAL, QCOM_SMEM_HOST_GLOBAL, &part) == QcomSmemOk &&
	    qcom_smem_find(&smem, &part, 403U, &off, &sz) == QcomSmemOk &&
	    sz >= 4U && (off & 3U) == 0U && (uint64_t)off + sz <= smem.size) {
		*lo = qcom_smem_read32(&smem, off);
		*hi = (sz >= 8U) ? qcom_smem_read32(&smem, off + 4U) : 0U;
		*szOut = sz;
		*srcOut = "global";
		ok = true;
	} else {
		/* Legacy smem_header->toc[403] read-only fallback (offset 0x40 + 403*16) */
		const uint32_t e = 0x40U + 403U * 16U;
		if (e + 16U <= smem.size && qcom_smem_read32(&smem, e) == 1U) {
			off = qcom_smem_read32(&smem, e + 4U);
			sz  = qcom_smem_read32(&smem, e + 8U);
			if (sz >= 4U && (off & 3U) == 0U && (uint64_t)off + sz <= smem.size) {
				*lo = qcom_smem_read32(&smem, off);
				*hi = (sz >= 8U) ? qcom_smem_read32(&smem, off + 4U) : 0U;
				*szOut = sz;
				*srcOut = "toc";
				ok = true;
			}
		}
	}
	mm->release();
	md->release();
	return ok;
}

} /* namespace */
extern "C" int baldur_ifpc_mark(uint32_t word)
{
	auto *base = __atomic_load_n(&gFlightBase, __ATOMIC_ACQUIRE);
	if (!base || !gpuTag(word)) return 0;
	unsigned i = 0;
	while (i < kPhaseCount && kPhaseOrder[i] != (word & 15)) ++i;
	if (i == kPhaseCount) return 0;
	if (!i) ++gGpuWindow;
	if (!gGpuWindow) return 0;
	uint64_t stamp;
	__asm__ volatile("mrs %0, cntvct_el0" : "=r"(stamp) :: "memory");
	const uint32_t tick = (uint32_t)stamp;
	const uint32_t check = gpuPhaseCheck(gGpuWindow, word, tick);
	for (uint32_t r = 0; r < kFlightRecReplicas; ++r) {
		for (unsigned k = 0; k <= kLiveCopies; ++k) {
			auto *p = gpuPhaseAt(base, r, i, k);
			const uint32_t inv = k && !(k & 1) ? ~0U : 0;
			p->window = gGpuWindow ^ inv;
			p->tag = word ^ inv;
			p->tick = tick ^ inv;
			p->check = check ^ inv;
		}
		auto *rec = flightReplicaAt(base, r);
		rec->reserved[0] = word;
		rec->reserved[1] = ~word;
	}
	__asm__ volatile("dsb sy" ::: "memory");
	return 1;
}

extern "C" void
baldur_boot_log(const char *fmt, ...)
{
	char buf[384];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	printf("%s", buf);
}

extern "C" void
baldur_log_boot_reset_reason_once(void)
{
	if (__atomic_exchange_n(&gBootResetLogged, 1U, __ATOMIC_ACQ_REL)) {
		return;
	}
	uint32_t ponLog = 1U;
	(void)PE_parse_boot_argn("baldur-pon-log", &ponLog, sizeof(ponLog));
	if (ponLog == 0U) {
		return;
	}

	uint8_t pbsId[2] = {}, r08[8] = {}, rC0[10] = {};
	bool pbsOk = readSpmiBlock(0x008U, 0x04U, pbsId, 2U);
	bool r08Ok = false, rC0Ok = false;
	if (pbsOk && pbsId[0] == 0x01U) {
		r08Ok = readSpmiBlock(0x008U, 0x08U, r08, sizeof(r08));
		rC0Ok = readSpmiBlock(0x008U, 0xC0U, rC0, sizeof(rC0));
	}

	uint8_t hlosId[2] = {}, hlosRt = 0U, hlosLat = 0U;
	bool hlosOk = readSpmiBlock(0x013U, 0x04U, hlosId, 2U) &&
	              baldur_spmi_read8(0U, 0x013U, 0x10U, &hlosRt) == 0 &&
	              baldur_spmi_read8(0U, 0x013U, 0x18U, &hlosLat) == 0;

	uint8_t sdamId[2] = {}, sdam48 = 0U;
	bool sdamOk = readSpmiBlock(0x071U, 0x04U, sdamId, 2U) &&
	              baldur_spmi_read8(0U, 0x071U, 0x48U, &sdam48) == 0;

	uint32_t smLo = 0U, smHi = 0U, smSz = 0U;
	const char *smSrc = "none";
	(void)readSmemPon403(&smLo, &smHi, &smSz, &smSrc);

	baldur_boot_log("BALDUR-PON: pbs(008) ok=%u id=%02x/%02x r08(%u)=%02x%02x%02x%02x_%02x%02x%02x%02x "
	                "rC0(%u)=%02x%02x%02x%02x_%02x%02x%02x%02x_%02x%02x\n",
	                pbsOk ? 1U : 0U, pbsId[0], pbsId[1], r08Ok ? 1U : 0U,
	                r08[0], r08[1], r08[2], r08[3], r08[4], r08[5], r08[6], r08[7],
	                rC0Ok ? 1U : 0U, rC0[0], rC0[1], rC0[2], rC0[3], rC0[4],
	                rC0[5], rC0[6], rC0[7], rC0[8], rC0[9]);
	baldur_boot_log("BALDUR-PON: hlos(013) ok=%u id=%02x/%02x rt=%02x lat=%02x | "
	                "sdam2(071) ok=%u id=%02x/%02x r48=%02x(rsn=%u) | "
	                "smem403[%s]=%08x_%08x(sz=%u)\n",
	                hlosOk ? 1U : 0U, hlosId[0], hlosId[1], hlosRt, hlosLat,
	                sdamOk ? 1U : 0U, sdamId[0], sdamId[1], sdam48, (unsigned)(sdam48 >> 1),
	                smSrc, smHi, smLo, smSz);
	snprintf(gBootResetReason, sizeof(gBootResetReason),
	         "pbs=%02x/%02x r08=%02x%02x%02x%02x_%02x%02x%02x%02x "
	         "rC0=%02x%02x%02x%02x_%02x%02x%02x%02x_%02x%02x "
	         "hlos=%02x/%02x sdam48=%02x(rsn=%u) smem403[%s]=%08x_%08x",
	         pbsId[0], pbsId[1],
	         r08[0], r08[1], r08[2], r08[3], r08[4], r08[5], r08[6], r08[7],
	         rC0[0], rC0[1], rC0[2], rC0[3], rC0[4], rC0[5], rC0[6], rC0[7], rC0[8], rC0[9],
	         hlosRt, hlosLat, sdam48, (unsigned)(sdam48 >> 1), smSrc, smHi, smLo);
	initFlightRecorderOnce();
}

extern "C" size_t
baldur_get_last_flight(char *buf, size_t cap)
{
	if (!buf || cap == 0U || gLastFlightSummary[0] == '\0') {
		return 0U;
	}
	return strlcpy(buf, gLastFlightSummary, cap);
}

extern "C" void
baldur_flight_record_heartbeat(uint64_t uptime_ms,
                               int32_t cpu_dc, int32_t gpu_dc,
                               uint32_t d0_mhz, uint32_t d1_mhz,
                               uint32_t gpu_cap_mhz,
                               uint32_t cpu_tier, uint32_t gpu_tier,
                               int32_t batt_mv, int32_t batt_ma,
                               int ext_pwr, uint32_t eff_mode)
{
	volatile uint8_t *base = __atomic_load_n(&gFlightBase, __ATOMIC_ACQUIRE);
	volatile BaldurFlightRec *rec0 = __atomic_load_n(&gFlightRec, __ATOMIC_ACQUIRE);
	if (!base || !rec0 || rec0->panic_flag) return;
	const uint32_t seq = rec0->seq + 1U;
	uint32_t h = 0x811C9DC5U;
	auto mix = [&h](uint32_t v) { h ^= v; h *= 0x01000193U; };
	mix(kFlightMagicLive); mix(kFlightVersion); mix(seq); mix(0U);
	mix(static_cast<uint32_t>(uptime_ms));
	mix(static_cast<uint32_t>(uptime_ms >> 32));
	mix(static_cast<uint32_t>(cpu_dc)); mix(static_cast<uint32_t>(gpu_dc));
	mix(d0_mhz); mix(d1_mhz); mix(gpu_cap_mhz);
	mix(cpu_tier); mix(gpu_tier);
	mix(static_cast<uint32_t>(batt_mv)); mix(static_cast<uint32_t>(batt_ma));
	mix(static_cast<uint32_t>(ext_pwr)); mix(eff_mode); mix(0U);

	for (uint32_t r = 0; r < kFlightRecReplicas; ++r) {
		volatile BaldurFlightRec *rec = flightReplicaAt(base, r);
		rec->magic       = kFlightMagicLive;
		rec->version     = kFlightVersion;
		rec->seq         = seq;
		rec->panic_flag  = 0U;
		rec->uptime_ms   = uptime_ms;
		rec->cpu_dc      = cpu_dc;
		rec->gpu_dc      = gpu_dc;
		rec->d0_mhz      = d0_mhz;
		rec->d1_mhz      = d1_mhz;
		rec->gpu_cap_mhz = gpu_cap_mhz;
		rec->cpu_tier    = cpu_tier;
		rec->gpu_tier    = gpu_tier;
		rec->batt_mv     = batt_mv;
		rec->batt_ma     = batt_ma;
		rec->ext_pwr     = ext_pwr;
		rec->eff_mode    = eff_mode;
		rec->panic_len   = 0U;
		rec->checksum    = h;
		flightStoreLive(base, r, rec);
	}
	__asm__ volatile("dsb sy" ::: "memory");
}

extern "C" void
baldur_flight_record_panic(const uint8_t *ring, uint32_t ring_pos, uint32_t ring_cap)
{
	volatile uint8_t *base = __atomic_load_n(&gFlightBase, __ATOMIC_ACQUIRE);
	volatile BaldurFlightRec *rec0 = __atomic_load_n(&gFlightRec, __ATOMIC_ACQUIRE);
	if (!base || !rec0 || !ring || ring_cap == 0U || (ring_cap & (ring_cap - 1U)) != 0U) return;
	const uint32_t mask = ring_cap - 1U;
	uint32_t n = ring_pos < ring_cap ? ring_pos : ring_cap;
	if (n > kFlightPanicCap) n = kFlightPanicCap;
	const uint32_t start = ring_pos - n;
	const uint32_t seq = rec0->seq + 1U;
	const uint64_t up  = rec0->uptime_ms;
	const int32_t  cdc = rec0->cpu_dc, gdc = rec0->gpu_dc;
	const uint32_t d0  = rec0->d0_mhz, d1 = rec0->d1_mhz, gcap = rec0->gpu_cap_mhz;
	const uint32_t ct  = rec0->cpu_tier, gt = rec0->gpu_tier, eff = rec0->eff_mode;
	const int32_t  bmv = rec0->batt_mv, bma = rec0->batt_ma, ext = rec0->ext_pwr;

	uint32_t h = 0x811C9DC5U;
	auto mix = [&h](uint32_t v) { h ^= v; h *= 0x01000193U; };
	mix(kFlightMagicPanic); mix(kFlightVersion); mix(seq); mix(1U);
	mix(static_cast<uint32_t>(up)); mix(static_cast<uint32_t>(up >> 32));
	mix(static_cast<uint32_t>(cdc)); mix(static_cast<uint32_t>(gdc));
	mix(d0); mix(d1); mix(gcap); mix(ct); mix(gt);
	mix(static_cast<uint32_t>(bmv)); mix(static_cast<uint32_t>(bma));
	mix(static_cast<uint32_t>(ext)); mix(eff); mix(n);
	for (uint32_t i = 0; i < n; ++i) {
		uint8_t ch = ring[(start + i) & mask];
		h ^= ch;
		h *= 0x01000193U;
	}
	for (uint32_t r = 0; r < kFlightRecReplicas; ++r) {
		volatile BaldurFlightRec *rec = flightReplicaAt(base, r);
		rec->version     = kFlightVersion;
		rec->seq         = seq;
		rec->panic_flag  = 1U;
		rec->uptime_ms   = up;
		rec->cpu_dc      = cdc;
		rec->gpu_dc      = gdc;
		rec->d0_mhz      = d0;
		rec->d1_mhz      = d1;
		rec->gpu_cap_mhz = gcap;
		rec->cpu_tier    = ct;
		rec->gpu_tier    = gt;
		rec->batt_mv     = bmv;
		rec->batt_ma     = bma;
		rec->ext_pwr     = ext;
		rec->eff_mode    = eff;
		rec->panic_len   = n;
		rec->checksum    = h;
		for (uint32_t i = 0; i < n; ++i) {
			rec->panic_text[i] = static_cast<char>(ring[(start + i) & mask]);
		}
		__asm__ volatile("dsb sy" ::: "memory");
		rec->magic       = kFlightMagicPanic;
		__asm__ volatile("dsb sy" ::: "memory");
	}
}

#ifdef KERNEL
static int
baldur_ifpc_trace_read SYSCTL_HANDLER_ARGS
{
	(void)oidp; (void)arg1; (void)arg2;
	auto *base = __atomic_load_n(&gFlightBase, __ATOMIC_ACQUIRE);
	if (!base) return ENXIO;
	GpuTrace current;
	gpuTraceRead(base, current);
	uint64_t hz;
	__asm__ volatile("mrs %0, cntfrq_el0" : "=r"(hz));
	char text[576];
	size_t used = 0;
	for (unsigned i = 0; i < 2; ++i) {
		const auto &v = i ? current : gPrevTrace;
		const auto *t = v.tick;
		const int n = snprintf(text + used, sizeof(text) - used,
		    "%s=%08x window=%u mask=%x pairs=%08x/%08x/%08x hz=%u ticks=%x/%x/%x/%x/%x/%x/%x/%x/%x",
		    i ? " live" : "prev", v.tag, v.window, v.mask, v.pair[0], v.pair[1], v.pair[2],
		    (uint32_t)hz, t[0], t[1], t[2], t[3], t[4], t[5], t[6], t[7], t[8]);
		if (n < 0 || (size_t)n >= sizeof(text) - used) return EOVERFLOW;
		used += (size_t)n;
	}
	return SYSCTL_OUT(req, text, used + 1);
}
SYSCTL_PROC(_hw, OID_AUTO, baldur_ifpc_trace, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    NULL, 0, baldur_ifpc_trace_read, "A", "Previous and live IFPC window in stage order 0/1/2/8/3/4/5/6/7");

static int
baldur_last_flight_read SYSCTL_HANDLER_ARGS
{
	(void)oidp; (void)arg1; (void)arg2;
	char buf[2048];
	size_t n = baldur_get_last_flight(buf, sizeof(buf));
	if (n == 0U) {
		const char empty[] = "none";
		return SYSCTL_OUT(req, empty, sizeof(empty));
	}
	return SYSCTL_OUT(req, buf, n + 1U);
}

SYSCTL_PROC(_hw, OID_AUTO, baldur_last_flight, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    NULL, 0, baldur_last_flight_read, "A",
    "Persistent previous-boot heartbeat or panic tail captured across warm reset");

static int
cf_diag_read SYSCTL_HANDLER_ARGS
{
	(void)oidp;
	(void)arg1;
	(void)arg2;

	char b[2048] = {};

	if (!req->oldptr)
		return SYSCTL_OUT(req, b, sizeof(b));

	size_t n = baldur_cpufreq_format_diag(b, sizeof(b));

	if (n < sizeof(b))
		n += baldur_c4_stats(b + n, sizeof(b) - n);

	return SYSCTL_OUT(req, b, n + 1U);
}

static int
c4_ctl SYSCTL_HANDLER_ARGS
{
	(void)arg1;
	(void)arg2;

	int v = baldur_c4_get();

	if (req->newptr && req->newlen != sizeof(v))
		return EINVAL;

	int e = sysctl_handle_int(oidp, &v, 0, req);

	return (e || !req->newptr) ? e : baldur_c4_set(v);
}

static int
c4_mask_ctl SYSCTL_HANDLER_ARGS
{
	(void)arg1;
	(void)arg2;

	uint32_t v = baldur_c4_mask_get();

	if (req->newptr && req->newlen != sizeof(v))
		return EINVAL;

	int e = sysctl_handle_int(oidp, &v, 0, req);

	return (e || !req->newptr) ? e : baldur_c4_mask_set(v);
}

static int
c4_auto_ctl SYSCTL_HANDLER_ARGS
{
	(void)arg1;
	(void)arg2;

	int v = baldur_c4_auto_get();

	if (req->newptr && req->newlen != sizeof(v))
		return EINVAL;

	int e = sysctl_handle_int(oidp, &v, 0, req);

	return (e || !req->newptr) ? e : baldur_c4_auto_set(v);
}

static int
poweroff_ready_read SYSCTL_HANDLER_ARGS
{
	(void)arg1;
	(void)arg2;
	int v = baldur_poweroff_ready() ? 1 : 0;
	return sysctl_handle_int(oidp, &v, 0, req);
}

extern "C" void
baldur_request_display_sleep(bool lock_screen)
{
	IOLock *l = getAtomicLock(&gSleepReqLock);
	if (!l) return;
	const uint32_t flags = lock_screen ? BALDUR_SLEEP_REQ_LOCK : BALDUR_SLEEP_REQ_MENU;
	uint64_t nowAbs = mach_absolute_time();
	uint64_t debAbs = 0ULL;
	nanoseconds_to_absolutetime(300ULL * NSEC_PER_MSEC, &debAbs);
	IOLockLock(l);
	const uint64_t prevAbs = __atomic_load_n(&gSleepReqLastAbs, __ATOMIC_RELAXED);
	const uint32_t prevFlags = __atomic_load_n(&gSleepReqLastFlags, __ATOMIC_RELAXED);
	if (prevAbs && nowAbs >= prevAbs && (nowAbs - prevAbs) < debAbs && prevFlags == flags) {
		IOLockUnlock(l);
		return;
	}
	const uint64_t cur = __atomic_load_n(&gSleepReqPacked, __ATOMIC_RELAXED);
	const uint64_t nextSeq = (cur >> 8) + 1ULL;
	const uint64_t packed = (nextSeq << 8) | (uint64_t)(flags & 0xFFU);
	__atomic_store_n(&gSleepReqLastAbs, nowAbs, __ATOMIC_RELAXED);
	__atomic_store_n(&gSleepReqLastFlags, flags, __ATOMIC_RELAXED);
	__atomic_store_n(&gSleepReqPacked, packed, __ATOMIC_RELEASE);
	IOLockWakeup(l, (void *)&gSleepReqPacked, false);
	IOLockUnlock(l);
	baldur_boot_log("BALDUR-PM: display sleep request seq=%llu flags=0x%x\n",
	                (unsigned long long)nextSeq, (unsigned)flags);
}

extern "C" void
baldur_on_demand_sleep_request(uint32_t reason)
{
	(void)reason;
	baldur_request_display_sleep(false);
}

static IOLock *gPmStateLock = nullptr;
static volatile uint64_t gPmStateGen = 1ULL;
extern "C" int baldur_power_source_state(void) __attribute__((weak_import));

static uint64_t
pack_pm_state(void)
{
	const uint64_t gen = __atomic_load_n(&gPmStateGen, __ATOMIC_ACQUIRE);
	const uint32_t scrOff = __atomic_load_n(&baldur_screen_state, __ATOMIC_ACQUIRE) & 1U;
	const int ext = (&baldur_power_source_state != nullptr) ? baldur_power_source_state() : 1;
	const uint64_t ac = (ext != 0) ? 1ULL : 0ULL; /* unknown (-1) fails safe as AC */
	return (gen << 8) | (ac << 1) | (uint64_t)scrOff;
}

extern "C" void
baldur_pm_state_notify(void)
{
	IOLock *l = getAtomicLock(&gPmStateLock);
	if (!l) return;
	IOLockLock(l);
	__atomic_fetch_add(&gPmStateGen, 1ULL, __ATOMIC_RELEASE);
	IOLockWakeup(l, (void *)&gPmStateGen, false);
	IOLockUnlock(l);
}

static int
screen_state_read SYSCTL_HANDLER_ARGS
{
	(void)oidp; (void)arg1; (void)arg2;
	int v = (int)(__atomic_load_n(&baldur_screen_state, __ATOMIC_ACQUIRE) & 1U);
	return sysctl_handle_int(oidp, &v, 0, req);
}

static int
pm_wait_ctl SYSCTL_HANDLER_ARGS
{
	(void)oidp; (void)arg1; (void)arg2;
	IOLock *l = getAtomicLock(&gPmStateLock);
	if (!l) return ENOMEM;
	uint64_t cur = pack_pm_state();
	if (!req->newptr) {
		/* Non-blocking read for `sysctl -a` / `sysctl hw`. */
		return SYSCTL_OUT(req, &cur, sizeof(cur));
	}
	uint64_t seen = cur;
	if (req->newlen != sizeof(seen)) return EINVAL;
	int err = SYSCTL_IN(req, &seen, sizeof(seen));
	if (err) return err;
	cur = pack_pm_state();
	if (cur == seen) {
		uint64_t dl = 0ULL;
		clock_interval_to_deadline(30000U, NSEC_PER_MSEC, &dl);
		IOLockLock(l);
		cur = pack_pm_state();
		int wr = THREAD_AWAKENED;
		if (cur == seen) {
			wr = IOLockSleepDeadline(l, (void *)&gPmStateGen, dl, THREAD_INTERRUPTIBLE);
			cur = pack_pm_state();
		}
		IOLockUnlock(l);
		if (wr == THREAD_INTERRUPTED && cur == seen) {
			return EINTR;
		}
	}
	return SYSCTL_OUT(req, &cur, sizeof(cur));
}

static int
sleep_req_read SYSCTL_HANDLER_ARGS
{
	(void)oidp; (void)arg1; (void)arg2;
	uint64_t v = __atomic_load_n(&gSleepReqPacked, __ATOMIC_ACQUIRE);
	return SYSCTL_OUT(req, &v, sizeof(v));
}

static int
sleep_wait_ctl SYSCTL_HANDLER_ARGS
{
	(void)oidp; (void)arg1; (void)arg2;
	IOLock *l = getAtomicLock(&gSleepReqLock);
	if (!l) return ENOMEM;
	uint64_t cur = __atomic_load_n(&gSleepReqPacked, __ATOMIC_ACQUIRE);
	if (!req->newptr) {
		/* Non-blocking read for `sysctl -a` / `sysctl hw`. Only callers passing
		 * `seen` via newptr (e.g. baldur-powerd) block for the next sleep event. */
		return SYSCTL_OUT(req, &cur, sizeof(cur));
	}
	uint64_t seen = cur;
	if (req->newlen != sizeof(seen)) return EINVAL;
	int err = SYSCTL_IN(req, &seen, sizeof(seen));
	if (err) return err;
	cur = __atomic_load_n(&gSleepReqPacked, __ATOMIC_ACQUIRE);
	if (cur == seen) {
		uint64_t dl = 0ULL;
		clock_interval_to_deadline(30000U, NSEC_PER_MSEC, &dl);
		IOLockLock(l);
		cur = __atomic_load_n(&gSleepReqPacked, __ATOMIC_ACQUIRE);
		int wr = THREAD_AWAKENED;
		if (cur == seen) {
			wr = IOLockSleepDeadline(l, (void *)&gSleepReqPacked, dl, THREAD_INTERRUPTIBLE);
			cur = __atomic_load_n(&gSleepReqPacked, __ATOMIC_ACQUIRE);
		}
		IOLockUnlock(l);
		if (wr == THREAD_INTERRUPTED && cur == seen) {
			return EINTR;
		}
	}
	return SYSCTL_OUT(req, &cur, sizeof(cur));
}

static int
hypervisor_read SYSCTL_HANDLER_ARGS
{
	(void)oidp; (void)arg1; (void)arg2;
	char text[384];
	size_t n = baldur_hypervisor_status(text, sizeof(text));
	return SYSCTL_OUT(req, text, n + 1);
}

SYSCTL_PROC(_hw, OID_AUTO, baldur_hypervisor,
    CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    NULL, 0, hypervisor_read, "A",
    "Current EL and SMCCC vendor hypervisor identity");

static IOLock *gBaldurRmLock = nullptr;
static char gBaldurRmStatus[1152] = "step=idle";

static int
rm_status_read SYSCTL_HANDLER_ARGS
{
	(void)oidp; (void)arg1; (void)arg2;
	IOLock *l = getAtomicLock(&gBaldurRmLock);
	if (!l) return ENOMEM;
	char text[sizeof(gBaldurRmStatus)];
	IOLockLock(l);
	size_t n = strlcpy(text, gBaldurRmStatus, sizeof(text));
	IOLockUnlock(l);
	return SYSCTL_OUT(req, text, n + 1);
}

static int
rm_probe_ctl SYSCTL_HANDLER_ARGS
{
	(void)oidp; (void)arg1; (void)arg2;
	int mode = 0;
	int err = sysctl_handle_int(oidp, &mode, 0, req);
	if (err || !req->newptr) return err;
	if (mode < 1 || mode > 7) return EINVAL;
	IOLock *l = getAtomicLock(&gBaldurRmLock);
	if (!l) return ENOMEM;
	IOLockLock(l);
	err = baldur_rm_probe(mode, gBaldurRmStatus, sizeof(gBaldurRmStatus));
	IOLockUnlock(l);
	return err;
}

SYSCTL_PROC(_hw, OID_AUTO, baldur_rm_status,
    CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    NULL, 0, rm_status_read, "A", "Last Gunyah RM request status");
SYSCTL_PROC(_hw, OID_AUTO, baldur_rm_probe,
    CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    NULL, 0, rm_probe_ctl, "I", "Gunyah RM: 1 current ID, 2 dynamic ID, 3 share RAM, 4 init VM, 5 run fixed guest, 6 EL0 task and virtual timer, 7 virtual IRQ");

static int
vm_option_ctl SYSCTL_HANDLER_ARGS
{
	(void)arg1;
	auto option = arg2 ? baldur_vm_wake_irq : baldur_vm_pool;
	IOLock *l = getAtomicLock(&gBaldurRmLock);
	if (!l) return ENOMEM;
	IOLockLock(l);
	int mode = option(-1);
	IOLockUnlock(l);
	int err = sysctl_handle_int(oidp, &mode, 0, req);
	if (err || !req->newptr) return err;
	if (mode < 0 || mode > 1) return EINVAL;
	IOLockLock(l);
	option(mode);
	IOLockUnlock(l);
	return 0;
}
SYSCTL_PROC(_hw, OID_AUTO, baldur_vm_pool,
    CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    NULL, 0, vm_option_ctl, "I", "Cache one reclaimed Linux guest (0 releases and disables)");
SYSCTL_PROC(_hw, OID_AUTO, baldur_vm_wake_irq,
    CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    NULL, 1, vm_option_ctl, "I", "Use RM proxy wake interrupts for Linux vCPUs (0 polls)");

// One write plus a result in the same system call. The existing RM mutex
// serializes diagnostics and jobs. Copy in and out without holding it.
static int
vm_run_ctl SYSCTL_HANDLER_ARGS
{
	(void)oidp; (void)arg1;
	const bool linuxBoot = arg2 == 1;
	if (!req->newptr) {
		if (req->oldptr) return EINVAL;
		return SYSCTL_OUT(req, nullptr, sizeof(BaldurVmReply));
	}
	if (!req->oldptr || req->oldlen < sizeof(BaldurVmReply)) return EINVAL;
	const size_t bytes = req->newlen;
	if (linuxBoot) {
		if (bytes < sizeof(BaldurLinuxRequest) + 64 ||
		    bytes > sizeof(BaldurLinuxRequest) + BALDUR_LINUX_IMAGE) return EINVAL;
	} else if (bytes != sizeof(BaldurVmRequest)) return EINVAL;
	IOLock *l = getAtomicLock(&gBaldurRmLock);
	if (!l) return ENOMEM;
	auto *request = static_cast<uint8_t *>(IOMallocData(bytes));
	if (!request) return ENOMEM;
	auto *reply = static_cast<BaldurVmReply *>(IOMallocZeroData(sizeof(BaldurVmReply)));
	int err = reply ? SYSCTL_IN(req, request, bytes) : ENOMEM;
	if (!err) {
		IOLockLock(l);
		if (linuxBoot)
			err = baldur_linux_run(&request, bytes, reply, gBaldurRmStatus, sizeof(gBaldurRmStatus));
		else
			err = baldur_vm_run(reinterpret_cast<const BaldurVmRequest *>(request), reply,
			                    gBaldurRmStatus, sizeof(gBaldurRmStatus));
		IOLockUnlock(l);
		if (!err) err = SYSCTL_OUT(req, reply, sizeof(*reply));
	}
	if (reply) IOFreeData(reply, sizeof(*reply));
	if (request) IOFreeData(request, bytes);
	return err;
}
SYSCTL_PROC(_hw, OID_AUTO, baldur_vm_linux,
    CTLTYPE_OPAQUE | CTLFLAG_RW | CTLFLAG_LOCKED,
    NULL, 1, vm_run_ctl, "S,BaldurVmReply", "Boot an arm64 Linux Image and return its ramoops console");
SYSCTL_PROC(_hw, OID_AUTO, baldur_vm_run,
    CTLTYPE_OPAQUE | CTLFLAG_RW | CTLFLAG_LOCKED,
    NULL, 0, vm_run_ctl, "S,BaldurVmReply", "Run an AArch64 workload in a Gunyah guest");

SYSCTL_PROC(_hw, OID_AUTO, baldur_cpufreq_diag,
    CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    NULL, 0, cf_diag_read, "A",
    "PDP limits, OPP records and C4 counters");

SYSCTL_PROC(_hw, OID_AUTO, baldur_psci_c4,
    CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    NULL, 0, c4_ctl, "I",
    "0 WFI, 1 eligible per-core retention");

SYSCTL_PROC(_hw, OID_AUTO, baldur_psci_c4_auto,
    CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    NULL, 0, c4_auto_ctl, "I",
    "0 manual C4, 1 auto-enable C4 on screen-off or Low Power Mode");

SYSCTL_PROC(_hw, OID_AUTO, baldur_psci_c4_mask,
    CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    NULL, 0, c4_mask_ctl, "IU",
    "Eligible logical CPU bitmask for per-core C4 retention (writable when C4=0)");

SYSCTL_PROC(_hw, OID_AUTO, baldur_poweroff_ready,
    CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED,
    NULL, 0, poweroff_ready_read, "I",
    "1 when PSCI SYSTEM_OFF (0x84000008) is installed for soft poweroff");

SYSCTL_PROC(_hw, OID_AUTO, baldur_sleep_req,
    CTLTYPE_QUAD | CTLFLAG_RD | CTLFLAG_LOCKED,
    NULL, 0, sleep_req_read, "Q",
    "Latest display sleep/lock request ((seq << 8) | flags)");

SYSCTL_PROC(_hw, OID_AUTO, baldur_sleep_wait,
    CTLTYPE_QUAD | CTLFLAG_RW | CTLFLAG_LOCKED,
    NULL, 0, sleep_wait_ctl, "Q",
    "Blocking wait for next display sleep/lock request (input=last seen, output=latest)");

SYSCTL_PROC(_hw, OID_AUTO, baldur_screen_state,
    CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED,
    NULL, 0, screen_state_read, "I",
    "0 screen ON, 1 screen OFF");

SYSCTL_PROC(_hw, OID_AUTO, baldur_pm_wait,
    CTLTYPE_QUAD | CTLFLAG_RW | CTLFLAG_LOCKED,
    NULL, 0, pm_wait_ctl, "Q",
    "Blocking wait for screen/AC power state change ((gen << 8) | (ac << 1) | screen_off)");
#endif

extern "C" size_t
baldur_get_boot_reset_reason(char *buf, size_t cap)
{
	if (!buf || cap == 0U || gBootResetReason[0] == '\0') {
		return 0U;
	}
	return strlcpy(buf, gBootResetReason, cap);
}

extern "C" void
baldur_platform_ipc_start(void)
{
	if (__atomic_exchange_n(&gIpcStarted, 1U, __ATOMIC_ACQ_REL)) {
		return;
	}
	(void)getAtomicLock(&gPwrLock);
	(void)getAtomicLock(&gSpmiLock);
	(void)getAtomicLock(&gSmmuLock);
	(void)getAtomicLock(&gTlmmLock);
	(void)getAtomicLock(&gUfsLock);
#ifdef KERNEL
	(void)getAtomicLock(&gSleepReqLock);
	(void)getAtomicLock(&gPmStateLock);
	if (&baldur_demand_sleep_hook != nullptr) {
		__atomic_store_n(&baldur_demand_sleep_hook, &baldur_on_demand_sleep_request, __ATOMIC_RELEASE);
	}
#endif
	baldur_boot_log("BALDUR-IPC: SM8850P platform core online\n");
	baldur_log_boot_reset_reason_once();
	baldur_cpufreq_schedule_start();
	baldur_c4_prepare();
	baldur_memlat_schedule_start();
#ifdef KERNEL
	baldur_sleep_start();
#endif
}

/* ---- Refcounted WCN7860 Power Manager ---- */

extern "C" int
baldur_wcn_power_get(unsigned radio)
{
	if (radio > BALDUR_WCN_BT) return -EINVAL;
	IOLock *l = getAtomicLock(&gPwrLock);
	if (!l) return -ENOMEM;
	IOLockLock(l);

	const uint32_t bit = (1U << radio);
	if ((gWcnOwners & bit) != 0U) {
		IOLockUnlock(l);
		return 0;
	}
	const bool firstOwner = (gWcnOwners == 0U);
	if (radio == BALDUR_WCN_WLAN && (gWcnOwners & BALDUR_WCN_OWNER_BT) == 0U) {
		(void)baldur_spmi_set_gpio(1U, BALDUR_SPMI_BT_EN_PPID, 1U, 0x00U, false);
	}

	RegWin dbW = {}, rscW = {};
	if (!mapWin(dbW, BALDUR_CMD_DB_PA, BALDUR_CMD_DB_SIZE) ||
	    !mapWin(rscW, BALDUR_APPS_RSC_DRV2_PA, BALDUR_APPS_RSC_DRV2_SIZE)) {
		unmapWin(rscW); unmapWin(dbW);
		IOLockUnlock(l);
		return -ENOMEM;
	}

	int rc = 0;
	if (firstOwner) {
		uint32_t mask = 0U;
		for (size_t i = 0; i < 6U; ++i) {
			if (voteOneVrm(dbW.va, rscW.va, kSharedWcnRails[i].name,
			               kSharedWcnRails[i].alt_name, kSharedWcnRails[i].mv,
			               kSharedWcnRails[i].mode, true)) {
				mask |= (1U << i);
			} else {
				rc = -EIO;
			}
			IOSleep(5);
		}
		uint32_t wcal = cmdDbFind(dbW.va, "vrm.wcal");
		if (wcal) {
			uint32_t a = wcal + 4U, v = 1U;
			(void)rscSendActive(rscW.va, &a, &v, 1U);
		}
		static const char *const kRfClks[] = { "C1A_E0", "rfclka1", "rfclkd1", "rfclk1" };
		for (size_t i = 0; i < 4U; ++i) {
			uint32_t rf = cmdDbFind(dbW.va, kRfClks[i]);
			if (rf) {
				uint32_t a = rf + 4U, v = 1U;
				(void)rscSendActive(rscW.va, &a, &v, 1U);
				break;
			}
		}
		gWcnRailMask = (gWcnRailMask & ~0x3FU) | mask;
	}

	if (rc == 0 && radio == BALDUR_WCN_WLAN) {
		if (voteOneVrm(dbW.va, rscW.va, kWlanAntRail.name, kWlanAntRail.alt_name,
		               kWlanAntRail.mv, kWlanAntRail.mode, true)) {
			gWcnRailMask |= (1U << 6);
		}
		IOSleep(5);
		uint32_t qpc = cmdDbFind(dbW.va, "QPC0");
		if (qpc) {
			uint32_t v = (1U << 30) | (1U << 29) | (0x400U << 14) | 0x400U;
			(void)rscSendActive(rscW.va, &qpc, &v, 1U);
		}
	} else if (rc == 0 && radio == BALDUR_WCN_BT) {
		if (voteOneVrm(dbW.va, rscW.va, kBtAntRail.name, kBtAntRail.alt_name,
		               kBtAntRail.mv, kBtAntRail.mode, true)) {
			gWcnRailMask |= (1U << 7);
		}
		IOSleep(5);
	}

	if (rc == 0) {
		gWcnOwners |= bit;
	}
	unmapWin(rscW); unmapWin(dbW);
	IOLockUnlock(l);
	baldur_boot_log("BALDUR-PWR: WCN get radio=%u owners=0x%x mask=0x%02x rc=%d\n",
	                radio, gWcnOwners, gWcnRailMask, rc);
	return rc;
}

extern "C" int
baldur_wcn_power_put(unsigned radio)
{
	if (radio > BALDUR_WCN_BT) return -EINVAL;
	IOLock *l = getAtomicLock(&gPwrLock);
	if (!l) return -ENOMEM;
	IOLockLock(l);

	const uint32_t bit = (1U << radio);
	if ((gWcnOwners & bit) == 0U) {
		IOLockUnlock(l);
		return 0;
	}
	gWcnOwners &= ~bit;

	RegWin dbW = {}, rscW = {};
	if (!mapWin(dbW, BALDUR_CMD_DB_PA, BALDUR_CMD_DB_SIZE) ||
	    !mapWin(rscW, BALDUR_APPS_RSC_DRV2_PA, BALDUR_APPS_RSC_DRV2_SIZE)) {
		unmapWin(rscW); unmapWin(dbW);
		IOLockUnlock(l);
		return -ENOMEM;
	}

	if (radio == BALDUR_WCN_WLAN) {
		(void)voteOneVrm(dbW.va, rscW.va, kWlanAntRail.name, kWlanAntRail.alt_name, 0U, 0U, false);
		gWcnRailMask &= ~(1U << 6);
	} else if (gWcnOwners == 0U) {
		(void)voteOneVrm(dbW.va, rscW.va, kBtAntRail.name, kBtAntRail.alt_name, 0U, 0U, false);
		gWcnRailMask &= ~(1U << 7);
	}

	if (gWcnOwners == 0U) {
		for (int i = 5; i >= 0; --i) {
			(void)voteOneVrm(dbW.va, rscW.va, kSharedWcnRails[i].name,
			                 kSharedWcnRails[i].alt_name, 0U, 0U, false);
			IOSleep(2);
		}
		gWcnRailMask = 0U;
	}
	unmapWin(rscW); unmapWin(dbW);
	IOLockUnlock(l);
	return 0;
}

extern "C" unsigned baldur_wcn_power_owners(void) { return gWcnOwners; }
extern "C" uint32_t baldur_wcn_power_rail_mask(void) { return gWcnRailMask; }

extern "C" int
baldur_wcn_set_bt_en(bool high)
{
	return baldur_spmi_set_gpio(1U, BALDUR_SPMI_BT_EN_PPID, 1U, high ? 0x80U : 0x00U, false);
}

extern "C" int
baldur_wcn_vote_pcie0_phy_rails(uint32_t *mask_out)
{
	IOLock *l = getAtomicLock(&gPwrLock);
	if (!l) return -ENOMEM;
	IOLockLock(l);
	RegWin dbW = {}, rscW = {};
	if (!mapWin(dbW, BALDUR_CMD_DB_PA, BALDUR_CMD_DB_SIZE) ||
	    !mapWin(rscW, BALDUR_APPS_RSC_DRV2_PA, BALDUR_APPS_RSC_DRV2_SIZE)) {
		unmapWin(rscW); unmapWin(dbW);
		IOLockUnlock(l);
		return -ENOMEM;
	}
	uint32_t mask = 0U;
	for (size_t i = 0; i < 2U; ++i) {
		if (voteOneVrm(dbW.va, rscW.va, kPcie0PhyRails[i].name, kPcie0PhyRails[i].alt_name,
		               kPcie0PhyRails[i].mv, kPcie0PhyRails[i].mode, true)) {
			mask |= (1U << i);
		}
		IOSleep(2);
	}
	unmapWin(rscW); unmapWin(dbW);
	IOLockUnlock(l);
	if (mask_out) *mask_out = mask;
	return (mask == 3U) ? 0 : -EIO;
}

extern "C" int
baldur_rpmh_vote_vrm(const char *name, const char *alt_name,
                     uint32_t mv, uint32_t mode, bool enable)
{
	IOLock *l = getAtomicLock(&gPwrLock);
	if (!l) return -ENOMEM;
	IOLockLock(l);
	RegWin dbW = {}, rscW = {};
	if (!mapWin(dbW, BALDUR_CMD_DB_PA, BALDUR_CMD_DB_SIZE) ||
	    !mapWin(rscW, BALDUR_APPS_RSC_DRV2_PA, BALDUR_APPS_RSC_DRV2_SIZE)) {
		unmapWin(rscW); unmapWin(dbW);
		IOLockUnlock(l);
		return -ENOMEM;
	}
	bool ok = voteOneVrm(dbW.va, rscW.va, name, alt_name, mv, mode, enable);
	unmapWin(rscW); unmapWin(dbW);
	IOLockUnlock(l);
	return ok ? 0 : -EIO;
}

extern "C" int
baldur_rpmh_vote_clk(const char *name, const char *alt_name, bool enable)
{
	IOLock *l = getAtomicLock(&gPwrLock);
	if (!l) return -ENOMEM;
	IOLockLock(l);
	RegWin dbW = {}, rscW = {};
	if (!mapWin(dbW, BALDUR_CMD_DB_PA, BALDUR_CMD_DB_SIZE) ||
	    !mapWin(rscW, BALDUR_APPS_RSC_DRV2_PA, BALDUR_APPS_RSC_DRV2_SIZE)) {
		unmapWin(rscW); unmapWin(dbW);
		IOLockUnlock(l);
		return -ENOMEM;
	}
	uint32_t addr = cmdDbFind(dbW.va, name);
	if (!addr && alt_name) addr = cmdDbFind(dbW.va, alt_name);
	bool ok = false;
	if (addr) {
		uint32_t a = addr + 4U, v = enable ? 1U : 0U;
		ok = rscSendActive(rscW.va, &a, &v, 1U);
	}
	unmapWin(rscW); unmapWin(dbW);
	IOLockUnlock(l);
	return ok ? 0 : -EIO;
}

extern "C" bool
baldur_rpmh_mdp_boost(bool enable)
{
	IOLock *l = getAtomicLock(&gPwrLock);
	if (!l) return false;
	IOLockLock(l);
	RegWin rsc = {};
	bool ok = !enable && !gMdpRail.held;
	if (!ok) {
		if (!resolveMdpRail(gMdpRail)) {
			baldur_boot_log("BALDUR-PWR: MDP missing mmcx.lvl or TURBO corner\n");
		} else if (mapWin(rsc, BALDUR_APPS_RSC_DRV2_PA, BALDUR_APPS_RSC_DRV2_SIZE) &&
		           acquireDrv2Lock(2000U)) {
			ok = mdpVoteLocked(rsc.va, gMdpRail, enable);
			releaseDrv2Lock();
		} else {
			baldur_boot_log("BALDUR-PWR: MDP DRV2 unavailable\n");
		}
		unmapWin(rsc);
	}
	IOLockUnlock(l);
	return ok;
}

extern "C" uint32_t
baldur_adsp_boot_state(void)
{
	return __atomic_load_n(&gAdspBootState, __ATOMIC_ACQUIRE);
}

extern "C" void
baldur_adsp_set_boot_state(uint32_t state)
{
	__atomic_store_n(&gAdspBootState, state, __ATOMIC_RELEASE);
}

extern "C" int
baldur_rpmh_vote_audio_rails(uint32_t *mask_out)
{
	uint32_t mask = 0U;
	for (size_t i = 0; i < 4U; ++i) {
		if (baldur_rpmh_vote_vrm(kAudioRails[i].name, kAudioRails[i].alt_name,
		                         kAudioRails[i].mv, kAudioRails[i].mode, true) == 0) {
			mask |= (1U << i);
		}
		IOSleep(2);
	}
	if (mask_out) *mask_out = mask;
	return (mask & 1U) ? 0 : -EIO;
}

extern "C" int
baldur_rpmh_vote_usb_rails(uint32_t *mask_out)
{
	uint32_t mask = 0U;
	for (size_t i = 0; i < 4U; ++i) {
		if (baldur_rpmh_vote_vrm(kUsbRails[i].name, kUsbRails[i].alt_name,
		                         kUsbRails[i].mv, kUsbRails[i].mode, true) == 0) {
			mask |= (1U << i);
		}
		IOSleep(2);
	}
	if (mask_out) *mask_out = mask;
	return (mask == 0xFU) ? 0 : -EIO;
}

extern "C" int
baldur_rpmh_vote_camera_rails(bool rear, bool enable)
{
	const RailSpec *rails = rear ? kRearCamRails : kFrontCamRails;
	const size_t n = rear ? 6U : 5U;
	int errs = 0;
	for (size_t i = 0; i < n; ++i) {
		if (baldur_rpmh_vote_vrm(rails[i].name, rails[i].alt_name,
		                         rails[i].mv, rails[i].mode, enable) != 0) {
			++errs;
		}
		IOSleep(2);
	}
	(void)baldur_rpmh_vote_clk(BALDUR_CAM_MCLK_CLK_NAME, "divclk1", enable);
	return errs ? -EIO : 0;
}

extern "C" int
baldur_rpmh_vote_cam_rear_sensor_rails(bool enable, uint32_t *mask)
{
	/* VIO, VANA, VAF. VDIG is already supplied by the panel's L11B. */
	static const unsigned order[] = { 0, 2, 3 };
	if (!mask) return -EINVAL;
	int rc = 0;
	for (unsigned i = 0; i < 3; ++i) {
		const unsigned idx = order[enable ? i : 2 - i];
		const RailSpec &rail = kRearCamRails[idx];
		const uint32_t bit = 1U << idx;
		/* Include an attempted vote in cleanup even if its ACK timed out. */
		if (enable) *mask |= bit;
		else if (!(*mask & bit)) continue;
		int err = baldur_rpmh_vote_vrm(rail.name, rail.alt_name, rail.mv, rail.mode, enable);
		IOSleep(2);
		if (err != 0) {
			if (enable) return err;
			if (!rc) rc = err;
		} else if (!enable) {
			*mask &= ~bit;
		}
	}
	return rc;
}

extern "C" int
baldur_rpmh_vote_cam_front_isolated_rails(bool enable)
{
	int errs = 0;
	if (enable) {
		/* Power up VANA -> VDIG -> VIO, then enable C11A_E0 (RPMH_DIV_CLK1 19.2 MHz). */
		for (size_t i = 0; i < 3U; ++i) {
			if (baldur_rpmh_vote_vrm(kFrontCamIsolatedRails[i].name,
			                         kFrontCamIsolatedRails[i].alt_name,
			                         kFrontCamIsolatedRails[i].mv,
			                         kFrontCamIsolatedRails[i].mode, true) != 0) {
				++errs;
			}
			IOSleep(2);
		}
		if (baldur_rpmh_vote_clk(BALDUR_CAM_MCLK_CLK_NAME, "divclk1", true) != 0) {
			++errs;
		}
	} else {
		/* Disable clock first, then power down VIO -> VDIG -> VANA (strict reverse order). */
		(void)baldur_rpmh_vote_clk(BALDUR_CAM_MCLK_CLK_NAME, "divclk1", false);
		for (int i = 2; i >= 0; --i) {
			if (baldur_rpmh_vote_vrm(kFrontCamIsolatedRails[i].name,
			                         kFrontCamIsolatedRails[i].alt_name,
			                         kFrontCamIsolatedRails[i].mv,
			                         kFrontCamIsolatedRails[i].mode, false) != 0) {
				++errs;
			}
			IOSleep(2);
		}
	}
	return errs ? -EIO : 0;
}

namespace {
constexpr uint32_t kMmOwnerVideo = (1U << 0);
constexpr uint32_t kMmOwnerCam   = (1U << 1);
constexpr uint32_t kMmOwnerCdsp  = (1U << 2);

static QcomRpmhResource gMxcArc = {};
static uint32_t gMxcNom = 0U, gMxcRestore = 0U;
static uint32_t gMm1Addr = 0U;
static uint32_t gMxcOwnerMask = 0U;
static uint32_t gMm1OwnerMask = 0U;

void ensureMxcAndMm1Locked()
{
	if (gMxcArc.address && gMm1Addr) return;
	RegWin db = {};
	if (!mapWin(db, BALDUR_CMD_DB_PA, BALDUR_CMD_DB_SIZE)) return;
	if (!gMm1Addr) gMm1Addr = cmdDbFind(db.va, "MM1");
	auto *copy = static_cast<uint8_t *>(IOMallocData(BALDUR_CMD_DB_SIZE));
	if (copy) {
		for (uint32_t i = 0; i < BALDUR_CMD_DB_SIZE; i += 4U) {
			const uint32_t w = rd32(db.va, i);
			memcpy(copy + i, &w, sizeof(w));
		}
		QcomRpmhResource r = {};
		if (!gMxcArc.address &&
		    qcom_cmd_db_find(copy, BALDUR_CMD_DB_SIZE, "mxc.lvl", &r) == 0 &&
		    r.address && r.level_count) {
			uint32_t nomIdx = 0U;
			if (qcom_rpmh_level_index(&r, 256U, &nomIdx) == 0) {
				gMxcArc = r;
				gMxcNom = nomIdx;
			}
		}
		IOFreeData(copy, BALDUR_CMD_DB_SIZE);
	}
	unmapWin(db);
}

int voteSharedMmRails(uint32_t ownerBit, bool enable)
{
	IOLock *l = getAtomicLock(&gPwrLock);
	if (!l) return -ENOMEM;
	IOLockLock(l);

	if (!resolveMdpRail(gMdpRail)) {
		IOLockUnlock(l);
		return -ENOENT;
	}
	ensureMxcAndMm1Locked();

	RegWin rsc = {};
	if (!mapWin(rsc, BALDUR_APPS_RSC_DRV2_PA, BALDUR_APPS_RSC_DRV2_SIZE) ||
	    !acquireDrv2Lock(2000U)) {
		unmapWin(rsc);
		IOLockUnlock(l);
		return -EBUSY;
	}

	bool ok = true;
	if (enable) {
		const bool firstMxc = (gMxcOwnerMask == 0U);
		/* Raise mmcx.lvl to at least NOM (256), never lowering active MDP TURBO. */
		uint32_t curMmcx = ~0U;
		if (rscTransferLocked(rsc.va, &gMdpRail.arc.address, nullptr, 1U, &curMmcx) &&
		    curMmcx < gMdpRail.arc.level_count) {
			if (curMmcx < gMdpRail.nom) {
				ok = rscTransferLocked(rsc.va, &gMdpRail.arc.address, &gMdpRail.nom, 1U) && ok;
			}
		} else {
			ok = false;
		}
		if (gMxcArc.address) {
			uint32_t curMxc = ~0U;
			if (rscTransferLocked(rsc.va, &gMxcArc.address, nullptr, 1U, &curMxc) &&
			    curMxc < gMxcArc.level_count && curMxc < gMxcNom) {
				if (firstMxc) gMxcRestore = curMxc;
				(void)rscTransferLocked(rsc.va, &gMxcArc.address, &gMxcNom, 1U);
			} else if (firstMxc && curMxc < gMxcArc.level_count) {
				gMxcRestore = curMxc;
			}
		}
		if (gMm1Addr) {
			const uint32_t vote = 0x60000001U;
			(void)rscTransferLocked(rsc.va, &gMm1Addr, &vote, 1U);
		}
		if (ok) {
			gMxcOwnerMask |= ownerBit;
			gMm1OwnerMask |= ownerBit;
		}
	} else {
		const bool wasMxc = (gMxcOwnerMask & ownerBit) != 0U;
		const bool wasMm1 = (gMm1OwnerMask & ownerBit) != 0U;
		gMxcOwnerMask &= ~ownerBit;
		gMm1OwnerMask &= ~ownerBit;
		if (wasMm1 && gMm1OwnerMask == 0U && gMm1Addr) {
			const uint32_t vote = 0U;
			(void)rscTransferLocked(rsc.va, &gMm1Addr, &vote, 1U);
		}
		if (wasMxc && gMxcOwnerMask == 0U && gMxcArc.address) {
			(void)rscTransferLocked(rsc.va, &gMxcArc.address, &gMxcRestore, 1U);
		}
		/* Never lower mmcx.lvl below display NOM / active MDP boost. */
	}

	releaseDrv2Lock();
	unmapWin(rsc);
	IOLockUnlock(l);
	return ok ? 0 : -EIO;
}
} /* namespace */

extern "C" int
baldur_rpmh_vote_video_rails(bool enable)
{
	return voteSharedMmRails(kMmOwnerVideo, enable);
}

extern "C" int
baldur_rpmh_vote_camcc_rails(bool enable)
{
	return voteSharedMmRails(kMmOwnerCam, enable);
}

static bool gCdspProxyActive = false;

/* Report the APPS votes, not physical voltages. The CDSP proxy can
 * temporarily raise CX. Do not rely on that transient vote. */
extern "C" int
baldur_rpmh_gmu_read(uint32_t *cx, uint32_t *mx)
{
	IOLock *l = getAtomicLock(&gPwrLock);
	if (!l || !IOLockTryLock(l)) return EBUSY;
	RegWin db = {}, rsc = {};
	int rc = EBUSY;
	if (!gCdspProxyActive && mapWin(db, BALDUR_CMD_DB_PA, BALDUR_CMD_DB_SIZE) &&
	    mapWin(rsc, BALDUR_APPS_RSC_DRV2_PA, BALDUR_APPS_RSC_DRV2_SIZE)) {
		const uint32_t c = cmdDbFind(db.va, "cx.lvl"), m = cmdDbFind(db.va, "mx.lvl");
		if (c && m && acquireDrv2Lock(1U)) {
			rc = rscTransferLocked(rsc.va, &c, nullptr, 1U, cx) &&
			     rscTransferLocked(rsc.va, &m, nullptr, 1U, mx) ? 0 : EIO;
			releaseDrv2Lock();
		}
	}
	unmapWin(rsc);
	unmapWin(db);
	IOLockUnlock(l);
	return rc;
}

extern "C" int
baldur_rpmh_vote_cdsp_proxy(bool enable)
{
	IOLock *l = getAtomicLock(&gPwrLock);
	if (!l) return -ENOMEM;
	IOLockLock(l);

	static bool gCdspResResolved = false;
	static QcomRpmhResource gCxArc = {}, gNspArc = {}, gXoArc = {};
	static uint32_t gCxTarget = 0U, gCxRestore = 0U;
	static uint32_t gMxcMax = 0U;
	static uint32_t gNspTarget = 0U, gXoTarget = 0U;
	static uint32_t gBcmCo0 = 0U, gBcmSh1 = 0U, gBcmSh0 = 0U, gBcmMc0 = 0U;

	ensureMxcAndMm1Locked();
	if (!gCdspResResolved) {
		RegWin db = {};
		if (mapWin(db, BALDUR_CMD_DB_PA, BALDUR_CMD_DB_SIZE)) {
			/* SM8850P Kaanapali CDSP interconnect path (kaanapali.dtsi + kaanapali.c):
			 *   nsp_noc MASTER_CDSP_PROC -> mc_virt SLAVE_EBI1
			 *   BCMs: CO0 (nsp_noc, enable_mask=BIT(0)), SH1 (gem_noc, enable_mask=BIT(0)),
			 *         SH0 (llcc), MC0 (ebi). */
			gBcmCo0 = cmdDbFind(db.va, "CO0");
			gBcmSh1 = cmdDbFind(db.va, "SH1");
			gBcmSh0 = cmdDbFind(db.va, "SH0");
			gBcmMc0 = cmdDbFind(db.va, "MC0");
			auto *copy = static_cast<uint8_t *>(IOMallocData(BALDUR_CMD_DB_SIZE));
			if (copy) {
				for (uint32_t i = 0; i < BALDUR_CMD_DB_SIZE; i += 4U) {
					const uint32_t w = rd32(db.va, i);
					memcpy(copy + i, &w, sizeof(w));
				}
				/* Match upstream qcom_q6v5_pas.c (INT_MAX) & wuji_adsp_pas_proto.c (0xFFFFFFFFU):
				 * vote MAX corner (level_count - 1) on all CDSP proxy rails during cold-boot. */
				QcomRpmhResource r = {};
				if (qcom_cmd_db_find(copy, BALDUR_CMD_DB_SIZE, "cx.lvl", &r) == 0 &&
				    r.address && r.level_count) {
					gCxArc = r;
					gCxTarget = r.level_count - 1U;
				}
				memset(&r, 0, sizeof(r));
				if (qcom_cmd_db_find(copy, BALDUR_CMD_DB_SIZE, "nsp.lvl", &r) == 0 &&
				    r.address && r.level_count) {
					gNspArc = r;
					gNspTarget = r.level_count - 1U;
				}
				memset(&r, 0, sizeof(r));
				if (qcom_cmd_db_find(copy, BALDUR_CMD_DB_SIZE, "xo.lvl", &r) == 0 &&
				    r.address && r.level_count) {
					gXoArc = r;
					gXoTarget = r.level_count - 1U;
				}
				IOFreeData(copy, BALDUR_CMD_DB_SIZE);
			}
			unmapWin(db);
			gMxcMax = (gMxcArc.address && gMxcArc.level_count) ? (gMxcArc.level_count - 1U) : gMxcNom;
			gCdspResResolved = true;
		}
	}

	if (!gNspArc.address || !gCxArc.address) {
		IOLockUnlock(l);
		return -ENOENT;
	}

	RegWin rsc = {};
	if (!mapWin(rsc, BALDUR_APPS_RSC_DRV2_PA, BALDUR_APPS_RSC_DRV2_SIZE) ||
	    !acquireDrv2Lock(2000U)) {
		unmapWin(rsc);
		IOLockUnlock(l);
		return -EBUSY;
	}

	bool ok = true;
	uint32_t cxPrev = 0U, mxcPrev = 0U;
	bool co0Ok = false, sh1Ok = false, sh0Ok = false, mc0Ok = false;
	if (enable) {
		if (!gCdspProxyActive) {
			if (gXoArc.address) {
				uint32_t curXo = ~0U;
				if (!rscTransferLocked(rsc.va, &gXoArc.address, nullptr, 1U, &curXo) ||
				    curXo < gXoTarget) {
					(void)rscTransferLocked(rsc.va, &gXoArc.address, &gXoTarget, 1U);
				}
			}
			uint32_t curCx = ~0U;
			if (rscTransferLocked(rsc.va, &gCxArc.address, nullptr, 1U, &curCx) &&
			    curCx < gCxArc.level_count) {
				cxPrev = curCx;
				gCxRestore = curCx;
				if (curCx < gCxTarget) {
					ok = rscTransferLocked(rsc.va, &gCxArc.address, &gCxTarget, 1U) && ok;
				}
			} else {
				gCxRestore = gCxTarget;
				ok = rscTransferLocked(rsc.va, &gCxArc.address, &gCxTarget, 1U) && ok;
			}
			if (gMxcArc.address) {
				const bool firstMxc = (gMxcOwnerMask == 0U);
				const uint32_t wantMxc = gMxcMax ? gMxcMax : gMxcNom;
				uint32_t curMxc = ~0U;
				if (rscTransferLocked(rsc.va, &gMxcArc.address, nullptr, 1U, &curMxc) &&
				    curMxc < gMxcArc.level_count) {
					mxcPrev = curMxc;
					if (firstMxc) gMxcRestore = curMxc;
					if (curMxc < wantMxc) {
						ok = rscTransferLocked(rsc.va, &gMxcArc.address, &wantMxc, 1U) && ok;
					}
				} else {
					if (firstMxc) gMxcRestore = gMxcNom;
					ok = rscTransferLocked(rsc.va, &gMxcArc.address, &wantMxc, 1U) && ok;
				}
				gMxcOwnerMask |= kMmOwnerCdsp;
			}
			ok = rscTransferLocked(rsc.va, &gNspArc.address, &gNspTarget, 1U) && ok;

			/* Kaanapali BCM votes: enable_mask=BIT(0) BCMs (CO0, SH1) require bit 0 = 1
			 * (0x60000001U, matching CN0/MM1); bandwidth BCMs (SH0, MC0) use 0x400/0x400. */
			const uint32_t bcmEn = 0x60000001U;
			const uint32_t bcmBw = 0x60000000U | (0x400U << 14) | 0x400U;
			if (gBcmCo0) co0Ok = rscTransferLocked(rsc.va, &gBcmCo0, &bcmEn, 1U);
			if (gBcmSh1) sh1Ok = rscTransferLocked(rsc.va, &gBcmSh1, &bcmEn, 1U);
			if (gBcmSh0) sh0Ok = rscTransferLocked(rsc.va, &gBcmSh0, &bcmBw, 1U);
			if (gBcmMc0) mc0Ok = rscTransferLocked(rsc.va, &gBcmMc0, &bcmBw, 1U);
			if (gBcmCo0 && !co0Ok) ok = false;

			if (ok) gCdspProxyActive = true;
			baldur_boot_log("BALDUR-PWR: CDSP proxy en=1 cx=%x(%u->%u) mxc=%x(%u->%u) nsp=%x(%u) "
			                "CO0=%x(%u) SH1=%x(%u) SH0=%x(%u) MC0=%x(%u) ok=%u\n",
			                gCxArc.address, cxPrev, gCxTarget,
			                gMxcArc.address, mxcPrev, gMxcMax ? gMxcMax : gMxcNom,
			                gNspArc.address, gNspTarget,
			                gBcmCo0, (unsigned)co0Ok, gBcmSh1, (unsigned)sh1Ok,
			                gBcmSh0, (unsigned)sh0Ok, gBcmMc0, (unsigned)mc0Ok, (unsigned)ok);
		}
	} else if (gCdspProxyActive) {
		gCdspProxyActive = false;
		const uint32_t zero = 0U;
		const uint32_t bcmClear = 0x40000000U; /* commit=1, valid=0, x=0, y=0 */
		/* Drop ONLY CDSP-private nsp.lvl and CO0 (nsp_noc) on HANDOVER.
		 * SAFETY INVARIANT: NEVER clear shared SH1, SH0, or MC0 on APPS DRV2! */
		(void)rscTransferLocked(rsc.va, &gNspArc.address, &zero, 1U);
		if (gBcmCo0) co0Ok = rscTransferLocked(rsc.va, &gBcmCo0, &bcmClear, 1U);
		/* Release CDSP mxc refcount: drop to gMxcNom if Video/Cam still active, else restore. */
		const bool wasMxc = (gMxcOwnerMask & kMmOwnerCdsp) != 0U;
		gMxcOwnerMask &= ~kMmOwnerCdsp;
		if (wasMxc && gMxcArc.address) {
			const uint32_t mxcTarget = (gMxcOwnerMask != 0U) ? gMxcNom : gMxcRestore;
			if (mxcTarget < gMxcArc.level_count) {
				(void)rscTransferLocked(rsc.va, &gMxcArc.address, &mxcTarget, 1U);
			}
		}
		/* Restore cx.lvl to saved pre-vote index (strictly NEVER write 0). */
		if (gCxRestore > 0U && gCxRestore < gCxArc.level_count) {
			(void)rscTransferLocked(rsc.va, &gCxArc.address, &gCxRestore, 1U);
		}
		baldur_boot_log("BALDUR-PWR: CDSP proxy en=0 nsp->0 CO0_clr=%u cx->%u mxc_owners=0x%x\n",
		                (unsigned)co0Ok, gCxRestore, gMxcOwnerMask);
	}

	releaseDrv2Lock();
	unmapWin(rsc);
	IOLockUnlock(l);
	return ok ? 0 : -EIO;
}

extern "C" uint32_t
baldur_cmddb_lookup(const char *name, const char *alt_name)
{
	if (!name) return 0U;
	IOLock *l = getAtomicLock(&gPwrLock);
	if (!l) return 0U;
	IOLockLock(l);
	RegWin dbW = {};
	uint32_t addr = 0U;
	if (mapWin(dbW, BALDUR_CMD_DB_PA, BALDUR_CMD_DB_SIZE)) {
		addr = cmdDbFind(dbW.va, name);
		if (!addr && alt_name) addr = cmdDbFind(dbW.va, alt_name);
		unmapWin(dbW);
	}
	IOLockUnlock(l);
	return addr;
}

extern "C" int
baldur_spmi_probe_channel(uint32_t bus, uint32_t ppid, uint32_t *apid_out,
                          uint32_t *owner_out, uint8_t *type_out, uint8_t *sub_out)
{
	if (bus > 1U || ppid > 0x1FFFU) return -EINVAL;
	if (apid_out) *apid_out = 0U;
	if (owner_out) *owner_out = 0xFFU;
	if (type_out) *type_out = 0U;
	if (sub_out) *sub_out = 0U;

	IOLock *l = getAtomicLock(&gSpmiLock);
	if (!l) return -ENOMEM;
	IOLockLock(l);

	SpmiChannel ch = {};
	int rc = spmiFindChannelLocked(bus, ppid, false, ch);
	if (rc == 0) {
		if (apid_out) *apid_out = ch.apid;
		if (owner_out) *owner_out = ch.owner;
		if (mapWin(gSpmiObsWin, BALDUR_SPMI_OBSRVR_PA, 0x400000ULL)) {
			const uint32_t obsStride = ch.isV8 ? 0x20U : 0x1000U;
			if ((uint64_t)ch.apid * obsStride + 0x20ULL <= 0x400000ULL) {
				uint8_t t = 0U, s = 0U;
				int trc = spmiRead8(gSpmiObsWin.va, obsStride, ch.apid, 0x04U, &t);
				int src = (trc == 0) ? spmiRead8(gSpmiObsWin.va, obsStride, ch.apid, 0x05U, &s) : trc;
				if (trc == 0 && type_out) *type_out = t;
				if (src == 0 && sub_out) *sub_out = s;
				if (src != 0) rc = src;
			} else {
				rc = -ERANGE;
			}
		} else {
			rc = -ENOMEM;
		}
	}
	IOLockUnlock(l);
	return rc;
}

extern "C" int
baldur_tlmm_read_cfg(uint32_t pin, uint32_t *cfg_out, uint32_t *inout_out)
{
	if (pin >= 220U) return -EINVAL;
	IOLock *l = getAtomicLock(&gTlmmLock);
	if (!l) return -ENOMEM;
	IOLockLock(l);
	if (!mapWin(gTlmmWin, BALDUR_TLMM_PA, BALDUR_TLMM_SIZE)) {
		IOLockUnlock(l);
		return -ENOMEM;
	}
	const uint32_t off = pin * (uint32_t)BALDUR_TLMM_PIN_STRIDE;
	if (cfg_out) *cfg_out = rd32(gTlmmWin.va, off + 0x00U);
	if (inout_out) *inout_out = rd32(gTlmmWin.va, off + 0x04U);
	IOLockUnlock(l);
	return 0;
}

extern "C" int
baldur_gcc_read32(uint32_t off, uint32_t *val_out)
{
	if (!val_out || (off & 3U) != 0U || off >= BALDUR_GCC_SIZE) return -EINVAL;
	IOLock *l = getAtomicLock(&gPwrLock);
	if (!l) return -ENOMEM;
	IOLockLock(l);
	if (!mapWin(gGccWin, BALDUR_GCC_PA, BALDUR_GCC_SIZE)) {
		IOLockUnlock(l);
		return -ENOMEM;
	}
	*val_out = rd32(gGccWin.va, off);
	IOLockUnlock(l);
	return 0;
}

extern "C" int
baldur_spmi_set_gpio(uint32_t bus, uint32_t ppid, uint8_t vin, uint8_t out_src, bool is_alt_func)
{
	IOLock *l = getAtomicLock(&gSpmiLock);
	if (!l) return -ENOMEM;
	IOLockLock(l);
	int rc = spmiConfigureGpioLocked(bus, ppid, vin, out_src, is_alt_func);
	IOLockUnlock(l);
	return rc;
}

extern "C" int
baldur_spmi_config_gpio_ex(uint32_t bus, uint32_t ppid, uint8_t vin, uint8_t out_src, bool enable)
{
	IOLock *l = getAtomicLock(&gSpmiLock);
	if (!l) return -ENOMEM;
	IOLockLock(l);
	int rc = spmiConfigureGpioExLocked(bus, ppid, vin, out_src, enable);
	IOLockUnlock(l);
	return rc;
}

extern "C" int
baldur_spmi_read8(uint32_t bus, uint32_t ppid, uint8_t reg, uint8_t *val_out)
{
	if (!val_out || ppid > 0x1FFFU || bus > 1U) return -EINVAL;
	IOLock *l = getAtomicLock(&gSpmiLock);
	if (!l) return -ENOMEM;
	IOLockLock(l);

	if (!mapWin(gSpmiObsWin, BALDUR_SPMI_OBSRVR_PA, 0x400000ULL)) {
		IOLockUnlock(l);
		return -ENOMEM;
	}

	int apid = -1;
	for (unsigned k = 0; k < 8U; ++k) {
		if (gSpmiApidCacheVal[k] >= 0 && gSpmiApidCacheBus[k] == (uint8_t)bus &&
		    gSpmiApidCachePpid[k] == (uint16_t)ppid) {
			apid = gSpmiApidCacheVal[k];
			break;
		}
	}
	if (apid < 0) {
		SpmiChannel channel = {};
		const int lookup = spmiFindChannelLocked(bus, ppid, false, channel);
		if (lookup != 0) {
			IOLockUnlock(l);
			return lookup;
		}
		apid = (int)channel.apid;
		gSpmiObsIsV8 = channel.isV8;
		for (unsigned k = 0; k < 8U; ++k) {
			if (gSpmiApidCacheVal[k] < 0) {
				gSpmiApidCacheBus[k]  = (uint8_t)bus;
				gSpmiApidCachePpid[k] = (uint16_t)ppid;
				gSpmiApidCacheVal[k]  = (int16_t)apid;
				break;
			}
		}
	}
	const uint32_t obsStride = gSpmiObsIsV8 ? 0x20U : 0x1000U;
	if ((uint64_t)(uint32_t)apid * obsStride + 0x20ULL > 0x400000ULL) {
		IOLockUnlock(l);
		return -ERANGE;
	}
	int rc = spmiRead8(gSpmiObsWin.va, obsStride, (uint32_t)apid, reg, val_out);
	IOLockUnlock(l);
	return rc;
}

extern "C" int
baldur_spmi_write8(uint32_t bus, uint32_t ppid, uint8_t reg, uint8_t val)
{
	IOLock *l = getAtomicLock(&gSpmiLock);
	if (!l) return -ENOMEM;
	IOLockLock(l);

	static bool firstWrite = true;
	if (firstWrite) {
		baldur_boot_log("BALDUR-PWR: spmi wr8 lookup bus%u ppid=0x%03x reg=0x%02x\n", bus, ppid, reg);
	}
	SpmiChannel channel = {};
	const int lookup = spmiFindChannelLocked(bus, ppid, true, channel);
	if (lookup != 0) {
		IOLockUnlock(l);
		return lookup;
	}
	const uint32_t rwStride = channel.isV8 ? 0x200U : 0x1000U;
	if ((uint64_t)channel.apid * rwStride + 0x20ULL > 0x400000ULL) {
		IOLockUnlock(l);
		return -ERANGE;
	}
	RegWin chnls = {};
	if (!mapWin(chnls, BALDUR_SPMI_CHNLS_PA, 0x400000ULL)) {
		IOLockUnlock(l);
		return -ENOMEM;
	}
	if (firstWrite) {
		firstWrite = false;
		baldur_boot_log("BALDUR-PWR: spmi wr8 bus%u ppid=0x%03x apid=%u local=%u ee=%u reg=0x%02x val=0x%02x wdata_pa=0x%llx\n",
		                bus, ppid, channel.apid, channel.localApid, channel.owner, reg, val,
		                (unsigned long long)(BALDUR_SPMI_CHNLS_PA + rwStride * channel.apid + 0x10U));
	}
	int rc = spmiWrite8(chnls.va, rwStride, channel.apid, reg, val);
	unmapWin(chnls);
	IOLockUnlock(l);
	return rc;
}

/* ---- TLMM eGPIO-aware Pin Configuration ---- */

extern "C" int
baldur_tlmm_config_gpio(uint32_t pin, bool output, bool high, uint32_t pull, uint32_t drv_str)
{
	if (pin >= 220U) return -EINVAL;
	IOLock *l = getAtomicLock(&gTlmmLock);
	if (!l) return -ENOMEM;
	IOLockLock(l);
	if (!mapWin(gTlmmWin, BALDUR_TLMM_PA, BALDUR_TLMM_SIZE)) {
		IOLockUnlock(l);
		return -ENOMEM;
	}
	const uint32_t off = pin * (uint32_t)BALDUR_TLMM_PIN_STRIDE;
	uint32_t cfg = rd32(gTlmmWin.va, off + 0x00U);
	uint32_t egpio = (cfg & kTlmmEgpioPresent) ? (kTlmmEgpioPresent | kTlmmEgpioEnable) : 0U;
	uint32_t ncfg = (pull & 3U) | ((drv_str & 7U) << 6) | (output ? (1U << 9) : 0U) | egpio;
	if (output) {
		wr32(gTlmmWin.va, off + 0x04U, high ? 2U : 0U);
	}
	wr32(gTlmmWin.va, off + 0x00U, ncfg);
	IOLockUnlock(l);
	return 0;
}

extern "C" int
baldur_tlmm_config_func(uint32_t pin, uint32_t func, uint32_t pull, uint32_t drv_str)
{
	return baldur_tlmm_config_i2c_func(pin, func, pull, drv_str, false, nullptr);
}

extern "C" int
baldur_tlmm_config_i2c_func(uint32_t pin, uint32_t func, uint32_t pull,
                            uint32_t drv_str, bool strong_pull, uint32_t *saved_cfg_out)
{
	if (pin >= 220U) return -EINVAL;
	IOLock *l = getAtomicLock(&gTlmmLock);
	if (!l) return -ENOMEM;
	IOLockLock(l);
	if (!mapWin(gTlmmWin, BALDUR_TLMM_PA, BALDUR_TLMM_SIZE)) {
		IOLockUnlock(l);
		return -ENOMEM;
	}
	const uint32_t off = pin * (uint32_t)BALDUR_TLMM_PIN_STRIDE;
	uint32_t cfg = rd32(gTlmmWin.va, off + 0x00U);
	if (saved_cfg_out) *saved_cfg_out = cfg;
	uint32_t egpio = (cfg & kTlmmEgpioPresent) ? (kTlmmEgpioPresent | kTlmmEgpioEnable) : 0U;
	uint32_t ncfg = (pull & 3U) | ((func & 0xFU) << 2) | ((drv_str & 7U) << 6) |
	                (strong_pull ? BALDUR_TLMM_I2C_STRONG_PULL : 0U) | egpio;
	wr32(gTlmmWin.va, off + 0x00U, ncfg);
	IOLockUnlock(l);
	return 0;
}

extern "C" int
baldur_tlmm_restore_cfg(uint32_t pin, uint32_t saved_cfg)
{
	if (pin >= 220U) return -EINVAL;
	IOLock *l = getAtomicLock(&gTlmmLock);
	if (!l) return -ENOMEM;
	IOLockLock(l);
	if (!mapWin(gTlmmWin, BALDUR_TLMM_PA, BALDUR_TLMM_SIZE)) {
		IOLockUnlock(l);
		return -ENOMEM;
	}
	wr32(gTlmmWin.va, pin * (uint32_t)BALDUR_TLMM_PIN_STRIDE + 0x00U, saved_cfg);
	IOLockUnlock(l);
	return 0;
}

extern "C" int
baldur_tlmm_set_out(uint32_t pin, bool high)
{
	if (pin >= 220U) return -EINVAL;
	IOLock *l = getAtomicLock(&gTlmmLock);
	if (!l) return -ENOMEM;
	IOLockLock(l);
	if (!mapWin(gTlmmWin, BALDUR_TLMM_PA, BALDUR_TLMM_SIZE)) {
		IOLockUnlock(l);
		return -ENOMEM;
	}
	wr32(gTlmmWin.va, pin * (uint32_t)BALDUR_TLMM_PIN_STRIDE + 0x04U, high ? 2U : 0U);
	IOLockUnlock(l);
	return 0;
}

extern "C" int
baldur_tlmm_read_in(uint32_t pin)
{
	if (pin >= 220U) return -EINVAL;
	IOLock *l = getAtomicLock(&gTlmmLock);
	if (!l) return -ENOMEM;
	IOLockLock(l);
	if (!mapWin(gTlmmWin, BALDUR_TLMM_PA, BALDUR_TLMM_SIZE)) {
		IOLockUnlock(l);
		return -ENOMEM;
	}
	uint32_t v = rd32(gTlmmWin.va, pin * (uint32_t)BALDUR_TLMM_PIN_STRIDE + 0x04U) & 1U;
	IOLockUnlock(l);
	return (int)v;
}

static uint8_t gSmmuCbOwner[128];

extern "C" int
baldur_apps_smmu_lock(void)
{
	IOLock *l = getAtomicLock(&gSmmuLock);
	if (!l) return -ENOMEM;
	IOLockLock(l);
	return 0;
}

extern "C" void
baldur_apps_smmu_unlock(void)
{
	IOLock *l = __atomic_load_n(&gSmmuLock, __ATOMIC_ACQUIRE);
	if (l) IOLockUnlock(l);
}

extern "C" void
baldur_apps_smmu_reserve_cb(uint32_t bank, uint32_t owner)
{
	if (bank < 128U) {
		__atomic_store_n(&gSmmuCbOwner[bank], static_cast<uint8_t>(owner), __ATOMIC_RELEASE);
	}
}

extern "C" void
baldur_apps_smmu_release_cb(uint32_t bank, uint32_t owner)
{
	if (bank < 128U &&
	    __atomic_load_n(&gSmmuCbOwner[bank], __ATOMIC_ACQUIRE) == static_cast<uint8_t>(owner)) {
		__atomic_store_n(&gSmmuCbOwner[bank], static_cast<uint8_t>(BALDUR_SMMU_OWNER_FREE), __ATOMIC_RELEASE);
	}
}

extern "C" uint32_t
baldur_apps_smmu_cb_owner(uint32_t bank)
{
	return (bank < 128U) ? static_cast<uint32_t>(__atomic_load_n(&gSmmuCbOwner[bank], __ATOMIC_ACQUIRE))
	                     : BALDUR_SMMU_OWNER_FREE;
}

/* ---- Polled GENI I2C Controller Hub (+ Open-Drain TLMM GPIO Fallback for DMA-Only QUP1 SE4/SE5) ---- */

namespace {

inline void bbSdaHi(uint32_t sda) { (void)baldur_tlmm_config_gpio(sda, false, false, 3U, 2U); }
inline void bbSdaLo(uint32_t sda) { (void)baldur_tlmm_config_gpio(sda, true,  false, 3U, 2U); }
inline void bbSclLo(uint32_t scl) { (void)baldur_tlmm_config_gpio(scl, true,  false, 3U, 2U); }

inline void bbSclHi(uint32_t scl)
{
	(void)baldur_tlmm_config_gpio(scl, false, false, 3U, 2U);
	for (unsigned i = 0; i < 100U; ++i) {
		if (baldur_tlmm_read_in(scl) != 0) break;
		IODelay(2);
	}
}

void bbInitPins(uint32_t sda, uint32_t scl)
{
	bbSdaHi(sda);
	bbSclHi(scl);
	IODelay(5);
	if (baldur_tlmm_read_in(sda) == 0) {
		for (unsigned i = 0; i < 9U && baldur_tlmm_read_in(sda) == 0; ++i) {
			bbSclLo(scl); IODelay(3);
			bbSclHi(scl); IODelay(3);
		}
		bbSdaLo(sda); IODelay(3);
		bbSclHi(scl); IODelay(3);
		bbSdaHi(sda); IODelay(3);
	}
}

void bbStart(uint32_t sda, uint32_t scl)
{
	bbSdaHi(sda);
	bbSclHi(scl);
	IODelay(2);
	bbSdaLo(sda);
	IODelay(2);
	bbSclLo(scl);
	IODelay(2);
}

void bbStop(uint32_t sda, uint32_t scl)
{
	bbSdaLo(sda);
	IODelay(2);
	bbSclHi(scl);
	IODelay(2);
	bbSdaHi(sda);
	IODelay(3);
}

bool bbWriteByte(uint32_t sda, uint32_t scl, uint8_t b)
{
	for (int bit = 7; bit >= 0; --bit) {
		if ((b >> bit) & 1U) bbSdaHi(sda);
		else                 bbSdaLo(sda);
		IODelay(2);
		bbSclHi(scl);
		IODelay(2);
		bbSclLo(scl);
		IODelay(1);
	}
	bbSdaHi(sda);
	IODelay(2);
	bbSclHi(scl);
	IODelay(2);
	bool ack = (baldur_tlmm_read_in(sda) == 0);
	bbSclLo(scl);
	IODelay(1);
	return ack;
}

uint8_t bbReadByte(uint32_t sda, uint32_t scl, bool sendAck)
{
	bbSdaHi(sda);
	uint8_t val = 0U;
	for (int bit = 7; bit >= 0; --bit) {
		IODelay(2);
		bbSclHi(scl);
		IODelay(2);
		if (baldur_tlmm_read_in(sda) != 0) {
			val |= (uint8_t)(1U << bit);
		}
		bbSclLo(scl);
	}
	if (sendAck) bbSdaLo(sda);
	else         bbSdaHi(sda);
	IODelay(2);
	bbSclHi(scl);
	IODelay(2);
	bbSclLo(scl);
	bbSdaHi(sda);
	IODelay(1);
	return val;
}

int bbI2cProbe(uint32_t sda, uint32_t scl, uint8_t addr)
{
	bbStart(sda, scl);
	bool ack = bbWriteByte(sda, scl, (uint8_t)((addr & 0x7FU) << 1));
	bbStop(sda, scl);
	return ack ? 0 : -ENXIO;
}

int bbI2cWrite(uint32_t sda, uint32_t scl, uint8_t addr, const uint8_t *tx, size_t len)
{
	if (!tx || len == 0U) return -EINVAL;
	bbStart(sda, scl);
	if (!bbWriteByte(sda, scl, (uint8_t)((addr & 0x7FU) << 1))) {
		bbStop(sda, scl);
		return -ENXIO;
	}
	for (size_t i = 0; i < len; ++i) {
		if (!bbWriteByte(sda, scl, tx[i])) {
			bbStop(sda, scl);
			return -EIO;
		}
	}
	bbStop(sda, scl);
	return 0;
}

int bbI2cRead(uint32_t sda, uint32_t scl, uint8_t addr, uint8_t *rx, size_t len)
{
	if (!rx || len == 0U) return -EINVAL;
	bbStart(sda, scl);
	if (!bbWriteByte(sda, scl, (uint8_t)(((addr & 0x7FU) << 1) | 1U))) {
		bbStop(sda, scl);
		return -ENXIO;
	}
	for (size_t i = 0; i < len; ++i) {
		rx[i] = bbReadByte(sda, scl, (i + 1U) < len);
	}
	bbStop(sda, scl);
	return 0;
}

int bbI2cWriteRead(uint32_t sda, uint32_t scl, uint8_t addr,
                   const uint8_t *tx, size_t tx_len, uint8_t *rx, size_t rx_len)
{
	if (!tx || tx_len == 0U || !rx || rx_len == 0U) return -EINVAL;
	bbStart(sda, scl);
	if (!bbWriteByte(sda, scl, (uint8_t)((addr & 0x7FU) << 1))) {
		bbStop(sda, scl);
		return -ENXIO;
	}
	for (size_t i = 0; i < tx_len; ++i) {
		if (!bbWriteByte(sda, scl, tx[i])) {
			bbStop(sda, scl);
			return -EIO;
		}
	}
	/* Repeated START */
	bbStart(sda, scl);
	if (!bbWriteByte(sda, scl, (uint8_t)(((addr & 0x7FU) << 1) | 1U))) {
		bbStop(sda, scl);
		return -ENXIO;
	}
	for (size_t i = 0; i < rx_len; ++i) {
		rx[i] = bbReadByte(sda, scl, (i + 1U) < rx_len);
	}
	bbStop(sda, scl);
	return 0;
}

} /* namespace */

extern "C" int
baldur_i2c_ensure_bus(unsigned bus_id, uint32_t khz)
{
	if (bus_id >= BALDUR_I2C_BUS_COUNT) return -EINVAL;
	I2cBusState &b = gI2cBus[bus_id];
	IOLock *l = getAtomicLock(&b.lock);
	if (!l) return -ENOMEM;
	IOLockLock(l);
	if (b.ready) {
		IOLockUnlock(l);
		return 0;
	}

	uint64_t pa = 0ULL;
	uint32_t sda = 0U, scl = 0U, func = 1U;
	if (!mapWin(gGccWin, BALDUR_GCC_PA, 0x60000ULL)) {
		IOLockUnlock(l);
		return -ENOMEM;
	}
	if (bus_id == BALDUR_I2C_BUS_4_AUDIO) {
		pa = BALDUR_I2C4_PA; sda = BALDUR_I2C4_GPIO_SDA; scl = BALDUR_I2C4_GPIO_SCL; func = 1U;
		(void)baldur_gcc_52008_mmio_rmw(
		    reinterpret_cast<volatile uint32_t *>(gGccWin.va + BALDUR_GCC_VOTE_REG_52008),
		    BALDUR_GCC_OWNER_AUDI, BALDUR_GCC_52008_AUDIO_ALL, 0U, nullptr, nullptr);
	} else if (bus_id == BALDUR_I2C_BUS_5_USBC) {
		pa = BALDUR_I2C5_PA; sda = BALDUR_I2C5_GPIO_SDA; scl = BALDUR_I2C5_GPIO_SCL; func = 1U;
		(void)baldur_gcc_52008_mmio_rmw(
		    reinterpret_cast<volatile uint32_t *>(gGccWin.va + BALDUR_GCC_VOTE_REG_52008),
		    BALDUR_GCC_OWNER_USBC, BALDUR_GCC_52008_USBC_MUX_ALL, 0U, nullptr, nullptr);
	} else {
		pa = BALDUR_I2C12_PA; sda = BALDUR_I2C12_GPIO_SDA; scl = BALDUR_I2C12_GPIO_SCL; func = 1U;
		(void)baldur_gcc_52010_mmio_rmw(
		    reinterpret_cast<volatile uint32_t *>(gGccWin.va + BALDUR_GCC_VOTE_REG_52010),
		    BALDUR_GCC_OWNER_BLIT, BALDUR_GCC_52010_BACKLIGHT_ALL, 0U, nullptr, nullptr);
	}
	b.sdaPin = sda;
	b.sclPin = scl;
	IODelay(200);

	if (!mapWin(b.win, pa, 0x4000ULL)) {
		IOLockUnlock(l);
		return -ENOMEM;
	}
	memset(&b.geni, 0, sizeof(b.geni));
	b.geni.ops.ctx      = const_cast<uint8_t *>(b.win.va);
	b.geni.ops.rd32     = i2cMmioRd32;
	b.geni.ops.wr32     = i2cMmioWr32;
	b.geni.ops.delay_us = i2cDelayUs;
	b.geni.bus_khz             = khz ? khz : 400U;
	b.geni.poll_only           = true;
	b.geni.allow_fifo_disabled = false;

	(void)wuji_geni_i2c_read_info(&b.geni);
	if (b.geni.info.fifo_disabled) {
		/* QUP1 SE4 (I2C4 Audio) & SE5 (I2C5 FSA4480) have FIFO_IF_DISABLE=1 permanently in qupfw;
		 * drive them deterministically via open-drain TLMM GPIO I2C with zero GSI/DMA dependency. */
		b.useGpioBb = true;
		bbInitPins(sda, scl);
		b.ready = true;
		baldur_boot_log("BALDUR-I2C: bus%u @ 0x%llx ready via TLMM GPIO(%u/%u) open-drain (if_dis=0x%x)\n",
		                bus_id, (unsigned long long)pa, sda, scl, b.geni.info.if_disable);
		IOLockUnlock(l);
		return 0;
	}

	(void)baldur_tlmm_config_func(sda, func, 3U /* pull-up */, 0U /* 2mA */);
	(void)baldur_tlmm_config_func(scl, func, 3U /* pull-up */, 0U /* 2mA */);
	int rc = wuji_geni_i2c_init(&b.geni);
	if (rc == 0) {
		b.useGpioBb = false;
		b.ready = true;
		baldur_boot_log("BALDUR-I2C: bus%u @ 0x%llx ready (%u kHz, fw=0x%x)\n",
		                bus_id, (unsigned long long)pa, b.geni.bus_khz, b.geni.info.fw_revision);
	} else {
		b.useGpioBb = true;
		bbInitPins(sda, scl);
		b.ready = true;
		rc = 0;
		baldur_boot_log("BALDUR-I2C: bus%u @ 0x%llx fallback->TLMM GPIO(%u/%u) (proto=%u)\n",
		                bus_id, (unsigned long long)pa, sda, scl, b.geni.info.protocol);
	}
	IOLockUnlock(l);
	return rc;
}

extern "C" int
baldur_i2c_probe(unsigned bus_id, uint8_t addr)
{
	if (bus_id >= BALDUR_I2C_BUS_COUNT) return -EINVAL;
	if (!gI2cBus[bus_id].ready && baldur_i2c_ensure_bus(bus_id, 400U) != 0) return -ENODEV;
	I2cBusState &b = gI2cBus[bus_id];
	IOLock *l = b.lock;
	IOLockLock(l);
	int rc = b.useGpioBb ? bbI2cProbe(b.sdaPin, b.sclPin, addr)
	                     : wuji_geni_i2c_probe_addr(&b.geni, addr);
	if (!b.useGpioBb && rc == WUJI_I2C_ERR_TIMEDOUT) {
		b.useGpioBb = true;
		bbInitPins(b.sdaPin, b.sclPin);
		rc = bbI2cProbe(b.sdaPin, b.sclPin, addr);
	}
	IOLockUnlock(l);
	return rc;
}

extern "C" int
baldur_i2c_write(unsigned bus_id, uint8_t addr, const uint8_t *tx, size_t len)
{
	if (bus_id >= BALDUR_I2C_BUS_COUNT) return -EINVAL;
	if (!gI2cBus[bus_id].ready && baldur_i2c_ensure_bus(bus_id, 400U) != 0) return -ENODEV;
	I2cBusState &b = gI2cBus[bus_id];
	IOLock *l = b.lock;
	IOLockLock(l);
	int rc = b.useGpioBb ? bbI2cWrite(b.sdaPin, b.sclPin, addr, tx, len)
	                     : wuji_geni_i2c_write(&b.geni, addr, tx, len);
	if (!b.useGpioBb && rc == WUJI_I2C_ERR_TIMEDOUT) {
		b.useGpioBb = true;
		bbInitPins(b.sdaPin, b.sclPin);
		rc = bbI2cWrite(b.sdaPin, b.sclPin, addr, tx, len);
	}
	IOLockUnlock(l);
	return rc;
}

extern "C" int
baldur_i2c_read(unsigned bus_id, uint8_t addr, uint8_t *rx, size_t len)
{
	if (bus_id >= BALDUR_I2C_BUS_COUNT) return -EINVAL;
	if (!gI2cBus[bus_id].ready && baldur_i2c_ensure_bus(bus_id, 400U) != 0) return -ENODEV;
	I2cBusState &b = gI2cBus[bus_id];
	IOLock *l = b.lock;
	IOLockLock(l);
	int rc = b.useGpioBb ? bbI2cRead(b.sdaPin, b.sclPin, addr, rx, len)
	                     : wuji_geni_i2c_read(&b.geni, addr, rx, len);
	if (!b.useGpioBb && rc == WUJI_I2C_ERR_TIMEDOUT) {
		b.useGpioBb = true;
		bbInitPins(b.sdaPin, b.sclPin);
		rc = bbI2cRead(b.sdaPin, b.sclPin, addr, rx, len);
	}
	IOLockUnlock(l);
	return rc;
}

extern "C" int
baldur_i2c_write_read(unsigned bus_id, uint8_t addr,
                      const uint8_t *tx, size_t tx_len,
                      uint8_t *rx, size_t rx_len)
{
	if (bus_id >= BALDUR_I2C_BUS_COUNT) return -EINVAL;
	if (!gI2cBus[bus_id].ready && baldur_i2c_ensure_bus(bus_id, 400U) != 0) return -ENODEV;
	I2cBusState &b = gI2cBus[bus_id];
	IOLock *l = b.lock;
	IOLockLock(l);
	int rc = b.useGpioBb ? bbI2cWriteRead(b.sdaPin, b.sclPin, addr, tx, tx_len, rx, rx_len)
	                     : wuji_geni_i2c_write_read(&b.geni, addr, tx, tx_len, rx, rx_len);
	if (!b.useGpioBb && rc == WUJI_I2C_ERR_TIMEDOUT) {
		b.useGpioBb = true;
		bbInitPins(b.sdaPin, b.sclPin);
		rc = bbI2cWriteRead(b.sdaPin, b.sclPin, addr, tx, tx_len, rx, rx_len);
	}
	IOLockUnlock(l);
	return rc;
}

extern "C" int
baldur_i2c_reg_write8(unsigned bus_id, uint8_t addr, uint8_t reg, uint8_t val)
{
	uint8_t b[2] = { reg, val };
	return baldur_i2c_write(bus_id, addr, b, 2U);
}

extern "C" int
baldur_i2c_reg_read8(unsigned bus_id, uint8_t addr, uint8_t reg, uint8_t *val_out)
{
	return baldur_i2c_write_read(bus_id, addr, &reg, 1U, val_out, 1U);
}

extern "C" int
baldur_i2c_reg_write16_be(unsigned bus_id, uint8_t addr, uint8_t reg, uint16_t val)
{
	uint8_t b[3] = { reg, (uint8_t)(val >> 8), (uint8_t)(val & 0xFFU) };
	return baldur_i2c_write(bus_id, addr, b, 3U);
}

extern "C" int
baldur_i2c_reg_read16_be(unsigned bus_id, uint8_t addr, uint8_t reg, uint16_t *val_out)
{
	if (!val_out) return -EINVAL;
	uint8_t rx[2] = {};
	int rc = baldur_i2c_write_read(bus_id, addr, &reg, 1U, rx, 2U);
	if (rc == 0) *val_out = (uint16_t)(((uint16_t)rx[0] << 8) | rx[1]);
	return rc;
}

/* ---- Read-Only UFS LUN 4 FAT12/16 Firmware Loader ---- */

extern "C" int
baldur_ufs_read_modem_file(const char *path, uint8_t **out_buf, size_t *out_len)
{
	if (!path || !out_buf || !out_len) return -EINVAL;
	*out_buf = nullptr;
	*out_len = 0;
	IOLock *l = getAtomicLock(&gUfsLock);
	if (!l) return -ENOMEM;
	IOLockLock(l);
	if (!ensureUfsFatMountedLocked(false)) {
		IOLockUnlock(l);
		return -ENODEV;
	}
	size_t sz = 0U;
	int rc = wuji_fat16_read_file(&gModemVol, path, nullptr, 0U, &sz);
	if (rc != WUJI_FAT16_OK || sz == 0U) {
		IOLockUnlock(l);
		return -ENOENT;
	}
	uint8_t *buf = static_cast<uint8_t *>(IOMallocData(sz));
	if (!buf) {
		IOLockUnlock(l);
		return -ENOMEM;
	}
	rc = wuji_fat16_read_file(&gModemVol, path, buf, sz, &sz);
	IOLockUnlock(l);
	if (rc != WUJI_FAT16_OK) {
		IOFreeData(buf, sz);
		return -EIO;
	}
	*out_buf = buf;
	*out_len = sz;
	return 0;
}

extern "C" int
baldur_ufs_read_wifi_fw(const char *fw_key, uint8_t **out_buf, size_t *out_len)
{
	char mapped[64] = {};
	if (!wuji_wifi_fw_map_name(fw_key, mapped, sizeof(mapped))) {
		return -ENOENT;
	}
	return baldur_ufs_read_modem_file(mapped, out_buf, out_len);
}

extern "C" int
baldur_ufs_read_bt_fw(const char *req_name, uint8_t **out_buf, size_t *out_len)
{
	if (!req_name || !out_buf || !out_len) return -EINVAL;
	*out_buf = nullptr;
	*out_len = 0;
	char mapped[64] = {};
	if (!wuji_fat_map_qca_bt_fw(req_name, mapped, sizeof(mapped))) {
		return -ENOENT;
	}
	IOLock *l = getAtomicLock(&gUfsLock);
	if (!l) return -ENOMEM;
	IOLockLock(l);
	if (!ensureUfsFatMountedLocked(true)) {
		IOLockUnlock(l);
		return -ENODEV;
	}
	size_t sz = 0U;
	int rc = wuji_fat_bt_read_file(&gBtVol, mapped, nullptr, 0U, &sz);
	if (rc != WUJI_FAT16_OK || sz == 0U) {
		IOLockUnlock(l);
		return -ENOENT;
	}
	uint8_t *buf = static_cast<uint8_t *>(IOMallocData(sz));
	if (!buf) {
		IOLockUnlock(l);
		return -ENOMEM;
	}
	rc = wuji_fat_bt_read_file(&gBtVol, mapped, buf, sz, &sz);
	IOLockUnlock(l);
	if (rc != WUJI_FAT16_OK) {
		IOFreeData(buf, sz);
		return -EIO;
	}
	*out_buf = buf;
	*out_len = sz;
	return 0;
}

namespace {
int superLunBlockRead(void *ctx, uint64_t lba_4k, uint32_t count_4k, void *dst)
{
	const uint32_t lun = *static_cast<const uint32_t *>(ctx);
	if (!native_ufs_part_read) return -ENODEV;
	return native_ufs_part_read(lun, lba_4k, count_4k, dst) ? 0 : -EIO;
}
} /* namespace */

extern "C" int
baldur_ufs_read_vendor_fw(const char *fw_name, uint8_t **out_buf, size_t *out_len)
{
	if (!fw_name || !out_buf || !out_len) return -EINVAL;
	*out_buf = nullptr;
	*out_len = 0U;
	if (!baldur_super_fw_name_allowed(fw_name)) return -EACCES;
	if (!native_ufs_part_find || !native_ufs_part_read) return -ENODEV;

	uint32_t superLun = 0U;
	uint64_t superFirst = 0ULL, superBlocks = 0ULL;
	if (!native_ufs_part_find("super", &superLun, &superFirst, &superBlocks) ||
	    superBlocks < 16ULL) {
		return -ENODEV;
	}
	const char pref = native_ufs_active_slot_suffix ? native_ufs_active_slot_suffix() : 'a';

	IOLock *l = getAtomicLock(&gUfsLock);
	if (!l) return -ENOMEM;
	auto *ctx = static_cast<struct baldur_super_ctx *>(IOMallocData(sizeof(struct baldur_super_ctx)));
	if (!ctx) return -ENOMEM;
	memset(ctx, 0, sizeof(struct baldur_super_ctx));

	IOLockLock(l);
	size_t sz = 0U;
	char usedSlot = '\0';
	int rc = baldur_super_ext4_read_vendor_fw(ctx, superLunBlockRead, &superLun,
	                                          superFirst, superBlocks, pref, fw_name,
	                                          nullptr, 0U, &sz, &usedSlot);
	if (rc != BALDUR_SUPER_OK || sz == 0U || sz > BALDUR_SUPER_MAX_FW_BYTES) {
		IOLockUnlock(l);
		IOFreeData(ctx, sizeof(struct baldur_super_ctx));
		baldur_boot_log("BALDUR-UFS: super vendor fw %s rc=%d sz=%zu lun=%u first=%llu blks=%llu\n",
		                fw_name, rc, sz, superLun, (unsigned long long)superFirst,
		                (unsigned long long)superBlocks);
		if (strcmp(fw_name, "vpu40_2v.mbn") == 0 &&
		    baldur_ufs_read_modem_file("image/vpu40_2v.mbn", out_buf, out_len) == 0) {
			return 0;
		}
		return rc != 0 ? rc : -ENOENT;
	}
	uint8_t *buf = static_cast<uint8_t *>(IOMallocData(sz));
	if (!buf) {
		IOLockUnlock(l);
		IOFreeData(ctx, sizeof(struct baldur_super_ctx));
		return -ENOMEM;
	}
	rc = baldur_super_ext4_read_vendor_fw(ctx, superLunBlockRead, &superLun,
	                                      superFirst, superBlocks, usedSlot, fw_name,
	                                      buf, sz, &sz, &usedSlot);
	IOLockUnlock(l);
	IOFreeData(ctx, sizeof(struct baldur_super_ctx));
	if (rc != BALDUR_SUPER_OK) {
		IOFreeData(buf, sz);
		return rc;
	}
	baldur_boot_log("BALDUR-UFS: read vendor_%c:/firmware/%s (%zu B) from LUN%u super\n",
	                usedSlot ? usedSlot : '?', fw_name, sz, superLun);
	*out_buf = buf;
	*out_len = sz;
	return 0;
}

extern "C" int
baldur_ufs_read_dsp_fw(const char *rel_path, uint8_t **out_buf, size_t *out_len)
{
	if (!rel_path || !out_buf || !out_len) return -EINVAL;
	*out_buf = nullptr;
	*out_len = 0U;
	if (!baldur_dsp_fw_name_allowed(rel_path)) return -EACCES;
	if (!native_ufs_part_find || !native_ufs_part_read) return -ENODEV;

	const char pref = native_ufs_active_slot_suffix ? native_ufs_active_slot_suffix() : 'a';
	const char slots[2] = {
		(pref == 'b') ? 'b' : 'a',
		(pref == 'b') ? 'a' : 'b',
	};

	IOLock *l = getAtomicLock(&gUfsLock);
	if (!l) return -ENOMEM;
	auto *ctx = static_cast<struct baldur_super_ctx *>(IOMallocData(sizeof(struct baldur_super_ctx)));
	if (!ctx) return -ENOMEM;

	int lastRc = -ENOENT;
	for (unsigned si = 0U; si < 2U; ++si) {
		char partName[12] = "dsp_a";
		partName[4] = slots[si];
		uint32_t dspLun = 0U;
		uint64_t dspFirst = 0ULL, dspBlocks = 0ULL;
		if (!native_ufs_part_find(partName, &dspLun, &dspFirst, &dspBlocks) ||
		    dspBlocks < 4ULL) {
			continue;
		}

		memset(ctx, 0, sizeof(struct baldur_super_ctx));
		size_t sz = 0U;
		uint32_t sbMagic = 0U;
		IOLockLock(l);
		int rc = baldur_raw_ext4_read_file(ctx, superLunBlockRead, &dspLun,
		                                   dspFirst, dspBlocks, rel_path,
		                                   nullptr, 0U, &sz, &sbMagic);
		if (rc != BALDUR_SUPER_OK || sz == 0U || sz > BALDUR_SUPER_MAX_FW_BYTES) {
			IOLockUnlock(l);
			lastRc = rc != 0 ? rc : -ENOENT;
			baldur_boot_log("BALDUR-UFS: %s %s rc=%d sz=%zu lun=%u first=%llu blks=%llu magic=0x%08x\n",
			                partName, rel_path, rc, sz, dspLun,
			                (unsigned long long)dspFirst, (unsigned long long)dspBlocks, sbMagic);
			continue;
		}
		uint8_t *buf = static_cast<uint8_t *>(IOMallocData(sz));
		if (!buf) {
			IOLockUnlock(l);
			IOFreeData(ctx, sizeof(struct baldur_super_ctx));
			return -ENOMEM;
		}
		rc = baldur_raw_ext4_read_file(ctx, superLunBlockRead, &dspLun,
		                               dspFirst, dspBlocks, rel_path,
		                               buf, sz, &sz, nullptr);
		IOLockUnlock(l);
		if (rc != BALDUR_SUPER_OK) {
			IOFreeData(buf, sz);
			lastRc = rc;
			continue;
		}
		IOFreeData(ctx, sizeof(struct baldur_super_ctx));
		baldur_boot_log("BALDUR-UFS: read %s:/%s (%zu B) from LUN%u\n",
		                partName, rel_path, sz, dspLun);
		*out_buf = buf;
		*out_len = sz;
		return 0;
	}

	IOFreeData(ctx, sizeof(struct baldur_super_ctx));
	return lastRc;
}
