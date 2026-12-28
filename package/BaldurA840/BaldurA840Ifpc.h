/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * SM8850P (Kaanapali / TB323FU) Adreno 840v2 GMU IFPC (Inter-Frame Power Collapse)
 * register tables, pwrup_reglist packer, and load-gated OOB pause policy.
 *
 * The register packing follows the Linux A8xx CP_ME_INIT ABI. For this
 * board the base lists and active CP slots were checked against its Gen8.2
 * module. Optional trace and performance counter overrides are not enabled.
 *   - drivers/gpu/drm/msm/adreno/a6xx_catalog.c (a840_ifpc_reglist_regs,
 *     a840_pwrup_reglist_regs, a840_dyn_pwrup_reglist_regs)
 *   - drivers/gpu/drm/msm/adreno/a8xx_gpu.c (a8xx_patch_pwrup_reglist)
 *   - drivers/gpu/drm/msm/registers/adreno/{a6xx.xml,a6xx_gmu.xml} (A8XX)
 */
#ifndef BALDUR_A840_IFPC_H
#define BALDUR_A840_IFPC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Canoe debugcc measures the selected clock after two divide-by-two
 * stages against XO/4. See clk-qcom run_measurement. Equal counts for
 * two distinct gates mean a stopped clock or a stale sample. */
static inline uint32_t
baldur_a840_debug_khz(uint32_t short_count, uint32_t count, uint32_t ticks)
{
	if (ticks <= 0x1000u || ticks > 0xfffffu || !short_count ||
	    count <= short_count || count >= 0x1ffffffu) return 0;
	const uint32_t divisor = ticks * 10u + 35u;
	const uint64_t rate = (10ull * count + 15u) * 19200u;
	return (uint32_t)((rate + divisor / 2u) / divisor);
}

static inline bool
baldur_a840_clock_matches(uint32_t khz, uint32_t target)
{
	return target && khz >= target - target / 50u && khz <= target + target / 50u;
}

/* gpucc-canoe votes level 0x38 on both CX and MX for the first GMU
 * corner. Check actual cmd-db levels, not just their array indices. */
static inline bool
baldur_a840_gmu_corner(const uint16_t *cx, unsigned ncx, uint32_t ci,
    const uint16_t *mx, unsigned nmx, uint32_t mi)
{
	return ci < ncx && mi < nmx && cx[ci] >= 0x38u && mx[mi] >= 0x38u;
}

/* Command DB levels are padded with zero words. Keep index zero (off)
 * but never fall back to a padding slot when the secondary rail tops out. */
static inline unsigned
baldur_a840_arc_count(const uint16_t *levels, unsigned count)
{
	while (count && levels[count - 1] == 0) --count;
	return count;
}

static inline unsigned
baldur_a840_arc_secondary(uint32_t level, const uint16_t *levels, unsigned count)
{
	unsigned i = 0;
	while (i + 1 < count && levels[i] < level) ++i;
	return i;
}

/* The dependent corner must cover the selected primary level. Firmware
 * can round a requested OPP upward to the next physical corner. */
static inline bool
baldur_a840_arc_vote(uint32_t level, const uint16_t *pri, unsigned np,
    const uint16_t *sec, unsigned ns, uint32_t *vote)
{
	unsigned p = 0;
	while (p < np && pri[p] < level) ++p;
	if (p == np || !ns) return false;
	const unsigned s = baldur_a840_arc_secondary(pri[p], sec, ns);
	*vote = ((uint32_t)pri[p] << 16) | (s << 8) | p;
	return true;
}

/* Gen8.2 has an MX dependency but no per-OPP CX or separate BX vote.
 * KGSL GEN8_DEP_VOTE_SET fills every unused field with ones, including
 * bits 31:26. The off row bypasses this helper and has all bits set. */
static inline uint32_t
baldur_a840_gx_dependency(unsigned mx)
{
	return 0xffffc0ffu | ((mx & 0x3fu) << 8);
}

/* Internal DCVS layout of GMU 0x50030021, in words. The receive
 * table reserves room for 32 GX levels regardless of the HFI size. */
#define BALDUR_A840_DCVS_CX  (2u + 3u * 32u)
struct baldur_a840_dcvs_diff {
	uint32_t gx, cx, gx_vote, dependency, gx_freq, cx_vote, cx_freq;
};

