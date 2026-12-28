/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * SM8850 ARM SCMI Performance Protocol (0x13, v2/v3 & v4.0 0x40000) + Dual-Cluster CPU Auto Governor.
 * Pure freestanding C (no libc/OS headers) for identical kernel + host ASan/UBSan execution. */
#ifdef KERNEL
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/sysctl.h>
#include <sys/errno.h>
#endif
#include "BaldurScmiCpufreqProto.h"

uint32_t
wuji_scmi_perf_to_mhz(const struct wuji_scmi_domain *d, uint32_t perf)
{
	if (perf == 0U) return 0U;
	if (d && d->sustained_freq_khz > 0U && d->sustained_perf > 0U) {
		uint64_t khz = ((uint64_t)perf * (uint64_t)d->sustained_freq_khz + (d->sustained_perf / 2U))
		               / (uint64_t)d->sustained_perf;
		return (uint32_t)((khz + 500ULL) / 1000ULL);
	}
	if (perf > 100000U) return (perf + 500U) / 1000U;
	return perf;
}

static uint32_t
indicative_to_mhz(uint32_t freq_raw)
{
	if (freq_raw == 0U) return 0U;
	/* SCMI v4 indicative_freq is in kHz (e.g. 384000..4608000) or MHz */
	if (freq_raw > 100000U) return (freq_raw + 500U) / 1000U;
	return freq_raw;
}

static uint32_t
find_nearest_opp_idx(const struct wuji_scmi_domain *d, uint32_t perf_or_idx)
{
	if (!d || d->opp_count == 0U) return 0U;
	uint32_t best = 0U;
	uint32_t best_diff = 0xFFFFFFFFU;
	for (uint32_t i = 0U; i < d->opp_count; i++) {
		uint32_t p = d->opp_perf[i];
		uint32_t diff = (p >= perf_or_idx) ? (p - perf_or_idx) : (perf_or_idx - p);
		if (diff < best_diff) {
			best_diff = diff;
			best = i;
		}
	}
	return best;
}

uint32_t
wuji_scmi_domain_set_arg(const struct wuji_scmi_domain *d, uint32_t idx)
{
	if (!d || d->opp_count == 0U) return 0U;
	if (idx >= d->opp_count) idx = d->opp_count - 1U;
	return d->use_lidx ? d->opp_lidx[idx] : d->opp_perf[idx];
}

int
wuji_scmi_perf_get(const struct wuji_scmi_transport *tr, uint32_t domain_id,
                   uint32_t *perf_out, int32_t *scmi_status_out)
{
	if (!tr || !tr->xfer || !perf_out) return -1;
	uint32_t tx[1] = { domain_id };
	uint32_t rx[4] = { 0, 0, 0, 0 };
	uint32_t rx_n = 0U;
	uint32_t hdr = wuji_scmi_make_header(WUJI_SCMI_MSG_LEVEL_GET, WUJI_SCMI_PROTO_PERF, 0x10U);
	int rc = tr->xfer(tr->ctx, hdr, tx, 1U, rx, 4U, &rx_n);
	if (rc != 0 || rx_n < 1U) return -2;
	int32_t st = (int32_t)rx[0];
	if (scmi_status_out) *scmi_status_out = st;
	if (st != 0) return -3;
	if (rx_n < 2U) return -2;
	*perf_out = rx[1];
	return 0;
}

int
wuji_scmi_perf_set(const struct wuji_scmi_transport *tr, uint32_t domain_id,
                   uint32_t perf_level, int32_t *scmi_status_out)
{
	if (!tr || !tr->xfer) return -1;
	uint32_t tx[2] = { domain_id, perf_level };
	uint32_t rx[4] = { 0, 0, 0, 0 };
	uint32_t rx_n = 0U;
	uint32_t hdr = wuji_scmi_make_header(WUJI_SCMI_MSG_LEVEL_SET, WUJI_SCMI_PROTO_PERF, 0x11U);
	int rc = tr->xfer(tr->ctx, hdr, tx, 2U, rx, 4U, &rx_n);
	if (rc != 0 || rx_n < 1U) return -2;
	int32_t st = (int32_t)rx[0];
	if (scmi_status_out) *scmi_status_out = st;
	return (st == 0) ? 0 : -3;
}

int
wuji_limits_capture(const struct wuji_scmi_transport *tr,
                    uint32_t d,
                    int set,
                    uint32_t hi,
                    uint32_t lo,
                    struct wuji_limits *z)
{
	if (!z) return -1;

	*z = (struct wuji_limits){
		INT32_MIN, -1, INT32_MIN, hi, lo
	};

	if (!tr || !tr->xfer)
		return -1;

	uint32_t tx[3] = { d, hi, lo };
	uint32_t rx[26] = { 0 };
	uint32_t n = 0;

	uint32_t h = wuji_scmi_make_header(
		set ? WUJI_SCMI_MSG_LIMITS_SET : WUJI_SCMI_MSG_LIMITS_GET,
		WUJI_SCMI_PROTO_PERF,
		set ? 0x13U : 0x12U
	);

	z->io = tr->xfer(
		tr->ctx, h, tx, set ? 3U : 1U,
		rx, 26U, &n
	);

	if (z->io || !n)
		return (z->rc = -2);

	z->st = (int32_t)rx[0];

	if (z->st)
		return (z->rc = -3);

	if (n != (set ? 1U : 3U))
		return (z->rc = -2);

	if (!set) {
		z->max = rx[1];
		z->min = rx[2];
	}

	z->rc = 0;
	return 0;
}

int
wuji_scmi_perf_limits_get(const struct wuji_scmi_transport *tr, uint32_t d,
                          uint32_t *hi, uint32_t *lo, int32_t *st)
{
	struct wuji_limits z;

	int r = wuji_limits_capture(tr, d, 0, 0, 0, &z);

	if (st) *st = z.st;
	if (!r && hi) *hi = z.max;
	if (!r && lo) *lo = z.min;

	return r;
}

int
wuji_scmi_perf_limits_set(const struct wuji_scmi_transport *tr, uint32_t d,
                          uint32_t hi, uint32_t lo, int32_t *st)
{
	struct wuji_limits z;

	int r = wuji_limits_capture(tr, d, 1, hi, lo, &z);

	if (st) *st = z.st;

	return r;
}

int
wuji_scmi_perf_describe_fc(const struct wuji_scmi_transport *tr, uint32_t domain_id,
                           uint32_t message_id, struct wuji_scmi_fastchannel *fc_out,
                           int32_t *scmi_status_out)
{
	if (!tr || !tr->xfer || !fc_out) return -1;
	for (size_t z = 0; z < sizeof(*fc_out); z++) ((uint8_t *)fc_out)[z] = 0U;
	uint32_t tx[2] = { domain_id, message_id };
	uint32_t rx[16];
	for (size_t i = 0; i < 16U; i++) rx[i] = 0U;
	uint32_t rx_n = 0U;
	uint32_t hdr = wuji_scmi_make_header(WUJI_SCMI_MSG_DESCRIBE_FC, WUJI_SCMI_PROTO_PERF, 0x14U);
	int rc = tr->xfer(tr->ctx, hdr, tx, 2U, rx, 16U, &rx_n);
	if (rc != 0 || rx_n < 6U) return -2;
	int32_t st = (int32_t)rx[0];
	if (scmi_status_out) *scmi_status_out = st;
	if (st != 0) return -3;

	fc_out->attributes = rx[1];
	fc_out->has_db     = (rx[1] & 1U) ? 1U : 0U;
	fc_out->db_width   = (uint8_t)((rx[1] >> 1) & 3U);
	fc_out->rate_limit = rx[2];
	fc_out->chan_addr  = ((uint64_t)rx[4] << 32) | (uint64_t)rx[3];
	fc_out->chan_size  = rx[5];
	if (fc_out->has_db && rx_n >= 12U) {
		fc_out->db_addr          = ((uint64_t)rx[7]  << 32) | (uint64_t)rx[6];
		fc_out->db_set_mask      = ((uint64_t)rx[9]  << 32) | (uint64_t)rx[8];
		fc_out->db_preserve_mask = ((uint64_t)rx[11] << 32) | (uint64_t)rx[10];
	}
	fc_out->valid = (fc_out->chan_addr != 0ULL && fc_out->chan_size >= 4U) ? 1U : 0U;
	return fc_out->valid ? 0 : -4;
}

