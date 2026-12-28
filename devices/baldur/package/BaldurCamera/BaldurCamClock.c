/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Lenovo Legion Tab Y700 Gen 5 (TB323FU / baldur, SM8850P / Kaanapali)
 * Clean-room Kaanapali GCC + CAMCC TITAN_TOP_GDSC & CCI0/CCI2 Clock Driver.
 */
#include "BaldurCamClock.h"
#include <string.h>

static int
wait_cbcr_on(const struct baldur_cam_clk_ops *ops,
             bool is_gcc,
             uint32_t off,
             struct baldur_cam_clk_state *st)
{
	uint32_t v = is_gcc ? ops->gcc_rd32(ops->ctx, off) : ops->camcc_rd32(ops->ctx, off);
	if ((v & BALDUR_CAM_CBCR_ENABLE) == 0U) {
		v |= BALDUR_CAM_CBCR_ENABLE;
		if (is_gcc) ops->gcc_wr32(ops->ctx, off, v);
		else ops->camcc_wr32(ops->ctx, off, v);
	}
	for (unsigned i = 0U; i < 500U; ++i) {
		v = is_gcc ? ops->gcc_rd32(ops->ctx, off) : ops->camcc_rd32(ops->ctx, off);
		if (v != 0xFFFFFFFFU && (v & BALDUR_CAM_CBCR_CLK_OFF) == 0U) {
			return 0;
		}
		if (ops->udelay) ops->udelay(ops->ctx, 10U);
	}
	st->last_reg = off;
	st->last_val = v;
	return -1;
}

static void
cbcr_off(const struct baldur_cam_clk_ops *ops, bool is_gcc, uint32_t off)
{
	uint32_t v = is_gcc ? ops->gcc_rd32(ops->ctx, off) : ops->camcc_rd32(ops->ctx, off);
	if (v == 0xFFFFFFFFU) return;
	v &= ~BALDUR_CAM_CBCR_ENABLE;
	if (is_gcc) ops->gcc_wr32(ops->ctx, off, v);
	else ops->camcc_wr32(ops->ctx, off, v);
	for (unsigned i = 0U; i < 200U; ++i) {
		v = is_gcc ? ops->gcc_rd32(ops->ctx, off) : ops->camcc_rd32(ops->ctx, off);
		if ((v & BALDUR_CAM_CBCR_CLK_OFF) != 0U) break;
		if (ops->udelay) ops->udelay(ops->ctx, 10U);
	}
}

static int
enable_branch(const struct baldur_cam_clk_ops *ops,
              bool is_gcc,
              uint32_t off,
              uint32_t own_bit,
              struct baldur_cam_clk_state *st)
{
	uint32_t cur = is_gcc ? ops->gcc_rd32(ops->ctx, off) : ops->camcc_rd32(ops->ctx, off);
	if (cur == 0xFFFFFFFFU) {
		st->last_reg = off;
		st->last_val = cur;
		return -1;
	}
	const bool was_enabled = (cur & BALDUR_CAM_CBCR_ENABLE) != 0U;
	if (wait_cbcr_on(ops, is_gcc, off, st) != 0) {
		if (!was_enabled) cbcr_off(ops, is_gcc, off);
		return -1;
	}
	if (!was_enabled) {
		st->owned_mask |= own_bit;
	}
	return 0;
}

static int
set_rcg2(const struct baldur_cam_clk_ops *ops,
            uint32_t cmd_off,
            uint32_t cfg_off,
            uint32_t target,
            uint32_t *saved_cfg_out,
            bool *saved_flag_out,
            struct baldur_cam_clk_state *st)
{
	uint32_t cur_cfg = ops->camcc_rd32(ops->ctx, cfg_off);
	uint32_t cur_cmd = ops->camcc_rd32(ops->ctx, cmd_off);
	if (cur_cfg == 0xFFFFFFFFU || cur_cmd == 0xFFFFFFFFU) {
		st->last_reg = cmd_off;
		st->last_val = cur_cmd;
		return -1;
	}
	*saved_cfg_out  = cur_cfg;
	*saved_flag_out = true;

	/* The CCI and slow AHB roots select BI_TCXO with target = 0. */
	uint32_t new_cfg = (cur_cfg & ~0x0000371FU) | target;
	ops->camcc_wr32(ops->ctx, cfg_off, new_cfg);
	ops->camcc_wr32(ops->ctx, cmd_off, cur_cmd | BALDUR_CAM_RCGR_UPDATE);