static inline struct baldur_a840_dcvs_diff
baldur_a840_check_dcvs(const uint32_t *table, const uint32_t *gx, unsigned ng,
    const uint32_t *cx, unsigned nc)
{
	struct baldur_a840_dcvs_diff d = {0};
	d.gx = table[0];
	d.cx = table[1];
	if (d.gx != ng || d.cx != nc || ng > 32u || nc > 16u) return d;
	for (unsigned i = 0; i < ng; ++i) {
		const uint32_t *a = table + 2u + 3u * i, *b = gx + 3u * i;
		d.gx_vote += a[0] != b[0];
		d.dependency += a[1] != b[1];
		d.gx_freq += a[2] != b[2];
	}
	for (unsigned i = 0; i < nc; ++i) {
		const uint32_t *a = table + BALDUR_A840_DCVS_CX + 2u * i, *b = cx + 2u * i;
		d.cx_vote += a[0] != b[0];
		d.cx_freq += a[1] != b[1];
	}
	return d;
}

/* The two boot tables use HFI v2. An ACK carries a copy of the
 * sender's header, with an optional warm-boot recording flag. */
static inline bool
baldur_a840_table_ack(uint32_t sent, uint32_t reply, uint32_t echo)
{
	return ((reply >> 16) & 15u) == 1u && ((reply >> 8) & 255u) >= 3u &&
	    ((echo ^ sent) & ~(1u << 19)) == 0u;
}

static inline unsigned
baldur_a840_hfi_diff(const volatile uint32_t *ring, unsigned capacity, unsigned first,
    const uint32_t *sent, unsigned words)
{
	if (first >= capacity || words >= capacity) return UINT32_MAX;
	unsigned diff = 0;
	for (unsigned i = 0; i < words; ++i) {
		diff += ring[first] != sent[i];
		if (++first == capacity) first = 0;
	}
	return diff;
}

/* A running branch may be held by a different voter. Always acquire
 * our own enable bit, preserving hardware gating and unrelated fields. */
static inline uint32_t
baldur_a840_clock_vote(uint32_t cbcr)
{
	return cbcr | 1u;
}

/* First six writes from the TB323FU Canoe GPUCC probe, then the
 * ordinary CX branches. Keep the R176n diagnostic bits 0..7 stable.
 * The extra three registers are masked enables, not halt indicators. */
static const uint8_t baldur_a840_gpucc_order[] = {8, 0, 9, 1, 2, 10, 3, 4, 5, 6, 7};
#define BALDUR_A840_GPUCC_COUNT (sizeof(baldur_a840_gpucc_order) / sizeof(baldur_a840_gpucc_order[0]))

/* Gen8.2 AO clock gating. Keep the baseline profile unchanged. */
static inline uint32_t
baldur_a840_cgc_mode(uint32_t policy)
{
	return policy == 1u ? 0x02220000u : 0u;
}

static inline uint32_t
baldur_a840_gbif_gate_off(uint32_t config, uint32_t policy)
{
	return config & ~(policy == 1u ? 7u << 16 : 1u);
}

/* Gen8.2 AHB timeouts are 2^(field + 1) HUB cycles. The board
 * requires at least 1 ms and strictly less than the NoC deadline. */
#define BALDUR_A840_AHB_FIRST       0x27810u
#define BALDUR_A840_AHB_COUNT       5u
#define BALDUR_A840_CX_COUNTER_LO   0x27880u
#define BALDUR_A840_CX_COUNTER_HI   0x27881u
static inline uint32_t
baldur_a840_ahb_config(uint32_t hub_mhz, uint32_t noc_us)
{
	if (!hub_mhz || noc_us <= 1000u) return 0;
	uint64_t limit = (uint64_t)hub_mhz * noc_us;
	unsigned power = 0;
	for (uint64_t n = limit - 1; n > 1; n >>= 1) ++power;
	if (power > 31 || power == 0 || (1ULL << power) < 1000ULL * hub_mhz) return 0;
	/* Release timed-out transactions, respond with error and latch status. */
	return 0x1b00u | (power - 1u);
}

