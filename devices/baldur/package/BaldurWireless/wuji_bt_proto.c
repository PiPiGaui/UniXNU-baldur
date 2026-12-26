/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Lenovo Legion Y700 Wuji (TB324ZC / SM8850 qcom,canoe v2) WCN7860 Peach/Brahma
 * Bluetooth pure freestanding C11 helpers.
 */
#include "wuji_bt_proto.h"
#include <string.h>

/* ---- Pure WCN7860 Shared Power Refcount State Machine (declared in wuji_wcn_power.h) ---- */

int
wuji_wcn_pwr_plan_get(const struct wuji_wcn_pwr_state *st,
                      unsigned radio,
                      struct wuji_wcn_pwr_ops *ops_out)
{
	if (!st || !ops_out || radio > WUJI_WCN_BT) {
		return -22; /* -EINVAL */
	}
	memset(ops_out, 0, sizeof(*ops_out));

	const uint32_t bit = 1U << radio;
	if ((st->owners & bit) != 0U) {
		ops_out->noop = true;
		return 0;
	}

	if (st->owners == 0U && !st->shared_on) {
		ops_out->enable_shared = true;
	}
	if (radio == WUJI_WCN_WLAN) {
		if (!st->wlan_rail_on) {
			ops_out->enable_wlan_ant = true;
		}
		/* Critical coexistence invariant: ONLY hold BT_EN LOW when BT is NOT an owner! */
		if ((st->owners & WUJI_WCN_OWNER_BT) == 0U) {
			ops_out->hold_bt_en_low = true;
		}
	} else {
		if (!st->bt_rail_on) {
			ops_out->enable_bt_ant = true;
		}
	}
	return 0;
}

void
wuji_wcn_pwr_finish_get(struct wuji_wcn_pwr_state *st,
                        unsigned radio,
                        const struct wuji_wcn_pwr_ops *ops,
                        bool ok,
                        struct wuji_wcn_pwr_ops *rollback_out)
{
	if (rollback_out) {
		memset(rollback_out, 0, sizeof(*rollback_out));
		rollback_out->noop = true;
	}
	if (!st || !ops || ops->noop || radio > WUJI_WCN_BT) {
		return;
	}
	const uint32_t bit = 1U << radio;
	if (ok) {
		if (ops->enable_shared)   st->shared_on    = true;
		if (ops->enable_wlan_ant) st->wlan_rail_on = true;
		if (ops->enable_bt_ant)   st->bt_rail_on   = true;
		st->owners |= bit;
		return;
	}
	/* Failure rollback: undo only resources newly requested by this failed get() */
	if (rollback_out) {
		rollback_out->noop = false;
		if (ops->enable_wlan_ant) rollback_out->disable_wlan_ant = true;
		if (ops->enable_bt_ant)   rollback_out->disable_bt_ant   = true;
		if (ops->enable_shared && st->owners == 0U) {
			rollback_out->disable_shared = true;
		}
		if (!rollback_out->disable_wlan_ant &&
		    !rollback_out->disable_bt_ant &&
		    !rollback_out->disable_shared) {
			rollback_out->noop = true;
		}
	}
}

int
wuji_wcn_pwr_plan_put(const struct wuji_wcn_pwr_state *st,
                      unsigned radio,
                      struct wuji_wcn_pwr_ops *ops_out)
{
	if (!st || !ops_out || radio > WUJI_WCN_BT) {
		return -22; /* -EINVAL */
	}
	memset(ops_out, 0, sizeof(*ops_out));

	const uint32_t bit = 1U << radio;
	if ((st->owners & bit) == 0U) {
		ops_out->noop = true;
		return 0;
	}

	if (radio == WUJI_WCN_WLAN && st->wlan_rail_on) {
		ops_out->disable_wlan_ant = true;
	} else if (radio == WUJI_WCN_BT && st->bt_rail_on) {
		ops_out->disable_bt_ant = true;
	}

	/* Drop the 6 shared WCN rails ONLY when the last active radio releases */
	if ((st->owners & ~bit) == 0U && st->shared_on) {
		ops_out->disable_shared = true;
	}
	return 0;
}

void
wuji_wcn_pwr_finish_put(struct wuji_wcn_pwr_state *st,
                        unsigned radio,
                        const struct wuji_wcn_pwr_ops *ops,
                        bool ok)
{
	if (!st || !ops || ops->noop || radio > WUJI_WCN_BT || !ok) {
		return;
	}
	const uint32_t bit = 1U << radio;
	st->owners &= ~bit;
	if (ops->disable_wlan_ant) st->wlan_rail_on = false;
	if (ops->disable_bt_ant)   st->bt_rail_on   = false;
	if (ops->disable_shared)   st->shared_on    = false;
}

/* ---- SM8850 QUP3 SE5 Dual-Mode Clock Planner (Hardware DFS vs Direct RCG2) ---- */

bool
wuji_bt_select_dfs_slot(const uint32_t dfs_hz[WUJI_GCC_DFS_SLOTS],
                        uint32_t baud,
                        uint32_t oversampling,
                        struct wuji_bt_clk_plan *out)
{
	if (!dfs_hz || !out || baud == 0U || (oversampling != 16U && oversampling != 32U)) {
		return false;
	}
	memset(out, 0, sizeof(*out));

	const uint64_t target = (uint64_t)baud * (uint64_t)oversampling;
	bool     found      = false;
	uint64_t best_diff  = UINT64_MAX;
	uint8_t  best_slot  = 0U;
	uint16_t best_div   = 0U;
	uint32_t best_se_hz = 0U;
	uint32_t best_act   = 0U;

