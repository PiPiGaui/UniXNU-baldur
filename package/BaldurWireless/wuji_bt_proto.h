/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Lenovo Legion Y700 Wuji (TB324ZC / SM8850 qcom,canoe v2) WCN7860 Peach/Brahma
 * Bluetooth pure-C hardware constants, QUP3 SE5 dual-mode DFS/RCG2 clock planner,
 * TLMM pin builders, MAC derivation, WCN power refcount state machine, raw EDL
 * probe builders/parsers, and kernel HCI discovery scan parser.
 *
 * Pure freestanding C11 (-mgeneral-regs-only, zero FP/SIMD, 100% host-testable).
 */
#ifndef WUJI_BT_PROTO_H
#define WUJI_BT_PROTO_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "wuji_goodix_proto.h"
#include "wuji_wcn_power.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---- Verified SM8850 (qcom,canoe v2 / dtbo_a_35) Bluetooth Hardware Map ---- */

#define WUJI_BT_QUP3_WRAP_PA          0x019C0000ULL
#define WUJI_BT_QUP3_WRAP_SIZE        0x00002000ULL
#define WUJI_BT_QUP3_HW_VER_OFF       0x0004U
#define WUJI_BT_QUP3_HW_VER_MIN       0x20050000U

#define WUJI_BT_HSUART0_PA            0x01994000ULL
#define WUJI_BT_HSUART0_SIZE          0x00004000ULL
#define WUJI_BT_GENI_FW_REV_OFF       0x0068U
#define WUJI_BT_GENI_CLK_SEL_OFF      0x007CU
#define WUJI_BT_GENI_LOOPBACK_OFF     0x022CU
#define WUJI_BT_GENI_PROTO_UART       2U

/* GIC SPIs (INTID = SPI + 32) */
#define WUJI_BT_HSUART0_SPI           587U
#define WUJI_BT_HSUART0_INTID         (WUJI_BT_HSUART0_SPI + 32U) /* 619 */
/* WARNING: NEVER unmask TLMM summary INTID 240 on Wuji SM8850 (shared level-high IRQ
 * across 200+ GPIOs including unserviced polled touch/PMIC/UEFI pins -> instant CPU0 storm). */
#define WUJI_BT_TLMM_SUMMARY_SPI      208U
#define WUJI_BT_TLMM_SUMMARY_INTID    (WUJI_BT_TLMM_SUMMARY_SPI + 32U) /* 240 */

/* Apps-SMMU (0x15000000) QUP3 Wrapper Stream ID (canoe_v2.dts:18905) */
#define WUJI_BT_APPS_SMMU_PA          0x15000000ULL
#define WUJI_BT_APPS_SMMU_SIZE        0x00100000ULL
#define WUJI_BT_QUP3_SMMU_SID         0x04C3U
#define WUJI_BT_QUP3_SMMU_MASK        0x0000U

/* TLMM Tile Base (0x0F100000; NEVER 0x0F000000!) & QUP3 SE5 GPIOs */
#define WUJI_BT_TLMM_PA               0x0F100000ULL
#define WUJI_BT_GPIO_CTS              24U /* func 1 = qup3_se5_l0, pull down */
#define WUJI_BT_GPIO_RTS              25U /* func 1 = qup3_se5_l1, pull down */
#define WUJI_BT_GPIO_TX               26U /* func 1 = qup3_se5_l2, pull up */
#define WUJI_BT_GPIO_RX               27U /* func 1 = qup3_se5_l3, pull up / IBS wake */
#define WUJI_BT_GPIO_SW_CTRL          18U /* func 1 = wcn_sw_ctrl (shared with Wi-Fi) */

/* TLMM per-pin register offsets (at TLMM_PA + pin * 0x1000) */
#define WUJI_TLMM_PIN_CFG_OFF         0x00U
#define WUJI_TLMM_PIN_IN_OUT_OFF      0x04U
#define WUJI_TLMM_PIN_INTR_CFG_OFF    0x08U
#define WUJI_TLMM_PIN_INTR_STATUS_OFF 0x0CU

/* TLMM falling-edge RX wake IRQ config: TARGET_PROC=3 (APPS), RAW_EN=1, NEG_EDGE=2, EN=1 */
#define WUJI_BT_TLMM_RX_WAKE_INTR_CFG ((3U << 5) | (1U << 4) | (2U << 2) | 1U)