/* A840 GMU dword offsets (differ from A740! See a6xx_gmu.xml A8XX variants). */
#define BALDUR_A840_GMU_KEEPALIVE            0x1f7e4u
#define BALDUR_A840_GMU_PREEMPT_KEEPALIVE    0x1f7e5u
#define BALDUR_A840_GMU_PWR_CLK_STATUS       0x1f7e8u
#define BALDUR_A840_GMU_RPMH_POWER_STATE     0x1f7e9u
#define BALDUR_A840_GMU_ALWAYS_ON_COUNTER_L  0x1f840u
#define BALDUR_A840_GMU_ALWAYS_ON_COUNTER_H  0x1f841u
#define BALDUR_A840_GMU_CGC_MODE_CNTL        0x23b09u
#define BALDUR_A840_GMU_CGC_DELAY_CNTL       0x23b0au
#define BALDUR_A840_GMU_CGC_HYST_CNTL        0x23b0bu
#define BALDUR_A840_GMU_AO_AHB_FENCE_CTRL    0x23b10u
#define BALDUR_A840_GMU_AHB_FENCE_STATUS     0x23b13u
#define BALDUR_A840_GMU_AHB_FENCE_STATUS_CLR 0x23b14u
#define BALDUR_A840_GMU_RBBM_INT_UNMASKED    0x23b15u

/* gen80200 firmware 0x50030021 checks these before and after fencing.
 * Bit n of the result identifies one outstanding condition. The upper
 * five bits track unequal DTCM pairs, whose layout is version-specific. */
#define BALDUR_A840_GMU_IDLE_FW             0x50030021u

/* Gen8 VRB length is in 32-bit words. The 0x50030021 boot helper
 * writes word 18. Other optional fields stay unset on this path. */
#define BALDUR_A840_VRB_WORDS 1024u
#define BALDUR_A840_VRB_READY 18u
static inline bool
baldur_a840_vrb_header(const uint32_t header[4])
{
	return header[0] == 0 && header[1] == 0 && header[2] == 2u &&
	       header[3] == BALDUR_A840_GMU_IDLE_FW;
}

static inline bool
baldur_a840_vrb_ready(const volatile uint32_t *page, uint32_t addr, uint32_t mailbox,
    uint32_t pointer)
{
	return addr != 0 && mailbox == addr && pointer == addr &&
	       page[0] == BALDUR_A840_VRB_WORDS && page[BALDUR_A840_VRB_READY] == 1;
}

#define BALDUR_A840_GMU_IDLE_PAIR_BASE      0x1d3e6u
#define BALDUR_A840_CP_CP2GMU_STATUS        0x0822u
#define BALDUR_A840_CP_PIPE_STATUS          0x08b9u
#define BALDUR_A840_CP_CONTEXT_SWITCH       0x08c0u

struct baldur_a840_idle_sample {
	uint32_t pipe[3], cp2gmu, context, keep, preempt, pairs[10];
};

static inline uint32_t
baldur_a840_idle_blockers(const struct baldur_a840_idle_sample *s)
{
	uint32_t mask = 0;
	for (unsigned i = 0; i < 3; ++i)
		if (s->pipe[i] & 0x80800000u) mask |= 1u << i;
	if (s->cp2gmu & 9u) mask |= 1u << 3;
	if (s->context & 1u) mask |= 1u << 4;
	if (s->keep & 1u) mask |= 1u << 5;
	if (s->preempt & 1u) mask |= 1u << 6;
	for (unsigned i = 0; i < 5; ++i)
		if (s->pairs[2*i] != s->pairs[2*i+1]) mask |= 1u << (7+i);
	return mask;
}

/* A8XX GMU IFPC collapse residency counter (XOCLK_4 via SELECT_XOCLK_1 = 0x4, a8xx_gpu.c:695). */
#define BALDUR_A840_GMU_PWR_CTR_SEL_XOCLK_1  0x1fc41u
#define BALDUR_A840_GMU_PWR_CTR_XOCLK_4_L    0x1fca8u
#define BALDUR_A840_GMU_PWR_CTR_XOCLK_4_H    0x1fca9u