	for (uint8_t k = 0U; k < WUJI_GCC_DFS_SLOTS; ++k) {
		uint32_t se = dfs_hz[k];
		if (se == 0U) {
			continue;
		}
		uint64_t div = ((uint64_t)se + target / 2ULL) / target;
		if (div == 0ULL || div > 4095ULL) {
			continue;
		}
		uint64_t actual = (uint64_t)se / div;
		uint64_t diff   = (actual > target) ? (actual - target) : (target - actual);
		/* Enforce exact qbt_geni_set_rate() <= 1% error bound */
		if (diff * 100ULL > target) {
			continue;
		}
		/* Prefer strictly smaller frequency error; on tie, prefer smaller SE clock (lower power) */
		if (!found || diff < best_diff || (diff == best_diff && se < best_se_hz)) {
			found      = true;
			best_diff  = diff;
			best_slot  = k;
			best_div   = (uint16_t)div;
			best_se_hz = se;
			best_act   = (uint32_t)(actual / oversampling);
		}
	}

	if (!found) {
		return false;
	}
	out->ok          = true;
	out->use_dfs     = true;
	out->dfs_slot    = best_slot;
	out->geni_div    = best_div;
	out->target_baud = baud;
	out->actual_baud = best_act;
	out->se_hz       = best_se_hz;
	return true;
}

struct wuji_rcg2_row {
	uint32_t baud;
	uint32_t se_hz;
	uint8_t  src_cfg;  /* gcc_parent_map_0: 0=19.2M, 1=600M, 6=300M (gpll0_out_even) */
	uint8_t  hid_div;  /* 1 = bypass */
	uint16_t m;
	uint16_t n;
};

/* Verified against stock SM8850 gcc-canoe.ko ftbl_gcc_qupv3_wrap3_s5_clk_src
 * (vdd_cx rate_max: LOW_SVS=60 MHz, SVS=75 MHz, SVS_L1=128 MHz; keep <=60 MHz for 115.2k..3.2M!). */
static const struct wuji_rcg2_row kWujiQup3Se5Ftbl[] = {
	{  115200U,   7372800U, 6U, 1U, 384U, 15625U }, /* 300M * 384 / 15625 = 7.3728 MHz (div=4, LOW_SVS) */
	{ 2000000U,  32000000U, 6U, 1U,   8U,    75U }, /* 300M * 8 / 75 = 32.0 MHz (div=1, LOW_SVS) */
	{ 3000000U,  48000000U, 6U, 1U,   4U,    25U }, /* 300M * 4 / 25 = 48.0 MHz (div=1, LOW_SVS) */
	{ 3200000U,  51200000U, 6U, 1U,  64U,   375U }, /* 300M * 64 / 375 = 51.2 MHz (div=1, LOW_SVS) */
	{ 4000000U,  64000000U, 6U, 1U,  16U,    75U }, /* 300M * 16 / 75 = 64.0 MHz (div=1, SVS) */
};

bool
wuji_bt_plan_direct_rcg2(uint32_t baud,
                         uint32_t oversampling,
                         struct wuji_bt_clk_plan *out)
{
	if (!out || baud == 0U || (oversampling != 16U && oversampling != 32U)) {
		return false;
	}
	memset(out, 0, sizeof(*out));

	const struct wuji_rcg2_row *hit = NULL;
	for (size_t i = 0U; i < sizeof(kWujiQup3Se5Ftbl) / sizeof(kWujiQup3Se5Ftbl[0]); ++i) {
		if (kWujiQup3Se5Ftbl[i].baud == baud) {
			hit = &kWujiQup3Se5Ftbl[i];
			break;
		}
	}
	if (!hit) {
		return false;
	}

	const uint64_t target = (uint64_t)baud * (uint64_t)oversampling;
	const uint64_t div    = ((uint64_t)hit->se_hz + target / 2ULL) / target;
	if (div == 0ULL || div > 4095ULL) {
		return false;
	}
	const uint64_t actual = (uint64_t)hit->se_hz / div;
	const uint64_t diff   = (actual > target) ? (actual - target) : (target - actual);
	if (diff * 100ULL > target) {
		return false;
	}

	uint32_t mode = (hit->n != 0U) ? 2U : 0U; /* Dual-edge MND when N != 0 */
	uint32_t cfg  = (mode << 12) | (((uint32_t)hit->src_cfg & 0x7U) << 8) | ((uint32_t)hit->hid_div & 0x1FU);
	uint32_t mreg = (uint32_t)hit->m & 0xFFFFU;
	uint32_t nreg = (hit->n != 0U) ? ((~(uint32_t)(hit->n - hit->m)) & 0xFFFFU) : 0U;
	uint32_t dreg = (hit->n != 0U) ? ((~(uint32_t)hit->n) & 0xFFFFU) : 0U;

	out->ok          = true;
	out->use_dfs     = false;
	out->dfs_slot    = 0U;
	out->geni_div    = (uint16_t)div;
	out->target_baud = baud;
	out->actual_baud = (uint32_t)(actual / oversampling);
	out->se_hz       = hit->se_hz;
	out->cfg_rcgr    = cfg;
	out->m_reg       = mreg;
	out->n_reg       = nreg;
	out->d_reg       = dreg;
	return true;
}

/* ---- TLMM Pin Config & Deterministic MAC Derivation ---- */

