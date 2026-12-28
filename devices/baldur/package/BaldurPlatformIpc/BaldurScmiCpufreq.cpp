/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Lenovo Legion Tab Y700 Gen 5 (TB323FU / baldur, SM8850P / Kaanapali)
 * ARM SCMI Performance Protocol (0x13) over qcom,pdp0@0x19980000 + pdp-sram@0x81f08000
 * Dual-Cluster Oryon (6x Perf + 2x Prime) Automatic CPU Frequency & Thermal Governor.
 */
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <kern/clock.h>
#include <kern/thread_call.h>
#include <pexpert/pexpert.h>
#include <stdint.h>
#include <string.h>

#include "BaldurPlatformIpc.h"
#include "BaldurScmiCpufreqProto.h"

extern "C" {
uint32_t baldur_a840_issued(void) __attribute__((weak_import));
void baldur_a840_kick_touch(void) __attribute__((weak_import));
uint64_t baldur_panel_swaps(void) __attribute__((weak_import));
uint64_t baldur_dp_latches(uint64_t *underruns) __attribute__((weak_import));
extern volatile uint32_t native_external_display_active __attribute__((weak_import));
extern int baldur_power_source_state(void) __attribute__((weak_import));
extern int baldur_power_bypass_active(void) __attribute__((weak_import));
extern void baldur_battery_last_mv_ma(int *mv, int *ma) __attribute__((weak_import));
extern int32_t baldur_a840_temp_dc(void) __attribute__((weak_import));
extern uint32_t baldur_a840_thermal_tier(void) __attribute__((weak_import));
extern uint32_t baldur_a840_cap_mhz(void) __attribute__((weak_import));
extern uint32_t baldur_edge_active_mode __attribute__((weak_import));
extern void baldur_edge_apply_mode(uint32_t mode) __attribute__((weak_import));
extern uint64_t baldur_edge_df_until __attribute__((weak_import));
uint64_t baldur_cpu_idle_ticks(int cpu);
bool baldur_cpu_tsens_snapshot(uint64_t at, int32_t hot[2], int32_t channel[2],
                               uint32_t valid[2], int32_t *dc, uint32_t *tier);
bool baldur_cpu_vote_snapshot(uint64_t at, uint64_t voteUs[2], uint64_t voteMHzUs[2], uint64_t belowUs[2]);
uint64_t baldur_cpu_freq_snapshot(uint64_t *at, uint64_t *reads, uint64_t readUs[2],
                                 uint64_t mhzUs[2], uint64_t topUs[2]);
}

namespace {

struct FcMap {
	IOMemoryDescriptor *desc;
	IOMemoryMap        *map;
	volatile uint32_t  *va32;
	volatile uint64_t  *va64;
};

struct GovernorWindow {
	uint32_t samples, sub12ms, maxGapUs, maxKickUs, heldCooling;
	uint64_t sampleUs, limitedUs;
	uint64_t readUs[WUJI_SCMI_MAX_DOMAINS], topUs[WUJI_SCMI_MAX_DOMAINS];
	uint64_t mhzUs[WUJI_SCMI_MAX_DOMAINS];
};

struct BaldurCpuFreqState {
	IOMemoryDescriptor *txDesc;
	IOMemoryMap        *txMap;
	IOMemoryDescriptor *shmDesc;
	IOMemoryMap        *shmMap;
	volatile uint32_t  *txBase;
	volatile struct wuji_scmi_shmem *shm;
	thread_call_t       govCall;

	FcMap               fcSetVal[WUJI_SCMI_MAX_DOMAINS];
	FcMap               fcSetDb[WUJI_SCMI_MAX_DOMAINS];
	FcMap               fcGetVal[WUJI_SCMI_MAX_DOMAINS];
	FcMap               tsensWin[WUJI_SCMI_MAX_DOMAINS];
	int32_t             cpuTempDc[WUJI_SCMI_MAX_DOMAINS];
	uint32_t            fcWrites[WUJI_SCMI_MAX_DOMAINS];