/* SM8850P gx_clkctl_gx_gdsc (0x03D64000 + 0x4024 = 0x03D68024, gxclkctl-kaanapali.c + gdsc.c). */
#define BALDUR_A840_GX_GDSC_PAGE_PA          0x03d68000u
#define BALDUR_A840_GX_GDSCR_OFF             0x0024u
#define BALDUR_A840_GX_CFG_GDSCR_OFF         0x0028u
#define BALDUR_A840_GX_GDSC_INIT_MASK        0x00fff000u /* EN_REST|EN_FEW|CLK_DIS */
#define BALDUR_A840_GX_GDSC_INIT_VAL         0x0022f000u /* en_rest=2, en_few=2, clk_dis=0xf */
#define BALDUR_A840_GX_GDSC_RETAIN_FF_EN     (1u << 11)
#define BALDUR_A840_GX_GDSC_PWR_UP_COMPLETE  (1u << 16)

/* Program the wait fields while GX is powered. The GMU owns the control,
 * override and collapse bits at this point. Never transition those here. */
static inline uint32_t
baldur_a840_gx_wait_config(uint32_t gdscr, uint32_t cfg)
{
	if (!(gdscr & (1u << 31)) || !(cfg & BALDUR_A840_GX_GDSC_PWR_UP_COMPLETE) ||
	    gdscr == UINT32_MAX || cfg == UINT32_MAX) return gdscr;
	return (gdscr & ~BALDUR_A840_GX_GDSC_INIT_MASK) |
	    BALDUR_A840_GX_GDSC_INIT_VAL | BALDUR_A840_GX_GDSC_RETAIN_FF_EN;
}

/* A8XX RBBM Hardware Clock Gating (HWCG) dword offsets (a6xx.xml variants="A8XX-"). */
#define BALDUR_A840_RBBM_CLOCK_CNTL_GLOBAL   0x0009au
#define BALDUR_A840_RBBM_CGC_GLOBAL_LOAD_CMD 0x0009bu
#define BALDUR_A840_RBBM_CGC_P2S_TRIG_CMD    0x0009cu
#define BALDUR_A840_RBBM_CGC_P2S_STATUS      0x0009fu
#define BALDUR_A840_RBBM_CGC_P2S_TXDONE      (1u << 0)
#define BALDUR_A840_GMU_CGC_DELAY_VAL        0x00110111u
#define BALDUR_A840_GMU_CGC_HYST_VAL         0x00055555u

/* A8XX non-legacy OOB interrupt bitmasks (a6xx_gmu.c:372-390):
 * - OOB_GPU_SET: boot hw_init & transient GX MMIO access only.
 * - OOB_PERFCOUNTER_SET: runtime IFPC inhibit / allow (a6xx_gmu_ifpc_update). */
#define BALDUR_A840_GMU_OOB_GPU_SET_REQ      (1u << 30)
#define BALDUR_A840_GMU_OOB_GPU_SET_ACK      (1u << 31)
#define BALDUR_A840_GMU_OOB_GPU_SET_CLR      (1u << 31)
#define BALDUR_A840_GMU_OOB_PERF_SET_REQ     (1u << 28)
#define BALDUR_A840_GMU_OOB_PERF_SET_ACK     (1u << 30)
#define BALDUR_A840_GMU_OOB_PERF_SET_CLR     (1u << 29)
#define BALDUR_A840_GMU_GX_OFF_MASK          0x3u

#define BALDUR_A840_HFI_MSG_FEATURE_CTRL     11u
#define BALDUR_A840_HFI_FEATURE_IFPC         9u
#define BALDUR_A840_IFPC_LONG_HYST           0x1680u /* 5760 XO ticks = 300 us */

#define BALDUR_A840_HFI_FEATURE_MINBW        20u
#define BALDUR_A840_MINBW_INDEX              1u
#define BALDUR_A840_MINBW_HYST               0x1e00u /* 400 us at 19.2 MHz */

/* gen8.2.0 HFI FEATURE_CTRL uses the nonzero DDR row in bits 23:16
 * and a separate hysteresis in the low 16 bits. It requires IFPC. */
static inline uint32_t
baldur_a840_minbw_payload(uint32_t policy, bool ready, bool ifpc, uint32_t rows)
{
	if (policy != 1 || !ready || !ifpc || rows <= BALDUR_A840_MINBW_INDEX) return 0;
	return (BALDUR_A840_MINBW_INDEX << 16) | BALDUR_A840_MINBW_HYST;
}