int
wuji_scmi_probe_perf(const struct wuji_scmi_transport *tr,
                     uint32_t *proto_ver_out,
                     uint32_t *num_domains_out,
                     struct wuji_scmi_domain domains[WUJI_SCMI_MAX_DOMAINS],
                     int32_t *last_scmi_status_out)
{
	if (!tr || !tr->xfer || !domains) return -1;
	if (proto_ver_out) *proto_ver_out = 0U;
	if (num_domains_out) *num_domains_out = 0U;
	if (last_scmi_status_out) *last_scmi_status_out = 0;

	uint32_t rx[26];
	uint32_t rx_n = 0U;

	/* 1. PERF_PROTOCOL_VERSION (0x00) */
	uint32_t hdr = wuji_scmi_make_header(WUJI_SCMI_MSG_VERSION, WUJI_SCMI_PROTO_PERF, 1U);
	if (tr->xfer(tr->ctx, hdr, NULL, 0U, rx, 26U, &rx_n) != 0 || rx_n < 2U) return -10;
	if (last_scmi_status_out) *last_scmi_status_out = (int32_t)rx[0];
	if ((int32_t)rx[0] != 0) return -11;
	uint32_t pver = rx[1];
	if (proto_ver_out) *proto_ver_out = pver;
	bool is_v4 = (pver >= 0x00040000U);

	/* 2. PERF_PROTOCOL_ATTRIBUTES (0x01) */
	hdr = wuji_scmi_make_header(WUJI_SCMI_MSG_PROTO_ATTRS, WUJI_SCMI_PROTO_PERF, 2U);
	if (tr->xfer(tr->ctx, hdr, NULL, 0U, rx, 26U, &rx_n) != 0 || rx_n < 2U) return -12;
	if (last_scmi_status_out) *last_scmi_status_out = (int32_t)rx[0];
	if ((int32_t)rx[0] != 0) return -13;
	uint32_t ndom = rx[1] & 0xFFFFU;
	if (ndom == 0U) return -14;
	if (ndom > WUJI_SCMI_MAX_DOMAINS) ndom = WUJI_SCMI_MAX_DOMAINS;

	for (uint32_t d = 0U; d < ndom; d++) {
		struct wuji_scmi_domain *dom = &domains[d];
		for (size_t z = 0; z < sizeof(*dom); z++) ((uint8_t *)dom)[z] = 0U;
		dom->domain_id = d;

		/* 3. PERF_DOMAIN_ATTRIBUTES (0x03) */
		uint32_t tx1[1] = { d };
		hdr = wuji_scmi_make_header(WUJI_SCMI_MSG_DOMAIN_ATTRS, WUJI_SCMI_PROTO_PERF, (uint16_t)(10U + d));
		if (tr->xfer(tr->ctx, hdr, tx1, 1U, rx, 26U, &rx_n) != 0 || rx_n < 5U) return -20;
		if (last_scmi_status_out) *last_scmi_status_out = (int32_t)rx[0];
		if ((int32_t)rx[0] != 0) return -21;
		dom->domain_attrs       = rx[1];
		dom->rate_limit_us      = rx[2] & 0xFFFFFU;
		dom->level_indexing     = is_v4 ? ((rx[1] >> 25) & 1U) : 0U;
		dom->sustained_freq_khz = rx[3];
		dom->sustained_perf     = rx[4];
		if (rx_n >= 9U) {
			for (uint32_t w = 0U; w < 4U; w++) {
				uint32_t v = rx[5U + w];
				dom->name[w * 4U + 0U] = (char)(v & 0xFFU);
				dom->name[w * 4U + 1U] = (char)((v >> 8) & 0xFFU);
				dom->name[w * 4U + 2U] = (char)((v >> 16) & 0xFFU);
				dom->name[w * 4U + 3U] = (char)((v >> 24) & 0xFFU);
			}
			dom->name[15] = '\0';
		}

		/* 4. PERF_DESCRIBE_LEVELS (0x04): paginate until remaining == 0 */
		uint32_t level_idx = 0U;
		bool complete = false;
		for (uint32_t iter = 0U; iter < 64U && dom->opp_count < WUJI_SCMI_MAX_OPPS; iter++) {
			uint32_t tx2[2] = { d, level_idx };
			hdr = wuji_scmi_make_header(WUJI_SCMI_MSG_DESCRIBE_LEVELS, WUJI_SCMI_PROTO_PERF, (uint16_t)(30U + d * 16U + iter));
			if (tr->xfer(tr->ctx, hdr, tx2, 2U, rx, 26U, &rx_n) != 0 || rx_n < 2U) break;
			if (last_scmi_status_out) *last_scmi_status_out = (int32_t)rx[0];
			if ((int32_t)rx[0] != 0) break;
			uint32_t ret_cnt = rx[1] & 0xFFFFU;
			uint32_t rem_cnt = (rx[1] >> 16) & 0xFFFFU;
			if (ret_cnt == 0U) break;
			uint32_t avail_words = (rx_n > 2U) ? (rx_n - 2U) : 0U;
			uint32_t stride = is_v4 ? 5U : 3U;
			if (ret_cnt > avail_words / stride || ret_cnt > WUJI_SCMI_MAX_OPPS - dom->opp_count) break;
			for (uint32_t k = 0U; k < ret_cnt && dom->opp_count < WUJI_SCMI_MAX_OPPS; k++) {
				if (2U + k * stride + stride > rx_n) break;
				uint32_t perf_val = rx[2U + k * stride + 0U];
				uint32_t set_arg  = perf_val;
				uint32_t mhz      = wuji_scmi_perf_to_mhz(dom, perf_val);
				uint32_t l_idx    = level_idx + k;
				if (stride == 5U) {
					uint32_t ind_f = rx[2U + k * stride + 3U];
					l_idx          = rx[2U + k * stride + 4U];
					if (ind_f > 0U) mhz = indicative_to_mhz(ind_f);
					if (dom->level_indexing) set_arg = l_idx;
				}
				if (dom->opp_count > 0U && dom->opp_perf[dom->opp_count - 1U] == set_arg &&
				    dom->opp_mhz[dom->opp_count - 1U] == mhz) continue;
				dom->raw_perf[dom->opp_count]   = perf_val;
				dom->indicative[dom->opp_count] = (stride == 5U) ? rx[2U + k * stride + 3U] : 0U;
				dom->opp_perf[dom->opp_count]   = set_arg;
				dom->opp_lidx[dom->opp_count]   = l_idx;
				dom->opp_mhz[dom->opp_count]    = mhz;
				dom->opp_count++;
			}
			level_idx += ret_cnt;
			if (rem_cnt == 0U) { complete = true; break; }
		}
		if (!complete || dom->opp_count == 0U) return -22;

		/* Ensure OPPs are sorted ascending by MHz (or perf_level if MHz equal) */
		for (uint32_t a = 0U; a < dom->opp_count; a++) {
			for (uint32_t b = a + 1U; b < dom->opp_count; b++) {
				if (dom->opp_mhz[b] < dom->opp_mhz[a] ||
				    (dom->opp_mhz[b] == dom->opp_mhz[a] && dom->opp_perf[b] < dom->opp_perf[a])) {
					uint32_t tp = dom->opp_perf[a]; dom->opp_perf[a] = dom->opp_perf[b]; dom->opp_perf[b] = tp;
					uint32_t tl = dom->opp_lidx[a]; dom->opp_lidx[a] = dom->opp_lidx[b]; dom->opp_lidx[b] = tl;
					uint32_t tm = dom->opp_mhz[a];  dom->opp_mhz[a]  = dom->opp_mhz[b];  dom->opp_mhz[b]  = tm;
					uint32_t trp = dom->raw_perf[a]; dom->raw_perf[a] = dom->raw_perf[b]; dom->raw_perf[b] = trp;
					uint32_t ti = dom->indicative[a]; dom->indicative[a] = dom->indicative[b]; dom->indicative[b] = ti;
				}
			}
		}

		/* 5. PERF_LEVEL_GET (0x08): capture current UEFI boot frequency */
		uint32_t cur_p = 0U;
		if (wuji_scmi_perf_get(tr, d, &cur_p, last_scmi_status_out) == 0) {
			dom->cur_perf = cur_p;
			dom->hw_get_raw = cur_p;
			if (dom->opp_count > 0U) {
				dom->cur_idx = find_nearest_opp_idx(dom, cur_p);
				dom->cur_mhz = dom->opp_mhz[dom->cur_idx];
			} else {
				dom->cur_mhz = wuji_scmi_perf_to_mhz(dom, cur_p);
				dom->cur_idx = 0U;
			}
			dom->boot_mhz = dom->cur_mhz;
			dom->target_idx = dom->cur_idx;
		}

		/* 6. PERF_LIMITS_GET (0x06): inspect boot min/max clamp (non-fatal if unsupported) */
		int32_t opt_st = 0;
		dom->set = dom->after = (struct wuji_limits){
			INT32_MIN, 1, INT32_MIN, 0U, 0U
		};
		dom->level_rc = 1;
		dom->level_st = INT32_MIN;
		if (!wuji_limits_capture(tr, d, 0, 0U, 0U, &dom->before)) {
			dom->lim_init_max = dom->lim_max = dom->before.max;
			dom->lim_init_min = dom->lim_min = dom->before.min;
		}

		/* 7. PERF_DESCRIBE_FASTCHANNEL (0x0B): mandatory on SM8850 PDP (ClockDxe.efi 0x4c88, 0x50a0) */
		(void)wuji_scmi_perf_describe_fc(tr, d, WUJI_SCMI_MSG_LEVEL_SET, &dom->fc_set, &opt_st);
		(void)wuji_scmi_perf_describe_fc(tr, d, WUJI_SCMI_MSG_LEVEL_GET, &dom->fc_get, &opt_st);
	}

	if (num_domains_out) *num_domains_out = ndom;
	return 0;
}