/* SM8850 GCC (0x00100000) QUP3 & SE5 Registers (verified against gcc-canoe.ko) */
#define WUJI_BT_GCC_PA                0x00100000ULL
#define WUJI_BT_GCC_MAP_SIZE          0x000B0000ULL
#define WUJI_BT_GCC_GPLL0_MODE        0x00000000U /* bit 31 = lock */
#define WUJI_BT_GCC_QUP3_M_AHB_CBCR   0x000233F0U
#define WUJI_BT_GCC_QUP3_S_AHB_CBCR   0x000233F4U
#define WUJI_BT_GCC_QUP3_CORE_CBCR    0x000233F8U
#define WUJI_BT_GCC_QUP3_CORE2X_CBCR  0x0002340CU
#define WUJI_BT_GCC_QUP3_S5_CBCR      0x000A8630U
#define WUJI_BT_GCC_QUP3_S5_CMD_RCGR  0x000A8640U
#define WUJI_BT_GCC_QUP3_S5_CFG_RCGR  0x000A8644U
#define WUJI_BT_GCC_QUP3_S5_M         0x000A8648U
#define WUJI_BT_GCC_QUP3_S5_N         0x000A864CU
#define WUJI_BT_GCC_QUP3_S5_D         0x000A8650U
#define WUJI_BT_GCC_QUP3_S5_CMD_DFSR  0x000A8654U /* bit 0 = DFS_EN */
#define WUJI_BT_GCC_QUP3_S5_PERF_CFG  0x000A865CU /* + 4*k, k=0..7 */
#define WUJI_BT_GCC_QUP3_S5_PERF_M    0x000A869CU /* + 4*k, k=0..7 */
#define WUJI_BT_GCC_QUP3_S5_PERF_N    0x000A86DCU /* + 4*k, k=0..7 */

/* QCA / Brahma IBS bytes & operating speed */
#define WUJI_BT_IBS_WAKE_ACK          0xFCU
#define WUJI_BT_IBS_WAKE_IND          0xFDU
#define WUJI_BT_IBS_SLEEP_IND         0xFEU
#define WUJI_BT_BOOT_BAUD             115200U
#define WUJI_BT_SAFE_BOOT_BAUD        WUJI_BT_BOOT_BAUD /* Single-attempt proven clean boot */
#define WUJI_BT_OPER_BAUD             3200000U /* Advertised /arm-io/bluetooth transport-speed */
#define WUJI_BT_OVERSAMPLING          16U

/* Post-LUN4 Wi-Fi coexistence settle budget (serialize BT after WCN7860 Wi-Fi S2b-NET) */
#define WUJI_BT_WIFI_COEX_WAIT_MAX_MS 20000U
#define WUJI_BT_WIFI_COEX_STEP_MS     250U
#define WUJI_BT_WIFI_COEX_SETTLE_MS   500U

/* Boot-arg modes (wuji-bt=0|1|2|3) */
#define WUJI_BT_MODE_OFF              0U
#define WUJI_BT_MODE_STAGE1           1U /* Hardware, clocks, loopback, BT_EN, raw EDL probe */
#define WUJI_BT_MODE_STAGE2           2U /* Full QcaBluetooth FW load + 3.2 Mbaud + kernel HCI scan */
#define WUJI_BT_MODE_STAGE3           3U /* Full native iPadOS 27 (ADT/IOService/UART.SK/BlueTool) */

/* ---- SM8850 QUP3 SE5 Dual-Mode Clock Plan (Hardware DFS vs Direct RCG2) ---- */

struct wuji_bt_clk_plan {
	bool     ok;
	bool     use_dfs;
	uint8_t  dfs_slot;      /* SE_GENI_CLK_SEL (0..7) when use_dfs==true, else 0 */
	uint16_t geni_div;      /* GENI SER_M/S_CLK_CFG divider (1..4095) */
	uint32_t target_baud;
	uint32_t actual_baud;
	uint32_t se_hz;         /* GCC SE5 output clock fed to GENI */
	uint32_t cfg_rcgr;      /* Direct RCG2 CFG_RCGR value (when use_dfs==false) */
	uint32_t m_reg;         /* Direct RCG2 M register (m) */
	uint32_t n_reg;         /* Direct RCG2 N register (~(n - m) & 0xFFFF) */
	uint32_t d_reg;         /* Direct RCG2 D register (~n & 0xFFFF) */
};