	for (unsigned i = 0U; i < 500U; ++i) {
		uint32_t c = ops->camcc_rd32(ops->ctx, cmd_off);
		if (c != 0xFFFFFFFFU && (c & BALDUR_CAM_RCGR_UPDATE) == 0U) {
			return 0;
		}
		if (ops->udelay) ops->udelay(ops->ctx, 10U);
	}
	st->last_reg = cmd_off;
	st->last_val = ops->camcc_rd32(ops->ctx, cmd_off);
	return -1;
}

static void
restore_rcg2(const struct baldur_cam_clk_ops *ops,
             uint32_t cmd_off,
             uint32_t cfg_off,
             uint32_t saved_cfg,
             bool *saved_flag)
{
	if (!saved_flag || !*saved_flag) return;
	uint32_t cur_cmd = ops->camcc_rd32(ops->ctx, cmd_off);
	if (cur_cmd != 0xFFFFFFFFU) {
		ops->camcc_wr32(ops->ctx, cfg_off, saved_cfg);
		ops->camcc_wr32(ops->ctx, cmd_off, cur_cmd | BALDUR_CAM_RCGR_UPDATE);
		for (unsigned i = 0U; i < 500U; ++i) {
			uint32_t c = ops->camcc_rd32(ops->ctx, cmd_off);
			if (c != 0xFFFFFFFFU && (c & BALDUR_CAM_RCGR_UPDATE) == 0U) break;
			if (ops->udelay) ops->udelay(ops->ctx, 10U);
		}
	}
	*saved_flag = false;
}

static int
enable_titan_top_gdsc(const struct baldur_cam_clk_ops *ops,
                      struct baldur_cam_clk_state *st)
{
	uint32_t gdscr = ops->camcc_rd32(ops->ctx, BALDUR_CAMCC_TITAN_TOP_GDSCR);
	uint32_t cfg   = ops->camcc_rd32(ops->ctx, BALDUR_CAMCC_TITAN_TOP_CFG_GDSCR);
	if (gdscr == 0xFFFFFFFFU || cfg == 0xFFFFFFFFU) {
		st->last_reg = BALDUR_CAMCC_TITAN_TOP_GDSCR;
		st->last_val = gdscr;
		return -1;
	}
	if ((gdscr & BALDUR_CAM_GDSCR_SW_COLLAPSE) == 0U &&
	    (cfg & BALDUR_CAM_GDSCR_PWR_ON) != 0U) {
		return 0;
	}

	/* Program Kaanapali wait timings [27:16] and clear SW_COLLAPSE + HW_CONTROL
	 * (matching live-verified SM8850P sequence in BaldurIrisClock.c). */
	uint32_t next = (gdscr & ~(BALDUR_CAM_GDSCR_SW_COLLAPSE |
	                           BALDUR_CAM_GDSCR_HW_CONTROL |
	                           BALDUR_CAM_TITAN_GDSC_WAIT_MASK)) |
	                BALDUR_CAM_TITAN_GDSC_WAITS;
	ops->camcc_wr32(ops->ctx, BALDUR_CAMCC_TITAN_TOP_GDSCR, next);

	for (unsigned i = 0U; i < 1000U; ++i) {
		cfg = ops->camcc_rd32(ops->ctx, BALDUR_CAMCC_TITAN_TOP_CFG_GDSCR);
		if (cfg != 0xFFFFFFFFU && (cfg & BALDUR_CAM_GDSCR_PWR_ON) != 0U) {
			uint32_t cur = ops->camcc_rd32(ops->ctx, BALDUR_CAMCC_TITAN_TOP_GDSCR);
			ops->camcc_wr32(ops->ctx, BALDUR_CAMCC_TITAN_TOP_GDSCR,
			                cur | BALDUR_CAM_GDSCR_RETAIN_FF);
			st->owned_mask |= BALDUR_CAM_CLK_OWN_TITAN_GDSC;
			if (ops->udelay) ops->udelay(ops->ctx, 50U);
			return 0;
		}
		if (ops->udelay) ops->udelay(ops->ctx, 10U);
	}

	/* Roll back SW_COLLAPSE on timeout */
	ops->camcc_wr32(ops->ctx, BALDUR_CAMCC_TITAN_TOP_GDSCR, gdscr);
	st->last_reg = BALDUR_CAMCC_TITAN_TOP_CFG_GDSCR;
	st->last_val = cfg;
	return -1;
}