int32_t
wuji_tsens_decode_status(uint32_t raw_reg)
{
	if (raw_reg == UINT32_MAX || (raw_reg & WUJI_TSENS_VALID_BIT) == 0U) {
		return WUJI_TSENS_INVALID_DC;
	}
	/* 12-bit signed two's-complement temperature in decidegrees C (0.1 C). */
	return (int32_t)((raw_reg & 0xFFFU) << 20) >> 20;
}

/* A missing hotspot can look like an abrupt cooldown. Require one more
 * observation of the replacement before relaxing a limit. A persistent
 * single-channel loss must not pin us to an old reading. No reading at
 * all, on the other hand, supplies no evidence of cooling. */
uint32_t
wuji_cpufreq_tsens_flags(struct wuji_cpufreq_gov *g, uint32_t valid_mask, uint32_t hottest_bit)
{
	if (!(hottest_bit & valid_mask)) return WUJI_THERM_HOLD_COOL;
	const bool missing = g->hotspot_bit && !(g->hotspot_bit & valid_mask);
	g->hotspot_bit = hottest_bit;
	return missing ? WUJI_THERM_HOLD_COOL : 0U;
}

uint32_t
wuji_cpufreq_tsens_flags_dom(struct wuji_cpufreq_gov *g, uint32_t domain,
                             uint32_t valid_mask, uint32_t hottest_bit)
{
	if (!g || domain >= WUJI_SCMI_MAX_DOMAINS) return WUJI_THERM_HOLD_COOL;
	if (!(hottest_bit & valid_mask)) return WUJI_THERM_HOLD_COOL;
	const bool missing = g->dom_hotspot_bit[domain] && !(g->dom_hotspot_bit[domain] & valid_mask);
	g->dom_hotspot_bit[domain] = hottest_bit;
	return missing ? WUJI_THERM_HOLD_COOL : 0U;
}

void
wuji_cpufreq_compute_per_cpu_busy(uint64_t dt_ticks,
                                  const uint64_t cur_idle[WUJI_CPUFREQ_NUM_CPUS],
                                  uint64_t prev_idle[WUJI_CPUFREQ_NUM_CPUS],
                                  uint16_t cpu_busy_pm_out[WUJI_CPUFREQ_NUM_CPUS],
                                  uint16_t cluster_busy_pm_out[WUJI_SCMI_MAX_DOMAINS])
{
	if (!cur_idle || !prev_idle) return;
	if (cluster_busy_pm_out) {
		for (uint32_t d = 0U; d < WUJI_SCMI_MAX_DOMAINS; d++) {
			cluster_busy_pm_out[d] = 0U;
		}
	}
	if (cpu_busy_pm_out) {
		for (uint32_t c = 0U; c < WUJI_CPUFREQ_NUM_CPUS; c++) {
			cpu_busy_pm_out[c] = 0U;
		}
	}
	for (uint32_t c = 0U; c < WUJI_CPUFREQ_NUM_CPUS; c++) {
		uint64_t idle = cur_idle[c];
		uint64_t prev = prev_idle[c];
		prev_idle[c] = idle;
		if (dt_ticks == 0ULL) continue;
		/* Offline or not-yet-started CPU returns 0 idle ticks continuously; do not treat as 100% busy. */
		if (idle == 0ULL && prev == 0ULL) continue;
		if (idle < prev) continue;
		uint64_t di = idle - prev;
		uint32_t busy = 0U;
		if (di < dt_ticks) {
			uint64_t active = dt_ticks - di;
			busy = (uint32_t)((active * 1000ULL) / dt_ticks);
			if (busy > 1000U) busy = 1000U;
		}
		if (cpu_busy_pm_out) {
			cpu_busy_pm_out[c] = (uint16_t)busy;
		}
		if (cluster_busy_pm_out) {
			uint32_t dom = (c < WUJI_CPUFREQ_DOM0_CPUS) ? 0U : 1U;
			if (busy > (uint32_t)cluster_busy_pm_out[dom]) {
				cluster_busy_pm_out[dom] = (uint16_t)busy;
			}
		}
	}
}

void
wuji_cpufreq_compute_cluster_busy(uint64_t dt_ticks,
                                  const uint64_t cur_idle[WUJI_CPUFREQ_NUM_CPUS],
                                  uint64_t prev_idle[WUJI_CPUFREQ_NUM_CPUS],
                                  uint16_t busy_pm_out[WUJI_SCMI_MAX_DOMAINS])
{
	wuji_cpufreq_compute_per_cpu_busy(dt_ticks, cur_idle, prev_idle, NULL, busy_pm_out);
}

void
wuji_cpufreq_gov_init(struct wuji_cpufreq_gov *g, uint32_t mode,
                      const struct wuji_scmi_domain domains[WUJI_SCMI_MAX_DOMAINS],
                      uint32_t num_domains)
{
	if (!g) return;
	for (size_t z = 0; z < sizeof(*g); z++) ((uint8_t *)g)[z] = 0U;
	g->mode = mode;
	g->tier1_c = WUJI_THERM_TIER1_ENTER_DC / 10;
	g->batt_small_cap_pct = WUJI_BATT_SMALL_CAP_DEFAULT_PCT;
	g->eff_power_mode = WUJI_SCHED_PROFILE_AC;
	for (uint32_t d = 0U; d < WUJI_SCMI_MAX_DOMAINS; d++) {
		g->dom_temp_dc[d] = WUJI_TSENS_INVALID_DC;
	}
	if (num_domains > WUJI_SCMI_MAX_DOMAINS) num_domains = WUJI_SCMI_MAX_DOMAINS;
	for (uint32_t d = 0U; d < num_domains; d++) {
		uint32_t cnt = domains[d].opp_count;
		g->max_idx[d] = (cnt > 0U) ? (cnt - 1U) : 0U;
		/* fix26: Screen-ON idle floor lowered to OPP 0 (~400-600 MHz) for skin-comfort thermals and battery. */
		g->min_idx[d] = 0U;
		g->cur_idx[d] = domains[d].cur_idx;
		if (g->cur_idx[d] > g->max_idx[d]) g->cur_idx[d] = g->max_idx[d];
	}
}