	volatile uint32_t   started;
	volatile uint32_t   ready;
	volatile uint32_t   govRunning;
	volatile uint32_t   govRerun;
	uint64_t            lastTouchKickAbs;
	uint64_t            sampleAt, reportAt, readAtUs, flightAt;
	bool                haveVote[WUJI_SCMI_MAX_DOMAINS];
	uint64_t            lastIdle[WUJI_CPUFREQ_NUM_CPUS];
	uint64_t            lastPanelSwaps;
	uint64_t            lastDpLatches;
	bool                dispBaseline;
	uint16_t            busy[WUJI_SCMI_MAX_DOMAINS];
	uint16_t            cpuBusy[WUJI_CPUFREQ_NUM_CPUS];
	uint32_t            peak[WUJI_SCMI_MAX_DOMAINS];
	GovernorWindow      window;
	bool                wasAsleep;
	uint8_t             lastEffPowerMode;
	uint32_t            dfMask;
	int32_t             probeRc;
	int32_t             lastScmiSt;
	uint32_t            protoVer;
	uint32_t            numDomains;
	struct wuji_scmi_domain domains[WUJI_SCMI_MAX_DOMAINS];
	struct wuji_cpufreq_gov gov;
};

static BaldurCpuFreqState gCf = {};
static uint32_t gCameraConvert;
static uint32_t gVmActive;
static uint32_t gVideoSetup;

/* Both governors read one atomic policy word. Only govCallback owns gCf.gov's
 * thermal fields, so reconfiguring the thresholds does not reset hysteresis. */
static constexpr uint32_t kThermalDefaultC = WUJI_THERM_TIER1_ENTER_DC / 10U;
static uint32_t gThermalSettings = kThermalDefaultC | (kThermalDefaultC << 8);
/* Low 16 bits hold signed decidegrees, high 16 bits the resulting CPU tier. */
static uint32_t gCpuThermalSample = (uint16_t)WUJI_TSENS_INVALID_DC;

/* Single writer (govCallback). Pair requested MHz with the existing
 * FC_GET readback from BEFORE applying this tick's requested level.
 * An unavailable or unrecognised readback stays zero, even after FC_SET. */
static uint64_t gCpuFreqAt, gCpuFreqMHz, gCpuFreqReads;
static uint64_t gCpuReadUs[2], gCpuMHzUs[2], gCpuTopUs[2];
static uint64_t gCpuVoteUs[2], gCpuVoteMHzUs[2], gCpuBelowUs[2];
/* Published under gCpuFreqAt alongside the readbacks. The live thermal
 * word above can advance before the current FC_SET transactions finish. */
static uint32_t gCpuFreqThermal, gCpuValid[2];
static int32_t gCpuHotDc[2], gCpuHotCh[2];
static uint16_t gCpuCoreBusyPm[WUJI_CPUFREQ_NUM_CPUS];
static uint64_t gCpuCoreActiveUs[WUJI_CPUFREQ_NUM_CPUS], gCpuCoreTotalUs;

bool mapFcReg(uint64_t pa, FcMap *out)
{
	if (!out || pa == 0ULL || pa > 0x000000FFFFFFFFFFULL) return false;
	uint64_t page = pa & ~0xFFFULL;
	uint64_t off  = pa & 0xFFFULL;
	if (off > 0xFFCULL) return false;
	IOMemoryDescriptor *d = IOMemoryDescriptor::withPhysicalAddress(
	    (IOPhysicalAddress)page, 0x1000ULL, kIODirectionInOut);
	if (!d) return false;
	IOMemoryMap *m = d->map(kIOMapInhibitCache);
	if (!m) { d->release(); return false; }
	uintptr_t va = m->getVirtualAddress() + (uintptr_t)off;
	out->desc = d;
	out->map  = m;
	out->va32 = reinterpret_cast<volatile uint32_t *>(va);
	out->va64 = ((off <= 0xFF8ULL) && ((va & 7U) == 0U)) ? reinterpret_cast<volatile uint64_t *>(va) : nullptr;
	return true;
}

int pdpScmiXfer(void *ctx, uint32_t header,
                const uint32_t *tx_words, uint32_t tx_nwords,
                uint32_t *rx_words, uint32_t rx_cap, uint32_t *rx_nwords)
{
	BaldurCpuFreqState *s = static_cast<BaldurCpuFreqState *>(ctx);
	if (!s || !s->txBase || !s->shm || tx_nwords > 20U) return -1;
	const auto fail = [header](int rc) {
		static uint32_t errors;
		const uint32_t n = __atomic_add_fetch(&errors, 1U, __ATOMIC_RELAXED);
		if ((n & (n - 1U)) == 0U)
			baldur_boot_log("BALDUR-CPUFREQ: PDP #%u hdr=%x rc=%d\n", n, header, rc);
		return rc;
	};

	for (unsigned w = 0; w < 500U; w++) {
		if (s->shm->channel_status & WUJI_SCMI_SHMEM_STAT_FREE) break;
		if (w == 499U) return fail(-2);
		IODelay(20);
	}

	s->shm->channel_status = 0U;
	s->shm->flags = 0U;
	s->shm->length = 4U + tx_nwords * 4U;
	s->shm->msg_header = header;
	for (uint32_t i = 0U; i < tx_nwords; i++) {
		// W01: keep the base register stable through the CPUCP copy.
		uint32_t word;
		__asm__ volatile("ldr %w0, [%1, %2, lsl #2]"
		                 : "=r"(word) : "r"(tx_words), "r"((uint64_t)i) : "memory");
		s->shm->msg_payload[i] = word;
	}
	__asm__ volatile("dsb sy" ::: "memory");

	s->txBase[WUJI_PDP0_TX_CMD_OFF / 4U] = 0U;
	s->txBase[WUJI_PDP0_TX_CMD_TRIG_OFF / 4U] = 0U;
	__asm__ volatile("dsb sy" ::: "memory");

	uint32_t st = 0U;
	for (unsigned w = 0; w < 1500U; w++) {
		st = s->shm->channel_status;
		if (st & WUJI_SCMI_SHMEM_STAT_FREE) break;
		IODelay(20);
	}
	__asm__ volatile("dsb sy" ::: "memory");
	if (!(st & WUJI_SCMI_SHMEM_STAT_FREE)) return fail(-3);
	if (st & WUJI_SCMI_SHMEM_STAT_ERROR) return fail(-4);

	uint32_t len = s->shm->length;
	if (len < 8U || (len & 3U) || len > WUJI_PDP_SCMI_SHMEM_SIZE - 0x18U ||
	    s->shm->msg_header != header) return fail(-5);
	uint32_t nw = (len - 4U) / 4U;
	if (nw > rx_cap) nw = rx_cap;
	for (uint32_t i = 0U; i < nw; i++) rx_words[i] = s->shm->msg_payload[i];
	if (rx_nwords) *rx_nwords = nw;
	return 0;
}

int applyDomainPerf(uint32_t d, uint32_t arg, const struct wuji_scmi_transport *tr, int32_t *st_out)
{
	if (d >= WUJI_SCMI_MAX_DOMAINS) return -1;
	const struct wuji_scmi_fastchannel *fc = &gCf.domains[d].fc_set;
	const bool dbOk = !fc->has_db ||
	    (fc->db_width == 3U && gCf.fcSetDb[d].va64 != nullptr) ||
	    (fc->db_width != 3U && !(fc->db_addr & 3ULL) && gCf.fcSetDb[d].va32 != nullptr);
	if (fc->valid && !(fc->chan_addr & 3ULL) && dbOk && gCf.fcSetVal[d].va32 != nullptr) {
		*gCf.fcSetVal[d].va32 = arg;
		__asm__ volatile("dsb sy" ::: "memory");
		if (fc->has_db) {
			if (fc->db_width == 3U && gCf.fcSetDb[d].va64 != nullptr) {
				uint64_t dbv = fc->db_set_mask;
				if (fc->db_preserve_mask) dbv |= (*gCf.fcSetDb[d].va64 & fc->db_preserve_mask);
				*gCf.fcSetDb[d].va64 = dbv;
			} else if (gCf.fcSetDb[d].va32 != nullptr) {
				uint32_t dbv  = (uint32_t)fc->db_set_mask;
				uint32_t pres = (uint32_t)fc->db_preserve_mask;
				if (pres) dbv |= (*gCf.fcSetDb[d].va32 & pres);
				*gCf.fcSetDb[d].va32 = dbv;
			}
			__asm__ volatile("dsb sy" ::: "memory");
		}
		gCf.fcWrites[d]++;
		if (st_out) *st_out = 0;
		return 0;
	}
	return wuji_scmi_perf_set(tr, d, arg, st_out);
}

uint64_t nowMs(void)
{
	uint64_t ns = 0ULL;
	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns / 1000000ULL;
}

uint32_t samplePeriodMs(const wuji_cpufreq_gov &gov, uint64_t now, bool asleep, bool submitted)
{
	if (asleep) {
		return (gov.cur_idx[0] == 0U && gov.cur_idx[1] == 0U) ? 1000U : 100U;
	}
	if (gov.mode != 3U) return 40U;
	const bool dispBoost = (gov.joint_policy & WUJI_CPU_JOINT_DISP_BOOST) != 0U;
	if (gov.legacy_boost || (dispBoost ? gov.therm_tier >= 2U : gov.therm_tier != 0U)) return 16U;

	/* Recheck within one 120 Hz frame during real input, rendering or a
	 * rising CPU load. A new submit only shortens the next poll, never
	 * raises the floor by itself. Exclude the synthetic boot touch hold. */
	const bool touch = gov.last_touch_ms && now <= gov.touch_hold_until_ms;
	const bool render = gov.gpu_rate_hz >= 85U && now <= gov.gpu_hold_until_ms;
	const bool busy = gov.last_busy_pm[0] >= 250U || gov.last_busy_pm[1] >= 250U;
	const bool disp = dispBoost && ((gov.disp_hold_until_ms && now <= gov.disp_hold_until_ms) ||
	                                (gov.ext_hold_until_ms && now <= gov.ext_hold_until_ms));
	return touch || render || submitted || busy || disp ? 8U : 16U;
}

void govCallback(thread_call_param_t, thread_call_param_t)
{
	if (__atomic_exchange_n(&gCf.govRunning, 1U, __ATOMIC_ACQ_REL) != 0U) {
		__atomic_store_n(&gCf.govRerun, 1U, __ATOMIC_SEQ_CST);
		return;
	}
	__atomic_store_n(&gCf.govRerun, 0U, __ATOMIC_RELAXED);

	if (!__atomic_load_n(&gCf.ready, __ATOMIC_ACQUIRE)) {
		uint32_t perf = 1U; /* R160: default adaptive mode=3; rollback: tb-perf=0 or baldur-cpufreq=2 */
		PE_parse_boot_argn("tb-perf", &perf, sizeof(perf));
		uint32_t mode = (perf != 0U) ? 3U : 2U;
		PE_parse_boot_argn("baldur-cpufreq", &mode, sizeof(mode));

		gCf.txDesc = IOMemoryDescriptor::withPhysicalAddress(
		    (IOPhysicalAddress)WUJI_PDP0_TX_MBOX_BASE, WUJI_PDP0_TX_MBOX_SIZE, kIODirectionInOut);
		gCf.shmDesc = IOMemoryDescriptor::withPhysicalAddress(
		    (IOPhysicalAddress)WUJI_PDP_SRAM_BASE, WUJI_PDP_SRAM_SIZE, kIODirectionInOut);
		if (!gCf.txDesc || !gCf.shmDesc) {
			gCf.probeRc = -100;
			__atomic_store_n(&gCf.govRunning, 0U, __ATOMIC_RELEASE);
			return;
		}
		gCf.txMap  = gCf.txDesc->map(kIOMapInhibitCache);
		gCf.shmMap = gCf.shmDesc->map(kIOMapInhibitCache);
		if (!gCf.txMap || !gCf.shmMap) {
			gCf.probeRc = -101;
			__atomic_store_n(&gCf.govRunning, 0U, __ATOMIC_RELEASE);
			return;
		}
		gCf.txBase = reinterpret_cast<volatile uint32_t *>(gCf.txMap->getVirtualAddress());
		gCf.shm    = reinterpret_cast<volatile struct wuji_scmi_shmem *>(
		    gCf.shmMap->getVirtualAddress() + WUJI_PDP_SCMI_TX_OFF);

		struct wuji_scmi_transport tr = { &gCf, pdpScmiXfer };
		gCf.probeRc = wuji_scmi_probe_perf(&tr, &gCf.protoVer, &gCf.numDomains,
		                                   gCf.domains, &gCf.lastScmiSt);
		if (gCf.probeRc != 0 || gCf.numDomains == 0U) {
			baldur_boot_log("BALDUR-CPUFREQ: SCMI probe failed rc=%d st=%d\n",
			                gCf.probeRc, gCf.lastScmiSt);
			__atomic_store_n(&gCf.govRunning, 0U, __ATOMIC_RELEASE);
			return;
		}

		wuji_cpufreq_gov_init(&gCf.gov, mode, gCf.domains, gCf.numDomains);
		uint32_t jointBoot = WUJI_CPU_JOINT_MASK;
		if (PE_parse_boot_argn("baldur-cpu-joint", &jointBoot, sizeof(jointBoot))) {
			baldur_cpu_joint_policy_set(jointBoot);
		}
		uint32_t thermBootC = kThermalDefaultC;
		if (PE_parse_boot_argn("baldur-therm-c", &thermBootC, sizeof(thermBootC))) {
			(void)baldur_thermal_configure(thermBootC, thermBootC);
		}
		uint32_t schedProfBoot = WUJI_SCHED_PROFILE_AUTO;
		if (PE_parse_boot_argn("baldur-sched-profile", &schedProfBoot, sizeof(schedProfBoot))) {
			baldur_sched_profile_set(schedProfBoot);
		}
		gCf.dfMask = 3U;
		(void)PE_parse_boot_argn("baldur-edge-df", &gCf.dfMask, sizeof(gCf.dfMask));
		uint32_t battSmallCapBoot = WUJI_BATT_SMALL_CAP_DEFAULT_PCT;
		if (PE_parse_boot_argn("baldur-batt-small-cap", &battSmallCapBoot, sizeof(battSmallCapBoot))) {
			baldur_batt_small_cap_pct_set(battSmallCapBoot);
		}
		uint32_t legacyBoost = 0;
		PE_parse_boot_argn("tb-cpu-r27", &legacyBoost, sizeof(legacyBoost));
		gCf.gov.legacy_boost = legacyBoost == 1U;
		(void)mapFcReg(WUJI_TSENS1_PA, &gCf.tsensWin[0]);
		(void)mapFcReg(WUJI_TSENS3_PA, &gCf.tsensWin[1]);
		gCf.cpuTempDc[0] = WUJI_TSENS_INVALID_DC;
		gCf.cpuTempDc[1] = WUJI_TSENS_INVALID_DC;

		for (uint32_t d = 0U; d < gCf.numDomains; d++) {
			struct wuji_scmi_domain *dom = &gCf.domains[d];
			if (dom->fc_set.valid) {
				(void)mapFcReg(dom->fc_set.chan_addr, &gCf.fcSetVal[d]);
				if (dom->fc_set.has_db && dom->fc_set.db_addr) {
					(void)mapFcReg(dom->fc_set.db_addr, &gCf.fcSetDb[d]);
				}
			}
			if (dom->fc_get.valid) {
				(void)mapFcReg(dom->fc_get.chan_addr, &gCf.fcGetVal[d]);
			}
			if (mode != 0U && dom->opp_count > 0U) {
				uint32_t top = dom->opp_count - 1U;
				uint32_t hi  = wuji_scmi_domain_set_arg(dom, top);
				uint32_t lo  = wuji_scmi_domain_set_arg(dom, 0U);
				if (dom->domain_attrs & (1U << 31)) {
					(void)wuji_limits_capture(&tr, d, 1, hi, lo, &dom->set);
				}
				if (!wuji_limits_capture(&tr, d, 0, 0U, 0U, &dom->after)) {
					dom->lim_max = dom->after.max;
					dom->lim_min = dom->after.min;
				}
				int32_t lst = INT32_MIN;
				if (applyDomainPerf(d, hi, &tr, &lst) == 0) {
					gCf.gov.cur_idx[d] = top;
					dom->cur_idx = top;
					dom->cur_mhz = dom->opp_mhz[top];
					gCf.haveVote[d] = true;
				} else gCf.gov.set_err++;
				dom->level_rc = wuji_scmi_perf_get(&tr, d, &dom->level_read, &dom->level_st);
				if (dom->fc_get.valid && gCf.fcGetVal[d].va32) {
					dom->fc_read = *gCf.fcGetVal[d].va32;
					dom->fc_present = 1U;
				}
			}
		}
		gCf.gov.touch_hold_until_ms = nowMs() + 8000ULL;
		__atomic_store_n(&gCf.ready, 1U, __ATOMIC_RELEASE);
		baldur_boot_log("BALDUR-CPUFREQ: SCMI v0x%x online dom=%u d0=%u/%uMHz d1=%u/%uMHz mode=%u r27=%u\n",
		                gCf.protoVer, gCf.numDomains,
		                gCf.domains[0].boot_mhz,
		                gCf.domains[0].opp_count ? gCf.domains[0].opp_mhz[gCf.domains[0].opp_count - 1U] : 0U,
		                gCf.numDomains > 1U ? gCf.domains[1].boot_mhz : 0U,
		                (gCf.numDomains > 1U && gCf.domains[1].opp_count)
		                    ? gCf.domains[1].opp_mhz[gCf.domains[1].opp_count - 1U] : 0U,
		                mode, gCf.gov.legacy_boost);
	}

	struct wuji_scmi_transport tr = { &gCf, pdpScmiXfer };
	uint32_t touchEv = __atomic_load_n(&baldur_input_touch_events, __ATOMIC_ACQUIRE);
	uint32_t gpuSub  = baldur_a840_issued ? baldur_a840_issued() : 0U;
	uint32_t tflags  = 0U;
	if (__atomic_load_n(&gCameraConvert, __ATOMIC_ACQUIRE)) tflags |= WUJI_CPU_CAMERA_CONVERT;
	if (__atomic_load_n(&gVmActive, __ATOMIC_ACQUIRE)) tflags |= WUJI_CPU_VM;
	if (__atomic_load_n(&gVideoSetup, __ATOMIC_ACQUIRE)) tflags |= WUJI_CPU_VIDEO_SETUP;

	static const uint32_t kTsensCnt[2] = { WUJI_TSENS1_COUNT, WUJI_TSENS3_COUNT };
	int32_t hot[2] = { WUJI_TSENS_INVALID_DC, WUJI_TSENS_INVALID_DC };
	int32_t channel[2] = { -1, -1 };
	uint32_t valid[2] = {};
	int32_t maxTemp = WUJI_TSENS_INVALID_DC;
	static_assert(WUJI_TSENS1_COUNT <= 16 && WUJI_TSENS3_COUNT <= 16, "TSENS bank masks");
	uint32_t hottestBit = 0U;
	for (uint32_t td = 0U; td < WUJI_SCMI_MAX_DOMAINS; td++) {
		int32_t hottest = WUJI_TSENS_INVALID_DC;
		if (gCf.tsensWin[td].va32) {
			for (uint32_t s = 0U; s < kTsensCnt[td]; s++) {
				const uint32_t raw = gCf.tsensWin[td].va32[(WUJI_TSENS_STATUS_OFF / 4U) + s];
				const int32_t dc = wuji_tsens_decode_status(raw);
				/* Track the actual VALID bit even when the signed reading
				 * equals the governor's sentinel. Lowest channel wins ties. */
				if (raw != UINT32_MAX && (raw & WUJI_TSENS_VALID_BIT)) {
					if (!valid[td] || dc > hot[td]) {
						hot[td] = dc;
						channel[td] = (int32_t)s;
					}
					valid[td] |= 1U << s;
				}
				if (dc > hottest) hottest = dc;
			}
		}
		gCf.cpuTempDc[td] = hottest;
		if (hottest > maxTemp) {
			maxTemp = hottest;
			hottestBit = 1U << (16U * td + (uint32_t)channel[td]);
		}
	}
	tflags |= wuji_cpufreq_tsens_flags(&gCf.gov, valid[0] | (valid[1] << 16), hottestBit);
	if ((__atomic_load_n(&baldur_screen_state, __ATOMIC_ACQUIRE) & 1U) != 0U) {
		tflags |= WUJI_THERM_SCREEN_OFF;
	}
	const uint32_t reqProf = baldur_sched_profile_get();
	const int extState = baldur_power_source_state ? baldur_power_source_state() : -1;
	const int bypassOn = baldur_power_bypass_active ? baldur_power_bypass_active() : 0;
	const bool lowPower = (baldur_power_mode_get() == 1);
	const uint8_t effMode = baldur_sched_resolve(reqProf, extState);
	if (effMode == WUJI_SCHED_PROFILE_BATTERY) {
		tflags |= WUJI_THERM_ON_BATTERY;
	} else if (effMode == WUJI_SCHED_PROFILE_LEGACY) {
		tflags |= WUJI_THERM_PROFILE_LEGACY;
	}
	if (lowPower) {
		tflags |= WUJI_THERM_LOW_POWER;
	}
	baldur_c4_auto_update((tflags & WUJI_THERM_SCREEN_OFF) != 0U, lowPower);
	gCf.gov.batt_small_cap_pct = (uint8_t)baldur_batt_small_cap_pct_get();
	if (effMode != gCf.lastEffPowerMode) {
		if (baldur_edge_apply_mode) {
			baldur_edge_apply_mode(effMode);
		}
		baldur_boot_log("BALDUR-SCHED: mode=%u->%u req=%u ext=%d bypass=%d small_cap=%u%%\n",
		                (unsigned)gCf.lastEffPowerMode, (unsigned)effMode, (unsigned)reqProf,
		                extState, bypassOn, (unsigned)gCf.gov.batt_small_cap_pct);
		gCf.lastEffPowerMode = effMode;
	}

	const uint64_t sample = mach_absolute_time(), now = nowMs();
	const uint64_t dt = gCf.sampleAt && sample > gCf.sampleAt ? sample - gCf.sampleAt : 0;
	uint64_t ns = 0;
	absolutetime_to_nanoseconds(dt, &ns);
	auto &w = gCf.window;
	const bool asleep = (tflags & WUJI_THERM_SCREEN_OFF) != 0U;
	const uint32_t jointPol = baldur_cpu_joint_policy_get();
	gCf.gov.joint_policy = jointPol;
	for (uint32_t td = 0U; td < WUJI_SCMI_MAX_DOMAINS; td++) {
		const uint32_t domHotBit = channel[td] >= 0 ? (1U << (uint32_t)channel[td]) : 0U;
		gCf.gov.dom_temp_dc[td] = hot[td];
		gCf.gov.dom_hold_cool[td] =
		    wuji_cpufreq_tsens_flags_dom(&gCf.gov, td, valid[td], domHotBit) != 0U ? 1U : 0U;
	}
	if (jointPol & WUJI_CPU_JOINT_DISP_BOOST) {
		const uint64_t panelSwaps = baldur_panel_swaps ? baldur_panel_swaps() : 0ULL;
		uint64_t dpUnder = 0ULL;
		const uint64_t dpLatches = baldur_dp_latches ? baldur_dp_latches(&dpUnder) : 0ULL;
		bool dispTick = false, extTick = false;
		if (gCf.dispBaseline && !asleep) {
			if (panelSwaps != gCf.lastPanelSwaps) dispTick = true;
			if (dpLatches != gCf.lastDpLatches) { dispTick = true; extTick = true; }
		}
		gCf.lastPanelSwaps = panelSwaps;
		gCf.lastDpLatches = dpLatches;
		gCf.dispBaseline = true;
		if (!asleep && (&native_external_display_active &&
		    __atomic_load_n(&native_external_display_active, __ATOMIC_ACQUIRE) != 0U)) {
			extTick = true;
		}
		if (dispTick) tflags |= WUJI_THERM_DISP_ACTIVE;
		if (extTick) tflags |= WUJI_THERM_EXT_ACTIVE;
	} else {
		gCf.dispBaseline = false;
	}
	/* FC_GET is sampled on every callback, even when the busy estimator
	 * reuses its last value for an early touch kick. Use the same absolute
	 * microsecond endpoints as cpu_tsens_us, never the idle sample origin. */
	uint64_t sampleNs = 0;
	absolutetime_to_nanoseconds(sample, &sampleNs);
	const uint64_t readAtUs = sampleNs / 1000ULL;
	const uint64_t elapsedUs = gCf.readAtUs && readAtUs > gCf.readAtUs ?
	    readAtUs - gCf.readAtUs : 0ULL;
	gCf.readAtUs = asleep || !gCf.gov.mode ? 0ULL : readAtUs;
	const bool track = elapsedUs && !asleep && !gCf.wasAsleep && gCf.gov.mode;
	const bool collect = track && gCf.gov.mode == 3U;
	if (asleep && !gCf.wasAsleep) {
		w = {};
		gCf.peak[0] = gCf.peak[1] = 0;
	} else if (!asleep && gCf.wasAsleep) {
		gCf.reportAt = now;
	}
	gCf.wasAsleep = asleep;
	if (!asleep && touchEv != gCf.gov.last_touch_ev) {
		const uint64_t kick = __atomic_load_n(&gCf.lastTouchKickAbs, __ATOMIC_RELAXED);
		if (kick && sample >= kick) {
			uint64_t lag = 0;
			absolutetime_to_nanoseconds(sample - kick, &lag);
			if (lag / 1000ULL > w.maxKickUs) w.maxKickUs = (uint32_t)(lag / 1000ULL);
		}
	}
	if (!dt || ns >= 2000000ULL) {
		uint64_t idle[WUJI_CPUFREQ_NUM_CPUS];
		for (unsigned i = 0; i < WUJI_CPUFREQ_NUM_CPUS; ++i)
			idle[i] = baldur_cpu_idle_ticks((int)i);
		wuji_cpufreq_compute_per_cpu_busy(dt, idle, gCf.lastIdle, gCf.cpuBusy, gCf.busy);
		gCf.sampleAt = sample;
	}
	uint32_t want[WUJI_SCMI_MAX_DOMAINS] = { 0U, 0U };
	const bool submitted = gpuSub != gCf.gov.last_gpu_hint;
	gCf.gov.tier1_c = (uint8_t)(baldur_thermal_settings() & 0xffU);
	wuji_cpufreq_gov_step_ex(&gCf.gov, gCf.domains, gCf.numDomains, now,
	                         touchEv, gpuSub, maxTemp, tflags, gCf.busy, want);
	if (&baldur_edge_df_until) {
		const auto &v = gCf.gov;
		const bool input = v.last_touch_ev != 0U && now <= v.touch_hold_until_ms;
		const bool render = v.gpu_rate_hz >= 85U && now <= v.gpu_hold_until_ms;
		const bool busy = v.last_busy_pm[0] >= 250U || v.last_busy_pm[1] >= 250U;
		const bool known = reqProf != WUJI_SCHED_PROFILE_AUTO || extState >= 0;
		const bool ac = effMode == 1U && ((gCf.dfMask & 1U) != 0U);
		const bool batt = effMode == 2U && ((gCf.dfMask & 2U) != 0U) &&
		    v.mode == 3U && busy && (input || render);
		uint64_t dl = 0ULL;
		if (!asleep && !lowPower && v.mode != 0U && known && (ac || batt)) {
			clock_interval_to_deadline(96U, NSEC_PER_MSEC, &dl);
			dl = (dl & ~3ULL) | effMode;
		}
		__atomic_store_n(&baldur_edge_df_until, dl, __ATOMIC_RELEASE);
	}
	const uint32_t thermal = (uint16_t)maxTemp | ((uint32_t)gCf.gov.therm_tier << 16);
	__atomic_store_n(&gCpuThermalSample, thermal, __ATOMIC_RELEASE);
	/* Weight the readbacks by time so the 8 ms polls do not double the
	 * contribution of an interactive interval to the six-second report. */
	if (collect) {
		++w.samples;
		if (gCf.gov.held_cooling) ++w.heldCooling;
		if (elapsedUs < 12000ULL) ++w.sub12ms;
		w.sampleUs += elapsedUs;
		if (gCf.gov.therm_tier) w.limitedUs += elapsedUs;
		if (elapsedUs > w.maxGapUs) w.maxGapUs = (uint32_t)elapsedUs;
	}

	static_assert(WUJI_SCMI_MAX_DOMAINS == 2, "Baldur has two CPU domains");
	uint64_t freqMHz = 0;
	static uint32_t getCount[WUJI_SCMI_MAX_DOMAINS];
	/* Cumulative samples for every active mode, independent of logging. */
	static uint64_t readUs[2], mhzUs[2], topUs[2];
	static uint64_t voteUs[2], voteMHzUs[2], belowUs[2];
	for (uint32_t d = 0U; d < gCf.numDomains; d++) {
		if (gCf.domains[d].opp_count == 0U) continue;
		// Only report observed firmware levels. A successful write is a request.
		auto &dom = gCf.domains[d];
		if (dom.fc_get.valid && gCf.fcGetVal[d].va32) {
			const uint32_t raw = *gCf.fcGetVal[d].va32;
			dom.hw_get_raw = raw;
			for (uint32_t i = 0; i < dom.opp_count; ++i) {
				if (wuji_scmi_domain_set_arg(&dom, i) != raw) continue;
				freqMHz |= (uint64_t)(uint16_t)dom.opp_mhz[i] << (32U + 16U * d);
				++getCount[d];
				if (dom.opp_mhz[i] > gCf.peak[d]) gCf.peak[d] = dom.opp_mhz[i];
				if (collect) {
					w.readUs[d] += elapsedUs;
					w.mhzUs[d] += dom.opp_mhz[i] * elapsedUs;
					if (i == gCf.gov.max_idx[d]) w.topUs[d] += elapsedUs;
				}
				if (track) {
					/* Compare the level we just read with the last successful
					 * request, before issuing the new vote. A lower reading
					 * is not by itself evidence of thermal throttling. */
					if (gCf.haveVote[d] && dom.cur_mhz) {
						voteUs[d] += elapsedUs;
						voteMHzUs[d] += dom.cur_mhz * elapsedUs;
						if (dom.opp_mhz[i] < dom.cur_mhz) belowUs[d] += elapsedUs;
					}
					readUs[d] += elapsedUs;
					mhzUs[d] += dom.opp_mhz[i] * elapsedUs;
					if (i == gCf.gov.max_idx[d]) topUs[d] += elapsedUs;
				}
				break;
			}
		}
		uint32_t wi = want[d];
		if (wi >= gCf.domains[d].opp_count) wi = gCf.domains[d].opp_count - 1U;
		if (wi != gCf.gov.cur_idx[d]) {
			int32_t st = 0;
			uint32_t arg = wuji_scmi_domain_set_arg(&gCf.domains[d], wi);
			if (applyDomainPerf(d, arg, &tr, &st) == 0) {
				gCf.gov.cur_idx[d] = wi;
				gCf.domains[d].cur_idx = wi;
				gCf.domains[d].cur_mhz = gCf.domains[d].opp_mhz[wi];
				gCf.haveVote[d] = true;
				gCf.gov.set_ok++;
			} else {
				gCf.gov.set_err++;
			}
		}
		freqMHz |= (uint64_t)(uint16_t)dom.cur_mhz << (16U * d);
	}
	static uint64_t coreActiveUs[WUJI_CPUFREQ_NUM_CPUS], coreTotalUs;
	if (track) {
		coreTotalUs += elapsedUs;
		for (unsigned c = 0; c < WUJI_CPUFREQ_NUM_CPUS; ++c) {
			coreActiveUs[c] += (elapsedUs * (uint64_t)gCf.cpuBusy[c]) / 1000ULL;
		}
	}
	/* Use the monotonic sample time as a generation. A reader which sees
	 * any new data word must also see the invalidation or the new time. */
	__atomic_store_n(&gCpuFreqAt, 0ULL, __ATOMIC_RELEASE);
	__atomic_store_n(&gCpuFreqThermal, thermal, __ATOMIC_RELEASE);
	__atomic_store_n(&gCpuFreqMHz, freqMHz, __ATOMIC_RELEASE);
	__atomic_store_n(&gCpuFreqReads, getCount[0] | ((uint64_t)getCount[1] << 32), __ATOMIC_RELEASE);
	__atomic_store_n(&gCpuCoreTotalUs, coreTotalUs, __ATOMIC_RELEASE);
	for (unsigned c = 0; c < WUJI_CPUFREQ_NUM_CPUS; ++c) {
		__atomic_store_n(&gCpuCoreBusyPm[c], gCf.cpuBusy[c], __ATOMIC_RELEASE);
		__atomic_store_n(&gCpuCoreActiveUs[c], coreActiveUs[c], __ATOMIC_RELEASE);
	}
	for (unsigned d = 0; d < 2; ++d) {
		__atomic_store_n(&gCpuHotDc[d], hot[d], __ATOMIC_RELEASE);
		__atomic_store_n(&gCpuHotCh[d], channel[d], __ATOMIC_RELEASE);
		__atomic_store_n(&gCpuValid[d], valid[d], __ATOMIC_RELEASE);
		__atomic_store_n(&gCpuReadUs[d], readUs[d], __ATOMIC_RELEASE);
		__atomic_store_n(&gCpuMHzUs[d], mhzUs[d], __ATOMIC_RELEASE);
		__atomic_store_n(&gCpuTopUs[d], topUs[d], __ATOMIC_RELEASE);
		__atomic_store_n(&gCpuVoteUs[d], voteUs[d], __ATOMIC_RELEASE);
		__atomic_store_n(&gCpuVoteMHzUs[d], voteMHzUs[d], __ATOMIC_RELEASE);
		__atomic_store_n(&gCpuBelowUs[d], belowUs[d], __ATOMIC_RELEASE);
	}
	__atomic_store_n(&gCpuFreqAt, sample, __ATOMIC_RELEASE);

	const uint64_t flightPeriod = asleep ? 30000ULL : 1000ULL;
	if (now - gCf.flightAt >= flightPeriod) {
		int bMv = 0, bMa = 0;
		if (&baldur_battery_last_mv_ma) baldur_battery_last_mv_ma(&bMv, &bMa);
		const int32_t gpuDc = &baldur_a840_temp_dc ? baldur_a840_temp_dc() : -1000;
		const uint32_t gpuTier = &baldur_a840_thermal_tier ? baldur_a840_thermal_tier() : 0U;
		const uint32_t gpuCap = &baldur_a840_cap_mhz ? baldur_a840_cap_mhz() : 0U;
		baldur_flight_record_heartbeat(now, maxTemp, gpuDc,
		    gCf.domains[0].cur_mhz, gCf.domains[1].cur_mhz, gpuCap,
		    gCf.gov.therm_tier, gpuTier, bMv, bMa, extState, effMode);
		gCf.flightAt = now;
	}

	if (gCf.gov.mode == 3U && now - gCf.reportAt >= 6000ULL && !(tflags & WUJI_THERM_SCREEN_OFF)) {
		// Sampled firmware levels, not cycle counts. gap and kick measure governor dispatch.
		auto ratio = [](uint64_t n, uint64_t total) { return total ? (uint32_t)(n / total) : 0U; };
		printf("BALDUR-CPUFREQ: busy_pm=%u/%u req=%u/%u get=%u/%u peak_MHz=%u/%u temp_dC=%d/%d tier=%u touch=%u err=%u\n",
		       gCf.busy[0], gCf.busy[1], gCf.domains[0].cur_mhz, gCf.domains[1].cur_mhz,
		       gCf.domains[0].hw_get_raw, gCf.domains[1].hw_get_raw, gCf.peak[0], gCf.peak[1],
		       gCf.cpuTempDc[0], gCf.cpuTempDc[1], gCf.gov.therm_tier, touchEv, gCf.gov.set_err);
		printf("BALDUR-CPUFREQ: mean_MHz=%u/%u top_pm=%u/%u limit_pm=%u samples=%u gap_us=%u kick_us=%u r27=%u sub12ms=%u held_cooling=%u pm=%u ulk=%u\n",
		       ratio(w.mhzUs[0], w.readUs[0]), ratio(w.mhzUs[1], w.readUs[1]),
		       ratio(w.topUs[0] * 1000U, w.readUs[0]), ratio(w.topUs[1] * 1000U, w.readUs[1]),
		       ratio(w.limitedUs * 1000U, w.sampleUs), w.samples, w.maxGapUs, w.maxKickUs, gCf.gov.legacy_boost, w.sub12ms, w.heldCooling,
		       (unsigned)gCf.gov.eff_power_mode, (unsigned)gCf.gov.batt_small_unlocked);
		w = {};
		gCf.reportAt = now;
		gCf.peak[0] = gCf.peak[1] = 0;
	}
	if (gCf.govCall && gCf.gov.mode != 0U) {
		const uint32_t periodMs = samplePeriodMs(gCf.gov, now, asleep, submitted);
		uint64_t dl = 0ULL;
		clock_interval_to_deadline(periodMs, NSEC_PER_MSEC, &dl);
		thread_call_enter_delayed(gCf.govCall, dl);
	}
	__atomic_store_n(&gCf.govRunning, 0U, __ATOMIC_SEQ_CST);
	if (__atomic_exchange_n(&gCf.govRerun, 0U, __ATOMIC_SEQ_CST) != 0U && gCf.govCall && gCf.gov.mode != 0U) {
		(void)thread_call_enter(gCf.govCall);
	}
}

} /* namespace */