struct cci_clocks {
	uint32_t cmd, cfg, gate;
};

static const struct cci_clocks cci0 = {
	BALDUR_CAMCC_CCI_0_CMD_RCGR, BALDUR_CAMCC_CCI_0_CFG_RCGR, BALDUR_CAMCC_CCI_0_CBCR
};
static const struct cci_clocks cci2 = {
	BALDUR_CAMCC_CCI_2_CMD_RCGR, BALDUR_CAMCC_CCI_2_CFG_RCGR, BALDUR_CAMCC_CCI_2_CBCR
};

int
baldur_cam_clk_cci_enable(const struct baldur_cam_clk_ops *ops,
                          struct baldur_cam_clk_state *st, bool rear)
{
	if (!ops || !st || !ops->gcc_rd32 || !ops->gcc_wr32 ||
	    !ops->camcc_rd32 || !ops->camcc_wr32) {
		return BALDUR_CAM_CLK_ERR_ARG;
	}
	memset(st, 0, sizeof(*st));
	st->rear = rear;
	const struct cci_clocks *bus = rear ? &cci0 : &cci2;

	int err = BALDUR_CAM_CLK_OK;

	/* 1. GCC camera bus & XO clocks (mandatory before any CAMCC MMIO access) */
	if (enable_branch(ops, true, BALDUR_GCC_CAMERA_AHB_CBCR, BALDUR_CAM_CLK_OWN_GCC_AHB, st) != 0) {
		err = BALDUR_CAM_CLK_ERR_GCC_AHB;
		goto fail;
	}
	if (enable_branch(ops, true, BALDUR_GCC_CAMERA_XO_CBCR, BALDUR_CAM_CLK_OWN_GCC_XO, st) != 0) {
		err = BALDUR_CAM_CLK_ERR_GCC_XO;
		goto fail;
	}

	/* 2. CAMCC critical GDSC/DRV/sleep branches */
	if (enable_branch(ops, false, BALDUR_CAMCC_DRV_XO_CBCR, BALDUR_CAM_CLK_OWN_DRV_XO, st) != 0) {
		err = BALDUR_CAM_CLK_ERR_DRV_XO;
		goto fail;
	}
	if (enable_branch(ops, false, BALDUR_CAMCC_DRV_AHB_CBCR, BALDUR_CAM_CLK_OWN_DRV_AHB, st) != 0) {
		err = BALDUR_CAM_CLK_ERR_DRV_AHB;
		goto fail;
	}
	if (enable_branch(ops, false, BALDUR_CAMCC_GDSC_CBCR, BALDUR_CAM_CLK_OWN_GDSC_CBCR, st) != 0) {
		err = BALDUR_CAM_CLK_ERR_GDSC_CBCR;
		goto fail;
	}
	if (enable_branch(ops, false, BALDUR_CAMCC_SLEEP_CBCR, BALDUR_CAM_CLK_OWN_SLEEP_CBCR, st) != 0) {
		err = BALDUR_CAM_CLK_ERR_SLEEP_CBCR;
		goto fail;
	}

	/* 3. Power up TITAN_TOP_GDSC FIRST (caller holds mmcx>=NOM, mxc>=NOM, MM1).
	 *    CAM_CC_CAM_TOP_AHB_CBCR (0x2137C) resides inside TITAN_TOP_GDSC and
	 *    remains CLK_OFF (0x88000001) if enabled before the GDSC powers on. */
	if (enable_titan_top_gdsc(ops, st) != 0) {
		err = BALDUR_CAM_CLK_ERR_TITAN_GDSC;
		goto fail;
	}

	/* 4. CAMCC slow AHB RCG2 -> BI_TCXO (19.2 MHz, zero PLL) + core/top AHB branches */
	if (set_rcg2(ops, BALDUR_CAMCC_SLOW_AHB_CMD_RCGR, BALDUR_CAMCC_SLOW_AHB_CFG_RCGR, 0U,
	                &st->saved_slow_ahb_cfg, &st->saved_slow_ahb, st) != 0) {
		err = BALDUR_CAM_CLK_ERR_SLOW_AHB_RCG;
		goto fail;
	}
	if (enable_branch(ops, false, BALDUR_CAMCC_CORE_AHB_CBCR, BALDUR_CAM_CLK_OWN_CORE_AHB, st) != 0) {
		err = BALDUR_CAM_CLK_ERR_CORE_AHB;
		goto fail;
	}
	if (enable_branch(ops, false, BALDUR_CAMCC_CAM_TOP_AHB_CBCR, BALDUR_CAM_CLK_OWN_TOP_AHB, st) != 0) {
		err = BALDUR_CAM_CLK_ERR_TOP_AHB;
		goto fail;
	}