/* Select optimal hardware DFS slot k in [0..7] and GENI divider for `baud` (<= 1% error).
 * Returns true if a slot satisfies the <= 1% baud tolerance required by qbt_geni_set_rate(). */
bool wuji_bt_select_dfs_slot(const uint32_t dfs_hz[WUJI_GCC_DFS_SLOTS],
                             uint32_t baud,
                             uint32_t oversampling,
                             struct wuji_bt_clk_plan *out);

/* Compute direct non-DFS SM8850 RCG2 register values from verified ftbl_gcc_qupv3_wrap3_s5_clk_src.
 * Supports 115200, 2000000, 3000000, 3200000, 4000000 baud with 0.000% error. */
bool wuji_bt_plan_direct_rcg2(uint32_t baud,
                              uint32_t oversampling,
                              struct wuji_bt_clk_plan *out);

/* ---- TLMM Pin Config & Deterministic MAC Derivation ---- */

/* Return verified SM8850 TLMM CTL register value for UART pins 24..27 (active=func1, idle=func0).
 * Preserves EGPIO bit if set in `old_cfg` via wuji_tlmm_build_func_cfg(). */
uint32_t wuji_bt_tlmm_uart_cfg(uint32_t pin, uint32_t old_cfg, bool active);

/* Derive stable locally-administered private BT MAC (network byte order) from /chosen/unique-chip-id
 * using FNV-1a domain "unixnu-bluetooth" (matches QcaBluetooth / BluetoothProbe.cpp).
 * Rejects empty/all-zero seeds by returning false (unless fallback zero-seed is explicitly avoided). */
bool wuji_bt_derive_mac(const uint8_t *seed, size_t seed_len, uint8_t mac_out[6]);

/* ---- Raw Stage 1 EDL Version / Board-ID Packet Builders & Parsers ---- */

struct wuji_bt_edl_version {
	bool     valid;
	uint8_t  status;
	uint32_t product_id;
	uint16_t patch_ver;
	uint16_t rom_ver;
	uint32_t soc_id;
	uint8_t  rom_ver_byte; /* Derived firmware filename suffix byte (e.g. 0x20 for rom 0x0200) */
};

/* Build H4 command packets for Stage 1 ROM EDL probe (returns frame byte length). */
size_t wuji_bt_build_edl_ver_req(uint8_t out[8]);     /* 01 00 FC 01 19 */
size_t wuji_bt_build_edl_boardid_req(uint8_t out[8]); /* 01 00 FC 01 23 */

/* Parse H4 Event bytes containing Command Complete (0x0E) or Vendor Event (0xFF)
 * for EDL_PATCH_VER_REQ (0xFC00 [0x19]) and EDL_GET_BOARD_ID (0xFC00 [0x23]).
 * Accepts raw H4 stream with or without leading 0x04 event type byte. */
bool wuji_bt_parse_edl_ver_rsp(const uint8_t *buf, size_t len, struct wuji_bt_edl_version *out);
bool wuji_bt_parse_edl_boardid_rsp(const uint8_t *buf, size_t len, uint16_t *board_id_out);

/* ---- Kernel HCI Discovery Command Builders & Scan Ring Parser (`bt scan`) ---- */

#define WUJI_BT_SCAN_MAX_ENTRIES      24U
#define WUJI_BT_SCAN_NAME_MAX         32U

struct wuji_bt_scan_entry {
	uint8_t  bdaddr[6];    /* Network/display order (MSB first, e.g. AA:BB:CC:DD:EE:FF) */
	int8_t   rssi;
	uint8_t  addr_type;    /* 0=public, 1=random, 0xFF=classic BR/EDR */
	bool     is_le;
	uint32_t seen_count;
	char     name[WUJI_BT_SCAN_NAME_MAX];
};

struct wuji_bt_scan_ring {
	uint32_t                  count;
	uint32_t                  total_reports;
	uint32_t                  classic_reports;
	uint32_t                  le_reports;
	struct wuji_bt_scan_entry entries[WUJI_BT_SCAN_MAX_ENTRIES];
};

