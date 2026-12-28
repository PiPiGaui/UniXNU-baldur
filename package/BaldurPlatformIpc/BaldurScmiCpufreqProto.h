/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * SM8850 (TB324ZC / qcom,canoe) ARM SCMI Performance Protocol (0x13) over qcom,pdp-scmi
 * + Automatic Dual-Cluster CPU Frequency Governor (touch-boost + GPU hint + thermal safety).
 * Pure freestanding C: shared identically between XNU kernel and ASan+UBSan host tests. */
#ifndef WUJI_SCMI_CPUFREQ_PROTO_H
#define WUJI_SCMI_CPUFREQ_PROTO_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* --- Verified SM8850 (canoe_v2.dts) PDP-SCMI Hardware Addresses --- */
#define WUJI_PDP0_TX_MBOX_BASE    0x19980000ULL /* qcom,pdp0@0x19980000 tx (size 0x300) */
#define WUJI_PDP0_TX_MBOX_SIZE    0x00001000ULL
#define WUJI_PDP0_TX_CMD_OFF      0x00000100U   /* APSS_CPUCP_TX_MBOX_CMD(chan=0) */
#define WUJI_PDP0_TX_CMD_TRIG_OFF 0x00000104U   /* + APSS_CPUCP_MBOX_CMD_OFF (0x4) */

#define WUJI_PDP_SRAM_BASE        0x81F08000ULL /* pdp-sram@81f08000 (size 0x200) */
#define WUJI_PDP_SRAM_SIZE        0x00001000ULL
#define WUJI_PDP_SCMI_TX_OFF      0x00000100U   /* scmi-shmem@100 (phandle 0xa7, size 0x80) */
#define WUJI_PDP_SCMI_SHMEM_SIZE  0x00000080U

/* --- Standard ARM SCMI v2/v3/v4 Protocol 0x13 (Performance Domain Management) --- */
#define WUJI_SCMI_PROTO_PERF          0x13U
#define WUJI_SCMI_MSG_VERSION         0x00U
#define WUJI_SCMI_MSG_PROTO_ATTRS     0x01U
#define WUJI_SCMI_MSG_DOMAIN_ATTRS    0x03U
#define WUJI_SCMI_MSG_DESCRIBE_LEVELS 0x04U
#define WUJI_SCMI_MSG_LIMITS_SET      0x05U
#define WUJI_SCMI_MSG_LIMITS_GET      0x06U
#define WUJI_SCMI_MSG_LEVEL_SET       0x07U
#define WUJI_SCMI_MSG_LEVEL_GET       0x08U
#define WUJI_SCMI_MSG_DESCRIBE_FC     0x0BU

#define WUJI_SCMI_SHMEM_STAT_FREE     0x00000001U
#define WUJI_SCMI_SHMEM_STAT_ERROR    0x00000002U

#define WUJI_SCMI_MAX_DOMAINS         2U   /* Domain 0: CPU 0..5 (Perf), Domain 1: CPU 6..7 (Prime) */
#define WUJI_SCMI_MAX_OPPS            64U
#define WUJI_CPUFREQ_NUM_CPUS         8U
#define WUJI_CPUFREQ_DOM0_CPUS        6U
#define WUJI_CPUFREQ_BUSY_MIN_PM      150U /* >= 15.0% busiest core starts schedutil demand scaling */
#define WUJI_CPUFREQ_BUSY_HISPEED_PM  850U /* >= 85.0% busiest core jumps immediately to top OPP */

struct wuji_scmi_shmem {
	uint32_t reserved0;       /* +0x00 */
	uint32_t channel_status;  /* +0x04 */
	uint32_t reserved1[2];    /* +0x08..+0x0C */
	uint32_t flags;           /* +0x10 */
	uint32_t length;          /* +0x14 */
	uint32_t msg_header;      /* +0x18 */
	uint32_t msg_payload[26]; /* +0x1C..+0x7B (96 bytes inside 0x80 shmem) */
};