static uint32_t
find_opp_for_mhz(const struct wuji_scmi_domain *d, uint32_t flr, uint32_t top, uint64_t target_mhz)
{
	if (!d || d->opp_count == 0U) return flr;
	if (top >= d->opp_count) top = d->opp_count - 1U;
	if (flr > top) flr = top;
	for (uint32_t i = flr; i <= top; i++) {
		if ((uint64_t)d->opp_mhz[i] >= target_mhz) {
			return i;
		}
	}
	return top;
}

/* A single idle update can leave two submits in the 250 ms rate window.
 * Keep an independent rolling 40 ms test so that an animation starting
 * later can qualify on its own first four submits. Use the preceding
 * sample as the lower bound, including when one poll sees an entire batch. */
static uint32_t
cold_submit_rate(struct wuji_cpufreq_gov *g, uint64_t now_ms, uint32_t submits, bool cold)
{
	const uint64_t prev = g->gpu_sample_ms;
	g->gpu_sample_ms = now_ms;
	if (!cold || !prev || now_ms < prev) {
		for (unsigned i = 0; i < 4U; ++i) g->gpu_recent_ms[i] = 0;
		return 0;
	}
	const uint32_t posted = submits - g->last_gpu_hint;
	if (!posted) return 0;
	/* Fence numbers wrap naturally. Index by the low two bits so that
	 * submits itself points to the oldest of four, even across wrap. */
	for (uint32_t i = 0; i < posted && i < 4U; ++i)
		g->gpu_recent_ms[(submits - 1U - i) & 3U] = prev;
	const uint64_t oldest = g->gpu_recent_ms[submits & 3U];
	if (!oldest || now_ms <= oldest || now_ms - oldest > 40ULL) return 0;
	return (uint32_t)(4000ULL / (now_ms - oldest));
}