/* Bits 0..31: requested MHz (two uint16_t), 32..63: firmware readback
 * MHz. Reads are matching samples per domain (two uint32_t, wrapping). */
extern "C" uint64_t
baldur_cpu_freq_snapshot(uint64_t *at, uint64_t *reads, uint64_t readUs[2],
                         uint64_t mhzUs[2], uint64_t topUs[2])
{
	const uint64_t stamp = __atomic_load_n(&gCpuFreqAt, __ATOMIC_ACQUIRE);
	const uint64_t mhz = __atomic_load_n(&gCpuFreqMHz, __ATOMIC_ACQUIRE);
	const uint64_t count = __atomic_load_n(&gCpuFreqReads, __ATOMIC_ACQUIRE);
	for (unsigned d = 0; d < 2; ++d) {
		readUs[d] = __atomic_load_n(&gCpuReadUs[d], __ATOMIC_ACQUIRE);
		mhzUs[d] = __atomic_load_n(&gCpuMHzUs[d], __ATOMIC_ACQUIRE);
		topUs[d] = __atomic_load_n(&gCpuTopUs[d], __ATOMIC_ACQUIRE);
	}
	if (!stamp || stamp != __atomic_load_n(&gCpuFreqAt, __ATOMIC_ACQUIRE)) {
		*at = *reads = 0;
		for (unsigned d = 0; d < 2; ++d) readUs[d] = mhzUs[d] = topUs[d] = 0;
		return 0;
	}
	*at = stamp;
	*reads = count;
	return mhz;
}