/* ARM SCMI DEN0056D/E PERF_DESCRIBE_FASTCHANNEL (0x0B) 44-byte descriptor (verified in SM8850 ClockDxe.efi). */
struct wuji_scmi_fastchannel {
	uint8_t  valid;
	uint8_t  has_db;
	uint8_t  db_width;        /* SCMI bits [2:1]: 0/1/2/3 = 8/16/32/64 bits */
	uint8_t  pad;
	uint32_t attributes;
	uint32_t rate_limit;
	uint64_t chan_addr;
	uint32_t chan_size;
	uint64_t db_addr;
	uint64_t db_set_mask;
	uint64_t db_preserve_mask;
};

struct wuji_limits {
	int      io;
	int      rc;
	int32_t  st;
	uint32_t max;
	uint32_t min;
};

struct wuji_scmi_domain {
	uint32_t domain_id;
	uint32_t domain_attrs;
	uint32_t level_indexing;
	uint32_t use_lidx;        /* 0=write opp_perf[i], 1=write opp_lidx[i] (ClockDxe index fallback) */
	uint32_t sustained_freq_khz;
	uint32_t sustained_perf;
	uint32_t rate_limit_us;
	uint32_t opp_count;
	uint32_t opp_perf[WUJI_SCMI_MAX_OPPS];
	uint32_t opp_lidx[WUJI_SCMI_MAX_OPPS];
	uint32_t opp_mhz[WUJI_SCMI_MAX_OPPS];
	uint32_t cur_perf;
	uint32_t cur_mhz;
	uint32_t cur_idx;
	uint32_t target_idx;
	uint32_t boot_mhz;
	uint32_t lim_init_min;
	uint32_t lim_init_max;
	uint32_t lim_min;
	uint32_t lim_max;
	uint32_t hw_get_raw;
	struct wuji_limits before;
	struct wuji_limits set;
	struct wuji_limits after;
	uint32_t raw_perf[WUJI_SCMI_MAX_OPPS];
	uint32_t indicative[WUJI_SCMI_MAX_OPPS];
	int      level_rc;
	int32_t  level_st;
	uint32_t level_read;
	uint32_t fc_read;
	uint32_t fc_present;
	struct wuji_scmi_fastchannel fc_set;
	struct wuji_scmi_fastchannel fc_get;
	char     name[16];
};

struct wuji_scmi_transport {
	void *ctx;
	/* Perform one synchronous SCMI transaction: writes payload_words, rings doorbell,
	 * polls channel_status FREE up to timeout, returns 0 on transport OK (resp_words filled). */
	int (*xfer)(void *ctx, uint32_t header,
	            const uint32_t *tx_words, uint32_t tx_nwords,
	            uint32_t *rx_words, uint32_t rx_cap, uint32_t *rx_nwords);
};

int wuji_limits_capture(const struct wuji_scmi_transport *tr,
                        uint32_t domain_id,
                        int set,
                        uint32_t range_max,
                        uint32_t range_min,
                        struct wuji_limits *out);

/* SM8850 (canoe_v2.dts) CPU cluster TSENS blocks (qcom,tsens-v2, status regs at +0xa0 + 4*i) */
#define WUJI_TSENS1_PA                0x0C22A000ULL /* dom0 (Perf 6x Oryon): 12 sensors */
#define WUJI_TSENS1_COUNT             12U
#define WUJI_TSENS3_PA                0x0C22C000ULL /* dom1 (Prime 2x Oryon): 4 sensors */
#define WUJI_TSENS3_COUNT             4U
#define WUJI_TSENS_STATUS_OFF         0x00A0U
#define WUJI_TSENS_VALID_BIT          (1U << 21)
#define WUJI_TSENS_INVALID_DC         (-1000)

/* Thermal / power hint bits passed in thermal_flags to wuji_cpufreq_gov_step() */
#define WUJI_THERM_VALID              0x1U
#define WUJI_THERM_LIMITED            0x2U
#define WUJI_THERM_EMERGENCY          0x4U
#define WUJI_CPU_CAMERA_CONVERT       (1U << 15) /* streaming Bayer to YUY2 */
#define WUJI_CPU_VM                   (1U << 16) /* synchronous guest and RM */
#define WUJI_CPU_VIDEO_SETUP          (1U << 17) /* wire decoder session buffers */
#define WUJI_THERM_SCREEN_OFF         (1U << 8)
#define WUJI_THERM_HOLD_COOL          (1U << 9)
#define WUJI_THERM_DISP_ACTIVE        (1U << 10)
#define WUJI_THERM_EXT_ACTIVE         (1U << 11)
#define WUJI_THERM_ON_BATTERY         (1U << 12) /* R161: unplugged battery mode (limit small, Prime-first UI, FPS-first unlock) */
#define WUJI_THERM_PROFILE_LEGACY     (1U << 13) /* R161: legacy R160 spread/DVFS for A/B rollback */
#define WUJI_THERM_LOW_POWER          (1U << 14) /* R170: macOS Low Power Mode (50% Perf / 65% Prime caps, efficiency-first) */