/* Build standard H4 HCI commands for kernel-only `bt scan`. */
size_t wuji_bt_build_hci_write_inq_mode(uint8_t mode, uint8_t out[8]);          /* 0x0C45 */
size_t wuji_bt_build_hci_inquiry(uint8_t length_1280ms, uint8_t max_rsp, uint8_t out[12]); /* 0x0401 */
size_t wuji_bt_build_hci_inquiry_cancel(uint8_t out[8]);                        /* 0x0402 */
size_t wuji_bt_build_hci_le_ext_scan_params(uint16_t interval, uint16_t window, uint8_t out[16]); /* 0x2041 */
size_t wuji_bt_build_hci_le_ext_scan_enable(bool enable, uint8_t out[12]);      /* 0x2042 */

/* Feed one H4 event packet (with leading 0x04 byte) into the bounded scan ring.
 * Parses Inquiry Result (0x02/0x22/0x2F) and LE Meta Advertising / Extended Advertising
 * Reports (0x3E subevent 0x02 / 0x0D), extracting BD_ADDR, RSSI, and Complete/Shortened Name. */
void wuji_bt_scan_ring_reset(struct wuji_bt_scan_ring *ring);
bool wuji_bt_scan_ring_feed_h4(struct wuji_bt_scan_ring *ring, const uint8_t *h4, size_t len);

/* ---- Post-LUN4 Wi-Fi Stage 2 Coexistence Wait Policy ---- */

enum wuji_bt_coex_action {
	WUJI_BT_COEX_PROCEED = 0,
	WUJI_BT_COEX_WAIT    = 1,
	WUJI_BT_COEX_TIMEOUT = 2,
};

/* Decide whether BT post-LUN4 bring-up should wait for WCN7860 Wi-Fi Stage 2 to finish
 * initial amss20.bin download & PCIe0 cold boot (nw_stage >= 4 or terminal status). */
enum wuji_bt_coex_action wuji_bt_wifi_coex_step(unsigned wifi_mode,
                                                uint32_t nw_stage,
                                                bool wifi_terminal,
                                                uint32_t waited_ms,
                                                uint32_t max_ms,
                                                uint32_t step_ms,
                                                uint32_t *sleep_ms_out);

/* Inspect wuji_wifi_stage2_format_status() text (`st=<stage>`) for terminal readiness or error. */
bool wuji_bt_wifi_status_is_terminal(const char *status_line);

/* ---- Bounded Automatic Bring-Up Retry & Baud Fallback Schedule ---- */

#define WUJI_BT_AUTO_MAX_ATTEMPTS     3U
#define WUJI_BT_FAULT_LATCH_SEC       120U

/* Suppress host-originated 1-byte IBS SLEEP_IND (0xFE) when keep-awake is enabled
 * and the controller is powered in full (non-Stage1) mode, preventing WCN7860 deep-sleep
 * lockup while leaving 0xFD/0xFC and all multi-byte H4 frames untouched. */
bool wuji_bt_should_suppress_ibs_sleep(bool keep_awake,
                                       bool ready_powered,
                                       const uint8_t *buf,
                                       size_t len);

/* Plan next automatic bring-up attempt for `consec_fails` prior failures.
 * Default schedule (`req_baud` == 0 or unsupported):
 *   0 -> 3200000 baud (high-speed Brahma 0xFFF1 for BLE HID GATT & audio), 0 ms backoff
 *   1 -> 115200 baud (automatic safe fallback), 2000 ms backoff
 *   2 -> 115200 baud, 5000 ms backoff
 *   >= 3 -> false (fault latch for 120 s)
 * If `req_baud` is explicitly set (via `wuji-bt-baud` or `tb-bt-baud`) to a supported baud
 * (115200, 2000000, 3000000, 3200000, or 4000000), attempt 0 uses `req_baud`
 * first, then falls back monotonically to 3000000 (if >3000000) and 115200. */
bool wuji_bt_auto_retry_plan(uint32_t consec_fails,
                             uint32_t req_baud,
                             uint32_t *baud_out,
                             uint32_t *backoff_ms_out);

/* ---- In-Kernel HCI TX Filter (BLE 5.x LE Event Mask + 2.4 GHz Wi-Fi Coex Clamp) ---- */