void
wuji_cpufreq_gov_step_ex(struct wuji_cpufreq_gov *g,
                         const struct wuji_scmi_domain domains[WUJI_SCMI_MAX_DOMAINS],
                         uint32_t num_domains,
                         uint64_t now_ms,
                         uint32_t touch_events,
                         uint32_t gpu_submits,
                         int32_t cpu_temp_dc,
                         uint32_t thermal_flags,
                         const uint16_t *cluster_busy_pm,
                         uint32_t desired_idx_out[WUJI_SCMI_MAX_DOMAINS])
{
	if (!g || !domains || !desired_idx_out) return;
	if (num_domains > WUJI_SCMI_MAX_DOMAINS) num_domains = WUJI_SCMI_MAX_DOMAINS;

	const bool screen_off = (thermal_flags & WUJI_THERM_SCREEN_OFF) != 0U;
	const uint32_t mode = __atomic_load_n(&g->mode, __ATOMIC_ACQUIRE);
	const bool adaptive = mode == 3U && !g->legacy_boost;
	const bool on_battery = (thermal_flags & WUJI_THERM_ON_BATTERY) != 0U;
	const bool low_power  = (thermal_flags & WUJI_THERM_LOW_POWER) != 0U;
	const bool legacy_prof = (thermal_flags & WUJI_THERM_PROFILE_LEGACY) != 0U;
	g->eff_power_mode = legacy_prof ? WUJI_SCHED_PROFILE_LEGACY
	    : (on_battery ? WUJI_SCHED_PROFILE_BATTERY : WUJI_SCHED_PROFILE_AC);
	const bool gpu_was_active = g->gpu_hold_until_ms && now_ms <= g->gpu_hold_until_ms;
	bool touch_start = false;

	if (touch_events != g->last_touch_ev) {
		g->last_touch_ev = touch_events;
		if (!screen_off) {
			/* The touch driver repeats kicks every 50 ms during a drag. */
			touch_start = !g->last_touch_ms || now_ms - g->last_touch_ms >= 160ULL;
			g->last_touch_ms = now_ms;
			g->touch_hold_until_ms = now_ms + 400ULL;
			g->boost_count++;
		}
	}

	/* Preserve the eight-submit and sustained 24/s paths in every mode. */
	const bool cold = adaptive && !screen_off && !gpu_was_active;
	const uint32_t burst_rate = cold_submit_rate(g, now_ms, gpu_submits, cold);
	if (g->gpu_win_start_ms == 0ULL || now_ms < g->gpu_win_start_ms) {
		g->gpu_win_start_ms      = now_ms;
		g->gpu_win_start_submits = gpu_submits;
		g->last_gpu_hint         = gpu_submits;
	} else {
		uint32_t delta = gpu_submits - g->gpu_win_start_submits;
		uint64_t dt    = now_ms - g->gpu_win_start_ms;
		g->last_gpu_hint = gpu_submits;
		if (cold && delta == 0U) {
			g->gpu_win_start_ms = now_ms;
			g->gpu_rate_hz = 0U;
		} else if (delta >= 8U || burst_rate) {
			uint64_t rate = (dt > 0ULL) ? ((uint64_t)delta * 1000ULL) / dt : ((uint64_t)delta * 4U);
			if (rate < burst_rate) rate = burst_rate;
			g->gpu_rate_hz = (rate > 10000ULL) ? 10000U : (uint32_t)rate;
			if (!screen_off) {
				g->gpu_hold_until_ms = now_ms + 250ULL;
			}
			g->gpu_win_start_ms      = now_ms;
			g->gpu_win_start_submits = gpu_submits;
		} else if (dt >= 250ULL) {
			uint64_t rate = ((uint64_t)delta * 1000ULL) / dt;
			g->gpu_rate_hz = (uint32_t)rate;
			if (rate >= 24ULL && !screen_off) {
				g->gpu_hold_until_ms = now_ms + 250ULL;
			}
			g->gpu_win_start_ms      = now_ms;
			g->gpu_win_start_submits = gpu_submits;
		}
	}

	/* The hottest CPU sensor drives all tiers (dynamic 55..120 C, strictly <125 C critical). */
	int32_t trips[3];
	wuji_therm_compute_trips(g->tier1_c, trips);
	const int32_t tier1_enter_dc = trips[0];
	const int32_t tier1_clear_dc = trips[0] - WUJI_THERM_HYST_DC;
	const int32_t tier2_enter_dc = trips[1];
	const int32_t tier2_clear_dc = trips[1] - WUJI_THERM_HYST_DC;
	const int32_t tier3_enter_dc = trips[2];
	const int32_t tier3_clear_dc = trips[2] - WUJI_THERM_HYST_DC;
	const bool flag_emerg = (thermal_flags & WUJI_THERM_EMERGENCY) != 0U;
	const bool flag_lim   = (thermal_flags & WUJI_THERM_LIMITED) != 0U;
	uint8_t tier = (g->therm_tier > 3U) ? 3U : g->therm_tier;

	/* Escalate immediately when entering a hotter tier or thermal flag is asserted. */
	if (flag_emerg || cpu_temp_dc >= tier3_enter_dc) {
		tier = 3U;
	} else if (cpu_temp_dc >= tier2_enter_dc) {
		if (tier < 2U) tier = 2U;
	} else if (flag_lim || cpu_temp_dc >= tier1_enter_dc) {
		if (tier < 1U) tier = 1U;
	}

	/* Always accept heating and emergency hints. Only a trustworthy
	 * cooling observation may relax a limit, including a multi-tier drop. */
	const uint8_t hot_tier = tier;
	const bool measured = cpu_temp_dc != WUJI_TSENS_INVALID_DC;
	if (tier == 3U && !flag_emerg && cpu_temp_dc <= tier3_clear_dc) {
		tier = 2U;
	}
	if (tier == 2U && cpu_temp_dc <= tier2_clear_dc) {
		tier = 1U;
	}
	if (tier == 1U && !flag_lim && cpu_temp_dc <= tier1_clear_dc) {
		tier = 0U;
	}
	g->held_cooling = tier < hot_tier && (!measured || (thermal_flags & WUJI_THERM_HOLD_COOL));
	if (g->held_cooling) tier = hot_tier;
	g->therm_tier = tier;

	if (screen_off) {
		g->disp_hold_until_ms = 0ULL;
		g->ext_hold_until_ms = 0ULL;
		g->batt_unlock_until_ms = 0ULL;
		g->batt_small_unlocked = 0U;
	} else {
		if ((thermal_flags & WUJI_THERM_DISP_ACTIVE) != 0U) {
			g->disp_hold_until_ms = now_ms + 200ULL;
		}
		if ((thermal_flags & WUJI_THERM_EXT_ACTIVE) != 0U) {
			g->ext_hold_until_ms = now_ms + 200ULL;
		}
	}

	const bool per_cluster_t1 = (g->joint_policy & WUJI_CPU_JOINT_PER_CLUSTER_T1) != 0U;
	const bool disp_policy = (g->joint_policy & WUJI_CPU_JOINT_DISP_BOOST) != 0U;
	for (uint32_t d = 0U; d < num_domains; d++) {
		if (!per_cluster_t1 || tier >= 2U || flag_emerg || flag_lim || !measured) {
			/* Global Tier 2/3, EMERGENCY, LIMITED, and unmeasured are hard walls. */
			g->dom_tier[d] = tier;
			continue;
		}
		uint8_t dtier = g->dom_tier[d] > 1U ? 1U : g->dom_tier[d];
		const int32_t self_dc = g->dom_temp_dc[d];
		if (self_dc == WUJI_TSENS_INVALID_DC) {
			dtier = tier;
		} else {
			int32_t eff_dc = self_dc;
			bool sib_drives = false;
			if (num_domains > 1U) {
				const int32_t sib_dc = g->dom_temp_dc[1U - d];
				if (sib_dc != WUJI_TSENS_INVALID_DC && sib_dc - 60 > eff_dc) {
					eff_dc = sib_dc - 60;
					sib_drives = true;
				}
			}
			if (eff_dc >= tier1_enter_dc) {
				dtier = 1U;
			} else if (dtier == 1U && eff_dc <= tier1_clear_dc &&
			           !g->dom_hold_cool[d] && !(sib_drives && g->held_cooling)) {
				dtier = 0U;
			}
		}
		g->dom_tier[d] = dtier;
	}

	bool touch_active = !screen_off && (now_ms <= g->touch_hold_until_ms && g->touch_hold_until_ms != 0ULL);
	bool gpu_active   = !screen_off && (now_ms <= g->gpu_hold_until_ms && g->gpu_hold_until_ms != 0ULL);
	bool gpu_heavy    = measured && gpu_active && (g->gpu_rate_hz >= 85U) && (cpu_temp_dc < tier1_enter_dc) && (tier == 0U);
	bool disp_active  = disp_policy && !screen_off && g->disp_hold_until_ms != 0ULL && now_ms <= g->disp_hold_until_ms;
	bool ext_active   = disp_policy && !screen_off && g->ext_hold_until_ms != 0ULL && now_ms <= g->ext_hold_until_ms;

	/* R161 battery frame-rate-first escape hatch: keep small cluster capped to save
	 * power while Prime handles UI, but immediately unlock small cluster to 100% whenever
	 * frame delivery / Prime saturation needs it. Never sacrifice frame rate for power. */
	const uint32_t prime_busy_in = (num_domains > 1U && cluster_busy_pm != NULL)
	    ? ((cluster_busy_pm[1] > 1000U) ? 1000U : (uint32_t)cluster_busy_pm[1]) : 0U;
	if (!on_battery || legacy_prof || screen_off || tier != 0U ||
	    !measured || cpu_temp_dc >= tier1_clear_dc) {
		g->batt_unlock_until_ms = 0ULL;
	} else if (low_power) {
		/* Low Power Mode: only raise small cluster cap (to 75%) when Prime is truly saturated. */
		if (prime_busy_in >= 900U && (disp_active || touch_active)) {
			g->batt_unlock_until_ms = now_ms + 150ULL;
		}
	} else if (gpu_heavy ||
	           (prime_busy_in >= 650U && (disp_active || ext_active || touch_active || gpu_active)) ||
	           prime_busy_in >= 850U) {
		g->batt_unlock_until_ms = now_ms + 200ULL;
	} else if (adaptive && measured && disp_active &&
	           num_domains > 0U && cluster_busy_pm != NULL &&
	           g->disp_hold_until_ms > g->batt_unlock_until_ms &&
	           (cluster_busy_pm[0] >= WUJI_CPUFREQ_BUSY_HISPEED_PM ||
	            (g->batt_unlock_until_ms != 0ULL && now_ms <= g->batt_unlock_until_ms &&
	             cluster_busy_pm[0] >= 550U))) {
		/* Share the last swap/latch deadline so video soft-decode on E-cores unlocks smoothly. */
		g->batt_unlock_until_ms = g->disp_hold_until_ms;
	}
	const bool batt_small_unlocked = !screen_off && on_battery && !legacy_prof && tier == 0U &&
	    g->batt_unlock_until_ms != 0ULL && now_ms <= g->batt_unlock_until_ms;
	g->batt_small_unlocked = batt_small_unlocked ? 1U : 0U;
	uint32_t batt_cap_pct = g->batt_small_cap_pct;
	if (batt_cap_pct == 0U) batt_cap_pct = WUJI_BATT_SMALL_CAP_DEFAULT_PCT;
	if (batt_cap_pct < WUJI_BATT_SMALL_CAP_MIN_PCT) batt_cap_pct = WUJI_BATT_SMALL_CAP_MIN_PCT;
	if (batt_cap_pct > WUJI_BATT_SMALL_CAP_MAX_PCT) batt_cap_pct = WUJI_BATT_SMALL_CAP_MAX_PCT;

	const uint64_t step_down_ms = (low_power && !legacy_prof) ? 50ULL
	    : ((adaptive && (touch_active || disp_active || ext_active)) ? 100ULL : 60ULL);
	const bool can_step_down = (now_ms >= g->last_step_down_ms + step_down_ms);
	bool any_step_down = false;

	for (uint32_t d = 0U; d < num_domains; d++) {
		uint32_t top = g->max_idx[d];
		uint32_t flr = screen_off ? 0U : g->min_idx[d];
		uint32_t cur = g->cur_idx[d];
		if (cur > top) cur = top;
		uint32_t want = cur;
		const uint8_t dtier = per_cluster_t1 ? ((tier >= 2U) ? tier : g->dom_tier[d]) : tier;

		uint32_t busy = (cluster_busy_pm != NULL) ? (uint32_t)cluster_busy_pm[d] : 0U;
		if (busy > 1000U) busy = 1000U;
		g->last_busy_pm[d] = (uint16_t)busy;

		if (mode == 0U) {
			want = cur;
		} else if (mode == 1U) {
			want = top;
		} else if (screen_off) {
			/* Standby: keep flr=0 and ignore CPU busy_pm boost for minimal idle power. */
			if (can_step_down && cur > 0U) {
				uint32_t step = (busy < 250U) ? 3U : 2U;
				want = (cur > step) ? (cur - step) : 0U;
				any_step_down = true;
			} else {
				want = cur;
			}
		} else {
			/* R161 dual-profile DVFS:
			 * - AC / Bypass (!on_battery && !legacy): aggressive 2 Prime + 6 Small release (<95 C).
			 * - Battery (on_battery && !legacy): Prime stays frame-rate-first, Small capped
			 *   (default 65%) with automatic 100% FPS-first unlock under Prime/frame pressure.
			 * - Legacy (legacy_prof): exact R160 floors/thresholds for A/B rollback. */
			const bool lpm = low_power && !legacy_prof;
			const bool ac_aggr = !legacy_prof && !on_battery && !lpm;
			const bool batt_small = !legacy_prof && on_battery && d == 0U && !batt_small_unlocked;
			const bool batt_prime = !legacy_prof && on_battery && d == 1U;
			uint32_t inter_floor = 0U;
			if (gpu_heavy) {
				const uint32_t p = lpm ? (d == 0U ? 42U : 55U)
				    : (ac_aggr ? (d == 0U ? 85U : 90U)
				       : (batt_small ? 70U : (batt_prime ? 88U : (d == 0U ? 80U : 85U))));
				inter_floor = adaptive ? ((top * p) / 100U)
				    : ((d == 0U) ? ((top * 75U) / 100U) : ((top * 80U) / 100U));
			} else if (touch_active) {
				const uint32_t p = lpm ? (d == 0U ? 38U : 50U)
				    : (ac_aggr ? (d == 0U ? 70U : 80U)
				       : (batt_small ? 50U : (batt_prime ? 78U : (d == 0U ? 65U : 75U))));
				inter_floor = adaptive ? ((top * p) / 100U)
				    : ((d == 0U) ? ((top * 55U) / 100U) : ((top * 65U) / 100U));
			} else if (gpu_active) {
				const uint32_t p = lpm ? (d == 0U ? 30U : 40U)
				    : (ac_aggr ? (d == 0U ? 55U : 65U)
				       : (batt_small ? 40U : (batt_prime ? 62U : (d == 0U ? 50U : 60U))));
				inter_floor = adaptive ? ((top * p) / 100U)
				    : ((d == 0U) ? ((top * 40U) / 100U) : ((top * 48U) / 100U));
			}
			if ((disp_active || ext_active) && dtier <= 1U &&
			    (busy >= WUJI_CPUFREQ_BUSY_MIN_PM || touch_active)) {
				const uint32_t ep = lpm ? (d == 0U ? 45U : 55U)
				    : (ac_aggr ? (d == 0U ? 75U : 78U)
				       : (batt_small ? 58U : (batt_prime ? 75U : (d == 0U ? 72U : 70U))));
				const uint32_t dp = lpm ? (d == 0U ? 40U : 48U)
				    : (ac_aggr ? (d == 0U ? 65U : 68U)
				       : (batt_small ? 50U : (batt_prime ? 65U : (d == 0U ? 62U : 60U))));
				const uint32_t disp_floor = ext_active
				    ? (adaptive ? ((top * ep) / 100U)
				                : ((d == 0U) ? ((top * 65U) / 100U) : ((top * 60U) / 100U)))
				    : (adaptive ? ((top * dp) / 100U)
				                : ((d == 0U) ? ((top * 55U) / 100U) : ((top * 50U) / 100U)));
				if (disp_floor > inter_floor) inter_floor = disp_floor;
			}

			/* schedutil-style CPU utilization demand scaling with 1.25x headroom & instant 85%+ hispeed. */
			uint32_t demand = 0U;
			if (busy >= WUJI_CPUFREQ_BUSY_HISPEED_PM) {
				demand = top;
			} else if (busy >= WUJI_CPUFREQ_BUSY_MIN_PM) {
				uint32_t headroom = (busy * 125U) / 100U;
				if (headroom > 1000U) headroom = 1000U;
				uint32_t lin_demand = flr + ((top > flr) ? (((top - flr) * headroom) / 1000U) : 0U);
				uint32_t cur_scaled = 0U;
				if (domains[d].opp_count > 0U && cur < domains[d].opp_count && domains[d].opp_mhz[cur] > 0U) {
					uint64_t target_mhz = ((uint64_t)domains[d].opp_mhz[cur] * (uint64_t)busy * 125ULL) / 100000ULL;
					cur_scaled = find_opp_for_mhz(&domains[d], flr, top, target_mhz);
				} else {
					cur_scaled = (cur * headroom) / 1000U;
					if (cur_scaled > top) cur_scaled = top;
				}
				demand = (lin_demand > cur_scaled) ? lin_demand : cur_scaled;
			}

			if (adaptive) {
				if (lpm) {
					g->peak_until_ms[d] = 0ULL;
				} else {
					const uint64_t launch_ms = ac_aggr ? 160ULL : (batt_prime ? 140ULL : 120ULL);
					const uint64_t bridge_ms = ac_aggr ? 80ULL : 64ULL;
					if (touch_start || (gpu_heavy && !gpu_was_active && !touch_active)) {
						g->peak_until_ms[d] = now_ms + launch_ms;
					} else if ((touch_active || gpu_heavy || disp_active || ext_active) &&
					           busy >= 450U && g->peak_until_ms[d] < now_ms + bridge_ms) {
						g->peak_until_ms[d] = now_ms + bridge_ms;
					}
				}
				const uint32_t hi_busy = lpm ? 850U
				    : ((dtier == 0U)
				        ? (ac_aggr ? (d == 0U ? 550U : 500U)
				           : (batt_small ? 700U : (batt_prime ? 550U : 600U)))
				        : 700U);
				if (busy >= hi_busy || now_ms < g->peak_until_ms[d]) {
					demand = top;
				} else if (busy < 500U && inter_floor) {
					/* Ramp the interactive floor between 15% and 50% busy. */
					uint32_t low = top * (lpm ? (d == 0U ? 20U : 28U)
					    : (d == 0U ? (batt_small ? 32U : 45U) : (ac_aggr ? 45U : 38U))) / 100U;
					if ((disp_active || ext_active) && dtier <= 1U && busy >= WUJI_CPUFREQ_BUSY_MIN_PM) {
						low = ext_active
						    ? (top * (lpm ? (d == 0U ? 30U : 38U)
						        : (d == 0U ? (batt_small ? 48U : 65U) : (ac_aggr ? 65U : 58U))) / 100U)
						    : (top * (lpm ? (d == 0U ? 26U : 34U)
						        : (d == 0U ? (batt_small ? 40U : 58U) : (ac_aggr ? 58U : 52U))) / 100U);
					}
					const uint32_t load = busy > WUJI_CPUFREQ_BUSY_MIN_PM ? busy - WUJI_CPUFREQ_BUSY_MIN_PM : 0U;
					if (inter_floor > low)
						inter_floor = low + (inter_floor - low) * load / (500U - WUJI_CPUFREQ_BUSY_MIN_PM);
				}
			} else if (mode == 3U) {
				if (touch_active || gpu_heavy || busy >= 700U) demand = top;
			} else if (d == 0U && !touch_active && !gpu_active) {
				uint32_t bg_d0_cap = (top * 65U) / 100U;
				if (demand > bg_d0_cap) demand = bg_d0_cap;
			} else if (d == 1U && !touch_active && !gpu_active) {
				uint32_t bg_prime_cap = (top * 75U) / 100U;
				if (demand > bg_prime_cap) demand = bg_prime_cap;
			}

			uint32_t target_floor = flr;
			if (inter_floor > target_floor) target_floor = inter_floor;
			if (demand > target_floor) target_floor = demand;

			/* Battery small-core cap (bypassed automatically by batt_small_unlocked for FPS). */
			if (batt_small) {
				uint32_t scap = (top * batt_cap_pct) / 100U;
				if (target_floor > scap) target_floor = scap;
			}

			if (target_floor >= cur) {
				want = target_floor;
			} else if (can_step_down) {
				uint32_t step = (busy < 250U && !touch_active && !gpu_active) ? 3U : 2U;
				if (adaptive && (busy < WUJI_CPUFREQ_BUSY_MIN_PM || (lpm && busy < 350U))) step = 4U;
				want = (cur > target_floor + step) ? (cur - step) : target_floor;
				any_step_down = true;
			} else {
				want = cur;
			}
		}

		/* One 3264x2448 RAW10 slot is due back every 33 ms. At OPP0
		 * the conversion alone takes 31 ms. Allow migration across
		 * clusters, with battery and thermal limits still applied below. */
		/* A synchronous Gunyah call also needs CPU time for RM and the
		 * proxy vCPU. Decoder setup also wires a large set of pages before
		 * the first output. Both keep normal policy with the panel on. */
		if (mode >= 2U && ((thermal_flags & WUJI_CPU_CAMERA_CONVERT) ||
		    (screen_off && (thermal_flags & (WUJI_CPU_VM | WUJI_CPU_VIDEO_SETUP))))) {
			const uint32_t floor = (top + 2U) / 3U;
			if (want < floor) want = floor;
		}

		/* Hard cap on battery small cluster when not unlocked (applies even on screen-off
		 * so E-cores never linger above cap before thermal enforcement). */
		if (mode >= 2U && d == 0U && on_battery && !legacy_prof && !batt_small_unlocked) {
			uint32_t scap = (top * batt_cap_pct) / 100U;
			if (want > scap) want = scap;
		}

		/* Low Power Mode hard caps: 50% Perf (75% if Prime saturated) / 65% Prime. */
		if (mode >= 2U && !screen_off && low_power && !legacy_prof) {
			const uint32_t lpm_pct = (d == 0U) ? (batt_small_unlocked ? 75U : 50U) : 65U;
			uint32_t lpm_cap = (top * lpm_pct) / 100U;
			if (want > lpm_cap) want = lpm_cap;
		}

		/* Thermal wall strictly enforced AFTER all demand and interactive boost calculations. */
		if (dtier == 3U) {
			/* Tier 3 (>= 120 C default / <= 124 C max or EMERGENCY): Battery OPP0, AC 35% d0 / 25% d1 */
			uint32_t cap = on_battery ? 0U : ((d == 0U) ? ((top * 35U) / 100U) : ((top * 25U) / 100U));
			if (want > cap) want = cap;
		} else if (dtier == 2U) {
			/* Tier 2 (default 115 C): 55% d0 / 42% d1 */
			uint32_t cap = (d == 0U) ? ((top * 55U) / 100U) : ((top * 42U) / 100U);
			if (want > cap) want = cap;
		} else if (dtier == 1U) {
			/* Adjustable Tier 1 (55..120 C, default 110 C) or WUJI_THERM_LIMITED: 70% d0 / 55% d1 */
			uint32_t cap = (d == 0U) ? ((top * 70U) / 100U) : ((top * 55U) / 100U);
			if (want > cap) want = cap;
		}

		if (want > top) want = top;
		desired_idx_out[d] = want;
	}

	if (any_step_down) {
		g->last_step_down_ms = now_ms;
	}
}

