/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Lenovo Legion Tab Y700 Gen 5 (TB323FU / baldur, SM8850P / Kaanapali)
 * Clean-room freestanding Kaanapali GCC + CAMCC TITAN_TOP_GDSC & CCI0/CCI2 Clock Driver.
 *
 * Register offsets cross-verified against upstream torvalds/linux:
 *   - drivers/clk/qcom/gcc-kaanapali.c
 *   - drivers/clk/qcom/camcc-kaanapali.c
 *
 * CCI0 and CCI2 use BI_TCXO only. An explicit receiver session also needs PLL0.
 */
#ifndef BALDUR_CAM_CLOCK_H
#define BALDUR_CAM_CLOCK_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- Verified Kaanapali GCC Camera Clocks (base 0x00100000) ---- */
#define BALDUR_GCC_CAMERA_AHB_CBCR       0x26004U /* critical branch */
#define BALDUR_GCC_CAMERA_HF_AXI_CBCR    0x26014U
#define BALDUR_GCC_CAMERA_SF_AXI_CBCR    0x26028U
#define BALDUR_GCC_CAMERA_XO_CBCR        0x2603CU /* critical branch (NOT 0x26034!) */

/* ---- Verified Kaanapali CAMCC Registers (base 0x0956D000) ---- */
#define BALDUR_CAMCC_SLOW_AHB_CMD_RCGR   0x20100U
#define BALDUR_CAMCC_SLOW_AHB_CFG_RCGR   0x20104U
#define BALDUR_CAMCC_CCI_0_CMD_RCGR      0x21250U
#define BALDUR_CAMCC_CCI_0_CFG_RCGR      0x21254U
#define BALDUR_CAMCC_CCI_0_CBCR          0x21268U
#define BALDUR_CAMCC_CCI_2_CMD_RCGR      0x21288U
#define BALDUR_CAMCC_CCI_2_CFG_RCGR      0x2128CU
#define BALDUR_CAMCC_CCI_2_CBCR          0x212A0U
#define BALDUR_CAMCC_TITAN_TOP_GDSCR     0x21334U
#define BALDUR_CAMCC_TITAN_TOP_CFG_GDSCR 0x21338U
#define BALDUR_CAMCC_CORE_AHB_CBCR       0x21348U
#define BALDUR_CAMCC_GDSC_CBCR           0x21364U /* critical */
#define BALDUR_CAMCC_SLEEP_CBCR          0x21368U /* critical */
#define BALDUR_CAMCC_CAM_TOP_AHB_CBCR    0x2137CU
#define BALDUR_CAMCC_DRV_XO_CBCR         0x21390U /* critical */
#define BALDUR_CAMCC_DRV_AHB_CBCR        0x21398U /* critical */

/* Common Qcom CBCR / RCG2 / GDSC control bits */
#define BALDUR_CAM_CBCR_ENABLE           (1U << 0)
#define BALDUR_CAM_CBCR_CLK_OFF          (1U << 31)
#define BALDUR_CAM_RCGR_UPDATE           (1U << 0)
#define BALDUR_CAM_RCGR_ROOT_OFF         (1U << 31)
#define BALDUR_CAM_GDSCR_SW_COLLAPSE     (1U << 0)
#define BALDUR_CAM_GDSCR_HW_CONTROL      (1U << 1)
#define BALDUR_CAM_GDSCR_RETAIN_FF       (1U << 11)
/* In CFG_GDSCR (gdscr + 0x04), Kaanapali GDSC PWR_ON status is BIT(16) (verified
 * on live SM8850P silicon in BaldurIrisClock.c and CFG_GDSCR=0x04070000 readback;
 * BIT(31) is only in GDSCR itself, NOT CFG_GDSCR). */
#define BALDUR_CAM_GDSCR_PWR_ON          (1U << 16)
/* Kaanapali GDSCR wait timing fields live in bits [27:16]:
 * en_few_wait=0x2 ([19:16]), en_rest_wait=0x2 ([23:20]), clk_dis_wait=0xF ([27:24]). */
#define BALDUR_CAM_TITAN_GDSC_WAITS      ((0x2U << 16) | (0x2U << 20) | (0xFU << 24))
#define BALDUR_CAM_TITAN_GDSC_WAIT_MASK  (0x0FFF0000U)