	/* 5. Only enable the selected CCI at BI_TCXO (19.2 MHz). */
	if (set_rcg2(ops, bus->cmd, bus->cfg, 0U,
	                &st->saved_cci_cfg, &st->saved_cci, st) != 0) {
		err = BALDUR_CAM_CLK_ERR_CCI_RCG;
		goto fail;
	}
	if (enable_branch(ops, false, bus->gate, BALDUR_CAM_CLK_OWN_CCI_CBCR, st) != 0) {
		err = BALDUR_CAM_CLK_ERR_CCI_CBCR;
		goto fail;
	}

	return BALDUR_CAM_CLK_OK;

fail:
	baldur_cam_clk_cci_disable(ops, st);
	return err;
}

void
baldur_cam_clk_cci_disable(const struct baldur_cam_clk_ops *ops,
                            struct baldur_cam_clk_state *st)
{
	if (!ops || !st || !ops->gcc_rd32 || !ops->gcc_wr32 ||
	    !ops->camcc_rd32 || !ops->camcc_wr32) {
		return;
	}

	const struct cci_clocks *bus = st->rear ? &cci0 : &cci2;
	if ((st->owned_mask & BALDUR_CAM_CLK_OWN_CCI_CBCR) != 0U) {
		cbcr_off(ops, false, bus->gate);
	}
	/* R164: Restore saved RCG2 configurations before collapsing CAMCC branches/GDSC. */
	restore_rcg2(ops, bus->cmd, bus->cfg,
	             st->saved_cci_cfg, &st->saved_cci);
	if ((st->owned_mask & BALDUR_CAM_CLK_OWN_TOP_AHB) != 0U) {
		cbcr_off(ops, false, BALDUR_CAMCC_CAM_TOP_AHB_CBCR);
	}
	if ((st->owned_mask & BALDUR_CAM_CLK_OWN_CORE_AHB) != 0U) {
		cbcr_off(ops, false, BALDUR_CAMCC_CORE_AHB_CBCR);
	}
	restore_rcg2(ops, BALDUR_CAMCC_SLOW_AHB_CMD_RCGR, BALDUR_CAMCC_SLOW_AHB_CFG_RCGR,
	             st->saved_slow_ahb_cfg, &st->saved_slow_ahb);
	if ((st->owned_mask & BALDUR_CAM_CLK_OWN_TITAN_GDSC) != 0U) {
		uint32_t gdscr = ops->camcc_rd32(ops->ctx, BALDUR_CAMCC_TITAN_TOP_GDSCR);
		if (gdscr != 0xFFFFFFFFU) {
			ops->camcc_wr32(ops->ctx, BALDUR_CAMCC_TITAN_TOP_GDSCR,
			                (gdscr & ~BALDUR_CAM_GDSCR_HW_CONTROL) | BALDUR_CAM_GDSCR_SW_COLLAPSE);
			for (unsigned i = 0U; i < 500U; ++i) {
				uint32_t cfg = ops->camcc_rd32(ops->ctx, BALDUR_CAMCC_TITAN_TOP_CFG_GDSCR);
				if ((cfg & BALDUR_CAM_GDSCR_PWR_ON) == 0U) break;
				if (ops->udelay) ops->udelay(ops->ctx, 10U);
			}
		}
	}
	if ((st->owned_mask & BALDUR_CAM_CLK_OWN_SLEEP_CBCR) != 0U) {
		cbcr_off(ops, false, BALDUR_CAMCC_SLEEP_CBCR);
	}
	if ((st->owned_mask & BALDUR_CAM_CLK_OWN_GDSC_CBCR) != 0U) {
		cbcr_off(ops, false, BALDUR_CAMCC_GDSC_CBCR);
	}
	if ((st->owned_mask & BALDUR_CAM_CLK_OWN_DRV_AHB) != 0U) {
		cbcr_off(ops, false, BALDUR_CAMCC_DRV_AHB_CBCR);
	}
	if ((st->owned_mask & BALDUR_CAM_CLK_OWN_DRV_XO) != 0U) {
		cbcr_off(ops, false, BALDUR_CAMCC_DRV_XO_CBCR);
	}
	if ((st->owned_mask & BALDUR_CAM_CLK_OWN_GCC_XO) != 0U) {
		cbcr_off(ops, true, BALDUR_GCC_CAMERA_XO_CBCR);
	}
	if ((st->owned_mask & BALDUR_CAM_CLK_OWN_GCC_AHB) != 0U) {
		cbcr_off(ops, true, BALDUR_GCC_CAMERA_AHB_CBCR);
	}
	st->owned_mask = 0U;
}