extern "C" bool
baldur_cpu_vote_snapshot(uint64_t at, uint64_t voteUs[2], uint64_t voteMHzUs[2], uint64_t belowUs[2])
{
	if (!at || at != __atomic_load_n(&gCpuFreqAt, __ATOMIC_ACQUIRE)) return false;
	uint64_t times[2], targets[2], below[2];
	for (unsigned d = 0; d < 2; ++d) {
		times[d] = __atomic_load_n(&gCpuVoteUs[d], __ATOMIC_ACQUIRE);
		targets[d] = __atomic_load_n(&gCpuVoteMHzUs[d], __ATOMIC_ACQUIRE);
		below[d] = __atomic_load_n(&gCpuBelowUs[d], __ATOMIC_ACQUIRE);
	}
	if (at != __atomic_load_n(&gCpuFreqAt, __ATOMIC_ACQUIRE)) return false;
	for (unsigned d = 0; d < 2; ++d) {
		voteUs[d] = times[d];
		voteMHzUs[d] = targets[d];
		belowUs[d] = below[d];
	}
	return true;
}

/* Extend a successful frequency snapshot without changing its ABI.
 * at is its exact mach_absolute_time(), before conversion to microseconds.
 * On a concurrent publication leave every caller output untouched. */
extern "C" bool
baldur_cpu_tsens_snapshot(uint64_t at, int32_t hot[2], int32_t channel[2],
                           uint32_t valid[2], int32_t *dc, uint32_t *tier)
{
	if (!at || at != __atomic_load_n(&gCpuFreqAt, __ATOMIC_ACQUIRE)) return false;
	const uint32_t thermal = __atomic_load_n(&gCpuFreqThermal, __ATOMIC_ACQUIRE);
	int32_t values[2], indices[2];
	uint32_t masks[2];
	for (unsigned d = 0; d < 2; ++d) {
		values[d] = __atomic_load_n(&gCpuHotDc[d], __ATOMIC_ACQUIRE);
		indices[d] = __atomic_load_n(&gCpuHotCh[d], __ATOMIC_ACQUIRE);
		masks[d] = __atomic_load_n(&gCpuValid[d], __ATOMIC_ACQUIRE);
	}
	if (at != __atomic_load_n(&gCpuFreqAt, __ATOMIC_ACQUIRE)) return false;
	for (unsigned d = 0; d < 2; ++d) {
		hot[d] = values[d];
		channel[d] = indices[d];
		valid[d] = masks[d];
	}
	*dc = (int16_t)(thermal & 0xffffU);
	*tier = thermal >> 16;
	return true;
}

