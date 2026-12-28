// SPDX-License-Identifier: BSD-2-Clause-Patent
/*
 * BALDUR (TB323FU / SM8850P) Adreno 840v2 hardware bring-up and GPU engine.
 * Ported from UniXNU-pudding pudding_gpu.c for macOS 27.3 (XNU 12377) with
 * runtime NGPUADD2 firmware loading via BaldurAddonFw.
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <stdarg.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <kern/thread_call.h>
#include <kern/sched_prim.h>
#include <pexpert/pexpert.h>
#include <vm/pmap.h>
#include <vm/vm_kern.h>
#include <arm/caches_internal.h>
#include <kern/kalloc.h>
#include <kern/locks.h>
#include <sys/proc.h>
#include <sys/sysctl.h>
#include <pexpert/device_tree.h>

#include "BaldurA840.h"
#include "BaldurA840Ifpc.h"
#include "BaldurAddonFw.h"
#include "vendor/ArmSmmu4KStreams.h"
#include "vendor/ArmSmmu4KMmio.h"

/* Declared in BaldurAddonFw.h (M4-CONTRACT.md 2.1). */
int baldur_addon_fw_load_any(const char *path, uint8_t **out_data, uint32_t *out_len);
int baldur_addon_fw_get_cached(const char *name, const uint8_t **out_data, uint32_t *out_len);

extern vm_offset_t ml_io_map(vm_offset_t, vm_size_t);
extern vm_offset_t ml_io_map_with_prot(vm_offset_t, vm_size_t, vm_prot_t);
extern volatile uint32_t baldur_screen_state;
extern vm_offset_t ml_io_map_unmappable(vm_offset_t, vm_size_t, unsigned int);
extern void ml_io_unmap(vm_offset_t, vm_size_t);
extern kern_return_t thread_terminate(thread_t);
extern boolean_t ml_set_interrupts_enabled(boolean_t enable);

/* Serialized SM8850P TrustZone SIP SMC helper (with QCOM_SCM_INTERRUPTED + WAITQ_SLEEP handling). */
struct a840_scm_res {
	uint64_t a0, a1, a2, a3;
};

#define A840_SCM_FN(svc, cmd)  ((1ULL << 30) | (2ULL << 24) | (((uint64_t)(svc) & 0xff) << 8) | ((cmd) & 0xff))
#define A840_SCM_ARGS(n)       ((uint64_t)(n) & 0xf)
#define A840_SCM_RW            2u
#define A840_SCM_WAITQ_SLEEP   2u
#define A840_SCM_SVC_WAITQ     0x24u
#define A840_SCM_WAITQ_RESUME  0x02u
#define A840_SCM_WAITQ_GET_CTX 0x03u
#define A840_SCM_WAKE_ONE      1u

LCK_GRP_DECLARE(a840_scm_grp, "baldur_a840_scm");
LCK_MTX_DECLARE(a840_scm_lock, &a840_scm_grp);
LCK_GRP_DECLARE(gpu_lck_grp, "baldur_a840");
LCK_MTX_DECLARE(gpu_oob_lock, &gpu_lck_grp);

static void
a840_scm_smc_raw(uint64_t fn, uint64_t arginfo, uint64_t x2, uint64_t x3, uint64_t x4, uint64_t x5,
    struct a840_scm_res *res)
{
	uint64_t a0 = fn, a6 = 0;
	for (;;) {
		register uint64_t r0 __asm__("x0") = a0;
		register uint64_t r1 __asm__("x1") = arginfo;
		register uint64_t r2 __asm__("x2") = x2;
		register uint64_t r3 __asm__("x3") = x3;
		register uint64_t r4 __asm__("x4") = x4;
		register uint64_t r5 __asm__("x5") = x5;
		register uint64_t r6 __asm__("x6") = a6;
		register uint64_t r7 __asm__("x7") = 0;
		__asm__ volatile ("smc #0"
		    : "+r"(r0), "+r"(r1), "+r"(r2), "+r"(r3), "+r"(r4), "+r"(r5), "+r"(r6), "+r"(r7)
		    :
		    : "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "memory");
		res->a0 = r0;
		res->a1 = r1;
		res->a2 = r2;
		res->a3 = r3;
		if (r0 != 1) {
			return;
		}
		a0 = 1;
		a6 = r6;
	}
}

static void
a840_scm_smc(uint64_t fn, uint64_t arginfo, uint64_t x2, uint64_t x3, uint64_t x4, uint64_t x5,
    struct a840_scm_res *res)
{
	lck_mtx_lock(&a840_scm_lock);
	a840_scm_smc_raw(fn, arginfo, x2, x3, x4, x5, res);
	for (unsigned n = 0; res->a0 == A840_SCM_WAITQ_SLEEP && n < 16; n++) {
		uint64_t call = res->a2;
		struct a840_scm_res w = {0, 0, 0, 0};
		for (unsigned ms = 0; ms < 5000; ms++) {
			a840_scm_smc_raw(A840_SCM_FN(A840_SCM_SVC_WAITQ, A840_SCM_WAITQ_GET_CTX),
			    A840_SCM_ARGS(0), 0, 0, 0, 0, &w);
			if (w.a0 == 0 && w.a2 == A840_SCM_WAKE_ONE) {
				break;
			}
			delay(1000);
		}
		a840_scm_smc_raw(A840_SCM_FN(A840_SCM_SVC_WAITQ, A840_SCM_WAITQ_RESUME),
		    A840_SCM_ARGS(1), call, 0, 0, 0, res);
	}
	lck_mtx_unlock(&a840_scm_lock);
}

static void
a840_scm_call(uint64_t fn, uint64_t arginfo, uint64_t x2, uint64_t x3, uint64_t *a0, uint64_t *a1)
{
	struct a840_scm_res r;
	a840_scm_smc(fn, arginfo, x2, x3, 0, 0, &r);
	*a0 = r.a0;
	*a1 = r.a1;
}

#define SCM_FN(svc, cmd)  ((1ULL << 30) | (2ULL << 24) | (((uint64_t)(svc) & 0xff) << 8) | ((cmd) & 0xff))
#define SCM_ARGS(n)       ((uint64_t)(n) & 0xf)
#define SCM_SVC_GPU       0x28u
#define SCM_GPU_INIT_REGS 0x01u
#define GPU_ALWAYS_EN_REQ (1u << 0)
#define GPU_TSENSE_EN_REQ (1u << 3)

#define GCC_PA            0x00100000u
#define GCC_GPU_CFG_AHB   0x71004u     /* gcc_gpu_cfg_ahb_clk CBCR */
#define GCC_GEMNOC_GFX    0x71010u     /* gcc_gpu_gemnoc_gfx_clk CBCR */
#define GCC_GPLL0_VOTE    0x52000u     /* APCS PLL vote; bits 15/16: GPU votes */

#define GPUCC_PA          0x03d90000u
#define GPUCC_SIZE        0x9800u
#define GPUCC_PLL0        0x0000u
#define GPUCC_SMMU_VOTE   0x7000u      /* gpu_cc_..._smmu vote clock CBCR */
#define GPUCC_CX_GDSCR    0x9080u
#define GPUCC_CX_GDS_HW   0x9094u
#define GPUCC_AHB         0x90bcu
#define GPUCC_CX_GMU      0x90d4u
#define GPUCC_CXO         0x90e4u
#define GPUCC_HUB_CX_INT  0x90e8u
#define GPUCC_GMU_RCG     0x9318u
#define GPUCC_HUB_RCG     0x93f0u
#define GPUCC_SCAN_FIRST  0x9000u
#define GPUCC_SCAN_END    0x95ecu      /* regmap max_register 0x95e8 */

#define SMMU_PA           0x03da0000u  /* GR0 page */
#define SMMU_SIZE         0x40000u     /* DT kgsl-smmu reg length: 32 global + 32 context pages */
#define SMMU_SCR0         0x000u
#define SMMU_ID0          0x020u
#define SMMU_ID1          0x024u
#define SMMU_ID2          0x028u
#define SMMU_SGFSR        0x048u
#define SMMU_SMR(n)       (0x800u + 4u * (n))
#define SMMU_S2CR(n)      (0xc00u + 4u * (n))

#define GPU_PA            0x03d00000u
#define GMU_PA            0x03d37000u  /* DT gmu reg, 0x68000 */
#define GMU_SIZE          0x68000u
#define GMU_REG(dw)       (GPU_PA + 4u * (dw) - GMU_PA)

#define CMDDB_PA          0x81c60000u
#define CMDDB_SIZE        0x20000u

#define CBCR_CLK_OFF      (1u << 31)
#define CBCR_CLK_ENABLE   (1u << 0)
#define GDSCR_PWR_ON      (1u << 31)

static int gpu_chan;
static bool gpu_ready;
/* GDSCR snapshots under the first GMU GX vote. */
static uint32_t gx_l8_before, gx_l8_after;
static uint32_t arc_gx_adjusted, arc_cx_adjusted;

static void
gpu_sleep(unsigned ms)
{
	uint64_t deadline;
	clock_interval_to_deadline(ms, NSEC_PER_MSEC, &deadline);
	(void)assert_wait_deadline(&gpu_chan, THREAD_UNINT, deadline);
	thread_block(THREAD_CONTINUE_NULL);
}

/* Pure CNTVCT_EL0 microsecond spin (never calls XNU delay()/wfe/thread_block):
 * safe in primary GIC SPI ISR (DAIF.I=1) and while holding gpu_lock. */
static void
gpu_spin_us(uint32_t us)
{
	uint64_t frq = 0, start = 0, now = 0;
	__asm__ volatile ("mrs %0, cntfrq_el0" : "=r"(frq));
	if (frq < 1000000ull) frq = 19200000ull;
	const uint64_t ticks = ((uint64_t)us * frq + 999999ull) / 1000000ull;
	__asm__ volatile ("isb\n\tmrs %0, cntvct_el0" : "=r"(start));
	do {
		__asm__ volatile ("yield\n\tmrs %0, cntvct_el0" : "=r"(now));
	} while ((now - start) < ticks);
}

static uint32_t
gpu_rd(vm_offset_t b, uint32_t o)
{
	/* Keep address updates outside the trapped access. Adjacent SMMU
	 * reads otherwise become a pre-indexed LDR with writeback. */
	uint32_t v;
	__asm__ volatile ("ldr %w0, [%1]\n\tdmb oshld"
	    : "=r" (v) : "r" (b + o) : "memory");
	return v;
}

static void
gpu_step(const char *what)
{
	static int slow = -1;
	if (slow < 0) {
		slow = 0;
		(void)PE_parse_boot_argn("baldur-a840-slow", &slow, sizeof(slow));
	}
	printf("[BALDUR-A840]: next: %s\n", what);
	if (slow) {
		gpu_sleep(3500);
	}
}

/* ---- cmd-db ---------------------------------------------------------------------------- */

static vm_offset_t gpu_db;

static uint16_t
db16(uint32_t off)
{
	return (uint16_t)(gpu_rd(gpu_db, off & ~3u) >> (8u * (off & 3u)));
}

static int
cmddb_find(const char *res, uint32_t *addr, uint32_t *aux, uint32_t *auxlen)
{
	uint32_t key[2] = {0, 0};
	for (unsigned i = 0; i < 8 && res[i]; i++) {
		key[i / 4] |= (uint32_t)(uint8_t)res[i] << (8u * (i % 4));
	}
	for (unsigned i = 0; i < 8; i++) {
		uint32_t h = 8u + 16u * i;
		if (!db16(h)) {
			break;
		}
		uint32_t entries = 144 + db16(h + 2), data = 144 + db16(h + 4);
		unsigned count = db16(h + 6);
		for (unsigned j = 0; j < count && entries + 24 * (j + 1) <= CMDDB_SIZE; j++) {
			uint32_t e = entries + 24 * j;
			if (gpu_rd(gpu_db, e) == key[0] && gpu_rd(gpu_db, e + 4) == key[1]) {
				*addr = gpu_rd(gpu_db, e + 16);
				*auxlen = db16(e + 20);
				*aux = data + db16(e + 22);
				return 0;
			}
		}
	}
	return ENOENT;
}

static void
gpu_cmddb(void)
{
	static const char *const res[] = {
		"gfx.lvl", "mx.lvl", "cx.lvl", "gmxc.lvl", "mxc.lvl", "SH0", "MC0", "ACV", "CN0",
	};
	gpu_db = ml_io_map(CMDDB_PA, CMDDB_SIZE);
	if (!gpu_db) {
		printf("[BALDUR-A840]: cmd-db not mapped\n");
		return;
	}
	for (unsigned i = 0; i < sizeof(res) / sizeof(res[0]); i++) {
		uint32_t addr, aux, auxlen;
		if (cmddb_find(res[i], &addr, &aux, &auxlen)) {
			printf("[BALDUR-A840]: cmd-db %s: not found\n", res[i]);
			continue;
		}
		char line[160];
		int n = snprintf(line, sizeof(line), "[BALDUR-A840]: cmd-db %s: addr %#x aux %u:", res[i],
		    addr, auxlen);
		for (uint32_t k = 0; k + 2 <= auxlen && k < 32 && n > 0 && (size_t)n < sizeof(line) - 6; k += 2) {
			n += snprintf(line + n, sizeof(line) - (size_t)n, " %x", db16(aux + k));
		}
		printf("%s\n", line);
	}
}

/* ---- level 1 --------------------------------------------------------------------------- */

static void
gpu_dump(vm_offset_t b, uint32_t first, uint32_t end, const char *name)
{
	for (uint32_t o = first; o < end; o += 32) {
		uint32_t v[8] = {0};
		bool any = false;
		for (unsigned k = 0; k < 8 && o + 4 * k < end; k++) {
			v[k] = gpu_rd(b, o + 4 * k);
			any |= v[k] != 0;
		}
		if (any) {
			printf("[BALDUR-A840]: %s %04x: %08x %08x %08x %08x %08x %08x %08x %08x\n", name, o,
			    v[0], v[1], v[2], v[3], v[4], v[5], v[6], v[7]);
		}
	}
}

static void
gpu_wr(vm_offset_t b, uint32_t o, uint32_t v)
{
	__asm__ volatile ("dmb oshst\n\tstr %w0, [%1]\n\tdsb osh"
	    :: "r" (v), "r" (b + o) : "memory");
}

static uint32_t
gpu_poll(vm_offset_t b, uint32_t o, uint32_t mask, uint32_t want, unsigned us, bool *ok)
{
	uint32_t v = gpu_rd(b, o);
	for (unsigned t = 0; (v & mask) != want && t < us; t += 10) {
		delay(10);
		v = gpu_rd(b, o);
	}
	*ok = (v & mask) == want;
	return v;
}

static vm_offset_t gpu_cc, gpu_gcc71, gpu_gcc52, gpu_smmu_va, gpu_gmu, gpu_regs;

static bool
gpu_read_cc(bool full)
{
	if (!gpu_gcc71) gpu_gcc71 = ml_io_map(GCC_PA + GCC_GPU_CFG_AHB - 0x4u, 0x1000);
	if (!gpu_gcc52) gpu_gcc52 = ml_io_map(GCC_PA + GCC_GPLL0_VOTE, 0x1000);
	vm_offset_t gcc71 = gpu_gcc71, gcc52 = gpu_gcc52;
	if (!gcc71 || !gcc52) {
		printf("[BALDUR-A840]: GCC not mapped\n");
		return false;
	}
	uint32_t cfg_ahb = gpu_rd(gcc71, 4), gemnoc = gpu_rd(gcc71, GCC_GEMNOC_GFX - GCC_GPU_CFG_AHB + 4);
	uint32_t gpll0 = gpu_rd(gcc52, 0);
	printf("[BALDUR-A840]: GCC gpu_cfg_ahb %08x gemnoc_gfx %08x gpll0_vote %08x (gpu bits %u%u)\n",
	    cfg_ahb, gemnoc, gpll0, (gpll0 >> 16) & 1, (gpll0 >> 15) & 1);
	if (!(cfg_ahb & CBCR_CLK_ENABLE)) {
		printf("[BALDUR-A840]: gpu_cfg_ahb not enabled: GPUCC not read\n");
		return false;
	}
	if (!gpu_cc) {
		gpu_step("GPUCC");
		gpu_cc = ml_io_map(GPUCC_PA, GPUCC_SIZE);
		if (!gpu_cc) {
			printf("[BALDUR-A840]: GPUCC not mapped\n");
			return false;
		}
	}
	vm_offset_t cc = gpu_cc;
	printf("[BALDUR-A840]: GPUCC cx_gdscr %08x hw %08x ahb %08x cx_gmu %08x cxo %08x hub_cx_int %08x "
	    "smmu_vote %08x\n", gpu_rd(cc, GPUCC_CX_GDSCR), gpu_rd(cc, GPUCC_CX_GDS_HW), gpu_rd(cc, GPUCC_AHB),
	    gpu_rd(cc, GPUCC_CX_GMU), gpu_rd(cc, GPUCC_CXO), gpu_rd(cc, GPUCC_HUB_CX_INT),
	    gpu_rd(cc, GPUCC_SMMU_VOTE));
	printf("[BALDUR-A840]: GPUCC gmu_rcg %08x %08x hub_rcg %08x %08x\n", gpu_rd(cc, GPUCC_GMU_RCG),
	    gpu_rd(cc, GPUCC_GMU_RCG + 4), gpu_rd(cc, GPUCC_HUB_RCG), gpu_rd(cc, GPUCC_HUB_RCG + 4));
	int verbose = 0;
	(void)PE_parse_boot_argn("baldur-a840-verbose", &verbose, sizeof(verbose));
	if (full && verbose) {
		gpu_dump(cc, GPUCC_PLL0, GPUCC_PLL0 + 0x40, "GPUCC pll0");
		gpu_dump(cc, GPUCC_SMMU_VOTE, GPUCC_SMMU_VOTE + 0x100, "GPUCC");
		gpu_dump(cc, GPUCC_SCAN_FIRST, GPUCC_SCAN_END, "GPUCC");
	}
	return true;
}

static bool
gpu_cx_on(void)
{
	return (gpu_rd(gpu_cc, GPUCC_CX_GDSCR) & GDSCR_PWR_ON) != 0;
}

static void
gpu_read_smmu(void)
{
	uint32_t smmu_vote = gpu_rd(gpu_cc, GPUCC_SMMU_VOTE);
	bool cx_on = gpu_cx_on();
	if (!cx_on || (smmu_vote & CBCR_CLK_OFF)) {
		printf("[BALDUR-A840]: CX %s, SMMU vote clock %s: SMMU not read\n", cx_on ? "on" : "off",
		    (smmu_vote & CBCR_CLK_OFF) ? "off" : "on");
		return;
	}
	gpu_step("GPU SMMU GR0 ID registers");
	if (!gpu_smmu_va) gpu_smmu_va = ml_io_map(SMMU_PA, SMMU_SIZE);
	vm_offset_t smmu = gpu_smmu_va;
	if (!smmu) {
		printf("[BALDUR-A840]: SMMU not mapped\n");
		return;
	}
	uint32_t id0 = gpu_rd(smmu, SMMU_ID0);
	printf("[BALDUR-A840]: SMMU sCR0 %08x ID0 %08x ID1 %08x ID2 %08x sGFSR %08x\n",
	    gpu_rd(smmu, SMMU_SCR0), id0, gpu_rd(smmu, SMMU_ID1), gpu_rd(smmu, SMMU_ID2),
	    gpu_rd(smmu, SMMU_SGFSR));
	unsigned nsmr = MIN(id0 & 0xffu, 128u), valid = 0;
	for (unsigned i = 0; i < nsmr; i++) {
		if (i % 16 == 0) {
			char what[48];
			snprintf(what, sizeof(what), "SMMU SMR/S2CR %u..%u of %u", i, MIN(i + 15, nsmr - 1), nsmr);
			gpu_step(what);
		}
		uint32_t smr = gpu_rd(smmu, SMMU_SMR(i));
		uint32_t s2cr = gpu_rd(smmu, SMMU_S2CR(i));
		if (smr & (1u << 31)) {
			valid++;
			printf("[BALDUR-A840]: SMMU SMR[%u] %08x (id %#x mask %#x) S2CR %08x\n", i, smr,
			    smr & 0xffffu, (smr >> 16) & 0x7fffu, s2cr);
		}
	}
	printf("[BALDUR-A840]: SMMU %u of %u stream-match entries valid\n", valid, nsmr);
}

static void
gpu_read_gmu(void)
{
	uint32_t ahb = gpu_rd(gpu_cc, GPUCC_AHB), cx_gmu = gpu_rd(gpu_cc, GPUCC_CX_GMU);
	bool cx_on = gpu_cx_on();
	if (!cx_on || (ahb & CBCR_CLK_OFF) || (cx_gmu & CBCR_CLK_OFF)) {
		printf("[BALDUR-A840]: CX %s, gpu_cc_ahb %s, cx_gmu %s: GMU not read\n", cx_on ? "on" : "off",
		    (ahb & CBCR_CLK_OFF) ? "off" : "on", (cx_gmu & CBCR_CLK_OFF) ? "off" : "on");
		return;
	}
	gpu_step("GMU state registers");
	if (!gpu_gmu) gpu_gmu = ml_io_map(GMU_PA, GMU_SIZE);
	vm_offset_t gmu = gpu_gmu;
	if (!gmu) {
		printf("[BALDUR-A840]: GMU window not mapped\n");
		return;
	}
	printf("[BALDUR-A840]: GMU cm3_sysreset %08x fw_init_result %08x hfi_ctrl_status %08x "
	    "gfx_pwr_clk_status %08x rpmh_power_state %08x ao_host_irq %08x\n",
	    gpu_rd(gmu, GMU_REG(0x1f800)), gpu_rd(gmu, GMU_REG(0x1f81c)), gpu_rd(gmu, GMU_REG(0x1f980)),
	    gpu_rd(gmu, GMU_REG(0x1f7e8)), gpu_rd(gmu, GMU_REG(0x1f7e9)), gpu_rd(gmu, GMU_REG(0x23b05)));
	printf("[BALDUR-A840]: RSCC status %08x CX_MISC tcm_ret %08x\n",
	    gpu_rd(gmu, 0x03d50000u + 0x101u * 4 - GMU_PA), gpu_rd(gmu, 0x03d9e000u + 0x39u * 4 - GMU_PA));
}

/* Kaanapali GPUCC: the first three branches are the critical AON
 * list. Retain the existing five CX votes for the lifetime of this driver.
 * Report enable and CLK_OFF independently. The latter is not ownership. */
static const struct {
	uint32_t off;
	const char *name;
} gpu_branches[] = {
	{ 0x9008u, "cxo_aon" }, { 0x93e8u, "rscc_hub_aon" }, { 0x9004u, "rscc_xo_aon" },
	{ GPUCC_CXO, "cxo" }, { GPUCC_HUB_CX_INT, "hub_cx_int" }, { GPUCC_CX_GMU, "cx_gmu" },
	{ GPUCC_AHB, "ahb" }, { GPUCC_SMMU_VOTE, "smmu_vote" },
	{ 0x93a4u, "canoe_93a4" }, { 0x8060u, "canoe_8060" }, { 0x90ccu, "canoe_90cc" },
};
#define GPU_BRANCH_COUNT (sizeof(gpu_branches) / sizeof(gpu_branches[0]))
_Static_assert(GPU_BRANCH_COUNT == BALDUR_A840_GPUCC_COUNT, "GPUCC sequence");
struct gpu_branch_snapshot { uint32_t en, off, raw[GPU_BRANCH_COUNT]; };
static struct gpu_branch_snapshot gpu_clk_before, gpu_clk_after;

static struct gpu_branch_snapshot
gpu_branch_sample(void)
{
	struct gpu_branch_snapshot s = {0};
	for (unsigned i = 0; i < GPU_BRANCH_COUNT; ++i) {
		const uint32_t v = gpu_rd(gpu_cc, gpu_branches[i].off);
		s.raw[i] = v;
		if (v != UINT32_MAX && (v & CBCR_CLK_ENABLE)) s.en |= 1u << i;
		if (i < 8 && (v & CBCR_CLK_OFF)) s.off |= 1u << i;
	}
	return s;
}

static bool
gpu_branch_on(unsigned i)
{
	const uint32_t cbcr = gpu_branches[i].off;
	const uint32_t before = gpu_rd(gpu_cc, cbcr);
	if (before == UINT32_MAX) return false;
	const uint32_t desired = baldur_a840_clock_vote(before);
	if (before != desired) gpu_wr(gpu_cc, cbcr, desired);
	bool ok = true;
	const uint32_t v = i < 8 ? gpu_poll(gpu_cc, cbcr, CBCR_CLK_OFF, 0, 500, &ok)
	                         : gpu_rd(gpu_cc, cbcr);
	printf("[BALDUR-A840]: gpu_cc_%s %08x -> %08x\n", gpu_branches[i].name, before, v);
	return ok;
}

static bool
gpu_map_regs_once(void)
{
	if (gpu_regs) return true;
	uint32_t posted = 1u;
	(void)PE_parse_boot_argn("baldur-gpu-posted", &posted, sizeof(posted));
#ifdef VM_WIMG_POSTED
	if (posted != 0u) {
		gpu_regs = ml_io_map_unmappable(GPU_PA, 0x40000u, VM_WIMG_POSTED);
		if (gpu_regs) {
			printf("[BALDUR-A840]: GPU MMIO mapped Device-nGnRE (VM_WIMG_POSTED)\n");
			return true;
		}
	}
#endif
	gpu_regs = ml_io_map(GPU_PA, 0x40000u);
	return gpu_regs != 0;
}

static bool
gpu_level2(void)
{
	bool ok;
	uint32_t g = gpu_rd(gpu_cc, GPUCC_CX_GDSCR);
	if (g & GDSCR_PWR_ON) {
		printf("[BALDUR-A840]: CX GDSC already on (%08x)\n", g);
	} else {
		gpu_step("CX GDSC on (clear SW_COLLAPSE)");
		gpu_wr(gpu_cc, GPUCC_CX_GDSCR, g & ~1u);
		uint32_t hw = gpu_poll(gpu_cc, GPUCC_CX_GDS_HW, GDSCR_PWR_ON, GDSCR_PWR_ON, 1000, &ok);
		printf("[BALDUR-A840]: CX GDSC: gdscr %08x hw %08x %s\n", gpu_rd(gpu_cc, GPUCC_CX_GDSCR), hw,
		    ok ? "on" : "DID NOT TURN ON");
		if (!ok) {
			return false;
		}
	}
	/* GXCLKCTL belongs to GX. The early CX-only mapping read zero on
	 * TB323FU. Wait for the first acknowledged GPU_SET at level 8. */
	gpu_step("GPUCC AON and CX votes");
	gpu_clk_before = gpu_branch_sample();
	bool running = true;
	for (unsigned n = 0; n < GPU_BRANCH_COUNT; ++n) {
		const unsigned i = baldur_a840_gpucc_order[n];
		const uint32_t off = gpu_branches[i].off;
		if (!gpu_branch_on(i) &&
		    (off == GPUCC_AHB || off == GPUCC_SMMU_VOTE)) running = false;
	}
	gpu_clk_after = gpu_branch_sample();
	return running;
}

static bool
gpu_set_rcg(uint32_t cmd_off, uint32_t cfg_val)
{
	bool ok = false;
	gpu_wr(gpu_cc, cmd_off + 4u, cfg_val);
	gpu_wr(gpu_cc, cmd_off, gpu_rd(gpu_cc, cmd_off) | 1u);
	(void)gpu_poll(gpu_cc, cmd_off, 1u, 0u, 1000u, &ok);
	return ok;
}

static bool
gpu_level3(void)
{
	if (!gpu_gcc52) gpu_gcc52 = ml_io_map(GCC_PA + GCC_GPLL0_VOTE, 0x1000);
	vm_offset_t gcc52 = gpu_gcc52;
	if (!gcc52) {
		printf("[BALDUR-A840]: GCC not mapped\n");
		return false;
	}
	gpu_step("GPLL0 votes + GMU(200MHz)/HUB(150MHz) RCGs");
	uint32_t v = gpu_rd(gcc52, 0);
	gpu_wr(gcc52, 0, v | (1u << 15) | (1u << 16));
	delay(50);
	bool gmu_rcg_ok = gpu_set_rcg(GPUCC_GMU_RCG, 0x505u);
	bool hub_rcg_ok = gpu_set_rcg(GPUCC_HUB_RCG, 0x603u);
	printf("[BALDUR-A840]: gpll0_vote %08x -> %08x gmu_rcg=%x(ok=%d) hub_rcg=%x(ok=%d)\n",
	    v, gpu_rd(gcc52, 0), gpu_rd(gpu_cc, GPUCC_GMU_RCG + 4u), gmu_rcg_ok,
	    gpu_rd(gpu_cc, GPUCC_HUB_RCG + 4u), hub_rcg_ok);
	uint32_t memnoc = 0;
	(void)PE_parse_boot_argn("baldur-a840-memnoc", &memnoc, sizeof(memnoc));
	if (memnoc) {
		const uint32_t off = GCC_GEMNOC_GFX - GCC_GPU_CFG_AHB + 4u;
		uint32_t m = gpu_rd(gpu_gcc71, off);
		if (!(m & 1u)) gpu_wr(gpu_gcc71, off, m | 1u);
		uint32_t r = gpu_rd(gpu_gcc71, off);
		printf("[IFPC] memnoc %08x -> %08x\n", m, r);
		if (!(r & 1u)) return false;
		if (!(r & 2u)) {
			bool run;
			(void)gpu_poll(gpu_gcc71, off, CBCR_CLK_OFF, 0, 200, &run);
			if (!run) return false;
		}
	}

	uint64_t a0, a1;
	uint64_t id = (2ULL << 24) | (SCM_SVC_GPU << 8) | SCM_GPU_INIT_REGS;
	a840_scm_call(SCM_FN(6, 1), SCM_ARGS(1), id, 0, &a0, &a1);
	printf("[BALDUR-A840]: SCM is_call_avail(gpu, init_regs) -> a0 %#llx a1 %#llx\n",
	    (unsigned long long)a0, (unsigned long long)a1);
	gpu_step("SCM GPU_INIT_REGS (ALWAYS_EN | TSENSE_EN)");
	a840_scm_call(SCM_FN(SCM_SVC_GPU, SCM_GPU_INIT_REGS), SCM_ARGS(1),
	    GPU_ALWAYS_EN_REQ | GPU_TSENSE_EN_REQ, 0, &a0, &a1);
	printf("[BALDUR-A840]: SCM GPU_INIT_REGS(%#x) -> a0 %#llx a1 %#llx\n",
	    GPU_ALWAYS_EN_REQ | GPU_TSENSE_EN_REQ, (unsigned long long)a0, (unsigned long long)a1);
	return a0 == 0;
}

/* ---- level 4a: the GMU's SMMU context ------------------------------------------------- */

#define GMU_SID           5u           /* DT gmu iommus = <&kgsl_smmu 0x5 0x0> */
#define GMU_ACTLR         0x32bu       /* DT qcom,actlr for the GPU SMMU's streams */
#define GMU_BANK          1u
#define GMU_ASID          1u
#define GMU_SLOT          2u
#define GMU_TABLE_PAGES   64u
#define GPU_TABLE_PAGES   2048u        /* initial contiguous tables for ArmSmmu4KBuild */
#define GPU_INPUT_BITS    39u
/* One L1 root, one L2 per GiB and one L3 per 2 MiB. Keep a table attached
 * to its original IOVA range, so reusing an address needs no new table or
 * table-walk cache invalidation. Allocate additional storage only on demand. */
#define GPU_TABLE_LIMIT   (1u + (1u << (GPU_INPUT_BITS - 30)) + (1u << (GPU_INPUT_BITS - 21)))
#define GPU_SLAB_PAGES    64u
#define GPU_SLAB_COUNT    ((GPU_TABLE_LIMIT - GPU_TABLE_PAGES + GPU_SLAB_PAGES - 1u) / GPU_SLAB_PAGES)

struct gmu_buf {
	const char *name;
	uint64_t iova, bytes;
	unsigned perm;
	vm_offset_t va;
	uint64_t pa;
};

static struct gmu_buf gmu_bufs[] = {
	{ "icache", 0x00004000u, 0xffc000u, ArmSmmu4KRead | ArmSmmu4KWrite | ArmSmmu4KExecute | ArmSmmu4KPrivileged, 0, 0 },
	{ "dummy", 0x60000000u, 0x4000u, ArmSmmu4KRead | ArmSmmu4KWrite, 0, 0 },
	{ "log", 0x60004000u, 0x4000u, ArmSmmu4KRead | ArmSmmu4KWrite, 0, 0 },
	{ "hfi", 0x60008000u, 0x4000u, ArmSmmu4KRead | ArmSmmu4KWrite, 0, 0 },
	{ "vrb", 0x6000c000u, 0x1000u, ArmSmmu4KRead | ArmSmmu4KWrite, 0, 0 },
	{ "debug", 0x60400000u, 0x7000u, ArmSmmu4KRead | ArmSmmu4KWrite, 0, 0 },
};
#define GMU_VRB_BUF 4u
_Static_assert(BALDUR_A840_VRB_WORDS * 4u == 0x1000u, "VRB page");
#define GMU_NBUFS (sizeof(gmu_bufs) / sizeof(gmu_bufs[0]))

static ArmSmmu4KMmio smmu_mmio;
static ArmSmmu4KIo smmu_io;

struct smmu_ctx {
	ArmSmmu4KConfig tcfg;
	ArmSmmu4KResult tables;
	ArmSmmu4KContextConfig ctx;
	ArmSmmu4KProgramResult prog;
	ArmSmmu4KStreamState streams;
	ArmSmmu4KStreamResult sres;
	vm_offset_t tva;
	unsigned tpages, tnext, initial_pages;
	unsigned table_failures;
	bool table_oom;
	unsigned bank;
	uint32_t cb;
};
static struct smmu_ctx gmu_smmu, gpu_smmu;

static vm_offset_t
gpu_contig(uint64_t bytes, uint64_t *pa)
{
	vm_size_t alloc_bytes = round_page((vm_size_t)bytes);
	vm_offset_t va = (vm_offset_t)baldur_a840_alloc_contig((uint64_t)alloc_bytes, pa);
	if (!va) {
		return 0;
	}
	clean_dcache64((addr64_t)*pa, (unsigned)alloc_bytes, TRUE);
	return va;
}

static bool
gpu_alloc_bufs(const char *who, struct gmu_buf *bufs, unsigned n)
{
	for (unsigned i = 0; i < n; i++) {
		struct gmu_buf *b = &bufs[i];
		b->va = gpu_contig(b->bytes, &b->pa);
		if (!b->va) {
			printf("[BALDUR-A840]: %s %s: no %#llx contiguous bytes\n", who, b->name,
			    (unsigned long long)b->bytes);
			return false;
		}
		printf("[BALDUR-A840]: %s %s: iova %#llx bytes %#llx pa %#llx\n", who, b->name,
		    (unsigned long long)b->iova, (unsigned long long)b->bytes, (unsigned long long)b->pa);
	}
	return true;
}

static bool
smmu_ctx_up(const char *who, struct smmu_ctx *c, struct gmu_buf *bufs, unsigned n, unsigned bank,
    unsigned asid, unsigned slot, unsigned sid, unsigned tpages, unsigned want_in)
{
	uint64_t tpa;
	vm_offset_t tva = gpu_contig(tpages * 0x1000ull, &tpa);
	if (!tva) {
		printf("[BALDUR-A840]: %s tables: no memory\n", who);
		return false;
	}

	if (!gpu_smmu_va) {
		gpu_smmu_va = ml_io_map(SMMU_PA, SMMU_SIZE);
		if (!gpu_smmu_va) {
			printf("[BALDUR-A840]: SMMU window not mapped\n");
			return false;
		}
	}
	if (!smmu_mmio.mapping) {
		smmu_mmio.mapping = (volatile unsigned char *)gpu_smmu_va;
		smmu_mmio.bytes = SMMU_SIZE;
		if (ArmSmmu4KBindMmio(&smmu_mmio, &smmu_io) != ArmSmmu4KSuccess) {
			return false;
		}
	}
	vm_offset_t smmu = gpu_smmu_va;
	uint32_t id0 = gpu_rd(smmu, SMMU_ID0), id1 = gpu_rd(smmu, SMMU_ID1), id2 = gpu_rd(smmu, SMMU_ID2);
	static const uint8_t oas_bits[16] = {32, 36, 40, 42, 44, 48};
	unsigned oas = ((id2 >> 4) & 15) < 6 ? oas_bits[(id2 >> 4) & 15] : 0;
	if (oas > 40) {
		oas = 40;
	}

	ArmSmmu4KRange ranges[8];
	uint64_t leaves = 0;
	if (n > 8) {
		return false;
	}
	for (unsigned i = 0; i < n; i++) {
		ranges[i] = (ArmSmmu4KRange){ bufs[i].iova, bufs[i].pa, bufs[i].bytes, bufs[i].perm, 0, 2 };
		leaves += bufs[i].bytes / 0x1000;
		if ((bufs[i].pa >> oas) != 0) {
			printf("[BALDUR-A840]: %s %s above the %u-bit output size\n", who, bufs[i].name, oas);
			return false;
		}
	}
	static const uint8_t ubs_bits[16] = {32, 36, 40, 42, 44, 49, 64};
	const unsigned ubs = ((id2 >> 8) & 15) < 7 ? ubs_bits[(id2 >> 8) & 15] : 32;
	const unsigned in = want_in <= ubs ? want_in : (ubs >= 36u ? 36u : 32u);
	c->tcfg = (ArmSmmu4KConfig){ in, oas, tpa, (size_t)leaves };
	ArmSmmu4KStatus st = ArmSmmu4KBuild(&c->tcfg, ranges, n, (uint64_t *)tva, tpages, &c->tables);
	printf("[BALDUR-A840]: %s tables: status %d root %#llx pages %zu leaves %zu start level %u mair %#llx "
	    "(in %u, oas %u, id0 %08x id1 %08x id2 %08x)\n", who, st, (unsigned long long)c->tables.root_physical,
	    c->tables.table_pages, c->tables.leaf_pages, c->tables.start_level, (unsigned long long)c->tables.mair,
	    in, oas, id0, id1, id2);
	if (st != ArmSmmu4KSuccess) {
		return false;
	}
	clean_dcache64((addr64_t)tpa, (unsigned)(c->tables.table_pages * 0x1000), TRUE);
	c->tva = tva;
	c->initial_pages = tpages;
	c->tpages = tpages;
	c->tnext = (unsigned)c->tables.table_pages;
	c->bank = bank;

	uint64_t page = (id1 & (1u << 31)) ? 0x10000 : 0x1000;
	uint64_t numpage = 1ull << (((id1 >> 28) & 7) + 1);
	uint64_t cb = numpage * page + bank * page;
	c->cb = (uint32_t)cb;
	if (cb + 0x1000 > SMMU_SIZE) {
		printf("[BALDUR-A840]: context bank %u at %#llx outside the window\n", bank, (unsigned long long)cb);
		return false;
	}
	uint32_t sctlr = gpu_rd(smmu, (uint32_t)cb);
	printf("[BALDUR-A840]: SMMU bank %u at %#llx: sctlr %08x actlr %08x cbar %08x\n", bank,
	    (unsigned long long)cb, sctlr, gpu_rd(smmu, (uint32_t)cb + 4),
	    gpu_rd(smmu, (uint32_t)(page + 4 * bank)));
	if (sctlr & 1) {
		printf("[BALDUR-A840]: bank %u already enabled: stop\n", bank);
		return false;
	}
	gpu_step("SMMU: ACTLR, then program and enable the context");
	gpu_wr(smmu, (uint32_t)cb + 4, GMU_ACTLR);
	c->ctx = (ArmSmmu4KContextConfig){ &c->tcfg, NULL, &c->tables, NULL, id0, id2, asid, 0, 0, 1 };
	st = ArmSmmu4KProgramDisabledContext(&smmu_io, bank, &c->ctx, 1000, &c->prog);
	printf("[BALDUR-A840]: %s SMMU context: status %d phase %u writes %u enabled %u fsr %08x actlr %08x "
	    "sctlr %08x tcr %08x ttbr0 %#llx mair0 %08x\n", who, st, c->prog.phase, c->prog.writes,
	    c->prog.enabled, c->prog.fault_status, gpu_rd(smmu, (uint32_t)cb + 4), c->prog.readback.sctlr,
	    c->prog.readback.tcr, (unsigned long long)c->prog.readback.ttbr0, c->prog.readback.mair0);
	if (st != ArmSmmu4KSuccess) {
		return false;
	}

	uint32_t smr = gpu_rd(smmu, SMMU_SMR(slot)), s2cr = gpu_rd(smmu, SMMU_S2CR(slot));
	printf("[BALDUR-A840]: SMMU slot %u before: smr %08x s2cr %08x\n", slot, smr, s2cr);
	if (smr & (1u << 31)) {
		printf("[BALDUR-A840]: slot %u in use: stop\n", slot);
		return false;
	}
	if (s2cr != (2u << 16)) {
		gpu_wr(smmu, SMMU_S2CR(slot), 2u << 16);
		printf("[BALDUR-A840]: slot %u S2CR set to fault: %08x\n", slot, gpu_rd(smmu, SMMU_S2CR(slot)));
	}
	gpu_step("SMMU: route the stream to the context");
	ArmSmmu4KStream route = { slot, (uint16_t)sid };
	st = ArmSmmu4KAttachStreams(&smmu_io, &c->streams, &route, 1, bank, &c->ctx, &c->sres);
	printf("[BALDUR-A840]: %s SMMU stream %u: status %d phase %u writes %u verified %u global fault %08x; "
	    "slot %u smr %08x s2cr %08x\n", who, sid, st, c->sres.phase, c->sres.writes, c->sres.streams_verified,
	    c->sres.global_fault, slot, gpu_rd(smmu, SMMU_SMR(slot)), gpu_rd(smmu, SMMU_S2CR(slot)));
	return st == ArmSmmu4KSuccess;
}

static bool
gpu_level4a(void)
{
	return gpu_alloc_bufs("GMU", gmu_bufs, GMU_NBUFS) &&
	       smmu_ctx_up("GMU", &gmu_smmu, gmu_bufs, GMU_NBUFS, GMU_BANK, GMU_ASID, GMU_SLOT, GMU_SID,
	           GMU_TABLE_PAGES, 32);
}

/* ---- level 5 (4b): GMU cold start ------------------------------------------------------ */

#define GMU_CM3_ITCM_START        0x1b400u
#define GMU_CM3_DTCM_START        0x1c400u
#define GMU_CORE_FW_VERSION       0x1d3f8u
#define GMU_ICACHE_CONFIG         0x1f400u
#define GMU_DCACHE_CONFIG         0x1f401u
#define GMU_SYS_BUS_CONFIG        0x1f40fu
#define GMU_MRC_GBIF_QOS_CTRL     0x1f50bu
#define GMU_CX_FAL_INTF           0x1f7ecu
#define GMU_CX_FALNEXT_INTF       0x1f7edu
#define GMU_CM3_SYSRESET          0x1f800u
#define GMU_CM3_BOOT_CONFIG       0x1f801u
#define GMU_CM3_FW_INIT_RESULT    0x1f81cu
#define GMU_CM3_CFG               0x1f82du
#define GMU_HFI_CTRL_STATUS       0x1f980u
#define GMU_HFI_QTBL_INFO         0x1f984u
#define GMU_HFI_QTBL_ADDR         0x1f985u
#define GMU_HFI_CTRL_INIT         0x1f986u
#define GMU_GENERAL_8             0x1f9c8u
#define GMU_GENERAL_9             0x1f9c9u
#define GMU_GENERAL_10            0x1f9cau
#define GMU_GENERAL_11            0x1f9cbu
#define GMU_AO_HOST_INTR_STATUS   0x23b05u
#define GMU_AHB_FENCE_RANGE_0     0x23b11u
#define GBIF_CX_CONFIG            0x3c00u
#define GBIF_QSB_SIDE0            0x3c03u
#define GBIF_HALT                 0x3c45u
#define GBIF_HALT_ACK             0x3c46u
#define GPU_RSCC_BASE             (GPU_PA + 0x50000u - GMU_PA)
static uint32_t gmu_boot_policy, rpmh_before, rpmh_init, rpmh_started, rpmh_gx;
static uint32_t gbif_before, gbif_init, gbif_started;
#define GMU_DTCM_BASE             0x10004000u
#define GMU_CHIPID                0x08020100u

static uint32_t
gmu_rd(uint32_t dw)
{
	return gpu_rd(gpu_gmu, GMU_REG(dw));
}

static void
gmu_wr(uint32_t dw, uint32_t v)
{
	gpu_wr(gpu_gmu, GMU_REG(dw), v);
}

/* Load Adreno 840v2 firmware from BaldurAddonFw cache (pre-cached before release) or NGPUADD2,
 * copying into kalloc_data() so callers always free with kfree_data(). */
static uint8_t *
gpu_fw_file(const char *name, uint64_t *size)
{
	const uint8_t *cached = NULL;
	uint32_t len = 0;
	if (baldur_addon_fw_get_cached(name, &cached, &len) == 0 && cached && len) {
		uint8_t *buf = kalloc_data((vm_size_t)len, Z_WAITOK);
		if (!buf) {
			printf("[BALDUR-A840]: %s: kalloc_data(%u) failed\n", name, len);
			return NULL;
		}
		memcpy(buf, cached, len);
		*size = len;
		return buf;
	}

	char path[96];
	snprintf(path, sizeof(path), "firmware/%s", name);
	uint8_t *loaded = NULL;
	int rc = baldur_addon_fw_load_any(path, &loaded, &len);
	if (rc != 0 || !loaded || !len) {
		printf("[BALDUR-A840]: %s: addon load failed (rc=%d)\n", path, rc);
		if (loaded && len) {
			baldur_a840_io_free_data(loaded, len);
		}
		return NULL;
	}
	uint8_t *buf = kalloc_data((vm_size_t)len, Z_WAITOK);
	if (!buf) {
		baldur_a840_io_free_data(loaded, len);
		printf("[BALDUR-A840]: %s: kalloc_data(%u) failed\n", name, len);
		return NULL;
	}
	memcpy(buf, loaded, len);
	baldur_a840_io_free_data(loaded, len);
	*size = len;
	return buf;
}

static struct gmu_buf *
gmu_buf_for(uint32_t addr, uint32_t size)
{
	for (unsigned i = 0; i < GMU_NBUFS; i++) {
		if (addr >= gmu_bufs[i].iova && size <= gmu_bufs[i].bytes &&
		    addr - gmu_bufs[i].iova <= gmu_bufs[i].bytes - size) {
			return &gmu_bufs[i];
		}
	}
	return NULL;
}

static bool
gmu_fw_load(const uint8_t *fw, uint64_t len)
{
	unsigned itcm = 0, dtcm = 0, mem = 0, bad = 0;
	for (uint64_t off = 0; off + 16 <= len;) {
		uint32_t h[4];
		memcpy(h, fw + off, 16);
		uint32_t addr = h[0], size = h[1];
		const uint8_t *data = fw + off + 16;
		if (size > len - off - 16) {
			printf("[BALDUR-A840]: fw block at %#llx: size %#x past the end\n",
			    (unsigned long long)off, size);
			return false;
		}
		off += 16 + (uint64_t)size;
		if (size == 0) {
			continue;
		}
		bool tcm = addr < 0x4000 || (addr >= GMU_DTCM_BASE && addr - GMU_DTCM_BASE < 0x4000);
		if (tcm) {
			if (size < 4) {
				printf("[BALDUR-A840]: fw block addr %#x size %u type %#x skipped\n", addr, size, h[2]);
				continue;
			}
			if ((size & 3) || (addr & 3)) {
				printf("[BALDUR-A840]: fw block addr %#x size %#x not word sized\n", addr, size);
				return false;
			}
			uint32_t reg = addr < 0x4000 ? GMU_CM3_ITCM_START + (addr >> 2) :
			    GMU_CM3_DTCM_START + ((addr - GMU_DTCM_BASE) >> 2);
			for (uint32_t k = 0; k < size / 4; k++) {
				uint32_t w;
				memcpy(&w, data + 4 * k, 4);
				gmu_wr(reg + k, w);
			}
			for (uint32_t k = 0; k < size / 4; k++) {
				uint32_t w;
				memcpy(&w, data + 4 * k, 4);
				bad += gmu_rd(reg + k) != w;
			}
			if (addr < 0x4000) {
				itcm += size;
			} else {
				dtcm += size;
			}
			continue;
		}
		struct gmu_buf *b = gmu_buf_for(addr, size);
		if (!b) {
			printf("[BALDUR-A840]: fw block addr %#x size %#x matches no buffer\n", addr, size);
			return false;
		}
		memcpy((void *)(b->va + (addr - b->iova)), data, size);
		clean_dcache64((addr64_t)(b->pa + (addr - b->iova)), size, TRUE);
		mem += size;
	}
	printf("[BALDUR-A840]: GMU firmware loaded: ITCM %#x DTCM %#x memory %#x bytes, %u register words differ, "
	    "core fw version %08x\n", itcm, dtcm, mem, bad, gmu_rd(GMU_CORE_FW_VERSION));
	return bad == 0;
}

static void
gmu_hfi_init(void)
{
	struct gmu_buf *h = &gmu_bufs[3];
	uint32_t *t = (uint32_t *)h->va;
	bzero(t, (size_t)h->bytes);
	t[0] = 0;
	t[1] = 24 + 3 * 48;
	t[2] = 24 >> 2;
	t[3] = 48 >> 2;
	t[4] = 3;
	t[5] = 3;
	for (uint32_t q = 0; q < 3; q++) {
		uint32_t *qh = t + 6 + 12 * q;
		qh[0] = 1;
		qh[1] = (uint32_t)h->iova + 0x1000 * (q + 1);
		qh[2] = (10u << 8) | q;
		qh[3] = 0x1000 >> 2;
		qh[6] = 1;
		qh[7] = 1;
		qh[8] = 1;
	}
	clean_dcache64((addr64_t)h->pa, (unsigned)h->bytes, TRUE);
}

/* GENERAL_11 points to a device-visible page, never to kernel VA.
 * Only describe its length. GMU 0x50030021 caches the address in the
 * second DTCM word, then publishes a boot flag in the page. */
static bool gmu_vrb_sent;
struct gmu_vrb_result {
	uint32_t sent, mailbox, pointer, words, flag, ready;
};

static void
gmu_vrb_init(void)
{
	const struct gmu_buf *b = &gmu_bufs[GMU_VRB_BUF];
	uint32_t *page = (uint32_t *)b->va;
	bzero(page, (size_t)b->bytes);
	page[0] = BALDUR_A840_VRB_WORDS;
	clean_dcache64((addr64_t)b->pa, (unsigned)b->bytes, TRUE);
	__asm__ volatile("dsb sy" ::: "memory");
	gmu_wr(GMU_GENERAL_11, (uint32_t)b->iova);
	gmu_vrb_sent = true;
}

static struct gmu_vrb_result
gmu_vrb_status(void)
{
	struct gmu_vrb_result r = {0};
	if (!gmu_vrb_sent || gmu_rd(GMU_CORE_FW_VERSION) != BALDUR_A840_GMU_IDLE_FW) return r;
	const struct gmu_buf *b = &gmu_bufs[GMU_VRB_BUF];
	const volatile uint32_t *page = (const volatile uint32_t *)b->va;
	const uint32_t addr = (uint32_t)b->iova;
	const uint32_t mail = gmu_rd(GMU_GENERAL_11);
	const uint32_t ptr = gmu_rd(GMU_CM3_DTCM_START + 1u);
	flush_dcache64((addr64_t)b->pa, 128u, TRUE);
	__asm__ volatile("dsb sy" ::: "memory");
	r.sent = 1;
	r.mailbox = mail == addr;
	r.pointer = ptr == addr;
	r.words = page[0];
	r.flag = page[BALDUR_A840_VRB_READY];
	r.ready = baldur_a840_vrb_ready(page, addr, mail, ptr);
	return r;
}

static uint64_t
gpu_cx_counter(void)
{
	const uint32_t hi = gmu_rd(BALDUR_A840_CX_COUNTER_HI);
	uint32_t lo = gmu_rd(BALDUR_A840_CX_COUNTER_LO);
	const uint32_t end = gmu_rd(BALDUR_A840_CX_COUNTER_HI);
	if (hi != end) lo = gmu_rd(BALDUR_A840_CX_COUNTER_LO);
	return ((uint64_t)end << 32) | lo;
}

static uint64_t gpu_clock_ticks(void);
static uint32_t gpu_cx_policy, gpu_ahb_verified, gpu_cx_adjust;
static uint64_t gpu_cx_initial, gpu_cx_seed, gpu_cx_snapshot;

/* Boot-only setup while CM3 is held in reset. Do not re-seed a live
 * counter after a shallow sleep, or change timers used by macOS. */
static void
gpu_cx_prepare(void)
{
	uint32_t policy = gmu_boot_policy == 1u ? 3u : 0u;
	(void)PE_parse_boot_argn("baldur-a840-cx-init", &policy, sizeof(policy));
	if (!policy || policy > 3u || !gpu_cc) return;
	gpu_cx_policy = policy;
	const uint32_t hub = gpu_rd(gpu_cc, GPUCC_HUB_RCG + 4u);
	if ((policy & 1u) && (hub & 0x71fu) == 0x603u && !(gpu_rd(gpu_cc, GPUCC_HUB_RCG) & 1u)) {
		const uint32_t config = baldur_a840_ahb_config(150u, 3410u);
		for (unsigned i = 0; i < BALDUR_A840_AHB_COUNT; ++i) {
			const uint32_t reg = BALDUR_A840_AHB_FIRST + i;
			gmu_wr(reg, config);
			if (gmu_rd(reg) == config) gpu_ahb_verified |= 1u << i;
		}
	}

	uint64_t hz;
	__asm__ volatile ("mrs %0, cntfrq_el0" : "=r"(hz));
	gpu_cx_initial = gpu_cx_counter();
	if (!(policy & 2u) || hz != 19200000u || gpu_cx_initial || gpu_cx_counter()) return;
	const boolean_t old = ml_set_interrupts_enabled(FALSE);
	uint64_t total = 0;
	for (unsigned i = 0; i < 16; ++i) {
		const uint64_t t0 = gpu_clock_ticks(), t1 = gpu_clock_ticks();
		gmu_wr(BALDUR_A840_CX_COUNTER_LO, (uint32_t)t1);
		gmu_wr(BALDUR_A840_CX_COUNTER_HI, (uint32_t)(t1 >> 32));
		const uint64_t t2 = gpu_clock_ticks();
		if (t2 - t1 > t1 - t0) total += (t2 - t1) - (t1 - t0);
	}
	gpu_cx_adjust = (uint32_t)((total + 8u) / 16u);
	const uint64_t seed = gpu_clock_ticks() + gpu_cx_adjust;
	gmu_wr(BALDUR_A840_CX_COUNTER_LO, (uint32_t)seed);
	gmu_wr(BALDUR_A840_CX_COUNTER_HI, (uint32_t)(seed >> 32));
	(void)ml_set_interrupts_enabled(old);
	gpu_cx_seed = seed;
	gpu_cx_snapshot = gpu_cx_counter();
}

static bool
gpu_level5(void)
{
	bool ok;
	if (!gpu_gmu) gpu_gmu = ml_io_map(GMU_PA, GMU_SIZE);
	(void)gpu_map_regs_once();
	vm_offset_t gbif = gpu_regs ? (gpu_regs + GBIF_CX_CONFIG * 4) : 0;
	if (!gpu_gmu || !gbif) {
		printf("[BALDUR-A840]: GMU or GBIF window not mapped\n");
		return false;
	}
	uint32_t rst = gmu_rd(GMU_CM3_SYSRESET), hfi = gmu_rd(GMU_HFI_CTRL_STATUS);
	uint32_t tcm = gpu_rd(gpu_gmu, 0x03d9e000u + 0x39u * 4 - GMU_PA);
	uint32_t rscc = gpu_rd(gpu_gmu, GPU_RSCC_BASE + 0x101u * 4);
	if (rst != 1 || (hfi & 1) || tcm || rscc) {
		printf("[BALDUR-A840]: GMU not idle in reset (sysreset %u hfi %08x tcm_ret %u rscc %u): stop\n",
		    rst, hfi, tcm, rscc);
		return false;
	}
	uint64_t fwlen = 0;
	uint8_t *fw = gpu_fw_file("gen80200_gmu.bin", &fwlen);
	if (!fw) {
		return false;
	}

	gpu_step("GMU: FAL veto, firmware, HFI table, configuration");
	/* Downstream Gen8 initializes the state mailbox before the FAL
	 * votes while CM3 is still in reset. Only firmware owns it later. */
	(void)PE_parse_boot_argn("baldur-a840-gmu-init", &gmu_boot_policy, sizeof(gmu_boot_policy));
	gpu_cx_prepare();
	rpmh_before = gmu_rd(BALDUR_A840_GMU_RPMH_POWER_STATE);
	if (gmu_boot_policy == 1) gmu_wr(BALDUR_A840_GMU_RPMH_POWER_STATE, 0xf);
	rpmh_init = gmu_rd(BALDUR_A840_GMU_RPMH_POWER_STATE);
	gmu_wr(GMU_CX_FALNEXT_INTF, 1);
	gmu_wr(GMU_CX_FAL_INTF, 1);
	uint32_t header[4] = {0};
	if (fwlen >= sizeof(header)) memcpy(header, fw, sizeof(header));
	bool loaded = gmu_fw_load(fw, fwlen);
	kfree_data(fw, (vm_size_t)fwlen);
	if (!loaded) {
		return false;
	}
	gmu_hfi_init();
	gmu_wr(GMU_CM3_FW_INIT_RESULT, 0);
	gmu_wr(GMU_CM3_BOOT_CONFIG, 0x02);
	gmu_wr(GMU_HFI_QTBL_ADDR, (uint32_t)gmu_bufs[3].iova);
	gmu_wr(GMU_HFI_QTBL_INFO, 1);
	gmu_wr(GMU_AHB_FENCE_RANGE_0, (1u << 31) | (0x32u << 18) | 0x8c0u);
	gmu_wr(GMU_CM3_CFG, 0x4052);
	if (gmu_boot_policy == 1 && baldur_a840_vrb_header(header)) gmu_vrb_init();
	gmu_wr(GMU_GENERAL_10, GMU_CHIPID);
	gmu_wr(GMU_GENERAL_8, ((uint32_t)gmu_bufs[2].iova & 0xfffff000u) |
	    ((uint32_t)(gmu_bufs[2].bytes / 0x1000 - 1) & 0xffu));
	for (uint32_t i = 0; i < 4; i++) {
		gpu_wr(gbif, 4 * (GBIF_QSB_SIDE0 + i - GBIF_CX_CONFIG), 0x00071e20);
	}
	gpu_wr(gbif, 0, 0x20023000);
	gmu_wr(GMU_MRC_GBIF_QOS_CTRL, 0x33);
	/* Clear retained GBIF halt requests before releasing CM3. Keep
	 * the existing CP bring-up write of zero once GX is accessible. */
	const uint32_t halt = 4 * (GBIF_HALT - GBIF_CX_CONFIG);
	gbif_before = gpu_rd(gbif, halt);
	if (gmu_boot_policy == 1) gpu_wr(gbif, halt, 1u << 3);
	gbif_init = gpu_rd(gbif, halt);
	gmu_wr(GMU_SYS_BUS_CONFIG, 1);
	gmu_wr(GMU_ICACHE_CONFIG, 1);
	gmu_wr(GMU_DCACHE_CONFIG, 1);
	printf("[BALDUR-A840]: GMU config: boot %x qtbl %08x/%x fence %08x cm3_cfg %08x gen10 %08x gen8 %08x "
	    "gbif cx %08x qsb0 %08x qos %x bus/i/d %x%x%x\n", gmu_rd(GMU_CM3_BOOT_CONFIG),
	    gmu_rd(GMU_HFI_QTBL_ADDR), gmu_rd(GMU_HFI_QTBL_INFO), gmu_rd(GMU_AHB_FENCE_RANGE_0),
	    gmu_rd(GMU_CM3_CFG), gmu_rd(GMU_GENERAL_10), gmu_rd(GMU_GENERAL_8), gpu_rd(gbif, 0),
	    gpu_rd(gbif, 4 * (GBIF_QSB_SIDE0 - GBIF_CX_CONFIG)), gmu_rd(GMU_MRC_GBIF_QOS_CTRL),
	    gmu_rd(GMU_SYS_BUS_CONFIG), gmu_rd(GMU_ICACHE_CONFIG), gmu_rd(GMU_DCACHE_CONFIG));

	uint32_t ver = gmu_rd(GMU_CORE_FW_VERSION);
	uint32_t mask = ver <= 0x20010004 ? 0xffffffffu : 0x1ffu, want = ver <= 0x20010004 ? 0xbabefaceu : 0x100u;
	gmu_wr(GMU_CM3_SYSRESET, 1);
	gmu_wr(GMU_GENERAL_9, 0);
	gpu_step("GMU: release CM3 reset");
	gmu_wr(GMU_CM3_SYSRESET, 0);
	uint32_t r = gpu_poll(gpu_gmu, GMU_REG(GMU_CM3_FW_INIT_RESULT), mask, want, 100000, &ok);
	printf("[BALDUR-A840]: GMU fw init result %08x (want %#x under mask %#x) %s; ao_host_irq %08x\n", r, want,
	    mask, ok ? "BOOTED" : "TIMED OUT", gmu_rd(GMU_AO_HOST_INTR_STATUS));
	if (!ok) {
		gmu_wr(GMU_CM3_SYSRESET, 1);
		return false;
	}

	gmu_wr(GMU_HFI_CTRL_INIT, 1);
	r = gpu_poll(gpu_gmu, GMU_REG(GMU_HFI_CTRL_STATUS), 1, 1, 10000, &ok);
	const struct gmu_vrb_result boot = gmu_vrb_status();
	printf("[BALDUR-A840]: VRB ready=%u len=%u flag=%u sent=%u mail=%u ptr=%u\n",
	    boot.ready, boot.words, boot.flag, boot.sent, boot.mailbox, boot.pointer);
	rpmh_started = gmu_rd(BALDUR_A840_GMU_RPMH_POWER_STATE);
	gbif_started = gpu_rd(gbif, halt);
	printf("[BALDUR-A840]: GMU HFI ctrl status %08x %s\n", r, ok ? "READY" : "NOT READY");
	const uint32_t *log = (const uint32_t *)gmu_bufs[2].va;
	flush_dcache64((addr64_t)gmu_bufs[2].pa, 64, TRUE);
	printf("[BALDUR-A840]: GMU log %08x %08x %08x %08x %08x %08x %08x %08x\n", log[0], log[1], log[2], log[3],
	    log[4], log[5], log[6], log[7]);
	return ok;
}

/* ---- level 6 (4c): HFI transport and the perf table ------------------------------------ */

#define GMU_GMU2HOST_INTR_CLR     0x1f991u
#define GMU_GMU2HOST_INTR_INFO    0x1f992u
#define GMU_GMU2HOST_INTR_MASK    0x1f993u
#define GMU_HOST2GMU_INTR_SET     0x1f994u
#define HFI_QUEUE_DWORDS          1024u
#define HFI_F2H_MSG_ERROR         100u
#define HFI_H2F_MSG_TABLE         15u
#define HFI_TABLE_GPU_PERF        1u
#define HFI_H2F_MSG_BW_TABLE      3u
#define HFI_H2F_MSG_GX_BW_PERF_VOTE 30u

static const struct { uint32_t hz, level; } gpu_opps[] = {
	{ 160000000, 0x32 }, { 191000000, 0x33 }, { 222000000, 0x34 }, { 282000000, 0x36 },
	{ 342000000, 0x38 }, { 382000000, 0x3c }, { 422000000, 0x40 }, { 461000000, 0x4c },
	{ 500000000, 0x50 }, { 578000000, 0x80 }, { 646000000, 0x90 }, { 726000000, 0xc0 },
	{ 826000000, 0xe0 }, { 902000000, 0x100 }, { 1000000000, 0x180 }, { 1050000000, 0x1a0 },
	{ 1100000000, 0x1b0 }, { 1200000000, 0x1c0 },
}, gmu_opps[] = {
	{ 475000000, 0x38 }, { 575000000, 0x40 }, { 700000000, 0x80 }, { 750000000, 0x100 },
};
#define NGPU (1 + sizeof(gpu_opps) / sizeof(gpu_opps[0]))
#define NGMU (1 + sizeof(gmu_opps) / sizeof(gmu_opps[0]))

static uint32_t hfi_seq;
struct gpu_hfi_table_check {
	uint32_t words, ack, drained, diff;
};
static struct gpu_hfi_table_check perf_check, bw_check, ifpc_check, minbw_check;
static uint32_t minbw_payload;
static uint32_t hfi_last_level, hfi_last_bw, hfi_last_ack;
static uint32_t gpu_gmu_fatal;
static uint64_t gpu_stat_tlb_quarantined;

static unsigned
gpu_lvl(const char *res, uint16_t *out, unsigned max)
{
	uint32_t addr, aux, len;
	if (!gpu_db || cmddb_find(res, &addr, &aux, &len)) {
		return 0;
	}
	unsigned n = MIN(len / 2, max);
	for (unsigned k = 0; k < n; k++) {
		out[k] = db16(aux + 2 * k);
	}
	return baldur_a840_arc_count(out, n);
}

static uint32_t *
hfi_q(unsigned q)
{
	return (uint32_t *)gmu_bufs[3].va + 6 + 12 * q;
}

static void
hfi_clean(const void *va, size_t len)
{
	addr64_t pa = gmu_bufs[3].pa + ((vm_offset_t)va - gmu_bufs[3].va);
	clean_dcache64(pa, (unsigned)len, TRUE);
}

static void
hfi_inval(const void *va, size_t len)
{
	addr64_t pa = gmu_bufs[3].pa + ((vm_offset_t)va - gmu_bufs[3].va);
	flush_dcache64(pa, (unsigned)len, TRUE);
}

static bool
gmu_check_fatal(const char *where, uint32_t *intr_out, uint32_t *ao_out, uint32_t *init_out)
{
	const uint32_t intr = gmu_rd(GMU_GMU2HOST_INTR_INFO);
	const uint32_t ao = gmu_rd(GMU_AO_HOST_INTR_STATUS);
	const uint32_t init = gmu_rd(GMU_CM3_FW_INIT_RESULT);
	if (intr_out) *intr_out = intr;
	if (ao_out) *ao_out = ao;
	if (init_out) *init_out = init;
	/* a6xx_gmu.xml: GMU_GMU2HOST_INTR_INFO bit 23 = CM3_FAULT, AO_HOST bit 0 = WDOG_BITE. */
	const bool cm3_fault = (intr & (1u << 23)) != 0u;
	const bool wdog_bite = (ao & 1u) != 0u;
	const bool fw_nmi = gpu_ready && ((init & 0xf00u) == 0xe00u);
	if (cm3_fault || wdog_bite || fw_nmi) {
		if (!__atomic_exchange_n(&gpu_gmu_fatal, 1u, __ATOMIC_ACQ_REL)) {
			printf("[BALDUR-A840] GMU FATAL (%s): intr=%08x ao=%08x fw_init=%08x\n",
			    where, intr, ao, init);
		}
		return true;
	}
	return false;
}

static bool
hfi_send_locked(uint32_t id, uint32_t *msg, uint32_t dwords)
{
	if (__atomic_load_n(&gpu_gmu_fatal, __ATOMIC_ACQUIRE)) {
		return false;
	}
	uint32_t *cq = hfi_q(0), *rq = hfi_q(1);
	uint32_t *cdata = (uint32_t *)(gmu_bufs[3].va + 0x1000), *rdata = (uint32_t *)(gmu_bufs[3].va + 0x2000);
	hfi_seq = (hfi_seq + 1u) & 0xfffu;
	if (!hfi_seq) hfi_seq = 1u;
	const uint32_t seq = hfi_seq;
	msg[0] = (seq << 20) | (dwords << 8) | id;

	hfi_inval(cq, 48);
	uint32_t w = cq[11], r = cq[10];
	const uint32_t first = w;
	uint32_t space = (r - w - 1) & (HFI_QUEUE_DWORDS - 1);
	if (space < dwords) {
		printf("[BALDUR-A840]: HFI command queue full (r %u w %u)\n", r, w);
		return false;
	}
	for (uint32_t i = 0; i < dwords; i++) {
		cdata[w] = msg[i];
		w = (w + 1) % HFI_QUEUE_DWORDS;
	}
	for (; w % 4; w = (w + 1) % HFI_QUEUE_DWORDS) {
		cdata[w] = 0xfafafafa;
	}
	hfi_clean(cdata, 0x1000);
	__asm__ volatile ("dsb sy" ::: "memory");
	cq[11] = w;
	hfi_clean(cq, 48);
	__asm__ volatile ("dsb sy" ::: "memory");
	gmu_wr(GMU_HOST2GMU_INTR_SET, 1);

	static int hfi_sleep_mode = -1;
	if (hfi_sleep_mode < 0) {
		int v = 1;
		(void)PE_parse_boot_argn("baldur-a840-hfi-sleep", &v, sizeof(v));
		hfi_sleep_mode = v != 0 ? 1 : 0;
	}

	const unsigned max_tries = gpu_ready ? 4u : 8u;
	for (unsigned tries = 0; tries < max_tries; tries++) {
		bool ok = false;
		uint32_t info = 0;
		if (hfi_sleep_mode && gpu_ready) {
			/* Fast 200 us CNTVCT spin, then 1 ms sleep ticks up to 200 ms per round. */
			for (unsigned s = 0; s < 20u; s++) {
				info = gmu_rd(GMU_GMU2HOST_INTR_INFO);
				if (info & 1u) { ok = true; break; }
				gpu_spin_us(10);
			}
			for (unsigned ms = 0; !ok && ms < 200u; ms++) {
				if (gmu_check_fatal("hfi_wait", &info, NULL, NULL)) {
					return false;
				}
				if (info & 1u) { ok = true; break; }
				gpu_sleep(1);
			}
		} else {
			info = gpu_poll(gpu_gmu, GMU_REG(GMU_GMU2HOST_INTR_INFO), 1, 1, 1000000, &ok);
		}
		if (!ok) {
			(void)gmu_check_fatal("hfi_timeout", NULL, NULL, NULL);
			printf("[BALDUR-A840]: HFI id %u seq %u: no response (intr info %08x, cmd r %u w %u)\n", id, seq,
			    info, (hfi_inval(cq, 48), cq[10]), cq[11]);
			return false;
		}
		gmu_wr(GMU_GMU2HOST_INTR_CLR, 1);
		bool matched = false, match_ok = false, bad_size = false;
		for (;;) {
			hfi_inval(rq, 48);
			hfi_inval(rdata, 0x1000);
			uint32_t ri = rq[10];
			if (ri == rq[11]) {
				rq[8] = 1;
				hfi_clean(rq, 48);
				break;
			}
			uint32_t resp[19] = {0}, hdr = rdata[ri], size = (hdr >> 8) & 0xff;
			if (!size || size > 19) {
				printf("[BALDUR-A840]: HFI response size %u invalid (hdr %08x)\n", size, hdr);
				rq[8] = 1;
				hfi_clean(rq, 48);
				bad_size = true;
				break;
			}
			for (uint32_t i = 0; i < size; i++) {
				resp[i] = rdata[ri];
				ri = (ri + 1) % HFI_QUEUE_DWORDS;
			}
			ri = ((ri + 3) & ~3u) % HFI_QUEUE_DWORDS;
			__asm__ volatile ("dsb sy" ::: "memory");
			rq[10] = ri;
			hfi_clean(rq, 48);
			if ((resp[0] & 0xff) == HFI_F2H_MSG_ERROR) {
				printf("[BALDUR-A840]: HFI firmware error packet: code %u (%08x %08x)\n", resp[1], resp[2],
				    resp[3]);
				continue;
			}
			uint32_t rseq = (resp[1] >> 20) & 0xfff;
			{
				static uint32_t hfi_post_logs;
				if (!gpu_ready || resp[2] != 0 || rseq != seq || hfi_post_logs < 32u) {
					if (gpu_ready && resp[2] == 0 && rseq == seq) {
						hfi_post_logs++;
					}
					printf("[BALDUR-A840]: HFI response %08x for %08x error %u\n", resp[0], resp[1], resp[2]);
				}
			}
			if (rseq == seq) {
				matched = true;
				match_ok = (resp[2] == 0 && (size < 4u || resp[3] == 0));
				/* Capture the consumed boot payload before the next producer
				 * can reuse the ring. It is independent of the CM3 data cache. */
				const bool ack = match_ok && baldur_a840_table_ack(msg[0], hdr, resp[1]);
				const bool feature = id == BALDUR_A840_HFI_MSG_FEATURE_CTRL &&
				    dwords == 4u && (msg[1] == BALDUR_A840_HFI_FEATURE_IFPC ||
				    msg[1] == BALDUR_A840_HFI_FEATURE_MINBW);
				if (id == HFI_H2F_MSG_TABLE || id == HFI_H2F_MSG_BW_TABLE || feature) {
					struct gpu_hfi_table_check *check;
					if (feature)
						check = msg[1] == BALDUR_A840_HFI_FEATURE_IFPC ? &ifpc_check : &minbw_check;
					else
						check = id == HFI_H2F_MSG_TABLE ? &perf_check : &bw_check;
					hfi_inval(cq, 48);
					hfi_inval(cdata, 0x1000);
					check->words = dwords;
					check->ack = ack;
					check->drained = cq[10] == w && cq[11] == w;
					check->diff = baldur_a840_hfi_diff(cdata, HFI_QUEUE_DWORDS,
					    first, msg, dwords);
				} else if (id == HFI_H2F_MSG_GX_BW_PERF_VOTE && ack && dwords == 4u) {
					hfi_last_ack = msg[0];
					hfi_last_level = msg[2];
					hfi_last_bw = msg[3];
				}
			}
		}
		if (bad_size) {
			return false;
		}
		if (matched) {
			return match_ok;
		}
	}
	return false;
}

static bool
hfi_send(uint32_t id, uint32_t *msg, uint32_t dwords)
{
	lck_mtx_lock(&gpu_oob_lock);
	const bool ok = hfi_send_locked(id, msg, dwords);
	lck_mtx_unlock(&gpu_oob_lock);
	return ok;
}

/* Retain the exact HFI payload for comparison with the GMU's expanded
 * internal table. Only the boot-time sender writes this allocation. */
static uint32_t gpu_perf_msg[7 + 3 * NGPU + 2 * NGMU];

static bool
gpu_level6(void)
{
	static uint16_t gfx[32], gmxc[32], mx[32], cx[32];
	unsigned ngfx = gpu_lvl("gfx.lvl", gfx, 32), ngmxc = gpu_lvl("gmxc.lvl", gmxc, 32);
	unsigned nmx = gpu_lvl("mx.lvl", mx, 32), ncx = gpu_lvl("cx.lvl", cx, 32);
	const uint16_t *sec = ngmxc ? gmxc : mx;
	unsigned nsec = ngmxc ? ngmxc : nmx;
	printf("[BALDUR-A840]: levels gfx %u gmxc %u mx %u cx %u\n", ngfx, ngmxc, nmx, ncx);
	if (!ngfx || !nmx || !ncx || !nsec) {
		return false;
	}
	uint32_t *msg = gpu_perf_msg;
	uint32_t *g = msg + 5, *c;
	bzero(msg, sizeof(gpu_perf_msg));
	msg[1] = 0;
	msg[2] = HFI_TABLE_GPU_PERF;
	msg[3] = NGPU;
	msg[4] = 3;
	for (unsigned i = 0; i < NGPU; i++) {
		uint32_t level = i ? gpu_opps[i - 1].level : 0, gxv, dep = 0xffffffffu;
		if (!baldur_a840_arc_vote(level, gfx, ngfx, sec, nsec, &gxv)) {
			printf("[BALDUR-A840]: gfx level %#x not in cmd-db\n", level);
			return false;
		}
		if (((gxv >> 8) & 0xffu) != baldur_a840_arc_secondary(level, sec, nsec))
			arc_gx_adjusted |= 1u << i;
		if (i) {
			const unsigned j = baldur_a840_arc_secondary(level, mx, nmx);
			dep = baldur_a840_gx_dependency(j);
		}
		g[3 * i] = gxv;
		g[3 * i + 1] = dep;
		g[3 * i + 2] = i ? gpu_opps[i - 1].hz / 1000 : 0;
	}
	c = g + 3 * NGPU;
	c[0] = NGMU;
	c[1] = 2;
	for (unsigned i = 0; i < NGMU; i++) {
		uint32_t level = i ? gmu_opps[i - 1].level : 0, cxv;
		if (!baldur_a840_arc_vote(level, cx, ncx, mx, nmx, &cxv)) {
			printf("[BALDUR-A840]: cx level %#x not in cmd-db\n", level);
			return false;
		}
		if (((cxv >> 8) & 0xffu) != baldur_a840_arc_secondary(level, mx, nmx))
			arc_cx_adjusted |= 1u << i;
		c[2 + 2 * i] = cxv;
		c[3 + 2 * i] = i ? gmu_opps[i - 1].hz / 1000 : 0;
	}
	printf("[BALDUR-A840]: perf table %u dwords: gx[1] %08x %08x %u, gx[%u] %08x %08x %u, cx[1] %08x %u, cx[%u] %08x %u\n",
	    (unsigned)(sizeof(gpu_perf_msg) / 4), g[3], g[4], g[5], (unsigned)NGPU - 1, g[3 * (NGPU - 1)],
	    g[3 * (NGPU - 1) + 1], g[3 * (NGPU - 1) + 2], c[4], c[5], (unsigned)NGMU - 1, c[2 + 2 * (NGMU - 1)],
	    c[3 + 2 * (NGMU - 1)]);
	gpu_step("HFI: perf table (MSG_TABLE)");
	bool ok = hfi_send(HFI_H2F_MSG_TABLE, msg, (uint32_t)(sizeof(gpu_perf_msg) / 4));
	printf("[BALDUR-A840]: HFI perf table %s\n", ok ? "ACKED" : "NOT ACKED");
	const uint32_t *log = (const uint32_t *)gmu_bufs[2].va;
	flush_dcache64((addr64_t)gmu_bufs[2].pa, 64, TRUE);
	printf("[BALDUR-A840]: GMU log %08x %08x %08x %08x %08x %08x %08x %08x; ao_host_irq %08x\n", log[0], log[1],
	    log[2], log[3], log[4], log[5], log[6], log[7], gmu_rd(GMU_AO_HOST_INTR_STATUS));
	return ok;
}

/* ---- level 7: bandwidth table, CORE_FW_START, START ------------------------------------ */

#define HFI_H2F_MSG_START         10u
#define HFI_H2F_MSG_CORE_FW_START 14u
#define BCM_CMD(commit, valid, x, y) \
	(((uint32_t)(commit) << 30) | ((uint32_t)(valid) << 29) | (((uint32_t)(x) & 0x3fff) << 14) | ((uint32_t)(y) & 0x3fff))

static const uint32_t gpu_ddr_kbps[] = {
	0, 2136718, 5285156, 6074218, 6672899, 8171875, 10687500, 12449218, 14398437, 16500000, 18671875,
	20832031,
};
#define NBW (sizeof(gpu_ddr_kbps) / sizeof(gpu_ddr_kbps[0]))

static const struct { const char *name; uint32_t buswidth; bool fixed; uint32_t perfmode; } a840_bcms[] = {
	{ "SH0", 16, false, 0 }, { "MC0", 4, false, 0 }, { "ACV", 0, true, 1u << 2 },
};
#define NBCM (sizeof(a840_bcms) / sizeof(a840_bcms[0]))

static uint32_t gpu_ifpc_boot;
static uint32_t gpu_ifpc_boot_arg = 1u; /* 0=off, 1=armed & pinned until sysctl hw.baldur_gpu_ifpc=1, 2=active at boot */

static bool
gpu_level7(void)
{
	static uint32_t bw[160];
	uint32_t *cnoc_addrs = bw + 6, *cnoc_data = bw + 12, *ddr_addrs = bw + 24, *ddr_data = bw + 32;
	uint32_t unit[NBCM], width[NBCM], vcd[NBCM];
	bzero(bw, sizeof(bw));
	for (unsigned j = 0; j < NBCM; j++) {
		uint32_t addr, aux, len;
		if (cmddb_find(a840_bcms[j].name, &addr, &aux, &len) || len < 8) {
			printf("[BALDUR-A840]: cmd-db %s missing\n", a840_bcms[j].name);
			return false;
		}
		unit[j] = db16(aux) | ((uint32_t)db16(aux + 2) << 16);
		width[j] = db16(aux + 4);
		vcd[j] = db16(aux + 6) & 0xff;
		ddr_addrs[j] = addr;
	}
	for (unsigned i = 0; i < NBW; i++) {
		for (unsigned j = 0; j < NBCM; j++) {
			bool commit = j == NBCM - 1 || vcd[j] != vcd[j + 1];
			uint32_t v;
			if (!gpu_ddr_kbps[i]) {
				v = BCM_CMD(commit, 0, 0, 0);
			} else if (a840_bcms[j].fixed) {
				/* Match a8xx_catalog.c:1528 & a6xx_gmu.c:1692: ACV perfmode only >= 10687500 KBps. */
				const uint32_t y = (gpu_ddr_kbps[i] >= 10687500u) ? a840_bcms[j].perfmode : 0u;
				v = BCM_CMD(commit, 1, 0, y);
			} else {
				uint64_t peak = (uint64_t)gpu_ddr_kbps[i] * width[j] / a840_bcms[j].buswidth;
				peak = peak * 1000 / unit[j];
				uint32_t vote = (uint32_t)MAX(1ull, MIN(peak, 0x3fffull));
				v = BCM_CMD(commit, 1, vote, vote);
			}
			ddr_data[8 * i + j] = v;
		}
	}
	bw[1] = NBW;
	bw[3] = NBCM;
	for (unsigned j = 0; j < NBCM; j++) {
		if (ddr_data[j] & (1u << 30)) {
			bw[5] |= 1u << j;
		}
	}
	uint32_t cn0, aux, len;
	if (cmddb_find("CN0", &cn0, &aux, &len)) {
		printf("[BALDUR-A840]: cmd-db CN0 missing\n");
		return false;
	}
	cnoc_addrs[0] = cn0;
	bw[2] = 1;
	cnoc_data[0] = BCM_CMD(1, 0, 0, 0);
	cnoc_data[6] = BCM_CMD(1, 1, 0, 1);
	bw[4] = 1;
	printf("[BALDUR-A840]: bw table: %u levels, ddr %05x %05x %05x wait %x, level 1 %08x %08x %08x, level %u "
	    "%08x %08x %08x, cnoc %05x %08x/%08x\n", bw[1], ddr_addrs[0], ddr_addrs[1], ddr_addrs[2], bw[5],
	    ddr_data[8], ddr_data[9], ddr_data[10], (unsigned)NBW - 1, ddr_data[8 * (NBW - 1)],
	    ddr_data[8 * (NBW - 1) + 1], ddr_data[8 * (NBW - 1) + 2], cn0, cnoc_data[0], cnoc_data[6]);

	gpu_step("HFI: bandwidth table, IFPC feature, CORE_FW_START, START");
	bool ok = hfi_send(HFI_H2F_MSG_BW_TABLE, bw, 160);
	printf("[BALDUR-A840]: HFI bandwidth table %s\n", ok ? "ACKED" : "NOT ACKED");
	if (!ok) {
		return false;
	}
	uint32_t ifpc_arg = 1u;
	(void)PE_parse_boot_argn("baldur-gpu-ifpc", &ifpc_arg, sizeof(ifpc_arg));
	gpu_ifpc_boot_arg = ifpc_arg;
	if (ifpc_arg != 0u) {
		static uint32_t feat[4];
		feat[1] = BALDUR_A840_HFI_FEATURE_IFPC;
		feat[2] = 1u;
		feat[3] = BALDUR_A840_IFPC_LONG_HYST;
		bool fok = hfi_send(BALDUR_A840_HFI_MSG_FEATURE_CTRL, feat, 4u);
		printf("[BALDUR-A840]: HFI FEATURE_CTRL(IFPC hyst=0x%x) %s\n",
		    BALDUR_A840_IFPC_LONG_HYST, fok ? "ACKED" : "NOT ACKED (continuing without IFPC)");
		__atomic_store_n(&gpu_ifpc_boot, fok ? 1u : 0u, __ATOMIC_RELEASE);
		/* Use the gen8.2.0 ordering: IFPC, then MINBW, then CORE_FW_START.
		 * This feature only applies on idle entry. Do not change active
		 * bandwidth votes or drop the GPU_SET hold here. */
		uint32_t policy = gmu_boot_policy;
		(void)PE_parse_boot_argn("baldur-a840-minbw", &policy, sizeof(policy));
		const bool ready = gmu_vrb_status().ready && bw_check.ack &&
		    bw_check.drained && !bw_check.diff && bw_check.words == 160u;
		minbw_payload = baldur_a840_minbw_payload(policy, ready, fok &&
		    ifpc_check.ack && ifpc_check.drained && !ifpc_check.diff, NBW);
		if (minbw_payload) {
			feat[1] = BALDUR_A840_HFI_FEATURE_MINBW;
			feat[3] = minbw_payload;
			bool accepted = hfi_send(BALDUR_A840_HFI_MSG_FEATURE_CTRL, feat, 4u);
			printf("[BALDUR-A840]: HFI MINBW data=%x reply=%u ack=%u drained=%u diff=%u\n",
			    minbw_payload, (unsigned)accepted, minbw_check.ack,
			    minbw_check.drained, minbw_check.diff);
		}
	} else {
		__atomic_store_n(&gpu_ifpc_boot, 0u, __ATOMIC_RELEASE);
		printf("[BALDUR-A840]: IFPC disabled via boot-arg baldur-gpu-ifpc=0\n");
	}
	static uint32_t fw_start[2], start[1];
	fw_start[1] = 0;
	ok = hfi_send(HFI_H2F_MSG_CORE_FW_START, fw_start, 2);
	printf("[BALDUR-A840]: HFI CORE_FW_START %s\n", ok ? "ACKED" : "NOT ACKED");
	if (!ok) {
		return false;
	}
	ok = hfi_send(HFI_H2F_MSG_START, start, 1);
	printf("[BALDUR-A840]: HFI START %s; gfx_pwr_clk_status %08x rpmh_power_state %08x ao_host_irq %08x\n",
	    ok ? "ACKED" : "NOT ACKED", gmu_rd(0x1f7e8), gmu_rd(0x1f7e9), gmu_rd(GMU_AO_HOST_INTR_STATUS));
	return ok;
}

/* ---- level 8: GX on & A840 GMU IFPC OOB/Keepalive arbitration -------------------------- */

#define GMU_PWR_CLK_STATUS        BALDUR_A840_GMU_PWR_CLK_STATUS
#define RBBM_STATUS_A8XX          0x012u

#define GPU_OOB_HOLD_BOOT         (1u << 0)
#define GPU_OOB_HOLD_USER         (1u << 1)
#define GPU_OOB_HOLD_LOAD         (1u << 2)

static bool     gpu_ifpc_pwrup_ready;
static uint32_t gpu_hwcg_enabled;
static uint32_t gpu_ifpc_kick_mode = 1u; /* 1=Linux fenced_write, 2=OOB-guarded wake before WPTR */
static bool gpu_ifpc_trip; /* gpu_lock */
static uint32_t gpu_oob_holds;
static uint32_t gpu_oob_transient;
static bool     gpu_oob_gpu_active;  /* GMU_OOB_GPU_SET (boot hw_init & transient GX MMIO) */
static bool     gpu_oob_perf_active; /* GMU_OOB_PERFCOUNTER_SET (runtime IFPC inhibit) */
static uint32_t gpu_irq_masked_by_ifpc;
static uint32_t gpu_ifpc_last_ao_intr;

static uint64_t gpu_ifpc_oob_sets, gpu_ifpc_oob_clrs;
static uint64_t gpu_ifpc_wptr_retries, gpu_ifpc_wptr_slow, gpu_ifpc_wptr_fails, gpu_ifpc_wptr_oob_wakes;
static uint64_t gpu_ifpc_irq_fence_to, gpu_ifpc_irq_ao_skip, gpu_ifpc_load_pauses, gpu_ifpc_load_resumes;

static void gpu_ifpc_maybe_unmask_irq(void);

static uint64_t
gpu_ifpc_xo4_ticks(void)
{
	if (!gpu_gmu) return 0ull;
	uint32_t hi = gmu_rd(BALDUR_A840_GMU_PWR_CTR_XOCLK_4_H);
	uint32_t lo = gmu_rd(BALDUR_A840_GMU_PWR_CTR_XOCLK_4_L);
	uint32_t hi2 = gmu_rd(BALDUR_A840_GMU_PWR_CTR_XOCLK_4_H);
	if (hi2 != hi) {
		lo = gmu_rd(BALDUR_A840_GMU_PWR_CTR_XOCLK_4_L);
	}
	return ((uint64_t)hi2 << 32) | lo;
}

static bool
gpu_gx_poll_unfenced(unsigned max_us)
{
	if (!gpu_gmu) return false;
	for (unsigned i = 0; i <= max_us; i++) {
		if (gmu_rd(BALDUR_A840_GMU_AO_AHB_FENCE_CTRL) == 0u &&
		    (gmu_rd(BALDUR_A840_GMU_PWR_CLK_STATUS) & BALDUR_A840_GMU_GX_OFF_MASK) == 0u) {
			return true;
		}
		if (i < max_us) gpu_spin_us(1);
	}
	return false;
}

static bool
gpu_oob_gpu_set_locked(void)
{
	if (!gpu_gmu) return false;
	if (gpu_oob_gpu_active) {
		return gpu_gx_poll_unfenced(1000u);
	}
	bool ok = false;
	gmu_wr(GMU_HOST2GMU_INTR_SET, BALDUR_A840_GMU_OOB_GPU_SET_REQ);
	(void)gpu_poll(gpu_gmu, GMU_REG(GMU_GMU2HOST_INTR_INFO),
	    BALDUR_A840_GMU_OOB_GPU_SET_ACK, BALDUR_A840_GMU_OOB_GPU_SET_ACK, 100000, &ok);
	gmu_wr(GMU_GMU2HOST_INTR_CLR, BALDUR_A840_GMU_OOB_GPU_SET_ACK);
	if (!ok) {
		return false;
	}
	(void)gpu_poll(gpu_gmu, GMU_REG(BALDUR_A840_GMU_PWR_CLK_STATUS),
	    BALDUR_A840_GMU_GX_OFF_MASK, 0u, 100000, &ok);
	if (!ok || !gpu_gx_poll_unfenced(2000u)) {
		gmu_wr(GMU_HOST2GMU_INTR_SET, BALDUR_A840_GMU_OOB_GPU_SET_CLR);
		__asm__ volatile("dsb sy" ::: "memory");
		return false;
	}
	gpu_oob_gpu_active = true;
	__atomic_fetch_add(&gpu_ifpc_oob_sets, 1ull, __ATOMIC_RELAXED);
	return true;
}

static void
gpu_oob_gpu_clr_locked(void)
{
	if (!gpu_gmu || !gpu_oob_gpu_active) return;
	gmu_wr(GMU_HOST2GMU_INTR_SET, BALDUR_A840_GMU_OOB_GPU_SET_CLR);
	__asm__ volatile("dsb sy" ::: "memory");
	gpu_oob_gpu_active = false;
	__atomic_fetch_add(&gpu_ifpc_oob_clrs, 1ull, __ATOMIC_RELAXED);
}

static bool
gpu_oob_perf_set_locked(void)
{
	if (!gpu_gmu) return false;
	if (gpu_oob_perf_active) {
		return true;
	}
	bool ok = false;
	gmu_wr(GMU_HOST2GMU_INTR_SET, BALDUR_A840_GMU_OOB_PERF_SET_REQ);
	(void)gpu_poll(gpu_gmu, GMU_REG(GMU_GMU2HOST_INTR_INFO),
	    BALDUR_A840_GMU_OOB_PERF_SET_ACK, BALDUR_A840_GMU_OOB_PERF_SET_ACK, 100000, &ok);
	gmu_wr(GMU_GMU2HOST_INTR_CLR, BALDUR_A840_GMU_OOB_PERF_SET_ACK);
	if (!ok) {
		printf("[BALDUR-A840]: OOB PERFCOUNTER_SET timeout (intr=%08x ao=%08x)\n",
		    gmu_rd(GMU_GMU2HOST_INTR_INFO), gmu_rd(GMU_AO_HOST_INTR_STATUS));
		return false;
	}
	gpu_oob_perf_active = true;
	__atomic_fetch_add(&gpu_ifpc_oob_sets, 1ull, __ATOMIC_RELAXED);
	return true;
}

static void
gpu_oob_perf_clr_locked(void)
{
	if (!gpu_gmu || !gpu_oob_perf_active) return;
	gmu_wr(GMU_HOST2GMU_INTR_SET, BALDUR_A840_GMU_OOB_PERF_SET_CLR);
	__asm__ volatile("dsb sy" ::: "memory");
	gpu_oob_perf_active = false;
	__atomic_fetch_add(&gpu_ifpc_oob_clrs, 1ull, __ATOMIC_RELAXED);
}

static bool
gpu_oob_hold_set(uint32_t bit, bool hold)
{
	bool ok = true;
	const bool is_boot = (bit == GPU_OOB_HOLD_BOOT);
	lck_mtx_lock(&gpu_oob_lock);
	if (hold) {
		if (is_boot) {
			if (!gpu_oob_gpu_active) ok = gpu_oob_gpu_set_locked();
		} else {
			if (!gpu_oob_perf_active) ok = gpu_oob_perf_set_locked();
		}
		if (ok) {
			__atomic_store_n(&gpu_oob_holds, gpu_oob_holds | bit, __ATOMIC_RELEASE);
		}
	} else {
		__atomic_store_n(&gpu_oob_holds, gpu_oob_holds & ~bit, __ATOMIC_RELEASE);
		if (is_boot) {
			if ((gpu_oob_holds & GPU_OOB_HOLD_BOOT) == 0u && gpu_oob_transient == 0u) {
				gpu_oob_gpu_clr_locked();
			}
		} else {
			if ((gpu_oob_holds & (GPU_OOB_HOLD_USER | GPU_OOB_HOLD_LOAD)) == 0u) {
				gpu_oob_perf_clr_locked();
			}
		}
	}
	lck_mtx_unlock(&gpu_oob_lock);
	return ok;
}

static bool
gpu_oob_transient_acquire(void)
{
	lck_mtx_lock(&gpu_oob_lock);
	bool ok = gpu_oob_gpu_active ? gpu_gx_poll_unfenced(1000u) : gpu_oob_gpu_set_locked();
	if (ok) {
		gpu_oob_transient++;
	}
	lck_mtx_unlock(&gpu_oob_lock);
	return ok;
}

static void
gpu_oob_transient_release(void)
{
	lck_mtx_lock(&gpu_oob_lock);
	if (gpu_oob_transient > 0u) {
		gpu_oob_transient--;
	}
	if ((gpu_oob_holds & GPU_OOB_HOLD_BOOT) == 0u && gpu_oob_transient == 0u) {
		gpu_oob_gpu_clr_locked();
	}
	lck_mtx_unlock(&gpu_oob_lock);
}

static bool
gpu_level8(void)
{
	bool ok;
	(void)gpu_map_regs_once();
	vm_offset_t gpu = gpu_regs;
	if (!gpu) {
		printf("[BALDUR-A840]: GPU window not mapped\n");
		return false;
	}
	gpu_step("GMU: interrupts, GX vote (baldur-a840-perf / baldur-a840-bw), OOB GPU_SET");
	gmu_wr(GMU_GMU2HOST_INTR_CLR, ~0u);
	gmu_wr(GMU_GMU2HOST_INTR_MASK, ~(1u << 23));
	static uint32_t vote[4];
	uint32_t perf = 1, bwi = 1;
	(void)PE_parse_boot_argn("baldur-a840-perf", &perf, sizeof(perf));
	(void)PE_parse_boot_argn("baldur-a840-bw", &bwi, sizeof(bwi));
	perf = MAX(1u, MIN(perf, (uint32_t)NGPU - 1));
	bwi = MAX(1u, MIN(bwi, (uint32_t)NBW - 1));
	vote[1] = 1;
	vote[2] = perf;
	vote[3] = bwi;
	bool voted = hfi_send(HFI_H2F_MSG_GX_BW_PERF_VOTE, vote, 4);
	printf("[BALDUR-A840]: HFI GX vote %u MHz, %u KBps %s; pwr_clk_status %08x intr info %08x\n",
	    gpu_opps[perf - 1].hz / 1000000, gpu_ddr_kbps[bwi], voted ? "ACKED" : "NOT ACKED",
	    gmu_rd(GMU_PWR_CLK_STATUS), gmu_rd(GMU_GMU2HOST_INTR_INFO));
	if (!voted) {
		return false;
	}
	/* Hold OOB_GPU_SET across bring-up levels 8..15 until pwrup_reglist is packed
	 * and IRQ observe is armed (prevents premature IFPC collapse with an empty reglist). */
	ok = gpu_oob_hold_set(GPU_OOB_HOLD_BOOT, true);
	uint32_t st = gmu_rd(GMU_PWR_CLK_STATUS);
	rpmh_gx = gmu_rd(BALDUR_A840_GMU_RPMH_POWER_STATE);
	printf("[BALDUR-A840]: OOB GPU_SET %s; GX %s: pwr_clk_status %08x rpmh_power_state %08x ao_host_irq %08x\n",
	    ok ? "acked" : "NOT ACKED", ok ? "ON" : "still off",
	    st, rpmh_gx, gmu_rd(GMU_AO_HOST_INTR_STATUS));
	if (ok) {
		gpu_step("GPU: RBBM_STATUS");
		uint32_t gx_gdsc = 0xdeadbeefu, gx_cfg = 0xdeadbeefu;
		vm_offset_t gx_va = ml_io_map_unmappable(BALDUR_A840_GX_GDSC_PAGE_PA, 0x4000u, VM_WIMG_IO);
		if (gx_va) {
			gx_gdsc = gpu_rd(gx_va, BALDUR_A840_GX_GDSCR_OFF);
			gx_cfg  = gpu_rd(gx_va, BALDUR_A840_GX_CFG_GDSCR_OFF);
			gx_l8_before = gx_gdsc;
			const uint32_t next = baldur_a840_gx_wait_config(gx_gdsc, gx_cfg);
			if (next != gx_gdsc) {
				gpu_wr(gx_va, BALDUR_A840_GX_GDSCR_OFF, next);
				gx_gdsc = gpu_rd(gx_va, BALDUR_A840_GX_GDSCR_OFF);
			}
			ml_io_unmap(gx_va, 0x4000u);
		}
		gx_l8_after = gx_gdsc;
		printf("[BALDUR-A840]: RBBM_STATUS %08x gx_gdsc(0x3d68024) %08x cfg %08x\n",
		    gpu_rd(gpu, 4 * RBBM_STATUS_A8XX), gx_gdsc, gx_cfg);
	}
	return voted && ok;
}

/* ---- level 9: the GPU's own SMMU context, ring, SQE, scratch --------------------------- */

#define GPU_SID           0u
#define GPU_BANK          0u
#define GPU_ASID          2u
#define GPU_SLOT          3u

static struct gmu_buf gpu_bufs[] = {
	{ "ring",    0x00100000u, 0x8000u,  ArmSmmu4KRead | ArmSmmu4KWrite, 0, 0 },
	{ "sqe",     0x00200000u, 0x20000u, ArmSmmu4KRead | ArmSmmu4KExecute, 0, 0 },
	{ "scratch", 0x00300000u, 0x1000u,  ArmSmmu4KRead | ArmSmmu4KWrite, 0, 0 },
	{ "ib",      0x00400000u, 0x1000u,  ArmSmmu4KRead | ArmSmmu4KWrite, 0, 0 },
	{ "pwrup",   0x00500000u, 0x2000u,  ArmSmmu4KRead | ArmSmmu4KWrite, 0, 0 },
};
#define GPU_NBUFS (sizeof(gpu_bufs) / sizeof(gpu_bufs[0]))

static bool
gpu_level9(void)
{
	uint64_t len = 0;
	uint8_t *sqe = gpu_fw_file("gen80200_sqe.fw", &len);
	if (!sqe) {
		return false;
	}
	if (len <= 4 || len - 4 > gpu_bufs[1].bytes) {
		printf("[BALDUR-A840]: sqe size %llu does not fit\n", (unsigned long long)len);
		kfree_data(sqe, (vm_size_t)len);
		return false;
	}
	if (!gpu_alloc_bufs("GPU", gpu_bufs, GPU_NBUFS)) {
		kfree_data(sqe, (vm_size_t)len);
		return false;
	}
	memcpy((void *)gpu_bufs[1].va, sqe + 4, (size_t)(len - 4));
	clean_dcache64((addr64_t)gpu_bufs[1].pa, (unsigned)gpu_bufs[1].bytes, TRUE);
	uint32_t w[4];
	memcpy(w, sqe + 4, sizeof(w));
	printf("[BALDUR-A840]: SQE %llu bytes loaded at iova %#llx: %08x %08x %08x %08x\n",
	    (unsigned long long)(len - 4), (unsigned long long)gpu_bufs[1].iova, w[0], w[1], w[2], w[3]);
	kfree_data(sqe, (vm_size_t)len);
	unsigned va39 = 1u;
	(void)PE_parse_boot_argn("baldur-gpu-va39", &va39, sizeof(va39));
	return smmu_ctx_up("GPU", &gpu_smmu, gpu_bufs, GPU_NBUFS, GPU_BANK, GPU_ASID, GPU_SLOT, GPU_SID,
	    GPU_TABLE_PAGES, va39 ? GPU_INPUT_BITS : 36u);
}

/* ---- level 10: the CP ------------------------------------------------------------------ */

#define RBBM_GBIF_HALT            0x00au
#define RBBM_GBIF_HALT_ACK        0x00bu
#define RBBM_INT_0_STATUS         0x06au
#define RBBM_INT_CLEAR_CMD        0x061u
#define RBBM_INT_0_MASK           0x062u
#define RBBM_INT_CP_CACHE_FLUSH_TS (1u << 20)
#define CP_RB_BASE                0x800u
#define CP_RB_CNTL                0x802u
#define CP_RB_RPTR_ADDR           0x804u
#define CP_RB_RPTR                0x806u
#define CP_RB_WPTR                0x807u
#define CP_RB_RPTR_ADDR_BV        0x808u
#define CP_RB_RPTR_BV             0x80au
#define CP_SQE_CNTL               0x815u
#define CP_SQE_INSTR_BASE         0x816u
#define CP_APERTURE_CNTL_HOST     0x81cu
#define CP_APRIV_CNTL_PIPE        0x84du
#define CP_HW_FAULT_STATUS_PIPE   0x8b3u
#define CP_INTERRUPT_STATUS_GLOBAL 0x8b5u
#define CP_INTERRUPT_STATUS_PIPE  0x8b7u
#define CP_SQE_STATUS_PIPE        0x8bbu
#define RBBM_SECVID_TSB_TRUSTED_BASE 0xf800u
#define RBBM_SECVID_TSB_TRUSTED_SIZE 0xf802u
#define RBBM_SECVID_TSB_CNTL      0xf803u
#define GMU_AHB_FENCE_STATUS      0x23b13u
#define GMU_AO_GPU_CX_BUSY_STATUS 0x23b0cu

static uint32_t ring_wptr;
static uint32_t ring_clean_start;
static bool     ring_clean_valid;

static uint32_t
gr(uint32_t dw)
{
	return gpu_rd(gpu_regs, 4 * dw);
}

static void
gw(uint32_t dw, uint32_t v)
{
	gpu_wr(gpu_regs, 4 * dw, v);
}

static uint32_t
pm4_parity(uint32_t v)
{
	return (0x9669u >> (0xf & (v ^ (v >> 4) ^ (v >> 8) ^ (v >> 12) ^ (v >> 16) ^ (v >> 20) ^ (v >> 24) ^
	    (v >> 28)))) & 1;
}

static uint32_t
pkt7(uint32_t op, uint32_t cnt)
{
	return 0x70000000u | cnt | (pm4_parity(cnt) << 15) | ((op & 0x7f) << 16) | (pm4_parity(op) << 23);
}

static void
ring_put(uint32_t v)
{
	((uint32_t *)gpu_bufs[0].va)[ring_wptr] = v;
	ring_wptr = (ring_wptr + 1) % (uint32_t)(gpu_bufs[0].bytes / 4);
}

static void
ring_kick(void)
{
	const uint32_t ring_dws = (uint32_t)(gpu_bufs[0].bytes / 4);
	if (!ring_clean_valid || ring_clean_start >= ring_dws || ring_wptr >= ring_dws) {
		clean_dcache64((addr64_t)gpu_bufs[0].pa, (unsigned)gpu_bufs[0].bytes, TRUE);
	} else if (ring_wptr > ring_clean_start) {
		clean_dcache64((addr64_t)gpu_bufs[0].pa + (addr64_t)ring_clean_start * 4u,
		    (unsigned)(ring_wptr - ring_clean_start) * 4u, TRUE);
	} else if (ring_wptr < ring_clean_start) {
		clean_dcache64((addr64_t)gpu_bufs[0].pa + (addr64_t)ring_clean_start * 4u,
		    (unsigned)(ring_dws - ring_clean_start) * 4u, TRUE);
		if (ring_wptr > 0u) {
			clean_dcache64((addr64_t)gpu_bufs[0].pa, (unsigned)ring_wptr * 4u, TRUE);
		}
	}
	ring_clean_start = ring_wptr;
	ring_clean_valid = true;
	__asm__ volatile ("dsb sy" ::: "memory");
	unsigned tries = 0;
	bool dropped = false;
	const bool ifpc_boot_en = __atomic_load_n(&gpu_ifpc_boot, __ATOMIC_ACQUIRE) != 0u;
	gw(CP_RB_WPTR, ring_wptr);
	__asm__ volatile ("dsb sy" ::: "memory");
	if (ifpc_boot_en || (gmu_rd(GMU_AHB_FENCE_STATUS) & 1u) != 0u) {
		/* Two-window A840 GMU fenced_write: Window 1 (100x10us) + Window 2 (100x10us). */
		for (unsigned win = 0; win < 2u; ++win) {
			dropped = false;
			for (unsigned k = 0; k < 100u; ++k) {
				if ((gmu_rd(GMU_AHB_FENCE_STATUS) & 1u) == 0u) {
					break;
				}
				dropped = true;
				tries++;
				gpu_spin_us(10);
				gw(CP_RB_WPTR, ring_wptr);
				__asm__ volatile ("dsb sy" ::: "memory");
			}
			if (!dropped || (gmu_rd(GMU_AHB_FENCE_STATUS) & 1u) == 0u) {
				dropped = false;
				break;
			}
			if (win == 0u) {
				__atomic_fetch_add(&gpu_ifpc_wptr_slow, 1ull, __ATOMIC_RELAXED);
				gw(CP_RB_WPTR, ring_wptr);
				__asm__ volatile ("dsb sy" ::: "memory");
			}
		}
		if (tries != 0u) {
			__atomic_fetch_add(&gpu_ifpc_wptr_retries, 1ull, __ATOMIC_RELAXED);
		}
		if (dropped) {
			const uint64_t nf = __atomic_add_fetch(&gpu_ifpc_wptr_fails, 1ull, __ATOMIC_RELAXED);
			if (nf <= 8ull || (nf % 64ull) == 0ull) {
				printf("[BALDUR-A840]: IFPC fenced WPTR %u FAILED #%llu (fence_st=%08x ctrl=%08x pwr=%08x)\n",
				    ring_wptr, (unsigned long long)nf, gmu_rd(GMU_AHB_FENCE_STATUS),
				    gmu_rd(BALDUR_A840_GMU_AO_AHB_FENCE_CTRL), gmu_rd(BALDUR_A840_GMU_PWR_CLK_STATUS));
			}
		} else {
			gpu_ifpc_maybe_unmask_irq();
		}
	}
	{
		static uint32_t wptr_post_logs;
		if (!gpu_ready || wptr_post_logs < 32u) {
			if (gpu_ready) {
				wptr_post_logs++;
			}
			printf("[BALDUR-A840]: WPTR %u written%s (fence status %08x)\n", ring_wptr,
			    tries ? " after retries" : "", gmu_rd(GMU_AHB_FENCE_STATUS));
		}
	}
}

static bool
ring_idle(unsigned ms)
{
	uint32_t rptr = 0, st = 0;
	for (unsigned t = 0; t < ms * 10; t++) {
		rptr = gr(CP_RB_RPTR);
		st = gr(RBBM_STATUS_A8XX);
		if (rptr == ring_wptr && !(st & ~1u)) {
			break;
		}
		delay(100);
	}
	flush_dcache64((addr64_t)gpu_bufs[2].pa, 0x200, TRUE);
	const uint32_t *scratch = (const uint32_t *)gpu_bufs[2].va;
	printf("[BALDUR-A840]: rptr %u (copy %u, bv %u) wptr %u, rbbm_status %08x int %08x cx_busy %08x, "
	    "sqe status %08x cp int %08x\n", rptr, scratch[0x100 / 4], gr(CP_RB_RPTR_BV), ring_wptr, st,
	    gr(RBBM_INT_0_STATUS), gmu_rd(GMU_AO_GPU_CX_BUSY_STATUS), gr(CP_SQE_STATUS_PIPE),
	    gr(CP_INTERRUPT_STATUS_GLOBAL));
	return rptr == ring_wptr && !(st & ~1u);
}

static bool
gpu_level10(void)
{
	(void)gpu_map_regs_once();
	if (!gpu_regs) {
		printf("[BALDUR-A840]: GPU registers not mapped\n");
		return false;
	}
	bool ok = gpu_oob_hold_set(GPU_OOB_HOLD_BOOT, true);
	printf("[BALDUR-A840]: OOB GPU_SET %s, pwr_clk_status %08x\n", ok ? "acked" : "NOT ACKED",
	    gmu_rd(GMU_PWR_CLK_STATUS));
	if (!ok || (gmu_rd(GMU_PWR_CLK_STATUS) & 3)) {
		return false;
	}

	gpu_step("CP: hw_init registers, SQE start");
	gw(CP_APERTURE_CNTL_HOST, 0);
	gw(GBIF_HALT, 0);
	(void)gr(GBIF_HALT);
	gw(RBBM_GBIF_HALT, 0);
	(void)gr(RBBM_GBIF_HALT);
	gw(RBBM_SECVID_TSB_CNTL, 0);
	gw(RBBM_SECVID_TSB_TRUSTED_BASE, 0);
	gw(RBBM_SECVID_TSB_TRUSTED_BASE + 1, 0);
	gw(RBBM_SECVID_TSB_TRUSTED_SIZE, 0);
	static const uint32_t pipes[] = { 1, 2, 4, 5, 6, 7 };
	for (unsigned i = 0; i < sizeof(pipes) / sizeof(pipes[0]); i++) {
		gw(CP_APERTURE_CNTL_HOST, pipes[i] << 12);
		gw(CP_APRIV_CNTL_PIPE, pipes[i] == 1 ? 0x6f : 0x0f);
	}
	gw(CP_APERTURE_CNTL_HOST, 1u << 12);
	uint32_t apriv_br = gr(CP_APRIV_CNTL_PIPE);
	gw(CP_APERTURE_CNTL_HOST, 0);
	gw(CP_SQE_INSTR_BASE, (uint32_t)gpu_bufs[1].iova);
	gw(CP_SQE_INSTR_BASE + 1, 0);
	gw(CP_RB_BASE, (uint32_t)gpu_bufs[0].iova);
	gw(CP_RB_BASE + 1, 0);
	gw(CP_RB_CNTL, 0x20c);
	gw(CP_RB_RPTR_ADDR, (uint32_t)gpu_bufs[2].iova + 0x100);
	gw(CP_RB_RPTR_ADDR + 1, 0);
	gw(CP_RB_RPTR_ADDR_BV, (uint32_t)gpu_bufs[2].iova + 0x108);
	gw(CP_RB_RPTR_ADDR_BV + 1, 0);
	printf("[BALDUR-A840]: CP regs: gbif halt %08x/%08x apriv br %08x sqe base %08x rb base %08x cntl %08x "
	    "rptr addr %08x/%08x\n", gr(GBIF_HALT), gr(RBBM_GBIF_HALT), apriv_br, gr(CP_SQE_INSTR_BASE),
	    gr(CP_RB_BASE), gr(CP_RB_CNTL), gr(CP_RB_RPTR_ADDR), gr(CP_RB_RPTR_ADDR_BV));
	gw(CP_SQE_CNTL, 1);
	delay(1000);
	printf("[BALDUR-A840]: SQE started: sqe status %08x rbbm_status %08x cp int %08x pipe int %08x hw fault %08x\n",
	    gr(CP_SQE_STATUS_PIPE), gr(RBBM_STATUS_A8XX), gr(CP_INTERRUPT_STATUS_GLOBAL), gr(CP_INTERRUPT_STATUS_PIPE),
	    gr(CP_HW_FAULT_STATUS_PIPE));

	gpu_step("CP: CP_THREAD_CONTROL + CP_ME_INIT");
	ring_wptr = 0;
	ring_put(pkt7(0x17, 1));
	ring_put(0x08000000);
	ring_put(pkt7(0x48, 7));
	ring_put(0x0000014b);
	ring_put(0x00000003);
	ring_put(0x20000000);
	ring_put(0x00000002);
	ring_put((uint32_t)gpu_bufs[4].iova);
	ring_put(0);
	ring_put(0x80000000);
	printf("[BALDUR-A840]: ring %08x %08x %08x %08x ...\n", ((uint32_t *)gpu_bufs[0].va)[0],
	    ((uint32_t *)gpu_bufs[0].va)[1], ((uint32_t *)gpu_bufs[0].va)[2], ((uint32_t *)gpu_bufs[0].va)[3]);
	ring_kick();
	bool init = ring_idle(1000);
	printf("[BALDUR-A840]: CP_ME_INIT %s\n", init ? "DONE (CP idle at WPTR)" : "NOT DONE");

	if (init) {
		gpu_step("CP: CP_MEM_WRITE while secure");
		ring_put(pkt7(0x3d, 3));
		ring_put((uint32_t)gpu_bufs[2].iova);
		ring_put(0);
		ring_put(0xc0ffee00);
		ring_put(pkt7(0x12, 0));
		ring_kick();
		bool idle = ring_idle(1000);
		flush_dcache64((addr64_t)gpu_bufs[2].pa, 64, TRUE);
		printf("[BALDUR-A840]: CP_MEM_WRITE (secure) %s: scratch[0] = %08x\n",
		    idle ? "consumed" : "NOT consumed", ((const uint32_t *)gpu_bufs[2].va)[0]);
	}
	return init;
}

/* ---- level 11: zap shader, out of secure mode ------------------------------------------ */

#define GPU_ZAP_PAS       13u
#define GPU_ZAP_PA        0x9959a000ull
#define GPU_ZAP_SIZE      0x2000ull

static bool gpu_zap_ok;
static bool gpu_zap_missing;

struct a840_elf32_phdr {
	uint32_t p_type, p_offset, p_vaddr, p_paddr, p_filesz, p_memsz, p_flags, p_align;
};

static bool
a840_mdt_loadable(const struct a840_elf32_phdr *ph)
{
	uint32_t mdt_type = (ph->p_flags >> 24) & 7u;
	return ph->p_type == 1u && mdt_type != 2u && ph->p_memsz != 0;
}

static int
baldur_pas_load_auth_blob(const uint8_t *blob, uint64_t fsize, unsigned pas, uint64_t mem_pa,
    uint64_t win_size)
{
	uint32_t phoff = 0, phnum = 0;
	memcpy(&phoff, blob + 28, 4);
	phnum = (uint32_t)blob[44] | ((uint32_t)blob[45] << 8);
	if (memcmp(blob, "\177ELF", 4) || blob[4] != 1 || phnum < 2 || phnum > 128 ||
	    phoff + phnum * sizeof(struct a840_elf32_phdr) > fsize) {
		return EINVAL;
	}
	const struct a840_elf32_phdr *ph = (const struct a840_elf32_phdr *)(const void *)(blob + phoff);
	unsigned hash = 0;
	uint64_t min = ~0ull, max = 0;
	bool reloc = false;
	for (unsigned i = 0; i < phnum; i++) {
		if (!hash && i && ((ph[i].p_flags >> 24) & 7u) == 2u) {
			hash = i;
		}
		if (!a840_mdt_loadable(&ph[i])) {
			continue;
		}
		reloc |= (ph[i].p_flags & (1u << 27)) != 0;
		min = MIN(min, (uint64_t)ph[i].p_paddr);
		max = MAX(max, ((uint64_t)ph[i].p_paddr + ph[i].p_memsz + 0xfff) & ~0xfffull);
	}
	if (!hash || ph[0].p_type == 1u || min == ~0ull || max - min > win_size) {
		return EINVAL;
	}
	uint32_t ehdr_size = ph[0].p_filesz, hash_size = ph[hash].p_filesz;
	uint64_t md_size = ((uint64_t)ehdr_size + hash_size + 0xfff) & ~0xfffull;
	uint64_t md_pa = 0;
	vm_offset_t md = gpu_contig(md_size, &md_pa);
	if (!md) {
		return ENOMEM;
	}
	if ((uint64_t)ehdr_size > fsize || (uint64_t)ph[hash].p_offset + hash_size > fsize) {
		return EINVAL;
	}
	memcpy((void *)md, blob, ehdr_size);
	memcpy((void *)(md + ehdr_size), blob + ph[hash].p_offset, hash_size);
	flush_dcache64((addr64_t)md_pa, (unsigned)round_page((vm_size_t)md_size), TRUE);
	struct a840_scm_res r;
	printf("[BALDUR-A840]: ZAP ELF bytes %llu, load bytes %#llx, reserved bytes %#llx\n",
	    (unsigned long long)fsize, (unsigned long long)(max - min), (unsigned long long)win_size);
	a840_scm_smc(A840_SCM_FN(2, 1), A840_SCM_ARGS(2) | (A840_SCM_RW << 6), pas, md_pa, 0, 0, &r);
	printf("[BALDUR-A840]: ZAP PAS init_image a0=%#llx a1=%#llx\n",
	    (unsigned long long)r.a0, (unsigned long long)r.a1);
	if (r.a0 || r.a1) {
		return EIO;
	}
	if (reloc) {
		a840_scm_smc(A840_SCM_FN(2, 2), A840_SCM_ARGS(3), pas, mem_pa, max - min, 0, &r);
		printf("[BALDUR-A840]: ZAP PAS mem_setup a0=%#llx a1=%#llx\n",
		    (unsigned long long)r.a0, (unsigned long long)r.a1);
		if (r.a0 || r.a1) {
			return EIO;
		}
	}
	const uint64_t lead = mem_pa & (uint64_t)PAGE_MASK;
	const uint64_t map_base = mem_pa - lead;
	const vm_size_t map_sz = (vm_size_t)((lead + win_size + (uint64_t)PAGE_MASK) & ~(uint64_t)PAGE_MASK);
	/* Use Device/IO mapping when aligning down across a 4 KiB carveout boundary
	 * (e.g. GPU_ZAP_PA=0x9959A000 adjacent to ipa_gsi_region under VM16K) so
	 * the CPU never issues speculative reads into the preceding 4 KiB pages. */
	const unsigned int wimg = lead ? VM_WIMG_IO : VM_WIMG_WCOMB;
	vm_offset_t map_va = ml_io_map_unmappable((vm_offset_t)map_base, map_sz, wimg);
	if (!map_va) {
		return ENOMEM;
	}
	vm_offset_t mem = map_va + (vm_offset_t)lead;
	uint64_t reloc_base = reloc ? min : mem_pa;
	int err = 0;
	for (unsigned i = 0; i < phnum; i++) {
		if (!a840_mdt_loadable(&ph[i])) {
			continue;
		}
		uint64_t off = (uint64_t)ph[i].p_paddr - reloc_base;
		if ((int64_t)off < 0 || off + ph[i].p_memsz > win_size || ph[i].p_filesz > ph[i].p_memsz ||
		    (uint64_t)ph[i].p_offset + ph[i].p_filesz > fsize) {
			err = EINVAL;
			break;
		}
		if (ph[i].p_filesz) {
			if (lead) {
				volatile uint8_t *dst = (volatile uint8_t *)(mem + off);
				const uint8_t *src = blob + ph[i].p_offset;
				uint64_t n = ph[i].p_filesz, k = 0;
				while (k < n && ((((uintptr_t)(dst + k)) & 3u) || n - k < 4u)) {
					dst[k] = src[k];
					k++;
				}
				while (k + 4u <= n) {
					uint32_t w;
					memcpy(&w, src + k, sizeof(w));
					*(volatile uint32_t *)(dst + k) = w;
					k += 4u;
				}
				while (k < n) {
					dst[k] = src[k];
					k++;
				}
			} else {
				memcpy((void *)(mem + off), blob + ph[i].p_offset, ph[i].p_filesz);
			}
		}
		if (ph[i].p_memsz > ph[i].p_filesz) {
			const uint64_t zlen = ph[i].p_memsz - ph[i].p_filesz;
			if (lead) {
				volatile uint8_t *dst = (volatile uint8_t *)(mem + off + ph[i].p_filesz);
				uint64_t k = 0;
				while (k < zlen && ((((uintptr_t)(dst + k)) & 3u) || zlen - k < 4u)) {
					dst[k] = 0;
					k++;
				}
				while (k + 4u <= zlen) {
					*(volatile uint32_t *)(dst + k) = 0;
					k += 4u;
				}
				while (k < zlen) {
					dst[k] = 0;
					k++;
				}
			} else {
				bzero((void *)(mem + off + ph[i].p_filesz), zlen);
			}
		}
	}
	__asm__ volatile ("dsb sy" ::: "memory");
	ml_io_unmap(map_va, map_sz);
	if (err) {
		return err;
	}
	a840_scm_smc(A840_SCM_FN(2, 5), A840_SCM_ARGS(1), pas, 0, 0, 0, &r);
	printf("[BALDUR-A840]: ZAP PAS auth_and_reset a0=%#llx a1=%#llx\n",
	    (unsigned long long)r.a0, (unsigned long long)r.a1);
	return (r.a0 || r.a1) ? EIO : 0;
}

static int
baldur_pas_load_auth(const char *file, unsigned pas, uint64_t mem_pa, uint64_t win_size)
{
	uint64_t fsize = 0;
	uint8_t *blob = gpu_fw_file(file, &fsize);
	if (!blob || fsize < 52u || fsize > 0x10000u) {
		if (blob) {
			kfree_data(blob, (vm_size_t)fsize);
		}
		gpu_zap_missing = true;
		return ENOENT;
	}
	int rc = baldur_pas_load_auth_blob(blob, fsize, pas, mem_pa, win_size);
	kfree_data(blob, (vm_size_t)fsize);
	return rc;
}

static bool
gpu_level11(void)
{
	if (!gpu_oob_hold_set(GPU_OOB_HOLD_BOOT, true)) {
		printf("[BALDUR-A840]: OOB GPU_SET NOT ACKED\n");
		return false;
	}
	gpu_step("zap shader: PAS 13 load and auth");
	int err = baldur_pas_load_auth("gen80200_zap.mbn", GPU_ZAP_PAS, GPU_ZAP_PA, GPU_ZAP_SIZE);
	printf("[BALDUR-A840]: zap shader (PAS %u at %#llx) -> %d\n", GPU_ZAP_PAS,
	    (unsigned long long)GPU_ZAP_PA, err);
	bool secure_off = false, wrote = false;
	if (!err) {
		gpu_step("CP: CP_SET_SECURE_MODE 0, CP_MEM_WRITE");
		ring_put(pkt7(0x66, 1));
		ring_put(0);
		ring_kick();
		secure_off = ring_idle(1000);
		printf("[BALDUR-A840]: CP_SET_SECURE_MODE 0 %s\n", secure_off ? "consumed" : "NOT consumed");
		if (secure_off) {
			ring_put(pkt7(0x3d, 3));
			ring_put((uint32_t)gpu_bufs[2].iova + 4);
			ring_put(0);
			ring_put(0x5ec0ff00);
			ring_put(pkt7(0x12, 0));
			ring_kick();
			bool idle = ring_idle(1000);
			flush_dcache64((addr64_t)gpu_bufs[2].pa, 64, TRUE);
			uint32_t v = ((const uint32_t *)gpu_bufs[2].va)[1];
			wrote = idle && v == 0x5ec0ff00;
			printf("[BALDUR-A840]: CP_MEM_WRITE (non-secure) %s: scratch[1] = %08x\n",
			    idle ? "consumed" : "NOT consumed", v);
		}
	}
	gpu_zap_ok = secure_off && wrote;
	return gpu_zap_ok;
}

/* ---- level 12: an indirect buffer ------------------------------------------------------ */

#define CP_IB1_BASE_PIPE          0x900u
#define CP_IB1_REM_SIZE_PIPE      0x902u
#define CP_IB1_INIT_SIZE_PIPE     0x903u
#define CP_IB2_BASE_PIPE          0x904u
#define CP_IB2_REM_SIZE_PIPE      0x906u
#define CP_IB2_INIT_SIZE_PIPE     0x907u
#define CP_IB3_BASE_PIPE          0x908u

static bool
gpu_level12(void)
{
	if (!gpu_oob_hold_set(GPU_OOB_HOLD_BOOT, true)) {
		printf("[BALDUR-A840]: OOB GPU_SET NOT ACKED\n");
		return false;
	}
	gpu_step("CP: CP_INDIRECT_BUFFER with a CP_MEM_WRITE inside");
	uint32_t *ib = (uint32_t *)gpu_bufs[3].va;
	ib[0] = pkt7(0x3d, 3);
	ib[1] = (uint32_t)gpu_bufs[2].iova + 8;
	ib[2] = 0;
	ib[3] = 0x1b000012;
	clean_dcache64((addr64_t)gpu_bufs[3].pa, 64, TRUE);
	ring_put(pkt7(0x3f, 3));
	ring_put((uint32_t)gpu_bufs[3].iova);
	ring_put(0);
	ring_put(4);
	ring_put(pkt7(0x12, 0));
	ring_kick();
	bool idle = ring_idle(1000);
	flush_dcache64((addr64_t)gpu_bufs[2].pa, 64, TRUE);
	uint32_t v = ((const uint32_t *)gpu_bufs[2].va)[2];
	printf("[BALDUR-A840]: CP_INDIRECT_BUFFER %s: scratch[2] = %08x\n", idle ? "consumed" : "NOT consumed", v);
	for (uint32_t pipe = 1; pipe <= 2; pipe++) {
		gw(CP_APERTURE_CNTL_HOST, pipe << 12);
		printf("[BALDUR-A840]: %s IB1 base %08x%08x rem %08x init %08x\n", pipe == 1 ? "BR" : "BV",
		    gr(CP_IB1_BASE_PIPE + 1), gr(CP_IB1_BASE_PIPE), gr(CP_IB1_REM_SIZE_PIPE),
		    gr(CP_IB1_INIT_SIZE_PIPE));
	}
	gw(CP_APERTURE_CNTL_HOST, 0);
	return idle && v == 0x1b000012;
}

/* ---- level 13: buffer pool, later GPU mappings, a framed submission -------------------- */

static bool smmu_map_pages(struct smmu_ctx *c, uint64_t iova, uint64_t pa, const uint64_t *pages,
    uint64_t bytes, unsigned perm);
static bool smmu_unmap(struct smmu_ctx *c, uint64_t iova, uint64_t bytes);

#define SMMU_TLBI_PAGES   512u
#define SMMU_CB_TLBIASID  0x610u
#define SMMU_CB_TLBIVAL   0x620u
#define SMMU_CB_TLBSYNC   0x7f0u
#define SMMU_CB_TLBSTATUS 0x7f4u
#define SMMU_CB_RESUME    0x008u
#define SMMU_FSR_SS       (1u << 30)

static void
smmu_clean_run(uint64_t lo, uint64_t hi)
{
	if (hi > lo) {
		clean_dcache64((addr64_t)lo, (unsigned)(hi - lo), TRUE);
	}
}

static int smmu_legacy = -1;

static bool
smmu_legacy_on(void)
{
	if (smmu_legacy < 0) {
		int v = 0;
		(void)PE_parse_boot_argn("baldur-a840-smmu-legacy", &v, sizeof(v));
		smmu_legacy = v != 0;
		printf("[BALDUR-A840]: SMMU TLB maintenance %s\n",
		    smmu_legacy ? "legacy TLBIALL" : "Linux arm-smmu");
	}
	return smmu_legacy != 0;
}

static bool
smmu_tlb_legacy(struct smmu_ctx *c)
{
	ArmSmmu4KProgramResult r;
	ArmSmmu4KStatus st = ArmSmmu4KInvalidateAllOwnedContext(&smmu_io, c->bank, &c->ctx, 1000, &r);
	if (st != ArmSmmu4KSuccess) {
		printf("[BALDUR-A840]: TLB invalidate for bank %u: status %d\n", c->bank, st);
	}
	return st == ArmSmmu4KSuccess;
}

static uint64_t
smmu_tlb_budget_ticks(void)
{
	static uint64_t cached = 0;
	if (!cached) {
		uint32_t us = 10000u; /* 10 ms default time budget */
		(void)PE_parse_boot_argn("baldur-a840-tlb-budget-us", &us, sizeof(us));
		if (us < 500u) us = 500u;
		if (us > 100000u) us = 100000u;
		nanoseconds_to_absolutetime((uint64_t)us * 1000ull, &cached);
	}
	return cached;
}

static bool
smmu_tlb_sync_wait(struct smmu_ctx *c, uint64_t pages, uint64_t iova, bool by_asid)
{
	(void)smmu_io.barrier(smmu_io.cookie);
	(void)smmu_io.write32(smmu_io.cookie, c->cb + SMMU_CB_TLBSYNC, UINT32_MAX);
	(void)smmu_io.barrier(smmu_io.cookie);
	for (unsigned i = 0; i < 10u; i++) {
		uint32_t status = 1;
		if (smmu_io.read32(smmu_io.cookie, c->cb + SMMU_CB_TLBSTATUS, &status) == 0 && !(status & 1u)) {
			(void)smmu_io.barrier(smmu_io.cookie);
			return true;
		}
	}
	const uint64_t start = mach_absolute_time();
	const uint64_t budget = smmu_tlb_budget_ticks();
	uint32_t backoff_us = 1u;
	while (mach_absolute_time() - start < budget) {
		delay(backoff_us);
		uint32_t status = 1;
		if (smmu_io.read32(smmu_io.cookie, c->cb + SMMU_CB_TLBSTATUS, &status) == 0 && !(status & 1u)) {
			(void)smmu_io.barrier(smmu_io.cookie);
			return true;
		}
		if (backoff_us < 512u) backoff_us <<= 1;
	}
	printf("[BALDUR-A840]: TLB sync (%s) for bank %u (ASID %u) timed out (%llu pages at %#llx)\n",
	    by_asid ? "ASID" : "IVAL", c->bank, c->ctx.asid,
	    (unsigned long long)pages, (unsigned long long)iova);
	return false;
}

static bool
smmu_tlb_inv(struct smmu_ctx *c, uint64_t iova, uint64_t bytes)
{
	const uint64_t pages = bytes >> 12;
	if (smmu_legacy_on()) {
		return smmu_tlb_legacy(c);
	}
	if (pages > SMMU_TLBI_PAGES) {
		(void)smmu_io.barrier(smmu_io.cookie);
		(void)smmu_io.write32(smmu_io.cookie, c->cb + SMMU_CB_TLBIASID, c->ctx.asid);
		return smmu_tlb_sync_wait(c, pages, iova, true);
	}
	const uint64_t asid = (uint64_t)c->ctx.asid << 48;
	for (uint64_t p = 0; p < pages; p++) {
		(void)smmu_io.write64(smmu_io.cookie, c->cb + SMMU_CB_TLBIVAL, asid | ((iova >> 12) + p));
	}
	return smmu_tlb_sync_wait(c, pages, iova, false);
}

/* Runtime maps are serialized by gpu_lock. Each slab is separately wired,
 * zeroed and cache-cleaned by gpu_contig before any parent PTE can refer to
 * it. Neither the original root nor the GMU context is relocated or grown. */
static struct {
	uint64_t pa;
	vm_offset_t va;
} gpu_table_slabs[GPU_SLAB_COUNT];

static uint64_t *
smmu_table_ptr(const struct smmu_ctx *c, uint64_t pa)
{
	uint64_t off = pa - c->tables.root_physical;
	if (off < (uint64_t)c->initial_pages * 0x1000) {
		return (uint64_t *)(c->tva + off);
	}
	if (c == &gpu_smmu && c->tpages > GPU_TABLE_PAGES) {
		unsigned n = (c->tpages - GPU_TABLE_PAGES + GPU_SLAB_PAGES - 1u) / GPU_SLAB_PAGES;
		while (n) {
			--n;
			off = pa - gpu_table_slabs[n].pa;
			if (off < GPU_SLAB_PAGES * 0x1000ull) {
				return (uint64_t *)(gpu_table_slabs[n].va + off);
			}
		}
	}
	return NULL;
}

static uint64_t
smmu_next_table(struct smmu_ctx *c)
{
	if (c->tnext < c->initial_pages) {
		return c->tables.root_physical + 0x1000ull * c->tnext++;
	}
	if (c != &gpu_smmu || c->initial_pages != GPU_TABLE_PAGES || c->tnext >= GPU_TABLE_LIMIT) {
		return 0;
	}
	const unsigned page = c->tnext - GPU_TABLE_PAGES, slab = page / GPU_SLAB_PAGES;
	if (c->tnext == c->tpages) {
		uint64_t pa = 0;
		vm_offset_t va = gpu_contig(GPU_SLAB_PAGES * 0x1000ull, &pa);
		if (!va) return 0;
		gpu_table_slabs[slab].pa = pa;
		gpu_table_slabs[slab].va = va;
		c->tpages += GPU_SLAB_PAGES;
		if (c->tpages > GPU_TABLE_LIMIT) c->tpages = GPU_TABLE_LIMIT;
		printf("[BALDUR-A840]: SMMU tables grew to %u pages (used %u)\n", c->tpages, c->tnext);
	}
	c->tnext++;
	return gpu_table_slabs[slab].pa + 0x1000ull * (page % GPU_SLAB_PAGES);
}

static bool
smmu_map(struct smmu_ctx *c, uint64_t iova, uint64_t pa, uint64_t bytes, unsigned perm)
{
	return smmu_map_pages(c, iova, pa, NULL, bytes, perm);
}

static bool
smmu_map_pages(struct smmu_ctx *c, uint64_t iova, uint64_t pa, const uint64_t *pages, uint64_t bytes,
    unsigned perm)
{
	uint64_t table_pa = c->tables.root_physical, attr = (1u << 11) | (1u << 10) | 3 | (2u << 8);
	c->table_oom = false;
	unsigned in = c->tcfg.input_bits, start = c->tables.start_level;
	if (((iova | pa | bytes) & 0xfff) || !bytes || iova >= (1ull << in) ||
	    bytes > (1ull << in) - iova || !(perm & ArmSmmu4KRead)) {
		return false;
	}
	if (!(perm & ArmSmmu4KExecute)) {
		attr |= 3ull << 53;
	}
	attr |= 1u << 6;
	if (!(perm & ArmSmmu4KWrite)) {
		attr |= 1u << 7;
	}
	uint64_t *t = NULL, block = UINT64_MAX;
	uint64_t run = 0, run_end = 0;
	for (uint64_t off = 0; off < bytes; off += 0x1000) {
		uint64_t va = iova + off, page = pages ? pages[off >> 12] : pa + off;
		bool ok = (page & 0xfff) == 0;
		if (ok && (va >> 21) != block) {
			t = (uint64_t *)c->tva;
			table_pa = c->tables.root_physical;
			for (unsigned level = start; level < 3 && ok; level++) {
				unsigned shift = 39 - 9 * level, width = level == start ? in - shift : 9;
				uint64_t *e = &t[(va >> shift) & ((1u << width) - 1)];
				if (!*e) {
					uint64_t child = smmu_next_table(c);
					if (!child) {
						c->table_oom = true;
						c->table_failures++;
						ok = false;
						break;
					}
					*e = child | 3;
					clean_dcache64((addr64_t)(table_pa + (e - t) * 8), 8, TRUE);
				}
				table_pa = *e & 0xfffffffff000ull;
				t = smmu_table_ptr(c, table_pa);
				if (!t) ok = false;
			}
			block = ok ? va >> 21 : UINT64_MAX;
		}
		uint64_t *leaf = ok ? &t[(va >> 12) & 511] : NULL;
		if (leaf && *leaf) {
			printf("[BALDUR-A840]: iova %#llx already mapped (%#llx)\n",
			    (unsigned long long)va, (unsigned long long)*leaf);
			ok = false;
		}
		if (!ok) {
			smmu_clean_run(run, run_end);
			if (off) {
				smmu_unmap(c, iova, off);
			}
			return false;
		}
		*leaf = page | attr;
		const uint64_t lpa = table_pa + (leaf - t) * 8;
		if (lpa != run_end || (lpa & 0xfff) == 0) {
			smmu_clean_run(run, run_end);
			run = lpa;
		}
		run_end = lpa + 8;
	}
	smmu_clean_run(run, run_end);
	__asm__ volatile ("dsb sy" ::: "memory");
	return !smmu_legacy_on() || smmu_tlb_legacy(c);
}

#define GPU_POOL_MIN      (64ull << 20)
static vm_offset_t gpu_pool_va;
static uint64_t gpu_pool_pa, gpu_pool_bytes;
static bool gpu_pool_carved;
#ifndef BALDUR_GPU_MAX_BOS
#define BALDUR_GPU_MAX_BOS 16384u
#endif
#define GPU_MAX_BOS       BALDUR_GPU_MAX_BOS
/* The permanent bring-up block is a prefix. Each live or preparing BO
 * can split the remaining free space at most once. */
#define GPU_POOL_EXTENTS  (GPU_MAX_BOS + 1u)
static uint64_t gpu_ext_off[GPU_POOL_EXTENTS], gpu_ext_len[GPU_POOL_EXTENTS];
static unsigned gpu_next;

static void
gpu_pool_sync(uint64_t off, uint64_t len, bool inval)
{
	if (gpu_pool_carved) {
		__asm__ volatile ("dsb sy" ::: "memory");
	} else if (inval) {
		flush_dcache64((addr64_t)(gpu_pool_pa + off), (unsigned)len, TRUE);
	} else {
		clean_dcache64((addr64_t)(gpu_pool_pa + off), (unsigned)len, TRUE);
	}
}

#define GPU_POOL_WINDOW   (4ull << 20)
static vm_offset_t
gpu_pool_map(uint64_t off, uint64_t len)
{
	if (!gpu_pool_carved) {
		return gpu_pool_va + (vm_offset_t)off;
	}
	uint64_t lead = (gpu_pool_pa + off) & (uint64_t)PAGE_MASK;
	vm_offset_t va = ml_io_map_unmappable((vm_offset_t)(gpu_pool_pa + off - lead),
	    (vm_size_t)((lead + len + (uint64_t)PAGE_MASK) & ~(uint64_t)PAGE_MASK), VM_WIMG_WCOMB);
	return va ? va + (vm_offset_t)lead : 0;
}

static void
gpu_pool_unmap(vm_offset_t va, uint64_t off, uint64_t len)
{
	if (gpu_pool_carved && va) {
		uint64_t lead = (gpu_pool_pa + off) & (uint64_t)PAGE_MASK;
		ml_io_unmap(va - (vm_offset_t)lead,
		    (vm_size_t)((lead + len + (uint64_t)PAGE_MASK) & ~(uint64_t)PAGE_MASK));
	}
}

static bool
gpu_pool_zero(uint64_t off, uint64_t len)
{
	for (uint64_t at = 0; at < len; at += GPU_POOL_WINDOW) {
		uint64_t n = MIN(GPU_POOL_WINDOW, len - at);
		vm_offset_t va = gpu_pool_map(off + at, n);
		if (!va) {
			if (at) {
				gpu_pool_sync(off, at, true);
			}
			return false;
		}
		bzero((void *)va, (size_t)n);
		gpu_pool_unmap(va, off + at, n);
	}
	gpu_pool_sync(off, len, true);
	return true;
}

static void
gpu_pool_ready(uint64_t bytes)
{
	gpu_pool_bytes = bytes;
	gpu_ext_off[0] = 0;
	gpu_ext_len[0] = bytes;
	gpu_next = 1;
	printf("[BALDUR-A840]: buffer pool at pa %#llx, %llu MiB%s\n",
	    (unsigned long long)gpu_pool_pa, (unsigned long long)(bytes >> 20),
	    gpu_pool_carved ? " (carved, write-combined)" : "");
}

void
baldur_a840_pool_reserve(void)
{
	static int attempted = 0;
	if (__atomic_exchange_n(&attempted, 1, __ATOMIC_ACQ_REL)) {
		return;
	}
	DTEntry chosen;
	const uint64_t *carve;
	unsigned int size;
	if (SecureDTLookupEntry(NULL, "/chosen", &chosen) == kSuccess &&
	    SecureDTGetProperty(chosen, "baldur-gpu-pool", (void const **)&carve, &size) == kSuccess &&
	    size == 16 && carve[1]) {
		gpu_pool_pa = carve[0];
		gpu_pool_carved = true;
		gpu_pool_ready(carve[1]);
		return;
	}
	uint32_t pool_mb = 1024u;
	(void)PE_parse_boot_argn("baldur-a840-pool-mb", &pool_mb, sizeof(pool_mb));
	if (pool_mb < 16u) pool_mb = 16u;
	if (pool_mb > 1536u) pool_mb = 1536u;
	const uint64_t want_max = (uint64_t)pool_mb << 20;
	const uint64_t want_min = MIN(want_max, GPU_POOL_MIN);
	for (uint64_t want = want_max; want >= want_min; want /= 2) {
		uint64_t t0 = mach_absolute_time(), ns;
		gpu_pool_va = gpu_contig(want, &gpu_pool_pa);
		absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns);
		printf("[BALDUR-A840]: buffer pool %llu MiB: %s (%llu ms)\n",
		    (unsigned long long)(want >> 20), gpu_pool_va ? "reserved" : "refused",
		    (unsigned long long)(ns / 1000000));
		if (gpu_pool_va) {
			gpu_pool_ready(want);
			return;
		}
	}
}

static uint64_t
gpu_pool_alloc(uint64_t bytes, uint64_t align)
{
	unsigned best = GPU_POOL_EXTENTS;
	uint64_t best_at = 0;
	for (unsigned i = 0; i < gpu_next; i++) {
		uint64_t at = ((gpu_pool_pa + gpu_ext_off[i] + align - 1) & ~(align - 1)) - gpu_pool_pa;
		if (at + bytes <= gpu_ext_off[i] + gpu_ext_len[i] &&
		    (best == GPU_POOL_EXTENTS || gpu_ext_len[i] < gpu_ext_len[best])) {
			best = i;
			best_at = at;
		}
	}
	if (best == GPU_POOL_EXTENTS) {
		return ~0ull;
	}
	uint64_t off = gpu_ext_off[best], end = off + gpu_ext_len[best];
	bool front = best_at > off, back = best_at + bytes < end;
	if (front && back && gpu_next == GPU_POOL_EXTENTS) {
		return ~0ull;
	}
	if (front) {
		gpu_ext_len[best] = best_at - off;
	}
	if (back) {
		unsigned at = front ? best + 1 : best;
		if (front) {
			memmove(&gpu_ext_off[at + 1], &gpu_ext_off[at], (gpu_next - at) * sizeof(uint64_t));
			memmove(&gpu_ext_len[at + 1], &gpu_ext_len[at], (gpu_next - at) * sizeof(uint64_t));
			gpu_next++;
		}
		gpu_ext_off[at] = best_at + bytes;
		gpu_ext_len[at] = end - (best_at + bytes);
	}
	if (!front && !back) {
		memmove(&gpu_ext_off[best], &gpu_ext_off[best + 1], (gpu_next - best - 1) * sizeof(uint64_t));
		memmove(&gpu_ext_len[best], &gpu_ext_len[best + 1], (gpu_next - best - 1) * sizeof(uint64_t));
		gpu_next--;
	}
	return best_at;
}

static void
gpu_pool_free(uint64_t off, uint64_t bytes)
{
	unsigned i = 0;
	while (i < gpu_next && gpu_ext_off[i] < off) {
		i++;
	}
	bool prev = i > 0 && gpu_ext_off[i - 1] + gpu_ext_len[i - 1] == off;
	bool next = i < gpu_next && off + bytes == gpu_ext_off[i];
	if (prev && next) {
		gpu_ext_len[i - 1] += bytes + gpu_ext_len[i];
		memmove(&gpu_ext_off[i], &gpu_ext_off[i + 1], (gpu_next - i - 1) * sizeof(uint64_t));
		memmove(&gpu_ext_len[i], &gpu_ext_len[i + 1], (gpu_next - i - 1) * sizeof(uint64_t));
		gpu_next--;
	} else if (prev) {
		gpu_ext_len[i - 1] += bytes;
	} else if (next) {
		gpu_ext_off[i] = off;
		gpu_ext_len[i] += bytes;
	} else if (gpu_next < GPU_POOL_EXTENTS) {
		memmove(&gpu_ext_off[i + 1], &gpu_ext_off[i], (gpu_next - i) * sizeof(uint64_t));
		memmove(&gpu_ext_len[i + 1], &gpu_ext_len[i], (gpu_next - i) * sizeof(uint64_t));
		gpu_ext_off[i] = off;
		gpu_ext_len[i] = bytes;
		gpu_next++;
	} else {
		printf("[BALDUR-A840]: pool extent list full: %#llx bytes at %#llx lost\n",
		    (unsigned long long)bytes, (unsigned long long)off);
	}
}

static vm_offset_t
gpu_pool_take(uint64_t bytes, uint64_t *pa)
{
	const uint64_t alloc_bytes = (bytes + (uint64_t)PAGE_MASK) & ~(uint64_t)PAGE_MASK;
	uint64_t off = gpu_pool_alloc(alloc_bytes, (uint64_t)PAGE_SIZE);
	if (off == ~0ull) {
		return 0;
	}
	*pa = gpu_pool_pa + off;
	return gpu_pool_map(off, bytes);
}

static uint32_t
pkt4(uint32_t reg, uint32_t cnt)
{
	return 0x40000000u | cnt | (pm4_parity(cnt) << 7) | ((reg & 0x3ffffu) << 8) | (pm4_parity(reg) << 27);
}

#define RBBM_PERFCTR_SRAM_INIT_CMD        0x449u
#define RBBM_SLICE_PERFCTR_SRAM_INIT_CMD  0x5e8u
#define RBBM_PERFCTR_SRAM_INIT_STATUS     0x19fu
#define RBBM_PERFCTR_FLUSH_HOST_CMD       0x44cu
#define RBBM_SLICE_PERFCTR_FLUSH_HOST_CMD 0x5ebu
#define RBBM_PERFCTR_FLUSH_HOST_STATUS    0x1a1u
#define CP_SCRATCH_GLOBAL2                0x82cu
#define MEMPTRS_OFF                       0x100u

static uint32_t gpu_seqno;

#define GPU_HIST 16u
#define GPU_HIST_IBS 64u
/* tb-wr only. The posted vote is a request, not a measured clock. */
static uint32_t gpu_post_mhz;
struct gpu_post {
	uint64_t at, gap;
	uint32_t mhz, end;
	/* First observed rotation offer behind this submission. Tags are
	 * diagnostic only, never used to bypass fences or retire surfaces. */
	uint32_t offer, writer, tail;
	bool reset;
};
struct gpu_hist {
	uint32_t seq, thread, n, first, dw0, dwn;
	int client;
	uint64_t ib0, ibn;
	uint32_t nibs;
	uint64_t ibs[GPU_HIST_IBS];
	uint32_t dws[GPU_HIST_IBS];
	struct gpu_post post;
};
static struct gpu_hist gpu_hist[GPU_HIST];

static void
ring_put_n(uint32_t op, const uint32_t *p, uint32_t n)
{
	ring_put(pkt7(op, n));
	for (uint32_t i = 0; i < n; i++) {
		ring_put(p[i]);
	}
}

static uint32_t
gpu_submit(const uint64_t *ib, const uint32_t *dwords, unsigned n, uint32_t thread, bool reset)
{
	const uint64_t mem = gpu_bufs[2].iova + MEMPTRS_OFF, fence = mem + 4, bv = mem + 12;
	const uint32_t seq = ++gpu_seqno;
	uint32_t v;
	v = 0x80000001u; ring_put_n(0x17, &v, 1);
	if (reset) {
		const uint32_t wait[4] = { 0, (uint32_t)fence, (uint32_t)(fence >> 32), seq - 1 };
		ring_put_n(0x14, wait, 4);
		v = 0x80000003u; ring_put_n(0x17, &v, 1);
		v = 0xf; ring_put_n(0x1f, &v, 1);
		v = 0x80000003u; ring_put_n(0x17, &v, 1);
		v = 0x26; ring_put_n(0x46, &v, 1);
		v = 0x80000001u; ring_put_n(0x17, &v, 1);
		static int sram_ctxsw = -1;
		static bool sram_inited = false;
		if (sram_ctxsw < 0) {
			sram_ctxsw = 0;
			(void)PE_parse_boot_argn("baldur-a840-sram-ctxsw", &sram_ctxsw, sizeof(sram_ctxsw));
		}
		if (!sram_inited || sram_ctxsw != 0) {
			ring_put(pkt4(RBBM_PERFCTR_SRAM_INIT_CMD, 1));
			ring_put(1);
			ring_put(pkt4(RBBM_SLICE_PERFCTR_SRAM_INIT_CMD, 1));
			ring_put(1);
			v = 0x31; ring_put_n(0x46, &v, 1);
			const uint32_t sram[6] = { 3, RBBM_PERFCTR_SRAM_INIT_STATUS, 0, 1, 1, 0 };
			ring_put_n(0x3c, sram, 6);
			sram_inited = true;
		}
	}
	v = 0x32; ring_put_n(0x46, &v, 1);
	v = 0x33; ring_put_n(0x46, &v, 1);
	ring_put_n(0x26, NULL, 0);
	ring_put_n(0x17, &thread, 1);
	v = 0x101; ring_put_n(0x65, &v, 1);
	for (unsigned i = 0; i < n; i++) {
		const uint32_t ibp[3] = { (uint32_t)ib[i], (uint32_t)(ib[i] >> 32), dwords[i] };
		ring_put_n(0x3f, ibp, 3);
	}
	ring_put(pkt4(CP_SCRATCH_GLOBAL2, 1));
	ring_put(seq);
	v = 1; ring_put_n(0x17, &v, 1);
	v = 0x18; ring_put_n(0x46, &v, 1);
	v = 0x19; ring_put_n(0x46, &v, 1);
	v = 2; ring_put_n(0x17, &v, 1);
	const uint32_t bvw[4] = { 0x31u | (1u << 27), (uint32_t)bv, (uint32_t)(bv >> 32), seq };
	ring_put_n(0x46, bvw, 4);
	v = 1; ring_put_n(0x17, &v, 1);
	const uint32_t bvwait[4] = { 0, (uint32_t)bv, (uint32_t)(bv >> 32), seq };
	ring_put_n(0x14, bvwait, 4);
	const uint32_t fw[4] = { 0x31u | (1u << 27) | (1u << 31), (uint32_t)fence, (uint32_t)(fence >> 32), seq };
	ring_put_n(0x46, fw, 4);
	v = 3; ring_put_n(0x17, &v, 1);
	v = 0x100; ring_put_n(0x65, &v, 1);
	ring_kick();
	return seq;
}

static bool
gpu_wait_fence(uint32_t seq, unsigned ms)
{
	const volatile uint32_t *mem = (const volatile uint32_t *)(gpu_bufs[2].va + MEMPTRS_OFF);
	uint32_t f = 0;
	for (unsigned t = 0; t < ms * 10; t++) {
		flush_dcache64((addr64_t)gpu_bufs[2].pa + MEMPTRS_OFF, 16, TRUE);
		f = mem[1];
		if ((int32_t)(f - seq) >= 0) {
			break;
		}
		delay(100);
	}
	bool ok = (int32_t)(f - seq) >= 0;
	printf("[BALDUR-A840]: fence %u %s: ring timestamp %u, bv timestamp %u, scratch_global2 %u\n", seq,
	    ok ? "reached" : "NOT reached", f, mem[3], gr(CP_SCRATCH_GLOBAL2));
	(void)ring_idle(10);
	return ok;
}

#define GPU_TEST_IOVA     0x1f000000ull

static bool
gpu_level13(void)
{
	if (!gpu_pool_bytes) {
		printf("[BALDUR-A840]: no buffer pool\n");
		return false;
	}
	uint64_t bo_pa;
	vm_offset_t bo = gpu_pool_take(0x10000, &bo_pa);
	gpu_step("SMMU: map a pool buffer at 0x1f000000");
	if (!bo || !smmu_map(&gpu_smmu, GPU_TEST_IOVA, bo_pa, 0x10000, ArmSmmu4KRead | ArmSmmu4KWrite)) {
		printf("[BALDUR-A840]: test buffer not mapped\n");
		return false;
	}
	printf("[BALDUR-A840]: test buffer pa %#llx at iova %#llx; table pages used %u of %u\n",
	    (unsigned long long)bo_pa, (unsigned long long)GPU_TEST_IOVA, gpu_smmu.tnext, gpu_smmu.tpages);

	if (!gpu_oob_hold_set(GPU_OOB_HOLD_BOOT, true)) {
		printf("[BALDUR-A840]: OOB GPU_SET NOT ACKED\n");
		return false;
	}
	static const uint32_t threads[2] = { 1, 3 };
	bool all = true;
	for (unsigned k = 0; k < 2 && all; k++) {
		uint32_t *ib = (uint32_t *)(bo + 0x100 * k);
		const uint64_t target = GPU_TEST_IOVA + 0x8000 + 4 * k;
		ib[0] = pkt7(0x3d, 3);
		ib[1] = (uint32_t)target;
		ib[2] = (uint32_t)(target >> 32);
		ib[3] = 0x13130000u + k;
		gpu_pool_sync(bo_pa - gpu_pool_pa + 0x100 * k, 16, false);
		char what[64];
		snprintf(what, sizeof(what), "CP: framed submission %u (IB on %s)", k + 1, k ? "BOTH" : "BR");
		gpu_step(what);
		const uint64_t ibva = GPU_TEST_IOVA + 0x100 * k;
		const uint32_t ibdw = 4;
		uint32_t seq = gpu_submit(&ibva, &ibdw, 1, threads[k], k == 0);
		bool f = gpu_wait_fence(seq, 1000);
		gpu_pool_sync(bo_pa - gpu_pool_pa + 0x8000, 64, true);
		uint32_t w = ((const volatile uint32_t *)(bo + 0x8000))[k];
		printf("[BALDUR-A840]: submission %u: buffer word %u = %08x (want %08x)\n", seq, k, w, 0x13130000u + k);
		all = f && w == 0x13130000u + k;
	}
	return all;
}

/* ---- level 14: buffer objects and submissions for the user client ---------------------- */

LCK_MTX_DECLARE(gpu_lock, &gpu_lck_grp);

#define GPU_WIDE_CLIENTS  15u
#define GPU_R8_CLIENTS    32u
#define GPU_MAX_CLIENTS   48u
#define GPU_MAX_IBS       160u
struct gpu_bo {
	bool used, preparing, freeing; /* Preparing/freeing slots are hidden from gpu_bo_get(). */
	int client;
	uint32_t gen, perm, leases, map_pins;
	uint64_t off, bytes, pool_bytes, iova;
	uint64_t *pages;
	void *ref;
	bool readonly;
	bool scanout; /* Presenter device memory, never wired or CPU cache-maintained. */
	bool owned_paged; /* Kernel-owned non-contiguous BO allocated after pool exhaustion. */
	uint32_t meta_len;
	char meta[64];
	uint32_t map_seq;
};
static struct gpu_bo gpu_bos[GPU_MAX_BOS];
static uint64_t gpu_paged_allocs, gpu_paged_bytes, gpu_paged_fail;
static uint32_t gpu_paged_live;

struct gpu_bo_deferred_free {
	uint64_t *pages;
	void     *ref;
	uint64_t  bytes;
	bool      scanout;
};

static void
gpu_bo_finish_deferred(const struct gpu_bo_deferred_free *df)
{
	if (!df) return;
	if (df->pages) {
		baldur_a840_io_free_data(df->pages, (uint32_t)(df->bytes >> 12) * sizeof(uint64_t));
		baldur_a840_release_ref(df->ref, df->scanout);
	}
}

static void
gpu_bo_release_detach(struct gpu_bo *b, struct gpu_bo_deferred_free *df)
{
	if (df) *df = (struct gpu_bo_deferred_free){ 0 };
	bool tlb_ok = true;
	if (b->iova) {
		tlb_ok = smmu_unmap(&gpu_smmu, b->iova, b->bytes);
	}
	if (!tlb_ok) {
		/* Never return pages to XNU VM or pool when SMMU TLBSYNC timed out:
		 * stale GPU TLB DMA would corrupt newly reallocated physical pages. */
		const uint64_t q = __atomic_add_fetch(&gpu_stat_tlb_quarantined, 1ull, __ATOMIC_RELAXED);
		printf("[BALDUR-A840] QUARANTINE #%llu: retaining %llu bytes (iova=%#llx import=%u paged=%u) after TLB sync timeout\n",
		    (unsigned long long)q, (unsigned long long)b->bytes, (unsigned long long)b->iova,
		    (b->pages && !b->owned_paged) ? 1u : 0u, b->owned_paged ? 1u : 0u);
		if (b->owned_paged) {
			if (gpu_paged_live) gpu_paged_live--;
			gpu_paged_bytes = gpu_paged_bytes >= b->bytes ? gpu_paged_bytes - b->bytes : 0;
		}
		b->pages = NULL;
		b->ref = NULL;
		b->owned_paged = false;
		b->map_pins = 0;
		b->freeing = false;
		b->used = false;
		return;
	}
	if (b->pages) {
		if (df) {
			df->pages = b->pages;
			df->ref = b->ref;
			df->bytes = b->bytes;
			df->scanout = b->scanout;
		} else {
			baldur_a840_io_free_data(b->pages, (uint32_t)(b->bytes >> 12) * sizeof(uint64_t));
			baldur_a840_release_ref(b->ref, b->scanout);
		}
		if (b->owned_paged) {
			if (gpu_paged_live) gpu_paged_live--;
			gpu_paged_bytes = gpu_paged_bytes >= b->bytes ? gpu_paged_bytes - b->bytes : 0;
		}
	} else {
		gpu_pool_free(b->off, b->pool_bytes ? b->pool_bytes : b->bytes);
	}
	b->pages = NULL;
	b->ref = NULL;
	b->owned_paged = false;
	b->map_pins = 0;
	b->freeing = false;
	b->used = false;
}

static void
gpu_bo_release(struct gpu_bo *b)
{
	gpu_bo_release_detach(b, NULL);
}

static struct {
	bool used, reset, closing, has_fence, app;
	uint64_t epoch;
	uint64_t va_start, va_size;
	char name[24];
	uint32_t allocs, imports, maps, submits, frees, fence;
} gpu_clients[GPU_MAX_CLIENTS];

/* Caller holds gpu_lock and has checked the slot index. */
static inline bool
gpu_client_open_locked(int client)
{
	return gpu_clients[client].used && !gpu_clients[client].closing;
}

static unsigned gpu_client_limit;
static const uint64_t gpu_window32[4][2] = {
	{ 0x20000000ull, 0x40000000ull }, { 0x60000000ull, 0xaaa9000ull },
	{ 0x6aaa9000ull, 0xaaa9000ull }, { 0x75552000ull, 0xaaa9000ull },
};

static void
gpu_window_of(unsigned client, uint64_t *start, uint64_t *size)
{
	/* 39-bit (512 GiB) SMMU VA gives clients 0..3 16 GiB each (4..68 GiB)
	 * and all 44 app clients 4..47 8 GiB each (68..420 GiB) so heavy browser
	 * WebKit.GPU IOSurface sets never exhaust per-client VA. Rollback via
	 * baldur-gpu-va39=0 retains the exact 36-bit (64 GiB) layout. */
	_Static_assert(4 + 4 * 16 + (GPU_MAX_CLIENTS - 4) * 8 <= 512, "GPU 39-bit VA layout");
	_Static_assert(4 + 4 * 4 + (GPU_MAX_CLIENTS - 4) == 64, "GPU 36-bit VA layout");
	if (gpu_smmu.tcfg.input_bits >= 39) {
		if (client < 4) {
			*start = (4ull + (uint64_t)client * 16ull) << 30;
			*size = 16ull << 30;
		} else {
			*start = (68ull + (uint64_t)(client - 4) * 8ull) << 30;
			*size = 8ull << 30;
		}
	} else if (gpu_client_limit == GPU_MAX_CLIENTS && client >= 4) {
		*start = (20ull + client - 4) << 30;
		*size = 1ull << 30;
	} else if (gpu_client_limit == GPU_R8_CLIENTS && client >= 20) {
		*start = (52ull + client - 20) << 30;
		*size = 1ull << 30;
	} else if (gpu_client_limit == GPU_R8_CLIENTS && client >= 4) {
		*start = (20ull + (client - 4) * 2) << 30;
		*size = 2ull << 30;
	} else if (gpu_smmu.tcfg.input_bits >= 36) {
		*start = (uint64_t)(client + 1) << 32;
		*size = 1ull << 32;
	} else {
		*start = gpu_window32[client][0];
		*size = gpu_window32[client][1];
	}
}

static uint32_t gpu_bo_gen;
static uint32_t gpu_chip_id = 0x44050a01u;
static uint32_t gpu_submitted_seqno;

int
baldur_a840_ready(void)
{
	return __atomic_load_n(&gpu_ready, __ATOMIC_ACQUIRE) ? 1 : 0;
}

uint32_t
baldur_a840_chip_id(void)
{
	return __atomic_load_n(&gpu_chip_id, __ATOMIC_ACQUIRE);
}

uint32_t
baldur_a840_input_bits(void)
{
	return gpu_smmu.tcfg.input_bits ? gpu_smmu.tcfg.input_bits : 32u;
}

uint32_t
baldur_a840_issued(void)
{
	return baldur_a840_ready() ? __atomic_load_n(&gpu_submitted_seqno, __ATOMIC_ACQUIRE) : 0u;
}

static uint32_t
gpu_retired(void)
{
	const volatile uint32_t *mem = (const volatile uint32_t *)(gpu_bufs[2].va + MEMPTRS_OFF);
	flush_dcache64((addr64_t)gpu_bufs[2].pa + MEMPTRS_OFF, 16, TRUE);
	return mem[1];
}

uint32_t
baldur_a840_retired(void)
{
	return baldur_a840_ready() ? gpu_retired() : 0u;
}

bool
native_adreno_fences(uint32_t *submitted, uint32_t *retired)
{
	if (!baldur_a840_ready()) {
		return false;
	}
	if (submitted) {
		*submitted = baldur_a840_issued();
	}
	if (retired) {
		*retired = baldur_a840_retired();
	}
	return true;
}

bool
native_adreno_fences_detail(uint32_t *submitted, uint32_t *retired, uint32_t *ring_retired)
{
	if (!baldur_a840_ready()) {
		return false;
	}
	uint32_t sub = baldur_a840_issued();
	uint32_t ret = baldur_a840_retired();
	if (submitted) {
		*submitted = sub;
	}
	if (retired) {
		*retired = ret;
	}
	if (ring_retired) {
		*ring_retired = ret;
	}
	return true;
}

static bool
smmu_unmap(struct smmu_ctx *c, uint64_t iova, uint64_t bytes)
{
	uint64_t table_pa = c->tables.root_physical;
	unsigned in = c->tcfg.input_bits, start = c->tables.start_level;
	uint64_t *t = NULL, block = UINT64_MAX;
	uint64_t run = 0, run_end = 0;
	for (uint64_t off = 0; off < bytes; off += 0x1000) {
		uint64_t va = iova + off;
		if ((va >> 21) != block) {
			t = (uint64_t *)c->tva;
			table_pa = c->tables.root_physical;
			for (unsigned level = start; level < 3 && t; level++) {
				unsigned shift = 39 - 9 * level, width = level == start ? in - shift : 9;
				uint64_t e = t[(va >> shift) & ((1u << width) - 1)];
				table_pa = e & 0xfffffffff000ull;
				t = e ? smmu_table_ptr(c, table_pa) : NULL;
			}
			block = va >> 21;
		}
		if (t) {
			uint64_t *leaf = &t[(va >> 12) & 511];
			*leaf = 0;
			const uint64_t lpa = table_pa + (leaf - t) * 8;
			if (lpa != run_end || (lpa & 0xfff) == 0) {
				smmu_clean_run(run, run_end);
				run = lpa;
			}
			run_end = lpa + 8;
		}
	}
	smmu_clean_run(run, run_end);
	__asm__ volatile ("dsb sy" ::: "memory");
	return smmu_tlb_inv(c, iova, bytes);
}

static struct gpu_bo *
gpu_bo_get(int client, uint64_t handle)
{
	uint32_t idx = (uint32_t)handle - 1, gen = (uint32_t)(handle >> 32);
	if (idx >= GPU_MAX_BOS || !gpu_bos[idx].used || gpu_bos[idx].freeing ||
	    gpu_bos[idx].client != client || gpu_bos[idx].gen != gen) {
		return NULL;
	}
	return &gpu_bos[idx];
}

static bool
gpu_fence_done(uint32_t seq)
{
	const volatile uint32_t *mem = (const volatile uint32_t *)(gpu_bufs[2].va + MEMPTRS_OFF);
	flush_dcache64((addr64_t)gpu_bufs[2].pa + MEMPTRS_OFF, 16, TRUE);
	return (int32_t)(mem[1] - seq) >= 0;
}

static uint32_t
gpu_rptr_shadow(void)
{
	const volatile uint32_t *mem = (const volatile uint32_t *)(gpu_bufs[2].va + MEMPTRS_OFF);
	flush_dcache64((addr64_t)gpu_bufs[2].pa + MEMPTRS_OFF, 16, TRUE);
	return mem[0];
}

/* TB323FU kgsl_3d0_irq: GIC_SPI 300, level high. The CX host and
 * SMMU lines are separate. ArmCpu routes a registered SPI to the boot CPU. */
#define GPU_FENCE_INTID (32u + 300u)
extern kern_return_t armcpu_spi_attach(uint32_t, bool, void (*)(void *), void *, uint32_t *, uint64_t *);
extern kern_return_t armcpu_spi_mask(uint32_t, bool);
extern kern_return_t armcpu_spi_mask_idle(uint32_t);

/* Shared RO status page matching NativeAdrenoSharedStatus (NativeAdrenoABI.h). */
static volatile uint32_t *gpu_status_page_va;
static uint32_t gpu_status_spin;
static uint32_t gpu_status_seq;
static uint32_t gpu_fault_epoch;
static uint32_t gpu_suspend_epoch;
static uint32_t gpu_irq_auto_target = 2u;

static int gpu_fence_chan;
enum { GPU_POLL, GPU_OBSERVE, GPU_SLEEP };
static unsigned gpu_irq_mode, gpu_irq_stop, gpu_irq_mask, gpu_irq_route;
static bool gpu_irq_attached;
static uint32_t gpu_irq_saved, gpu_irq_other;
static uint64_t gpu_irq_seen, gpu_irq_fallbacks;
static unsigned gpu_irq_quiet;
static uint64_t gpu_irq_count, gpu_irq_fences, gpu_irq_empty, gpu_irq_at;
static uint64_t gpu_wait_sleeps, gpu_wait_missed, gpu_wait_early, gpu_wait_pending_timer;
static uint64_t gpu_wait_signal, gpu_wait_signal_ns, gpu_wait_signal_slow;
static uint64_t gpu_poll_waits, gpu_irq_waits, gpu_irq_probes;
static uint64_t gpu_switches, gpu_switch_pending, gpu_switch_depth;
/* tb-drag bit 0: observe rotation. Bit 1: short AC touch experiment. */
static uint32_t gpu_drag_mode, gpu_drag_vote;
static uint64_t gpu_drag_edge[GPU_HIST];
static struct gpu_drag_job {
	uint64_t at;
	uint32_t seq, queue_class, vote;
} gpu_drag_last; /* gpu_lock */
#define IRQ_READ(x) __atomic_load_n(&(x), __ATOMIC_RELAXED)
#define IRQ_INC(x) ((void)__atomic_fetch_add(&(x), 1, __ATOMIC_RELAXED))

static unsigned
gpu_irq_current(void)
{
	return __atomic_load_n(&gpu_irq_mode, __ATOMIC_ACQUIRE);
}

static void
gpu_status_page_publish(uint32_t submitted, uint32_t retired)
{
	volatile uint32_t *p = __atomic_load_n(&gpu_status_page_va, __ATOMIC_ACQUIRE);
	if (!p) return;
	const boolean_t istate = ml_set_interrupts_enabled(FALSE);
	while (__atomic_exchange_n(&gpu_status_spin, 1u, __ATOMIC_ACQUIRE) != 0u) {
		__asm__ volatile("yield" ::: "memory");
	}
	const uint32_t s = gpu_status_seq + 1u;
	gpu_status_seq = s + 1u;
	p[2] = s; /* odd = updating */
	__asm__ volatile("dmb ishst" ::: "memory");
	p[0] = 0x41445253u; /* NativeAdrenoStatusPageMagic 'ADRS' */
	p[1] = 1u;          /* NativeAdrenoStatusPageVer */
	p[3] = (gpu_irq_current() == GPU_SLEEP && !IRQ_READ(gpu_irq_stop)) ? 1u : 0u;
	p[4] = submitted;
	p[5] = retired;
	p[6] = retired;
	p[7] = retired;
	p[8] = __atomic_load_n(&gpu_fault_epoch, __ATOMIC_RELAXED);
	p[9] = __atomic_load_n(&gpu_suspend_epoch, __ATOMIC_RELAXED);
	p[10] = 0u;
	__asm__ volatile("dmb ishst" ::: "memory");
	p[2] = s + 1u; /* even = stable */
	__atomic_store_n(&gpu_status_spin, 0u, __ATOMIC_RELEASE);
	(void)ml_set_interrupts_enabled(istate);
}

void
baldur_a840_set_status_page(void *va)
{
	__atomic_store_n(&gpu_status_page_va, (volatile uint32_t *)va, __ATOMIC_RELEASE);
	if (va && baldur_a840_ready()) {
		gpu_status_page_publish(baldur_a840_issued(), baldur_a840_retired());
	}
}

void
baldur_a840_status_counts(uint64_t *faults, uint64_t *suspends)
{
	if (faults) *faults = __atomic_load_n(&gpu_fault_epoch, __ATOMIC_ACQUIRE);
	if (suspends) *suspends = __atomic_load_n(&gpu_suspend_epoch, __ATOMIC_ACQUIRE);
}

/* Mask the source before disabling the route. The ISR may call this
 * only for a latched fault, after which new enables are rejected. */
static int
gpu_irq_restore(void)
{
	gw(RBBM_INT_0_MASK, 0);
	const bool off = armcpu_spi_mask(GPU_FENCE_INTID, true) == 0;
	const uint32_t saved = IRQ_READ(gpu_irq_saved);
	if (off) gw(RBBM_INT_0_MASK, saved);
	const uint32_t mask = gr(RBBM_INT_0_MASK);
	__atomic_store_n(&gpu_irq_mask, mask, __ATOMIC_RELAXED);
	if (!off || mask != saved) {
		__atomic_store_n(&gpu_irq_stop, 3, __ATOMIC_RELEASE);
		return EIO;
	}
	return 0;
}

/* No locks, console output, cache flushes or allocation in the SPI handler.
 * Only the fence bit is enabled. Never acknowledge unrelated GPU errors. */
static void
gpu_irq_line(void *context)
{
	(void)context;
	const uint64_t at = mach_absolute_time();
	const uint32_t issued = __atomic_load_n(&gpu_submitted_seqno, __ATOMIC_ACQUIRE);
	static uint32_t last, repeats, empty;
	const bool ifpc_en = __atomic_load_n(&gpu_ifpc_boot, __ATOMIC_ACQUIRE) != 0u;
	if (ifpc_en) {
		/* Match upstream Linux a8xx_irq(): never hammer GMU_KEEPALIVE in normal fence ISR!
		 * Only skip spurious/empty IRQs via AO-domain GMU_RBBM_INT_UNMASKED when GX is collapsed.
		 * RBBM_INT_0_STATUS (0x06a) & RBBM_INT_CLEAR_CMD (0x061) live in RBBM CX (< 0x8c0). */
		const uint32_t ao_unmasked = gmu_rd(BALDUR_A840_GMU_RBBM_INT_UNMASKED);
		const uint32_t fctrl = gmu_rd(BALDUR_A840_GMU_AO_AHB_FENCE_CTRL);
		const uint32_t pclk = gmu_rd(BALDUR_A840_GMU_PWR_CLK_STATUS);
		if (ao_unmasked == 0u && (fctrl != 0u || (pclk & BALDUR_A840_GMU_GX_OFF_MASK) != 0u)) {
			__atomic_fetch_add(&gpu_ifpc_irq_ao_skip, 1ull, __ATOMIC_RELAXED);
			const uint32_t done = gpu_retired();
			gpu_status_page_publish(issued, done);
			if (gpu_irq_current() == GPU_SLEEP) {
				thread_wakeup((event_t)&gpu_fence_chan);
			}
			return;
		}
	}
	const uint32_t st = gr(RBBM_INT_0_STATUS);
	IRQ_INC(gpu_irq_count);
	__atomic_fetch_or(&gpu_irq_other, st & ~RBBM_INT_CP_CACHE_FLUSH_TS, __ATOMIC_RELAXED);
	if (st & RBBM_INT_CP_CACHE_FLUSH_TS) {
		gw(RBBM_INT_CLEAR_CMD, RBBM_INT_CP_CACHE_FLUSH_TS);
		__atomic_store_n(&gpu_irq_at, at, __ATOMIC_RELEASE);
		IRQ_INC(gpu_irq_fences);
		__atomic_store_n(&gpu_irq_quiet, 0, __ATOMIC_RELAXED);
		const uint32_t done = gpu_retired();
		if (__atomic_load_n(&gpu_drag_mode, __ATOMIC_RELAXED) & 1u)
			__atomic_store_n(&gpu_drag_edge[done % GPU_HIST],
			    ((uint64_t)done << 32) | (uint32_t)at, __ATOMIC_RELEASE);
		gpu_status_page_publish(issued, done);
		empty = 0;
		repeats = last == issued ? repeats + 1 : 0;
		last = issued;
	} else {
		IRQ_INC(gpu_irq_empty);
		++empty;
	}
	bool wake = false;
	/* No progress despite repeated level delivery. Do not leave CPU0
	 * spinning, or any old waiter dependent on another interrupt. */
	/* 8192 ring dwords hold fewer than 256 complete one-IB jobs,
	 * even if submissions stop while a busy queue drains. */
	if (empty >= 64 || repeats >= 256) {
		__atomic_store_n(&gpu_irq_stop, empty >= 64 ? 1u : 2u, __ATOMIC_RELEASE);
		__atomic_store_n(&gpu_irq_mode, GPU_POLL, __ATOMIC_RELEASE);
		if (ifpc_en) {
			/* Never restore the noisy pre-observe error-IRQ mask from ISR under IFPC. */
			(void)armcpu_spi_mask(GPU_FENCE_INTID, true);
		} else {
			(void)gpu_irq_restore();
		}
		wake = true;
	} else if ((st & RBBM_INT_CP_CACHE_FLUSH_TS) && gpu_irq_current() == GPU_SLEEP) {
		wake = true;
	}
	if (wake) {
		thread_wakeup((event_t)&gpu_fence_chan);
	}
}

static void
gpu_ifpc_maybe_unmask_irq(void)
{
	if (gpu_irq_attached && !IRQ_READ(gpu_irq_stop) &&
	    __atomic_exchange_n(&gpu_irq_masked_by_ifpc, 0u, __ATOMIC_ACQ_REL) != 0u) {
		(void)armcpu_spi_mask(GPU_FENCE_INTID, false);
	}
}

/* Serialized with submissions. Mode 1 routes the hardware interrupt but
 * keeps polling. Require actual fence edges before trying mode 2. */
static int
gpu_irq_change(unsigned mode)
{
	if (!baldur_a840_ready()) return ENXIO;
	if (mode > GPU_SLEEP) return EINVAL;
	const unsigned old = gpu_irq_current();
	if (mode && IRQ_READ(gpu_irq_stop)) return EIO;
	if (mode == GPU_SLEEP && (old == GPU_POLL || IRQ_READ(gpu_irq_fences) - IRQ_READ(gpu_irq_seen) < 8)) return EAGAIN;
	if (old == mode && !(mode == GPU_POLL && IRQ_READ(gpu_irq_stop))) return 0;
	if (!gpu_oob_transient_acquire()) return EIO;
	int result = 0;
	if (mode == GPU_OBSERVE && old == GPU_POLL) {
		/* The boot-time mask contains other sources. Quiesce the GPU
		 * output while programming the level route, then select bit 20. */
		const uint32_t saved = gr(RBBM_INT_0_MASK);
		__atomic_store_n(&gpu_irq_saved, saved, __ATOMIC_RELEASE);
		gw(RBBM_INT_0_MASK, 0);
		if (gr(RBBM_INT_0_MASK)) {
			gw(RBBM_INT_0_MASK, saved);
			gpu_oob_transient_release();
			return EIO;
		}
		gw(RBBM_INT_CLEAR_CMD, RBBM_INT_CP_CACHE_FLUSH_TS);
		if (!gpu_irq_attached) {
			uint32_t route = 0;
			if (armcpu_spi_attach(GPU_FENCE_INTID, false, gpu_irq_line, NULL, &route, NULL)) {
				gw(RBBM_INT_0_MASK, saved);
				gpu_oob_transient_release();
				return EBUSY;
			}
			gpu_irq_attached = true;
			__atomic_store_n(&gpu_irq_route, route, __ATOMIC_RELAXED);
		}
		__atomic_store_n(&gpu_irq_seen, IRQ_READ(gpu_irq_fences), __ATOMIC_RELEASE);
		/* IGROUPR can read as zero in the non-secure view. */
		if ((IRQ_READ(gpu_irq_route) & 6u) != 2u || armcpu_spi_mask(GPU_FENCE_INTID, false)) {
			(void)gpu_irq_restore();
			gpu_oob_transient_release();
			return EIO;
		}
		gw(RBBM_INT_0_MASK, RBBM_INT_CP_CACHE_FLUSH_TS);
		const uint32_t mask = gr(RBBM_INT_0_MASK);
		__atomic_store_n(&gpu_irq_mask, mask, __ATOMIC_RELAXED);
		if (mask != RBBM_INT_CP_CACHE_FLUSH_TS || IRQ_READ(gpu_irq_stop)) {
			(void)gpu_irq_restore();
			gpu_oob_transient_release();
			return EIO;
		}
	}
	__atomic_store_n(&gpu_irq_quiet, 0, __ATOMIC_RELAXED);
	__atomic_store_n(&gpu_irq_mode, mode, __ATOMIC_RELEASE);
	if (mode == GPU_POLL && gpu_irq_attached) result = gpu_irq_restore();
	if (mode && __atomic_load_n(&gpu_irq_stop, __ATOMIC_ACQUIRE)) {
		__atomic_store_n(&gpu_irq_mode, GPU_POLL, __ATOMIC_RELEASE);
		(void)gpu_irq_restore();
		result = EIO;
	}
	gpu_oob_transient_release();
	if (old == GPU_SLEEP) thread_wakeup((event_t)&gpu_fence_chan);
	return result;
}

static int
gpu_irq_control SYSCTL_HANDLER_ARGS
{
	(void)oidp; (void)arg1; (void)arg2;
	int value = (int)gpu_irq_current(), changed = 0;
	if (req->newptr && req->newlen != sizeof(value)) return EINVAL;
	int err = sysctl_io_number(req, value, sizeof(value), &value, &changed);
	if (err || !req->newptr) return err;
	lck_mtx_lock(&gpu_lock);
	err = gpu_irq_change((unsigned)value);
	lck_mtx_unlock(&gpu_lock);
	return err;
}

SYSCTL_PROC(_hw, OID_AUTO, baldur_gpu_irq_mode, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    NULL, 0, gpu_irq_control, "I", "This boot only: 0 poll, 1 observe, 2 wait for GPU fences");

static int
gpu_irq_read SYSCTL_HANDLER_ARGS
{
	(void)oidp; (void)arg1; (void)arg2;
	char text[768];
	int n = snprintf(text, sizeof(text),
	    "mode=%u stop=%u route=%x mask=%x calls=%llu fences=%llu empty=%llu other=%x "
	    "poll=%llu wait=%llu probe=%llu sleeps=%llu early=%llu timer_pending=%llu timer_done=%llu fallbacks=%llu "
	    "wake_n=%llu wake_ns=%llu wake_ge200us=%llu switches=%llu switch_pending=%llu switch_depth=%llu",
	    gpu_irq_current(), IRQ_READ(gpu_irq_stop), IRQ_READ(gpu_irq_route), IRQ_READ(gpu_irq_mask),
	    IRQ_READ(gpu_irq_count), IRQ_READ(gpu_irq_fences), IRQ_READ(gpu_irq_empty), IRQ_READ(gpu_irq_other),
	    IRQ_READ(gpu_poll_waits), IRQ_READ(gpu_irq_waits), IRQ_READ(gpu_irq_probes), IRQ_READ(gpu_wait_sleeps),
	    IRQ_READ(gpu_wait_early), IRQ_READ(gpu_wait_pending_timer), IRQ_READ(gpu_wait_missed), IRQ_READ(gpu_irq_fallbacks),
	    IRQ_READ(gpu_wait_signal), IRQ_READ(gpu_wait_signal_ns), IRQ_READ(gpu_wait_signal_slow),
	    IRQ_READ(gpu_switches), IRQ_READ(gpu_switch_pending), IRQ_READ(gpu_switch_depth));
	if (n < 0 || (size_t)n >= sizeof(text)) return EOVERFLOW;
	return SYSCTL_OUT(req, text, (size_t)n + 1);
}
SYSCTL_PROC(_hw, OID_AUTO, baldur_gpu_irq, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    NULL, 0, gpu_irq_read, "A", "Baldur GPU cumulative IRQ, wait and queue counters");

/* Waiters do not hold gpu_lock. Count completed waiting intervals, excluding
 * already-retired fences and zero-timeout probes. */
static uint64_t gpu_stat_waits, gpu_stat_wait_ns, gpu_stat_wait_max_ns, gpu_stat_timeouts;

static int
gpu_wait_pending(uint32_t seq, uint64_t timeout_ns, uint64_t start)
{
	uint64_t span, slice;
	nanoseconds_to_absolutetime(MIN(timeout_ns, 60ull * NSEC_PER_SEC), &span);
	nanoseconds_to_absolutetime(2 * NSEC_PER_MSEC, &slice);
	uint64_t end = start + span;
	if (gpu_irq_current() == GPU_SLEEP) IRQ_INC(gpu_irq_waits);
	else IRQ_INC(gpu_poll_waits);
	/* Short 30 us spin avoids sleep/100us-poll jitter on sub-frame micro-batches. */
	for (unsigned s = 0; s < 6u; s++) {
		if (mach_absolute_time() >= end) break;
		delay(5);
		if (gpu_fence_done(seq)) {
			gpu_status_page_publish(baldur_a840_issued(), gpu_retired());
			return 0;
		}
	}
	for (;;) {
		const uint64_t now = mach_absolute_time();
		if (now >= end) {
			if (gpu_fence_done(seq)) return 0;
			/* Keep long user deadlines without overflowing tick conversion. */
			uint64_t elapsed = 0;
			absolutetime_to_nanoseconds(now - start, &elapsed);
			if (elapsed >= timeout_ns) return ETIMEDOUT;
			nanoseconds_to_absolutetime(MIN(timeout_ns - elapsed, 60ull * NSEC_PER_SEC), &span);
			end = now + span;
		}
		if (gpu_irq_current() != GPU_SLEEP) {
			delay(100);
			if (gpu_fence_done(seq)) return 0;
			continue;
		}
		const uint64_t before = IRQ_READ(gpu_irq_fences);
		(void)assert_wait_deadline((event_t)&gpu_fence_chan, THREAD_UNINT, MIN(end, now + slice));
		/* Recheck after arming. A concurrent disable must not strand us. */
		const bool done = gpu_fence_done(seq);
		if (done || gpu_irq_current() != GPU_SLEEP) {
			(void)clear_wait(current_thread(), THREAD_AWAKENED);
			if (done) return 0;
			continue;
		}
		IRQ_INC(gpu_wait_sleeps);
		const wait_result_t result = thread_block(THREAD_CONTINUE_NULL);
		const uint64_t woke = mach_absolute_time();
		const uint64_t irq = __atomic_load_n(&gpu_irq_at, __ATOMIC_ACQUIRE);
		const bool complete = gpu_fence_done(seq);
		const uint64_t after = IRQ_READ(gpu_irq_fences);
		if (after != before) {
			__atomic_store_n(&gpu_irq_quiet, 0, __ATOMIC_RELAXED);
		} else if (complete && result == THREAD_TIMED_OUT && woke - now >= slice &&
		    __atomic_add_fetch(&gpu_irq_quiet, 1, __ATOMIC_RELAXED) == 8) {
			/* The line went silent. Keep observing, but do not make every
			 * frame pay the watchdog interval. Require fresh events to retry. */
			unsigned expected = GPU_SLEEP;
			if (__atomic_compare_exchange_n(&gpu_irq_mode, &expected, GPU_OBSERVE, false,
			    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
				__atomic_store_n(&gpu_irq_seen, after, __ATOMIC_RELEASE);
				IRQ_INC(gpu_irq_fallbacks);
				thread_wakeup((event_t)&gpu_fence_chan);
			}
		}
		if (result == THREAD_TIMED_OUT) {
			if (complete) IRQ_INC(gpu_wait_missed);
			else IRQ_INC(gpu_wait_pending_timer);
		} else if (!complete) {
			IRQ_INC(gpu_wait_early);
		} else if (result == THREAD_AWAKENED && irq >= now && irq <= woke &&
		    after == before + 1 && gpu_irq_current() == GPU_SLEEP) {
			/* Shared IRQ to return, sampled only for one observed edge.
			 * An IRQ is never itself sufficient evidence of completion. */
			uint64_t ns;
			absolutetime_to_nanoseconds(woke - irq, &ns);
			IRQ_INC(gpu_wait_signal);
			__atomic_fetch_add(&gpu_wait_signal_ns, ns, __ATOMIC_RELAXED);
			if (ns >= 200000) IRQ_INC(gpu_wait_signal_slow);
		}
		if (complete) {
			gpu_status_page_publish(baldur_a840_issued(), gpu_retired());
			return 0;
		}
	}
}

int
baldur_a840_wait(uint64_t fence, uint64_t timeout_ns)
{
	const uint32_t seq = (uint32_t)fence;
	if (fence >> 32 || (int32_t)(seq - baldur_a840_issued()) > 0) {
		return EINVAL;
	}
	const uint64_t start = mach_absolute_time();
	if (gpu_fence_done(seq)) {
		return 0;
	}
	if (!timeout_ns) {
		IRQ_INC(gpu_irq_probes);
		return ETIMEDOUT;
	}
	const int err = gpu_wait_pending(seq, timeout_ns, start);
	uint64_t ns;
	absolutetime_to_nanoseconds(mach_absolute_time() - start, &ns);
	__atomic_fetch_add(&gpu_stat_wait_ns, ns, __ATOMIC_RELAXED);
	__atomic_fetch_add(&gpu_stat_waits, 1, __ATOMIC_RELAXED);
	if (err == ETIMEDOUT) {
		__atomic_fetch_add(&gpu_stat_timeouts, 1, __ATOMIC_RELAXED);
	}
	uint64_t peak = __atomic_load_n(&gpu_stat_wait_max_ns, __ATOMIC_RELAXED);
	while (ns > peak && !__atomic_compare_exchange_n(&gpu_stat_wait_max_ns, &peak, ns, true,
	    __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
	}
	return err;
}

int
baldur_a840_open(void)
{
	int c = -1;
	lck_mtx_lock(&gpu_lock);
	const unsigned clients = gpu_client_limit;
	for (unsigned i = 0; gpu_ready && i < clients && c < 0; i++) {
		if (!gpu_clients[i].used) {
			gpu_clients[i].epoch++;
			gpu_clients[i].used = true;
			gpu_clients[i].closing = gpu_clients[i].has_fence = false;
			gpu_clients[i].reset = true;
			gpu_window_of(i, &gpu_clients[i].va_start, &gpu_clients[i].va_size);
			gpu_clients[i].allocs = gpu_clients[i].imports = gpu_clients[i].maps = 0;
			gpu_clients[i].submits = gpu_clients[i].frees = gpu_clients[i].fence = 0;
			proc_selfname(gpu_clients[i].name, sizeof(gpu_clients[i].name));
			const char *nm = gpu_clients[i].name;
			gpu_clients[i].app = *nm && strcmp(nm, "WindowServer") && strcmp(nm, "baldur-rotate");
			c = (int)i;
		}
	}
	lck_mtx_unlock(&gpu_lock);
	if (c >= 0) {
		printf("[BALDUR-A840]: client %d (%s) window %#llx+%#llx\n", c, gpu_clients[c].name,
		    (unsigned long long)gpu_clients[c].va_start, (unsigned long long)gpu_clients[c].va_size);
	} else if (gpu_ready) {
		char name[24];
		proc_selfname(name, sizeof(name));
		printf("[BALDUR-A840]: %s refused, all %u client windows taken\n", name, clients);
	}
	return c;
}

void
baldur_a840_window(int client, uint64_t *start, uint64_t *size)
{
	if (client < 0 || client >= (int)GPU_MAX_CLIENTS) {
		*start = 0;
		*size = 0;
		return;
	}
	*start = gpu_clients[client].va_start;
	*size = gpu_clients[client].va_size;
}

/* Keep a closing client's entire VA window, wired page lists and retained
 * descriptors until its last submission retires. No new work can enter that
 * window while the lock is dropped for the wait. */
static unsigned
gpu_client_release_locked(int client)
{
	unsigned n = 0;
	for (unsigned i = 0; i < GPU_MAX_BOS; i++) {
		struct gpu_bo *b = &gpu_bos[i];
		if (b->used && b->client == client) {
			gpu_bo_release(b);
			n++;
		}
	}
	gpu_clients[client].used = false;
	return n;
}

/* One delayed call for the lifetime of the driver, scheduled only after a
 * close timed out. It also works when IRQs or the DCVS thread are disabled. */
_Static_assert(GPU_MAX_CLIENTS <= 64, "deferred close mask");
static uint64_t gpu_deferred_closes;
static thread_call_t gpu_reap_call;

static void
gpu_schedule_reap_locked(void)
{
	if (!gpu_reap_call) {
		printf("[BALDUR-A840]: deferred reap unavailable (gpu_reap_call is NULL)\n");
		return;
	}
	uint64_t deadline;
	clock_interval_to_deadline(100, NSEC_PER_MSEC, &deadline);
	(void)thread_call_enter_delayed(gpu_reap_call, deadline);
}

static void
gpu_reap_closed(thread_call_param_t arg0, thread_call_param_t arg1)
{
	(void)arg0;
	(void)arg1;
	lck_mtx_lock(&gpu_lock);
	const uint32_t retired = gpu_retired();
	for (uint64_t mask = gpu_deferred_closes; mask; mask &= mask - 1) {
		const int c = __builtin_ctzll(mask);
		if ((int32_t)(retired - gpu_clients[c].fence) < 0) {
			continue;
		}
		gpu_deferred_closes &= ~(1ull << c);
		const unsigned n = gpu_client_release_locked(c);
		printf("[BALDUR-A840]: deferred close client %d retired %u, %u buffers freed\n", c, retired, n);
	}
	if (gpu_deferred_closes) {
		gpu_schedule_reap_locked();
	}
	lck_mtx_unlock(&gpu_lock);
}

void
baldur_a840_close(int client)
{
	if (client < 0 || client >= (int)GPU_MAX_CLIENTS) {
		return;
	}
	lck_mtx_lock(&gpu_lock);
	if (!gpu_client_open_locked(client)) {
		lck_mtx_unlock(&gpu_lock);
		return;
	}
	gpu_clients[client].closing = true;
	const uint32_t own = gpu_clients[client].fence;
	if (gpu_clients[client].has_fence && !gpu_fence_done(own)) {
		lck_mtx_unlock(&gpu_lock);
		const int err = baldur_a840_wait(own, 2ull * NSEC_PER_SEC);
		lck_mtx_lock(&gpu_lock);
		if (err && !gpu_fence_done(own)) {
			if (!gpu_deferred_closes) {
				gpu_schedule_reap_locked();
			}
			gpu_deferred_closes |= 1ull << client;
			lck_mtx_unlock(&gpu_lock);
			printf("[BALDUR-A840]: deferred close client %d pending fence %u error %d\n", client, own, err);
			return;
		}
	}
	const unsigned n = gpu_client_release_locked(client);
	lck_mtx_unlock(&gpu_lock);
	printf("[BALDUR-A840]: client %d closed, %u buffers freed\n", client, n);
}

static unsigned gpu_bo_cursor;

/* Counts cover published pool allocations, not imports or user-space reuse.
 * Aggregate ticks under gpu_lock. Convert only on a diagnostic read. */
#define GPU_BO_SPLIT (64ull << 10)
struct gpu_clear_stat {
	uint64_t count, bytes, ticks, relock_ticks, overlapped;
};
static struct gpu_clear_stat gpu_clear_stats[4];
static uint64_t gpu_clear_failed, gpu_clear_cancelled;

static int
gpu_pool_read SYSCTL_HANDLER_ARGS
{
	(void)oidp; (void)arg1; (void)arg2;
	if (!baldur_a840_ready()) return ENXIO;
	struct gpu_clear_stat stats[4];
	if (!lck_mtx_try_lock(&gpu_lock)) return EBUSY;
	memcpy(stats, gpu_clear_stats, sizeof(stats));
	const uint64_t failed = gpu_clear_failed, cancelled = gpu_clear_cancelled;
	uint64_t pool_free = 0, pool_max = 0;
	for (unsigned e = 0; e < gpu_next; e++) {
		pool_free += gpu_ext_len[e];
		if (gpu_ext_len[e] > pool_max) pool_max = gpu_ext_len[e];
	}
	const uint64_t paged_allocs = gpu_paged_allocs;
	const uint32_t paged_live = gpu_paged_live;
	const uint64_t paged_bytes = gpu_paged_bytes;
	const uint64_t paged_fail = gpu_paged_fail;
	unsigned bos_live = 0;
	for (unsigned i = 0; i < GPU_MAX_BOS; i++) {
		if (gpu_bos[i].used || gpu_bos[i].preparing) bos_live++;
	}
	lck_mtx_unlock(&gpu_lock);
	char text[1280];
	int n = snprintf(text, sizeof(text), "carved=%u pool_bytes=%llu failed=%llu cancelled=%llu tlb_quarantined=%llu",
	    (unsigned)gpu_pool_carved, (unsigned long long)gpu_pool_bytes,
	    (unsigned long long)failed, (unsigned long long)cancelled,
	    (unsigned long long)__atomic_load_n(&gpu_stat_tlb_quarantined, __ATOMIC_RELAXED));
	if (n < 0 || (size_t)n >= sizeof(text)) return EOVERFLOW;
	size_t used = (size_t)n;
	for (unsigned i = 0; i < 4; i++) {
		uint64_t zero_ns, relock_ns;
		absolutetime_to_nanoseconds(stats[i].ticks, &zero_ns);
		absolutetime_to_nanoseconds(stats[i].relock_ticks, &relock_ns);
		n = snprintf(text + used, sizeof(text) - used,
		    " n%u=%llu bytes%u=%llu zero_ns%u=%llu relock_ns%u=%llu overlap%u=%llu",
		    i, (unsigned long long)stats[i].count, i, (unsigned long long)stats[i].bytes,
		    i, (unsigned long long)zero_ns, i, (unsigned long long)relock_ns,
		    i, (unsigned long long)stats[i].overlapped);
		if (n < 0 || (size_t)n >= sizeof(text) - used) return EOVERFLOW;
		used += (size_t)n;
	}
	n = snprintf(text + used, sizeof(text) - used,
	    " pool_free=%llu pool_max=%llu paged_allocs=%llu paged_live=%u paged_bytes=%llu paged_fail=%llu bos_live=%u/%u input_bits=%u",
	    (unsigned long long)pool_free, (unsigned long long)pool_max,
	    (unsigned long long)paged_allocs, paged_live,
	    (unsigned long long)paged_bytes, (unsigned long long)paged_fail,
	    bos_live, GPU_MAX_BOS, (unsigned)(gpu_smmu.tcfg.input_bits ? gpu_smmu.tcfg.input_bits : 32u));
	if (n < 0 || (size_t)n >= sizeof(text) - used) return EOVERFLOW;
	used += (size_t)n;
	return SYSCTL_OUT(req, text, used + 1);
}
SYSCTL_PROC(_hw, OID_AUTO, baldur_gpu_pool, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    NULL, 0, gpu_pool_read, "A", "GPU clear totals by size (<256K, <1M, <4M, larger)");

static unsigned
gpu_bo_free_slot(void)
{
	for (unsigned t = 0; t < GPU_MAX_BOS; t++) {
		const unsigned i = (gpu_bo_cursor + t) % GPU_MAX_BOS;
		if (!gpu_bos[i].used && !gpu_bos[i].preparing) {
			gpu_bo_cursor = (i + 1) % GPU_MAX_BOS;
			return i;
		}
	}
	return GPU_MAX_BOS;
}

int
baldur_a840_bo_alloc(int client, uint64_t bytes, uint32_t align_log2, uint64_t *handle)
{
	if (client < 0 || client >= (int)GPU_MAX_CLIENTS ||
	    !bytes || (bytes & 0xfff) || bytes > (256ull << 20) || align_log2 < 12 || align_log2 > 24) {
		return EINVAL;
	}
	int err = ENOMEM;
	lck_mtx_lock(&gpu_lock);
	if (!gpu_client_open_locked(client)) {
		lck_mtx_unlock(&gpu_lock);
		return ENXIO;
	}
	const unsigned i = gpu_bo_free_slot();
	/* Keep pool BOs isolated on VM PAGE_SIZE boundaries (16 KiB under VM16K, 4 KiB
	 * under 4K) so distinct GPU clients never share a userspace-mappable VM page,
	 * while preserving exact 4 KiB-granular b->bytes for 4 KiB GPU SMMU tables. */
	const uint64_t pool_bytes = (bytes + (uint64_t)PAGE_MASK) & ~(uint64_t)PAGE_MASK;
	const uint32_t pool_align_log2 = align_log2 < (uint32_t)PAGE_SHIFT ? (uint32_t)PAGE_SHIFT : align_log2;
	const uint64_t off = i < GPU_MAX_BOS ? gpu_pool_alloc(pool_bytes, 1ull << pool_align_log2) : ~0ull;
	if (off != ~0ull) {
		struct gpu_bo *b = &gpu_bos[i];
		/* Keep small allocations and temporary carveout mappings serialized.
		 * The wired pool mapping is permanent. Reserve both slot and pages
		 * before letting other queues proceed during zero and cache flush. */
		const unsigned bucket = bytes < GPU_BO_SPLIT ? 0 : bytes < (1ull << 20) ? 1 :
		    bytes < (4ull << 20) ? 2 : 3;
		const bool split = !gpu_pool_carved && bucket != 0;
		const uint32_t submitted = gpu_seqno;
		const uint64_t epoch = gpu_clients[client].epoch;
		if (split) {
			b->preparing = true;
			lck_mtx_unlock(&gpu_lock);
		}
		const uint64_t start = mach_absolute_time();
		const bool cleared = gpu_pool_zero(off, pool_bytes);
		const uint64_t done = mach_absolute_time();
		uint64_t relock = 0;
		if (split) {
			lck_mtx_lock(&gpu_lock);
			relock = mach_absolute_time() - done;
			b->preparing = false;
		}
		/* Close and even a new open of the same client index can have
		 * completed. Neither can see this BO until used is published. */
		if (!cleared || !gpu_client_open_locked(client) || gpu_clients[client].epoch != epoch) {
			if (cleared) gpu_clear_cancelled++;
			else gpu_clear_failed++;
			gpu_pool_free(off, pool_bytes);
			lck_mtx_unlock(&gpu_lock);
			return cleared ? ENXIO : ENOMEM;
		}
		struct gpu_clear_stat *stat = &gpu_clear_stats[bucket];
		stat->count++;
		stat->bytes += pool_bytes;
		stat->ticks += done - start;
		stat->relock_ticks += relock;
		if (submitted != gpu_seqno) stat->overlapped++;
		*b = (struct gpu_bo){ .used = true, .client = client, .gen = ++gpu_bo_gen, .off = off, .bytes = bytes, .pool_bytes = pool_bytes };
		*handle = ((uint64_t)b->gen << 32) | (i + 1);
		err = 0;
		gpu_clients[client].allocs++;
	} else {
		static uint32_t nomem_logs;
		if (nomem_logs < 4u) {
			nomem_logs++;
			uint64_t free_sum = 0, free_max = 0;
			for (unsigned e = 0; e < gpu_next; e++) {
				free_sum += gpu_ext_len[e];
				if (gpu_ext_len[e] > free_max) free_max = gpu_ext_len[e];
			}
			printf("[BALDUR-A840]: bo_alloc ENOMEM c=%d req=%llu align=%u slot=%u/%u ext=%u/%u free=%llu/%llu MiB max=%llu MiB\n",
			    client, (unsigned long long)bytes, align_log2, i, GPU_MAX_BOS, gpu_next, GPU_POOL_EXTENTS,
			    (unsigned long long)(free_sum >> 20), (unsigned long long)(gpu_pool_bytes >> 20),
			    (unsigned long long)(free_max >> 20));
		}
	}
	lck_mtx_unlock(&gpu_lock);
	return err;
}

bool
baldur_a840_bo_has_slot(void)
{
	lck_mtx_lock(&gpu_lock);
	const unsigned i = gpu_bo_free_slot();
	lck_mtx_unlock(&gpu_lock);
	return i < GPU_MAX_BOS;
}

void
baldur_a840_bo_paged_fail(void)
{
	lck_mtx_lock(&gpu_lock);
	gpu_paged_fail++;
	lck_mtx_unlock(&gpu_lock);
}

int
baldur_a840_bo_alloc_paged(int client, uint64_t *pages, uint32_t n, void *ref, uint64_t *handle)
{
	if (client < 0 || client >= (int)GPU_MAX_CLIENTS || !pages || !ref || !handle ||
	    !n || n > (256u << 20) >> 12) {
		return EINVAL;
	}
	int err = ENOMEM;
	lck_mtx_lock(&gpu_lock);
	if (!gpu_client_open_locked(client)) {
		lck_mtx_unlock(&gpu_lock);
		return ENXIO;
	}
	const unsigned i = gpu_bo_free_slot();
	if (i < GPU_MAX_BOS) {
		struct gpu_bo *b = &gpu_bos[i];
		const uint64_t bytes = (uint64_t)n << 12;
		*b = (struct gpu_bo){ .used = true, .client = client, .gen = ++gpu_bo_gen,
			              .bytes = bytes, .pages = pages, .ref = ref,
			              .owned_paged = true };
		*handle = ((uint64_t)b->gen << 32) | (i + 1);
		gpu_paged_allocs++;
		gpu_paged_live++;
		gpu_paged_bytes += bytes;
		gpu_clients[client].allocs++;
		if (gpu_paged_allocs <= 4u) {
			printf("[BALDUR-A840]: paged BO #%llu c=%d bytes=%llu KiB live=%u (%llu MiB)\n",
			    (unsigned long long)gpu_paged_allocs, client, (unsigned long long)(bytes >> 10),
			    gpu_paged_live, (unsigned long long)(gpu_paged_bytes >> 20));
		}
		err = 0;
	}
	lck_mtx_unlock(&gpu_lock);
	return err;
}

int
baldur_a840_bo_map(int client, uint64_t handle, uint64_t iova, uint32_t perm)
{
	if (client < 0 || client >= (int)GPU_MAX_CLIENTS) {
		return EINVAL;
	}
	int err = 0;
	lck_mtx_lock(&gpu_lock);
	struct gpu_bo *b = gpu_bo_get(client, handle);
	uint64_t ws = gpu_clients[client].va_start, we = ws + gpu_clients[client].va_size;
	if (!gpu_client_open_locked(client) || !b || (iova & 0xfff) || !(perm & 1) || (perm & ~3u) ||
	    iova < ws || iova >= we || b->bytes > we - iova) {
		err = EINVAL;
	} else if (b->iova) {
		err = EBUSY;
	} else if (!smmu_map_pages(&gpu_smmu, iova, gpu_pool_pa + b->off, b->pages, b->bytes,
	    ArmSmmu4KRead | ((perm & 2) && !b->readonly ? ArmSmmu4KWrite : 0))) {
		err = gpu_smmu.table_oom ? ENOMEM : EEXIST;
		if (gpu_smmu.table_oom && (gpu_smmu.table_failures & 255u) == 1u) {
			printf("[BALDUR-A840]: SMMU table allocation failed client=%d (%s) iova=%#llx bytes=%#llx tables=%u/%u failures=%u\n",
			    client, gpu_clients[client].name, (unsigned long long)iova, (unsigned long long)b->bytes,
			    gpu_smmu.tnext, gpu_smmu.tpages, gpu_smmu.table_failures);
		}
	} else {
		b->iova = iova;
		b->perm = perm;
		b->map_seq = gpu_seqno;
		gpu_clients[client].maps++;
	}
	lck_mtx_unlock(&gpu_lock);
	return err;
}

#define GPU_FREED 256u
static struct gpu_freed {
	uint64_t handle, iova, bytes, abs;
	int client;
	uint32_t seq;
} gpu_freed[GPU_FREED];
static uint32_t gpu_freed_next;

int
baldur_a840_bo_free(int client, uint64_t handle)
{
	if (client < 0 || client >= (int)GPU_MAX_CLIENTS) {
		return EINVAL;
	}
	lck_mtx_lock(&gpu_lock);
	struct gpu_bo *b = gpu_bo_get(client, handle);
	if (!b || !gpu_client_open_locked(client)) {
		lck_mtx_unlock(&gpu_lock);
		return EINVAL;
	}
	if (b->leases || b->map_pins) {
		lck_mtx_unlock(&gpu_lock);
		return EBUSY;
	}
	/* Mark freeing and snapshot client fence ONCE so concurrent submissions on
	 * this client cannot starve BO reclamation with a moving target fence. */
	b->freeing = true;
	const uint32_t idx = (uint32_t)(b - gpu_bos);
	const uint32_t gen = b->gen;
	const uint64_t epoch = gpu_clients[client].epoch;
	const bool has_f = gpu_clients[client].has_fence;
	const uint32_t own = gpu_clients[client].fence;
	if (has_f && !gpu_fence_done(own)) {
		lck_mtx_unlock(&gpu_lock);
		const int werr = baldur_a840_wait(own, 2ull * NSEC_PER_SEC);
		lck_mtx_lock(&gpu_lock);
		if (!gpu_client_open_locked(client) || gpu_clients[client].epoch != epoch ||
		    !gpu_bos[idx].used || gpu_bos[idx].client != client || gpu_bos[idx].gen != gen) {
			lck_mtx_unlock(&gpu_lock);
			return EINVAL;
		}
		if (werr && !gpu_fence_done(own)) {
			gpu_bos[idx].freeing = false;
			lck_mtx_unlock(&gpu_lock);
			return EBUSY;
		}
		b = &gpu_bos[idx];
	}
	gpu_freed[gpu_freed_next++ % GPU_FREED] = (struct gpu_freed){ .handle = handle, .iova = b->iova,
		.bytes = b->bytes, .client = client, .seq = gpu_seqno, .abs = mach_absolute_time() };
	struct gpu_bo_deferred_free df = { 0 };
	gpu_bo_release_detach(b, &df);
	gpu_clients[client].frees++;
	lck_mtx_unlock(&gpu_lock);
	gpu_bo_finish_deferred(&df);
	return 0;
}

int
baldur_a840_bo_lease(int client, uint64_t handle, int delta, uint32_t *token, uint64_t *bytes,
    uint32_t *leases)
{
	if (client < 0 || client >= (int)GPU_MAX_CLIENTS) {
		return EINVAL;
	}
	int err = 0;
	lck_mtx_lock(&gpu_lock);
	struct gpu_bo *b = gpu_bo_get(client, handle);
	if (!gpu_client_open_locked(client) || !b || (b->pages && !b->owned_paged) || (delta < 0 && !b->leases)) {
		err = EINVAL;
	} else {
		b->leases += (uint32_t)delta;
		*token = (uint32_t)(b - gpu_bos) + 1;
		*bytes = b->bytes;
		*leases = b->leases;
	}
	lck_mtx_unlock(&gpu_lock);
	return err;
}

int
baldur_a840_bo_unmap_lease(int client, uint64_t handle, uint32_t expected_token, uint32_t *token, uint32_t *leases)
{
	if (client < 0 || client >= (int)GPU_MAX_CLIENTS || !token || !leases) {
		return EINVAL;
	}
	int err = 0;
	lck_mtx_lock(&gpu_lock);
	struct gpu_bo *b = gpu_bo_get(client, handle);
	const uint32_t actual = b ? (uint32_t)(b - gpu_bos) + 1u : 0u;
	if (!gpu_client_open_locked(client) || !b || (b->pages && !b->owned_paged) || !b->leases || actual != expected_token) {
		err = EINVAL;
	} else {
		b->leases--;
		*token = actual;
		*leases = b->leases;
	}
	lck_mtx_unlock(&gpu_lock);
	return err;
}

int
baldur_a840_bo_import(int client, uint64_t *pages, uint32_t n, void *ref, bool readonly,
    bool scanout, uint64_t *handle)
{
	if (client < 0 || client >= (int)GPU_MAX_CLIENTS || !pages || !handle || !n || n > (256u << 20) >> 12) {
		return EINVAL;
	}
	int err = ENOMEM;
	lck_mtx_lock(&gpu_lock);
	if (!gpu_client_open_locked(client)) {
		lck_mtx_unlock(&gpu_lock);
		return ENXIO;
	}
	const unsigned i = gpu_bo_free_slot();
	if (i < GPU_MAX_BOS) {
		struct gpu_bo *b = &gpu_bos[i];
		*b = (struct gpu_bo){ .used = true, .client = client, .gen = ++gpu_bo_gen,
			              .bytes = (uint64_t)n << 12, .pages = pages, .ref = ref,
			              .readonly = readonly, .scanout = scanout };
		*handle = ((uint64_t)b->gen << 32) | (i + 1);
		err = 0;
		gpu_clients[client].imports++;
	}
	lck_mtx_unlock(&gpu_lock);
	return err;
}

int
baldur_a840_token_phys(int client, uint32_t token, uint64_t *pa, uint64_t *bytes)
{
	if (client < 0 || client >= (int)GPU_MAX_CLIENTS) {
		return EINVAL;
	}
	int err = EINVAL;
	lck_mtx_lock(&gpu_lock);
	if (gpu_client_open_locked(client) && token >= 1 && token <= GPU_MAX_BOS) {
		struct gpu_bo *b = &gpu_bos[token - 1];
		if (b->used && b->client == client && b->leases && !b->pages) {
			*pa = gpu_pool_pa + b->off;
			*bytes = b->bytes;
			err = 0;
		}
	}
	lck_mtx_unlock(&gpu_lock);
	return err;
}

int
baldur_a840_token_begin(int client, uint32_t token, uint64_t *pa, uint64_t *bytes, void **backing)
{
	if (client < 0 || client >= (int)GPU_MAX_CLIENTS || !pa || !bytes || !backing) {
		return EINVAL;
	}
	int err = EINVAL;
	lck_mtx_lock(&gpu_lock);
	if (gpu_client_open_locked(client) && token >= 1 && token <= GPU_MAX_BOS) {
		struct gpu_bo *b = &gpu_bos[token - 1];
		if (b->used && b->client == client && b->leases) {
			if (!b->pages) {
				b->map_pins++;
				*pa = gpu_pool_pa + b->off;
				*bytes = b->bytes;
				*backing = NULL;
				err = 0;
			} else if (b->owned_paged && b->ref) {
				b->map_pins++;
				*pa = 0;
				*bytes = b->bytes;
				*backing = b->ref;
				err = 0;
			}
		}
	}
	lck_mtx_unlock(&gpu_lock);
	return err;
}

void
baldur_a840_token_end(int client, uint32_t token, bool *still_leased)
{
	bool leased = false;
	if (client >= 0 && client < (int)GPU_MAX_CLIENTS && token >= 1 && token <= GPU_MAX_BOS) {
		lck_mtx_lock(&gpu_lock);
		struct gpu_bo *b = &gpu_bos[token - 1];
		if (b->used && b->client == client) {
			if (b->map_pins) b->map_pins--;
			leased = b->leases != 0 && gpu_client_open_locked(client);
		}
		lck_mtx_unlock(&gpu_lock);
	}
	if (still_leased) *still_leased = leased;
}

void
baldur_a840_flush_pages(const uint64_t *pages, uint32_t n)
{
	if (!pages || !n) return;
	uint32_t i = 0;
	while (i < n) {
		const uint64_t run_pa = pages[i];
		uint32_t j = i + 1u;
		while (j < n && pages[j] == pages[j - 1u] + 0x1000ull &&
		       (uint64_t)(j - i) < (16u << 10)) {
			j++;
		}
		flush_dcache64((addr64_t)run_pa, (unsigned)((uint64_t)(j - i) << 12), TRUE);
		i = j;
	}
	__asm__ volatile ("dsb sy" ::: "memory");
}

int
baldur_a840_bo_meta(int client, uint64_t handle, bool set, char *text, uint32_t *len)
{
	if (client < 0 || client >= (int)GPU_MAX_CLIENTS) {
		return EINVAL;
	}
	int err = 0;
	lck_mtx_lock(&gpu_lock);
	struct gpu_bo *b = gpu_bo_get(client, handle);
	if (!gpu_client_open_locked(client) || !b || (set && *len > sizeof(b->meta))) {
		err = EINVAL;
	} else if (set) {
		memcpy(b->meta, text, *len);
		b->meta_len = *len;
	} else {
		memcpy(text, b->meta, b->meta_len);
		*len = b->meta_len;
	}
	lck_mtx_unlock(&gpu_lock);
	return err;
}

static bool
gpu_flush_all(void)
{
	static int on = -1;
	if (on < 0) {
		on = 0;
		(void)PE_parse_boot_argn("baldur-a840-flushall", &on, sizeof(on));
	}
	return on != 0;
}

static uint64_t gpu_stat_submits, gpu_stat_ns, gpu_stat_max_ns, gpu_stat_flushed, gpu_stat_ibs;
static uint64_t gpu_stat_fast, gpu_stat_fallback;
static int gpu_dcvs_chan;
static uint32_t gpu_dcvs_kick;
enum { GPU_KICK_RESUME = 1u, GPU_KICK_TOUCH = 2u, GPU_KICK_FOLLOW = 4u,
       GPU_KICK_POWER = 8u, GPU_KICK_BACKLOG = 16u, GPU_KICK_DISPLAY = 32u,
       GPU_KICK_PANEL_WAKE = 64u };
#define DCVS_TICK_MS        16u
#define DCVS_WAKE_NS        (2ull * DCVS_TICK_MS * NSEC_PER_MSEC)
#define DCVS_RESUME_NS      (50ull * NSEC_PER_MSEC)
static uint32_t gpu_follow_enabled;
static uint32_t gpu_idle_filter = 1u;
static uint32_t gpu_interactive_enabled = 1u;
static bool gpu_touch_enabled;
static uint64_t gpu_last_submit_abs;
static uint32_t gpu_reuse_lines;
static uint64_t gpu_reuse_count, gpu_resubmit_count;
static uint32_t ml_app_fence;
extern void baldur_memlat_hint(int) __attribute__((weak_import));

/* Keep the GMU transaction in the DCVS thread. A touch and a submit can
 * wake it concurrently and neither reason should overwrite the other. */
static void
gpu_dcvs_wake(uint32_t reason)
{
	if (!__atomic_fetch_or(&gpu_dcvs_kick, reason, __ATOMIC_RELEASE)) {
		thread_wakeup(&gpu_dcvs_chan);
	}
}

/* A short isolated update can end the 8 ms sampling window before the
 * next submission qualifies for RESUME. Only bridge that gap. The control
 * is per boot, and disabling it must not clear other pending wake reasons. */
static uint32_t
gpu_gap_reason(uint64_t gap)
{
	if (gap >= DCVS_RESUME_NS) return GPU_KICK_RESUME;
	if (gap >= DCVS_WAKE_NS && __atomic_load_n(&gpu_follow_enabled, __ATOMIC_ACQUIRE))
		return GPU_KICK_FOLLOW;
	return 0;
}

static int
gpu_follow_control SYSCTL_HANDLER_ARGS
{
	(void)oidp; (void)arg1; (void)arg2;
	int value = (int)__atomic_load_n(&gpu_follow_enabled, __ATOMIC_ACQUIRE), changed = 0;
	if (req->newptr && req->newlen != sizeof(value)) return EINVAL;
	int err = sysctl_io_number(req, value, sizeof(value), &value, &changed);
	if (err || !changed) return err;
	if (value != 0 && value != 1) return EINVAL;
	if (value && !__atomic_load_n(&gpu_touch_enabled, __ATOMIC_ACQUIRE)) return ENOTSUP;
	__atomic_store_n(&gpu_follow_enabled, (uint32_t)value, __ATOMIC_RELEASE);
	return 0;
}

SYSCTL_PROC(_hw, OID_AUTO, baldur_dcvs_follow, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    NULL, 0, gpu_follow_control, "I", "This boot only: recheck sparse GPU updates before idle resume");

static int
gpu_interactive_control SYSCTL_HANDLER_ARGS
{
	(void)oidp; (void)arg1; (void)arg2;
	int value = (int)__atomic_load_n(&gpu_interactive_enabled, __ATOMIC_ACQUIRE), changed = 0;
	if (req->newptr && req->newlen != sizeof(value)) return EINVAL;
	int err = sysctl_io_number(req, value, sizeof(value), &value, &changed);
	if (err || !changed) return err;
	if (value != 0 && value != 1) return EINVAL;
	__atomic_store_n(&gpu_interactive_enabled, (uint32_t)value, __ATOMIC_RELEASE);
	__atomic_store_n(&gpu_touch_enabled, value != 0, __ATOMIC_RELEASE);
	gpu_dcvs_wake(GPU_KICK_POWER);
	return 0;
}

SYSCTL_PROC(_hw, OID_AUTO, baldur_gpu_interactive, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    NULL, 0, gpu_interactive_control, "I", "This boot only: interactive GPU DCVS + UI DDR BW11 boost (0/1)");

static int
gpu_idle_filter_control SYSCTL_HANDLER_ARGS
{
	(void)oidp; (void)arg1; (void)arg2;
	int v = (int)__atomic_load_n(&gpu_idle_filter, __ATOMIC_ACQUIRE), changed = 0;
	if (req->newptr && req->newlen != sizeof(v)) return EINVAL;
	int err = sysctl_io_number(req, v, sizeof(v), &v, &changed);
	if (err || !changed) return err;
	if ((unsigned)v > 1u) return EINVAL;
	__atomic_store_n(&gpu_idle_filter, (uint32_t)v, __ATOMIC_RELEASE);
	gpu_dcvs_wake(GPU_KICK_POWER);
	return 0;
}
SYSCTL_PROC(_hw, OID_AUTO, baldur_gpu_idle_filter, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    NULL, 0, gpu_idle_filter_control, "I", "Skip sustained UI and DDR votes for isolated internal display frames (0/1)");

static int
gpu_drag_control SYSCTL_HANDLER_ARGS
{
	(void)oidp; (void)arg1; (void)arg2;
	int v = (int)__atomic_load_n(&gpu_drag_mode, __ATOMIC_ACQUIRE), changed = 0;
	if (req->newptr && req->newlen != sizeof(v)) return EINVAL;
	int err = sysctl_io_number(req, v, sizeof(v), &v, &changed);
	if (err || !changed) return err;
	if ((unsigned)v > 3u) return EINVAL;
	__atomic_store_n(&gpu_drag_mode, (uint32_t)v, __ATOMIC_RELEASE);
	gpu_dcvs_wake(GPU_KICK_POWER);
	return 0;
}
SYSCTL_PROC(_hw, OID_AUTO, baldur_drag, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    NULL, 0, gpu_drag_control, "I", "Bit 0: rotation timing, bit 1: AC high-Hz touch peak");

/* Host IRQ estimates only. Ignore missing, coalesced or out-of-order samples.
 * Return the pre-submit queue class even if the edge split is unavailable. */
int baldur_a840_drag_sample(uint64_t, uint64_t, uint32_t *, uint64_t *);
int
baldur_a840_drag_sample(uint64_t from, uint64_t to, uint32_t *vote, uint64_t *part)
{
	if (!(__atomic_load_n(&gpu_drag_mode, __ATOMIC_ACQUIRE) & 1u) ||
	    !lck_mtx_try_lock(&gpu_lock)) return -1;
	const struct gpu_drag_job j = gpu_drag_last;
	lck_mtx_unlock(&gpu_lock);
	if (!j.at || j.at < from || j.at > to || to - j.at >= UINT32_MAX) return -1;
	*vote = j.vote;
	const int q = (int)j.queue_class;
	uint32_t dt[2] = {0};
	for (int i = q ? 0 : 1; i < 2; ++i) {
		const uint32_t seq = j.seq - 1u + (uint32_t)i;
		const uint64_t tag = __atomic_load_n(&gpu_drag_edge[seq % GPU_HIST], __ATOMIC_ACQUIRE);
		dt[i] = (uint32_t)tag - (uint32_t)j.at;
		if (!tag || (uint32_t)(tag >> 32) != seq || dt[i] > to - j.at) return q;
	}
	if (dt[1] <= dt[0]) return q;
	part[0] = j.at - from;
	part[1] = dt[0];
	part[2] = dt[1] - dt[0];
	part[3] = to - j.at - dt[1];
	return q;
}

#define GPU_BW_POLICY_TUNED        (1u << 0)
#define GPU_BW_POLICY_DDR_DECOUPLE (1u << 1)
#define GPU_BW_POLICY_EXT_DP_FLOOR (1u << 2)
#define GPU_BW_POLICY_MASK         0x7u
static uint32_t gpu_bw_policy = GPU_BW_POLICY_MASK;

static int
gpu_bw_policy_control SYSCTL_HANDLER_ARGS
{
	(void)oidp; (void)arg1; (void)arg2;
	int value = (int)__atomic_load_n(&gpu_bw_policy, __ATOMIC_ACQUIRE), changed = 0;
	if (req->newptr && req->newlen != sizeof(value)) return EINVAL;
	int err = sysctl_io_number(req, value, sizeof(value), &value, &changed);
	if (err || !changed) return err;
	if (value < 0 || (uint32_t)value > GPU_BW_POLICY_MASK) return EINVAL;
	__atomic_store_n(&gpu_bw_policy, (uint32_t)value, __ATOMIC_RELEASE);
	return 0;
}

SYSCTL_PROC(_hw, OID_AUTO, baldur_bw_policy, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    NULL, 0, gpu_bw_policy_control, "I",
    "This boot only: bit0=tuned opp-bw, bit1=tier1 ddr<95C decouple, bit2=ext-dp floor");

void baldur_a840_kick_touch(void);
void
baldur_a840_kick_touch(void)
{
	if (__atomic_load_n(&gpu_touch_enabled, __ATOMIC_ACQUIRE)) gpu_dcvs_wake(GPU_KICK_TOUCH);
}

void baldur_a840_kick_display(void);
void
baldur_a840_kick_display(void)
{
	if (__atomic_load_n(&gpu_interactive_enabled, __ATOMIC_ACQUIRE) &&
	    !(__atomic_load_n(&baldur_screen_state, __ATOMIC_ACQUIRE) & 1u)) {
		gpu_dcvs_wake(GPU_KICK_DISPLAY);
	}
}

void baldur_a840_panel_wake(void);
void
baldur_a840_panel_wake(void)
{
	if (__atomic_load_n(&gpu_interactive_enabled, __ATOMIC_ACQUIRE) &&
	    !(__atomic_load_n(&baldur_screen_state, __ATOMIC_ACQUIRE) & 1u))
		gpu_dcvs_wake(GPU_KICK_DISPLAY | GPU_KICK_PANEL_WAKE);
}

void baldur_a840_display_power_notify(void);
void
baldur_a840_display_power_notify(void)
{
	gpu_dcvs_wake(GPU_KICK_POWER);
}

static uint32_t
gpu_reuse_check(int client, const uint64_t *ib, const uint32_t *dw, unsigned n)
{
	const volatile uint32_t *mem = (const volatile uint32_t *)(gpu_bufs[2].va + MEMPTRS_OFF);
	flush_dcache64((addr64_t)gpu_bufs[2].pa + MEMPTRS_OFF, 16, TRUE);
	const uint32_t retired = mem[1];
	if (retired == gpu_seqno) {
		return retired;
	}
	for (uint32_t k = 0; k < GPU_HIST; k++) {
		const struct gpu_hist *h = &gpu_hist[k];
		if (!h->seq || (int32_t)(h->seq - retired) <= 0) {
			continue;
		}
		for (unsigned i = 0; i < n; i++) {
			const uint64_t a = ib[i], ae = a + (uint64_t)dw[i] * 4;
			for (uint32_t j = 0; j < h->nibs; j++) {
				const uint64_t b = h->ibs[j], be = b + (uint64_t)h->dws[j] * 4;
				if (a >= be || b >= ae) {
					continue;
				}
				if (a == b && dw[i] == h->dws[j]) {
					gpu_resubmit_count++;
					continue;
				}
				gpu_reuse_count++;
				if (gpu_reuse_lines < 40) {
					gpu_reuse_lines++;
					printf("[BALDUR-A840] REUSE: fence %u client %d IB %u %llx+%u overlaps IB %u %llx+%u of fence %u "
					    "client %d, pending (retired %u); %llu overlaps, %llu same IBs again\n", gpu_seqno + 1,
					    client, i, (unsigned long long)a, dw[i], j, (unsigned long long)b, h->dws[j], h->seq,
					    h->client, retired, (unsigned long long)gpu_reuse_count,
					    (unsigned long long)gpu_resubmit_count);
				}
			}
		}
	}
	return retired;
}

static const struct gpu_bo *gpu_bo_at(uint64_t va, uint64_t len);
static uint32_t gpu_stale_lines;
static uint64_t gpu_stale_count;

static inline bool
gpu_bo_contains(const struct gpu_bo *b, uint64_t va, uint64_t len)
{
	return b && b->used && b->iova && va >= b->iova && len <= b->bytes &&
	    va - b->iova <= b->bytes - len && len <= UINT64_MAX - va;
}

/* The caller holds gpu_lock and already did the address lookup for this IB. */
static void
gpu_stale_handle(int client, const struct baldur_a840_ib *rec, unsigned i, unsigned n,
    const struct gpu_bo *b, const struct gpu_bo *at)
{
	gpu_stale_count++;
	if (gpu_stale_lines >= 24) {
		return;
	}
	gpu_stale_lines++;
	char what[96], now[96], freed[96];
	if (b) {
		snprintf(what, sizeof(what), "live, mapped at %llx+%llx", (unsigned long long)b->iova,
		    (unsigned long long)b->bytes);
	} else {
		snprintf(what, sizeof(what), "not live");
	}
	if (at) {
		snprintf(now, sizeof(now), "handle %llx (%s) %llx+%llx of client %d, mapped at fence %u",
		    (unsigned long long)(((uint64_t)at->gen << 32) | (uint64_t)(at - gpu_bos + 1)),
		    at->owned_paged ? "paged" : at->pages ? "import" : "pool", (unsigned long long)at->iova, (unsigned long long)at->bytes,
		    at->client, at->map_seq);
	} else {
		snprintf(now, sizeof(now), "no buffer");
	}
	snprintf(freed, sizeof(freed), "not among the last %u frees", GPU_FREED);
	for (uint32_t k = 1; k <= GPU_FREED && k <= gpu_freed_next; k++) {
		const struct gpu_freed *f = &gpu_freed[(gpu_freed_next - k) % GPU_FREED];
		if (f->handle == rec->handle && f->client == client) {
			uint64_t ns;
			absolutetime_to_nanoseconds(mach_absolute_time() - f->abs, &ns);
			snprintf(freed, sizeof(freed), "freed %llu ms ago at fence %u (%llx+%llx)",
			    (unsigned long long)(ns / NSEC_PER_MSEC), f->seq, (unsigned long long)f->iova,
			    (unsigned long long)f->bytes);
			break;
		}
	}
	printf("[BALDUR-A840] STALE: client %d (%s) next fence %u IB %u of %u %llx+%llu: handle %llx %s; "
	    "addr in %s; %s; %llu such IBs\n", client, gpu_clients[client].name,
	    gpu_seqno + 1, i, n, (unsigned long long)rec->iova, (unsigned long long)rec->bytes,
	    (unsigned long long)rec->handle, what, now, freed, (unsigned long long)gpu_stale_count);
}

/* Boot-time choice: 0 global fence only, 1 pre-rotation diagnostics,
 * 2 physical page fences for the independent desktop. Both active modes
 * advertise the same legacy method-19 ABI. */
static int
gpu_writer_mode(void)
{
	static int cached = -1;
	int mode = __atomic_load_n(&cached, __ATOMIC_RELAXED);
	if (mode < 0) {
		int arg = 0;
		if (PE_parse_boot_argn("tb-wr", &arg, sizeof(arg)))
			mode = (arg == 1 || arg == 2) ? arg : 0;
		else
			mode = PE_parse_boot_argn("tb-tpg", &arg, sizeof(arg)) && arg == 2 ? 2 : 0;
		__atomic_store_n(&cached, mode, __ATOMIC_RELAXED);
	}
	return mode;
}

bool
baldur_a840_writers_enabled(void)
{
	return gpu_writer_mode() != 0;
}

bool
baldur_a840_frame_fences_enabled(void)
{
	return gpu_writer_mode() == 2;
}

struct gpu_surface_key {
	uint64_t first, mid, last;
};
struct gpu_write_sample {
	uint32_t seq, n;
	int client;
	bool complete;
	/* Modes never change at runtime. Keep handles with their generations,
	 * never BO pointers. Three diagnostic pages cannot disprove an alias. */
	union {
		struct gpu_surface_key imported[8];     /* mode 1 */
		struct baldur_a840_access ranges[60];   /* mode 2 */
	};
};
static struct gpu_write_sample gpu_writes[GPU_HIST];
static uint32_t gpu_write_traced, gpu_write_complete, gpu_write_imports;

static void
gpu_note_writes(int client, uint32_t seq, const void *accesses, unsigned count, bool complete, bool observe)
{
	struct gpu_write_sample *s = &gpu_writes[seq % GPU_HIST];
	s->seq = seq;
	s->n = 0;
	s->complete = false;
	s->client = client;
	if (!accesses) return;
	if (observe) gpu_write_traced++;
	if (!complete || !count || count > sizeof(s->ranges) / sizeof(s->ranges[0])) return;
	for (unsigned i = 0; i < count; i++) {
		struct baldur_a840_access a;
		memcpy(&a, (const uint8_t *)accesses + i * sizeof(a), sizeof(a));
		const struct gpu_bo *b = gpu_bo_get(client, a.handle);
		const unsigned pages = a.pages_and_flags & 0x3fffffffu;
		if (!b || (!observe && !b->iova) || !pages || !(a.pages_and_flags >> 30) ||
		    (uint64_t)a.offset_pages + pages > (b->bytes >> 12)) return;
		if (!(a.pages_and_flags & 0x80000000u)) continue;
		if (b->readonly || !(b->perm & 2u)) return;
		if (!b->pages || b->owned_paged) continue;
		if (!observe) {
			s->ranges[s->n++] = a;
			continue;
		}
		/* The existing pre-rotation statistics only sample whole imports. */
		if (a.offset_pages || pages != (b->bytes >> 12) ||
		    s->n >= sizeof(s->imported) / sizeof(s->imported[0])) return;
		s->imported[s->n++] = (struct gpu_surface_key){
			b->pages[0], b->pages[pages / 2], b->pages[pages - 1]
		};
	}
	s->complete = true;
	if (!observe) return;
	gpu_write_complete++;
	gpu_write_imports += s->n;
}

/* Sorted physical 4 KiB page numbers are shared across task and GPU address
 * spaces. Search once per contiguous run, including both end pages. */
static bool
gpu_frame_overlaps(const uint32_t *pfns, unsigned count, uint64_t first, uint64_t last)
{
	if (first > pfns[count - 1] || last < pfns[0]) return false;
	unsigned lo = 0, hi = count;
	while (lo < hi) {
		const unsigned mid = lo + (hi - lo) / 2;
		if (pfns[mid] < first) lo = mid + 1;
		else hi = mid;
	}
	return lo < count && pfns[lo] <= last;
}

/* Under gpu_lock, each result applies to just one ring submission.
 * 0: unknown, 1: source writer, 2: proved disjoint. */
static int
gpu_frame_job(uint32_t seq, const uint32_t *pfns, unsigned count, unsigned *budget)
{
	const struct gpu_write_sample *s = &gpu_writes[seq % GPU_HIST];
	if (s->seq != seq || !s->complete || !gpu_client_open_locked(s->client)) return 0;
	for (unsigned j = 0; j < s->n; ++j) {
		const struct baldur_a840_access *a = &s->ranges[j];
		const struct gpu_bo *b = gpu_bo_get(s->client, a->handle);
		const unsigned pages = a->pages_and_flags & 0x3fffffffu;
		if (!b || !b->pages || b->owned_paged || !b->iova || b->readonly || !(b->perm & 2u) ||
		    (uint64_t)a->offset_pages + pages > (b->bytes >> 12) || pages > *budget) return 0;
		*budget -= pages;
		const uint64_t *pa = b->pages + a->offset_pages;
		for (unsigned i = 0; i < pages;) {
			const uint64_t first = pa[i++];
			if (!first || (first & 4095u) || (first >> 12) > UINT32_MAX) return 0;
			uint64_t last = first;
			while (i < pages && pa[i] == last + 4096u) last = pa[i++];
			if (gpu_frame_overlaps(pfns, count, first >> 12, last >> 12)) return 1;
		}
	}
	return 2;
}

/* The display owns a stable page list for this call. Capture the published
 * tail and real completion together, excluding submit's doorbell-to-publish
 * window. A busy scheduler means retry, never permission to copy.
 *
 * Drop only a contiguous suffix of proved disjoint jobs. An unknown job
 * and every earlier job must still retire, even after a partial reduction. */
int
baldur_a840_frame_fence(const uint32_t *sorted_pfns, unsigned count,
    uint32_t *target, uint32_t *retired, uint32_t *tail)
{
	if (!target || !retired || !tail || !baldur_a840_ready()) return -1;
	bool indexed = sorted_pfns && count && count <= 16384 && sorted_pfns[0] && baldur_a840_frame_fences_enabled();
	for (unsigned i = 1; indexed && i < count; ++i)
		indexed = sorted_pfns[i - 1] <= sorted_pfns[i];
	if (!lck_mtx_try_lock(&gpu_lock)) return -1;
	const uint32_t submitted = baldur_a840_issued(), done = gpu_retired();
	uint32_t fence = submitted;
	int result = 0;
	if ((int32_t)(submitted - done) <= 0) {
		result = 2;
	} else if (indexed && gpu_pool_bytes && gpu_pool_bytes - 1 <= UINT64_MAX - gpu_pool_pa &&
	    !gpu_frame_overlaps(sorted_pfns, count, gpu_pool_pa >> 12, (gpu_pool_pa + gpu_pool_bytes - 1) >> 12)) {
		/* Manifests describe host imports only. A source touching the
		 * private BO pool must always wait for the global tail. */
		unsigned budget = 16384; /* At most 64 MiB of page identities per snapshot. */
		while (fence != done && submitted - fence < GPU_HIST) {
			const int job = gpu_frame_job(fence, sorted_pfns, count, &budget);
			if (job != 2) {
				result = job;
				break;
			}
			--fence;
		}
		if (fence == done) result = 2;
	}
	lck_mtx_unlock(&gpu_lock);
	*tail = submitted;
	*retired = done;
	*target = fence;
	return result;
}

enum gpu_writer_result {
	GPU_WRITER_IDLE, GPU_WRITER_MATCH, GPU_WRITER_OTHER, GPU_WRITER_UNKNOWN, GPU_WRITER_BUSY, GPU_WRITER_RESULTS
};

static enum gpu_writer_result
gpu_check_writes(struct gpu_surface_key k, uint32_t submitted, uint32_t retired, uint32_t *writer)
{
	const uint32_t pending = submitted - retired;
	if (!k.first || !k.mid || !k.last || pending > GPU_HIST) return GPU_WRITER_UNKNOWN;
	if (!pending) return GPU_WRITER_IDLE;
	bool match = false;
	for (unsigned i = 0; i < pending; i++) {
		const uint32_t seq = submitted - i;
		const struct gpu_write_sample *s = &gpu_writes[seq % GPU_HIST];
		if (!s->complete || s->seq != seq) return GPU_WRITER_UNKNOWN;
		for (unsigned j = 0; j < s->n; j++) {
			const struct gpu_surface_key *w = &s->imported[j];
			const unsigned hits = (w->first == k.first) + (w->mid == k.mid) + (w->last == k.last);
			if (hits && hits != 3) return GPU_WRITER_UNKNOWN;
			/* Newest to oldest. Keep the last producer in submission order. */
			if (hits == 3 && !match) {
				*writer = seq;
				match = true;
			}
		}
	}
	return match ? GPU_WRITER_MATCH : GPU_WRITER_OTHER;
}

void
baldur_a840_observe_source(uint64_t first, uint64_t mid, uint64_t last)
{
	if (gpu_writer_mode() != 1 || !baldur_a840_ready()) return;
	static uint32_t offers, samples, buckets[GPU_WRITER_RESULTS];
	const uint32_t offer = __atomic_add_fetch(&offers, 1u, __ATOMIC_RELAXED);
	enum gpu_writer_result result = GPU_WRITER_BUSY;
	if (lck_mtx_try_lock(&gpu_lock)) {
		const uint32_t submitted = baldur_a840_issued();
		const uint32_t retired = gpu_retired();
		uint32_t writer = 0;
		result = gpu_check_writes((struct gpu_surface_key){first, mid, last}, submitted, retired, &writer);
		if (result == GPU_WRITER_MATCH || result == GPU_WRITER_OTHER) {
			/* Track both the writer and other submissions queued in front
			 * of rotation. Never label an incomplete or aliased manifest. */
			for (uint32_t i = 0; i < submitted - retired; ++i) {
				const uint32_t seq = submitted - i;
				struct gpu_hist *h = &gpu_hist[seq % GPU_HIST];
				if (h->seq != seq || h->post.offer) continue;
				h->post.offer = offer;
				h->post.writer = writer;
				h->post.tail = submitted;
			}
		}
		lck_mtx_unlock(&gpu_lock);
	}
	__atomic_add_fetch(&buckets[result], 1u, __ATOMIC_RELAXED);
	uint32_t n = __atomic_add_fetch(&samples, 1u, __ATOMIC_RELAXED);
	if (n == 60 || n % 600 == 0) {
		printf("[BALDUR-A840] pre-rotate offers=%u idle=%u pending_match=%u pending_other=%u unknown=%u busy=%u\n",
		    n, __atomic_load_n(&buckets[GPU_WRITER_IDLE], __ATOMIC_RELAXED),
		    __atomic_load_n(&buckets[GPU_WRITER_MATCH], __ATOMIC_RELAXED),
		    __atomic_load_n(&buckets[GPU_WRITER_OTHER], __ATOMIC_RELAXED),
		    __atomic_load_n(&buckets[GPU_WRITER_UNKNOWN], __ATOMIC_RELAXED),
		    __atomic_load_n(&buckets[GPU_WRITER_BUSY], __ATOMIC_RELAXED));
	}
}

/* R169: Software dual-priority admission & pacing on the single hardware FIFO.
 * gpu_lock protects admission through the real doorbell. Weighted R W R W R N
 * guarantees baldur-rotate & WindowServer never sit behind 5-11 game frames. */
enum { SQ_N, SQ_W, SQ_R };
struct sq_wait { struct sq_wait *next; };
static struct sq_wait *sq[3];
static int sq_mode = 1;
static bool sq_rot;
static unsigned sq_ws;
static uint32_t sq_max, sq_count;

static int
sq_ctl SYSCTL_HANDLER_ARGS
{
	(void)arg1; (void)arg2;
	lck_mtx_lock(&gpu_lock);
	int v = sq_mode;
	lck_mtx_unlock(&gpu_lock);
	int e = sysctl_handle_int(oidp, &v, 0, req);
	if (e || !req->newptr) return e;
	if ((unsigned)v > 2u) return EINVAL;
	lck_mtx_lock(&gpu_lock);
	if (v != sq_mode) sq_count = sq_max = 0;
	sq_mode = v;
	if (!v) { sq_rot = false; sq_ws = 0; }
	thread_wakeup((event_t)sq);
	thread_wakeup((event_t)&gpu_fence_chan);
	lck_mtx_unlock(&gpu_lock);
	return 0;
}
SYSCTL_PROC(_hw, OID_AUTO, baldur_gpu_pace, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    NULL, 0, sq_ctl, "I", "0 legacy FIFO, 1 strict display priority, 2 pipelined");

static int
sq_admit(int c, uint64_t epoch, unsigned k, uint32_t size, uint32_t need, bool *slept)
{
	struct sq_wait me = {0}, **p = &sq[k];
	while (*p) p = &(*p)->next;
	*p = &me;
	uint64_t end, tick;
	clock_interval_to_deadline(1000, NSEC_PER_MSEC, &end);
	nanoseconds_to_absolutetime(250 * NSEC_PER_USEC, &tick);
	int err = 0;
	for (;;) {
		if (!gpu_client_open_locked(c) || gpu_clients[c].epoch != epoch) { err = ENXIO; break; }
		uint64_t now = mach_absolute_time();
		if (now >= end) { err = EBUSY; break; }
		unsigned pick = sq[SQ_W] && (!sq[SQ_N] || sq_ws < 2u) ? SQ_W : SQ_N;
		if (sq[SQ_R] && (!sq_rot || !sq[pick])) pick = SQ_R;
		bool turn = sq[k] == &me && (!sq_mode || pick == k);
		uint32_t done = turn ? gpu_retired() : 0, d = gpu_seqno - done;
		bool own = gpu_clients[c].has_fence && gpu_seqno - gpu_clients[c].fence < d;
		bool credit = d < (k == SQ_R ? 2u : (unsigned)sq_mode) &&
		    (!own || (k == SQ_N && sq_mode == 2));
		if (turn && (!sq_mode || credit) &&
		    ((gpu_rptr_shadow() - ring_wptr - 1u) & (size - 1u)) >= need) break;
		event_t ev = turn ? (event_t)&gpu_fence_chan : (event_t)sq;
		(void)assert_wait_deadline(ev, THREAD_UNINT, MIN(end, now + (turn ? tick : 8u * tick)));
		if (turn && gpu_retired() != done) {
			(void)clear_wait(current_thread(), THREAD_AWAKENED);
			continue;
		}
		*slept = true;
		lck_mtx_unlock(&gpu_lock);
		thread_block(THREAD_CONTINUE_NULL);
		lck_mtx_lock(&gpu_lock);
	}
	p = &sq[k];
	while (*p != &me) p = &(*p)->next;
	*p = me.next;
	if (sq[0] || sq[1] || sq[2]) thread_wakeup((event_t)sq);
	return err;
}

int
baldur_a840_submit(int client, const void *records, unsigned n, uint64_t *fence)
{
	return baldur_a840_submit_traced(client, records, n, fence, NULL, 0, false);
}

int
baldur_a840_submit_traced(int client, const void *records, unsigned n, uint64_t *fence,
    const void *accesses, unsigned count, bool complete)
{
	if (client < 0 || client >= (int)GPU_MAX_CLIENTS || !records || !fence || !n || n > GPU_MAX_IBS) {
		return EINVAL;
	}
	const uint64_t t0 = mach_absolute_time();
	/* The ring and history copy all entries before gpu_lock is released. */
	static uint64_t ib[GPU_MAX_IBS];
	static uint32_t dw[GPU_MAX_IBS];
	uint32_t first = 0;
	unsigned fallback = 0;
	int err = 0;
	lck_mtx_lock(&gpu_lock);
	if (!gpu_client_open_locked(client)) {
		lck_mtx_unlock(&gpu_lock);
		return ENXIO;
	}
	const uint64_t epoch = gpu_clients[client].epoch;
	const uint32_t size = (uint32_t)(gpu_bufs[0].bytes / 4), need = 128 + 4 * n;
	/* Wait for ring space BEFORE reading BO handles; drop gpu_lock during
	 * sleep so WindowServer/rotate/other clients are never stalled up to 1s. */
	unsigned lane = SQ_N;
	uint32_t base = 0;
	bool slept = false;
	for (unsigned waited_ms = 0; ; ) {
		if (sq_mode || sq[0] || sq[1] || sq[2]) {
			const char *name = gpu_clients[client].name;
			lane = !strcmp(name, "baldur-rotate") ? SQ_R :
			    !strcmp(name, "WindowServer") ? SQ_W : SQ_N;
			if (lane == SQ_R) base = gpu_retired();
			err = sq_admit(client, epoch, lane, size, need, &slept);
			break;
		}
		uint32_t rptr = gpu_rptr_shadow();
		if (((rptr - ring_wptr - 1) & (size - 1)) >= need) {
			break;
		}
		if (waited_ms == 0) {
			bool fast_ok = false;
			for (unsigned s = 0; s < 20u; s++) {
				delay(10);
				rptr = gpu_rptr_shadow();
				if (((rptr - ring_wptr - 1) & (size - 1)) >= need) {
					fast_ok = true;
					break;
				}
			}
			if (fast_ok) break;
		}
		if (waited_ms >= 1000u) {
			err = EBUSY;
			break;
		}
		lck_mtx_unlock(&gpu_lock);
		gpu_sleep(1);
		waited_ms++;
		lck_mtx_lock(&gpu_lock);
		if (!gpu_client_open_locked(client) || gpu_clients[client].epoch != epoch) {
			lck_mtx_unlock(&gpu_lock);
			return ENXIO;
		}
	}
	for (unsigned i = 0; !err && i < n; i++) {
		struct baldur_a840_ib rec;
		memcpy(&rec, (const uint8_t *)records + i * sizeof(rec), sizeof(rec));
		if ((rec.iova & 3) || !rec.bytes || (rec.bytes & 3) || rec.bytes / 4 > 0xfffff ||
		    rec.bytes > UINT64_MAX - rec.iova) {
			err = EINVAL;
			break;
		}
		const struct gpu_bo *b = gpu_bo_get(client, rec.handle);
		if (!gpu_bo_contains(b, rec.iova, rec.bytes)) {
			const struct gpu_bo *at = gpu_bo_at(rec.iova, rec.bytes);
			if (slept || (sq_mode && at && at->freeing)) { err = EINVAL; break; }
			gpu_stale_handle(client, &rec, i, n, b, at);
			b = at;
			fallback++;
		}
		if (!b || b->client != client || !(b->perm & 1)) {
			err = EINVAL;
			break;
		}
		if (!i && !b->pages) {
			/* The first packet selects CP_THREAD_CONTROL (BR only or BR + BV). */
			const uint64_t off = b->off + (rec.iova - b->iova);
			gpu_pool_sync(off, 4, true);
			const vm_offset_t fv = gpu_pool_map(off, 4);
			first = fv ? *(const volatile uint32_t *)fv : 0;
			gpu_pool_unmap(fv, off, 4);
		} else if (!i && b->owned_paged && b->ref) {
			const uint64_t ib_off = rec.iova - b->iova;
			const uint64_t ib_pa = b->pages[ib_off >> 12] + (ib_off & 0xfffu);
			first = baldur_a840_read_paged_u32(b->ref, ib_off, ib_pa);
		}
		ib[i] = rec.iova;
		dw[i] = (uint32_t)(rec.bytes / 4);
	}
	if (!err && gpu_flush_all()) {
		for (unsigned j = 0; j < GPU_MAX_BOS; j++) {
			struct gpu_bo *b = &gpu_bos[j];
			if (b->used && b->client == client && b->pages && !b->owned_paged && b->iova && !b->scanout) {
				for (uint64_t k = 0; k < b->bytes >> 12; k++) {
					flush_dcache64((addr64_t)b->pages[k], 0x1000, TRUE);
				}
				gpu_stat_flushed += b->bytes;
			}
		}
	}
	if (gpu_ifpc_trip) err = EIO;
	const bool guard = !err && __atomic_load_n(&gpu_ifpc_kick_mode, __ATOMIC_ACQUIRE) == 2u;
	if (guard && !gpu_oob_transient_acquire()) err = EIO;
	if (!err) {
		const uint32_t before = gpu_reuse_check(client, ib, dw, n);
		uint32_t thread = first == 0x70970001u ? 3 : 1;
		static int ctxsw = -1, last = -1;
		if (ctxsw < 0) {
			ctxsw = 1;
			(void)PE_parse_boot_argn("baldur-a840-ctxsw", &ctxsw, sizeof(ctxsw));
		}
		const bool reset = gpu_clients[client].reset || (ctxsw && last >= 0 && client != last);
		if (reset && last >= 0 && client != last) {
			IRQ_INC(gpu_switches);
			const uint32_t depth = gpu_seqno - before;
			if (depth && depth < 0x80000000u) {
				IRQ_INC(gpu_switch_pending);
				__atomic_fetch_add(&gpu_switch_depth, depth, __ATOMIC_RELAXED);
			}
		}
		last = client;
		*fence = gpu_submit(ib, dw, n, thread, reset);
		if (guard) {
			IRQ_INC(gpu_ifpc_wptr_oob_wakes);
			gpu_oob_transient_release();
		}
		if (sq_mode) {
			sq_rot = lane == SQ_R;
			if (sq_rot) { sq_count++; sq_max = MAX(sq_max, (uint32_t)*fence - 1u - base); }
			else sq_ws = lane == SQ_W ? MIN(sq_ws + 1u, 2u) : 0;
		}
		const int writers = gpu_writer_mode();
		const bool observe = writers == 1;
		const uint64_t posted = mach_absolute_time();
		if ((__atomic_load_n(&gpu_drag_mode, __ATOMIC_RELAXED) & 1u) &&
		    !strcmp(gpu_clients[client].name, "baldur-rotate")) {
			const uint32_t seq = (uint32_t)*fence, ahead = seq - 1u - before;
			const struct gpu_hist *head = &gpu_hist[(before + 1u) % GPU_HIST];
			const bool ws = ahead && ahead <= GPU_HIST && head->seq == before + 1u &&
			    (unsigned)head->client < gpu_client_limit && gpu_clients[head->client].used &&
			    !strcmp(gpu_clients[head->client].name, "WindowServer");
			gpu_drag_last = (struct gpu_drag_job){ posted, seq, ws ? (ahead == 1u ? 2u : 3u) : (ahead ? 1u : 0u),
			    __atomic_load_n(&gpu_drag_vote, __ATOMIC_ACQUIRE) };
		}
		if (writers) {
			/* IB lookup by IOVA after a stale handle cannot certify its manifest. */
			gpu_note_writes(client, (uint32_t)*fence, accesses, count, complete && !fallback, observe);
		}
		__atomic_store_n(&gpu_submitted_seqno, (uint32_t)*fence, __ATOMIC_RELEASE);
		const uint32_t retired = gpu_retired();
		gpu_status_page_publish((uint32_t)*fence, retired);
		/* Auto-promote GPU_OBSERVE -> GPU_SLEEP once 8 real fence IRQs have fired. */
		if (gpu_irq_auto_target >= GPU_SLEEP && gpu_irq_current() == GPU_OBSERVE &&
		    !IRQ_READ(gpu_irq_stop) && IRQ_READ(gpu_irq_fences) - IRQ_READ(gpu_irq_seen) >= 8u) {
			(void)gpu_irq_change(GPU_SLEEP);
		}
		struct gpu_hist *h = &gpu_hist[(uint32_t)*fence % GPU_HIST];
		*h = (struct gpu_hist){ .seq = (uint32_t)*fence, .client = client, .thread = thread, .n = n,
			                .first = first, .ib0 = ib[0], .dw0 = dw[0], .ibn = ib[n - 1], .dwn = dw[n - 1] };
		if (observe) {
			/* Consecutive doorbells under gpu_lock, not concurrent submit entry times. */
			const struct gpu_hist *prev = &gpu_hist[(h->seq - 1u) % GPU_HIST];
			h->post = (struct gpu_post){ .at = posted,
			    .gap = prev->seq == h->seq - 1u && prev->post.at ? posted - prev->post.at : 0,
			    .mhz = __atomic_load_n(&gpu_post_mhz, __ATOMIC_RELAXED), .end = ring_wptr, .reset = reset };
		}
		h->nibs = MIN(n, GPU_HIST_IBS);
		for (unsigned i = 0; i < h->nibs; i++) {
			h->ibs[i] = ib[i];
			h->dws[i] = dw[i];
		}
		gpu_clients[client].submits++;
		if (gpu_clients[client].app)
			__atomic_store_n(&ml_app_fence, (uint32_t)*fence, __ATOMIC_RELEASE);
		gpu_clients[client].fence = (uint32_t)*fence;
		gpu_clients[client].has_fence = true;
		gpu_clients[client].reset = false;
		/* t0 precedes gpu_lock, so concurrent callers can acquire it in
		 * reverse timestamp order. Use serialized doorbells for idle gaps. */
		if (gpu_last_submit_abs && posted > gpu_last_submit_abs) {
			uint64_t gap;
			absolutetime_to_nanoseconds(posted - gpu_last_submit_abs, &gap);
			uint32_t reason = gpu_gap_reason(gap);
			if ((uint32_t)*fence - retired == 3u &&
			    __atomic_load_n(&gpu_interactive_enabled, __ATOMIC_ACQUIRE))
				reason |= GPU_KICK_BACKLOG;
			if (reason) gpu_dcvs_wake(reason);
		}
		gpu_last_submit_abs = posted;
		uint64_t ns;
		absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns);
		gpu_stat_ns += ns;
		gpu_stat_max_ns = MAX(gpu_stat_max_ns, ns);
		gpu_stat_ibs += n;
		gpu_stat_fast += n - fallback;
		gpu_stat_fallback += fallback;
		if (++gpu_stat_submits % 500 == 0) {
			if (sq_mode) printf("[BALDUR-A840] pace=%d rotations=%u max_ahead=%u\n", sq_mode, sq_count, sq_max);
			sq_count = sq_max = 0;
			const uint64_t waits = __atomic_exchange_n(&gpu_stat_waits, 0, __ATOMIC_RELAXED);
			const uint64_t wait_ns = __atomic_exchange_n(&gpu_stat_wait_ns, 0, __ATOMIC_RELAXED);
			const uint64_t peak_ns = __atomic_exchange_n(&gpu_stat_wait_max_ns, 0, __ATOMIC_RELAXED);
			const uint64_t timeouts = __atomic_exchange_n(&gpu_stat_timeouts, 0, __ATOMIC_RELAXED);
			printf("[BALDUR-A840] SUBMIT: %llu submissions, avg %llu us, max %llu us, %llu IBs each, "
			    "flushed %llu MiB each (flushall %d)\n",
			    (unsigned long long)gpu_stat_submits, (unsigned long long)(gpu_stat_ns / 500 / 1000),
			    (unsigned long long)(gpu_stat_max_ns / 1000), (unsigned long long)(gpu_stat_ibs / 500),
			    (unsigned long long)(gpu_stat_flushed / 500 >> 20), gpu_flush_all());
			printf("[BALDUR-A840] SUBMIT: fast_ibs=%llu fallback_ibs=%llu waits=%llu wait_us=%llu "
			    "wait_max_us=%llu timeouts=%llu\n", (unsigned long long)gpu_stat_fast,
			    (unsigned long long)gpu_stat_fallback, (unsigned long long)waits,
			    (unsigned long long)(wait_ns / 1000), (unsigned long long)(peak_ns / 1000),
			    (unsigned long long)timeouts);
			if (observe) {
				printf("[BALDUR-A840] writers last500 manifest=%u complete=%u imported_writes=%u\n",
				    gpu_write_traced, gpu_write_complete, gpu_write_imports);
				gpu_write_traced = gpu_write_complete = gpu_write_imports = 0;
			}
			gpu_stat_fast = gpu_stat_fallback = 0;
			gpu_stat_ns = gpu_stat_max_ns = gpu_stat_flushed = gpu_stat_ibs = 0;
		}
	}
	lck_mtx_unlock(&gpu_lock);
	return err;
}

uint64_t
baldur_a840_timestamp(void)
{
	/* Read GMU CX-domain ALWAYS_ON_COUNTER (19.2 MHz, safe while GX collapsed in IFPC). */
	if (!gpu_gmu) return 0;
	uint32_t hi = gmu_rd(BALDUR_A840_GMU_ALWAYS_ON_COUNTER_H);
	uint32_t lo = gmu_rd(BALDUR_A840_GMU_ALWAYS_ON_COUNTER_L);
	uint32_t hi2 = gmu_rd(BALDUR_A840_GMU_ALWAYS_ON_COUNTER_H);
	if (hi2 != hi) {
		lo = gmu_rd(BALDUR_A840_GMU_ALWAYS_ON_COUNTER_L);
	}
	return ((uint64_t)hi2 << 32) | lo;
}

/* ---- level 15: the rest of a8xx hw_init ------------------------------------------------ */

#define CP_APERTURE_PIPE(p)   ((uint32_t)(p) << 12)
#define PIPE_NONE 0u
#define PIPE_BR   1u
#define PIPE_BV   2u

struct gpu_pipe_reg {
	uint32_t off, val, pipes;
};

/* TB323FU Gen8.2. Keep RB debug in both BR and BV. The SP
 * overrides below are part of the IFPC-only restore list. */
static const struct gpu_pipe_reg a840_nonctxt[] = {
	{ 0x00814, 0x00000101, 0x1 },
	{ 0x08702, 0x00000800, 0x6 },
	{ 0x08600, 0x00200000, 0x6 },
	{ 0x09e0a, 0x00000001, 0x6 },
	{ 0x09e0d, 0x10010000, 0x6 },
	{ 0x09e64, 0x00000002, 0x6 },
	{ 0x09e50, 0x00000003, 0x6 },
	{ 0x09f20, 0x00000200, 0x6 },
	{ 0x09e22, 0x00500000, 0x6 },
	{ 0x09e23, 0x00500050, 0x6 },
	{ 0x08e01, 0x00000020, 0x6 },
	{ 0x08e07, 0x00000068, 0x2 },
	{ 0x08e06, 0x00002200, 0x2 },
	{ 0x08e04, 0x00020000, 0x6 },
	{ 0x08e09, 0x12000000, 0x2 },
	{ 0x08f01, 0x00000007, 0x2 },
	{ 0x08f02, 0x00004000, 0x2 },
	{ 0x00440, 0x00000001, 0x1 },
	{ 0x00500, 0x00000001, 0x1 },
	{ 0x005ec, 0x00000001, 0x1 },
	{ 0x0007d, 0x70809060, 0x1 },
	{ 0x0007e, 0x30000000, 0x1 },
	{ 0x00010, 0x00000030, 0x1 },
	{ 0x00011, 0x00000030, 0x1 },
	{ 0x0002f, 0x0fffffff, 0x1 },
	{ 0x00008, 0x22122212, 0x1 },
	{ 0x0009d, 0x00000040, 0x1 },
	{ 0x0ae03, 0x04000000, 0x1 },
	{ 0x0ae05, 0x00000008, 0x1 },
	{ 0x0ae09, 0x00c20800, 0x1 },
	{ 0x0ae0a, 0x00300000, 0x1 },
	{ 0x0ae0f, 0x0000003f, 0x1 },
	{ 0x0ae6c, 0x00004000, 0x1 },
	{ 0x0ae73, 0x00020000, 0x1 },
	{ 0x0ae74, 0x01000000, 0x1 },
	{ 0x0ae76, 0x00000080, 0x1 },
	{ 0x0ae6b, 0x00000080, 0x1 },
	{ 0x0ae6d, 0x0001ff00, 0x1 },
	{ 0x0b600, 0x10100000, 0x1 },
	{ 0x0b602, 0x04000720, 0x1 },
	{ 0x00e01, 0x80080000, 0x1 },
	{ 0x00f01, 0x00001000, 0x1 },
	{ 0x00f02, 0x00000800, 0x1 },
	{ 0x00e12, 0x010240e0, 0x1 },
	{ 0x00e10, 0x00000020, 0x1 },
	{ 0x0a600, 0x00008000, 0x6 },
	{ 0x0a639, 0x00500050, 0x6 },
	{ 0x0a63a, 0x00600060, 0x6 },
	{ 0x0a63b, 0x00200020, 0x6 },
	{ 0x0a63c, 0x00000020, 0x6 },
	{ 0x09741, 0x00000001, 0x6 },
};

#define PROT_RO(r, l)  ((((uint32_t)(l) & 0x3fff) << 18) | ((uint32_t)(r) & 0x3ffff))
#define PROT_NA(r, l)  ((1u << 31) | PROT_RO(r, l))
static const uint32_t a840_protect[] = {
	PROT_RO(0x00008, 0x039b), PROT_RO(0x003b4, 0x008b), PROT_NA(0x00440, 0x001f),
	PROT_RO(0x00580, 0x005f), PROT_NA(0x005e0, 0x011f), PROT_RO(0x0074a, 0x0005),
	PROT_RO(0x00759, 0x001b), PROT_NA(0x00775, 0x000a), PROT_RO(0x00789, 0x0000),
	PROT_RO(0x0078c, 0x0013), PROT_NA(0x00800, 0x0029), PROT_NA(0x00837, 0x00af),
	PROT_RO(0x008e7, 0x00c9), PROT_NA(0x008ec, 0x00c3), PROT_NA(0x009b1, 0x0250),
	PROT_NA(0x00c07, 0x0008), PROT_RO(0x00ce0, 0x0001), PROT_RO(0x00df0, 0x0000),
	PROT_NA(0x00df1, 0x0000), PROT_NA(0x00e01, 0x0000), PROT_NA(0x00e03, 0x1fff),
	PROT_NA(0x03c00, 0x00c5), PROT_RO(0x03cc6, 0x0039), PROT_NA(0x03d00, 0x1fff),
	PROT_NA(0x08600, 0x01ff), PROT_NA(0x08e00, 0x00ff), PROT_RO(0x08f00, 0x0000),
	PROT_NA(0x08f01, 0x01be), PROT_NA(0x09600, 0x01ff), PROT_RO(0x0981a, 0x02e5),
	PROT_NA(0x09e00, 0x01ff), PROT_NA(0x0a600, 0x01ff), PROT_NA(0x0a82e, 0x0000),
	PROT_NA(0x0ae00, 0x0000), PROT_NA(0x0ae02, 0x0004), PROT_NA(0x0ae08, 0x0006),
	PROT_NA(0x0ae10, 0x00bf), PROT_RO(0x0aed0, 0x002f), PROT_NA(0x0af00, 0x027f),
	PROT_NA(0x0b600, 0x1fff), PROT_NA(0x0dc00, 0x1fff), PROT_RO(0x0fc00, 0x1fff),
	PROT_NA(0x18400, 0x003f), PROT_RO(0x18440, 0x013f), PROT_NA(0x18580, 0x1fff),
	PROT_NA(0x1b400, 0x1fff), PROT_NA(0x1f400, 0x0477), PROT_RO(0x1f878, 0x0507),
	PROT_NA(0x1f930, 0x0329), PROT_NA(0x1fd80, 0x1fff), PROT_NA(0x27800, 0x007f),
	PROT_RO(0x27880, 0x0385), PROT_NA(0x27882, 0x0009), PROT_NA(0x27c06, 0x0000),
};

_Static_assert(sizeof(a840_protect) / sizeof(a840_protect[0]) == BALDUR_A840_IFPC_PROTECT_COUNT,
    "Initial protection programming and IFPC restore must cover the same spans");

static const uint32_t a8xx_bicubic[20] = {
	0x00000000, 0x3fe05ff4, 0x3fa0ebee, 0x3f5193ed, 0x3f0243f0, 0x00000000, 0x3fd093e8, 0x3f4133dc,
	0x3ea1dfdb, 0x3e0283e0, 0x0000ac2b, 0x0000f01d, 0x00114412, 0x0021980a, 0x0051ec05, 0x0000380e,
	0x3ff09001, 0x3fc10bfa, 0x3f9193f7, 0x3f7227f7,
};

static void
gw64(uint32_t dw, uint64_t v)
{
	gw(dw, (uint32_t)v);
	gw(dw + 1, (uint32_t)(v >> 32));
}

static void
gw_pipe(uint32_t pipe, uint32_t dw, uint32_t v)
{
	gw(CP_APERTURE_CNTL_HOST, CP_APERTURE_PIPE(pipe));
	gw(dw, v);
}

static uint32_t
gr_pipe(uint32_t pipe, uint32_t dw)
{
	gw(CP_APERTURE_CNTL_HOST, CP_APERTURE_PIPE(pipe));
	return gr(dw);
}

static void
gpu_level15(void)
{
	const uint64_t gmem_min = 64ull << 20, trap = 0x1fffffffff000ull;
	gpu_step("hw_init rest: GMEM range, UCHE trap, UBWC, non-context list, protection, masks");
	gw(CP_APERTURE_CNTL_HOST, 0);
	gw(0x19e, 0xffffffff);
	gw64(0xf08, gmem_min);
	gw64(0xae10, gmem_min);
	gw64(0xe08, trap);
	gw64(0xe06, trap);
	gw64(0xf06, trap);
	gw64(0xf04, trap);
	gw(0x460, 1);
	gw(0x8d0, 1);

	gw_pipe(PIPE_BV, 0x8700, 0x60);
	gw_pipe(PIPE_BR, 0x8700, 0x60);
	gw_pipe(PIPE_BR, 0x8e08, 0x46);
	gw_pipe(PIPE_BR, 0x8f00, 0x28046);
	gw(CP_APERTURE_CNTL_HOST, 0);
	gw(0xae02, 0x26);
	gw(0xb604, 0x06);

	for (unsigned i = 0; i < 20; i++) {
		gw(0xb606 + i, a8xx_bicubic[i]);
	}
	gw(0xe11, (1u << 7) | 1);

	for (uint32_t pipe = PIPE_NONE; pipe <= PIPE_BV; pipe++) {
		gw(CP_APERTURE_CNTL_HOST, CP_APERTURE_PIPE(pipe));
		for (unsigned i = 0; i < sizeof(a840_nonctxt) / sizeof(a840_nonctxt[0]); i++) {
			if (a840_nonctxt[i].pipes & (1u << pipe)) {
				gw(a840_nonctxt[i].off, a840_nonctxt[i].val);
			}
		}
	}
	gw(CP_APERTURE_CNTL_HOST, 0);

	gw(0x2f, (1u << 30) | 0xcfffff);
	gw(0x58f, 1u << 30);

	const uint32_t cntl = 0xffff000b, n = sizeof(a840_protect) / sizeof(a840_protect[0]);
	gw_pipe(PIPE_BR, 0x84e, cntl);
	gw_pipe(PIPE_BV, 0x84e, cntl);
	gw(CP_APERTURE_CNTL_HOST, 0);
	for (unsigned i = 0; i < n; i++) {
		gw(baldur_a840_protect_reg(i), a840_protect[i]);
	}
	gw_pipe(PIPE_BR, 0x8af, a840_protect[n - 1]);
	gw_pipe(PIPE_BV, 0x8af, a840_protect[n - 1]);

	gw_pipe(PIPE_BR, 0x8e50, 1);
	static const uint32_t pipes[] = { 1, 2, 4, 5, 6, 7 };
	for (unsigned i = 0; i < sizeof(pipes) / sizeof(pipes[0]); i++) {
		gw_pipe(pipes[i], 0x8b8, 0x7e83f7f);
		gw_pipe(pipes[i], 0x8b4, 0x77f);
	}
	gw(CP_APERTURE_CNTL_HOST, 0);
	gw(0x8b6, 0x7f007f);
	gw(RBBM_INT_0_MASK, 0x33d283c2);

	if (gpu_zap_ok) {
		gw_pipe(PIPE_BR, 0x8e09, 0x12000000);
	}
	gw(CP_APERTURE_CNTL_HOST, 0);

	uint32_t br_gras = gr_pipe(PIPE_BR, 0x8700), br_ccu = gr(0x8e08), br_cmp = gr(0x8f00);
	uint32_t br_prot = gr(0x84e), br_gmemp = gr(0x8e09);
	uint32_t bv_prot = gr_pipe(PIPE_BV, 0x84e);
	gw(CP_APERTURE_CNTL_HOST, 0);
	printf("[BALDUR-A840]: hw_init rest: gmem min %08x%08x trap %08x%08x ubwc gras %x ccu %x cmp %x sp %x tpl1 %x\n",
	    gr(0xf09), gr(0xf08), gr(0xe09), gr(0xe08), br_gras, br_ccu, br_cmp, gr(0xae02), gr(0xb604));
	printf("[BALDUR-A840]: hw_init rest: protect cntl br %08x bv %08x global[0] %08x [%u] %08x gmem_protect %08x "
	    "int masks %08x %08x uche_mode %08x gbif_cx %08x\n", br_prot, bv_prot, gr(0x850),
	    baldur_a840_protect_reg(n - 1) - 0x850u, gr(baldur_a840_protect_reg(n - 1)),
	    br_gmemp, gr(RBBM_INT_0_MASK), gr(0x8b6), gr(0xe01), gr(0x3c00));
}

/* Gen8.2 AO mode in the downstream boot profile. RBBM load follows a8xx_set_hwcg.
 *
 * MUST run STRICTLY AFTER baldur_a840_ifpc_pack_pwrup() (a8xx_gpu.c:850-856) so
 * all GX register values are sampled while clocks are ungated! */
static void
gpu_enable_hwcg(void)
{
	uint32_t hwcg_en = 1u;
	(void)PE_parse_boot_argn("baldur-gpu-hwcg", &hwcg_en, sizeof(hwcg_en));
	bool hwcg_txdone = false;
	if (hwcg_en != 0u) {
		gmu_wr(BALDUR_A840_GMU_CGC_MODE_CNTL, baldur_a840_cgc_mode(gmu_boot_policy));
		gmu_wr(BALDUR_A840_GMU_CGC_DELAY_CNTL, BALDUR_A840_GMU_CGC_DELAY_VAL);
		gmu_wr(BALDUR_A840_GMU_CGC_HYST_CNTL, BALDUR_A840_GMU_CGC_HYST_VAL);
		gw(BALDUR_A840_RBBM_CLOCK_CNTL_GLOBAL, 1u);
		gw(BALDUR_A840_RBBM_CGC_GLOBAL_LOAD_CMD, 1u);
		gw(BALDUR_A840_RBBM_CGC_P2S_TRIG_CMD, 1u);
		for (unsigned t = 0; t < 100u; ++t) {
			if ((gr(BALDUR_A840_RBBM_CGC_P2S_STATUS) & BALDUR_A840_RBBM_CGC_P2S_TXDONE) != 0u) {
				hwcg_txdone = true;
				break;
			}
			gpu_spin_us(1);
		}
		if (hwcg_txdone) {
			gw(BALDUR_A840_RBBM_CLOCK_CNTL_GLOBAL, 0u);
			__atomic_store_n(&gpu_hwcg_enabled, 1u, __ATOMIC_RELEASE);
		} else {
			printf("[BALDUR-A840]: WARNING: RBBM_CGC_P2S_STATUS TXDONE poll failed (status=%08x)\n",
			    gr(BALDUR_A840_RBBM_CGC_P2S_STATUS));
		}
	} else {
		gmu_wr(BALDUR_A840_GMU_CGC_MODE_CNTL, 0u);
		gmu_wr(BALDUR_A840_GMU_CGC_DELAY_CNTL, 0u);
		gmu_wr(BALDUR_A840_GMU_CGC_HYST_CNTL, 0u);
		gw(BALDUR_A840_RBBM_CLOCK_CNTL_GLOBAL, 1u);
		gw(BALDUR_A840_RBBM_CGC_GLOBAL_LOAD_CMD, 0u);
		gw(GBIF_CX_CONFIG, baldur_a840_gbif_gate_off(gr(GBIF_CX_CONFIG), gmu_boot_policy));
		__atomic_store_n(&gpu_hwcg_enabled, 0u, __ATOMIC_RELEASE);
	}
	printf("[BALDUR-A840]: HWCG=%u(tx=%u) gbif_cx=%08x\n",
	    hwcg_en, hwcg_txdone ? 1u : 0u, gr(0x3c00));
}

static uint32_t
gpu_ifpc_pack_rd(void *ctx, uint32_t reg)
{
	(void)ctx;
	return gr(reg);
}

static void
gpu_ifpc_pack_wr(void *ctx, uint32_t reg, uint32_t val)
{
	(void)ctx;
	gw(reg, val);
}

static bool
gpu_level14(bool rest)
{
	if (!gpu_oob_hold_set(GPU_OOB_HOLD_BOOT, true)) {
		printf("[BALDUR-A840]: OOB GPU_SET NOT ACKED\n");
		return false;
	}
	if (rest) {
		gpu_level15();
	}
	uint32_t slices = gpu_rd(gpu_gmu, 0x03d9e000u + 0x87u * 4 - GMU_PA) & 7u;
	__atomic_store_n(&gpu_chip_id, 0x44050a01u | ((uint32_t)__builtin_popcount(slices) << 4), __ATOMIC_RELEASE);
	printf("[BALDUR-A840]: slice mask %x, chip id %08x\n", slices, baldur_a840_chip_id());
	if (rest && __atomic_load_n(&gpu_ifpc_boot, __ATOMIC_ACQUIRE) != 0u) {
		_Static_assert(BALDUR_A840_PWRUP_TOTAL_BYTES <= 0x2000u, "A840 pwrup_reglist exceeds 8 KiB pwrup BO");
		size_t pwrup_written = 0;
		const int prc = baldur_a840_ifpc_pack_pwrup(gpu_ifpc_pack_rd, gpu_ifpc_pack_wr, NULL,
		    slices, (uint8_t *)gpu_bufs[4].va, (size_t)gpu_bufs[4].bytes, &pwrup_written);
		if (prc == 0) {
			clean_dcache64((addr64_t)gpu_bufs[4].pa, (unsigned)gpu_bufs[4].bytes, TRUE);
			__asm__ volatile ("dsb sy" ::: "memory");
			gpu_ifpc_pwrup_ready = true;
			const uint32_t *pw = (const uint32_t *)gpu_bufs[4].va;
			printf("[BALDUR-A840]: IFPC pwrup_reglist packed (%zu B, hdr=%08x, sp_nc=%08x uche=%08x iova=%#llx slices=%x)\n",
			    pwrup_written, pw[3], pw[4 + 2 * 2 + 1],
			    pw[4 + BALDUR_A840_IFPC_REG_COUNT * 2 + 2 * 2 + 1],
			    (unsigned long long)gpu_bufs[4].iova, slices);
		} else {
			__atomic_store_n(&gpu_ifpc_boot, 0u, __ATOMIC_RELEASE);
			printf("[BALDUR-A840]: IFPC pwrup_reglist pack failed rc=%d -> IFPC disabled\n", prc);
		}
	}
	if (rest) {
		gpu_enable_hwcg();
	}
	unsigned expanded = 0;
	(void)PE_parse_boot_argn("tb-gpu", &expanded, sizeof(expanded));
	gpu_client_limit = gpu_smmu.tcfg.input_bits < 36 ? 4u :
	    (expanded == 2u ? GPU_MAX_CLIENTS : expanded == 1u ? GPU_R8_CLIENTS : GPU_WIDE_CLIENTS);
	gpu_reap_call = thread_call_allocate_with_options(gpu_reap_closed, NULL,
	    THREAD_CALL_PRIORITY_KERNEL, THREAD_CALL_OPTIONS_ONCE);
	if (!gpu_reap_call) {
		printf("[BALDUR-A840]: WARNING: gpu_reap_call allocation failed\n");
	}
	__atomic_store_n(&gpu_ready, true, __ATOMIC_RELEASE);
	gpu_step("user interface: kernel self-test through it");
	int c = baldur_a840_open();
	uint64_t h = 0, ws = 0, wsz = 0, fence = 0;
	int err = c < 0 ? ENXIO : baldur_a840_bo_alloc(c, 0x10000, 12, &h);
	if (!err) {
		baldur_a840_window(c, &ws, &wsz);
		err = baldur_a840_bo_map(c, h, ws, 3);
	}
	printf("[BALDUR-A840]: self-test client %d window %#llx+%#llx buffer %#llx -> %d\n", c,
	    (unsigned long long)ws, (unsigned long long)wsz, (unsigned long long)h, err);
	bool good = false;
	if (!err) {
		const uint64_t boff = gpu_bos[(uint32_t)h - 1].off;
		vm_offset_t va = gpu_pool_map(boff, 0x10000);
		uint32_t *ib = (uint32_t *)va;
		ib[0] = pkt7(0x3d, 3);
		ib[1] = (uint32_t)(ws + 0x8000);
		ib[2] = (uint32_t)((ws + 0x8000) >> 32);
		ib[3] = 0x14141414;
		gpu_pool_sync(gpu_bos[(uint32_t)h - 1].off, 16, false);
		const struct baldur_a840_ib record = { .handle = h, .iova = ws, .bytes = 16 };
		err = baldur_a840_submit(c, &record, 1, &fence);
		int w = err ? err : baldur_a840_wait(fence, 1000000000ull);
		gpu_pool_sync(gpu_bos[(uint32_t)h - 1].off + 0x8000, 64, true);
		uint32_t v = *(const volatile uint32_t *)(va + 0x8000);
		good = !err && !w && v == 0x14141414;
		gpu_pool_unmap(va, boff, 0x10000);
		const uint64_t gx_ts = baldur_a840_timestamp();
		uint32_t ao_hi = gmu_rd(0x1f841), ao_lo = gmu_rd(0x1f840), ao_hi2 = gmu_rd(0x1f841);
		if (ao_hi2 != ao_hi) ao_lo = gmu_rd(0x1f840);
		const uint64_t ao_ts = ((uint64_t)ao_hi2 << 32) | ao_lo;
		printf("[BALDUR-A840]: self-test submit -> %d fence %llu wait -> %d, word %08x; timestamp gx=%llu ao=%llu\n",
		    err, (unsigned long long)fence, w, v, (unsigned long long)gx_ts, (unsigned long long)ao_ts);
		(void)ring_idle(10);
	}
	if (c >= 0) {
		int f = h ? baldur_a840_bo_free(c, h) : 0;
		printf("[BALDUR-A840]: self-test free -> %d\n", f);
		baldur_a840_close(c);
	}
	return good;
}

static void
gpu_hang_ib(const char *tag, uint64_t base, uint32_t init, uint32_t rem)
{
	if (!base || rem > init) {
		return;
	}
	const uint32_t at = init - rem, from = at > 40 ? at - 40 : 0, to = MIN(init, at + 8);
	for (unsigned j = 0; j < GPU_MAX_BOS; j++) {
		const struct gpu_bo *b = &gpu_bos[j];
		if (!b->used || !b->iova || b->pages || base < b->iova || base + (uint64_t)to * 4 > b->iova + b->bytes) {
			continue;
		}
		const uint64_t off = b->off + (base - b->iova) + (uint64_t)from * 4, len = (uint64_t)(to - from) * 4;
		gpu_pool_sync(off, len, true);
		vm_offset_t va = gpu_pool_map(off, len);
		if (!va) {
			return;
		}
		for (uint32_t i = from; i < to; i += 8) {
			char line[128];
			int n = snprintf(line, sizeof(line), "[BALDUR-A840] HANG: %s +%u:", tag, i);
			for (uint32_t k = i; k < MIN(to, i + 8) && n > 0 && n < (int)sizeof(line); k++) {
				n += snprintf(line + n, sizeof(line) - (size_t)n, "%s%08x", k == at ? " >" : " ",
				    ((const volatile uint32_t *)va)[k - from]);
			}
			printf("%s\n", line);
		}
		gpu_pool_unmap(va, off, len);
		return;
	}
	printf("[BALDUR-A840] HANG: %s %llx not in a pool buffer\n", tag, (unsigned long long)base);
}

static uint64_t
smmu_leaf(struct smmu_ctx *c, uint64_t va)
{
	unsigned in = c->tcfg.input_bits, start = c->tables.start_level;
	if (va >= (1ull << in)) {
		return 0;
	}
	uint64_t *t = (uint64_t *)c->tva;
	for (unsigned level = start; level < 3 && t; level++) {
		unsigned shift = 39 - 9 * level, width = level == start ? in - shift : 9;
		uint64_t e = t[(va >> shift) & ((1u << width) - 1)];
		t = e ? smmu_table_ptr(c, e & 0xfffffffff000ull) : NULL;
	}
	return t ? t[(va >> 12) & 511] : 0;
}

static const struct gpu_bo *
gpu_bo_at(uint64_t va, uint64_t len)
{
	for (unsigned j = 0; j < GPU_MAX_BOS; j++) {
		const struct gpu_bo *b = &gpu_bos[j];
		if (gpu_bo_contains(b, va, len)) {
			return b;
		}
	}
	return NULL;
}

static uint32_t
gpu_hang_walk(const char *name, uint64_t base, uint32_t init, uint64_t cp_ib2, bool quiet)
{
	const struct gpu_bo *b = base && init ? gpu_bo_at(base, (uint64_t)init * 4) : NULL;
	if (!b || b->pages || init > (1u << 20)) {
		printf("[BALDUR-A840] HANG: %s IB1 walk: %llx+%u is in no pool buffer\n",
		    name, (unsigned long long)base, init);
		return 1;
	}
	const uint64_t off = b->off + (base - b->iova), len = (uint64_t)init * 4;
	if (!quiet) {
		printf("[BALDUR-A840] HANG: %s IB1 walk: %llx+%u in buffer %llx+%llx of client %d mapped at fence %u; "
		    "page table %llx, pool page %llx\n", name, (unsigned long long)base, init,
		    (unsigned long long)b->iova, (unsigned long long)b->bytes, b->client, b->map_seq,
		    (unsigned long long)(smmu_leaf(&gpu_smmu, base) & 0xfffffffff000ull),
		    (unsigned long long)((gpu_pool_pa + off) & ~0xfffull));
	}
	gpu_pool_sync(off, len, true);
	vm_offset_t va = gpu_pool_map(off, len);
	if (!va) {
		return 0;
	}
	const volatile uint32_t *p = (const volatile uint32_t *)va;
	uint32_t calls = 0, groups = 0, outside = 0, hits = 0, lines = 0, i = 0;
	while (i < init) {
		const uint32_t h = p[i], type = h >> 28, op = (h >> 16) & 0x7f;
		const uint32_t cnt = type == 7 ? (h & 0x3fff) : type == 4 ? (h & 0x7f) : UINT32_MAX;
		if (cnt == UINT32_MAX || i + 1 + cnt > init) {
			printf("[BALDUR-A840] HANG: %s IB1 walk: no packet at +%u (%08x)\n", name, i, h);
			break;
		}
		if (type == 7 && (op == 0x3f || op == 0x57) && cnt >= 3) {
			const uint64_t a = p[i + 1] | ((uint64_t)p[i + 2] << 32);
			const uint32_t sz = p[i + 3] & 0xfffff;
			const bool in = gpu_bo_at(a, (uint64_t)MAX(sz, 1u) * 4) != NULL;
			const bool hit = (uint32_t)a == (uint32_t)cp_ib2;
			calls++;
			outside += !in;
			hits += hit;
			if (lines < 32 && ((!quiet && lines < 16) || !in || hit)) {
				lines++;
				printf("[BALDUR-A840] HANG: %s IB1 +%u: %s %llx+%u%s%s\n", name, i,
				    op == 0x3f ? "IB" : "IB chain", (unsigned long long)a, sz,
				    in ? "" : " in no buffer", hit ? " <- the CP's IB2" : "");
			}
		} else if (type == 7 && op == 0x43) {
			for (uint32_t g = 0; g + 3 <= cnt; g += 3) {
				const uint32_t d = p[i + 1 + g];
				const uint64_t a = p[i + 2 + g] | ((uint64_t)p[i + 3 + g] << 32);
				if ((d & 0xffff) == 0 || (d & (3u << 17))) {
					continue;
				}
				const bool in = gpu_bo_at(a, (uint64_t)(d & 0xffff) * 4) != NULL;
				const bool hit = (uint32_t)a == (uint32_t)cp_ib2;
				groups++;
				outside += !in;
				hits += hit;
				if (lines < 32 && (!in || hit)) {
					lines++;
					printf("[BALDUR-A840] HANG: %s IB1 +%u: draw state group %u %llx+%u flags %x%s%s\n",
					    name, i, (d >> 24) & 0x3f, (unsigned long long)a, d & 0xffff,
					    (d >> 16) & 0xff, in ? "" : " in no buffer", hit ? " <- the CP's IB2" : "");
				}
			}
		}
		i += 1 + cnt;
	}
	gpu_pool_unmap(va, off, len);
	if (quiet && !outside && !hits && i == init) {
		return 0;
	}
	printf("[BALDUR-A840] HANG: %s IB1 walk: %u dwords read, %u IB calls, %u draw state groups, %u in no buffer\n",
	    name, i, calls, groups, outside);
	if (quiet) {
		return outside + hits + (i != init);
	}
	const uint64_t full = (base & ~0xffffffffull) | (uint32_t)cp_ib2;
	const struct gpu_bo *t = cp_ib2 >> 32 ? NULL : gpu_bo_at(full, 32);
	if (t && !t->pages) {
		const uint64_t toff = t->off + (full - t->iova);
		gpu_pool_sync(toff, 32, true);
		vm_offset_t tva = gpu_pool_map(toff, 32);
		if (tva) {
			const volatile uint32_t *q = (const volatile uint32_t *)tva;
			printf("[BALDUR-A840] HANG: %s IB2 %llx with the IB1's upper half, in buffer %llx+%llx of client %d: "
			    "%08x %08x %08x %08x %08x %08x %08x %08x\n", name, (unsigned long long)full,
			    (unsigned long long)t->iova, (unsigned long long)t->bytes, t->client,
			    q[0], q[1], q[2], q[3], q[4], q[5], q[6], q[7]);
			gpu_pool_unmap(tva, toff, 32);
		}
	} else if (cp_ib2 && !(cp_ib2 >> 32)) {
		printf("[BALDUR-A840] HANG: %s IB2 %llx with the IB1's upper half is in no pool buffer\n", name,
		    (unsigned long long)full);
	}
	return outside + hits;
}

static void
gpu_hang_dump(uint32_t ring)
{
	if (!gpu_oob_transient_acquire()) {
		printf("[BALDUR-A840] HANG: GX unavailable (OOB acquire failed), ring=%u issued=%u\n",
		    ring, gpu_seqno);
		return;
	}
	printf("[BALDUR-A840] HANG: ring timestamp %u, issued %u, rbbm %08x int0 %08x cp int %08x "
	    "rptr %u rptr bv %u wptr %u\n", ring, gpu_seqno, gr(RBBM_STATUS_A8XX), gr(RBBM_INT_0_STATUS),
	    gr(CP_INTERRUPT_STATUS_GLOBAL), gr(CP_RB_RPTR), gr(CP_RB_RPTR_BV), ring_wptr);
	uint64_t br_ib1 = 0, br_ib2 = 0;
	uint32_t br_ib1_dw = 0;
	for (uint32_t pipe = 1; pipe <= 2; pipe++) {
		gw(CP_APERTURE_CNTL_HOST, CP_APERTURE_PIPE(pipe));
		printf("[BALDUR-A840] HANG: %s IB1 base %08x%08x rem %08x init %08x hw fault %08x int %08x sqe %08x\n",
		    pipe == 1 ? "BR" : "BV", gr(CP_IB1_BASE_PIPE + 1), gr(CP_IB1_BASE_PIPE),
		    gr(CP_IB1_REM_SIZE_PIPE), gr(CP_IB1_INIT_SIZE_PIPE), gr(CP_HW_FAULT_STATUS_PIPE),
		    gr(CP_INTERRUPT_STATUS_PIPE), gr(CP_SQE_STATUS_PIPE));
		const uint64_t ib1 = ((uint64_t)gr(CP_IB1_BASE_PIPE + 1) << 32) | gr(CP_IB1_BASE_PIPE);
		const uint64_t ib2 = ((uint64_t)gr(CP_IB2_BASE_PIPE + 1) << 32) | gr(CP_IB2_BASE_PIPE);
		const uint64_t ib3 = ((uint64_t)gr(CP_IB3_BASE_PIPE + 1) << 32) | gr(CP_IB3_BASE_PIPE);
		const uint32_t r1 = gr(CP_IB1_REM_SIZE_PIPE), i1 = gr(CP_IB1_INIT_SIZE_PIPE);
		const uint32_t r2 = gr(CP_IB2_REM_SIZE_PIPE), i2 = gr(CP_IB2_INIT_SIZE_PIPE);
		const char *name = pipe == 1 ? "BR" : "BV";
		const uint64_t sds = ((uint64_t)gr(0x90d) << 32) | gr(0x90c);
		printf("[BALDUR-A840] HANG: %s IB2 base %llx rem %08x init %08x IB3 base %llx SDS base %llx rem %08x init %08x\n",
		    name, (unsigned long long)ib2, r2, i2, (unsigned long long)ib3, (unsigned long long)sds,
		    gr(0x90e), gr(0x90f));
		if (pipe == 1) {
			br_ib1 = ib1;
			br_ib1_dw = i1;
			br_ib2 = ib2;
		}
		char tag[16];
		snprintf(tag, sizeof(tag), "%s IB1", name);
		gpu_hang_ib(tag, ib1, i1, r1);
		snprintf(tag, sizeof(tag), "%s IB2", name);
		gpu_hang_ib(tag, ib2, i2, r2);
		(void)gpu_hang_walk(name, ib1, i1, ib2, false);
	}
	gw(CP_APERTURE_CNTL_HOST, 0);
	for (uint32_t k = 0; k < GPU_HIST; k++) {
		const struct gpu_hist *h = &gpu_hist[(gpu_seqno + 1 + k) % GPU_HIST];
		for (uint32_t j = 0; h->seq && br_ib1 && j < h->nibs; j++) {
			if (br_ib1 < h->ibs[j] + (uint64_t)h->dws[j] * 4 && h->ibs[j] < br_ib1 + (uint64_t)br_ib1_dw * 4) {
				printf("[BALDUR-A840] HANG: BR IB1 %llx+%u is IB %u %llx+%u of fence %u%s client %d\n",
				    (unsigned long long)br_ib1, br_ib1_dw, j, (unsigned long long)h->ibs[j], h->dws[j], h->seq,
				    (int32_t)(h->seq - ring) > 0 ? " (pending)" : "", h->client);
			}
		}
	}
	const struct gpu_hist *stuck = &gpu_hist[(ring + 1) % GPU_HIST];
	if (stuck->seq == ring + 1) {
		uint32_t found = 0;
		for (uint32_t j = 0; j < stuck->nibs; j++) {
			char tag[32];
			snprintf(tag, sizeof(tag), "fence %u IB %u", stuck->seq, j);
			found += gpu_hang_walk(tag, stuck->ibs[j], stuck->dws[j], br_ib2, true);
		}
		printf("[BALDUR-A840] HANG: fence %u: %u of %u IBs walked, %u calls in no buffer or at the BR's IB2; "
		    "%llu overlaps with pending IBs, %llu same IBs again since boot\n", stuck->seq, stuck->nibs, stuck->n,
		    found, (unsigned long long)gpu_reuse_count, (unsigned long long)gpu_resubmit_count);
	}
	for (uint32_t k = 0; k < GPU_HIST; k++) {
		const struct gpu_hist *h = &gpu_hist[(gpu_seqno + 1 + k) % GPU_HIST];
		if (h->seq) {
			printf("[BALDUR-A840] HANG: fence %u%s client %d thread %u ibs %u first %08x ib0 %llx+%u ibn %llx+%u\n",
			    h->seq, (int32_t)(h->seq - ring) > 0 ? " (pending)" : "", h->client, h->thread, h->n,
			    h->first, (unsigned long long)h->ib0, h->dw0, (unsigned long long)h->ibn, h->dwn);
		}
	}
	gpu_oob_transient_release();
}

static void
gpu_watch_thread(void *arg, wait_result_t result)
{
	(void)arg;
	(void)result;
	static char last[GPU_MAX_CLIENTS][160];
	uint32_t last_ring = ~0u, last_fsr = 0, dumped = ~0u, last_issued = 0;
	for (unsigned t = 0; ; t++) {
		gpu_sleep(5000);
		lck_mtx_lock(&gpu_lock);
		uint64_t mapped[GPU_MAX_CLIENTS] = { 0 }, pooled = 0;
		for (unsigned j = 0; j < GPU_MAX_BOS; j++) {
			const struct gpu_bo *b = &gpu_bos[j];
			if (b->used && b->client >= 0 && b->client < (int)GPU_MAX_CLIENTS) {
				mapped[b->client] += b->iova ? b->bytes : 0;
				pooled += b->pages ? 0 : b->bytes;
			}
		}
		for (unsigned i = 0; i < gpu_client_limit; i++) {
			char now[160];
			if (!gpu_clients[i].used) {
				snprintf(now, sizeof(now), "-");
			} else {
				snprintf(now, sizeof(now), "%s alloc %u import %u map %u free %u submit %u fence %u; "
				    "mapped %llu of %llu MiB, pool %llu of %llu MiB",
				    gpu_clients[i].name, gpu_clients[i].allocs, gpu_clients[i].imports, gpu_clients[i].maps,
				    gpu_clients[i].frees, gpu_clients[i].submits, gpu_clients[i].fence,
				    (unsigned long long)(mapped[i] >> 20),
				    (unsigned long long)(gpu_clients[i].va_size >> 20),
				    (unsigned long long)(pooled >> 20),
				    (unsigned long long)(gpu_pool_bytes >> 20));
			}
			if (strcmp(now, last[i]) != 0) {
				printf("[BALDUR-A840] WATCH: %u s client %u: %s\n", (t + 1) * 5, i, now);
				strlcpy(last[i], now, sizeof(last[i]));
			}
		}
		const volatile uint32_t *mem = (const volatile uint32_t *)(gpu_bufs[2].va + MEMPTRS_OFF);
		flush_dcache64((addr64_t)gpu_bufs[2].pa + MEMPTRS_OFF, 16, TRUE);
		uint32_t ring = mem[1], fsr = gpu_rd(gpu_smmu_va, gpu_smmu.cb + 0x58);
		if (ring != last_ring || fsr != last_fsr) {
			const uint32_t rptr_s = mem[0];
			if (__atomic_load_n(&gpu_ifpc_boot, __ATOMIC_ACQUIRE) != 0u) {
				printf("[BALDUR-A840] WATCH: %u s ring timestamp %u (issued %u) rptr %u wptr %u "
				    "pwr_clk %08x rpmh %08x; table pages %u of %u\n", (t + 1) * 5, ring, gpu_seqno,
				    rptr_s, ring_wptr, gmu_rd(BALDUR_A840_GMU_PWR_CLK_STATUS),
				    gmu_rd(BALDUR_A840_GMU_RPMH_POWER_STATE), gpu_smmu.tnext, gpu_smmu.tpages);
			} else {
				printf("[BALDUR-A840] WATCH: %u s ring timestamp %u (issued %u) rbbm %08x cp int %08x rptr %u wptr %u; "
				    "table pages %u of %u\n", (t + 1) * 5, ring, gpu_seqno, gr(RBBM_STATUS_A8XX),
				    gr(CP_INTERRUPT_STATUS_GLOBAL), rptr_s, ring_wptr, gpu_smmu.tnext, gpu_smmu.tpages);
			}
			last_ring = ring;
		} else if ((int32_t)(last_issued - ring) > 0 && ring != dumped) {
			gpu_hang_dump(ring);
			dumped = ring;
		}
		if (fsr && fsr != last_fsr) {
			printf("[BALDUR-A840] WATCH: SMMU fault fsr %08x far %08x%08x fsynr0 %08x\n", fsr,
			    gpu_rd(gpu_smmu_va, gpu_smmu.cb + 0x64), gpu_rd(gpu_smmu_va, gpu_smmu.cb + 0x60),
			    gpu_rd(gpu_smmu_va, gpu_smmu.cb + 0x68));
			gpu_wr(gpu_smmu_va, gpu_smmu.cb + 0x58, fsr);
		}
		last_fsr = fsr;
		last_issued = gpu_seqno;
		lck_mtx_unlock(&gpu_lock);
	}
}

uint32_t baldur_a840_thermal_top;
uint32_t baldur_a840_body_top;
extern int baldur_power_source_state(void) __attribute__((weak_import));
extern uint32_t baldur_dpu_live_hz(void) __attribute__((weak_import));
extern uint32_t baldur_thermal_settings(void) __attribute__((weak_import));
extern int32_t baldur_cpu_temp_dc(void) __attribute__((weak_import));
extern uint32_t baldur_cpu_thermal_tier(void) __attribute__((weak_import));
extern bool baldur_cpu_vote_snapshot(uint64_t at, uint64_t vote_us[2], uint64_t vote_mhz_us[2],
    uint64_t below_us[2]) __attribute__((weak_import));
extern bool baldur_cpu_tsens_snapshot(uint64_t at, int32_t hot[2], int32_t channel[2],
    uint32_t valid[2], int32_t *dc, uint32_t *tier) __attribute__((weak_import));
extern uint64_t baldur_cpu_freq_snapshot(uint64_t *at, uint64_t *reads, uint64_t read_us[2],
    uint64_t mhz_us[2], uint64_t top_us[2]) __attribute__((weak_import));

/* A single DCVS writer. Readers never touch MMIO or call into the governor.
 * Low to high: signed deci-C (32), source (8), tier (8), effective MHz (16). */
static uint64_t gpu_thermal_snapshot;

int32_t
baldur_a840_temp_dc(void)
{
	const uint64_t v = __atomic_load_n(&gpu_thermal_snapshot, __ATOMIC_ACQUIRE);
	return ((v >> 32) & 0xffu) ? (int32_t)v : -1000;
}

uint32_t
baldur_a840_temp_source(void)
{
	return (uint32_t)(__atomic_load_n(&gpu_thermal_snapshot, __ATOMIC_ACQUIRE) >> 32) & 0xffu;
}

uint32_t
baldur_a840_thermal_tier(void)
{
	return (uint32_t)(__atomic_load_n(&gpu_thermal_snapshot, __ATOMIC_ACQUIRE) >> 40) & 0xffu;
}

uint32_t
baldur_a840_cap_mhz(void)
{
	return (uint32_t)(__atomic_load_n(&gpu_thermal_snapshot, __ATOMIC_ACQUIRE) >> 48);
}

/* TB323FU Canoe/CanoeP TSENS5 TM. Channels 0..10 are GPUSS, 11 is
 * DDR. Only DCVS reads TM_Sn_STATUS, never SROT, clocks or trip controls.
 * The low two bits select off, observation or independent control. The
 * generation keeps a stale sample from authorizing a new session. */
#define GPUSS_ALL 0x7ffu
static uint32_t gpuss_request;
static uint32_t gpuss_smooth_enabled = 1u;
static uint32_t gpu_tj_step_enabled = 1u;
struct gpuss_sample {
	uint64_t stamp_us;
	uint32_t request, valid, full;
	int32_t hottest, channel;
};

struct gpu_thermal_state {
	struct gpuss_sample gpuss;
	bool map_attempted, filt_valid, cpu_filt_valid, gpuss_ready;
	vm_offset_t tm;
	uint64_t elapsed_ns;
	uint32_t tier, source, first_c, ceiling;
	uint32_t filt_req, hold_ticks, cool_streak;
	int32_t dc, filt_dc, cpu_filt_dc;
	int32_t ddr_dc;
	bool ddr_valid, ddr_hot;
	uint32_t step;
	uint64_t cool_us, last_us, good_us, ddr_good_us;
	int32_t good_dc, ddr_good_dc;
	bool staged, vote_fault;
};

static int
gpuss_smooth_ctl SYSCTL_HANDLER_ARGS
{
	(void)oidp; (void)arg1; (void)arg2;
	int value = (int)__atomic_load_n(&gpuss_smooth_enabled, __ATOMIC_ACQUIRE), changed = 0;
	if (req->newptr && req->newlen != sizeof(value)) return EINVAL;
	int err = sysctl_io_number(req, value, sizeof(value), &value, &changed);
	if (err || !changed) return err;
	if (value != 0 && value != 1) return EINVAL;
	__atomic_store_n(&gpuss_smooth_enabled, (uint32_t)value, __ATOMIC_RELEASE);
	return 0;
}
SYSCTL_PROC(_hw, OID_AUTO, baldur_gpu_therm_smooth, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    NULL, 0, gpuss_smooth_ctl, "I", "This boot only: 0 raw GPUSS tiering, 1 IIR+dwell+confirm smoothing");

static int
gpu_tj_step_ctl SYSCTL_HANDLER_ARGS
{
	(void)oidp; (void)arg1; (void)arg2;
	int value = (int)__atomic_load_n(&gpu_tj_step_enabled, __ATOMIC_ACQUIRE), changed = 0;
	if (req->newptr && req->newlen != sizeof(value)) return EINVAL;
	int err = sysctl_io_number(req, value, sizeof(value), &value, &changed);
	if (err || !changed) return err;
	if (value != 0 && value != 1) return EINVAL;
	__atomic_store_n(&gpu_tj_step_enabled, (uint32_t)value, __ATOMIC_RELEASE);
	gpu_dcvs_wake(GPU_KICK_POWER);
	return 0;
}
SYSCTL_PROC(_hw, OID_AUTO, baldur_gpu_tj_step, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    NULL, 0, gpu_tj_step_ctl, "I", "0 legacy 110C tiering, 1 smooth stepped 115..120C GPU ladder");

static uint32_t gpuss_asleep_enabled = 1u;

static void
gpuss_poll(struct gpu_thermal_state *s, bool asleep_active)
{
	uint32_t request = __atomic_load_n(&gpuss_request, __ATOMIC_ACQUIRE);
	const uint32_t bw_pol = __atomic_load_n(&gpu_bw_policy, __ATOMIC_ACQUIRE);
	const bool panel_asleep = (__atomic_load_n(&baldur_screen_state, __ATOMIC_ACQUIRE) & 1u) != 0u;
	const bool allow_asleep = asleep_active && __atomic_load_n(&gpuss_asleep_enabled, __ATOMIC_ACQUIRE) != 0u;
	const bool want_gpuss = (request & 3u) != 0 || (panel_asleep && allow_asleep);
	const bool want_ddr = (bw_pol & GPU_BW_POLICY_DDR_DECOUPLE) != 0;
	uint32_t full = s->gpuss.request == request ? s->gpuss.full : 0;
	uint64_t prev = s->gpuss.stamp_us;
	s->gpuss = (struct gpuss_sample){ .request = request, .hottest = -1000, .channel = -1 };
	s->ddr_valid = false;
	s->ddr_dc = -1000;
	if ((!want_gpuss && !want_ddr) || (panel_asleep && !allow_asleep)) {
		if (!want_ddr) s->ddr_hot = false;
		return;
	}
	if (!s->map_attempted) {
		s->map_attempted = true;
		s->tm = ml_io_map_with_prot(0x0c22e000ull, 0x1000u, VM_PROT_READ);
	}
	if (!s->tm) return;
	if (want_ddr) {
		/* TSENS5 ch11 (DDR): strictly read-only TM_Sn_STATUS read; fail-closed if invalid. */
		const uint32_t st = gpu_rd(s->tm, 0xa0u + 4u * 11u);
		if (st != 0xffffffffu && (st & (1u << 21)) &&
		    (allow_asleep || !(__atomic_load_n(&baldur_screen_state, __ATOMIC_ACQUIRE) & 1u))) {
			const int32_t ddc = (int32_t)(st << 20) >> 20;
			if (ddc > -400 && ddc < 1500) {
				s->ddr_dc = ddc;
				s->ddr_valid = true;
				if (ddc >= 950) s->ddr_hot = true;
				else if (ddc <= 920) s->ddr_hot = false;
			}
		}
	} else {
		s->ddr_hot = false;
	}
	if (!want_gpuss) return;
	struct gpuss_sample v = s->gpuss;
	for (unsigned i = 0; i < 11; i++) {
		const uint32_t status = gpu_rd(s->tm, 0xa0u + 4u * i);
		if (status == 0xffffffffu || !(status & (1u << 21))) continue;
		const int32_t dc = (int32_t)(status << 20) >> 20;
		if (dc > v.hottest) {
			v.hottest = dc;
			v.channel = (int32_t)i;
		}
		v.valid |= 1u << i;
	}
	if (request != __atomic_load_n(&gpuss_request, __ATOMIC_ACQUIRE) ||
	    (!allow_asleep && (__atomic_load_n(&baldur_screen_state, __ATOMIC_ACQUIRE) & 1u))) return;
	uint64_t now;
	absolutetime_to_nanoseconds(mach_absolute_time(), &now);
	v.stamp_us = now / 1000ull;
	if (!prev || v.stamp_us - prev > 500000ull) full = 0;
	if (v.valid == GPUSS_ALL && v.channel >= 0 && v.hottest > 0)
		v.full = MIN(full + 1u, 1000u);
	s->gpuss = v;
}

static void
gpu_thermal_sample(struct gpu_thermal_state *s, uint32_t top, bool asleep_active, bool due)
{
	uint32_t first = baldur_thermal_settings ? (baldur_thermal_settings() >> 8) & 0xffu : 0;
	if (first < 55u || first > 114u) first = 110u;
	uint32_t t2_c = first + 3u;
	if (t2_c < 115u) t2_c = 115u;
	if (t2_c > 122u) t2_c = 122u;
	uint32_t t3_c = first + 6u;
	if (t3_c < 120u) t3_c = 120u;
	if (t3_c > 124u) t3_c = 124u;
	if (t3_c <= t2_c) t3_c = (t2_c < 124u) ? (t2_c + 1u) : 124u;
	const int32_t trips[] = { (int32_t)first * 10, (int32_t)t2_c * 10, (int32_t)t3_c * 10 };
	const bool smooth = __atomic_load_n(&gpuss_smooth_enabled, __ATOMIC_ACQUIRE) != 0u;
	const bool staged = __atomic_load_n(&gpu_tj_step_enabled, __ATOMIC_ACQUIRE) != 0u &&
	    smooth && first == 110u && baldur_thermal_settings &&
	    ((__atomic_load_n(&gpuss_request, __ATOMIC_ACQUIRE) & 3u) == 2u) &&
	    ((__atomic_load_n(&baldur_screen_state, __ATOMIC_ACQUIRE) & 1u) == 0u) &&
	    ((__atomic_load_n(&gpu_bw_policy, __ATOMIC_ACQUIRE) & GPU_BW_POLICY_DDR_DECOUPLE) != 0u);
	if (!due && staged == s->staged &&
	    (!staged || (s->step == 0u && s->dc < 1120) || s->elapsed_ns < 25ull * NSEC_PER_MSEC)) return;
	gpuss_poll(s, asleep_active);
	if (!s->gpuss.stamp_us || s->gpuss.request != s->filt_req) {
		s->filt_valid = false;
		s->filt_req = s->gpuss.request;
		s->good_us = 0;
		s->ddr_good_us = 0;
	} else if (s->gpuss.valid == GPUSS_ALL && s->gpuss.channel >= 0) {
		s->filt_dc = s->filt_valid ? ((3 * s->filt_dc + s->gpuss.hottest + 2) >> 2) : s->gpuss.hottest;
		s->filt_valid = true;
		if (s->gpuss.hottest > 0) {
			s->good_us = s->gpuss.stamp_us;
			s->good_dc = s->gpuss.hottest;
		}
	}
	if (s->ddr_valid && s->gpuss.stamp_us) {
		s->ddr_good_us = s->gpuss.stamp_us;
		s->ddr_good_dc = s->ddr_dc;
	}

	const int32_t cpu_dc = baldur_cpu_temp_dc ? baldur_cpu_temp_dc() : -1000;
	if (cpu_dc == -1000) {
		s->cpu_filt_valid = false;
	} else {
		/* Avoid sticking one deci-C below a sustained trip. */
		const int32_t avg = (3 * s->cpu_filt_dc + cpu_dc + 2) >> 2;
		s->cpu_filt_dc = (s->cpu_filt_valid && avg != s->cpu_filt_dc) ? avg : cpu_dc;
		s->cpu_filt_valid = true;
	}
	int32_t raw_dc = cpu_dc;
	int32_t eval_dc = (smooth && s->cpu_filt_valid) ? s->cpu_filt_dc : cpu_dc;
	uint32_t source = cpu_dc == -1000 ? 0 : 2;
	const bool mode2 = (s->gpuss.request & 3u) == 2u;
	const bool panel_asleep = (__atomic_load_n(&baldur_screen_state, __ATOMIC_ACQUIRE) & 1u) != 0u;
	const bool asleep_safety = panel_asleep && asleep_active &&
	    __atomic_load_n(&gpuss_asleep_enabled, __ATOMIC_ACQUIRE) != 0u;
	/* Boot mode 2 requires three consecutive full 11/11 TSENS5 scans before replacing CPU proxy. */
	if (s->gpuss.full >= 3u) s->gpuss_ready = true;
	const bool full_gpuss = s->gpuss.valid == GPUSS_ALL && s->gpuss.channel >= 0 &&
	    s->gpuss.full > 0 && ((s->gpuss.request & 3u) != 2u || s->gpuss_ready);
	const bool gpuss_fresh = mode2 && s->gpuss_ready && s->good_us &&
	    s->gpuss.stamp_us >= s->good_us && (s->gpuss.stamp_us - s->good_us) <= 300000ull;
	/* Compare GPUSS against the filtered CPU proxy (raw if smoothing is off).
	 * Require full coverage to replace it. A partial scan may only raise
	 * the temperature. While screen-off with active GPU load, CPU is parked
	 * at OPP0, so always allow read-only TSENS5 to raise above CPU proxy. */
	if ((mode2 || asleep_safety) && (s->gpuss.channel >= 0 || gpuss_fresh) &&
	    ((mode2 && (full_gpuss || (staged && gpuss_fresh)) && eval_dc < trips[1] &&
	      (s->tier < 2 || eval_dc <= trips[1] - 30)) ||
	     (s->gpuss.channel >= 0 && s->gpuss.hottest > eval_dc))) {
		raw_dc = full_gpuss ? s->gpuss.hottest :
		    ((s->gpuss.channel >= 0 && s->gpuss.hottest > s->good_dc) ? s->gpuss.hottest : s->good_dc);
		eval_dc = (smooth && (full_gpuss || gpuss_fresh) && s->filt_valid) ? s->filt_dc : raw_dc;
		source = 1;
	}
	/* A missing reading is not a cooldown. Keep the last tier until a
	 * valid sample arrives. A runtime trip change takes effect here too. */
	uint32_t tier = s->tier, ceiling = top;
	if (staged && mode2 && !panel_asleep && (s->staged || s->gpuss.full >= 3u)) {
		static const uint32_t mhz[] = { 1200u, 1100u, 1050u, 1000u, 826u, 578u, 160u };
		static const uint8_t pub[] = { 0u, 1u, 1u, 1u, 2u, 3u, 3u }, seed[] = { 0u, 3u, 4u, 5u };
		const struct gpuss_sample *g = &s->gpuss;
		const uint64_t now = g->stamp_us;
		const uint32_t ct = baldur_cpu_thermal_tier ? baldur_cpu_thermal_tier() : 0xffu;
		const bool scan_full = g->valid == GPUSS_ALL && g->channel >= 0 && g->hottest > 0;
		const bool g_ok = scan_full || gpuss_fresh;
		const bool ok = now && g_ok && cpu_dc != -1000 && ct <= 3u &&
		    (!s->staged || !s->last_us || now - s->last_us <= 350000ull);
		const bool ddr_fresh = s->ddr_valid ||
		    (s->ddr_good_us && now >= s->ddr_good_us && (now - s->ddr_good_us) <= 300000ull);
		const int32_t ddr_eval = s->ddr_valid ? s->ddr_dc : s->ddr_good_dc;
		const bool mem = ddr_fresh && !s->ddr_hot && ddr_eval < 920;
		const int32_t x = scan_full ? g->hottest :
		    ((g->channel >= 0 && g->hottest > s->good_dc) ? g->hottest : s->good_dc);
		uint32_t r = x < 1150 ? 0u : MIN(6u, 1u + (uint32_t)(x - 1150) / 10u);
		if (cpu_dc >= 1200) r = 6u;
		else if (cpu_dc >= 1190 || ct == 3u) r = MAX(r, 5u);
		else if (cpu_dc >= 1150 || ct == 2u) r = MAX(r, 4u);
		if (!ok) r = MAX(r, 4u);
		if (!mem) r = MAX(r, 3u);
		if (s->vote_fault) r = MAX(r, 5u);
		uint32_t p = s->staged ? s->step : seed[MIN(tier, 3u)];
		if (!s->staged) s->cool_us = 0;
		if (r >= p || !ok || !mem || MAX(x, cpu_dc) > 1110 + 10 * (int32_t)p)
			s->cool_us = 0;
		else if (!s->cool_us) s->cool_us = now;
		else if (now - s->cool_us >= 2000000ull) { --p; s->cool_us = 0; }
		s->step = MAX(p, r);
		s->last_us = now;
		s->staged = true;
		tier = pub[s->step];
		while (ceiling > 1 && gpu_opps[ceiling - 1].hz > mhz[s->step] * 1000000u) --ceiling;
		goto publish;
	}
	if (s->staged) {
		s->staged = false;
		s->cool_us = s->last_us = 0;
		s->hold_ticks = smooth ? 15u : 0u;
		s->cool_streak = 0;
	}
	if (s->hold_ticks) s->hold_ticks--;
	if (source) {
		/* Only direct GPUSS peaks bypass smoothing at Tier 2/3. */
		const int32_t hot_dc = source == 1u ? MAX(raw_dc, eval_dc) : eval_dc;
		if (hot_dc >= trips[2]) tier = 3;
		else if (hot_dc >= trips[1] && tier < 2) tier = 2;
		else if (eval_dc >= trips[0] && tier < 1) tier = 1;

		if (tier > s->tier) {
			s->hold_ticks = smooth ? 15u : 0u;
			s->cool_streak = 0;
		} else {
			/* Never relax a GPUSS tier on an incomplete (<11 ch) TSENS5 scan. */
			const bool allow_cool = (!mode2 && !asleep_safety) || full_gpuss;
			if (tier && allow_cool && hot_dc <= trips[tier - 1] - 30) {
				if (!smooth || (!s->hold_ticks && ++s->cool_streak >= 3u)) {
					while (tier && hot_dc <= trips[tier - 1] - 30) tier--;
					s->cool_streak = 0;
				}
			} else {
				s->cool_streak = 0;
			}
		}
	}
	/* Use this board's OPP table, not another device's level numbers.
	 * Keep the paired DDR vote and every pre-existing cap in force. */
	static const uint32_t limits_hz[] = { 0, 1000000000u, 826000000u, 578000000u };
	while (tier && ceiling > 1 && gpu_opps[ceiling - 1].hz > limits_hz[tier]) ceiling--;
publish:
	if (tier != s->tier || ceiling != s->ceiling || first != s->first_c || source != s->source) {
		printf("[BALDUR-A840] thermal: source=%s temp_dC=%d(raw=%d,smooth=%u,step=%u) first_C=%u tier=%u policy_max_MHz=%u\n",
		    source == 1 ? "gpuss" : source == 2 ? "cpu" : "none", eval_dc, raw_dc, (unsigned)smooth,
		    s->staged ? s->step : 0u, first, tier, gpu_opps[ceiling - 1].hz / 1000000u);
	}
	s->tier = tier;
	s->dc = raw_dc;
	s->source = source;
	s->first_c = first;
	s->ceiling = ceiling;
	s->elapsed_ns = 0;
}

static uint32_t
gpu_thermal_limit(const struct gpu_thermal_state *s)
{
	uint32_t cap = s->ceiling;
	const uint32_t tcap = __atomic_load_n(&baldur_a840_thermal_top, __ATOMIC_RELAXED);
	const uint32_t bcap = __atomic_load_n(&baldur_a840_body_top, __ATOMIC_RELAXED);
	if (tcap && tcap < cap) cap = tcap;
	if (bcap && bcap < cap) cap = bcap;
	const uint64_t sample = ((uint64_t)(gpu_opps[cap - 1].hz / 1000000u) << 48) |
	    ((uint64_t)s->tier << 40) | ((uint64_t)s->source << 32) | (uint32_t)s->dc;
	__atomic_store_n(&gpu_thermal_snapshot, sample, __ATOMIC_RELEASE);
	return cap;
}

#define GMU_AO_GPU_CX_BUSY_MASK       0x23b0eu
#define GMU_POWER_COUNTER_ENABLE_A8   0x1fc10u
#define GMU_POWER_COUNTER_SELECT_XO0  0x1fc40u
#define GMU_POWER_COUNTER_XO0_L       0x1fca0u
#define GMU_POWER_COUNTER_XO0_H       0x1fca1u
#define DCVS_INITIAL        3u
#define DCVS_BOOST_MIN_HZ   578000000u
#define DCVS_BOOST_NS       (50ull * NSEC_PER_MSEC)
#define DCVS_IDLE_NS        (80ull * NSEC_PER_MSEC)
#define DCVS_CEILING_NS     (50ull * NSEC_PER_MSEC)
#define DCVS_WAKE_HZ        826000000u
#define DCVS_ACTIVE_MS      8u
#define DCVS_QUIET_MS       24u
#define DCVS_UI_GAP_NS      (45ull * NSEC_PER_MSEC)
#define DCVS_UI_HOLD_NS     (160ull * NSEC_PER_MSEC)
#define DCVS_BATT_QUIET_NS  (64ull * NSEC_PER_MSEC)
#define DCVS_UI_HZ          902000000u
#define DCVS_UI_COOL_HZ     1000000000u
#define DCVS_AC_IDLE_HZ     578000000u
#define DCVS_AC_DISP_HZ     646000000u
#define DCVS_DISP_HOLD_NS   (250ull * NSEC_PER_MSEC)

enum gpu_boost_reason {
	GPU_BOOST_NONE, GPU_BOOST_WAKE, GPU_BOOST_TOUCH, GPU_BOOST_QUEUE, GPU_BOOST_BUSY, GPU_BOOST_BURST,
	GPU_BOOST_COUNT
};

/* One static-screen update can produce two submissions (WindowServer
 * and rotation). A single newly posted fence on an idle wake is expected.
 * Recheck within one tick and promote any outstanding work immediately. */
static enum gpu_boost_reason
gpu_pick_boost(uint32_t kicks, uint32_t submitted, uint32_t depth, uint64_t busy_ns, uint64_t ns)
{
	const bool wake = (kicks & GPU_KICK_RESUME) != 0;
	if (kicks & (GPU_KICK_TOUCH | GPU_KICK_DISPLAY)) return GPU_BOOST_TOUCH;
	if (depth > 1 || (depth && !wake)) return GPU_BOOST_QUEUE;
	if (busy_ns * 4 >= ns) return GPU_BOOST_BUSY;
	if (submitted >= (wake ? 3u : 2u)) return GPU_BOOST_BURST;
	return wake ? GPU_BOOST_WAKE : GPU_BOOST_NONE;
}

static const uint8_t gpu_opp_bw[] = { 1, 1, 1, 2, 2, 2, 3, 3, 3, 3, 5, 5, 7, 7, 9, 9, 11, 11 };
/* Aligned with TB323FU 0227 / upstream 0003: avoid DDR drops at 826/902/1000/1050 MHz. */
static const uint8_t gpu_opp_bw_tuned[] = { 1, 1, 1, 2, 2, 2, 3, 3, 3, 3, 5, 5, 9, 9, 10, 11, 11, 11 };

/* As in iceland's IcelandGpuPower.cpp, distinguish an isolated desktop
 * update from continuous mouse/touch compositing. Use our own OPP table:
 * the initial WindowServer + rotation pair counts as one quiet update. */
struct gpu_ui_window {
	uint64_t last_submit, last_display, ui_until, wake_until, peak_until, display_until, panel_until;
	uint32_t streak;
};

/* A compositor refresh can submit once in WindowServer and once in the
 * rotation service. Two display events within the normal UI interval
 * are motion. Never filter direct input, apps, panel wake or queue stress. */
static bool
gpu_isolated_frame(struct gpu_ui_window *ui, uint64_t now, uint32_t kicks, uint32_t depth,
    uint64_t head_ns, bool heavy, bool app)
{
	bool motion = false;
	if (kicks & GPU_KICK_DISPLAY) {
		motion = ui->last_display && now - ui->last_display <= DCVS_UI_GAP_NS;
		ui->last_display = now;
	}
	return !motion && !app && !heavy && depth <= 1u && head_ns < 5500ull * NSEC_PER_USEC &&
	    !(kicks & (GPU_KICK_TOUCH | GPU_KICK_PANEL_WAKE | GPU_KICK_BACKLOG)) &&
	    now >= ui->panel_until;
}

static uint32_t
gpu_ui_floor_ex(struct gpu_ui_window *ui, uint64_t now, uint32_t kicks, uint32_t submitted,
    uint32_t depth, uint64_t head_ns, bool heavy, uint32_t ui_hz, uint32_t peak_hz, bool isolated)
{
	const bool battery = baldur_power_source_state && baldur_power_source_state() == 0;
	if (submitted) {
		/* Servicing isolated 32-45 ms updates promptly must not turn
		 * three of them into a perpetual UI and DDR boost. A real burst,
		 * touch, backlog or heavy work still gets the normal response. */
		const bool sparse = (kicks & GPU_KICK_FOLLOW) && submitted <= 2u && depth <= 1u && !heavy;
		const bool repeat = ui->last_submit && now - ui->last_submit <= DCVS_UI_GAP_NS &&
		    !(kicks & GPU_KICK_RESUME) && !sparse;
		if (!repeat) ui->streak = 0;
		ui->streak = MIN(ui->streak + MIN(submitted, 3u), 3u);
		/* One retired desktop update can straddle two samples (1 + 1). */
		const bool light_start = battery && !depth && !heavy &&
		    now >= ui->ui_until && now >= ui->peak_until &&
		    now - ui->last_submit < 2ull * DCVS_ACTIVE_MS * NSEC_PER_MSEC;
		if (repeat && ui->streak >= ((light_start || isolated) ? 3u : 2u))
			ui->ui_until = now + DCVS_UI_HOLD_NS;
		ui->last_submit = now;
		ui->wake_until = now + DCVS_WAKE_NS;
	}
	if (kicks & (GPU_KICK_TOUCH | GPU_KICK_DISPLAY)) {
		/* Keep the first frame warm, without extending a 160 ms boost
		 * across slow, unrelated desktop updates. */
		if (isolated) ui->wake_until = now + DCVS_WAKE_NS;
		else ui->ui_until = now + DCVS_UI_HOLD_NS;
		ui->display_until = now + DCVS_DISP_HOLD_NS;
	}
	/* A panel transition spans the first full compositor sampling window.
	 * Ordinary display updates must never extend this one-shot floor. */
	if (kicks & GPU_KICK_PANEL_WAKE) ui->panel_until = now + 1600ull * NSEC_PER_MSEC;
	/* Watch the same outstanding fence, not a new single fence in each
	 * sample. Keep a short peak for a backlog or a missed frame budget. */
	const bool backlog = depth > ((kicks & GPU_KICK_RESUME) ? 2u : 1u);
	if (heavy || backlog || head_ns >= 5500ull * NSEC_PER_USEC)
		ui->peak_until = now + DCVS_WAKE_NS;
	if (now < ui->peak_until) return peak_hz;
	/* Expire UI/DDR votes on Battery after 64 ms without a submit or touch. */
	if (battery && !depth && now < ui->ui_until && now - ui->last_submit >= DCVS_BATT_QUIET_NS &&
	    ui->ui_until - now <= DCVS_UI_HOLD_NS - DCVS_BATT_QUIET_NS)
		ui->ui_until = 0;
	if (now < ui->ui_until || now < ui->panel_until) return ui_hz;
	if (now < ui->wake_until) return DCVS_WAKE_HZ;
	/* R165: On AC/bypass while panel is awake, avoid 222 MHz / BW1 cold-frame
	 * rotation stalls (11.6 ms) by keeping a cool 578/646 MHz interactive floor. */
	if (!battery) {
		return (now < ui->display_until) ? DCVS_AC_DISP_HZ : DCVS_AC_IDLE_HZ;
	}
	return 0;
}

static uint32_t
gpu_ui_floor(struct gpu_ui_window *ui, uint64_t now, uint32_t kicks, uint32_t submitted,
    uint32_t depth, uint64_t head_ns, bool heavy, uint32_t peak_hz)
{
	return gpu_ui_floor_ex(ui, now, kicks, submitted, depth, head_ns, heavy, DCVS_UI_HZ, peak_hz, false);
}

#define UCHE_CLIENT_PF_A8XX 0x0e11u
static uint32_t gpu_fault_fsr, gpu_fault_far_lo, gpu_fault_far_hi;

static void
gpu_fault_check(void)
{
	const uint32_t fsr = gpu_rd(gpu_smmu_va, gpu_smmu.cb + 0x58);
	if ((fsr & ~0x400u) == 0) {
		gpu_fault_fsr = fsr;
		return;
	}
	const uint32_t far_lo = gpu_rd(gpu_smmu_va, gpu_smmu.cb + 0x60);
	const uint32_t far_hi = gpu_rd(gpu_smmu_va, gpu_smmu.cb + 0x64);
	const uint32_t fsynr0 = gpu_rd(gpu_smmu_va, gpu_smmu.cb + 0x68);
	const uint32_t fsynr1 = gpu_rd(gpu_smmu_va, gpu_smmu.cb + 0x6c);
	/* Always clear FSR (and terminate stalled CB transactions if FSR_SS is set)
	 * so subsequent distinct faults are not permanently masked. */
	gpu_wr(gpu_smmu_va, gpu_smmu.cb + 0x58, fsr);
	if (fsr & SMMU_FSR_SS) {
		gpu_wr(gpu_smmu_va, gpu_smmu.cb + SMMU_CB_RESUME, 1u);
	}
	if (fsr == gpu_fault_fsr && far_lo == gpu_fault_far_lo && far_hi == gpu_fault_far_hi) {
		return;
	}
	gpu_fault_fsr = fsr;
	gpu_fault_far_lo = far_lo;
	gpu_fault_far_hi = far_hi;
	__atomic_fetch_add(&gpu_fault_epoch, 1u, __ATOMIC_RELEASE);
	const volatile uint32_t *mem = (const volatile uint32_t *)(gpu_bufs[2].va + MEMPTRS_OFF);
	flush_dcache64((addr64_t)gpu_bufs[2].pa + MEMPTRS_OFF, 16, TRUE);
	const uint32_t ring = mem[1];
	uint32_t issued = baldur_a840_issued();
	gpu_status_page_publish(issued, ring);
	struct gpu_hist snap = { 0 };
	char cname[sizeof(gpu_clients[0].name)] = "?";
	if (lck_mtx_try_lock(&gpu_lock)) {
		issued = gpu_seqno;
		snap = gpu_hist[(ring + 1) % GPU_HIST];
		if (snap.seq == ring + 1 && snap.client >= 0 && snap.client < (int)GPU_MAX_CLIENTS &&
		    gpu_clients[snap.client].used) {
			strlcpy(cname, gpu_clients[snap.client].name, sizeof(cname));
		}
		lck_mtx_unlock(&gpu_lock);
	}
	uint32_t uche_pf = 0xdeadbeefu;
	if (gpu_oob_transient_acquire()) {
		uche_pf = gr(UCHE_CLIENT_PF_A8XX);
		gpu_oob_transient_release();
	}
	printf("[BALDUR-A840] FAULT: fsr %08x far %08x%08x fsynr0 %08x fsynr1 %08x uche client pf %08x; retired %u issued %u; "
	    "next fence %u client %d (%s) thread %u ibs %u ib0 %llx+%u\n", fsr,
	    far_hi, far_lo, fsynr0, fsynr1, uche_pf, ring, issued, snap.seq, snap.client,
	    cname, snap.thread, snap.n, (unsigned long long)snap.ib0, snap.dw0);
}

static uint64_t
gpu_busy_ticks(void)
{
	uint32_t hi = gmu_rd(GMU_POWER_COUNTER_XO0_H), lo = gmu_rd(GMU_POWER_COUNTER_XO0_L);
	uint32_t hi2 = gmu_rd(GMU_POWER_COUNTER_XO0_H);
	if (hi2 != hi) {
		lo = gmu_rd(GMU_POWER_COUNTER_XO0_L);
	}
	return ((uint64_t)hi2 << 32) | lo;
}

static bool
gpu_vote(uint32_t perf, uint32_t bw)
{
	static uint32_t vote[4];
	vote[1] = 1;
	vote[2] = perf;
	vote[3] = bw;
	return hfi_send(HFI_H2F_MSG_GX_BW_PERF_VOTE, vote, 4);
}

static uint32_t
gpu_level_for(uint64_t hz, uint32_t top)
{
	uint32_t l = 1;
	while (l < top && gpu_opps[l - 1].hz < hz) {
		l++;
	}
	return l;
}

/* gpu_retired() already refreshed this 16-byte writeback block. RPTR
 * updates can be coarse. An unchanged value alone does not imply a hang. */
struct gpu_head_sample {
	uint32_t br, bv, bv_seq, mhz;
};

static struct gpu_head_sample
gpu_head_sample(uint32_t level)
{
	const volatile uint32_t *m = (const volatile uint32_t *)(gpu_bufs[2].va + MEMPTRS_OFF);
	return (struct gpu_head_sample){ m[0], m[2], m[3], gpu_opps[level - 1].hz / 1000000 };
}

/* Difference two snapshots over the workload of interest. Only the GMU XO
 * busy counter measures GPU activity. GX and DDR votes are HFI requests,
 * not measured clocks or throughput. Queue depth is sampled, not timed. */
struct baldur_dvfs_stats {
	struct gpuss_sample gpuss;
	uint64_t stamp_ns, elapsed_ns, busy_ns, vote_ns[NGPU], extra_bw_ns;
	uint64_t cpu_limit_ns, gpu_limit_ns, clip_ns;
	uint64_t samples, pending, backlog, head16, head48, failures;
	uint64_t follow, follow_quiet, follow_empty;
	uint64_t display_kicks, single_kicks, touch_kicks, app_batches, memlat_requests;
	uint32_t issued, retired, depth, vote, demand, bw, cap, thermal_cap;
	uint32_t cpu_tier, gpu_tier, source;
	int32_t cpu_dc, gpu_dc;
	int32_t ddr_dc;
	uint32_t bw_policy, bw_cap;
	bool ddr_valid, ddr_hot, dp_active;
};

/* One DCVS writer with its own totals. A concurrent reader can defer
 * publication by one tick without blocking the governor or losing counts. */
LCK_MTX_DECLARE(baldur_dvfs_lock, &gpu_lck_grp);
static struct baldur_dvfs_stats baldur_dvfs_last;

static void
baldur_dvfs_account(struct baldur_dvfs_stats *s, uint64_t ns, uint64_t busy_ns)
{
	/* Charge the elapsed time to the previous decision, including on a
	 * thermal transition. Index 0 denotes an unconfirmed initial vote. */
	s->elapsed_ns += ns;
	s->busy_ns += busy_ns;
	s->vote_ns[s->vote] += ns;
	if (s->vote && s->bw > gpu_opp_bw[s->vote - 1]) s->extra_bw_ns += ns;
	if (s->cpu_tier > 0 && s->cpu_tier <= 3) s->cpu_limit_ns += ns;
	if (s->gpu_tier) s->gpu_limit_ns += ns;
	if (s->demand > s->cap) s->clip_ns += ns;
}

static uint32_t
baldur_vote_mhz(uint32_t level)
{
	return level ? gpu_opps[level - 1].hz / 1000000u : 0;
}

extern uint64_t baldur_panel_swaps(void) __attribute__((weak_import));
extern uint64_t baldur_panel_counters(uint32_t *, uint32_t *, uint32_t *) __attribute__((weak_import));
extern uint64_t baldur_dp_latches(uint64_t *underruns) __attribute__((weak_import));
extern volatile uint32_t native_external_display_active __attribute__((weak_import));

static int
baldur_dvfs_read SYSCTL_HANDLER_ARGS
{
	(void)oidp;
	(void)arg1;
	(void)arg2;
	struct baldur_dvfs_stats s;
	lck_mtx_lock(&baldur_dvfs_lock);
	s = baldur_dvfs_last;
	lck_mtx_unlock(&baldur_dvfs_lock);
	if (!s.samples) return SYSCTL_OUT(req, "ready=0", sizeof("ready=0"));

	/* CPU and GPU run on different cadences. Report both ages, including
	 * a stopped sampler. No register access or governor wake on a read. */
	uint64_t at = 0, reads = 0, mhz = 0, now_ns, cpu_ns = 0;
	uint64_t read_us[2] = { 0 }, mhz_us[2] = { 0 }, top_us[2] = { 0 };
	/* TSENS1 (six cores) and TSENS3 (Prime), local zero-based channels.
	 * Report CPU temperature and tier at the CPU frequency sample time.
	 * Use the GPU thread view for legacy providers and DCVS residency. */
	int32_t hot[2] = { -1000, -1000 }, channel[2] = { -1, -1 };
	uint32_t valid[2] = { 0 };
	bool have_tsens = false;
	if (baldur_cpu_tsens_snapshot) {
		s.cpu_dc = -1000;
		s.cpu_tier = 0xffu;
	}
	if (baldur_cpu_freq_snapshot) {
		for (unsigned i = 0; i < 2; ++i) {
			mhz = baldur_cpu_freq_snapshot(&at, &reads, read_us, mhz_us, top_us);
			if (!at) continue;
			if (!baldur_cpu_tsens_snapshot) break;
			have_tsens = baldur_cpu_tsens_snapshot(at, hot, channel, valid, &s.cpu_dc, &s.cpu_tier);
			if (have_tsens) break;
		}
	}
	uint64_t compare_us[2] = { 0 }, target_us[2] = { 0 }, below_us[2] = { 0 };
	const bool have_compare = at && baldur_cpu_vote_snapshot &&
	    baldur_cpu_vote_snapshot(at, compare_us, target_us, below_us);
	uint32_t dsi_left = 0, dsi_right = 0, dsi_epoch = 0;
	uint64_t dsi_ns = 0;
	const uint64_t stamp = baldur_panel_counters ? baldur_panel_counters(&dsi_left, &dsi_right, &dsi_epoch) : 0;
	if (stamp) absolutetime_to_nanoseconds(stamp, &dsi_ns);
	absolutetime_to_nanoseconds(mach_absolute_time(), &now_ns);
	if (at) absolutetime_to_nanoseconds(at, &cpu_ns);
	uint64_t under = 0;
	const uint64_t panel = baldur_panel_swaps ? baldur_panel_swaps() : 0;
	const uint64_t dp = baldur_dp_latches ? baldur_dp_latches(&under) : 0;
	char text[2048];
	int used = snprintf(text, sizeof(text),
	    "ready=1 stamp_us=%llu gpu_age_us=%llu elapsed_us=%llu busy_us=%llu samples=%llu pending=%llu backlog=%llu "
	    "issued=%u retired=%u depth=%u head16=%llu head48=%llu "
	    "cpu_req_mhz=%u/%u cpu_get_mhz=%u/%u cpu_get_count=%u/%u cpu_age_us=%lld "
	    "cpu_read_us=%llu/%llu cpu_mhz_us=%llu/%llu cpu_top_us=%llu/%llu "
	    "cpu_cmp_ok=%u cpu_cmp_us=%llu/%llu cpu_target_mhz_us=%llu/%llu cpu_below_us=%llu/%llu "
	    "cpu_dC=%d cpu_tier=%u cpu_limit_us=%llu gpu_dC=%d gpu_src=%s gpu_tier=%u gpu_limit_us=%llu "
	    "cpu_tsens_us=%llu cpu_hot_dC=%d/%d cpu_hot_ch=%d/%d cpu_valid=%u/%u "
	    "gpu_demand_mhz=%u gpu_thermal_cap_mhz=%u gpu_cap_mhz=%u gpu_clip_us=%llu "
	    "gpu_vote_mhz=%u bw_vote=%u bw_vote_kBps=%u extra_bw_us=%llu vote_errors=%llu "
	    "follow=%llu/%llu/%llu ui_kicks=%llu/%llu/%llu app_batches=%llu ml_requests=%llu "
	    "display_us=%llu panel_swaps=%llu dp_latches=%llu dp_under=%llu dsi_us=%llu dsi_frames=%u/%u dsi_epoch=%u gpu_vote_us=",
	    s.stamp_ns / 1000ull, (now_ns - s.stamp_ns) / 1000ull, s.elapsed_ns / 1000ull, s.busy_ns / 1000ull,
	    (unsigned long long)s.samples, (unsigned long long)s.pending, (unsigned long long)s.backlog,
	    s.issued, s.retired, s.depth, (unsigned long long)s.head16, (unsigned long long)s.head48,
	    (unsigned)mhz & 65535u, (unsigned)(mhz >> 16) & 65535u,
	    (unsigned)(mhz >> 32) & 65535u, (unsigned)(mhz >> 48),
	    (unsigned)reads, (unsigned)(reads >> 32), at ? (long long)((now_ns - cpu_ns) / 1000ull) : -1ll,
	    (unsigned long long)read_us[0], (unsigned long long)read_us[1],
	    (unsigned long long)mhz_us[0], (unsigned long long)mhz_us[1],
	    (unsigned long long)top_us[0], (unsigned long long)top_us[1],
	    (unsigned)have_compare, (unsigned long long)compare_us[0], (unsigned long long)compare_us[1],
	    (unsigned long long)target_us[0], (unsigned long long)target_us[1],
	    (unsigned long long)below_us[0], (unsigned long long)below_us[1],
	    s.cpu_dc, s.cpu_tier, s.cpu_limit_ns / 1000ull, s.gpu_dc,
	    s.source == 1 ? "gpuss" : s.source == 2 ? "cpu" : "none", s.gpu_tier, s.gpu_limit_ns / 1000ull,
	    have_tsens ? cpu_ns / 1000ull : 0ull, hot[0], hot[1], channel[0], channel[1], valid[0], valid[1],
	    baldur_vote_mhz(s.demand), baldur_vote_mhz(s.thermal_cap), baldur_vote_mhz(s.cap), s.clip_ns / 1000ull,
	    baldur_vote_mhz(s.vote), s.bw, gpu_ddr_kbps[s.bw], s.extra_bw_ns / 1000ull, (unsigned long long)s.failures,
	    s.follow, s.follow_quiet, s.follow_empty,
	    s.display_kicks, s.single_kicks, s.touch_kicks, s.app_batches, s.memlat_requests,
	    now_ns / 1000ull, (unsigned long long)panel, (unsigned long long)dp, (unsigned long long)under,
	    dsi_ns / 1000ull, dsi_left, dsi_right, dsi_epoch);
	for (uint32_t i = 0; i < NGPU; i++) {
		if (used < 0 || (size_t)used >= sizeof(text)) return EOVERFLOW;
		int len = snprintf(text + used, sizeof(text) - (size_t)used, "%s%u:%llu",
		    i ? "," : "", baldur_vote_mhz(i), s.vote_ns[i] / 1000ull);
		if (len < 0 || (size_t)len >= sizeof(text) - (size_t)used) return EOVERFLOW;
		used += len;
	}
	return SYSCTL_OUT(req, text, (size_t)used + 1);
}
SYSCTL_PROC(_hw, OID_AUTO, baldur_dvfs, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    NULL, 0, baldur_dvfs_read, "A", "Baldur CPU and GPU governor samples and cumulative residency");

/* Writes require the kernel's normal root sysctl authorization. Reads
 * only return the latest published snapshot. No MMIO or wakeup here. */
static struct gpuss_sample
gpuss_snapshot(void)
{
	lck_mtx_lock(&baldur_dvfs_lock);
	struct gpuss_sample g = baldur_dvfs_last.gpuss;
	lck_mtx_unlock(&baldur_dvfs_lock);
	return g;
}

static int
gpuss_mode SYSCTL_HANDLER_ARGS
{
	(void)oidp; (void)arg1; (void)arg2;
	uint32_t old = __atomic_load_n(&gpuss_request, __ATOMIC_ACQUIRE);
	int value = (int)(old & 3u), changed = 0;
	if (req->newptr && req->newlen != sizeof(value)) return EINVAL;
	int err = sysctl_io_number(req, value, sizeof(value), &value, &changed);
	if (err || !changed) return err;
	if (value < 0 || value > 2) return EINVAL;
	if ((unsigned)value == (old & 3u)) return 0;
	if (value == 2) {
		struct gpuss_sample g = gpuss_snapshot();
		uint64_t now;
		absolutetime_to_nanoseconds(mach_absolute_time(), &now);
		if ((old & 3u) != 1u || g.request != old || g.full < 3 ||
		    !g.stamp_us || now / 1000ull - g.stamp_us > 500000ull ||
		    (__atomic_load_n(&baldur_screen_state, __ATOMIC_ACQUIRE) & 1u)) return EBUSY;
	}
	uint32_t next = ((old & ~3u) + 4u) | (uint32_t)value;
	return __atomic_compare_exchange_n(&gpuss_request, &old, next, false,
	    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE) ? 0 : EBUSY;
}
SYSCTL_PROC(_hw, OID_AUTO, baldur_gpuss_mode, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    NULL, 0, gpuss_mode, "I", "This boot only, 0 CPU fallback, 1 observe, 2 GPUSS");

static int
gpuss_read SYSCTL_HANDLER_ARGS
{
	(void)oidp; (void)arg1; (void)arg2;
	struct gpuss_sample g = gpuss_snapshot();
	uint64_t now;
	absolutetime_to_nanoseconds(mach_absolute_time(), &now);
	char text[192];
	int n = snprintf(text, sizeof(text),
	    "mode=%u sample_us=%llu age_us=%lld hot_dC=%d channel=%d valid=%u full=%u",
	    g.request & 3u, (unsigned long long)g.stamp_us,
	    g.stamp_us ? (long long)(now / 1000ull - g.stamp_us) : -1LL,
	    g.stamp_us ? g.hottest : -1000, g.stamp_us ? g.channel : -1, g.valid, g.full);
	if (n < 0 || (size_t)n >= sizeof(text)) return EOVERFLOW;
	return SYSCTL_OUT(req, text, (size_t)n + 1);
}
SYSCTL_PROC(_hw, OID_AUTO, baldur_gpuss, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    NULL, 0, gpuss_read, "A", "Baldur TSENS5 GPUSS sample, decimal validity mask");

static int
gpu_bw_status_read SYSCTL_HANDLER_ARGS
{
	(void)oidp; (void)arg1; (void)arg2;
	lck_mtx_lock(&baldur_dvfs_lock);
	struct baldur_dvfs_stats s = baldur_dvfs_last;
	lck_mtx_unlock(&baldur_dvfs_lock);
	char text[160];
	int n = snprintf(text, sizeof(text),
	    "policy=%u ddr_dC=%d ddr_valid=%u ddr_hot=%u dp_active=%u bw=%u bw_cap=%u bw_kBps=%u",
	    s.bw_policy, s.ddr_valid ? s.ddr_dc : -1000, (unsigned)s.ddr_valid,
	    (unsigned)s.ddr_hot, (unsigned)s.dp_active, s.bw, s.bw_cap,
	    s.bw < NBW ? gpu_ddr_kbps[s.bw] : 0u);
	if (n < 0 || (size_t)n >= sizeof(text)) return EOVERFLOW;
	return SYSCTL_OUT(req, text, (size_t)n + 1);
}
SYSCTL_PROC(_hw, OID_AUTO, baldur_bw_status, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    NULL, 0, gpu_bw_status_read, "A", "Baldur DDR bandwidth policy and TSENS5 ch11 status");

extern int baldur_dpu_ext_smmu_set(int mode) __attribute__((weak_import));
extern int baldur_dpu_ext_smmu_get(void) __attribute__((weak_import));
extern size_t baldur_dpu_ext_smmu_format(char *buf, size_t cap) __attribute__((weak_import));

static int
dpu_ext_smmu_ctl SYSCTL_HANDLER_ARGS
{
	(void)oidp; (void)arg1; (void)arg2;
	int cur = baldur_dpu_ext_smmu_get ? baldur_dpu_ext_smmu_get() : 0;
	int val = cur;
	int err = sysctl_handle_int(oidp, &val, 0, req);
	if (err || !req->newptr) return err;
	if (!baldur_dpu_ext_smmu_set) return ENOTSUP;
	return baldur_dpu_ext_smmu_set(val);
}
SYSCTL_PROC(_hw, OID_AUTO, baldur_dpu_ext_smmu, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    NULL, 0, dpu_ext_smmu_ctl, "I", "This boot only: 0 off, 1 DPU SID 0x0800 CB takeover, 2 external 4K120 zero-copy");

static int
dpu_ext_smmu_stats_read SYSCTL_HANDLER_ARGS
{
	(void)oidp; (void)arg1; (void)arg2;
	char text[256];
	size_t n = baldur_dpu_ext_smmu_format
	    ? baldur_dpu_ext_smmu_format(text, sizeof(text))
	    : (size_t)snprintf(text, sizeof(text), "unavailable");
	if (n >= sizeof(text)) return EOVERFLOW;
	return SYSCTL_OUT(req, text, n + 1);
}
SYSCTL_PROC(_hw, OID_AUTO, baldur_dpu_ext_smmu_stats, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    NULL, 0, dpu_ext_smmu_stats_read, "A", "Baldur DPU13 external SMMU zero-copy slot cache and fault counters");

extern size_t baldur_dpu_format_layers(char *buf, size_t cap) __attribute__((weak_import));
extern int baldur_dpu_layers_enable_get(void) __attribute__((weak_import));
extern int baldur_dpu_layers_enable_set(int enable) __attribute__((weak_import));

static int
dpu_layers_read SYSCTL_HANDLER_ARGS
{
	(void)oidp; (void)arg1; (void)arg2;
	char text[512];
	size_t n = baldur_dpu_format_layers
	    ? baldur_dpu_format_layers(text, sizeof(text))
	    : (size_t)snprintf(text, sizeof(text), "unavailable");
	if (n >= sizeof(text)) return EOVERFLOW;
	return SYSCTL_OUT(req, text, n + 1);
}
SYSCTL_PROC(_hw, OID_AUTO, baldur_dpu_layers, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    NULL, 0, dpu_layers_read, "A", "Baldur DPU13 4-layer hardware compositing status and counters");

static int
dpu_layers_en_ctl SYSCTL_HANDLER_ARGS
{
	(void)oidp; (void)arg1; (void)arg2;
	int val = baldur_dpu_layers_enable_get ? baldur_dpu_layers_enable_get() : 0;
	int err = sysctl_handle_int(oidp, &val, 0, req);
	if (err || !req->newptr) return err;
	if (val < 0 || val > 2) return EINVAL;
	if (!baldur_dpu_layers_enable_set) return ENOTSUP;
	return baldur_dpu_layers_enable_set(val);
}
SYSCTL_PROC(_hw, OID_AUTO, baldur_dpu_layers_en, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    NULL, 0, dpu_layers_en_ctl, "I", "This boot only: 0 single-layer fallback, 1 enable DPU13 multi-layer compositing, 2 run live 10-frame 4-layer flip self-test");

extern size_t baldur_dpu_format_timing(char *buf, size_t cap) __attribute__((weak_import));
extern size_t baldur_dpu_format_standby_audit(char *buf, size_t cap) __attribute__((weak_import));
extern int baldur_dpu_standby_mode_get(void) __attribute__((weak_import));
extern int baldur_dpu_standby_mode_set(int mode) __attribute__((weak_import));
extern size_t baldur_dpu_format_dfps_status(char *buf, size_t cap) __attribute__((weak_import));
extern uint32_t baldur_dpu_refresh_get(void) __attribute__((weak_import));
extern int baldur_dpu_refresh_set(uint32_t target_hz) __attribute__((weak_import));
extern size_t baldur_touch_format_status(char *buf, size_t cap) __attribute__((weak_import));
extern int baldur_touch_get_sense_mode(void) __attribute__((weak_import));
extern int baldur_touch_set_sense_mode(int mode) __attribute__((weak_import));
extern int baldur_power_mode_get(void) __attribute__((weak_import));

static int
dpu_timing_read SYSCTL_HANDLER_ARGS
{
	(void)oidp; (void)arg1; (void)arg2;
	char text[768];
	size_t n = baldur_dpu_format_timing
	    ? baldur_dpu_format_timing(text, sizeof(text))
	    : (size_t)snprintf(text, sizeof(text), "unavailable");
	if (n >= sizeof(text)) n = sizeof(text) - 1;
	return SYSCTL_OUT(req, text, n + 1);
}
SYSCTL_PROC(_hw, OID_AUTO, baldur_dpu_timing, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    NULL, 0, dpu_timing_read, "A", "Read-only ABL DSI0/1 + DPU13 INTF1/2 timing register census");

static int
disp_standby_audit_read SYSCTL_HANDLER_ARGS
{
	(void)oidp; (void)arg1; (void)arg2;
	char text[768];
	size_t n = baldur_dpu_format_standby_audit
	    ? baldur_dpu_format_standby_audit(text, sizeof(text))
	    : (size_t)snprintf(text, sizeof(text), "unavailable");
	if (n >= sizeof(text)) n = sizeof(text) - 1;
	return SYSCTL_OUT(req, text, n + 1);
}
SYSCTL_PROC(_hw, OID_AUTO, baldur_disp_standby_audit, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    NULL, 0, disp_standby_audit_read, "A", "Read-only Stage 1B/1C/1D DISP_CC/DSI0/DSI1/INTF1/2 standby hardware audit");

static int
disp_standby_mode_ctl SYSCTL_HANDLER_ARGS
{
	(void)oidp; (void)arg1; (void)arg2;
	int val = baldur_dpu_standby_mode_get ? baldur_dpu_standby_mode_get() : -1;
	int err = sysctl_handle_int(oidp, &val, 0, req);
	if (err || !req->newptr) return err;
	if (!baldur_dpu_standby_mode_set) return ENOTSUP;
	return baldur_dpu_standby_mode_set(val);
}
SYSCTL_PROC(_hw, OID_AUTO, baldur_disp_standby_mode, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    NULL, 0, disp_standby_mode_ctl, "I", "Display standby mode (0=30Hz DFPS, 1=audit, 2=LP DCS off/on, 3=DCS+DISP_CC gate)");

extern int baldur_ifpc_mark(uint32_t) __attribute__((weak_import));

/* gen80200 0x50030021 reads these flags in beginHmPwrCollapse. The
 * addresses are relative to the GMU, not CPU physical addresses. Read
 * only inside the existing firmware allocation. The register descriptors
 * below are metadata. Never dereference a device address from a descriptor
 * or touch the GMU aperture selector. */
struct gpu_ifpc_path {
	uint32_t features, idle_word;
	uint32_t sampled, hyst, fence, fence_next, flush_next, saved_list, range;
	uint32_t entries, complete, pipes, slices, first, last, final_reg;
};

/* Only the three writable extents described by this firmware image.
 * No MMIO, unallocated holes or addresses from other GMU mappings. */
static const volatile uint32_t *
gpu_ifpc_words(const struct gmu_buf *buf, uint32_t address, uint32_t bytes)
{
	static const uint32_t limits[] = { 138028u, 125600u, 169936u };
	const uint32_t region = address >> 20, off = address & 0xfffffu;
	if (!region || region > 3u || (address & 3u) || !buf->va || !buf->pa ||
	    bytes > limits[region - 1u] || off > limits[region - 1u] - bytes ||
	    address < buf->iova || (uint64_t)address + bytes - buf->iova > buf->bytes)
		return NULL;
	const uint64_t delta = address - buf->iova;
	flush_dcache64((addr64_t)buf->pa + delta, bytes, TRUE);
	return (const volatile uint32_t *)(buf->va + delta);
}

/* PERF is held and the HFI sender is serialized by gpu_oob_lock.
 * 0x50030021 uses DTCM+0x100 for the table base. Counts precede
 * 12-byte GX rows. CX starts at +0x188 and uses 8-byte rows. */
static unsigned
gpu_ifpc_dcvs(struct baldur_a840_dcvs_diff *result)
{
	if (gmu_rd(GMU_CORE_FW_VERSION) != BALDUR_A840_GMU_IDLE_FW) return 0;
	const uint32_t base = gmu_rd(GMU_CM3_DTCM_START + 0x100u / 4u);
	uint32_t words[BALDUR_A840_DCVS_CX + 2 * NGMU];
	_Static_assert(NGPU <= 32 && NGMU <= 16, "expanded GMU table");
	unsigned source = 0;
	if (!(base & 3u) && base >= GMU_DTCM_BASE &&
	    base - GMU_DTCM_BASE <= 0x4000u - sizeof(words)) {
		const uint32_t reg = GMU_CM3_DTCM_START + (base - GMU_DTCM_BASE) / 4u;
		for (unsigned i = 0; i < sizeof(words) / 4u; ++i) words[i] = gmu_rd(reg + i);
		source = 1;
	} else {
		const volatile uint32_t *p = gpu_ifpc_words(&gmu_bufs[0], base, sizeof(words));
		if (!p) return 0;
		for (unsigned i = 0; i < sizeof(words) / 4u; ++i) words[i] = p[i];
		source = 2;
	}
	const uint32_t *gx = gpu_perf_msg + 5;
	*result = baldur_a840_check_dcvs(words, gx, NGPU, gx + 3 * NGPU + 2, NGMU);
	return source;
}

/* The GMU saves 16-byte entries terminated by a zero register address.
 * Inspect the table shape only, never the values. Bound the entire
 * snapshot to one of this version's three writable data extents. */
static void
gpu_ifpc_saved_shape(struct gpu_ifpc_path *s, const struct gmu_buf *buf, uint32_t list)
{
	const unsigned bytes = 64u * 16u;
	const volatile uint32_t *record = gpu_ifpc_words(buf, list, bytes);
	if (!record) return;
	for (unsigned i = 0; i < bytes / 16u; ++i, record += 4) {
		const uint32_t reg = record[0];
		if (!reg) { s->complete = 1; break; }
		if ((reg & 3u) || reg < 0x44000000u || reg >= 0x44100000u) break;
		const uint32_t word = (reg - 0x44000000u) >> 2;
		if (!i) s->first = word;
		s->last = word;
		s->pipes |= 1u << (record[1] & 15u);
		s->slices |= 1u << (record[2] & 7u);
		++s->entries;
	}
}

static struct gpu_ifpc_path
gpu_ifpc_snapshot_path(void)
{
	struct gpu_ifpc_path s = {0};
	const struct gmu_buf *buf = &gmu_bufs[0];
	const uint32_t control = 0x00100fb4u, scheduler = 0x0011f8f8u;
	if (gmu_rd(GMU_CORE_FW_VERSION) != BALDUR_A840_GMU_IDLE_FW ||
	    !buf->va || !buf->pa || buf->iova > control ||
	    scheduler + 4u - buf->iova > buf->bytes) return s;
	const uint64_t co = control - buf->iova, so = scheduler - buf->iova;
	flush_dcache64((addr64_t)buf->pa + co, 28, TRUE);
	flush_dcache64((addr64_t)buf->pa + so, 4, TRUE);
	const volatile uint32_t *p = (const volatile uint32_t *)(buf->va + co);
	/* Firmware 0x50030021: FEATURE_CTRL updates the first feature
	 * bitmap at 0x102dfc. Keep its readback independent of the ring ACK.
	 * 0x11f8fc is also sampled by the idle timer routine (0x9b88). */
	const volatile uint32_t *bits = gpu_ifpc_words(buf, 0x00102dfcu, 4);
	const volatile uint32_t *idle = gpu_ifpc_words(buf, 0x0011f8fcu, 4);
	if (bits) s.features = *bits;
	if (idle) s.idle_word = *idle;
	s.hyst = p[0];
	s.fence = p[3];
	const uint32_t list = p[5], final = p[6];
	s.saved_list = list != 0;
	if (list) gpu_ifpc_saved_shape(&s, buf, list);
	if (final >= 0x44000000u && final < 0x44100000u && !(final & 3u))
		s.final_reg = (final - 0x44000000u) >> 2;
	s.fence_next = gmu_rd(GMU_CM3_DTCM_START + 0xf0u / 4u) == 0;
	s.flush_next = *(const volatile uint32_t *)(buf->va + so) == 0;
	s.range = gmu_rd(GMU_AHB_FENCE_RANGE_0);
	s.sampled = 1;
	return s;
}

/* Both locks held, all commands retired, GX unfenced and PERF still held.
 * Use the host aperture only. The GMU has its own selector at 0x81d.
 * Never poke the firmware counters or try to release a busy condition. */
static int
gpu_ifpc_check_idle(void)
{
	const uint32_t version = gmu_rd(GMU_CORE_FW_VERSION);
	if (version != BALDUR_A840_GMU_IDLE_FW) {
		printf("[IFPC] unsupported idle layout fw=%08x\n", version);
		return ENOTSUP;
	}
	struct baldur_a840_idle_sample s = {0};
	for (unsigned i = 0; i < 3; ++i)
		s.pipe[i] = gr_pipe(i + 1u, BALDUR_A840_CP_PIPE_STATUS);
	gw(CP_APERTURE_CNTL_HOST, 0);
	s.cp2gmu = gr(BALDUR_A840_CP_CP2GMU_STATUS);
	s.context = gr(BALDUR_A840_CP_CONTEXT_SWITCH);
	s.keep = gmu_rd(BALDUR_A840_GMU_KEEPALIVE);
	s.preempt = gmu_rd(BALDUR_A840_GMU_PREEMPT_KEEPALIVE);
	for (unsigned i = 0; i < 10; ++i)
		s.pairs[i] = gmu_rd(BALDUR_A840_GMU_IDLE_PAIR_BASE + i);
	const uint32_t mask = baldur_a840_idle_blockers(&s);
	const struct gpu_ifpc_path path = gpu_ifpc_snapshot_path();
	printf("[IFPC] path=%u hyst=%x fence_shadow=%x need_fence=%u need_flush=%u save_list=%u range=%08x\n",
	    path.sampled, path.hyst, path.fence, path.fence_next, path.flush_next, path.saved_list, path.range);
	printf("[IFPC] fw=%08x blocked=%03x pipes=%x/%x/%x cp=%x ctx=%x keep=%x/%x "
	    "pairs=%x:%x,%x:%x,%x:%x,%x:%x,%x:%x\n", version, mask,
	    s.pipe[0], s.pipe[1], s.pipe[2], s.cp2gmu, s.context, s.keep, s.preempt,
	    s.pairs[0], s.pairs[1], s.pairs[2], s.pairs[3], s.pairs[4],
	    s.pairs[5], s.pairs[6], s.pairs[7], s.pairs[8], s.pairs[9]);
	return mask ? EBUSY : 0;
}

/* KGSL gen8_rbbm_perfctr_flush uses a separate HOST command pair.
 * Sample both sides of the request since DONE may already be set.
 * Keep PERF and the existing power votes unchanged throughout. */
static int
gpu_ifpc_host_flush(void)
{
	const uint32_t sram = gr(RBBM_PERFCTR_SRAM_INIT_STATUS);
	const uint32_t before = gr(RBBM_PERFCTR_FLUSH_HOST_STATUS);
	if (sram == UINT32_MAX || before == UINT32_MAX || !(sram & 1u)) {
		printf("[IFPC] host-flush skipped sram=%x before=%x\n", sram, before);
		return EIO;
	}
	gw(RBBM_PERFCTR_FLUSH_HOST_CMD, 1);
	gw(RBBM_SLICE_PERFCTR_FLUSH_HOST_CMD, 1);
	__asm__ volatile("dsb sy" ::: "memory");
	unsigned waits = 0;
	uint32_t status = gr(RBBM_PERFCTR_FLUSH_HOST_STATUS);
	const uint32_t first = status;
	while (!(status & 1u) && waits < 10u) {
		gpu_spin_us(10);
		++waits;
		status = gr(RBBM_PERFCTR_FLUSH_HOST_STATUS);
	}
	const uint32_t irq = gr(RBBM_INT_0_STATUS);
	const uint32_t ao = gmu_rd(GMU_AO_HOST_INTR_STATUS);
	printf("[IFPC] host-flush sram=%x before=%x first=%x after=%x waits=%u irq=%x ao=%x\n",
	    sram, before, first, status, waits, irq, ao);
	if (status == UINT32_MAX || irq || (ao & 0x29u) ||
	    gmu_check_fatal("host-flush", NULL, NULL, NULL)) return EIO;
	return (status & 1u) ? 0 : ETIMEDOUT;
}

/* Gen8 2.1 GX-only traffic halt. Observe both ACK edges, restore the
 * request even on timeout, and never touch global GBIF, reset or PERF. */
static int
gpu_ifpc_gx_halt(void)
{
	const uint32_t ctrl = gr(RBBM_GBIF_HALT);
	const uint32_t before = gr(RBBM_GBIF_HALT_ACK);
	if (ctrl || (before & 1u)) {
		printf("[IFPC] gx-halt skipped ctrl=%x before=%x\n", ctrl, before);
		return EBUSY;
	}
	gw(RBBM_GBIF_HALT, 1);
	__asm__ volatile("dsb sy" ::: "memory");
	uint32_t high = gr(RBBM_GBIF_HALT_ACK);
	unsigned rise = 0, fall = 0;
	while (!(high & 1u) && rise < 100u) {
		gpu_spin_us(1);
		++rise;
		high = gr(RBBM_GBIF_HALT_ACK);
	}
	gw(RBBM_GBIF_HALT, 0);
	__asm__ volatile("dsb sy" ::: "memory");
	const uint32_t after = gr(RBBM_GBIF_HALT);
	uint32_t low = gr(RBBM_GBIF_HALT_ACK);
	while ((low & 1u) && fall < 100u) {
		gpu_spin_us(1);
		++fall;
		low = gr(RBBM_GBIF_HALT_ACK);
	}
	const uint32_t irq = gr(RBBM_INT_0_STATUS);
	const uint32_t ao = gmu_rd(GMU_AO_HOST_INTR_STATUS);
	printf("[IFPC] gx-halt ack=%x/%x/%x ctrl=%x waits=%u/%u irq=%x ao=%x\n",
	    before, high, low, after, rise, fall, irq, ao);
	if (after || high == UINT32_MAX || low == UINT32_MAX || irq || (ao & 0x29u) ||
	    gmu_check_fatal("gx-halt", NULL, NULL, NULL)) return EIO;
	return (high & 1u) && !(low & 1u) ? 0 : ETIMEDOUT;
}

/* GPU and OOB locks held, PERF vote active, fence IRQ masked, ring idle.
 * Compare all restore entries on every present slice without modifying
 * the CP buffer. The sampler writes only the host aperture selector. */
static int
gpu_ifpc_check_pwrup(void)
{
	static uint32_t sample[BALDUR_A840_PWRUP_TOTAL_BYTES / sizeof(uint32_t)];
	const struct gmu_buf *b = &gpu_bufs[4];
	const uint32_t slices = gpu_rd(gpu_gmu, 0x03d9e000u + 0x87u * 4 - GMU_PA) & 7u;
	if (!slices || !b->va || !b->pa || b->bytes < sizeof(sample)) return EIO;
	flush_dcache64((addr64_t)b->pa, (unsigned)sizeof(sample), TRUE);
	__asm__ volatile("dsb sy" ::: "memory");
	const uint32_t *saved = (const uint32_t *)b->va;
	if (saved[0] || saved[1]) return EBUSY;
	for (unsigned i = 0; i < 3; ++i) {
		if (!(slices & (1u << i))) continue;
		size_t written = 0;
		const int rc = baldur_a840_ifpc_pack_pwrup(gpu_ifpc_pack_rd, gpu_ifpc_pack_wr, NULL,
		    1u << i, (uint8_t *)sample, sizeof(sample), &written);
		if (rc || written != sizeof(sample)) return EIO;
		const struct baldur_a840_reg_delta d = baldur_a840_ifpc_diff(saved, sample);
		const struct baldur_a840_profile profile = baldur_a840_sample_profile(sample);
		const uint32_t irq = gr(RBBM_INT_0_STATUS), ao = gmu_rd(GMU_AO_HOST_INTR_STATUS);
		printf("[IFPC] restore slice=%u mask=%x hdr=%08x layout=%u delta=%u/%u/%u "
		    "first=%x/%x saved=%08x live=%08x irq=%x ao=%x sp_rb=%08x/%08x/%08x/%08x\n",
		    i, slices, saved[3], d.layout,
		    d.values[0], d.values[1], d.values[2], d.aperture, d.reg, d.saved, d.live, irq, ao,
		    profile.sp, profile.sp2, profile.rb_br, profile.rb_bv);
		if (d.layout || irq || (ao & 0x29u) || gmu_check_fatal("restore-table", NULL, NULL, NULL))
			return EIO;
	}
	return 0;
}

/* Canoe GPUCC -> GCC debug muxes. Keep the GPU and PERF votes held.
 * Discard both the count and the measurement if a gate times out.
 * All debug selectors, branches and the XO/4 reference are restored. */
extern int baldur_rpmh_gmu_read(uint32_t *, uint32_t *) __attribute__((weak_import));
static vm_offset_t gpu_debug_gcc;

static uint32_t
gpu_clock_count(vm_offset_t gcc, uint32_t base, uint32_t ticks)
{
	gpu_wr(gcc, 0x48, base | 0x200000u);
	gpu_spin_us(1);
	gpu_wr(gcc, 0x48, base | ticks);
	gpu_wr(gcc, 0x48, base | ticks | 0x100000u);
	bool ok = false;
	(void)gpu_poll(gcc, 0x4c, 0x2000000u, 0x2000000u, 7000, &ok);
	gpu_wr(gcc, 0x48, base | ticks);
	return ok ? gpu_rd(gcc, 0x4c) & 0x1ffffffu : 0;
}

static int
gpu_clock_measure(uint32_t sel, uint32_t expected)
{
	const vm_offset_t gcc = gpu_debug_gcc;
	struct field { vm_offset_t base; uint32_t off, mask, bits, saved; } fields[] = {
		{ gpu_cc, 0x9564, 0xff, sel, 0 }, { gpu_cc, 0x9278, 15, 1, 0 },
		{ gcc, 0x24, 0x3ff, 0x1b0, 0 }, { gcc, 0, 15, 1, 0 },
		{ gpu_cc, 0x9280, 1, 1, 0 }, { gcc, 4, 1, 1, 0 }, { gcc, 8, 1, 1, 0 },
	};
	const unsigned n = sizeof(fields) / sizeof(fields[0]);
	const uint32_t ctl = gpu_rd(gcc, 0x48);
	if (ctl & 0x300000u) return EBUSY;
	for (unsigned i = 0; i < n; ++i) {
		struct field *f = &fields[i];
		f->saved = gpu_rd(f->base, f->off);
		if (f->saved == UINT32_MAX || (i >= 4 && (f->saved & 1))) return EBUSY;
	}
	uint32_t a = 0, b = 0, restored = 1;
	unsigned changed = 0;
	for (unsigned i = 0; i < n; ++i) {
		struct field *f = &fields[i];
		gpu_wr(f->base, f->off, (f->saved & ~f->mask) | f->bits);
		++changed;
		if ((gpu_rd(f->base, f->off) & f->mask) != f->bits) break;
		if (i + 1 == n) {
			a = gpu_clock_count(gcc, ctl & ~0x3fffffu, 0x1000u);
			b = gpu_clock_count(gcc, ctl & ~0x3fffffu, 0x4000u);
			gpu_wr(gcc, 0x48, ctl);
			if (gpu_rd(gcc, 0x48) != ctl) restored = 0;
		}
	}
	while (changed) {
		struct field *f = &fields[--changed];
		gpu_wr(f->base, f->off, f->saved);
		if ((gpu_rd(f->base, f->off) ^ f->saved) & f->mask) restored = 0;
	}
	const uint32_t khz = baldur_a840_debug_khz(a, b, 0x4000u);
	printf("[IFPC] meter=%02x raw=%u/%u khz=%u target=%u restored=%u\n", sel, a, b, khz, expected, restored);
	return restored && baldur_a840_clock_matches(khz, expected) ? 0 : EIO;
}

/* The saved image belongs to the CPU's 0x505 -> 0x201 transaction.
 * Only that owner can shut off PLL0. Both locks protect these fields. */
static const struct { uint32_t off, value; } gpu_pll_regs[] = {
	{ 0x10, 0x44440031u }, { 0x14, 0x7aaau },
	{ 0x20, 0x25c400e7u }, { 0x24, 0x0a8062e0u }, { 0x28, 0xf51dea20u },
	{ 0x18, 0x40fu }, { 0x1c, 2u }, { 0x2c, 0 }, { 0x30, 0 }
};
#define GPU_PLL_N (sizeof(gpu_pll_regs) / sizeof(gpu_pll_regs[0]))
static uint32_t gpu_pll_saved[GPU_PLL_N], gpu_pll_mode;
static bool gpu_pll_owned, gpu_pll_routed;

static int
gpu_clock_restore(int rc)
{
	if (!gpu_pll_owned) return EINVAL;
	if (gpu_pll_routed) {
		if (!gpu_set_rcg(GPUCC_GMU_RCG, 0x505u) ||
		    gpu_rd(gpu_cc, GPUCC_GMU_RCG + 4) != 0x505u ||
		    gpu_clock_measure(0x1a, 200000)) {
			printf("[IFPC] GMU restore unconfirmed, retaining PLL0\n");
			return EIO;
		}
		gpu_pll_routed = false;
	}
	const uint32_t mode = gpu_pll_mode;
	gpu_wr(gpu_cc, GPUCC_PLL0, mode | 4u);
	gpu_wr(gpu_cc, 4, 0);
	gpu_wr(gpu_cc, GPUCC_PLL0, mode);
	bool stopped = false;
	(void)gpu_poll(gpu_cc, GPUCC_PLL0, 1u << 31, 0, 1000, &stopped);
	if (!stopped) return EIO;
	unsigned diff = 0;
	for (unsigned i = GPU_PLL_N; i-- > 0;) {
		gpu_wr(gpu_cc, gpu_pll_regs[i].off, gpu_pll_saved[i]);
		if (gpu_rd(gpu_cc, gpu_pll_regs[i].off) != gpu_pll_saved[i]) diff |= 1u << i;
	}
	if (gpu_rd(gpu_cc, GPUCC_PLL0) != mode || gpu_rd(gpu_cc, 4) != 0) diff |= 1u << GPU_PLL_N;
	if (!diff) gpu_pll_owned = false;
	printf("[IFPC] pll0 restore=%x rc=%d\n", diff, rc);
	return diff ? EIO : rc;
}

static int
gpu_clock_pll_trial(bool route, bool keep)
{
	if (gpu_pll_owned) return EBUSY;
	const uint32_t mode = gpu_rd(gpu_cc, GPUCC_PLL0);
	if (mode != 0x100u || gpu_rd(gpu_cc, 4) ||
	    gpu_rd(gpu_cc, GPUCC_GMU_RCG + 4) != 0x505u || (gpu_rd(gpu_cc, GPUCC_GMU_RCG) & 1))
		return EBUSY;
	for (unsigned i = 0; i < GPU_PLL_N; ++i) gpu_pll_saved[i] = gpu_rd(gpu_cc, gpu_pll_regs[i].off);
	if ((gpu_pll_saved[0] & 0xffffu) || (gpu_pll_saved[5] & (1u << 25))) return EBUSY;
	gpu_pll_owned = true;
	gpu_pll_mode = mode;
	for (unsigned i = 0; i < GPU_PLL_N; ++i) gpu_wr(gpu_cc, gpu_pll_regs[i].off, gpu_pll_regs[i].value);
	gpu_wr(gpu_cc, GPUCC_PLL0, mode | 4u);
	gpu_wr(gpu_cc, 4, 1);
	bool locked = false;
	const uint32_t running = gpu_poll(gpu_cc, GPUCC_PLL0, 1u << 31, 1u << 31, 1000, &locked);
	const uint32_t l = gpu_rd(gpu_cc, 0x10), alpha = gpu_rd(gpu_cc, 0x14);
	const uint32_t user = gpu_rd(gpu_cc, 0x18);
	printf("[IFPC] pll0 mode=%08x l=%08x alpha=%08x user=%08x lock=%u route=%u\n",
	    running, l, alpha, user, locked, route);
	if (!locked || (l & 0xffffu) != 0x31u || (alpha & 0xffffu) != 0x7aaau ||
	    (user & 0x3c07u) != 0x407u) return gpu_clock_restore(EIO);
	gpu_wr(gpu_cc, GPUCC_PLL0, mode | 5u);
	gpu_spin_us(5);
	if ((gpu_rd(gpu_cc, GPUCC_PLL0) & 0x80000005u) != 0x80000005u) return gpu_clock_restore(EIO);
	if (!route) return gpu_clock_restore(0);
	gpu_pll_routed = true;
	if (!gpu_set_rcg(GPUCC_GMU_RCG, 0x201u) ||
	    gpu_rd(gpu_cc, GPUCC_GMU_RCG + 4) != 0x201u ||
	    gpu_clock_measure(0x1a, 475000)) return gpu_clock_restore(EIO);
	return keep ? 0 : gpu_clock_restore(0);
}

/* Measure the real command handlers, including polling and cache work.
 * No queue sharing: gpu_lock and gpu_oob_lock are held. Re-send exactly
 * the accepted operating point. Keep GPU_SET over every PERF gap. */
static uint64_t
gpu_clock_ticks(void)
{
	uint64_t t;
	__asm__ volatile ("isb\n\tmrs %0, cntvct_el0" : "=r"(t) :: "memory");
	return t;
}

static int
gpu_clock_roundtrip(void)
{
	const uint32_t level = hfi_last_level, bw = hfi_last_bw;
	if (!level || level >= NGPU || bw >= NBW || !gpu_oob_gpu_active ||
	    !gpu_oob_perf_active || gpu_oob_holds != GPU_OOB_HOLD_USER) return EBUSY;
	uint64_t hz;
	__asm__ volatile ("mrs %0, cntfrq_el0" : "=r"(hz));
	if (!hz) return EIO;
	uint32_t hfi[8], perf[8];
	for (unsigned i = 0; i < 8; ++i) {
		uint32_t vote[4] = { 0, 1, level, bw };
		const uint64_t start = gpu_clock_ticks();
		if (!hfi_send_locked(HFI_H2F_MSG_GX_BW_PERF_VOTE, vote, 4) ||
		    hfi_last_ack != vote[0]) return EIO;
		hfi[i] = (uint32_t)(gpu_clock_ticks() - start);
	}
	for (unsigned i = 0; i < 8; ++i) {
		gpu_oob_perf_clr_locked();
		gpu_spin_us(2000);
		const uint64_t start = gpu_clock_ticks();
		if (!gpu_oob_perf_set_locked()) return EIO;
		perf[i] = (uint32_t)(gpu_clock_ticks() - start);
		if (!gpu_gx_poll_unfenced(1000) ||
		    (gmu_rd(GMU_AO_HOST_INTR_STATUS) & 0x29u)) return EIO;
	}
	printf("[IFPC] roundtrip cfg=%x vote=%u/%u hz=%llu hfi=%u/%u/%u/%u/%u/%u/%u/%u "
	    "perf=%u/%u/%u/%u/%u/%u/%u/%u\n", gpu_rd(gpu_cc, GPUCC_GMU_RCG + 4),
	    level, bw, (unsigned long long)hz,
	    hfi[0], hfi[1], hfi[2], hfi[3], hfi[4], hfi[5], hfi[6], hfi[7],
	    perf[0], perf[1], perf[2], perf[3], perf[4], perf[5], perf[6], perf[7]);
	return 0;
}

static int
gpu_ifpc_clock(int val)
{
	if (!baldur_rpmh_gmu_read) return ENXIO;
	if (!gpu_debug_gcc) gpu_debug_gcc = ml_io_map(GCC_PA + 0x62000, 0x1000);
	if (!gpu_debug_gcc || !gpu_oob_gpu_set_locked()) return EIO;
	uint16_t cx[32], mx[32];
	const unsigned nc = gpu_lvl("cx.lvl", cx, 32), nm = gpu_lvl("mx.lvl", mx, 32);
	uint32_t ci = UINT32_MAX, mi = UINT32_MAX;
	const int votes = baldur_rpmh_gmu_read(&ci, &mi);
	const bool ready = !votes && baldur_a840_gmu_corner(cx, nc, ci, mx, nm, mi);
	printf("[IFPC] clk=%d votes=%d cx=%u/%u/%u mx=%u/%u/%u ready=%u\n",
	    val, votes, ci, nc, ci < nc ? cx[ci] : 0, mi, nm, mi < nm ? mx[mi] : 0, ready);
	int rc;
	if (val == 12) {
		/* Restoring the slower clock must not depend on reading the rails. */
		rc = gpu_clock_restore(0);
	} else {
		rc = gpu_clock_measure(0x1b, 19200);
		if (!rc) rc = gpu_clock_measure(0x1c, 150000);
		if (!rc) rc = gpu_clock_measure(0x1a, gpu_pll_routed ? 475000 : 200000);
		if (!rc && val >= 9) {
			if (!ready) rc = votes ? votes : EAGAIN;
			else if (val == 13) rc = gpu_clock_roundtrip();
			else rc = gpu_clock_pll_trial(val >= 10, val == 11);
		}
	}
	const uint32_t irq = gr(RBBM_INT_0_STATUS), ao = gmu_rd(GMU_AO_HOST_INTR_STATUS);
	if (irq || (ao & 0x29u) || gmu_check_fatal("gmu-clock", NULL, NULL, NULL)) rc = EIO;
	if (!gpu_oob_perf_active) {
		/* Failed to reacquire PERF. Leave GPU_SET asserted. */
		__atomic_fetch_or(&gpu_oob_holds, GPU_OOB_HOLD_BOOT, __ATOMIC_RELEASE);
		rc = EIO;
	} else gpu_oob_gpu_clr_locked();
	printf("[IFPC] clk=%d rc=%d irq=%x ao=%x perf=%u\n", val, rc, irq, ao, gpu_oob_perf_active);
	return rc;
}

/* Caller holds gpu_lock then gpu_oob_lock, with fence delivery stopped.
 * 3 = GPU_SET control, 4 = release, 5/6/7 = HOST flush/GX halt/restore check.
 * 8/9/10 = meter/PLL lock/GMU clock pulse.
 * 11/12 = hold/restore GMU clock. 13 = HFI and PERF with GPU_SET held. */
static int
gpu_ifpc_once(int val)
{
	if (!baldur_ifpc_mark) return ENXIO;
	if (gpu_oob_holds != GPU_OOB_HOLD_USER || !gpu_oob_perf_active ||
	    gpu_oob_gpu_active || gpu_oob_transient || !gpu_gx_poll_unfenced(1000))
		return EBUSY;
	if (gmu_check_fatal("ifpc", NULL, NULL, NULL) ||
	    (gmu_rd(GMU_AO_HOST_INTR_STATUS) & 0x29u)) return EIO;
	const struct gmu_buf *b = &gpu_bufs[4];
	if (gpu_smmu.tables.mair != 0xff44 || b->bytes != 0x2000) return EIO;
	for (uint64_t i = 0; i < b->bytes; i += 4096)
		if (smmu_leaf(&gpu_smmu, b->iova + i) != ((b->pa + i) | 0x0060000000000e43ull))
			return EIO;
	if (!ring_idle(10) || gpu_retired() != gpu_seqno ||
	    (gmu_rd(GMU_AO_GPU_CX_BUSY_STATUS) & (1u << 23)))
		return EBUSY;
	/* No ISR consumes the last timestamp in a polling-only boot. The
	 * ring and fence are already retired, and submissions are locked.
	 * Acknowledge only the lone completion, never a fault or a live IRQ. */
	uint32_t pending = gr(RBBM_INT_0_STATUS);
	if (!gpu_irq_attached && !gpu_irq_auto_target && pending == RBBM_INT_CP_CACHE_FLUSH_TS) {
		gw(RBBM_INT_CLEAR_CMD, RBBM_INT_CP_CACHE_FLUSH_TS);
		pending = gr(RBBM_INT_0_STATUS);
	}
	if (pending) return EBUSY;
	const int idle = gpu_ifpc_check_idle();
	if (idle) return idle;
	if (gr(RBBM_INT_0_STATUS) || (gmu_rd(GMU_AO_GPU_CX_BUSY_STATUS) & (1u << 23)))
		return EBUSY;
	if (val == 5) return gpu_ifpc_host_flush();
	if (val == 6) return gpu_ifpc_gx_halt();
	if (val == 7) return gpu_ifpc_check_pwrup();
	if (val >= 8) return gpu_ifpc_clock(val);
	uint32_t tag = 0xa8400000u | ((uint32_t)val << 12);
	if (!baldur_ifpc_mark(tag)) return ENXIO;
	if (val == 3 && !gpu_oob_gpu_set_locked()) return EIO;
	baldur_ifpc_mark(tag | 1u);
	gpu_oob_perf_clr_locked();
	__atomic_store_n(&gpu_oob_holds, 0u, __ATOMIC_RELEASE);
	baldur_ifpc_mark(tag | 2u);
	gpu_spin_us(1500);
	baldur_ifpc_mark(tag | 8u);
	uint32_t p = gmu_rd(GMU_PWR_CLK_STATUS);
	uint32_t ao = gmu_rd(GMU_AO_HOST_INTR_STATUS);
	__atomic_store_n(&gpu_ifpc_last_ao_intr, ao, __ATOMIC_RELAXED);
	tag |= ((p & 3u) << 10) | ((ao & 63u) << 4);
	baldur_ifpc_mark(tag | 3u);
	if (gmu_rd(BALDUR_A840_GMU_AO_AHB_FENCE_CTRL)) tag |= 1u << 16;
	if (gmu_rd(GMU_AHB_FENCE_STATUS) & 1u) tag |= 1u << 17;
	if (gmu_rd(GMU_GMU2HOST_INTR_INFO) & (1u << 23)) tag |= 1u << 18;
	gpu_spin_us(500);
	baldur_ifpc_mark(tag | 4u);
	if (!gpu_oob_gpu_set_locked()) {
		gpu_ifpc_trip = true;
		return EIO;
	}
	baldur_ifpc_mark(tag | 5u);
	if (!gpu_oob_perf_set_locked()) {
		__atomic_store_n(&gpu_oob_holds, GPU_OOB_HOLD_BOOT, __ATOMIC_RELEASE);
		return EIO;
	}
	__atomic_store_n(&gpu_oob_holds, GPU_OOB_HOLD_USER, __ATOMIC_RELEASE);
	baldur_ifpc_mark(tag | 6u);
	gpu_oob_gpu_clr_locked();
	baldur_ifpc_mark(tag | 7u);
	printf("[IFPC] tag=%08x pwr=%x ao=%x\n", tag | 7u, p, ao);
	if (((ao | gmu_rd(GMU_AO_HOST_INTR_STATUS)) & 0x29u) || (tag & (1u << 18)) ||
	    gmu_check_fatal("restored", NULL, NULL, NULL)) return EIO;
	return val == 3 ? ((p & 3u) ? EIO : 0) : ((p & 1u) ? 0 : EAGAIN);
}

/* The normal desktop keeps the fence SPI attached and uses dynamic clocks.
 * Stop delivery only on a quiet, blanked panel. The caller serializes
 * submissions and HFI votes, including the governor's load hold. */
static int
gpu_ifpc_window(int val)
{
	uint32_t fixed = 0, watch = 0;
	(void)PE_parse_boot_argn("baldur-a840-watch", &watch, sizeof(watch));
	if (watch || gpu_ifpc_trip ||
	    !(__atomic_load_n(&baldur_screen_state, __ATOMIC_ACQUIRE) & 1u)) return EBUSY;
	if (!gpu_irq_attached && !gpu_irq_auto_target &&
	    PE_parse_boot_argn("baldur-a840-perf", &fixed, sizeof(fixed)) && fixed)
		return gpu_ifpc_once(val);
	/* The release probe reset a live IRQ desktop even with SPI 332 masked.
	 * Keep it confined to the dedicated polling build. */
	if (val == 4) return ENOTSUP;
	if (!gpu_irq_attached || gpu_irq_current() == GPU_POLL || IRQ_READ(gpu_irq_stop) ||
	    gpu_retired() != gpu_seqno || armcpu_spi_mask_idle(GPU_FENCE_INTID))
		return EBUSY;
	int rc = gpu_ifpc_once(val);
	if (!gpu_ifpc_trip && !IRQ_READ(gpu_irq_stop) && armcpu_spi_mask(GPU_FENCE_INTID, false))
		return EIO;
	return rc;
}

static int
gpu_ifpc_ctl SYSCTL_HANDLER_ARGS
{
	(void)oidp; (void)arg1; (void)arg2;
	const bool boot_ok = __atomic_load_n(&gpu_ifpc_boot, __ATOMIC_ACQUIRE) != 0u && gpu_ifpc_pwrup_ready;
	lck_mtx_lock(&gpu_oob_lock);
	const bool active = boot_ok && (gpu_oob_holds & (GPU_OOB_HOLD_BOOT | GPU_OOB_HOLD_USER)) == 0u;
	lck_mtx_unlock(&gpu_oob_lock);
	int val = active ? (int)__atomic_load_n(&gpu_ifpc_kick_mode, __ATOMIC_ACQUIRE) : 0;
	int err = sysctl_handle_int(oidp, &val, 0, req);
	if (err || !req->newptr) return err;
	if (val < 0 || val > 13) return EINVAL;
	if (!baldur_a840_ready() || !boot_ok) return ENOTSUP;
	lck_mtx_lock(&gpu_lock);
	if (gpu_ifpc_trip) {
		err = EIO;
	} else if (gpu_pll_owned && (val == 1 || val == 2 || val == 4)) {
		err = EBUSY;
	} else if (val >= 3) {
		lck_mtx_lock(&gpu_oob_lock);
		err = gpu_ifpc_window(val);
		lck_mtx_unlock(&gpu_oob_lock);
	} else if (__atomic_load_n(&gpu_oob_holds, __ATOMIC_ACQUIRE) & GPU_OOB_HOLD_BOOT) {
		err = EBUSY;
	} else {
		if (val) __atomic_store_n(&gpu_ifpc_kick_mode, (uint32_t)val, __ATOMIC_RELEASE);
		if (!gpu_oob_hold_set(GPU_OOB_HOLD_USER, val == 0)) err = EIO;
		else if (!val) __atomic_store_n(&gpu_ifpc_kick_mode, 1u, __ATOMIC_RELEASE);
	}
	lck_mtx_unlock(&gpu_lock);
	return err;
}
SYSCTL_PROC(_hw, OID_AUTO, baldur_gpu_ifpc, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    NULL, 0, gpu_ifpc_ctl, "I", "GMU IFPC (0=pin, 1=fenced WPTR, 2=OOB WPTR, 3/4=idle control/release once, 5=HOST counter flush, 6=GX halt pulse, 7=check restore table, 8=meter, 9=PLL lock, 10=475 MHz pulse, 11=hold 475, 12=restore 200, 13=timed HFI and PERF)");

static int
gpu_ifpc_stats_read SYSCTL_HANDLER_ARGS
{
	(void)oidp; (void)arg1; (void)arg2;
	const uint32_t boot_en = __atomic_load_n(&gpu_ifpc_boot, __ATOMIC_ACQUIRE);
	lck_mtx_lock(&gpu_oob_lock);
	const uint32_t holds = gpu_oob_holds;
	const uint32_t trans = gpu_oob_transient;
	const uint32_t oob_hw = (gpu_oob_gpu_active ? 1u : 0u) | (gpu_oob_perf_active ? 2u : 0u);
	lck_mtx_unlock(&gpu_oob_lock);
	const uint32_t pwr_clk = gpu_gmu ? gmu_rd(BALDUR_A840_GMU_PWR_CLK_STATUS) : 0u;
	const uint32_t rpmh_st = gpu_gmu ? gmu_rd(BALDUR_A840_GMU_RPMH_POWER_STATE) : 0u;
	const uint32_t fence_c = gpu_gmu ? gmu_rd(BALDUR_A840_GMU_AO_AHB_FENCE_CTRL) : 0u;
	const uint64_t xo4     = gpu_ifpc_xo4_ticks();
	const uint32_t state = (!boot_en || !gpu_ifpc_pwrup_ready) ? 0u :
	    ((holds & GPU_OOB_HOLD_USER) ? 3u : ((holds & GPU_OOB_HOLD_LOAD) ? 2u : 1u));
	char text[576];
	int n = snprintf(text, sizeof(text),
	    "boot=%u pwrup=%u hwcg=%u mode=%u state=%u holds=%x trans=%u oob_hw=%x pwr_clk=%x rpmh=%x fence=%x "
	    "ifpc_xo4=%llu oob=%llu/%llu wptr_retry=%llu oob_wake=%llu slow=%llu fail=%llu "
	    "irq_to=%llu ao_skip=%llu ao_intr=%x load=%llu/%llu",
	    boot_en, (unsigned)gpu_ifpc_pwrup_ready, __atomic_load_n(&gpu_hwcg_enabled, __ATOMIC_ACQUIRE),
	    __atomic_load_n(&gpu_ifpc_kick_mode, __ATOMIC_ACQUIRE),
	    state, holds, trans, oob_hw, pwr_clk, rpmh_st, fence_c,
	    (unsigned long long)xo4,
	    (unsigned long long)__atomic_load_n(&gpu_ifpc_oob_sets, __ATOMIC_RELAXED),
	    (unsigned long long)__atomic_load_n(&gpu_ifpc_oob_clrs, __ATOMIC_RELAXED),
	    (unsigned long long)__atomic_load_n(&gpu_ifpc_wptr_retries, __ATOMIC_RELAXED),
	    (unsigned long long)__atomic_load_n(&gpu_ifpc_wptr_oob_wakes, __ATOMIC_RELAXED),
	    (unsigned long long)__atomic_load_n(&gpu_ifpc_wptr_slow, __ATOMIC_RELAXED),
	    (unsigned long long)__atomic_load_n(&gpu_ifpc_wptr_fails, __ATOMIC_RELAXED),
	    (unsigned long long)__atomic_load_n(&gpu_ifpc_irq_fence_to, __ATOMIC_RELAXED),
	    (unsigned long long)__atomic_load_n(&gpu_ifpc_irq_ao_skip, __ATOMIC_RELAXED),
	    __atomic_load_n(&gpu_ifpc_last_ao_intr, __ATOMIC_RELAXED),
	    (unsigned long long)__atomic_load_n(&gpu_ifpc_load_pauses, __ATOMIC_RELAXED),
	    (unsigned long long)__atomic_load_n(&gpu_ifpc_load_resumes, __ATOMIC_RELAXED));
	if (n < 0 || (size_t)n >= sizeof(text)) return EOVERFLOW;
	return SYSCTL_OUT(req, text, (size_t)n + 1);
}
SYSCTL_PROC(_hw, OID_AUTO, baldur_gpu_ifpc_stats, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    NULL, 0, gpu_ifpc_stats_read, "A", "Adreno 840 GMU IFPC state, GX power status and fenced-write counters");

static int
gpu_ifpc_diag_read SYSCTL_HANDLER_ARGS
{
	(void)oidp; (void)arg1; (void)arg2;
	uint32_t gx_gdsc = 0xdeadbeefu, gx_cfg = 0xdeadbeefu;
	uint32_t sub_gdsc = 0xdeadbeefu, sub_cfg = 0xdeadbeefu;
	lck_mtx_lock(&gpu_oob_lock);
	if (!gpu_oob_perf_active || !gpu_gx_poll_unfenced(100)) {
		lck_mtx_unlock(&gpu_oob_lock);
		return EBUSY;
	}
	vm_offset_t gx_va = ml_io_map_unmappable(BALDUR_A840_GX_GDSC_PAGE_PA, 0x4000u, VM_WIMG_IO);
	if (gx_va) {
		gx_gdsc = gpu_rd(gx_va, BALDUR_A840_GX_GDSCR_OFF);
		gx_cfg  = gpu_rd(gx_va, BALDUR_A840_GX_CFG_GDSCR_OFF);
		/* gen80200 checks these before switching the main GX GDSC. */
		sub_gdsc = gpu_rd(gx_va, 0xbcu);
		sub_cfg = gpu_rd(gx_va, 0xc0u);
		ml_io_unmap(gx_va, 0x4000u);
	}
	const struct gpu_branch_snapshot live_clk = gpu_branch_sample();
	const uint32_t cgc_mode = gmu_rd(BALDUR_A840_GMU_CGC_MODE_CNTL);
	const uint32_t cgc_delay = gmu_rd(BALDUR_A840_GMU_CGC_DELAY_CNTL);
	const uint32_t cgc_hyst = gmu_rd(BALDUR_A840_GMU_CGC_HYST_CNTL);
	const uint32_t gbif_cx = gr(GBIF_CX_CONFIG);
	const uint32_t cx_vote = gpu_rd(gpu_cc, GPUCC_CX_GDSCR);
	const uint32_t cx_hw = gpu_rd(gpu_cc, GPUCC_CX_GDS_HW);
	const uint64_t cpu_before = gpu_clock_ticks();
	const uint64_t cx_ticks = gpu_cx_counter();
	const uint64_t ao_ticks = baldur_a840_timestamp();
	const uint64_t busy_ticks = gpu_busy_ticks();
	const uint64_t cpu_after = gpu_clock_ticks();
	const uint32_t enable = gmu_rd(GMU_POWER_COUNTER_ENABLE_A8);
	const uint32_t select0 = gmu_rd(GMU_POWER_COUNTER_SELECT_XO0);
	const uint32_t select1 = gmu_rd(BALDUR_A840_GMU_PWR_CTR_SEL_XOCLK_1);
	uint32_t ahb[BALDUR_A840_AHB_COUNT];
	for (unsigned i = 0; i < BALDUR_A840_AHB_COUNT; ++i) ahb[i] = gmu_rd(BALDUR_A840_AHB_FIRST + i);
	const uint32_t misc_pwr = gmu_rd(0x27883u);
	const uint32_t gmu_pwr = gmu_rd(GMU_PWR_CLK_STATUS);
	const uint32_t halt = gr(GBIF_HALT), halt_ack = gr(GBIF_HALT_ACK);
	/* Gen8 TCS0..9 status, plus RSC sequencer state. These are
	 * snapshots only. Never program a TCS from the CPU. */
	const uint32_t busy = gpu_rd(gpu_gmu, GPU_RSCC_BASE + 0x101u * 4);
	const uint32_t rsc = gpu_rd(gpu_gmu, GPU_RSCC_BASE + 4u * 4);
	uint32_t ready = 0, invalid = 0;
	for (unsigned i = 0; i < 10; ++i) {
		const uint32_t status = gpu_rd(gpu_gmu, GPU_RSCC_BASE + 4u * (0x34au + 0xa8u * i));
		if (status == UINT32_MAX) invalid |= 1u << i;
		else if (status & 1u) ready |= 1u << i;
	}
	const struct gpu_ifpc_path path = gpu_ifpc_snapshot_path();
	struct baldur_a840_dcvs_diff dcvs = {0};
	const unsigned source = gpu_ifpc_dcvs(&dcvs);
	const bool checked = source && dcvs.gx == NGPU && dcvs.cx == NGMU;
	const struct gpu_hfi_table_check perf = perf_check, bw = bw_check;
	const uint32_t level = hfi_last_level, bus = hfi_last_bw;
	const uint32_t expected = level && level < NGPU ? gpu_perf_msg[5 + 3 * level] & 255u : 0;
	/* GMU 0x50030021 RsccSetVoltageVoteData, TCS1/3/5/9. Only read
	 * command address/data slots. No TCS writes and no trigger reads.
	 * Retained command data is not a measurement of rail voltage. */
	static const unsigned channels[] = {1, 3, 5, 9};
	uint32_t slot[4][5] = {0}, sampled = 0;
	if (!busy && !invalid && gmu_rd(GMU_CORE_FW_VERSION) == BALDUR_A840_GMU_IDLE_FW) {
		for (unsigned i = 0; i < 4; ++i) {
			if (!(ready & (1u << channels[i]))) continue;
			const uint32_t off = GPU_RSCC_BASE + 0xd3cu + 0x2a0u * channels[i];
			slot[i][0] = gpu_rd(gpu_gmu, off - 4u);
			for (unsigned j = 0; j < 4; ++j)
				slot[i][j + 1] = gpu_rd(gpu_gmu, off + j * 0x18u);
			sampled |= 1u << i;
		}
	}
	const struct gmu_vrb_result vrb = gmu_vrb_status();
	const uint32_t gmu_cfg = gpu_rd(gpu_cc, GPUCC_GMU_RCG + 4u);
	const uint32_t hub_cfg = gpu_rd(gpu_cc, GPUCC_HUB_RCG + 4u);
	const uint32_t pll_mode = gpu_rd(gpu_cc, GPUCC_PLL0);
	const uint32_t pll_op = gpu_rd(gpu_cc, GPUCC_PLL0 + 4u);
	const uint32_t pll_l = gpu_rd(gpu_cc, GPUCC_PLL0 + 0x10u);
	const uint32_t pll_alpha = gpu_rd(gpu_cc, GPUCC_PLL0 + 0x14u);
	lck_mtx_unlock(&gpu_oob_lock);
	const uint32_t ao_intr  = gpu_gmu ? gmu_rd(GMU_AO_HOST_INTR_STATUS) : 0u;
	const uint32_t g2h      = gpu_gmu ? gmu_rd(GMU_GMU2HOST_INTR_INFO) : 0u;
	const uint32_t fctrl    = gpu_gmu ? gmu_rd(BALDUR_A840_GMU_AO_AHB_FENCE_CTRL) : 0u;
	const uint32_t fst      = gpu_gmu ? gmu_rd(BALDUR_A840_GMU_AHB_FENCE_STATUS) : 0u;
	const uint64_t xo4      = gpu_ifpc_xo4_ticks();
	uint32_t ph[4] = { 0 }, p_sp = 0u, p_uche = 0u, p_end = 0u;
	if (gpu_bufs[4].va && gpu_ifpc_pwrup_ready) {
		const uint32_t *pw = (const uint32_t *)gpu_bufs[4].va;
		ph[0] = pw[0]; ph[1] = pw[1]; ph[2] = pw[2]; ph[3] = pw[3];
		p_sp   = pw[4 + 2 * 2 + 1];
		p_uche = pw[4 + BALDUR_A840_IFPC_REG_COUNT * 2 + 2 * 2 + 1];
		p_end  = pw[4 + (BALDUR_A840_IFPC_REG_COUNT - 1) * 2 + 1];
	}
	uint32_t gl[8] = { 0 };
	if (gmu_bufs[2].va && gmu_bufs[2].pa) {
		flush_dcache64((addr64_t)gmu_bufs[2].pa, 64, TRUE);
		const uint32_t *lp = (const uint32_t *)gmu_bufs[2].va;
		for (unsigned i = 0; i < 8u; ++i) gl[i] = lp[i];
	}
	char text[2048];
	int n = snprintf(text, sizeof(text),
	    "gx_gdsc=%08x gx_cfg=%08x ao_intr=%08x g2h=%08x fctrl=%x fst=%x ifpc_xo4=%llu gemnoc=%08x "
	    "pwrup=%x/%x/%x/%08x(sp=%08x,uche=%08x) gx_l8=%08x/%08x protect63=%08x arc_adj=%x/%x "
	    "log=%08x,%08x,%08x,%08x,%08x,%08x,%08x,%08x "
	    "path=%u hyst=%x fence_shadow=%x need_fence=%u need_flush=%u save_list=%u range=%08x "
	    "sub_gdsc=%08x sub_cfg=%08x misc_pwr=%08x gmu_pwr=%08x "
	    "saved=%u complete=%u pipe_mask=%x slice_mask=%x endpoints=%x/%x final_reg=%x "
	    "vrb=%u/%u/%u/%u/%u/%u "
	    "init_policy=%u rpmh_boot=%x/%x/%x/%x gbif_boot=%x/%x/%x gbif_live=%x/%x "
	    "rsc=%x busy=%x tcs_ready=%x invalid=%x "
	    "cc_vote=%02x/%02x/%02x cc_off=%02x/%02x/%02x cx=%08x/%08x "
	    "ao_cgc=%08x/%08x/%08x gbif_cx=%08x "
	    "cc9008=%08x/%08x/%08x cc90bc=%08x/%08x/%08x "
	    "cc93a4=%08x/%08x/%08x cc8060=%08x/%08x/%08x cc90cc=%08x/%08x/%08x "
	    "dcvs=%u/%u/%u dcvs_diff=%u/%u/%u/%u/%u dep_edge=%08x/%08x "
	    "rcg_cfg=%08x/%08x gmu_pll=%08x/%08x/%08x/%08x "
	    "dcvs_checked=%u hfi_perf=%u/%u/%u/%u hfi_bw=%u/%u/%u/%u "
	    "ifpc_ack=%u/%u/%u/%u minbw=%x/%u/%u/%u/%u fw_features=%08x idle_word=%08x vote=%u/%u/%x "
	    "slots=%x t1=%x/%x/%x/%x/%x t3=%x/%x/%x/%x/%x "
	    "t5=%x/%x/%x/%x/%x t9=%x/%x/%x/%x/%x "
	    "cx_sample=%llu/%llu/%llu/%llu/%llu xo_cfg=%x/%x/%x ahb_ctrl=%x/%x/%x/%x/%x "
	    "cx_init=%u/%x/%u/%llu/%llu/%llu",
	    gx_gdsc, gx_cfg, ao_intr, g2h, fctrl, fst, (unsigned long long)xo4,
	    gpu_gcc71 ? gpu_rd(gpu_gcc71, GCC_GEMNOC_GFX - GCC_GPU_CFG_AHB + 4u) : 0u,
	    ph[0], ph[1], ph[2], ph[3], p_sp, p_uche, gx_l8_before, gx_l8_after, p_end,
	    arc_gx_adjusted, arc_cx_adjusted,
	    gl[0], gl[1], gl[2], gl[3], gl[4], gl[5], gl[6], gl[7],
	    path.sampled, path.hyst, path.fence, path.fence_next, path.flush_next, path.saved_list, path.range,
	    sub_gdsc, sub_cfg, misc_pwr, gmu_pwr, path.entries, path.complete,
	    path.pipes, path.slices, path.first, path.last, path.final_reg,
	    vrb.sent, vrb.mailbox, vrb.pointer, vrb.words, vrb.flag, vrb.ready,
	    gmu_boot_policy, rpmh_before, rpmh_init, rpmh_started, rpmh_gx,
	    gbif_before, gbif_init, gbif_started, halt, halt_ack, rsc, busy, ready, invalid,
	    gpu_clk_before.en & 0xffu, gpu_clk_after.en & 0xffu, live_clk.en & 0xffu,
	    gpu_clk_before.off, gpu_clk_after.off, live_clk.off, cx_vote, cx_hw,
	    cgc_mode, cgc_delay, cgc_hyst, gbif_cx,
	    gpu_clk_before.raw[0], gpu_clk_after.raw[0], live_clk.raw[0],
	    gpu_clk_before.raw[6], gpu_clk_after.raw[6], live_clk.raw[6],
	    gpu_clk_before.raw[8], gpu_clk_after.raw[8], live_clk.raw[8],
	    gpu_clk_before.raw[9], gpu_clk_after.raw[9], live_clk.raw[9],
	    gpu_clk_before.raw[10], gpu_clk_after.raw[10], live_clk.raw[10],
	    source, dcvs.gx, dcvs.cx, dcvs.gx_vote, dcvs.dependency, dcvs.gx_freq,
	    dcvs.cx_vote, dcvs.cx_freq, gpu_perf_msg[9], gpu_perf_msg[6 + 3 * (NGPU - 1)],
	    gmu_cfg, hub_cfg, pll_mode, pll_op, pll_l, pll_alpha, (unsigned)checked,
	    perf.words, perf.ack, perf.drained, perf.diff, bw.words, bw.ack, bw.drained, bw.diff,
	    ifpc_check.words, ifpc_check.ack, ifpc_check.drained, ifpc_check.diff,
	    minbw_payload, minbw_check.words, minbw_check.ack, minbw_check.drained, minbw_check.diff,
	    path.features, path.idle_word,
	    level, bus, expected, sampled,
	    slot[0][0], slot[0][1], slot[0][2], slot[0][3], slot[0][4],
	    slot[1][0], slot[1][1], slot[1][2], slot[1][3], slot[1][4],
	    slot[2][0], slot[2][1], slot[2][2], slot[2][3], slot[2][4],
	    slot[3][0], slot[3][1], slot[3][2], slot[3][3], slot[3][4],
	    (unsigned long long)cpu_before, (unsigned long long)cx_ticks, (unsigned long long)ao_ticks,
	    (unsigned long long)busy_ticks, (unsigned long long)cpu_after, enable, select0, select1,
	    ahb[0], ahb[1], ahb[2], ahb[3], ahb[4],
	    gpu_cx_policy, gpu_ahb_verified, gpu_cx_adjust, (unsigned long long)gpu_cx_initial,
	    (unsigned long long)gpu_cx_seed, (unsigned long long)gpu_cx_snapshot);
	if (n < 0 || (size_t)n >= sizeof(text)) return EOVERFLOW;
	return SYSCTL_OUT(req, text, (size_t)n + 1);
}
SYSCTL_PROC(_hw, OID_AUTO, baldur_gpu_ifpc_diag, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    NULL, 0, gpu_ifpc_diag_read, "A", "Read-only Adreno 840 IFPC diagnostic dump (gx_gdsc, fence, pwrup, GMU log)");

static volatile uint32_t gpu_sleep_bw0 = 0u;
static int
gpu_sleep_bw0_ctl SYSCTL_HANDLER_ARGS
{
	(void)oidp; (void)arg1; (void)arg2;
	int val = (int)__atomic_load_n(&gpu_sleep_bw0, __ATOMIC_ACQUIRE);
	int err = sysctl_handle_int(oidp, &val, 0, req);
	if (err || !req->newptr) return err;
	if (val != 0 && val != 1) return EINVAL;
	__atomic_store_n(&gpu_sleep_bw0, (uint32_t)val, __ATOMIC_RELEASE);
	gpu_dcvs_wake(GPU_KICK_POWER);
	return 0;
}
SYSCTL_PROC(_hw, OID_AUTO, baldur_gpu_sleep_bw0, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    NULL, 0, gpu_sleep_bw0_ctl, "I", "Vote GPU DDR BW=0 (drop SH0/MC0/ACV) during screen-off idle (0/1, auto-fallback to BW1)");

static int
dpu_dfps_status_read SYSCTL_HANDLER_ARGS
{
	(void)oidp; (void)arg1; (void)arg2;
	char text[256];
	size_t n = baldur_dpu_format_dfps_status
	    ? baldur_dpu_format_dfps_status(text, sizeof(text))
	    : (size_t)snprintf(text, sizeof(text), "unavailable");
	if (n >= sizeof(text)) n = sizeof(text) - 1;
	return SYSCTL_OUT(req, text, n + 1);
}
SYSCTL_PROC(_hw, OID_AUTO, baldur_dpu_dfps_status, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    NULL, 0, dpu_dfps_status_read, "A", "Baldur DPU13 fixed-clock dfps_custom status and watchdog counters");

static int
dpu_refresh_hz_ctl SYSCTL_HANDLER_ARGS
{
	(void)oidp; (void)arg1; (void)arg2;
	int val = baldur_dpu_refresh_get ? (int)baldur_dpu_refresh_get() : 120;
	int err = sysctl_handle_int(oidp, &val, 0, req);
	if (err || !req->newptr) return err;
	if (!baldur_dpu_refresh_set) return ENOTSUP;
	if (val <= 0) return EINVAL;
	return baldur_dpu_refresh_set((uint32_t)val);
}
SYSCTL_PROC(_hw, OID_AUTO, baldur_dpu_refresh_hz, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    NULL, 0, dpu_refresh_hz_ctl, "I", "Runtime DPU13+DSI dfps_custom panel refresh rate (30/60/90/120/144/165 Hz)");

static int
touch_status_read SYSCTL_HANDLER_ARGS
{
	(void)oidp; (void)arg1; (void)arg2;
	char text[1024];
	size_t n = baldur_touch_format_status
	    ? baldur_touch_format_status(text, sizeof(text))
	    : (size_t)snprintf(text, sizeof(text), "mode=unavailable");
	if (n >= sizeof(text)) n = sizeof(text) - 1;
	return SYSCTL_OUT(req, text, n + 1);
}
SYSCTL_PROC(_hw, OID_AUTO, baldur_touch_status, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    NULL, 0, touch_status_read, "A", "Baldur NT36536 GPIO158 latch, SPI19, and HID cadence telemetry");

static int
touch_sense_ctl SYSCTL_HANDLER_ARGS
{
	(void)oidp; (void)arg1; (void)arg2;
	int val = baldur_touch_get_sense_mode ? baldur_touch_get_sense_mode() : -1;
	int err = sysctl_handle_int(oidp, &val, 0, req);
	if (err || !req->newptr) return err;
	if (!baldur_touch_set_sense_mode) return ENOTSUP;
	return baldur_touch_set_sense_mode(val);
}
SYSCTL_PROC(_hw, OID_AUTO, baldur_touch_sense, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    NULL, 0, touch_sense_ctl, "I", "Runtime NT36536 capture mode (0=R165, 1=shadow, 2=RAW latch, 3=2ms poll+dedup)");

extern size_t baldur_cam_run_phase0_census(char *dst, size_t cap) __attribute__((weak_import));
extern size_t baldur_cam_format_status(char *dst, size_t cap) __attribute__((weak_import));
extern int baldur_cam_trigger_probe(int mode) __attribute__((weak_import));
extern size_t baldur_video_format_status(char *dst, size_t cap) __attribute__((weak_import));
extern int baldur_video_trigger_probe(int mode) __attribute__((weak_import));
extern size_t baldur_fairplay_format_diag(char *dst, size_t cap) __attribute__((weak_import));

SYSCTL_DECL(_kern);

static int
unixnu_fairplay_diag_read SYSCTL_HANDLER_ARGS
{
	(void)oidp; (void)arg1; (void)arg2;
	char text[768];
	size_t n = baldur_fairplay_format_diag
	    ? baldur_fairplay_format_diag(text, sizeof(text))
	    : (size_t)snprintf(text, sizeof(text), "unavailable\n");
	if (n >= sizeof(text)) n = sizeof(text) - 1;
	return SYSCTL_OUT(req, text, n + 1);
}
SYSCTL_PROC(_kern, OID_AUTO, unixnu_fairplay_diag, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    NULL, 0, unixnu_fairplay_diag_read, "A", "SoftwareAES FairPlay selector and vmm-hide telemetry");

static int
cam_phase0_read SYSCTL_HANDLER_ARGS
{
	(void)oidp; (void)arg1; (void)arg2;
	char text[768];
	size_t n = baldur_cam_run_phase0_census
	    ? baldur_cam_run_phase0_census(text, sizeof(text))
	    : (size_t)snprintf(text, sizeof(text), "unavailable");
	if (n >= sizeof(text)) n = sizeof(text) - 1;
	return SYSCTL_OUT(req, text, n + 1);
}
SYSCTL_PROC(_hw, OID_AUTO, baldur_cam_phase0, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    NULL, 0, cam_phase0_read, "A", "Baldur Camera Phase-0 strictly zero-write SPMI/cmd-db census");

static int
cam_status_read SYSCTL_HANDLER_ARGS
{
	(void)oidp; (void)arg1; (void)arg2;
	char text[1152];
	size_t n = baldur_cam_format_status
	    ? baldur_cam_format_status(text, sizeof(text))
	    : (size_t)snprintf(text, sizeof(text), "unavailable");
	if (n >= sizeof(text)) n = sizeof(text) - 1;
	return SYSCTL_OUT(req, text, n + 1);
}
SYSCTL_PROC(_hw, OID_AUTO, baldur_cam_status, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    NULL, 0, cam_status_read, "A", "Baldur Camera Phase-1 GC08A8 CCI2 and S5KJNS CCI0 status");

static int
cam_probe_ctl SYSCTL_HANDLER_ARGS
{
	(void)oidp; (void)arg1; (void)arg2;
	int val = 0;
	int err = sysctl_handle_int(oidp, &val, 0, req);
	if (err || !req->newptr) return err;
	if (!baldur_cam_trigger_probe) return ENOTSUP;
	return baldur_cam_trigger_probe(val);
}
SYSCTL_PROC(_hw, OID_AUTO, baldur_cam_probe, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    NULL, 0, cam_probe_ctl, "I", "Front GC08A8 (1/2=ID at 100/400 kHz, 3=standby, 4=RX clocks, 5=CSID reset, 6=map, 7=RAW10 bars, 8=32-frame burst and YUY2, 9/10/11=red/green/blue, 12=continuous YUY2), 13/14=rear S5KJNS ID at 100/400 kHz, 15=standby bars, 16=RX clocks, 17=reset, 18=map, 19=RAW10 bars, 20=burst and YUY2, 21=rear continuous YUY2");

static int
video_status_read SYSCTL_HANDLER_ARGS
{
	(void)oidp; (void)arg1; (void)arg2;
	char text[768];
	size_t n = baldur_video_format_status
	    ? baldur_video_format_status(text, sizeof(text))
	    : (size_t)snprintf(text, sizeof(text), "unavailable");
	if (n >= sizeof(text)) n = sizeof(text) - 1;
	return SYSCTL_OUT(req, text, n + 1);
}
SYSCTL_PROC(_hw, OID_AUTO, baldur_video_status, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    NULL, 0, video_status_read, "A", "Baldur Iris VPU 4.0 Phase-0 bring-up status and firmware version");

static int
video_probe_ctl SYSCTL_HANDLER_ARGS
{
	(void)oidp; (void)arg1; (void)arg2;
	int val = 0;
	int err = sysctl_handle_int(oidp, &val, 0, req);
	if (err || !req->newptr) return err;
	if (!baldur_video_trigger_probe) return ENOTSUP;
	return baldur_video_trigger_probe(val);
}
SYSCTL_PROC(_hw, OID_AUTO, baldur_video_probe, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    NULL, 0, video_probe_ctl, "I", "Iris VPU 4.0 probe trigger (1=boot, 2=H.264 decode self-test, 3=boot+cycle)");

static void
gpu_dcvs_thread(void *arg, wait_result_t result)
{
	(void)arg;
	(void)result;
	uint32_t top = NGPU - 1, cur = 1;
	uint32_t drag_boot = 0;
	uint64_t drag_until = 0;
	if (PE_parse_boot_argn("tb-drag", &drag_boot, sizeof(drag_boot)) && drag_boot <= 3u)
		__atomic_store_n(&gpu_drag_mode, drag_boot, __ATOMIC_RELEASE);
	uint32_t performance = 1u; /* R160: default interactive DCVS + UI DDR BW11; rollback: tb-perf=0 */
	(void)PE_parse_boot_argn("tb-perf", &performance, sizeof(performance));
	__atomic_store_n(&gpu_interactive_enabled, performance ? 1u : 0u, __ATOMIC_RELEASE);
	uint32_t follow_boot = performance ? 1u : 0u;
	(void)PE_parse_boot_argn("baldur-dcvs-follow", &follow_boot, sizeof(follow_boot));
	__atomic_store_n(&gpu_follow_enabled, (performance && follow_boot) ? 1u : 0u, __ATOMIC_RELEASE);
	(void)PE_parse_boot_argn("baldur-a840-perf-max", &top, sizeof(top));
	top = MAX(1u, MIN(top, (uint32_t)NGPU - 1));
	_Static_assert(sizeof(gpu_opp_bw) == NGPU - 1, "a bus-freq index per level");
	_Static_assert(sizeof(gpu_opp_bw_tuned) == NGPU - 1, "a tuned bus-freq index per level");
	/* Default to independent GPUSS TSENS5 under DCVS (tb-gpu-tsens=0 retains CPU proxy). */
	struct gpu_thermal_state thermal = { 0 };
	uint32_t read_gpuss = 1u;
	if (!PE_parse_boot_argn("tb-gpu-tsens", &read_gpuss, sizeof(read_gpuss)) || read_gpuss == 1u)
		__atomic_store_n(&gpuss_request, 2u, __ATOMIC_RELEASE);
	uint32_t bw_boot = GPU_BW_POLICY_MASK;
	if (PE_parse_boot_argn("baldur-bw-policy", &bw_boot, sizeof(bw_boot)))
		__atomic_store_n(&gpu_bw_policy, bw_boot & GPU_BW_POLICY_MASK, __ATOMIC_RELEASE);
	uint32_t smooth_boot = 1u;
	if (PE_parse_boot_argn("baldur-gpu-smooth", &smooth_boot, sizeof(smooth_boot)))
		__atomic_store_n(&gpuss_smooth_enabled, smooth_boot ? 1u : 0u, __ATOMIC_RELEASE);
	uint32_t asleep_tsens_boot = 1u;
	if (PE_parse_boot_argn("baldur-gpu-asleep-tsens", &asleep_tsens_boot, sizeof(asleep_tsens_boot)))
		__atomic_store_n(&gpuss_asleep_enabled, asleep_tsens_boot ? 1u : 0u, __ATOMIC_RELEASE);
	uint32_t step_boot = 1u;
	if (PE_parse_boot_argn("tb-gpu-step", &step_boot, sizeof(step_boot)))
		__atomic_store_n(&gpu_tj_step_enabled, step_boot ? 1u : 0u, __ATOMIC_RELEASE);
	gpu_thermal_sample(&thermal, top, false, true);
	const uint32_t start_cap = gpu_thermal_limit(&thermal);
	const uint32_t initial = MIN(DCVS_INITIAL, top);
	const uint32_t start_level = MIN(initial, start_cap);
	struct baldur_dvfs_stats stats = {
		.cpu_tier = baldur_cpu_thermal_tier ? baldur_cpu_thermal_tier() : 0xffu,
		.gpu_tier = thermal.tier, .cap = start_cap, .demand = initial,
	};
	uint32_t cur_bw = gpu_opp_bw[0];
	if (gpu_vote(start_level, gpu_opp_bw[start_level - 1])) {
		cur = start_level;
		cur_bw = gpu_opp_bw[cur - 1];
		stats.vote = cur;
		stats.bw = cur_bw;
	} else stats.failures++;
	__atomic_store_n(&gpu_drag_vote, (baldur_vote_mhz(stats.vote) << 8) | stats.bw, __ATOMIC_RELEASE);
	bool interactive = __atomic_load_n(&gpu_interactive_enabled, __ATOMIC_ACQUIRE) != 0u;
	uint32_t tick_ms = interactive ? DCVS_ACTIVE_MS : DCVS_TICK_MS;
	const bool observe = gpu_writer_mode() == 1;
	if (observe) __atomic_store_n(&gpu_post_mhz, gpu_opps[cur - 1].hz / 1000000, __ATOMIC_RELAXED);
	printf("[BALDUR-A840] DCVS: on, levels 1..%u (%u..%u MHz), active/idle=%u/%u ms, from %u MHz\n", top,
	    gpu_opps[0].hz / 1000000, gpu_opps[top - 1].hz / 1000000, tick_ms,
	    interactive ? DCVS_QUIET_MS : DCVS_TICK_MS, gpu_opps[cur - 1].hz / 1000000);
	uint64_t last_busy = gpu_busy_ticks(), last_t = mach_absolute_time(), idle_since = last_t;
	uint64_t run_ns = 0, boost_until = 0, boost_hz = 0;
	struct gpu_ui_window ui = { 0 };
	uint64_t ui_ns = 0, extra_bw_ns = 0;
	uint32_t bw_only = 0;
	uint64_t last_dp_latches = 0, dp_active_until = 0;
	bool dp_baseline = false;
	uint32_t reasons[GPU_BOOST_COUNT] = { 0 }, max_depth = 0, long_heads = 0;
	uint64_t clipped_ns = 0;
	uint32_t last_issued = baldur_a840_issued();
	uint32_t ml_prev = __atomic_load_n(&ml_app_fence, __ATOMIC_ACQUIRE);
	uint64_t ml_ns = 0, ml_busy = 0;
	uint32_t head = 0;
	uint64_t head_ns = 0, head_busy_ns = 0;
	bool tracking = false, report_retire = false;
	struct gpu_head_sample first = { 0 };
	uint64_t max_step = 0;
	uint32_t stage = 0, n16 = 0, n48 = 0;
	uint64_t win_busy = 0, win_ns = 0, at_level[NGPU] = { 0 };
	uint32_t down = 0, hold = 0, changes = 0, failed = 0, boosts = 0, dcvs_logs = 0;
	uint32_t consec_fail = 0;
	uint64_t vote_backoff_until = 0;
	bool vote_fused = false;
	bool ifpc_load_paused = false;
	uint64_t ifpc_quiet_ns = 0, ifpc_last_resume_ns = 0;
	uint32_t screenoff_clamp = 1u;
	(void)PE_parse_boot_argn("baldur-a840-dcvs-screenoff", &screenoff_clamp, sizeof(screenoff_clamp));
	/* Opt in only on the sleep trial. Keep PERF held. The normal vote
	 * path restores bandwidth on any work, display wake or external DP. */
	uint32_t sleep_bw = 0;
	if (PE_parse_boot_argn("baldur-a840-sleep-bw0", &sleep_bw, sizeof(sleep_bw)))
		__atomic_store_n(&gpu_sleep_bw0, sleep_bw == 1u, __ATOMIC_RELEASE);
	/* Cap asleep (non-clamshell) GPU load to OPP10 (578 MHz / BW3) by default to
	 * eliminate OPP1<->OPP18 current surges and asleep thermal runaway; 0 disables cap. */
	uint32_t screenoff_max = MIN(10u, top);
	if (PE_parse_boot_argn("baldur-a840-screenoff-max", &screenoff_max, sizeof(screenoff_max))) {
		screenoff_max = MIN(screenoff_max, top);
	}
	uint32_t prev_cpu_tier = stats.cpu_tier;
	__atomic_store_n(&gpu_touch_enabled, interactive, __ATOMIC_RELEASE);
	for (;;) {
		uint64_t deadline;
		clock_interval_to_deadline(tick_ms, NSEC_PER_MSEC, &deadline);
		(void)assert_wait_deadline(&gpu_dcvs_chan, THREAD_UNINT, deadline);
		/* Pick up a kick arriving while we were issuing the previous vote. */
		if (__atomic_load_n(&gpu_dcvs_kick, __ATOMIC_ACQUIRE)) {
			(void)clear_wait(current_thread(), THREAD_AWAKENED);
		} else {
			thread_block(THREAD_CONTINUE_NULL);
		}
		gpu_fault_check();
		const uint64_t busy = gpu_busy_ticks(), t = mach_absolute_time();
		uint64_t ns, since;
		absolutetime_to_nanoseconds(t - last_t, &ns);
		const uint64_t busy_ns = MIN(ns, (busy - last_busy) * 625 / 12);
		last_busy = busy;
		last_t = t;
		if (!ns) {
			continue;
		}
		win_busy += busy_ns;
		win_ns += ns;
		at_level[cur] += ns;
		baldur_dvfs_account(&stats, ns, busy_ns);
		const uint32_t kicks = __atomic_exchange_n(&gpu_dcvs_kick, 0, __ATOMIC_ACQUIRE);
		const uint32_t retired_now = gpu_retired();
		const uint32_t issued_now = baldur_a840_issued();
		/* A client whose wait expired can be queued behind another client.
		 * Use the existing DCVS samples, never read registers or take a
		 * blocking lock from the timeout/submit path. Only count complete
		 * intervals between observations of the same outstanding fence. */
		const bool queued = (int32_t)(issued_now - retired_now) > 0;
		const uint32_t depth = queued ? issued_now - retired_now : 0;
		max_depth = MAX(max_depth, depth);
		const bool active = busy_ns > 0 || queued;
		if (!queued || !tracking || head != retired_now + 1U) {
			/* Bound time from our first sighting to retirement. This is
			 * one stall per head, irrespective of how many clients waited. */
			if (tracking && report_retire && (int32_t)(retired_now - head) >= 0) {
				printf("[BALDUR-A840] pending head=%u retired_to=%u from_first_us=%llu..%llu busy_before_last_us=%llu\n",
				    head, retired_now, (unsigned long long)(head_ns / 1000),
				    (unsigned long long)((head_ns + ns + 999) / 1000), (unsigned long long)(head_busy_ns / 1000));
			}
			head = retired_now + 1U;
			tracking = queued;
			report_retire = false;
			stage = 0;
			head_ns = head_busy_ns = max_step = 0;
			if (observe && queued) first = gpu_head_sample(cur);
		} else {
			if (head_ns < 16ull * NSEC_PER_MSEC && head_ns + ns >= 16ull * NSEC_PER_MSEC) stats.head16++;
			if (head_ns < 48ull * NSEC_PER_MSEC && head_ns + ns >= 48ull * NSEC_PER_MSEC) {
				long_heads++;
				stats.head48++;
			}
			head_ns += ns;
			head_busy_ns += busy_ns;
			max_step = MAX(max_step, ns);
			const uint32_t next = head_ns >= 48ull * NSEC_PER_MSEC ? 2u :
			    (observe && head_ns >= 16ull * NSEC_PER_MSEC ? 1u : 0u);
			if (next > stage && lck_mtx_try_lock(&gpu_lock)) {
				stage = next;
				const struct gpu_hist *h = &gpu_hist[head % GPU_HIST];
				const bool known = h->seq == head && (unsigned)h->client < gpu_client_limit &&
				    (uint32_t)(gpu_seqno - head) < GPU_HIST;
				const int owner = known ? h->client : -1;
				const unsigned ibs = known ? h->n : 0;
				const struct gpu_post post = known ? h->post : (struct gpu_post){ 0 };
				char name[sizeof(gpu_clients[0].name)];
				strlcpy(name, known && gpu_clients[owner].used ? gpu_clients[owner].name : "?", sizeof(name));
				lck_mtx_unlock(&gpu_lock);
				const bool irq = gpu_irq_current() == GPU_SLEEP;
				const uint32_t cpu_tier = baldur_cpu_thermal_tier ? baldur_cpu_thermal_tier() : 0xffu;
				if (!observe) {
					report_retire = true;
					printf("[BALDUR-A840] pending head=%u issued=%u client=%d (%s) ibs=%u "
					    "observed_us=%llu busy_us=%llu MHz=%u irq=%u tier_cpu/gpu=%u/%u depth=%u "
					    "step_us=%llu prev_demand/thermal/cap_MHz=%u/%u/%u bw=%u src=%u dC=%d vote_errors=%llu\n",
					    head, issued_now, owner, name, ibs,
					    (unsigned long long)(head_ns / 1000), (unsigned long long)(head_busy_ns / 1000),
					    gpu_opps[cur - 1].hz / 1000000, (unsigned)irq, cpu_tier, thermal.tier, depth,
					    (unsigned long long)(max_step / 1000), baldur_vote_mhz(stats.demand),
					    baldur_vote_mhz(stats.thermal_cap), baldur_vote_mhz(stats.cap), cur_bw,
					    thermal.source, thermal.dc, (unsigned long long)stats.failures);
				} else {
					const uint32_t hit = stage == 1u ? ++n16 : ++n48;
					if (hit <= (stage == 1u ? 4u : 12u) || !(hit % (stage == 1u ? 128u : 16u))) {
						report_retire = stage == 2u;
						const struct gpu_head_sample last = gpu_head_sample(cur);
						const uint32_t mask = (uint32_t)(gpu_bufs[0].bytes / 4) - 1u;
						uint64_t age, gap;
						absolutetime_to_nanoseconds(post.at && t > post.at ? t - post.at : 0, &age);
						absolutetime_to_nanoseconds(post.gap, &gap);
						printf("[BALDUR-A840] pending head=%u issued=%u client=%d (%s) ibs=%u "
						    "ms=%u #%u source_offer/writer/tail=%u/%u/%u obs/busy/step_us=%llu/%llu/%llu age/gap_us=%llu/%llu reset=%u "
						    "voteMHz=%u/%u/%u end=%u br=%u/%u/+%u bv=%u/%u/+%u bvseq=%u/%u/+%u irq=%u tier_cpu/gpu=%u/%u depth=%u\n",
						    head, issued_now, owner, name, ibs, stage == 1u ? 16u : 48u, hit,
						    post.offer, post.writer, post.tail,
						    (unsigned long long)(head_ns / 1000), (unsigned long long)(head_busy_ns / 1000),
						    (unsigned long long)(max_step / 1000), (unsigned long long)(age / 1000),
						    (unsigned long long)(gap / 1000), (unsigned)post.reset, post.mhz, first.mhz, last.mhz,
						    post.end, first.br, last.br, (last.br - first.br) & mask,
						    first.bv, last.bv, (last.bv - first.bv) & mask, first.bv_seq, last.bv_seq,
						    last.bv_seq - first.bv_seq, (unsigned)irq, cpu_tier, thermal.tier, depth);
					}
				}
			}
		}
		const uint32_t submitted = issued_now - last_issued;
		/* Count consumed batches of wake reasons, not doorbells. The
		 * preceding sample can already have observed this sequence. */
		if (kicks & GPU_KICK_FOLLOW) {
			stats.follow++;
			stats.follow_quiet += tick_ms == DCVS_QUIET_MS;
			stats.follow_empty += submitted == 0;
		}
		last_issued = issued_now;
		absolutetime_to_nanoseconds(t, &since);
		interactive = __atomic_load_n(&gpu_interactive_enabled, __ATOMIC_ACQUIRE) != 0u;
		const enum gpu_boost_reason reason = gpu_pick_boost(kicks, submitted, depth, busy_ns, ns);
		reasons[reason]++;
		if (kicks & GPU_KICK_RESUME) boosts++;
		/* A kick can arrive just after a sample. A few microseconds of
		 * busy time must not be extrapolated into a full-speed frame. */
		const uint64_t span = interactive ? MAX(ns, (uint64_t)NSEC_PER_MSEC) : ns;
		const uint64_t need = busy_ns * gpu_opps[cur - 1].hz * 2 / span;
		const bool panel_asleep = (__atomic_load_n(&baldur_screen_state, __ATOMIC_ACQUIRE) & 1u) != 0u;
		const uint32_t bw_pol = __atomic_load_n(&gpu_bw_policy, __ATOMIC_ACQUIRE);
		bool dp_active = false;
		const bool legacy_ext = (&native_external_display_active &&
		    __atomic_load_n(&native_external_display_active, __ATOMIC_ACQUIRE) != 0);
		if (bw_pol & GPU_BW_POLICY_EXT_DP_FLOOR) {
			uint64_t dp_under = 0;
			const uint64_t dp_now = baldur_dp_latches ? baldur_dp_latches(&dp_under) : 0;
			if (dp_baseline && dp_now != last_dp_latches && (!panel_asleep || legacy_ext)) {
				dp_active_until = since + 150ull * NSEC_PER_MSEC;
			}
			last_dp_latches = dp_now;
			dp_baseline = true;
			if (panel_asleep && !legacy_ext) {
				dp_active_until = 0;
			} else {
				dp_active = legacy_ext || (dp_active_until != 0 && since < dp_active_until);
			}
		} else {
			dp_baseline = false;
			dp_active_until = 0;
			dp_active = legacy_ext;
		}
		const uint32_t app = __atomic_load_n(&ml_app_fence, __ATOMIC_ACQUIRE);
		const bool draw = app != ml_prev;
		ml_prev = app;
		const bool filter = interactive && !dp_active && !panel_asleep &&
		    __atomic_load_n(&gpu_idle_filter, __ATOMIC_ACQUIRE);
		uint32_t floor;
		if (interactive) {
			run_ns = busy_ns * 100 >= span * 45 ? run_ns + ns : 0;
			const bool heavy = busy_ns * 100 >= span * 60 || run_ns >= 16ull * NSEC_PER_MSEC;
			if (since - ns < ui.ui_until) ui_ns += ns;
			if (cur_bw > gpu_opp_bw[cur - 1]) extra_bw_ns += ns;
			const uint32_t ui_hz = (thermal.tier == 0u) ? DCVS_UI_COOL_HZ : DCVS_UI_HZ;
			const bool isolated = filter && gpu_isolated_frame(&ui, since, kicks, depth, head_ns, heavy, draw);
			if (!filter) ui.last_display = 0;
			stats.display_kicks += !!(kicks & GPU_KICK_DISPLAY);
			stats.single_kicks += isolated && (kicks & GPU_KICK_DISPLAY);
			stats.touch_kicks += !!(kicks & GPU_KICK_TOUCH);
			stats.app_batches += draw;
			const uint32_t hz = gpu_ui_floor_ex(&ui, since, kicks, submitted, depth, head_ns, heavy,
			    ui_hz, gpu_opps[top - 1].hz, isolated);
			floor = gpu_level_for(hz, top);
			tick_ms = (hz > DCVS_AC_DISP_HZ) || active ? DCVS_ACTIVE_MS : DCVS_QUIET_MS;
		} else {
			tick_ms = DCVS_TICK_MS;
			if (kicks & GPU_KICK_RESUME) {
				boost_hz = MAX(2ull * gpu_opps[cur - 1].hz, (uint64_t)DCVS_BOOST_MIN_HZ);
				boost_until = since + DCVS_BOOST_NS;
			}
			floor = since < boost_until ? gpu_level_for(boost_hz, top) : 1;
			run_ns = busy_ns * 100 >= ns * 95 ? run_ns + ns : 0;
		}
		uint32_t want = cur;
		if (!interactive && (busy_ns * 100 > ns * 85 || run_ns >= DCVS_CEILING_NS)) {
			want = top;
		} else if (gpu_level_for(need * 11 / 10, top) > cur) {
			want = gpu_level_for(need * 11 / 10, top);
		} else if (active) {
			if (cur > 1 && need * 10 <= (uint64_t)gpu_opps[cur - 2].hz * 8) {
				if (++down >= 4 + hold) {
					want = cur - 1;
				}
			} else {
				down = 0;
			}
		} else if (interactive) {
			want = initial;
		} else {
			uint64_t idle;
			absolutetime_to_nanoseconds(t - idle_since, &idle);
			if (idle >= DCVS_IDLE_NS) want = initial;
		}
		if (active) {
			idle_since = t;
		}
		thermal.elapsed_ns += ns;
		const uint32_t live_cpu = baldur_cpu_thermal_tier ? baldur_cpu_thermal_tier() : 0u;
		thermal.vote_fault = stats.failures != 0 ||
		    __atomic_load_n(&gpu_gmu_fatal, __ATOMIC_ACQUIRE) != 0;
		gpu_thermal_sample(&thermal, top, panel_asleep && active,
		    thermal.elapsed_ns >= 100ull * NSEC_PER_MSEC ||
		    (live_cpu >= 2u && live_cpu > prev_cpu_tier));
		prev_cpu_tier = live_cpu;
		const uint32_t cap = gpu_thermal_limit(&thermal);
		const bool low_power = baldur_power_mode_get && baldur_power_mode_get() == 1;
		const bool drag = !low_power && (__atomic_load_n(&gpu_drag_mode, __ATOMIC_ACQUIRE) & 2u) &&
		    interactive && !panel_asleep && !dp_active && baldur_power_source_state &&
		    baldur_power_source_state() == 1 && baldur_dpu_live_hz && baldur_dpu_live_hz() >= 144u &&
		    baldur_cpu_thermal_tier && !live_cpu && !thermal.tier && thermal.source == 1u &&
		    thermal.gpuss.valid == GPUSS_ALL && thermal.ddr_valid && !thermal.ddr_hot && thermal.ddr_dc < 920;
		if (!drag) drag_until = 0;
		else if (kicks & GPU_KICK_TOUCH) drag_until = since + 24ull * NSEC_PER_MSEC;
		if (since < drag_until && since < ui.ui_until && (active || submitted))
			floor = MAX(floor, cap);
		/* Clamshell mode (panel asleep with active external DP) keeps normal policy. */
		const bool screen_off = screenoff_clamp && panel_asleep && !dp_active;
		uint32_t eff_cap = cap;
		if (screen_off) {
			if (screenoff_max > 0u && screenoff_max < eff_cap) eff_cap = screenoff_max;
			uint64_t idle_ns = 0;
			if (!active) absolutetime_to_nanoseconds(t - idle_since, &idle_ns);
			if (!active && idle_ns >= 100ull * NSEC_PER_MSEC) {
				/* Keep GX/CX powered (never enter slumber here), clamp to OPP1 160 MHz. */
				want = 1u;
				floor = 1u;
				tick_ms = 500u;
			} else if (!active) {
				/* 100 ms asleep hysteresis prevents OPP1<->OPPmax oscillation between sync CBs. */
				want = MIN(cur, eff_cap);
				floor = 1u;
				tick_ms = DCVS_ACTIVE_MS;
			} else {
				/* Active asleep load: ignore wake/UI spike floor, scale purely on demand <= eff_cap. */
				want = MAX(want, 1u);
				floor = 1u;
				tick_ms = DCVS_ACTIVE_MS;
			}
		} else {
			if (low_power) {
				const uint32_t lpm_cap = gpu_level_for(646000000ull, top);
				if (lpm_cap > 0u && lpm_cap < eff_cap) eff_cap = lpm_cap;
			}
			want = MAX(want, floor);
		}
		stats.demand = want;
		if (want > eff_cap) clipped_ns += ns;
		want = MIN(want, eff_cap);
		/* Keep the normal paired DDR vote as the minimum. During a UI
		 * burst allow BW11, bounded by the same thermal/body/user cap
		 * as GX. Do not resend an unchanged acknowledged pair. */
		const uint8_t *bw_tbl = (bw_pol & GPU_BW_POLICY_TUNED) ? gpu_opp_bw_tuned : gpu_opp_bw;
		uint32_t bw_cap = bw_tbl[eff_cap - 1];
		/* bit1: Tier 1 DDR decouple strictly requires TSENS5 ch11 valid & < 92 C
		 * (ddr_hot trips >= 95 C, clears <= 92 C), screen on, tier == 1, and no
		 * body/user cap below thermal.ceiling. Fail-closed otherwise. */
		if ((bw_pol & GPU_BW_POLICY_DDR_DECOUPLE) && !panel_asleep &&
		    thermal.source != 0 && thermal.tier == 1u && eff_cap == thermal.ceiling &&
		    thermal.ddr_valid && !thermal.ddr_hot && thermal.ddr_dc < 920) {
			bw_cap = bw_tbl[top - 1];
		}
		uint32_t bw = bw_tbl[want - 1];
		bool screen_off_idle_bw0 = false;
		const bool ifpc_live = (__atomic_load_n(&gpu_ifpc_boot, __ATOMIC_ACQUIRE) != 0u &&
		    gpu_ifpc_pwrup_ready &&
		    (__atomic_load_n(&gpu_oob_holds, __ATOMIC_ACQUIRE) & (GPU_OOB_HOLD_BOOT | GPU_OOB_HOLD_USER)) == 0u);
		if (screen_off && !active && !submitted && issued_now == retired_now &&
		    want == 1u && tick_ms >= 500u &&
		    !ifpc_live && __atomic_load_n(&gpu_sleep_bw0, __ATOMIC_ACQUIRE) != 0u) {
			bw = 0u;
			screen_off_idle_bw0 = true;
		}
		if (!screen_off && !low_power && interactive && since < ui.ui_until && thermal.source)
			bw = MAX(bw, bw_cap);
		if ((bw_pol & GPU_BW_POLICY_EXT_DP_FLOOR) && dp_active && !panel_asleep &&
		    thermal.source != 0 && thermal.tier <= 1u) {
			const uint32_t dp_floor = (active || since < ui.ui_until) ? 9u : 7u;
			const uint32_t dp_want = MIN(dp_floor, bw_cap);
			if (bw < dp_want) bw = dp_want;
		}
		if (thermal.staged && eff_cap < cur && eff_cap < stats.cap)
			vote_backoff_until = 0;
		if ((want != cur || bw != cur_bw) && !vote_fused &&
		    !__atomic_load_n(&gpu_gmu_fatal, __ATOMIC_ACQUIRE) && since >= vote_backoff_until) {
			const bool freq_change = want != cur;
			bool vote_ok = gpu_vote(want, bw);
			if (!vote_ok && screen_off_idle_bw0) {
				/* GMU rejected BW=0; fail closed to BW=1 without penalizing vote_fused. */
				__atomic_store_n(&gpu_sleep_bw0, 0u, __ATOMIC_RELEASE);
				bw = bw_tbl[want - 1];
				printf("[BALDUR-A840] DCVS: sleep BW=0 rejected by GMU, falling back to BW=%u\n", bw);
				vote_ok = (want == cur && bw == cur_bw) ? true : gpu_vote(want, bw);
			}
			if (vote_ok) {
				consec_fail = 0;
				vote_backoff_until = 0;
				stats.vote = want;
				stats.bw = bw;
				__atomic_store_n(&gpu_drag_vote, (baldur_vote_mhz(want) << 8) | bw, __ATOMIC_RELEASE);
				cur_bw = bw;
				if (freq_change) {
					hold = want > cur ? 1 : 0;
					cur = want;
					if (observe) __atomic_store_n(&gpu_post_mhz, gpu_opps[cur - 1].hz / 1000000, __ATOMIC_RELAXED);
					changes++;
				} else bw_only++;
			} else {
				failed++;
				stats.failures++;
				consec_fail++;
				if (consec_fail >= 5u || __atomic_load_n(&gpu_gmu_fatal, __ATOMIC_ACQUIRE)) {
					vote_fused = true;
					printf("[BALDUR-A840] DCVS: fusing HFI votes after %u consecutive failures (fatal=%u)\n",
					    consec_fail, __atomic_load_n(&gpu_gmu_fatal, __ATOMIC_ACQUIRE));
				} else {
					const uint64_t delay_ms = consec_fail == 1u ? 200ull :
					    consec_fail == 2u ? 1000ull : 5000ull;
					vote_backoff_until = since + delay_ms * NSEC_PER_MSEC;
				}
			}
			if (freq_change) down = 0;
		}
		if (__atomic_load_n(&gpu_ifpc_boot, __ATOMIC_ACQUIRE) != 0u && gpu_ifpc_pwrup_ready) {
			const uint32_t busy_pm = ns ? (uint32_t)MIN(1000ull, (busy_ns * 1000ull) / ns) : 0u;
			if (!queued && cur <= 2u && busy_pm < 100u) {
				ifpc_quiet_ns += ns;
			} else {
				ifpc_quiet_ns = 0;
			}
			const uint64_t since_resume_ms = (since > ifpc_last_resume_ns)
			    ? ((since - ifpc_last_resume_ns) / NSEC_PER_MSEC) : 1000ull;
			const bool want_pause = baldur_a840_ifpc_should_pause(
			    cur, busy_pm, queued, screen_off,
			    ifpc_quiet_ns / NSEC_PER_MSEC, since_resume_ms, ifpc_load_paused);
			if (want_pause != ifpc_load_paused) {
				if (gpu_oob_hold_set(GPU_OOB_HOLD_LOAD, want_pause)) {
					ifpc_load_paused = want_pause;
					if (want_pause) {
						__atomic_fetch_add(&gpu_ifpc_load_pauses, 1ull, __ATOMIC_RELAXED);
					} else {
						__atomic_fetch_add(&gpu_ifpc_load_resumes, 1ull, __ATOMIC_RELAXED);
						ifpc_last_resume_ns = since;
					}
				}
			}
		}
		if (baldur_memlat_hint) {
			ml_ns += ns;
			ml_busy += busy_ns;
			const bool sample = ml_ns >= DCVS_ACTIVE_MS * (uint64_t)NSEC_PER_MSEC;
			const bool load = sample && ml_busy * 20 > ml_ns * 7;
			const bool ac = baldur_power_source_state && baldur_power_source_state() == 1;
			const bool ok = !low_power && (!panel_asleep || dp_active) && thermal.source && thermal.tier < 2u &&
			    thermal.gpuss.hottest < 1200 && thermal.ddr_valid && !thermal.ddr_hot &&
			    bw_cap == NBW - 1 && !vote_fused &&
			    !__atomic_load_n(&gpu_gmu_fatal, __ATOMIC_ACQUIRE);
			if (sample || !ok) ml_busy = ml_ns = 0;
			/* Allow the shared 1.5 s floor to expire naturally on a quiet
			 * desktop. Never cancel a still-valid ANE or CDSP request here. */
			const bool boost = ac && (!filter || draw || since < ui.ui_until || since < ui.panel_until);
			if (!ok || boost || load || (interactive && depth > 1u)) {
				baldur_memlat_hint(ok);
				stats.memlat_requests += ok;
			}
		}
		stats.stamp_ns = since;
		stats.samples++;
		stats.pending += queued;
		stats.backlog += depth > 1u;
		stats.issued = issued_now;
		stats.retired = retired_now;
		stats.depth = depth;
		stats.cpu_dc = baldur_cpu_temp_dc ? baldur_cpu_temp_dc() : -1000;
		stats.cpu_tier = baldur_cpu_thermal_tier ? baldur_cpu_thermal_tier() : 0xffu;
		stats.gpu_dc = thermal.dc;
		stats.gpu_tier = thermal.tier;
		stats.source = thermal.source;
		stats.gpuss = thermal.gpuss;
		stats.cap = eff_cap;
		stats.thermal_cap = thermal.ceiling;
		stats.ddr_dc = thermal.ddr_dc;
		stats.ddr_valid = thermal.ddr_valid;
		stats.ddr_hot = thermal.ddr_hot;
		stats.dp_active = dp_active;
		stats.bw_policy = bw_pol;
		stats.bw_cap = bw_cap;
		if (lck_mtx_try_lock(&baldur_dvfs_lock)) {
			baldur_dvfs_last = stats;
			lck_mtx_unlock(&baldur_dvfs_lock);
		}
		if (win_ns >= 10ull * NSEC_PER_SEC) {
			char used[200];
			int n = 0;
			used[0] = 0;
			for (uint32_t l = 1; l < NGPU && n >= 0 && n < (int)sizeof(used); l++) {
				if (at_level[l] * 100 / win_ns >= 1) {
					n += snprintf(used + n, sizeof(used) - (size_t)n, " %u:%llu%%",
					    gpu_opps[l - 1].hz / 1000000,
					    (unsigned long long)(at_level[l] * 100 / win_ns));
				}
				at_level[l] = 0;
			}
			if (dcvs_logs < 3u || changes || bw_only || boosts || failed || win_busy > 0 || long_heads || reasons[GPU_BOOST_TOUCH]) {
				dcvs_logs++;
				printf("[BALDUR-A840] DCVS: busy %llu%%, MHz:time%s, %u changes, %u boosts, %u failed, now %u MHz\n",
				    (unsigned long long)(win_busy * 100 / win_ns), used, changes, boosts, failed,
				    gpu_opps[cur - 1].hz / 1000000);
				printf("[BALDUR-A840] DCVS: sample_wake/touch/queue/busy/burst=%u/%u/%u/%u/%u max_depth=%u head48=%u clip_pm=%u "
				    "ui_ms=%u extra_bw_ms=%u bw_only=%u bw=%u\n",
				    reasons[GPU_BOOST_WAKE], reasons[GPU_BOOST_TOUCH], reasons[GPU_BOOST_QUEUE],
				    reasons[GPU_BOOST_BUSY], reasons[GPU_BOOST_BURST], max_depth, long_heads,
				    (unsigned)(clipped_ns * 1000 / win_ns), (unsigned)(ui_ns / NSEC_PER_MSEC),
				    (unsigned)(extra_bw_ns / NSEC_PER_MSEC), bw_only, cur_bw);
				if (gpu_client_limit >= GPU_R8_CLIENTS && lck_mtx_try_lock(&gpu_lock)) {
					unsigned active_clients = 0, ws_count = 0, ws_fence = 0;
					for (unsigned i = 0; i < gpu_client_limit; ++i) {
						if (!gpu_clients[i].used) continue;
						++active_clients;
						if (!strcmp(gpu_clients[i].name, "WindowServer")) {
							ws_count += gpu_clients[i].submits;
							ws_fence = gpu_clients[i].fence;
						}
					}
					unsigned issued = gpu_seqno, retired = gpu_retired(), pages = gpu_smmu.tnext, capacity = gpu_smmu.tpages;
					lck_mtx_unlock(&gpu_lock);
					printf("[BALDUR-A840] clients=%u/%u WindowServer submits=%u fence=%u issued=%u retired=%u tables=%u/%u\n",
					    active_clients, gpu_client_limit, ws_count, ws_fence, issued, retired, pages, capacity);
				}
			}
			win_busy = win_ns = 0;
			clipped_ns = ui_ns = extra_bw_ns = 0;
			bw_only = 0;
			max_depth = long_heads = 0;
			memset(reasons, 0, sizeof(reasons));
			changes = failed = boosts = 0;
		}
	}
}

void
baldur_a840_sleep_quiesce(bool entering)
{
	if (!baldur_a840_ready()) return;
	if (entering) {
		const uint32_t issued = baldur_a840_issued();
		for (unsigned i = 0; i < 50u; i++) {
			if ((int32_t)(gpu_retired() - issued) >= 0) break;
			gpu_sleep(1);
		}
		__atomic_fetch_add(&gpu_suspend_epoch, 1u, __ATOMIC_RELEASE);
		gpu_status_page_publish(baldur_a840_issued(), gpu_retired());
		if (__atomic_load_n(&gpu_ifpc_boot, __ATOMIC_ACQUIRE) != 0u && gpu_ifpc_pwrup_ready) {
			(void)gpu_oob_hold_set(GPU_OOB_HOLD_LOAD, false);
		}
	} else {
		gpu_dcvs_wake(GPU_KICK_RESUME);
	}
}

int
baldur_a840_bringup_sync(int target_level)
{
	static int started = 0;
	if (__atomic_exchange_n(&started, 1, __ATOMIC_ACQ_REL)) {
		return baldur_a840_ready();
	}
	if (target_level <= 0) {
		return 0;
	}
	if (target_level >= 13 && !gpu_pool_bytes) {
		baldur_a840_pool_reserve();
	}

	printf("[BALDUR-A840]: Adreno 840v2 engine starting (target level=%d)\n", target_level);
	gpu_cmddb();
	bool u = false;
	if (gpu_read_cc(true)) {
		gpu_read_smmu();
		gpu_read_gmu();
		if (target_level >= 2) {
			bool on = gpu_level2();
			printf("[BALDUR-A840]: level 2 %s\n", on ? "done" : "stopped");
			(void)gpu_read_cc(false);
			if (on) {
				gpu_read_smmu();
				gpu_read_gmu();
			}
			if (on && target_level >= 3) {
				bool ok = gpu_level3();
				printf("[BALDUR-A840]: level 3 %s\n", ok ? "done" : "SCM call failed");
				(void)gpu_read_cc(false);
				gpu_read_gmu();
				if (ok && target_level >= 4) {
					bool ctx = gpu_level4a();
					printf("[BALDUR-A840]: level 4a (GMU SMMU context) %s\n", ctx ? "done" : "stopped");
					gpu_read_gmu();
					if (ctx && target_level >= 5) {
						bool up = gpu_level5();
						printf("[BALDUR-A840]: level 5 (GMU cold start) %s\n", up ? "done" : "stopped");
						if (up && target_level >= 6) {
							bool t = gpu_level6();
							printf("[BALDUR-A840]: level 6 (HFI perf table) %s\n", t ? "done" : "stopped");
							if (t && target_level >= 7) {
								bool s = gpu_level7();
								printf("[BALDUR-A840]: level 7 (HFI start) %s\n", s ? "done" : "stopped");
								if (s && target_level >= 8) {
									bool gx = gpu_level8();
									printf("[BALDUR-A840]: level 8 (GX on) %s\n", gx ? "done" : "stopped");
									if (gx && target_level >= 9) {
										bool m = gpu_level9();
										printf("[BALDUR-A840]: level 9 (GPU SMMU context, SQE) %s\n",
										    m ? "done" : "stopped");
										if (m && target_level >= 10) {
											bool cp = gpu_level10();
											printf("[BALDUR-A840]: level 10 (CP) %s\n", cp ? "done" : "stopped");
											if (cp && target_level >= 11) {
												bool z = gpu_level11();
												bool can_cont = z || gpu_zap_missing;
												printf("[BALDUR-A840]: level 11 (zap, non-secure) %s\n",
												    z ? "done" : (gpu_zap_missing ? "skipped (zap missing; continuing secure-mode)" : "stopped"));
												if (can_cont && target_level >= 12) {
													bool i = gpu_level12();
													printf("[BALDUR-A840]: level 12 (indirect buffer) %s\n",
													    i ? "done" : "stopped");
													if (i && target_level >= 13) {
														bool ls = gpu_level13();
														printf("[BALDUR-A840]: level 13 (pool, framed submit) %s\n",
														    ls ? "done" : "stopped");
														if (ls && target_level >= 14) {
															u = gpu_level14(target_level >= 15);
															printf("[BALDUR-A840]: level 14 (user interface, zap=%d, hw_init=%d) %s\n",
															    gpu_zap_ok ? 1 : 0, target_level >= 15 ? 1 : 0, u ? "done" : "stopped");
														}
													}
												}
											}
										}
									}
								}
							}
						}
					}
				}
			}
		}
	}

	if (u) {
		gmu_wr(GMU_AO_GPU_CX_BUSY_MASK, 0xff000000u);
		gmu_wr(GMU_POWER_COUNTER_SELECT_XO0, (gmu_rd(GMU_POWER_COUNTER_SELECT_XO0) & ~0xffu) | (1u << 5));
		gmu_wr(BALDUR_A840_GMU_PWR_CTR_SEL_XOCLK_1,
		    (gmu_rd(BALDUR_A840_GMU_PWR_CTR_SEL_XOCLK_1) & ~0xffu) | 0x4u);
		gmu_wr(GMU_POWER_COUNTER_ENABLE_A8, 1);
		uint32_t irq_boot = GPU_SLEEP;
		(void)PE_parse_boot_argn("baldur-a840-irq", &irq_boot, sizeof(irq_boot));
		if (irq_boot > GPU_SLEEP) irq_boot = GPU_SLEEP;
		gpu_irq_auto_target = irq_boot;
		if (irq_boot >= GPU_OBSERVE) {
			lck_mtx_lock(&gpu_lock);
			const int ierr = gpu_irq_change(GPU_OBSERVE);
			lck_mtx_unlock(&gpu_lock);
			printf("[BALDUR-A840] IRQ: auto target=%u observe=%d\n", irq_boot, ierr);
		}
		if (__atomic_load_n(&gpu_ifpc_boot, __ATOMIC_ACQUIRE) != 0u && gpu_ifpc_pwrup_ready) {
			const bool pin = gpu_ifpc_boot_arg == 1u;
			const bool ok = !pin || gpu_oob_hold_set(GPU_OOB_HOLD_USER, true);
			if (ok) (void)gpu_oob_hold_set(GPU_OOB_HOLD_BOOT, false);
			printf("[BALDUR-A840] IFPC: %s (mode=%u hyst=0x%x, pwr_clk=%08x rpmh=%08x)\n",
			    !ok ? "PERF failed, BOOT held" : (pin ? "pinned" : "active"),
			    gpu_ifpc_boot_arg, BALDUR_A840_IFPC_LONG_HYST,
			    gmu_rd(BALDUR_A840_GMU_PWR_CLK_STATUS),
			    gmu_rd(BALDUR_A840_GMU_RPMH_POWER_STATE));
		}
		uint32_t fixed = 0;
		if (!PE_parse_boot_argn("baldur-a840-perf", &fixed, sizeof(fixed))) {
			thread_t dcvs;
			if (kernel_thread_start(gpu_dcvs_thread, NULL, &dcvs) == KERN_SUCCESS) {
				thread_deallocate(dcvs);
			}
		}
		int watch = 0;
		if (PE_parse_boot_argn("baldur-a840-watch", &watch, sizeof(watch)) && watch != 0) {
			thread_t wthr;
			if (kernel_thread_start(gpu_watch_thread, NULL, &wthr) == KERN_SUCCESS) {
				thread_deallocate(wthr);
			}
		}
		return 1;
	}
	return 0;
}
