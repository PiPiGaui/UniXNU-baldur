/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * SM8850P (Kaanapali / TB323FU) Dual-DSI v2.10 LP DCS Hardware Standby &
 * DISP_CC Branch Clock Gating pure freestanding C11 protocol helpers.
 *
 * All offsets verified against torvalds/linux @ c03c1a14507d:
 *   - drivers/clk/qcom/dispcc-kaanapali.c
 *   - drivers/gpu/drm/msm/dsi/{dsi_cfg.c,dsi_host.c} & registers/display/dsi.xml
 *   - tb323fu-linux patches 0020 (NT36523 delays), 0065 (no 30/60 Hz off/on),
 *     0097 (slave INTF2 before master INTF1), 0247 (TDDI shared reset).
 */
#ifndef BALDUR_DISPLAY_STANDBY_PROTO_H
#define BALDUR_DISPLAY_STANDBY_PROTO_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- SM8850P (Kaanapali) DISP_CC (0x09BA2000) exact register offsets ---- */
#define BALDUR_DISPCC_PCLK0_CBCR          0x8004U /* #0  DSI-private */
#define BALDUR_DISPCC_PCLK1_CBCR          0x8008U /* #1  DSI-private */
#define BALDUR_DISPCC_MDP_CBCR            0x8010U /* AON (clk_branch2_aon_ops) - NEVER GATE */
#define BALDUR_DISPCC_MDP_LUT_CBCR        0x8020U /* #12 Shared DPU (skip when DP active) */
#define BALDUR_DISPCC_MDP_SS_IP_CBCR      0x8030U /* KEEP ON */
#define BALDUR_DISPCC_VSYNC_CBCR          0x8040U /* #11 Shared DPU (skip when DP active) */
#define BALDUR_DISPCC_BYTE0_CBCR          0x8044U /* #4  DSI-private */
#define BALDUR_DISPCC_BYTE0_INTF_CBCR     0x8048U /* #2  DSI-private (gate before BYTE0) */
#define BALDUR_DISPCC_BYTE1_CBCR          0x804CU /* #5  DSI-private */
#define BALDUR_DISPCC_BYTE1_INTF_CBCR     0x8050U /* #3  DSI-private (gate before BYTE1) */
#define BALDUR_DISPCC_ESC0_CBCR           0x8054U /* #6  DSI-private */
#define BALDUR_DISPCC_ESC1_CBCR           0x8058U /* #7  DSI-private */
#define BALDUR_DISPCC_DP0_LINK_CBCR       0x805CU /* External DP0 */
#define BALDUR_DISPCC_DP0_AUX_CBCR        0x8074U /* External DP0 */
#define BALDUR_DISPCC_AHB_SWI_CBCR        0x80C0U /* KEEP ON */
#define BALDUR_DISPCC_AHB_CBCR            0x80C4U /* KEEP ON */
#define BALDUR_DISPCC_OSC_CBCR            0x80C8U /* #10 DSI-private */
#define BALDUR_DISPCC_ESYNC0_CBCR         0x80CCU /* #8  DSI-private */
#define BALDUR_DISPCC_ESYNC1_CBCR         0x80D0U /* #9  DSI-private */
#define BALDUR_DISPCC_MDSS_GDSC           0x9000U /* KEEP ON */
#define BALDUR_DISPCC_INT2_GDSC           0xB000U /* KEEP ON */
#define BALDUR_DISPCC_NON_GDSC_AHB_CBCR   0xC004U /* KEEP ON */
#define BALDUR_DISPCC_RSCC_VSYNC_CBCR     0xC008U /* CRITICAL - NEVER TOUCH */
#define BALDUR_DISPCC_RSCC_AHB_CBCR       0xC00CU /* CRITICAL - NEVER TOUCH */
#define BALDUR_DISPCC_XO_CBCR             0xE05CU /* CRITICAL - NEVER TOUCH */
#define BALDUR_DISPCC_SLEEP_CBCR          0xE064U /* CRITICAL - NEVER TOUCH */
#define BALDUR_DISPCC_MISC_CMD            0xF000U /* BIT(4) = MDP HW clock gating */
#define BALDUR_DISPCC_MISC_MDP_HW_CG      (1U << 4)

#define BALDUR_DISPCC_CBCR_ENABLE         (1U << 0)
#define BALDUR_DISPCC_CBCR_CLK_OFF        (1U << 31)