extern "C" int
baldur_thermal_configure(uint32_t cpu_c, uint32_t gpu_c)
{
	if (cpu_c == 0U && gpu_c == 0U) {
		cpu_c = gpu_c = kThermalDefaultC;
	} else if (cpu_c < WUJI_THERM_TIER1_MIN_C || cpu_c > WUJI_THERM_TIER1_MAX_C ||
	           gpu_c < WUJI_THERM_TIER1_MIN_C || gpu_c > WUJI_THERM_TIER1_MAX_C) {
		return -1;
	}
	const uint32_t old = __atomic_exchange_n(&gThermalSettings, cpu_c | (gpu_c << 8), __ATOMIC_ACQ_REL);
	if ((old & 0xffU) != cpu_c) baldur_cpufreq_wake_now();
	return 0;
}

extern "C" uint32_t
baldur_thermal_settings(void)
{
	return __atomic_load_n(&gThermalSettings, __ATOMIC_ACQUIRE);
}

extern "C" int32_t
baldur_cpu_temp_dc(void)
{
	return (int16_t)(__atomic_load_n(&gCpuThermalSample, __ATOMIC_ACQUIRE) & 0xffffU);
}

extern "C" uint32_t
baldur_cpu_thermal_tier(void)
{
	return __atomic_load_n(&gCpuThermalSample, __ATOMIC_ACQUIRE) >> 16;
}