uint32_t
wuji_bt_tlmm_uart_cfg(uint32_t pin, uint32_t old_cfg, bool active)
{
	uint32_t pull = 0U;
	if (pin == WUJI_BT_GPIO_CTS || pin == WUJI_BT_GPIO_RTS) {
		pull = 1U;      /* CTS (24) & RTS (25): pull-down (matches Sheng BluetoothProbe) */
	} else if (pin == WUJI_BT_GPIO_TX || pin == WUJI_BT_GPIO_RX) {
		pull = 3U;      /* TX (26) & RX (27): pull-up (matches Sheng BluetoothProbe) */
	}
	uint32_t func = active ? 1U : 0U; /* func 1 = qup3_se5_l0..l3 */
	return wuji_tlmm_build_func_cfg(old_cfg, func, pull, 0U /* 2 mA */);
}

bool
wuji_bt_derive_mac(const uint8_t *seed, size_t seed_len, uint8_t mac_out[6])
{
	if (!seed || seed_len < 8U || !mac_out) {
		return false;
	}
	bool nonzero = false;
	for (size_t i = 0U; i < seed_len; ++i) {
		if (seed[i] != 0U) {
			nonzero = true;
			break;
		}
	}
	if (!nonzero) {
		return false;
	}

	static const char kDomain[] = "unixnu-bluetooth";
	uint64_t hash = 0xCBF29CE484222325ULL;
	for (size_t i = 0U; i < sizeof(kDomain) - 1U; ++i) {
		hash = (hash ^ (uint8_t)kDomain[i]) * 0x100000001B3ULL;
	}
	for (size_t i = 0U; i < seed_len; ++i) {
		hash = (hash ^ seed[i]) * 0x100000001B3ULL;
	}
	for (unsigned i = 0U; i < 6U; ++i) {
		mac_out[i] = (uint8_t)(hash >> (i * 8U));
	}
	/* Locally-administered unicast MAC: clear multicast bit 0, set local bit 1 */
	mac_out[0] = (uint8_t)((mac_out[0] & 0xFEU) | 0x02U);
	return true;
}

/* ---- Raw Stage 1 EDL Version / Board-ID Packet Builders & Parsers ---- */