#define BALDUR_DISP_STANDBY_GATE_COUNT    13U
#define BALDUR_DISP_STANDBY_DSI_ONLY_CNT  11U

struct baldur_disp_cbcr_spec {
	uint32_t offset;
	const char *name;
	bool shared_with_dp;
};

static const struct baldur_disp_cbcr_spec baldur_disp_standby_cbcrs[BALDUR_DISP_STANDBY_GATE_COUNT] = {
	{ BALDUR_DISPCC_PCLK0_CBCR,      "pclk0",      false }, /* #0  */
	{ BALDUR_DISPCC_PCLK1_CBCR,      "pclk1",      false }, /* #1  */
	{ BALDUR_DISPCC_BYTE0_INTF_CBCR, "byte0_intf", false }, /* #2  */
	{ BALDUR_DISPCC_BYTE1_INTF_CBCR, "byte1_intf", false }, /* #3  */
	{ BALDUR_DISPCC_BYTE0_CBCR,      "byte0",      false }, /* #4  */
	{ BALDUR_DISPCC_BYTE1_CBCR,      "byte1",      false }, /* #5  */
	{ BALDUR_DISPCC_ESC0_CBCR,       "esc0",       false }, /* #6  */
	{ BALDUR_DISPCC_ESC1_CBCR,       "esc1",       false }, /* #7  */
	{ BALDUR_DISPCC_ESYNC0_CBCR,     "esync0",     false }, /* #8  */
	{ BALDUR_DISPCC_ESYNC1_CBCR,     "esync1",     false }, /* #9  */
	{ BALDUR_DISPCC_OSC_CBCR,        "osc",        false }, /* #10 */
	{ BALDUR_DISPCC_VSYNC_CBCR,      "vsync",      true  }, /* #11 */
	{ BALDUR_DISPCC_MDP_LUT_CBCR,    "mdp_lut",    true  }, /* #12 */
};

/* ---- DSI 6G v2.10 (0x200A0000) physical MMIO offsets (+4 shift included) ---- */
#define BALDUR_DSI_V210_CTRL              0x004U
#define BALDUR_DSI_V210_STATUS0           0x008U
#define BALDUR_DSI_V210_FIFO_STATUS       0x00CU
#define BALDUR_DSI_V210_VID_CFG0          0x010U
#define BALDUR_DSI_V210_CMD_DMA_CTRL      0x03CU
#define BALDUR_DSI_V210_DMA_BASE          0x048U
#define BALDUR_DSI_V210_DMA_LEN           0x04CU
#define BALDUR_DSI_V210_DMA_FIFO_CTRL     0x050U
#define BALDUR_DSI_V210_TRIG_CTRL         0x084U
#define BALDUR_DSI_V210_TRIG_DMA          0x090U
#define BALDUR_DSI_V210_LANE_STATUS       0x0A8U
#define BALDUR_DSI_V210_LANE_CTRL         0x0ACU
#define BALDUR_DSI_V210_INTR_CTRL         0x110U
#define BALDUR_DSI_V210_SOFT_RESET        0x118U
#define BALDUR_DSI_V210_CLK_CTRL          0x11CU
#define BALDUR_DSI_V210_CLK_STATUS        0x120U
#define BALDUR_DSI_V210_TPG_CTRL          0x15CU
#define BALDUR_DSI_V210_TPG_DMA_DATA      0x17CU
#define BALDUR_DSI_TPG_SHORT_FIFO         ((3U << 16) | 6U)
#define BALDUR_DSI_V210_DMA_FIFO_RESET    0x1ECU
#define BALDUR_DSI_V210_CMD_CFG           0x390U
#define BALDUR_DSI_CLK_FORCE_ON           0x00200B3FU
#define BALDUR_DSI_FIFO_ERRORS_W1C        0xCCCC0480U
#define BALDUR_DSI_WAKE_STATUS_BAD        ((1U << 31) | (1U << 13))