extern "C" void
baldur_cpufreq_schedule_start(void)
{
	if (__atomic_exchange_n(&gCf.started, 1U, __ATOMIC_ACQ_REL) != 0U) return;
	gCf.govCall = thread_call_allocate(govCallback, nullptr);
	if (gCf.govCall) {
		uint64_t dl = 0ULL;
		clock_interval_to_deadline(1200U, NSEC_PER_MSEC, &dl);
		thread_call_enter_delayed(gCf.govCall, dl);
	}
}

extern "C" void
baldur_cpufreq_kick_touch(void)
{
	uint64_t nowAbs = 0ULL;
	clock_get_uptime(&nowAbs);
	/* R165: Decouple GPU interactive touch pre-boost from CPU governor readiness
	 * and coalesce at 20 ms so the first frame of touch/scroll starts at high GPU/DDR OPP. */
	static uint64_t gLastGpuTouchKickAbs = 0ULL;
	if (baldur_a840_kick_touch && !(__atomic_load_n(&baldur_screen_state, __ATOMIC_ACQUIRE) & 1U)) {
		const uint64_t lastGpu = __atomic_load_n(&gLastGpuTouchKickAbs, __ATOMIC_RELAXED);
		uint64_t dtGpuNs = 25000000ULL;
		if (lastGpu != 0ULL && nowAbs >= lastGpu) {
			absolutetime_to_nanoseconds(nowAbs - lastGpu, &dtGpuNs);
		}
		if (dtGpuNs >= 20000000ULL) {
			__atomic_store_n(&gLastGpuTouchKickAbs, nowAbs, __ATOMIC_RELAXED);
			baldur_a840_kick_touch();
		}
	}
	if (!__atomic_load_n(&gCf.ready, __ATOMIC_ACQUIRE) || !gCf.govCall || gCf.gov.mode == 0U) return;
	uint64_t lastAbs = __atomic_load_n(&gCf.lastTouchKickAbs, __ATOMIC_RELAXED);
	if (lastAbs != 0ULL && nowAbs >= lastAbs) {
		uint64_t dtNs = 0ULL;
		absolutetime_to_nanoseconds(nowAbs - lastAbs, &dtNs);
		if (dtNs < 50000000ULL) return;
	}
	__atomic_store_n(&gCf.lastTouchKickAbs, nowAbs, __ATOMIC_RELAXED);
	__atomic_add_fetch(&baldur_input_touch_events, 1U, __ATOMIC_RELEASE);
	__atomic_store_n(&gCf.govRerun, 1U, __ATOMIC_SEQ_CST);
	(void)thread_call_enter(gCf.govCall);
}