/* R161 power-aware scheduling profile selector (hw.baldur_sched_profile). */
#define WUJI_SCHED_PROFILE_AUTO       0U
#define WUJI_SCHED_PROFILE_AC         1U
#define WUJI_SCHED_PROFILE_BATTERY    2U
#define WUJI_SCHED_PROFILE_LEGACY     3U
#define WUJI_BATT_SMALL_CAP_DEFAULT_PCT 65U
#define WUJI_BATT_SMALL_CAP_MIN_PCT     40U
#define WUJI_BATT_SMALL_CAP_MAX_PCT     100U

/* Joint CPU-display-thermal policy bits (hw.baldur_cpu_joint_policy, R160 default 3 = 7/3/1). */
#define WUJI_CPU_JOINT_PER_CLUSTER_T1 (1U << 0)
#define WUJI_CPU_JOINT_DISP_BOOST     (1U << 1)
#define WUJI_CPU_JOINT_MASK           0x3U

/* First tier is adjustable in whole degrees C (55..120 C; SM8850P hot=120 C,
 * critical=125 C, HW TSENS reset=130 C). Default 110/115/120 C keeps silicon
 * strictly below 125 C critical while unlocking full burst headroom. */
#define WUJI_THERM_TIER1_MIN_C        55U
#define WUJI_THERM_TIER1_MAX_C        114U
#define WUJI_THERM_TIER1_ENTER_DC     1100 /* default 110 C, or WUJI_THERM_LIMITED -> cap 70% d0 / 55% d1 */
#define WUJI_THERM_TIER1_CLEAR_DC     1070 /* default clear point (-3 C) */
#define WUJI_THERM_TIER2_ENTER_DC     1150 /* default >= 115.0 C -> cap 55% d0 / 42% d1 */
#define WUJI_THERM_TIER2_CLEAR_DC     1120 /* <= 112.0 C clears tier 2 -> tier 1 */
#define WUJI_THERM_TIER3_ENTER_DC     1200 /* default >= 120.0 C (Battery OPP0, else 35% d0 / 25% d1) */
#define WUJI_THERM_TIER3_CLEAR_DC     1170 /* <= 117.0 C clears tier 3 -> tier 2 */
#define WUJI_THERM_HYST_DC            30   /* 3.0 C hysteresis for all three tiers */

static inline void
wuji_therm_compute_trips(uint32_t tier1_c, int32_t trips_out[3])
{
	if (tier1_c < WUJI_THERM_TIER1_MIN_C || tier1_c > WUJI_THERM_TIER1_MAX_C) {
		tier1_c = WUJI_THERM_TIER1_ENTER_DC / 10U;
	}
	uint32_t t2 = tier1_c + 3U;
	if (t2 < (WUJI_THERM_TIER2_ENTER_DC / 10U)) t2 = WUJI_THERM_TIER2_ENTER_DC / 10U;
	if (t2 > 122U) t2 = 122U;
	uint32_t t3 = tier1_c + 6U;
	if (t3 < (WUJI_THERM_TIER3_ENTER_DC / 10U)) t3 = WUJI_THERM_TIER3_ENTER_DC / 10U;
	if (t3 > 124U) t3 = 124U;
	if (t3 <= t2) t3 = (t2 < 124U) ? (t2 + 1U) : 124U;
	trips_out[0] = (int32_t)(tier1_c * 10U);
	trips_out[1] = (int32_t)(t2 * 10U);
	trips_out[2] = (int32_t)(t3 * 10U);
}