/* Kaanapali CAMCC PLL0 and its MAIN/EVEN/ODD outputs feed these six
 * roots. The selected CCI remains on BI_TCXO during changes and reverse teardown. */
static const struct { uint32_t cmd, cfg; } rx_roots[BALDUR_CAM_RX_ROOT_COUNT] = {
	{0x200dc, 0x105}, /* FAST_AHB */
	{0x212cc, 0x202}, /* CAMNOC_RT */
	{0x21064, 0x105}, /* CPHY_RX */
	{0x21144, 0x105}, /* IFE_LITE */
	{0x21170, 0x105}, /* IFE_LITE_CSID */
	{0x20044, 0x301}, /* CSI2PHYTIMER */
};

/* Both inputs use the same IFE Lite path. Only the PHY timer root and
 * two PHY branches depend on the input. Offsets from camcc-canoe. */
static uint32_t rx_root_cmd(unsigned i, bool rear)
{
	return rear && rx_roots[i].cmd == 0x20044U ? 0x20064U : rx_roots[i].cmd;
}

/* CAMCC branch offsets relative to 0x20000. */
static const uint16_t rx_branches[] = {
	0x136c, 0x12e4, 0x12f8, 0x116c, 0x1330, 0x119c,
	0x115c, 0x1198, 0x1188, 0x0060, 0x005c,
};
static uint32_t rx_gate(unsigned i, bool rear)
{
	const uint32_t off = 0x20000U + rx_branches[i];
	if (rear && off == 0x20060U) return 0x20080U;
	if (rear && off == 0x2005cU) return 0x2007cU;
	return off;
}

#define RX_BRANCH_COUNT (sizeof(rx_branches) / sizeof(rx_branches[0]))
#define RX_GCC_HF (1U << 10)
#define RX_BRANCH(i) (1U << (11U + (i)))
#define RX_PLL_LOCK (1U << 31)
#define RX_PLL_OUT  1U
#define RX_PLL_RESET_N 4U

static bool
rx_pll_start(const struct baldur_cam_clk_ops *o, struct baldur_cam_rx_clocks *rx)
{
	void *p = o->ctx;
	uint32_t (*rd)(void *, uint32_t) = o->camcc_rd32;
	void (*wr)(void *, uint32_t, uint32_t) = o->camcc_wr32;
	rx->pll_mode = rd(p, 0);
	rx->pll_op = rd(p, 4);
	rx->pll_l = rd(p, 0x10);
	rx->pll_alpha = rd(p, 0x14);
	rx->pll_user = rd(p, 0x18);
	rx->pll_hi = rd(p, 0x1c);
	rx->config = rd(p, 0x20);
	rx->config_hi = rd(p, 0x24);
	rx->config_hi1 = rd(p, 0x28);
	rx->lock_mode = rx->pll_mode;
	if (rx->pll_mode == UINT32_MAX || rx->pll_op == UINT32_MAX ||
	    rx->pll_user == UINT32_MAX || (rx->pll_user & (1U << 25))) return false;
	/* A running PLL may already serve other consumers. Only borrow an
	 * exact 1200/600/400 MHz configuration with all three outputs on. */
	if (rx->pll_op || (rx->pll_mode & (RX_PLL_LOCK | RX_PLL_OUT))) {
		return rx->pll_op == 1 && (rx->pll_mode & (RX_PLL_LOCK | RX_PLL_OUT)) ==
		       (RX_PLL_LOCK | RX_PLL_OUT) && (rx->pll_l & 0xffffU) == 0x3e &&
		       rx->pll_alpha == 0x8000 && (rx->pll_user & 0x3fc0fU) == 0x840f;
	}
	rx->pll_owned = true;
	wr(p, 0x04, 0U);
	wr(p, 0x10, 0x0048003e);
	wr(p, 0x14, 0x8000);
	wr(p, 0x18, 0x8408);
	wr(p, 0x1c, 2);
	wr(p, 0x20, 0x25c400e7);
	wr(p, 0x24, 0x0a8062e0);
	wr(p, 0x28, 0xf51dea20);
	wr(p, 0, rx->pll_mode | RX_PLL_RESET_N);
	if (o->udelay) o->udelay(p, 1);
	wr(p, 4, 1);
	for (unsigned i = 0; i < 200; ++i) {
		uint32_t v = rd(p, 0);
		if (v != UINT32_MAX && (v & RX_PLL_LOCK)) {
			wr(p, 0x18, 0x840f);
			wr(p, 0, v | RX_PLL_OUT);
			rx->lock_mode = rd(p, 0);
			return rx->lock_mode != UINT32_MAX && (rx->lock_mode & RX_PLL_OUT) &&
			       (rx->lock_mode & RX_PLL_LOCK);
		}
		if (o->udelay) o->udelay(p, 10);
	}
	rx->lock_mode = rd(p, 0);
	return false;
}