static uint16_t
rd_le16(const uint8_t *p)
{
	return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t
rd_le32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
	       ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

size_t
wuji_bt_build_edl_ver_req(uint8_t out[8])
{
	if (!out) return 0U;
	out[0] = 0x01U; /* H4 Command */
	out[1] = 0x00U; /* Opcode 0xFC00 low */
	out[2] = 0xFCU; /* Opcode 0xFC00 high */
	out[3] = 0x01U; /* Parameter length */
	out[4] = 0x19U; /* EDL_PATCH_VER_REQ_CMD */
	return 5U;
}

size_t
wuji_bt_build_edl_boardid_req(uint8_t out[8])
{
	if (!out) return 0U;
	out[0] = 0x01U; /* H4 Command */
	out[1] = 0x00U; /* Opcode 0xFC00 low */
	out[2] = 0xFCU; /* Opcode 0xFC00 high */
	out[3] = 0x01U; /* Parameter length */
	out[4] = 0x23U; /* EDL_GET_BOARD_ID */
	return 5U;
}

bool
wuji_bt_parse_edl_ver_rsp(const uint8_t *buf, size_t len, struct wuji_bt_edl_version *out)
{
	if (!buf || !out || len < 14U) {
		return false;
	}
	memset(out, 0, sizeof(*out));

	/* Scan H4 stream for either:
	 *   (a) Vendor-specific event: [04] FF <plen>=0x0E 00 02 <prod:4> <patch:2> <rom:2> <soc:4>
	 *   (b) Command Complete:      [04] 0E <plen> <ncmd> 00 FC <status> <ev_type=0x02?> <prod:4> <patch:2> <rom:2> <soc:4>
	 */
	for (size_t i = 0U; i + 2U < len; ++i) {
		/* Check Vendor Specific Event (0xFF) carrying EDL_APPVER_EVT_ID (0x02) */
		if (buf[i] == 0xFFU && i + 2U < len) {
			uint8_t plen = buf[i + 1U];
			if (plen >= 14U && i + 2U + plen <= len &&
			    buf[i + 2U] == 0x00U && buf[i + 3U] == 0x02U) {
				const uint8_t *p = buf + i + 4U;
				out->valid      = true;
				out->status     = 0U;
				out->product_id = rd_le32(p + 0U);
				out->patch_ver  = rd_le16(p + 4U);
				out->rom_ver    = rd_le16(p + 6U);
				out->soc_id     = rd_le32(p + 8U);
				uint8_t rom_maj = (uint8_t)((out->rom_ver >> 8) & 0x0FU);
				uint8_t rom_min = (uint8_t)(out->rom_ver & 0x0FU);
				out->rom_ver_byte = (uint8_t)((rom_maj << 4) | rom_min);
				return true;
			}
		}
		/* Check Command Complete (0x0E) for opcode 0xFC00 */
		if (buf[i] == 0x0EU && i + 6U < len) {
			uint8_t plen = buf[i + 1U];
			if (plen >= 16U && i + 2U + plen <= len &&
			    buf[i + 3U] == 0x00U && buf[i + 4U] == 0xFCU) {
				uint8_t status = buf[i + 5U];
				/* Some QCA ROMs emit [status][0x02][ver:12] (plen>=17), others [status][ver:12] (plen==16) */
				size_t off = (plen >= 17U && buf[i + 6U] == 0x02U) ? 7U : 6U;
				if (i + off + 12U <= i + 2U + plen) {
					const uint8_t *p = buf + i + off;
					out->valid      = (status == 0U);
					out->status     = status;
					out->product_id = rd_le32(p + 0U);
					out->patch_ver  = rd_le16(p + 4U);
					out->rom_ver    = rd_le16(p + 6U);
					out->soc_id     = rd_le32(p + 8U);
					uint8_t rom_maj = (uint8_t)((out->rom_ver >> 8) & 0x0FU);
					uint8_t rom_min = (uint8_t)(out->rom_ver & 0x0FU);
					out->rom_ver_byte = (uint8_t)((rom_maj << 4) | rom_min);
					return out->valid;
				}
			}
		}
	}
	return false;
}

bool
wuji_bt_parse_edl_boardid_rsp(const uint8_t *buf, size_t len, uint16_t *board_id_out)
{
	if (!buf || !board_id_out || len < 7U) {
		return false;
	}
	/* Linux btqca.c qca_read_fw_board_id: Vendor Event 0xFF [plen>=5] 00 23 <status> <msb> <lsb>
	 * or Command Complete 0x0E [plen>=7] <ncmd> 00 FC <status> 23 <msb> <lsb> */
	for (size_t i = 0U; i + 2U < len; ++i) {
		if (buf[i] == 0xFFU) {
			uint8_t plen = buf[i + 1U];
			if (plen >= 5U && i + 2U + plen <= len &&
			    buf[i + 2U] == 0x00U && buf[i + 3U] == 0x23U && buf[i + 4U] == 0x00U) {
				*board_id_out = (uint16_t)(((uint16_t)buf[i + 5U] << 8) | buf[i + 6U]);
				return true;
			}
		}
		if (buf[i] == 0x0EU && i + 8U < len) {
			uint8_t plen = buf[i + 1U];
			if (plen >= 7U && i + 2U + plen <= len &&
			    buf[i + 3U] == 0x00U && buf[i + 4U] == 0xFCU &&
			    buf[i + 5U] == 0x00U && buf[i + 6U] == 0x23U) {
				*board_id_out = (uint16_t)(((uint16_t)buf[i + 7U] << 8) | buf[i + 8U]);
				return true;
			}
		}
	}
	return false;
}

/* ---- Kernel HCI Discovery Command Builders & Scan Ring Parser ---- */

size_t
wuji_bt_build_hci_write_inq_mode(uint8_t mode, uint8_t out[8])
{
	if (!out) return 0U;
	out[0] = 0x01U; /* H4 Command */
	out[1] = 0x45U; /* Write_Inquiry_Mode 0x0C45 */
	out[2] = 0x0CU;
	out[3] = 0x01U;
	out[4] = mode;  /* 0x02 = Inquiry Result with RSSI or EIR */
	return 5U;
}

size_t
wuji_bt_build_hci_inquiry(uint8_t length_1280ms, uint8_t max_rsp, uint8_t out[12])
{
	if (!out) return 0U;
	out[0] = 0x01U; /* H4 Command */
	out[1] = 0x01U; /* Inquiry 0x0401 */
	out[2] = 0x04U;
	out[3] = 0x05U;
	out[4] = 0x33U; /* GIAC LAP = 0x9E8B33 */
	out[5] = 0x8BU;
	out[6] = 0x9EU;
	out[7] = (length_1280ms >= 1U && length_1280ms <= 0x30U) ? length_1280ms : 4U;
	out[8] = max_rsp;
	return 9U;
}

size_t
wuji_bt_build_hci_inquiry_cancel(uint8_t out[8])
{
	if (!out) return 0U;
	out[0] = 0x01U; /* H4 Command */
	out[1] = 0x02U; /* Inquiry_Cancel 0x0402 */
	out[2] = 0x04U;
	out[3] = 0x00U;
	return 4U;
}

size_t
wuji_bt_build_hci_le_ext_scan_params(uint16_t interval, uint16_t window, uint8_t out[16])
{
	if (!out) return 0U;
	if (interval < 0x0004U) interval = 0x0060U; /* 60 ms */
	if (window < 0x0004U || window > interval) window = 0x0030U; /* 30 ms */
	out[0]  = 0x01U; /* H4 Command */
	out[1]  = 0x41U; /* LE_Set_Extended_Scan_Parameters 0x2041 */
	out[2]  = 0x20U;
	out[3]  = 0x08U; /* plen = 3 + 5 (1M PHY) */
	out[4]  = 0x00U; /* Own_Address_Type = Public */
	out[5]  = 0x00U; /* Scanning_Filter_Policy = Accept all */
	out[6]  = 0x01U; /* Scanning_PHYs = LE 1M */
	out[7]  = 0x00U; /* Scan_Type = Passive */
	out[8]  = (uint8_t)(interval & 0xFFU);
	out[9]  = (uint8_t)(interval >> 8);
	out[10] = (uint8_t)(window & 0xFFU);
	out[11] = (uint8_t)(window >> 8);
	return 12U;
}

size_t
wuji_bt_build_hci_le_ext_scan_enable(bool enable, uint8_t out[12])
{
	if (!out) return 0U;
	out[0] = 0x01U; /* H4 Command */
	out[1] = 0x42U; /* LE_Set_Extended_Scan_Enable 0x2042 */
	out[2] = 0x20U;
	out[3] = 0x06U;
	out[4] = enable ? 0x01U : 0x00U;
	out[5] = 0x01U; /* Filter_Duplicates = enabled */
	out[6] = 0x00U; /* Duration = continuous */
	out[7] = 0x00U;
	out[8] = 0x00U; /* Period = 0 */
	out[9] = 0x00U;
	return 10U;
}

void
wuji_bt_scan_ring_reset(struct wuji_bt_scan_ring *ring)
{
	if (ring) {
		memset(ring, 0, sizeof(*ring));
	}
}

static void
extract_ad_name(const uint8_t *ad, size_t ad_len, char out_name[WUJI_BT_SCAN_NAME_MAX])
{
	size_t off = 0U;
	while (off + 2U <= ad_len) {
		uint8_t field_len = ad[off];
		if (field_len == 0U || off + 1U + field_len > ad_len) {
			break;
		}
		uint8_t ad_type = ad[off + 1U];
		if (ad_type == 0x09U || ad_type == 0x08U) { /* Complete or Shortened Local Name */
			size_t nlen = (size_t)field_len - 1U;
			if (nlen >= WUJI_BT_SCAN_NAME_MAX) {
				nlen = WUJI_BT_SCAN_NAME_MAX - 1U;
			}
			for (size_t i = 0U; i < nlen; ++i) {
				uint8_t ch = ad[off + 2U + i];
				out_name[i] = (ch >= 0x20U && ch < 0x7FU) ? (char)ch : '?';
			}
			out_name[nlen] = '\0';
			if (ad_type == 0x09U) {
				return;
			}
		}
		off += 1U + (size_t)field_len;
	}
}

static void
scan_ring_upsert(struct wuji_bt_scan_ring *ring,
                 const uint8_t bdaddr_le[6],
                 int8_t rssi,
                 uint8_t addr_type,
                 bool is_le,
                 const uint8_t *ad,
                 size_t ad_len)
{
	uint8_t bd_be[6];
	for (unsigned i = 0U; i < 6U; ++i) {
		bd_be[i] = bdaddr_le[5U - i];
	}

	struct wuji_bt_scan_entry *slot = NULL;
	for (uint32_t i = 0U; i < ring->count; ++i) {
		if (memcmp(ring->entries[i].bdaddr, bd_be, 6U) == 0 &&
		    ring->entries[i].is_le == is_le) {
			slot = &ring->entries[i];
			break;
		}
	}
	if (!slot) {
		if (ring->count >= WUJI_BT_SCAN_MAX_ENTRIES) {
			return;
		}
		slot = &ring->entries[ring->count++];
		memset(slot, 0, sizeof(*slot));
		memcpy(slot->bdaddr, bd_be, 6U);
		slot->addr_type = addr_type;
		slot->is_le     = is_le;
	}
	slot->rssi = rssi;
	slot->seen_count++;
	if (ad && ad_len > 0U && slot->name[0] == '\0') {
		extract_ad_name(ad, ad_len, slot->name);
	}
}

bool
wuji_bt_scan_ring_feed_h4(struct wuji_bt_scan_ring *ring, const uint8_t *h4, size_t len)
{
	if (!ring || !h4 || len < 4U || h4[0] != 0x04U) {
		return false;
	}
	uint8_t evt  = h4[1];
	uint8_t plen = h4[2];
	if ((size_t)plen + 3U > len) {
		return false;
	}
	const uint8_t *p = h4 + 3U;

	/* Classic BR/EDR Inquiry Result (0x02) / with RSSI (0x22) / Extended EIR (0x2F) */
	if (evt == 0x02U && plen >= 1U) {
		uint8_t num = p[0];
		if ((size_t)1U + (size_t)num * 14U > plen) return false;
		for (uint8_t i = 0U; i < num; ++i) {
			const uint8_t *r = p + 1U + (size_t)i * 14U;
			scan_ring_upsert(ring, r, 0, 0xFFU, false, NULL, 0U);
			ring->classic_reports++;
			ring->total_reports++;
		}
		return num > 0U;
	}
	if (evt == 0x22U && plen >= 1U) {
		uint8_t num = p[0];
		if ((size_t)1U + (size_t)num * 14U > plen) return false;
		for (uint8_t i = 0U; i < num; ++i) {
			const uint8_t *r = p + 1U + (size_t)i * 14U;
			scan_ring_upsert(ring, r, (int8_t)r[13], 0xFFU, false, NULL, 0U);
			ring->classic_reports++;
			ring->total_reports++;
		}
		return num > 0U;
	}
	if (evt == 0x2FU && plen >= 15U && p[0] == 1U) {
		/* Extended Inquiry Result: num_rsp(1)=1, bdaddr(6), psrm(1), res(1), cod(3), clkoff(2), rssi(1), eir(<=240) */
		const uint8_t *r = p + 1U;
		scan_ring_upsert(ring, r, (int8_t)r[13], 0xFFU, false, r + 14U, (size_t)plen - 15U);
		ring->classic_reports++;
		ring->total_reports++;
		return true;
	}

	/* LE Meta Event (0x3E) */
	if (evt == 0x3EU && plen >= 2U) {
		uint8_t sub = p[0];
		uint8_t num = p[1];
		size_t  off = 2U;
		if (sub == 0x02U) {
			/* LE Advertising Report: evtype(1), atype(1), addr(6), dlen(1), data(dlen), rssi(1) */
			for (uint8_t i = 0U; i < num; ++i) {
				if (off + 9U > plen) break;
				uint8_t atype = p[off + 1U];
				const uint8_t *addr = p + off + 2U;
				uint8_t dlen = p[off + 8U];
				if (off + 10U + dlen > plen) break;
				int8_t rssi = (int8_t)p[off + 9U + dlen];
				scan_ring_upsert(ring, addr, rssi, atype, true, p + off + 9U, dlen);
				ring->le_reports++;
				ring->total_reports++;
				off += 10U + dlen;
			}
			return num > 0U;
		}
		if (sub == 0x0DU) {
			/* LE Extended Advertising Report:
			 * evtype(2), atype(1), addr(6), pphy(1), sphy(1), sid(1), txp(1), rssi(1),
			 * per_adv_int(2), dir_atype(1), dir_addr(6), dlen(1), data(dlen) -> header = 24 bytes */
			for (uint8_t i = 0U; i < num; ++i) {
				if (off + 24U > plen) break;
				uint8_t atype = p[off + 2U];
				const uint8_t *addr = p + off + 3U;
				int8_t  rssi  = (int8_t)p[off + 13U];
				uint8_t dlen  = p[off + 23U];
				if (off + 24U + dlen > plen) break;
				scan_ring_upsert(ring, addr, rssi, atype, true, p + off + 24U, dlen);
				ring->le_reports++;
				ring->total_reports++;
				off += 24U + dlen;
			}
			return num > 0U;
		}
	}
	return false;
}

/* ---- Post-LUN4 Wi-Fi Stage 2 Coexistence Wait Policy ---- */

enum wuji_bt_coex_action
wuji_bt_wifi_coex_step(unsigned wifi_mode,
                       uint32_t nw_stage,
                       bool wifi_terminal,
                       uint32_t waited_ms,
                       uint32_t max_ms,
                       uint32_t step_ms,
                       uint32_t *sleep_ms_out)
{
	if (sleep_ms_out) {
		*sleep_ms_out = 0U;
	}
	if (wifi_mode < 2U || nw_stage >= 4U || wifi_terminal) {
		return WUJI_BT_COEX_PROCEED;
	}
	if (waited_ms >= max_ms) {
		return WUJI_BT_COEX_TIMEOUT;
	}
	uint32_t rem = max_ms - waited_ms;
	uint32_t s   = (step_ms == 0U || step_ms > rem) ? rem : step_ms;
	if (sleep_ms_out) {
		*sleep_ms_out = s;
	}
	return WUJI_BT_COEX_WAIT;
}

static bool
tok_eq(const char *tok, size_t len, const char *lit)
{
	size_t n = strlen(lit);
	return len == n && memcmp(tok, lit, n) == 0;
}

bool
wuji_bt_wifi_status_is_terminal(const char *status_line)
{
	if (!status_line) {
		return false;
	}
	const char *p = status_line;
	while (*p != '\0') {
		if (p[0] == 's' && p[1] == 't' && p[2] == '=' &&
		    (p == status_line || p[-1] == ' ' || p[-1] == '\t')) {
			const char *tok = p + 3;
			size_t len = 0U;
			while (tok[len] != '\0' && tok[len] != ' ' &&
			       tok[len] != '\r' && tok[len] != '\n') {
				len++;
			}
			if (tok_eq(tok, len, "S2b-NET") ||
			    tok_eq(tok, len, "S2a-READY") ||
			    tok_eq(tok, len, "stopped") ||
			    tok_eq(tok, len, "s2-imsi-arm")) {
				return true;
			}
			if (len >= 5U && memcmp(tok + len - 5U, "-fail", 5U) == 0) {
				return true;
			}
			return false;
		}
		p++;
	}
	return false;
}

bool
wuji_bt_should_suppress_ibs_sleep(bool keep_awake,
                                  bool ready_powered,
                                  const uint8_t *buf,
                                  size_t len)
{
	return keep_awake && ready_powered && buf != NULL &&
	       len == 1U && buf[0] == WUJI_BT_IBS_SLEEP_IND;
}

static bool
bt_baud_supported(uint32_t baud)
{
	return baud == 115200U || baud == 2000000U || baud == 3000000U ||
	       baud == 3200000U || baud == 4000000U;
}

bool
wuji_bt_auto_retry_plan(uint32_t consec_fails,
                        uint32_t req_baud,
                        uint32_t *baud_out,
                        uint32_t *backoff_ms_out)
{
	static const uint32_t kBackoffMs[WUJI_BT_AUTO_MAX_ATTEMPTS] = {
		0U,
		2000U,
		5000U,
	};
	if (consec_fails >= WUJI_BT_AUTO_MAX_ATTEMPTS) {
		if (baud_out) *baud_out = 0U;
		if (backoff_ms_out) *backoff_ms_out = 0U;
		return false;
	}
	/* R159: Default attempt 0 to 3.2 Mbaud (Brahma 0xFFF1 + 27x BLE HID/GATT bandwidth)
	 * with automatic fallback to 115200 baud on attempts 1..2; override via wuji-bt-baud / tb-bt-baud. */
	uint32_t bauds[WUJI_BT_AUTO_MAX_ATTEMPTS] = {
		WUJI_BT_OPER_BAUD,
		WUJI_BT_SAFE_BOOT_BAUD,
		WUJI_BT_SAFE_BOOT_BAUD,
	};
	if (bt_baud_supported(req_baud)) {
		bauds[0] = req_baud;
		bauds[1] = (req_baud > 3000000U) ? 3000000U : WUJI_BT_BOOT_BAUD;
		bauds[2] = WUJI_BT_BOOT_BAUD;
	}
	if (baud_out) *baud_out = bauds[consec_fails];
	if (backoff_ms_out) *backoff_ms_out = kBackoffMs[consec_fails];
	return true;
}

/* ---- In-Kernel HCI TX Filter (BLE 5.x LE Event Mask + 2.4 GHz Wi-Fi Coex Clamp) ---- */

bool
wuji_bt_hci_widen_le_event_mask(uint8_t *cmd,
                                size_t len,
                                uint64_t *orig_mask_out,
                                uint64_t *new_mask_out)
{
	if (orig_mask_out) *orig_mask_out = 0ULL;
	if (new_mask_out)  *new_mask_out  = 0ULL;
	if (!cmd || len != 11U) {
		return false;
	}
	const uint16_t op = rd_le16(cmd);
	if (op != WUJI_BT_HCI_OP_LE_SET_EVENT_MASK || cmd[2] != 8U) {
		return false;
	}
	uint64_t mask = 0ULL;
	for (unsigned i = 0U; i < 8U; ++i) {
		mask |= ((uint64_t)cmd[3U + i]) << (8U * i);
	}
	const uint64_t expanded = mask | WUJI_BT_LE_EVENT_MASK_BLE5;
	if (orig_mask_out) *orig_mask_out = mask;
	if (new_mask_out)  *new_mask_out  = expanded;
	if (expanded == mask) {
		return false;
	}
	for (unsigned i = 0U; i < 8U; ++i) {
		cmd[3U + i] = (uint8_t)(expanded >> (8U * i));
	}
	return true;
}

static bool
clamp_le_scan_entry(uint8_t scan_type,
                    uint8_t *interval_le,
                    uint8_t *window_le,
                    uint16_t max_interval)
{
	const uint16_t orig_int = rd_le16(interval_le);
	const uint16_t orig_win = rd_le16(window_le);
	uint16_t win = orig_win;
	uint16_t ivl = orig_int;

	/* Cap scan window to 10 ms (16 * 0.625 ms); keep HCI minimum 4 (2.5 ms) if nonzero. */
	if (win > WUJI_BT_COEX_SCAN_WIN_MAX) win = WUJI_BT_COEX_SCAN_WIN_MAX;
	if (win > 0U && win < WUJI_BT_COEX_SCAN_WIN_MIN) win = WUJI_BT_COEX_SCAN_WIN_MIN;

	/* Passive scan (type 0) <= 10% duty (interval >= 10 * window);
	 * Active scan (type != 0) <= 20% duty (interval >= 5 * window). */
	uint32_t min_ivl = (scan_type == 0U) ? ((uint32_t)win * 10U) : ((uint32_t)win * 5U);
	if (min_ivl > (uint32_t)max_interval) min_ivl = (uint32_t)max_interval;
	if ((uint32_t)ivl < min_ivl) ivl = (uint16_t)min_ivl;
	if (win > ivl) win = ivl;

	if (ivl == orig_int && win == orig_win) {
		return false;
	}
	interval_le[0] = (uint8_t)(ivl & 0xFFU);
	interval_le[1] = (uint8_t)(ivl >> 8);
	window_le[0]   = (uint8_t)(win & 0xFFU);
	window_le[1]   = (uint8_t)(win >> 8);
	return true;
}

bool
wuji_bt_hci_coex_clamp_le_scan(uint8_t *cmd, size_t len, bool coex_active)
{
	if (!coex_active || !cmd || len < 3U) {
		return false;
	}
	const uint16_t op   = rd_le16(cmd);
	const uint8_t  plen = cmd[2];
	if (len != (size_t)plen + 3U) {
		return false;
	}
	if (op == WUJI_BT_HCI_OP_LE_SET_SCAN_PARAMS) {
		/* plen=7: type(1), interval(2), window(2), own(1), filter(1) */
		if (plen != 7U) return false;
		return clamp_le_scan_entry(cmd[3], cmd + 4U, cmd + 6U, 0x4000U);
	}
	if (op == WUJI_BT_HCI_OP_LE_SET_EXT_SCAN_PARAMS) {
		/* own(1), filter(1), phys(1), then 5 B per PHY bit (0x01=1M, 0x04=Coded) */
		if (plen < 3U) return false;
		const uint8_t phys = cmd[5];
		if ((phys & ~0x05U) != 0U) return false;
		const unsigned count = ((phys & 0x01U) ? 1U : 0U) + ((phys & 0x04U) ? 1U : 0U);
		if (plen != 3U + count * 5U) return false;
		bool changed = false;
		size_t off = 6U;
		for (unsigned i = 0U; i < count; ++i, off += 5U) {
			if (clamp_le_scan_entry(cmd[off], cmd + off + 1U, cmd + off + 3U, 0xFFFFU)) {
				changed = true;
			}
		}
		return changed;
	}
	return false;
}

void
wuji_bt_tx_filter_init(struct wuji_bt_tx_filter *f)
{
	if (!f) return;
	memset(f, 0, sizeof(*f));
}

void
wuji_bt_tx_filter_reset_frame(struct wuji_bt_tx_filter *f)
{
	if (!f) return;
	f->type    = 0U;
	f->have    = 0U;
	f->need    = 0U;
	f->body    = 0U;
	f->cmd_len = 0U;
	memset(f->header, 0, sizeof(f->header));
}

static int
tx_filter_finish_cmd(struct wuji_bt_tx_filter *f,
                     bool coex_active,
                     wuji_bt_tx_emit_fn emit,
                     wuji_bt_tx_cmd_hook_fn on_cmd,
                     void *ctx)
{
	uint16_t op = 0U;
	bool widened = false;
	bool clamped = false;
	uint64_t orig_mask = 0ULL;
	uint64_t new_mask  = 0ULL;
	if (f->cmd_len >= 4U && f->cmd[0] == 1U) {
		op = rd_le16(f->cmd + 1U);
		f->cmds_seen++;
		if (f->mask_policy == 0U) {
			widened = wuji_bt_hci_widen_le_event_mask(f->cmd + 1U, f->cmd_len - 1U, &orig_mask, &new_mask);
		} else if (f->mask_policy == 2U && op == 0x2001U && f->cmd_len == 12U && f->cmd[3] == 8U) {
			for (unsigned j = 0U; j < 8U; ++j) {
				orig_mask |= (uint64_t)f->cmd[4U + j] << (8U * j);
			}
			new_mask = orig_mask | (1ULL << 12);
			widened = (new_mask != orig_mask);
			f->cmd[5] |= 0x10U;
		}
		if (widened) f->le_mask_widens++;
		clamped = wuji_bt_hci_coex_clamp_le_scan(f->cmd + 1U, f->cmd_len - 1U, coex_active);
		if (clamped) f->coex_clamps++;
		if (on_cmd) {
			on_cmd(ctx, op, f->cmd, f->cmd_len, widened, orig_mask, new_mask, clamped);
		}
	}
	const uint32_t out_len = f->cmd_len;
	f->cmd_len = 0U;
	return emit(ctx, f->cmd, out_len);
}

int
wuji_bt_tx_filter_feed(struct wuji_bt_tx_filter *f,
                       const uint8_t *data,
                       size_t len,
                       bool coex_active,
                       wuji_bt_tx_emit_fn emit,
                       wuji_bt_tx_cmd_hook_fn on_cmd,
                       void *ctx)
{
	if (!f || !emit || (!data && len > 0U)) {
		return -22; /* -EINVAL */
	}
	size_t i = 0U;
	while (i < len) {
		if (f->type == 0U) {
			const uint8_t t = data[i++];
			if (t == 1U) {
				f->type    = 1U;
				f->have    = 0U;
				f->need    = 3U;
				f->body    = 0U;
				f->cmd[0]  = 1U;
				f->cmd_len = 1U;
			} else if (t == 2U || t == 3U || t == 5U) {
				f->type    = t;
				f->have    = 0U;
				f->need    = (t == 3U) ? 3U : 4U;
				f->body    = 0U;
				f->cmd[0]  = t;
				f->cmd_len = 1U;
			} else {
				/* Preserve unknown H4 type so qbt_core reports -EPROTO identically. */
				int rc = emit(ctx, &t, 1U);
				if (rc != 0) return rc;
			}
		} else if (f->type == 1U) {
			if (f->need > 0U) {
				const uint8_t b = data[i++];
				f->header[f->have++] = b;
				if (f->cmd_len < sizeof(f->cmd)) {
					f->cmd[f->cmd_len++] = b;
				}
				if (--f->need == 0U) {
					f->body = f->header[2];
					if (f->body == 0U) {
						f->type = 0U;
						int rc = tx_filter_finish_cmd(f, coex_active, emit, on_cmd, ctx);
						if (rc != 0) return rc;
					}
				}
			} else {
				size_t take = len - i;
				if (take > f->body) take = f->body;
				if (f->cmd_len + take <= sizeof(f->cmd)) {
					memcpy(f->cmd + f->cmd_len, data + i, take);
					f->cmd_len += (uint32_t)take;
				}
				i += take;
				f->body -= (uint32_t)take;
				if (f->body == 0U) {
					f->type = 0U;
					int rc = tx_filter_finish_cmd(f, coex_active, emit, on_cmd, ctx);
					if (rc != 0) return rc;
				}
			}
		} else {
			if (f->need > 0U) {
				const uint8_t b = data[i++];
				f->header[f->have++] = b;
				if (f->cmd_len < sizeof(f->cmd)) {
					f->cmd[f->cmd_len++] = b;
				}
				if (--f->need == 0U) {
					f->body = (f->type == 3U)
					              ? (uint32_t)f->header[2]
					              : (((uint32_t)f->header[2] | ((uint32_t)f->header[3] << 8)) &
					                 (f->type == 5U ? 0x3FFFU : 0xFFFFU));
					const uint32_t hdr_len = f->cmd_len;
					f->cmd_len = 0U;
					if (f->body == 0U) f->type = 0U;
					int rc = emit(ctx, f->cmd, hdr_len);
					if (rc != 0) return rc;
				}
			} else {
				size_t take = len - i;
				if (take > f->body) take = f->body;
				int rc = emit(ctx, data + i, take);
				if (rc != 0) return rc;
				i += take;
				f->body -= (uint32_t)take;
				if (f->body == 0U) f->type = 0U;
			}
		}
	}
	return 0;
}

void wuji_bt_note_event(struct wuji_bt_links *s, const uint8_t *p, size_t n) {
	if (!s || !p || n < 5U || n != 2U + (size_t)p[1]) return;
	if (p[0] == 0x0EU && n == 6U && rd_le16(p + 3) == 0x0C03U && p[5] == 0U) {
		memset(s, 0, sizeof(*s));
		return;
	}
	const bool le = (p[0] == 0x3EU);
	const bool drop = (p[0] == 0x05U);
	if (le) {
		if (!((p[2] == 1U && n == 21U) || (p[2] == 10U && n == 33U) || (p[2] == 0x29U && n == 36U))) {
			return;
		}
	} else if (!((drop && n == 6U) || (p[0] == 3U && n == 13U) || (p[0] == 0x2CU && n == 19U))) {
		return;
	}
	if (p[2 + (le ? 1 : 0)] != 0U) return;
	const unsigned h = (unsigned)rd_le16(p + 3 + (le ? 1 : 0));
	if (h >= 0xF00U) return;
	uint32_t *w = &s->bits[h >> 5];
	const uint32_t m = 1U << (h & 31U);
	if (drop) {
		if ((*w & m) != 0U) {
			*w &= ~m;
			--s->count;
		}
	} else if ((*w & m) == 0U) {
		*w |= m;
		++s->count;
	}
}

static int wire_sink(void *c, const uint8_t *p, size_t n) {
	(void)c;
	(void)p;
	(void)n;
	return 0;
}

void wuji_bt_wire_sent(struct wuji_bt_tx_filter *f, const uint8_t *p, size_t n) {
	(void)wuji_bt_tx_filter_feed(f, p, n, false, wire_sink, NULL, NULL);
}