#define BALDUR_DSI_CTRL_ENABLE            (1U << 0)
#define BALDUR_DSI_CTRL_VID_EN            (1U << 1)
#define BALDUR_DSI_CTRL_CMD_EN            (1U << 2)
#define BALDUR_DSI_STATUS_CMD_BUSY        (1U << 0)
#define BALDUR_DSI_STATUS_DMA_BUSY        (1U << 1)
#define BALDUR_DSI_STATUS_VID_BUSY        (1U << 3)
#define BALDUR_DSI_DMA_LOW_POWER          (1U << 26)
#define BALDUR_DSI_DMA_EMBEDDED           (1U << 28)
#define BALDUR_DSI_DMA_BROADCAST          (1U << 31)
#define BALDUR_DSI_DMA_FIFO_NO_WATERMARKS ((1U << 20) | (1U << 16))
#define BALDUR_DSI_TRIG_DMA_MASK          0x7U
#define BALDUR_DSI_TRIG_DMA_SW            0x4U
#define BALDUR_DSI_INTR_CMD_DMA_DONE      (1U << 0)
#define BALDUR_DSI_INTR_VIDEO_DONE        (1U << 16)
#define BALDUR_DSI_INTR_ENABLE_MASK       0x02220202U
#define BALDUR_DSI_CLK_STATUS_PLL_UNLOCK  (1U << 16)

/* ---- Verified DSI CMD DMA physical address (VM16K-aligned, disjoint from Audio 0xD0000000..0xD001FFFF) ---- */
#define BALDUR_DSI_CMD_DMA_PA_DEFAULT     0xD0070000ULL
#define BALDUR_DSI_CMD_DMA_PA_FALLBACK    0xFDEF0000ULL
#define BALDUR_DSI_CMD_DMA_MAP_SIZE       0x00004000ULL

/* ---- CSOT NT36523 exact panel delays (tb323fu-linux patch 0020) ---- */
#define BALDUR_PANEL_DELAY_OFF_28_MS      50U
#define BALDUR_PANEL_DELAY_OFF_10_MS      120U
#define BALDUR_PANEL_DELAY_ON_11_MS       120U
#define BALDUR_PANEL_DELAY_ON_29_MS       40U
#define BALDUR_DISP_STANDBY_MAX_FAULTS    3U

enum baldur_disp_standby_mode {
	BALDUR_DISP_STANDBY_OFF     = 0, /* Fallback to R171 30 Hz DFPS */
	BALDUR_DISP_STANDBY_AUDIT   = 1, /* Stage 1B extended read-only audit + 30 Hz DFPS */
	BALDUR_DISP_STANDBY_DCS     = 2, /* Stage 1C LP DCS 0x28/0x10 + INTF2->1/DSI stop & reset */
	BALDUR_DISP_STANDBY_DCS_CLK = 3, /* Stage 1D Stage 1C + DISP_CC leaf branch clock gating */
};

enum baldur_disp_standby_fsm {
	BALDUR_DISP_FSM_AWAKE    = 0,
	BALDUR_DISP_FSM_SLEEPING = 1,
	BALDUR_DISP_FSM_ASLEEP   = 2,
	BALDUR_DISP_FSM_WAKING   = 3,
	BALDUR_DISP_FSM_FAULTED  = 4,
};

static inline uint32_t
baldur_dsi_pack_dcs_short(uint8_t vc, uint8_t cmd, bool has_param, uint8_t param, bool last)
{
	const uint32_t dtype = ((uint32_t)(vc & 3U) << 6) | (has_param ? 0x15U : 0x05U);
	const uint32_t b0 = (uint32_t)cmd;
	const uint32_t b1 = has_param ? (uint32_t)param : 0U;
	const uint32_t b3 = last ? 0x80U : 0U;
	return b0 | (b1 << 8) | (dtype << 16) | (b3 << 24);
}

/* A four-byte MIPI packet carries its own header. DSI_CMD_MODE_DMA_CTRL
 * bit 28 selects embedded packets, independently of the DMA source.
 * Clear broadcast, master, WC_SEL and packet type for per-link LP DCS. */
static inline uint32_t
baldur_dsi_short_dma_ctrl(uint32_t saved)
{
	return (saved & ~(BALDUR_DSI_DMA_BROADCAST | (1U << 30) | (1U << 29) | (1U << 24))) |
	       BALDUR_DSI_DMA_EMBEDDED | BALDUR_DSI_DMA_LOW_POWER;
}

static inline bool
baldur_disp_cbcr_running(uint32_t v)
{
	return (v & (BALDUR_DISPCC_CBCR_CLK_OFF | BALDUR_DISPCC_CBCR_ENABLE)) == BALDUR_DISPCC_CBCR_ENABLE;
}