void
wuji_cpufreq_gov_step(struct wuji_cpufreq_gov *g,
                      const struct wuji_scmi_domain domains[WUJI_SCMI_MAX_DOMAINS],
                      uint32_t num_domains,
                      uint64_t now_ms,
                      uint32_t touch_events,
                      uint32_t gpu_submits,
                      int32_t cpu_temp_dc,
                      uint32_t thermal_flags,
                      uint32_t desired_idx_out[WUJI_SCMI_MAX_DOMAINS])
{
	wuji_cpufreq_gov_step_ex(g, domains, num_domains, now_ms, touch_events,
	                         gpu_submits, cpu_temp_dc, thermal_flags, NULL, desired_idx_out);
}

#ifdef KERNEL
#include <libkern/libkern.h>
extern void baldur_cpufreq_wake_now(void);
extern void baldur_cpufreq_set_mode(uint32_t mode);
extern int  baldur_thermal_configure(uint32_t cpu_c, uint32_t gpu_c);
extern uint32_t baldur_thermal_settings(void);

static uint32_t g_baldur_cpu_joint_policy = WUJI_CPU_JOINT_MASK;

uint32_t
baldur_cpu_joint_policy_get(void)
{
	return __atomic_load_n(&g_baldur_cpu_joint_policy, __ATOMIC_ACQUIRE);
}