#define BALDUR_A840_CP_APERTURE_CNTL_HOST    0x081cu

/* pwrup_reglist counts & exact byte size (1748 B <= 8192 B dedicated pwrup BO). */
#define BALDUR_A840_IFPC_GLOBAL_COUNT        17u
#define BALDUR_A840_IFPC_PROTECT_COUNT       54u
#define BALDUR_A840_IFPC_REG_COUNT           (BALDUR_A840_IFPC_GLOBAL_COUNT + BALDUR_A840_IFPC_PROTECT_COUNT) /* 71 */
#define BALDUR_A840_PWRUP_FIXED_COUNT        28u
#define BALDUR_A840_PWRUP_BICUBIC_COUNT      20u
#define BALDUR_A840_PWRUP_REG_COUNT          (BALDUR_A840_PWRUP_FIXED_COUNT + BALDUR_A840_PWRUP_BICUBIC_COUNT) /* 48 */
#define BALDUR_A840_DYN_ENTRY_COUNT          31u
#define BALDUR_A840_DYN_TRIPLET_COUNT        65u
#define BALDUR_A840_PWRUP_HEADER_BYTES       16u
#define BALDUR_A840_PWRUP_TOTAL_BYTES \
	(BALDUR_A840_PWRUP_HEADER_BYTES + \
	 (BALDUR_A840_IFPC_REG_COUNT + BALDUR_A840_PWRUP_REG_COUNT) * 8u + \
	 BALDUR_A840_DYN_TRIPLET_COUNT * 12u) /* 16 + 952 + 780 = 1748 B */

/* The first 53 spans use slots 0..52. The terminal span lives at
 * slot 63 in both the initial register programming and the restore BO. */
static inline uint32_t
baldur_a840_protect_reg(uint32_t index)
{
	return index == BALDUR_A840_IFPC_PROTECT_COUNT - 1u ? 0x088fu : 0x0850u + index;
}

static const uint32_t baldur_a840_ifpc_globals[BALDUR_A840_IFPC_GLOBAL_COUNT] = {
	0x0440u, /* RBBM_NC_MODE_CNTL */
	0x05ecu, /* RBBM_SLICE_NC_MODE_CNTL */
	0xae02u, /* SP_NC_MODE_CNTL */
	0xae03u, /* SP_CHICKEN_BITS */
	0xae05u, /* SP_SS_CHICKEN_BITS_0 */
	0xae09u, /* SP_CHICKEN_BITS_2 */
	0xae0au, /* SP_CHICKEN_BITS_3 */
	0xae0fu, /* SP_PERFCTR_SHADER_MASK */
	0x0500u, /* RBBM_SLICE_PERFCTR_CNTL */
	0x058fu, /* RBBM_SLICE_INTERFACE_HANG_INT_CNTL */
	0xae6cu, /* SP_HLSQ_DBG_ECO_CNTL */
	0xae73u, /* SP_HLSQ_DBG_ECO_CNTL_1 */
	0xae74u, /* SP_HLSQ_DBG_ECO_CNTL_2 */
	0xae76u, /* SP_HLSQ_DBG_ECO_CNTL_3 */
	0xae12u, /* SP_HLSQ_LPAC_GMEM_RANGE_MIN lo */
	0xae13u, /* SP_HLSQ_LPAC_GMEM_RANGE_MIN hi */
	0x08b6u, /* CP_INTERRUPT_STATUS_MASK_GLOBAL */
};