/* State ownership mask bits for exact reverse teardown */
#define BALDUR_CAM_CLK_OWN_GCC_AHB       (1U << 0)
#define BALDUR_CAM_CLK_OWN_GCC_XO        (1U << 1)
#define BALDUR_CAM_CLK_OWN_DRV_XO        (1U << 2)
#define BALDUR_CAM_CLK_OWN_DRV_AHB       (1U << 3)
#define BALDUR_CAM_CLK_OWN_GDSC_CBCR     (1U << 4)
#define BALDUR_CAM_CLK_OWN_SLEEP_CBCR    (1U << 5)
#define BALDUR_CAM_CLK_OWN_CORE_AHB      (1U << 6)
#define BALDUR_CAM_CLK_OWN_TOP_AHB       (1U << 7)
#define BALDUR_CAM_CLK_OWN_TITAN_GDSC    (1U << 8)
#define BALDUR_CAM_CLK_OWN_CCI_CBCR     (1U << 9)

enum baldur_cam_clk_err {
	BALDUR_CAM_CLK_OK              = 0,
	BALDUR_CAM_CLK_ERR_ARG         = -1,
	BALDUR_CAM_CLK_ERR_GCC_AHB     = -2,
	BALDUR_CAM_CLK_ERR_GCC_XO      = -3,
	BALDUR_CAM_CLK_ERR_DRV_XO      = -4,
	BALDUR_CAM_CLK_ERR_DRV_AHB     = -5,
	BALDUR_CAM_CLK_ERR_GDSC_CBCR   = -6,
	BALDUR_CAM_CLK_ERR_SLEEP_CBCR  = -7,
	BALDUR_CAM_CLK_ERR_SLOW_AHB_RCG = -8,
	BALDUR_CAM_CLK_ERR_CORE_AHB    = -9,
	BALDUR_CAM_CLK_ERR_TOP_AHB     = -10,
	BALDUR_CAM_CLK_ERR_TITAN_GDSC  = -11,
	BALDUR_CAM_CLK_ERR_CCI_RCG    = -12,
	BALDUR_CAM_CLK_ERR_CCI_CBCR   = -13,
	BALDUR_CAM_CLK_ERR_RX_PLL      = -14,
	BALDUR_CAM_CLK_ERR_RX_ROOT     = -15,
	BALDUR_CAM_CLK_ERR_RX_GATE     = -16,
};

struct baldur_cam_clk_ops {
	void *ctx;
	uint32_t (*gcc_rd32)(void *ctx, uint32_t off);
	void     (*gcc_wr32)(void *ctx, uint32_t off, uint32_t val);
	uint32_t (*camcc_rd32)(void *ctx, uint32_t off);
	void     (*camcc_wr32)(void *ctx, uint32_t off, uint32_t val);
	void     (*udelay)(void *ctx, uint32_t us);
};

struct baldur_cam_clk_state {
	uint32_t owned_mask;
	uint32_t saved_slow_ahb_cfg;
	uint32_t saved_cci_cfg;
	uint32_t last_reg;
	uint32_t last_val;
	bool     saved_slow_ahb;
	bool     saved_cci;
	bool     rear;
};

/* Enable GCC camera clocks, CAMCC TITAN_TOP_GDSC, and rear CCI0 or front CCI2 at BI_TCXO (19.2 MHz).
 * On any timeout, automatically rolls back only newly-enabled resources. */
int baldur_cam_clk_cci_enable(const struct baldur_cam_clk_ops *ops,
                              struct baldur_cam_clk_state *st, bool rear);

/* Cleanly disable all clocks/GDSC acquired in `st` in strict reverse order. */
void baldur_cam_clk_cci_disable(const struct baldur_cam_clk_ops *ops,
                                 struct baldur_cam_clk_state *st);

/* Receiver uses the PHY belonging to the active CCI session. */
#define BALDUR_CAM_RX_ROOT_COUNT  6U
struct baldur_cam_rx_clocks {
	uint32_t pll_mode, pll_op, pll_l, pll_alpha, pll_user, pll_hi;
	uint32_t config, config_hi, config_hi1, lock_mode;
	uint32_t cfg[BALDUR_CAM_RX_ROOT_COUNT];
	bool saved[BALDUR_CAM_RX_ROOT_COUNT], pll_owned;
};

int baldur_cam_rx_enable(const struct baldur_cam_clk_ops *ops,
                         struct baldur_cam_clk_state *st, struct baldur_cam_rx_clocks *rx);
void baldur_cam_rx_disable(const struct baldur_cam_clk_ops *ops,
                           struct baldur_cam_clk_state *st, struct baldur_cam_rx_clocks *rx);

#ifdef __cplusplus
}
#endif

#endif /* BALDUR_CAM_CLOCK_H */