extern "C" void
baldur_cpufreq_wake_now(void)
{
	if (!__atomic_load_n(&gCf.ready, __ATOMIC_ACQUIRE) || !gCf.govCall || gCf.gov.mode == 0U) return;
	__atomic_store_n(&gCf.govRerun, 1U, __ATOMIC_SEQ_CST);
	(void)thread_call_enter(gCf.govCall);
}

extern "C" void
baldur_cpufreq_camera_convert(bool active)
{
	// The front capture lock serializes the sole stream. No touch,
	// display or DDR state is changed on its behalf.
	__atomic_store_n(&gCameraConvert, active ? 1U : 0U, __ATOMIC_RELEASE);
	baldur_cpufreq_wake_now();
}

extern "C" void
baldur_cpufreq_video_setup(bool active)
{
	// Session setup and capture allocation can overlap across clients.
	if (active) {
		if (__atomic_fetch_add(&gVideoSetup, 1U, __ATOMIC_ACQ_REL)) return;
	} else if (__atomic_sub_fetch(&gVideoSetup, 1U, __ATOMIC_ACQ_REL)) {
		return;
	}
	baldur_cpufreq_wake_now();
}

extern "C" void
baldur_cpufreq_vm(bool active)
{
	// The RM lock serializes all callers. Do not extend the touch or
	// display hold. The governor can see both active clients at once.
	__atomic_store_n(&gVmActive, active ? 1U : 0U, __ATOMIC_RELEASE);
	baldur_cpufreq_wake_now();
}