struct wuji_cpufreq_gov {
	uint32_t mode;            /* 0=probe-only, 1=max, 2=auto, 3=performance under load */
	uint32_t last_touch_ev;
	uint32_t last_gpu_hint;
	uint64_t touch_hold_until_ms;
	uint64_t gpu_hold_until_ms;
	uint64_t last_step_down_ms;
	uint64_t gpu_win_start_ms;
	uint32_t gpu_win_start_submits;
	uint32_t gpu_rate_hz;
	uint32_t boost_count;
	uint32_t set_ok;
	uint32_t set_err;
	uint32_t cur_idx[WUJI_SCMI_MAX_DOMAINS];
	uint32_t min_idx[WUJI_SCMI_MAX_DOMAINS];
	uint32_t max_idx[WUJI_SCMI_MAX_DOMAINS];
	uint16_t last_busy_pm[WUJI_SCMI_MAX_DOMAINS]; /* 0..1000 busiest-core utilization per cluster */
	uint8_t  therm_tier;      /* 0=cool, 1=adjustable, 2=76C, 3=82C */
	uint8_t  legacy_boost;    /* tb-cpu-r27=1 restores the original mode 3 policy */
	uint8_t  tier1_c;         /* first tier entry point in whole degrees C */
	bool     held_cooling;    /* a colder tier was deferred on this sample */
	uint32_t hotspot_bit;     /* local channel in each 16-bit bank, zero until observed */
	uint64_t last_touch_ms;
	uint64_t peak_until_ms[WUJI_SCMI_MAX_DOMAINS];
	uint64_t gpu_sample_ms;
	uint64_t gpu_recent_ms[4]; /* Earliest possible times of the last four cold submits. */
	uint32_t joint_policy;                           /* 0=default, bit0=per-cluster T1, bit1=disp boost */
	uint8_t  dom_tier[WUJI_SCMI_MAX_DOMAINS];        /* per-cluster effective tier (0..3) */
	uint8_t  dom_hold_cool[WUJI_SCMI_MAX_DOMAINS];   /* per-cluster R95 hotspot-dropout hold */
	int32_t  dom_temp_dc[WUJI_SCMI_MAX_DOMAINS];     /* per-cluster hottest TSENS reading (0.1 C) */
	uint32_t dom_hotspot_bit[WUJI_SCMI_MAX_DOMAINS]; /* per-cluster local hotspot channel bit */
	uint64_t disp_hold_until_ms;                     /* display swap/latch activity hold */
	uint64_t ext_hold_until_ms;                      /* external DP activity hold */
	uint8_t  batt_small_cap_pct;                     /* R161: battery small-core cap % (40..100, default 65) */
	uint8_t  batt_small_unlocked;                    /* R161: 1 when FPS-first escape hatch lifted small-core cap */
	uint8_t  eff_power_mode;                         /* R161: 1=AC/bypass, 2=Battery, 3=Legacy */
	uint64_t batt_unlock_until_ms;                   /* R161: hold small-core unlock for 200 ms */
};

static inline uint32_t
wuji_scmi_make_header(uint8_t msg_id, uint8_t proto_id, uint16_t token)
{
	return ((uint32_t)msg_id & 0xFFU) |
	       (((uint32_t)proto_id & 0xFFU) << 10) |
	       (((uint32_t)token & 0x3FFU) << 18);
}

uint32_t wuji_scmi_perf_to_mhz(const struct wuji_scmi_domain *d, uint32_t perf);
uint32_t wuji_scmi_domain_set_arg(const struct wuji_scmi_domain *d, uint32_t idx);
int      wuji_scmi_probe_perf(const struct wuji_scmi_transport *tr,
                              uint32_t *proto_ver_out,
                              uint32_t *num_domains_out,
                              struct wuji_scmi_domain domains[WUJI_SCMI_MAX_DOMAINS],
                              int32_t *last_scmi_status_out);
int      wuji_scmi_perf_get(const struct wuji_scmi_transport *tr, uint32_t domain_id,
                            uint32_t *perf_out, int32_t *scmi_status_out);
int      wuji_scmi_perf_set(const struct wuji_scmi_transport *tr, uint32_t domain_id,
                            uint32_t perf_level, int32_t *scmi_status_out);