void
baldur_cam_rx_disable(const struct baldur_cam_clk_ops *o, struct baldur_cam_clk_state *st,
                      struct baldur_cam_rx_clocks *rx)
{
	for (unsigned i = RX_BRANCH_COUNT; i-- > 0;) {
		if (st->owned_mask & RX_BRANCH(i)) {
			cbcr_off(o, false, rx_gate(i, st->rear));
			st->owned_mask &= ~RX_BRANCH(i);
		}
	}
	for (unsigned i = BALDUR_CAM_RX_ROOT_COUNT; i-- > 0;) {
		const uint32_t cmd = rx_root_cmd(i, st->rear);
		restore_rcg2(o, cmd, cmd + 4, rx->cfg[i], &rx->saved[i]);
	}
	if (rx->pll_owned) {
		void *p = o->ctx;
		void (*wr)(void *, uint32_t, uint32_t) = o->camcc_wr32;
		wr(p, 0, rx->pll_mode | RX_PLL_RESET_N);
		wr(p, 4, 0);
		wr(p, 0, rx->pll_mode);
		wr(p, 0x10, rx->pll_l);
		wr(p, 0x14, rx->pll_alpha);
		wr(p, 0x18, rx->pll_user);
		wr(p, 0x1c, rx->pll_hi);
		wr(p, 0x20, rx->config);
		wr(p, 0x24, rx->config_hi);
		wr(p, 0x28, rx->config_hi1);
		rx->pll_owned = false;
	}
	if (st->owned_mask & RX_GCC_HF) {
		cbcr_off(o, true, BALDUR_GCC_CAMERA_HF_AXI_CBCR);
		st->owned_mask &= ~RX_GCC_HF;
	}
}

int
baldur_cam_rx_enable(const struct baldur_cam_clk_ops *o, struct baldur_cam_clk_state *st,
                     struct baldur_cam_rx_clocks *rx)
{
	int err = BALDUR_CAM_CLK_ERR_RX_GATE;
	if (!o || !st || !rx || !o->camcc_rd32 || !o->camcc_wr32 || !o->gcc_rd32 || !o->gcc_wr32)
		return BALDUR_CAM_CLK_ERR_ARG;
	memset(rx, 0, sizeof(*rx));
	if (enable_branch(o, true, BALDUR_GCC_CAMERA_HF_AXI_CBCR, RX_GCC_HF, st))
		return err;
	if (!rx_pll_start(o, rx)) {
		err = BALDUR_CAM_CLK_ERR_RX_PLL;
		st->last_reg = 0;
		st->last_val = rx->lock_mode;
		goto fail;
	}
	for (unsigned i = 0; i < BALDUR_CAM_RX_ROOT_COUNT; ++i) {
		uint32_t off = rx_root_cmd(i, st->rear);
		err = BALDUR_CAM_CLK_ERR_RX_ROOT;
		if (set_rcg2(o, off, off + 4, rx_roots[i].cfg, &rx->cfg[i], &rx->saved[i], st)) goto fail;
		uint32_t cfg = o->camcc_rd32(o->ctx, off + 4);
		if ((cfg & 0x371fU) != rx_roots[i].cfg) {
			st->last_reg = off + 4;
			st->last_val = cfg;
			goto fail;
		}
	}
	err = BALDUR_CAM_CLK_ERR_RX_GATE;
	for (unsigned i = 0; i < RX_BRANCH_COUNT; ++i) {
		if (enable_branch(o, false, rx_gate(i, st->rear), RX_BRANCH(i), st)) goto fail;
	}
	return BALDUR_CAM_CLK_OK;
fail:
	baldur_cam_rx_disable(o, st, rx);
	return err;
}