static const uint32_t baldur_a840_pwrup_fixed[BALDUR_A840_PWRUP_FIXED_COUNT] = {
	0xae6bu,          /* SP_HLSQ_TIMEOUT_THRESHOLD_DP */
	0xae6du,          /* SP_READ_SEL */
	0x0e01u,          /* UCHE_MODE_CNTL */
	0x0e10u,          /* UCHE_VARB_IDLE_TIMEOUT */
	0x0e12u,          /* UCHE_GBIF_GX_CONFIG */
	0x0f01u,          /* UCHE_CCHE_MODE_CNTL */
	0x0f02u,          /* UCHE_CCHE_CACHE_WAYS */
	0x0e04u,          /* UCHE_CACHE_WAYS */
	0x0f08u, 0x0f09u, /* UCHE_CCHE_GC_GMEM_RANGE_MIN */
	0x0f0au, 0x0f0bu, /* UCHE_CCHE_LPAC_GMEM_RANGE_MIN */
	0x0f06u, 0x0f07u, /* UCHE_CCHE_TRAP_BASE */
	0x0f04u, 0x0f05u, /* UCHE_CCHE_WRITE_THRU_BASE */
	0x0e16u,          /* UCHE_HW_DBG_CNTL */
	0x0e06u, 0x0e07u, /* UCHE_WRITE_THRU_BASE */
	0x0e08u, 0x0e09u, /* UCHE_TRAP_BASE */
	0x0e11u,          /* UCHE_CLIENT_PF */
	0x8f00u,          /* RB_CMP_NC_MODE_CNTL */
	0xae10u, 0xae11u, /* SP_HLSQ_GC_GMEM_RANGE_MIN */
	0xb604u,          /* TPL1_NC_MODE_CNTL */
	0xb600u,          /* TPL1_DBG_ECO_CNTL */
	0xb602u,          /* TPL1_DBG_ECO_CNTL1 */
};

struct baldur_a840_dyn_reg {
	uint32_t reg;
	uint8_t  pipe_mask; /* bit p -> pipe_id p (1=BR,2=BV,3=LPAC,4=AQE0,5=AQE1,6=DDE_BR,7=DDE_BV) */
};

static const struct baldur_a840_dyn_reg baldur_a840_dyn_regs[BALDUR_A840_DYN_ENTRY_COUNT] = {
	{ 0x8600u, 0x06u }, /* GRAS_TSEFE_DBG_ECO_CNTL */
	{ 0x8700u, 0x06u }, /* GRAS_NC_MODE_CNTL */
	{ 0x8702u, 0x06u }, /* GRAS_DBG_ECO_CNTL */
	{ 0x9e0au, 0x06u }, /* PC_AUTO_VERTEX_STRIDE */
	{ 0x9e50u, 0x06u }, /* PC_CHICKEN_BITS_1 */
	{ 0x9f20u, 0x06u }, /* PC_CHICKEN_BITS_2 */
	{ 0x9e22u, 0x06u }, /* PC_CHICKEN_BITS_3 */
	{ 0x9e23u, 0x06u }, /* PC_CHICKEN_BITS_4 */
	{ 0x9e64u, 0x06u }, /* PC_CONTEXT_SWITCH_STABILIZE_CNTL_1 */
	{ 0x9e0du, 0x06u }, /* PC_VIS_STREAM_CNTL */
	{ 0x8e07u, 0x02u }, /* RB_CCU_CNTL */
	{ 0x8e06u, 0x02u }, /* RB_CCU_DBG_ECO_CNTL */
	{ 0x8e08u, 0x02u }, /* RB_CCU_NC_MODE_CNTL */
	{ 0x8f00u, 0x02u }, /* RB_CMP_NC_MODE_CNTL */
	{ 0x8e01u, 0x06u }, /* RB_RBP_CNTL */
	{ 0x8f01u, 0x02u }, /* RB_RESOLVE_PREFETCH_CNTL */
	{ 0x8e04u, 0x06u }, /* RB_DBG_ECO_CNTL */
	{ 0x8f02u, 0x02u }, /* RB_CMP_DBG_ECO_CNTL */
	{ 0xa600u, 0x06u }, /* VFD_DBG_ECO_CNTL */
	{ 0xa639u, 0x06u }, /* VFD_CB_BV_THRESHOLD */
	{ 0xa63au, 0x06u }, /* VFD_CB_BR_THRESHOLD */
	{ 0xa63bu, 0x06u }, /* VFD_CB_BUSY_REQ_CNT */
	{ 0xa63cu, 0x06u }, /* VFD_CB_LP_REQ_CNT */
	{ 0x9741u, 0x06u }, /* VPC_FLATSHADE_MODE_CNTL */
	{ 0x08b4u, 0xfeu }, /* CP_HW_FAULT_STATUS_MASK_PIPE */
	{ 0x08b8u, 0xfeu }, /* CP_INTERRUPT_STATUS_MASK_PIPE */
	{ 0x084eu, 0x0eu }, /* CP_PROTECT_CNTL_PIPE */
	{ 0x08afu, 0x0eu }, /* CP_PROTECT_PIPE(15) */
	{ 0x8e09u, 0x02u }, /* RB_GC_GMEM_PROTECT */
	{ 0x8e0au, 0x02u }, /* RB_LPAC_GMEM_PROTECT */
	{ 0x8e50u, 0x02u }, /* RB_CONTEXT_SWITCH_GMEM_SAVE_RESTORE_EN */
};