static inline bool
baldur_disp_cbcr_halted(uint32_t v)
{
	return (v & BALDUR_DISPCC_CBCR_CLK_OFF) != 0U;
}

static inline bool
baldur_disp_cbcr_is_forbidden(uint32_t off)
{
	switch (off) {
	case BALDUR_DISPCC_MDP_CBCR:
	case BALDUR_DISPCC_MDP_SS_IP_CBCR:
	case BALDUR_DISPCC_AHB_SWI_CBCR:
	case BALDUR_DISPCC_AHB_CBCR:
	case BALDUR_DISPCC_MDSS_GDSC:
	case BALDUR_DISPCC_INT2_GDSC:
	case BALDUR_DISPCC_NON_GDSC_AHB_CBCR:
	case BALDUR_DISPCC_RSCC_VSYNC_CBCR:
	case BALDUR_DISPCC_RSCC_AHB_CBCR:
	case BALDUR_DISPCC_XO_CBCR:
	case BALDUR_DISPCC_SLEEP_CBCR:
		return true;
	default:
		return false;
	}
}

/* Compute exact bitmask of Kaanapali DISP_CC branches to gate from captured baseline.
 * Never gates branches that were not running at baseline; never gates shared DPU
 * branches (#11 VSYNC, #12 MDP_LUT) while external DP0 is active. */
static inline uint32_t
baldur_disp_standby_gate_mask(const uint32_t baseline_cbcr[BALDUR_DISP_STANDBY_GATE_COUNT], bool dp_active)
{
	uint32_t mask = 0U;
	for (uint32_t i = 0; i < BALDUR_DISP_STANDBY_GATE_COUNT; ++i) {
		if (baldur_disp_cbcr_is_forbidden(baldur_disp_standby_cbcrs[i].offset)) continue;
		if (dp_active && baldur_disp_standby_cbcrs[i].shared_with_dp) continue;
		if (baldur_disp_cbcr_running(baseline_cbcr[i])) {
			mask |= (1U << i);
		}
	}
	return mask;
}

/* tb323fu-linux patch 0065: NT36523 flickers if powered off/on at 30 or 60 Hz.
 * Returns 120 when a pre-sleep switch to 120 Hz is required, or 0 if safe as-is. */
static inline uint32_t
baldur_disp_standby_pre_sleep_hz(uint32_t mode, uint32_t live_hz)
{
	if (mode >= (uint32_t)BALDUR_DISP_STANDBY_DCS && live_hz > 0U && live_hz < 120U) {
		return 120U;
	}
	return 0U;
}

/* Seed on the first live frame. Require two complete, consecutive periods on
 * BOTH interfaces. A skipped poll or a counter reset cannot count as two. */
struct baldur_disp_wake_frames {
	uint32_t left, right, clean;
	bool valid;
};

static inline bool
baldur_disp_wake_sample(struct baldur_disp_wake_frames *w, uint32_t left, uint32_t right,
                        bool both_enabled, uint32_t status, uint32_t fifo, uint32_t underrun)
{
	if (!both_enabled || (status & BALDUR_DSI_WAKE_STATUS_BAD) ||
	    (fifo & BALDUR_DSI_FIFO_ERRORS_W1C) || underrun) {
		w->valid = false;
		w->clean = 0U;
		return false;
	}
	const uint32_t dl = left - w->left, dr = right - w->right;
	if (!w->valid || dl > 1U || dr > 1U) {
		w->valid = true;
		w->clean = 0U;
	} else if (!dl || !dr) {
		return false;
	} else {
		++w->clean;
	}
	w->left = left;
	w->right = right;
	return w->clean >= 2U;
}

/* tb323fu-linux patch 0097: bonded dual-DSI MUST stop and start slave INTF2 before master INTF1. */
static inline void
baldur_disp_standby_intf_order(uint32_t out_mdss_offsets[2])
{
	out_mdss_offsets[0] = 0x00190000U; /* INTF_2 (DSI1 slave) FIRST */
	out_mdss_offsets[1] = 0x0018F000U; /* INTF_1 (DSI0 master) SECOND */
}

#ifdef __cplusplus
}
#endif

#endif /* BALDUR_DISPLAY_STANDBY_PROTO_H */