void
baldur_cpu_joint_policy_set(uint32_t value)
{
	__atomic_store_n(&g_baldur_cpu_joint_policy, value & WUJI_CPU_JOINT_MASK, __ATOMIC_RELEASE);
}

static int
baldur_cpu_joint_policy_ctrl SYSCTL_HANDLER_ARGS
{
	(void)oidp; (void)arg1; (void)arg2;
	int value = (int)__atomic_load_n(&g_baldur_cpu_joint_policy, __ATOMIC_ACQUIRE), changed = 0;
	if (req->newptr && req->newlen != sizeof(value)) return EINVAL;
	int err = sysctl_io_number(req, value, sizeof(value), &value, &changed);
	if (err || !changed) return err;
	if (value < 0 || (uint32_t)value > WUJI_CPU_JOINT_MASK) return EINVAL;
	__atomic_store_n(&g_baldur_cpu_joint_policy, (uint32_t)value, __ATOMIC_RELEASE);
	baldur_cpufreq_wake_now();
	return 0;
}

SYSCTL_PROC(_hw, OID_AUTO, baldur_cpu_joint_policy, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    NULL, 0, baldur_cpu_joint_policy_ctrl, "I",
    "This boot only: bit0=per-cluster tier1 (global tier2/3 wall), bit1=display-activity boost");

static int
baldur_thermal_limit_ctrl SYSCTL_HANDLER_ARGS
{
	(void)oidp; (void)arg1; (void)arg2;
	int value = (int)(baldur_thermal_settings() & 0xffU), changed = 0;
	if (req->newptr && req->newlen != sizeof(value)) return EINVAL;
	int err = sysctl_io_number(req, value, sizeof(value), &value, &changed);
	if (err || !changed) return err;
	if (value == 0) {
		baldur_thermal_configure(0U, 0U);
		return 0;
	}
	if (value < (int)WUJI_THERM_TIER1_MIN_C || value > (int)WUJI_THERM_TIER1_MAX_C) return EINVAL;
	return baldur_thermal_configure((uint32_t)value, (uint32_t)value) == 0 ? 0 : EINVAL;
}

SYSCTL_PROC(_hw, OID_AUTO, baldur_thermal_limit_c, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    NULL, 0, baldur_thermal_limit_ctrl, "I",
    "This boot only: CPU/GPU Tier-1 throttle threshold in C (55..120, 0=default 110C)");

static int
baldur_cpufreq_mode_ctrl SYSCTL_HANDLER_ARGS
{
	(void)oidp; (void)arg1; (void)arg2;
	int value = (int)baldur_cpufreq_get_mode(), changed = 0;
	if (req->newptr && req->newlen != sizeof(value)) return EINVAL;
	int err = sysctl_io_number(req, value, sizeof(value), &value, &changed);
	if (err || !changed) return err;
	if (value < 0 || value > 3) return EINVAL;
	baldur_cpufreq_set_mode((uint32_t)value);
	baldur_cpufreq_wake_now();
	return 0;
}

SYSCTL_PROC(_hw, OID_AUTO, baldur_cpufreq_mode, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    NULL, 0, baldur_cpufreq_mode_ctrl, "I",
    "This boot only: CPUFreq governor mode (0=probe, 1=max, 2=auto, 3=adaptive performance)");

static int
baldur_cpu_util_read SYSCTL_HANDLER_ARGS
{
	(void)oidp; (void)arg1; (void)arg2;
	uint64_t at = 0ULL, total_us = 0ULL;
	uint16_t busy_pm[WUJI_CPUFREQ_NUM_CPUS] = { 0 };
	uint64_t active_us[WUJI_CPUFREQ_NUM_CPUS] = { 0 };
	if (!baldur_cpu_util_snapshot(&at, &total_us, busy_pm, active_us)) {
		const char empty[] = "ready=0";
		return SYSCTL_OUT(req, empty, sizeof(empty));
	}
	char text[384];
	int n = snprintf(text, sizeof(text),
	    "stamp=%llu total_us=%llu busy_pm=%u,%u,%u,%u,%u,%u,%u,%u "
	    "active_us=%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu mode=%u joint=%u",
	    (unsigned long long)at, (unsigned long long)total_us,
	    (unsigned)busy_pm[0], (unsigned)busy_pm[1], (unsigned)busy_pm[2], (unsigned)busy_pm[3],
	    (unsigned)busy_pm[4], (unsigned)busy_pm[5], (unsigned)busy_pm[6], (unsigned)busy_pm[7],
	    (unsigned long long)active_us[0], (unsigned long long)active_us[1],
	    (unsigned long long)active_us[2], (unsigned long long)active_us[3],
	    (unsigned long long)active_us[4], (unsigned long long)active_us[5],
	    (unsigned long long)active_us[6], (unsigned long long)active_us[7],
	    (unsigned)baldur_cpufreq_get_mode(), (unsigned)baldur_cpu_joint_policy_get());
	if (n < 0 || (size_t)n >= sizeof(text)) return EOVERFLOW;
	return SYSCTL_OUT(req, text, (size_t)n + 1);
}

SYSCTL_PROC(_hw, OID_AUTO, baldur_cpu_util, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    NULL, 0, baldur_cpu_util_read, "A",
    "Baldur 8-core independent CPU utilization telemetry (per-core busy_pm and active_us)");