/* Pack A840 CP_ME_INIT pwrup_reglist into `out` (at least 1748 B, 4-byte aligned).
 * Reads live GX state with aperture=0
 * for ifpc/pwrup lists and (pipe<<12)|(first_slice<<16) for dynamic triplets,
 * then writes pipe<<12 (broadcast across active slices) into triplet word[0]. */
static inline int
baldur_a840_ifpc_pack_pwrup(
    uint32_t (*read_gpu)(void *ctx, uint32_t reg),
    void (*write_gpu)(void *ctx, uint32_t reg, uint32_t val),
    void *ctx,
    uint32_t slice_mask,
    uint8_t *out,
    size_t capacity,
    size_t *written_out)
{
	if (!read_gpu || !write_gpu || !out || capacity < BALDUR_A840_PWRUP_TOTAL_BYTES) {
		return -1;
	}
	const uint32_t first_slice = slice_mask ? (uint32_t)__builtin_ctz(slice_mask) : 0u;
	uint32_t *w = (uint32_t *)(void *)out;
	w[0] = 0u; /* gpu_req */
	w[1] = 0u; /* cpu_req */
	w[2] = 0u; /* turn */
	w[3] = (uint32_t)BALDUR_A840_IFPC_REG_COUNT |
	    ((uint32_t)BALDUR_A840_PWRUP_REG_COUNT << 8) |
	    ((uint32_t)BALDUR_A840_DYN_TRIPLET_COUNT << 16);

	uint32_t *cur = w + 4;
	write_gpu(ctx, BALDUR_A840_CP_APERTURE_CNTL_HOST, 0u);

	/* 1. IFPC-only pairs, including the non-contiguous final protection slot. */
	for (uint32_t i = 0; i < BALDUR_A840_IFPC_GLOBAL_COUNT; ++i) {
		const uint32_t reg = baldur_a840_ifpc_globals[i];
		*cur++ = reg;
		*cur++ = read_gpu(ctx, reg);
	}
	for (uint32_t i = 0; i < BALDUR_A840_IFPC_PROTECT_COUNT; ++i) {
		const uint32_t reg = baldur_a840_protect_reg(i);
		*cur++ = reg;
		*cur++ = read_gpu(ctx, reg);
	}

	/* 2. pwrup_reglist (28 fixed + 20 TPL1_BICUBIC_WEIGHTS_TABLE 0xb606..0xb619 = 48 pairs) */
	for (uint32_t i = 0; i < BALDUR_A840_PWRUP_FIXED_COUNT; ++i) {
		const uint32_t reg = baldur_a840_pwrup_fixed[i];
		*cur++ = reg;
		*cur++ = read_gpu(ctx, reg);
	}
	for (uint32_t i = 0; i < BALDUR_A840_PWRUP_BICUBIC_COUNT; ++i) {
		const uint32_t reg = 0xb606u + i;
		*cur++ = reg;
		*cur++ = read_gpu(ctx, reg);
	}

	/* 3. dynamic_reglist (65 triplets grouped by pipe_id 1..7, matching Linux outer loop) */
	uint32_t dyn_count = 0u;
	for (uint32_t pipe = 1u; pipe <= 7u; ++pipe) {
		const uint32_t pbit = 1u << pipe;
		write_gpu(ctx, BALDUR_A840_CP_APERTURE_CNTL_HOST, (pipe << 12) | (first_slice << 16));
		for (uint32_t i = 0; i < BALDUR_A840_DYN_ENTRY_COUNT; ++i) {
			if ((baldur_a840_dyn_regs[i].pipe_mask & pbit) == 0u) continue;
			const uint32_t reg = baldur_a840_dyn_regs[i].reg;
			*cur++ = (pipe << 12);
			*cur++ = reg;
			*cur++ = read_gpu(ctx, reg);
			++dyn_count;
		}
	}
	write_gpu(ctx, BALDUR_A840_CP_APERTURE_CNTL_HOST, 0u);
	if (dyn_count != BALDUR_A840_DYN_TRIPLET_COUNT) {
		return -2;
	}
	const size_t total = (size_t)((uint8_t *)cur - out);
	if (total != BALDUR_A840_PWRUP_TOTAL_BYTES) {
		return -3;
	}
	if (written_out) *written_out = total;
	return 0;
}