int      wuji_scmi_perf_limits_get(const struct wuji_scmi_transport *tr, uint32_t domain_id,
                                   uint32_t *range_max_out, uint32_t *range_min_out,
                                   int32_t *scmi_status_out);
int      wuji_scmi_perf_limits_set(const struct wuji_scmi_transport *tr, uint32_t domain_id,
                                   uint32_t range_max, uint32_t range_min,
                                   int32_t *scmi_status_out);
int      wuji_scmi_perf_describe_fc(const struct wuji_scmi_transport *tr, uint32_t domain_id,
                                    uint32_t message_id, struct wuji_scmi_fastchannel *fc_out,
                                    int32_t *scmi_status_out);

int32_t  wuji_tsens_decode_status(uint32_t raw_reg);
void     wuji_cpufreq_compute_per_cpu_busy(uint64_t dt_ticks,
                                           const uint64_t cur_idle[WUJI_CPUFREQ_NUM_CPUS],
                                           uint64_t prev_idle[WUJI_CPUFREQ_NUM_CPUS],
                                           uint16_t cpu_busy_pm_out[WUJI_CPUFREQ_NUM_CPUS],
                                           uint16_t cluster_busy_pm_out[WUJI_SCMI_MAX_DOMAINS]);
void     wuji_cpufreq_compute_cluster_busy(uint64_t dt_ticks,
                                           const uint64_t cur_idle[WUJI_CPUFREQ_NUM_CPUS],
                                           uint64_t prev_idle[WUJI_CPUFREQ_NUM_CPUS],
                                           uint16_t busy_pm_out[WUJI_SCMI_MAX_DOMAINS]);
uint32_t wuji_cpufreq_tsens_flags(struct wuji_cpufreq_gov *g,
                                   uint32_t valid_mask, uint32_t hottest_bit);
uint32_t wuji_cpufreq_tsens_flags_dom(struct wuji_cpufreq_gov *g, uint32_t domain,
                                      uint32_t valid_mask, uint32_t hottest_bit);
#ifdef KERNEL
uint32_t baldur_cpu_joint_policy_get(void);
void     baldur_cpu_joint_policy_set(uint32_t value);
uint32_t baldur_sched_profile_get(void);
void     baldur_sched_profile_set(uint32_t value);
uint8_t  baldur_sched_resolve(uint32_t profile, int external);
uint32_t baldur_batt_small_cap_pct_get(void);
void     baldur_batt_small_cap_pct_set(uint32_t pct);
uint32_t baldur_cpufreq_get_mode(void);
bool     baldur_cpu_util_snapshot(uint64_t *at, uint64_t *total_us,
                                  uint16_t busy_pm[WUJI_CPUFREQ_NUM_CPUS],
                                  uint64_t active_us[WUJI_CPUFREQ_NUM_CPUS]);
size_t   baldur_sched_format_status(char *buf, size_t cap);
#endif
void     wuji_cpufreq_gov_init(struct wuji_cpufreq_gov *g, uint32_t mode,
                               const struct wuji_scmi_domain domains[WUJI_SCMI_MAX_DOMAINS],
                               uint32_t num_domains);
void     wuji_cpufreq_gov_step_ex(struct wuji_cpufreq_gov *g,
                                  const struct wuji_scmi_domain domains[WUJI_SCMI_MAX_DOMAINS],
                                  uint32_t num_domains,
                                  uint64_t now_ms,
                                  uint32_t touch_events,
                                  uint32_t gpu_submits,
                                  int32_t cpu_temp_dc,
                                  uint32_t thermal_flags,
                                  const uint16_t *cluster_busy_pm,
                                  uint32_t desired_idx_out[WUJI_SCMI_MAX_DOMAINS]);
void     wuji_cpufreq_gov_step(struct wuji_cpufreq_gov *g,
                               const struct wuji_scmi_domain domains[WUJI_SCMI_MAX_DOMAINS],
                               uint32_t num_domains,
                               uint64_t now_ms,
                               uint32_t touch_events,
                               uint32_t gpu_submits,
                               int32_t cpu_temp_dc,
                               uint32_t thermal_flags,
                               uint32_t desired_idx_out[WUJI_SCMI_MAX_DOMAINS]);

#ifdef __cplusplus
}
#endif
#endif