extern uint32_t baldur_edge_fixpri __attribute__((weak_import));

static int
baldur_edge_fixpri_ctrl SYSCTL_HANDLER_ARGS
{
	(void)oidp; (void)arg1; (void)arg2;
	if (&baldur_edge_fixpri == NULL) return ENOTSUP;
	int value = (int)__atomic_load_n(&baldur_edge_fixpri, __ATOMIC_ACQUIRE), changed = 0;
	if (req->newptr && req->newlen != sizeof(value)) return EINVAL;
	int err = sysctl_io_number(req, value, sizeof(value), &value, &changed);
	if (err || !changed) return err;
	if (value != 0 && value != 1) return EINVAL;
	__atomic_store_n(&baldur_edge_fixpri, (uint32_t)value, __ATOMIC_RELEASE);
	return 0;
}

SYSCTL_PROC(_hw, OID_AUTO, baldur_edge_fixpri, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    NULL, 0, baldur_edge_fixpri_ctrl, "I",
    "This boot only: route user-space FIXPRI threads to Prime cluster (0=E, 1=Prime)");

enum { BALDUR_PM_AUTO = 0, BALDUR_PM_LOW = 1, BALDUR_PM_HIGH = 2 };
static int g_baldur_power_mode = BALDUR_PM_AUTO;

extern volatile uint32_t baldur_screen_state __attribute__((weak_import));
extern void baldur_c4_auto_update(bool asleep, bool low_power) __attribute__((weak_import));
extern void baldur_memlat_hint(int up) __attribute__((weak_import));
extern void baldur_a840_display_power_notify(void) __attribute__((weak_import));

int
baldur_power_mode_get(void)
{
	return __atomic_load_n(&g_baldur_power_mode, __ATOMIC_ACQUIRE);
}

static int
baldur_power_mode_ctrl SYSCTL_HANDLER_ARGS
{
	(void)oidp; (void)arg1; (void)arg2;
	int v = __atomic_load_n(&g_baldur_power_mode, __ATOMIC_ACQUIRE), changed = 0;
	if (req->newptr && req->newlen != sizeof(v)) return EINVAL;
	int err = sysctl_io_number(req, v, sizeof(v), &v, &changed);
	if (err || !changed) return err;
	if (v < BALDUR_PM_AUTO || v > BALDUR_PM_HIGH) return EINVAL;
	if (__atomic_exchange_n(&g_baldur_power_mode, v, __ATOMIC_ACQ_REL) != v) {
		baldur_cpufreq_wake_now();
		const bool asleep = (&baldur_screen_state != NULL) &&
		    ((__atomic_load_n(&baldur_screen_state, __ATOMIC_ACQUIRE) & 1U) != 0U);
		if (baldur_c4_auto_update) baldur_c4_auto_update(asleep, v == BALDUR_PM_LOW);
		if (v == BALDUR_PM_LOW && baldur_memlat_hint) baldur_memlat_hint(0);
		if (baldur_a840_display_power_notify) baldur_a840_display_power_notify();
	}
	return 0;
}

SYSCTL_PROC(_kern, OID_AUTO, unixnu_power_mode, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    NULL, 0, baldur_power_mode_ctrl, "I", "macOS power mode (0=auto, 1=low, 2=high)");

uint8_t
baldur_sched_resolve(uint32_t profile, int external)
{
	if (profile != WUJI_SCHED_PROFILE_AUTO) return (uint8_t)profile;
	int pm = __atomic_load_n(&g_baldur_power_mode, __ATOMIC_ACQUIRE);
	if (pm == BALDUR_PM_LOW) return WUJI_SCHED_PROFILE_BATTERY;
	if (pm == BALDUR_PM_HIGH) return WUJI_SCHED_PROFILE_AC;
	return external == 0 ? WUJI_SCHED_PROFILE_BATTERY : WUJI_SCHED_PROFILE_AC;
}

static uint32_t g_baldur_sched_profile = WUJI_SCHED_PROFILE_AUTO;
static uint32_t g_baldur_batt_small_cap_pct = WUJI_BATT_SMALL_CAP_DEFAULT_PCT;

uint32_t
baldur_sched_profile_get(void)
{
	return __atomic_load_n(&g_baldur_sched_profile, __ATOMIC_ACQUIRE);
}

void
baldur_sched_profile_set(uint32_t value)
{
	if (value > WUJI_SCHED_PROFILE_LEGACY) value = WUJI_SCHED_PROFILE_AUTO;
	__atomic_store_n(&g_baldur_sched_profile, value, __ATOMIC_RELEASE);
}

uint32_t
baldur_batt_small_cap_pct_get(void)
{
	return __atomic_load_n(&g_baldur_batt_small_cap_pct, __ATOMIC_ACQUIRE);
}

void
baldur_batt_small_cap_pct_set(uint32_t pct)
{
	if (pct == 0U) pct = WUJI_BATT_SMALL_CAP_DEFAULT_PCT;
	if (pct < WUJI_BATT_SMALL_CAP_MIN_PCT) pct = WUJI_BATT_SMALL_CAP_MIN_PCT;
	if (pct > WUJI_BATT_SMALL_CAP_MAX_PCT) pct = WUJI_BATT_SMALL_CAP_MAX_PCT;
	__atomic_store_n(&g_baldur_batt_small_cap_pct, pct, __ATOMIC_RELEASE);
}

static int
baldur_sched_profile_ctrl SYSCTL_HANDLER_ARGS
{
	(void)oidp; (void)arg1; (void)arg2;
	int value = (int)baldur_sched_profile_get(), changed = 0;
	if (req->newptr && req->newlen != sizeof(value)) return EINVAL;
	int err = sysctl_io_number(req, value, sizeof(value), &value, &changed);
	if (err || !changed) return err;
	if (value < 0 || (uint32_t)value > WUJI_SCHED_PROFILE_LEGACY) return EINVAL;
	baldur_sched_profile_set((uint32_t)value);
	baldur_cpufreq_wake_now();
	return 0;
}

SYSCTL_PROC(_hw, OID_AUTO, baldur_sched_profile, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    NULL, 0, baldur_sched_profile_ctrl, "I",
    "This boot only: power-aware scheduling profile (0=auto, 1=AC/bypass, 2=battery, 3=legacy)");

static int
baldur_batt_small_cap_ctrl SYSCTL_HANDLER_ARGS
{
	(void)oidp; (void)arg1; (void)arg2;
	int value = (int)baldur_batt_small_cap_pct_get(), changed = 0;
	if (req->newptr && req->newlen != sizeof(value)) return EINVAL;
	int err = sysctl_io_number(req, value, sizeof(value), &value, &changed);
	if (err || !changed) return err;
	if (value != 0 && (value < (int)WUJI_BATT_SMALL_CAP_MIN_PCT || value > (int)WUJI_BATT_SMALL_CAP_MAX_PCT)) {
		return EINVAL;
	}
	baldur_batt_small_cap_pct_set((uint32_t)value);
	baldur_cpufreq_wake_now();
	return 0;
}

SYSCTL_PROC(_hw, OID_AUTO, baldur_batt_small_cap_pct, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    NULL, 0, baldur_batt_small_cap_ctrl, "I",
    "This boot only: battery small-cluster OPP cap % (40..100, 0=default 65; auto-unlocks for FPS)");

extern size_t baldur_sched_format_status(char *buf, size_t cap) __attribute__((weak_import));

static int
baldur_sched_status_read SYSCTL_HANDLER_ARGS
{
	(void)oidp; (void)arg1; (void)arg2;
	char text[256];
	size_t n = baldur_sched_format_status ? baldur_sched_format_status(text, sizeof(text)) : 0U;
	if (n == 0U) {
		const char empty[] = "ready=0";
		return SYSCTL_OUT(req, empty, sizeof(empty));
	}
	return SYSCTL_OUT(req, text, n + 1U);
}

SYSCTL_PROC(_hw, OID_AUTO, baldur_sched_status, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    NULL, 0, baldur_sched_status_read, "A",
    "Baldur power-aware scheduler status (profile, effective mode, external/bypass, caps, unlock, MHz)");
#endif /* KERNEL */