/* Read the sampled SP and RB fields from a known-size CPU snapshot.
 * Never use the device-provided length or an address as an MMIO target. */
struct baldur_a840_profile {
	uint32_t sp, sp2, rb_br, rb_bv;
};

static inline struct baldur_a840_profile
baldur_a840_sample_profile(const uint32_t *w)
{
	struct baldur_a840_profile p = { 0, 0, 0, 0 };
	for (unsigned i = 4; i < 4 + 2 * BALDUR_A840_IFPC_GLOBAL_COUNT; i += 2) {
		if (w[i] == 0xae03u) p.sp = w[i + 1];
		if (w[i] == 0xae09u) p.sp2 = w[i + 1];
	}
	const uint32_t *d = w + 4 + 2 * (BALDUR_A840_IFPC_REG_COUNT + BALDUR_A840_PWRUP_REG_COUNT);
	for (unsigned i = 0; i < BALDUR_A840_DYN_TRIPLET_COUNT; ++i, d += 3) {
		if (d[1] != 0x8e04u) continue;
		if (d[0] == (1u << 12)) p.rb_br = d[2];
		if (d[0] == (2u << 12)) p.rb_bv = d[2];
	}
	return p;
}

/* Compare a newly sampled image to the CP restore buffer. Never read
 * MMIO using addresses supplied by the buffer. Walk the fixed layout
 * even if a device-updated count or an aperture word is unexpected. */
struct baldur_a840_reg_delta {
	uint32_t layout, values[3];
	uint32_t aperture, reg, saved, live;
};

static inline struct baldur_a840_reg_delta
baldur_a840_ifpc_diff(const uint32_t *saved, const uint32_t *live)
{
	struct baldur_a840_reg_delta d = {0};
	d.layout = saved[3] != live[3];
	uint32_t pos = 4;
	const uint32_t counts[] = {BALDUR_A840_IFPC_REG_COUNT, BALDUR_A840_PWRUP_REG_COUNT,
	                           BALDUR_A840_DYN_TRIPLET_COUNT};
	for (unsigned group = 0; group < 3; ++group) {
		for (unsigned i = 0; i < counts[group]; ++i) {
			uint32_t aperture = 0;
			if (group == 2) {
				aperture = live[pos];
				d.layout += saved[pos] != aperture;
				++pos;
			}
			const uint32_t reg = live[pos];
			d.layout += saved[pos] != reg;
			++pos;
			if (saved[pos] != live[pos]) {
				if (!d.reg) {
					d.aperture = aperture;
					d.reg = reg;
					d.saved = saved[pos];
					d.live = live[pos];
				}
				++d.values[group];
			}
			++pos;
		}
	}
	return d;
}

/* Load-gated OOB pause decision: hold OOB_GPU_SET during sustained active rendering
 * to avoid 300 us IFPC hysteresis thrash, and release immediately when panel is off
 * or after >= 150 ms of quiet low-OPP idle. */
static inline bool
baldur_a840_ifpc_should_pause(
    uint32_t cur_opp,
    uint32_t busy_pm,
    bool queued,
    bool panel_asleep,
    uint64_t quiet_ms,
    uint64_t since_resume_ms,
    bool currently_paused)
{
	if (panel_asleep) return false;
	if (!currently_paused) {
		if (since_resume_ms < 50u) return false;
		return (queued || busy_pm > 0u) && (cur_opp >= 5u || busy_pm >= 350u);
	}
	if (!queued && cur_opp <= 2u && busy_pm < 100u && quiet_ms >= 150u) {
		return false;
	}
	return true;
}

#endif /* BALDUR_A840_IFPC_H */