#define WUJI_BT_HCI_OP_LE_SET_EVENT_MASK      0x2001U
#define WUJI_BT_HCI_OP_LE_SET_SCAN_PARAMS     0x200BU
#define WUJI_BT_HCI_OP_LE_SET_EXT_SCAN_PARAMS 0x2041U
/* Standard BLE 4.1-5.1 LE meta-event mask matching UniXNU/QcaBluetooth#6 (279e1ca) &
 * unixnu-elden BtBridge.c (8eb0c57): bits 0-6, 9, 11-15, 17-18, 23 (enables subevent 0x0D). */
#define WUJI_BT_LE_EVENT_MASK_BLE5            0x0086FA7FULL
/* 2.4 GHz Wi-Fi/BT coex scan bounds matching UniXNU/QcaBluetooth (7489751): <=10 ms window,
 * >=2.5 ms minimum nonzero window, <=10% passive / <=20% active duty cycle. */
#define WUJI_BT_COEX_SCAN_WIN_MAX             16U
#define WUJI_BT_COEX_SCAN_WIN_MIN             4U
#define WUJI_BT_TX_CMD_MAX                    259U /* 1 H4 type + 2 opcode + 1 plen + 255 params */

/* Widen HCI_LE_Set_Event_Mask (0x2001) in-place on H4-stripped command [op_lo,op_hi,plen,...].
 * Returns true if any bits from WUJI_BT_LE_EVENT_MASK_BLE5 were added. */
bool wuji_bt_hci_widen_le_event_mask(uint8_t *cmd,
                                     size_t len,
                                     uint64_t *orig_mask_out,
                                     uint64_t *new_mask_out);

/* Clamp LE Scan Parameters (0x200B) / LE Extended Scan Parameters (0x2041) in-place on
 * H4-stripped command [op_lo,op_hi,plen,...] when 2.4 GHz Wi-Fi coexistence is active.
 * Returns true if any scan window or interval field was modified. */
bool wuji_bt_hci_coex_clamp_le_scan(uint8_t *cmd,
                                    size_t len,
                                    bool coex_active);

typedef int (*wuji_bt_tx_emit_fn)(void *ctx, const uint8_t *data, size_t len);
typedef void (*wuji_bt_tx_cmd_hook_fn)(void *ctx,
                                       uint16_t opcode,
                                       const uint8_t *h4_cmd,
                                       size_t h4_len,
                                       bool le_mask_widened,
                                       uint64_t le_mask_orig,
                                       uint64_t le_mask_new,
                                       bool coex_clamped);

struct wuji_bt_tx_filter {
	uint8_t  type;
	uint8_t  header[4];
	uint8_t  have;
	uint8_t  need;
	uint32_t body;
	uint8_t  cmd[WUJI_BT_TX_CMD_MAX];
	uint32_t cmd_len;
	uint32_t cmds_seen;
	uint32_t le_mask_widens;
	uint32_t coex_clamps;
	uint8_t  mask_policy; /* 0=legacy widen, 1=passthrough, 2=only ext-adv bit12 (default R169b) */
};

struct wuji_bt_links {
	uint32_t bits[120];
	uint32_t count;
};

void wuji_bt_note_event(struct wuji_bt_links *s, const uint8_t *p, size_t n);
void wuji_bt_wire_sent(struct wuji_bt_tx_filter *f, const uint8_t *p, size_t n);
static inline bool wuji_bt_wire_hold(const struct wuji_bt_tx_filter *w,
                                     bool keep,
                                     uint64_t now,
                                     uint64_t cold,
                                     uint64_t resume) {
	return !w->type && (keep || now < cold || now < resume);
}

void wuji_bt_tx_filter_init(struct wuji_bt_tx_filter *f);
void wuji_bt_tx_filter_reset_frame(struct wuji_bt_tx_filter *f);
int  wuji_bt_tx_filter_feed(struct wuji_bt_tx_filter *f,
                            const uint8_t *data,
                            size_t len,
                            bool coex_active,
                            wuji_bt_tx_emit_fn emit,
                            wuji_bt_tx_cmd_hook_fn on_cmd,
                            void *ctx);

#ifdef __cplusplus
}
#endif

#endif /* WUJI_BT_PROTO_H */