extern "C" void
baldur_cpufreq_set_mode(uint32_t mode)
{
	if (mode > 3U) mode = 2U;
	__atomic_store_n(&gCf.gov.mode, mode, __ATOMIC_RELEASE);
}

extern "C" uint32_t
baldur_cpufreq_get_mode(void)
{
	return __atomic_load_n(&gCf.gov.mode, __ATOMIC_ACQUIRE);
}

extern "C" bool
baldur_cpu_util_snapshot(uint64_t *at, uint64_t *total_us,
                         uint16_t busy_pm[WUJI_CPUFREQ_NUM_CPUS],
                         uint64_t active_us[WUJI_CPUFREQ_NUM_CPUS])
{
	if (!at || !total_us || !busy_pm || !active_us) return false;
	const uint64_t stamp = __atomic_load_n(&gCpuFreqAt, __ATOMIC_ACQUIRE);
	if (!stamp) return false;
	const uint64_t tot = __atomic_load_n(&gCpuCoreTotalUs, __ATOMIC_ACQUIRE);
	uint16_t bp[WUJI_CPUFREQ_NUM_CPUS];
	uint64_t au[WUJI_CPUFREQ_NUM_CPUS];
	for (unsigned c = 0; c < WUJI_CPUFREQ_NUM_CPUS; ++c) {
		bp[c] = __atomic_load_n(&gCpuCoreBusyPm[c], __ATOMIC_ACQUIRE);
		au[c] = __atomic_load_n(&gCpuCoreActiveUs[c], __ATOMIC_ACQUIRE);
	}
	if (stamp != __atomic_load_n(&gCpuFreqAt, __ATOMIC_ACQUIRE)) return false;
	*at = stamp;
	*total_us = tot;
	for (unsigned c = 0; c < WUJI_CPUFREQ_NUM_CPUS; ++c) {
		busy_pm[c] = bp[c];
		active_us[c] = au[c];
	}
	return true;
}

static size_t
appendLimitsDiag(char *buf, size_t cap, size_t n, const char *s, const struct wuji_limits &v)
{
	if (!buf || n >= cap) return cap ? cap - 1U : 0U;
	int k = snprintf(buf + n, cap - n,
	                 " %s(io,rc,st,max,min)=%d,%d,%d,%u,%u",
	                 s, v.io, v.rc, v.st, v.max, v.min);
	if (k < 0) return n;
	if ((size_t)k >= cap - n) return cap - 1U;
	return n + (size_t)k;
}

extern "C" size_t
baldur_cpufreq_format_diag(char *buf, size_t cap)
{
	if (!buf || !cap) return 0U;

	size_t n = 0U;

#define DIAG_APPEND(...) do { \
	int k_ = snprintf(buf + n, cap - n, __VA_ARGS__); \
	if (k_ < 0) return n; \
	if ((size_t)k_ >= cap - n) return cap - 1U; \
	n += (size_t)k_; \
} while (0)

	if (!__atomic_load_n(&gCf.ready, __ATOMIC_ACQUIRE)) {
		DIAG_APPEND("ready=0");
		return n;
	}

	const uint64_t live = __atomic_load_n(&gCpuFreqMHz, __ATOMIC_ACQUIRE);

	DIAG_APPEND("ready=1 proto=0x%x mode=%u camera_convert=%u vm_active=%u video_setup=%u",
	            gCf.protoVer, baldur_cpufreq_get_mode(), __atomic_load_n(&gCameraConvert, __ATOMIC_ACQUIRE),
	            __atomic_load_n(&gVmActive, __ATOMIC_ACQUIRE), __atomic_load_n(&gVideoSetup, __ATOMIC_ACQUIRE));

	for (unsigned d = 0U; d < gCf.numDomains; d++) {
		const struct wuji_scmi_domain &a = gCf.domains[d];

		DIAG_APPEND(
			" d%u attrs=0x%x "
			"sustained_freq_khz=%u "
			"sustained_perf=%u "
			"indexed=%u count=%u "
			"req_mhz=%u fc_mhz=%u",
			d, a.domain_attrs,
			a.sustained_freq_khz,
			a.sustained_perf,
			a.level_indexing,
			a.opp_count,
			(unsigned)(live >> (16U * d)) & 65535U,
			(unsigned)(live >> (32U + 16U * d)) & 65535U
		);

		n = appendLimitsDiag(buf, cap, n, "before", a.before);
		n = appendLimitsDiag(buf, cap, n, "set", a.set);
		n = appendLimitsDiag(buf, cap, n, "after", a.after);

		DIAG_APPEND(
			" boot_level(rc,st,raw)=%d,%d,%u "
			"boot_fc(valid,raw)=%u,%u",
			a.level_rc, a.level_st, a.level_read,
			a.fc_present, a.fc_read
		);

		for (unsigned j = 0U; j < 3U && j < a.opp_count; j++) {
			unsigned i = a.opp_count - 1U - j;

			DIAG_APPEND(
				" opp%u(mhz,perf,lidx,ind_raw,wire)=%u,%u,%u,%u,%u",
				i, a.opp_mhz[i], a.raw_perf[i],
				a.opp_lidx[i], a.indicative[i],
				wuji_scmi_domain_set_arg(&a, i)
			);
		}
	}

#undef DIAG_APPEND

	return n;
}

extern "C" size_t
baldur_sched_format_status(char *buf, size_t cap)
{
	if (!buf || cap < 32U) return 0U;
	const uint32_t req = baldur_sched_profile_get();
	const int ext = baldur_power_source_state ? baldur_power_source_state() : -1;
	const int byp = baldur_power_bypass_active ? baldur_power_bypass_active() : 0;
	const uint32_t emode = (&baldur_edge_active_mode != nullptr)
	    ? __atomic_load_n(&baldur_edge_active_mode, __ATOMIC_ACQUIRE) : 0U;
	int n = snprintf(buf, cap,
	    "profile=%u eff=%u ext=%d bypass=%d edge=%u d0_cap_pct=%u small_unlock=%u "
	    "d0_mhz=%u d1_mhz=%u busy=%u/%u tier=%u/%u/%u",
	    (unsigned)req, (unsigned)gCf.gov.eff_power_mode, ext, byp, (unsigned)emode,
	    (unsigned)baldur_batt_small_cap_pct_get(), (unsigned)gCf.gov.batt_small_unlocked,
	    gCf.domains[0].cur_mhz, gCf.numDomains > 1U ? gCf.domains[1].cur_mhz : 0U,
	    (unsigned)gCf.busy[0], (unsigned)gCf.busy[1],
	    (unsigned)gCf.gov.therm_tier, (unsigned)gCf.gov.dom_tier[0], (unsigned)gCf.gov.dom_tier[1]);
	if (n <= 0) return 0U;
	return (size_t)n < cap ? (size_t)n : cap - 1U;
}
