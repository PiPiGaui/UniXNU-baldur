/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Lenovo Legion Y700 Wuji (TB324ZC / SM8850) WCN7860 (Peach, 17cb:110e)
 * Stage 2a (kernel-only MHI/QMI/BDF/direct AP scan) + Stage 2b (iPadOS 27 en0 +
 * IO80211Interface + org.unixnu.wifi.control + unixnu-wpa_supplicant) bridge API.
 *
 * Includes upstream Ath12kWifi@61c3fac nw_abi.h / nw_control_endpoint.h when
 * available on the include path, and provides byte-identical ABI declarations
 * otherwise so host unit tests and dry-run syntax checks work standalone.
 */
#ifndef WUJI_WIFI_STAGE2_H
#define WUJI_WIFI_STAGE2_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#if defined(__has_include)
#if __has_include("nw_abi.h")
#include "nw_abi.h"
#endif
#if __has_include("nw_control_endpoint.h")
#include "nw_control_endpoint.h"
#endif
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* ---- Byte-identical Ath12kWifi@61c3fac ABI fallback (verified by static_assert) ---- */
#ifndef NW_ABI_H
#define NW_ABI_H

struct lx_platform {
	uint64_t (*now_ms)(void);
	void (*sleep_ms)(unsigned int ms);
	void (*poll)(void);
	void (*log)(int level, const char *line);
	void (*halt)(void);
	void *(*alloc)(size_t n);
	void (*free)(void *p);
	void *(*dma_alloc)(size_t n, uint64_t *bus);
	void (*dma_free)(size_t n, void *p, uint64_t bus);
	uint64_t (*dma_map)(void *p, size_t n, int dir);
	void (*dma_sync)(uint64_t bus, size_t n, int dir);
	int (*fw_get)(const char *name, const uint8_t **data, size_t *size);
	uint64_t (*now_ns)(void);
	uint64_t (*boottime_ns)(void);
	void (*busy_delay_us)(unsigned int us);
	void (*preempt_disable)(void);
	void (*preempt_enable)(void);
};

struct nw_board {
	void    *bar;
	size_t   bar_len;
	uint16_t device_id, msi_cap;
	int      irq_base;
	int (*cfg_read)(int off, int size, uint32_t *v);
	int (*cfg_write)(int off, int size, uint32_t v);
	int (*msi_target)(uint32_t *lo, uint32_t *hi, uint32_t *data);
	void *(*map_phys)(uint64_t pa, size_t n);
	unsigned diagnostics;
};

struct nw_wifi_stats {
	uint32_t stage, scans, frames, beacons, bss_seen;
	int      last_err;
};

struct nw_buffer_stats {
	uint64_t skb_allocations, skb_frees, dma_allocations, dma_frees;
	uint64_t live_dma, peak_dma, clones, cow, expansions, copied_bytes, allocation_failures;
	uint64_t pool_hits, pool_misses, pool_cached_bytes, pool_cached_blocks;
};

struct nw_bss_info {
	uint8_t  bssid[6];
	uint8_t  ssid_len;
	uint8_t  ssid[32];
	uint32_t freq_mhz;
	int8_t   signal_dbm;
	uint16_t caps, beacon_int;
	uint32_t age_ms;
	uint16_t ie_len;
	uint8_t  ie[1024];
};

enum { NW_STA_OFF, NW_STA_IDLE, NW_STA_SCANNING, NW_STA_AUTH, NW_STA_ASSOC, NW_STA_KEYS, NW_STA_UP };
enum { NW_RES_OK = 0, NW_RES_NOT_FOUND = 1, NW_RES_TIMEOUT = 2, NW_RES_REJECTED = 3, NW_RES_BAD_KEY = 4, NW_RES_UNSUPPORTED = 5, NW_RES_FAILED = 6 };
enum nw_phy_mode {
	NW_PHY_NONE = 0,
	NW_PHY_11A  = 1,
	NW_PHY_11B  = 2,
	NW_PHY_11G  = 3,
	NW_PHY_11N  = 4,
	NW_PHY_11AC = 5,
	NW_PHY_11AX = 6,
	NW_PHY_11BE = 7,
};
enum nw_bw_code {
	NW_BW_UNKNOWN = 0,
	NW_BW_20      = 1,
	NW_BW_40      = 2,
	NW_BW_80      = 3,
	NW_BW_160     = 4,
	NW_BW_320     = 5,
};

struct nw_wifi_status {
	uint32_t state;
	int32_t  result;
	uint8_t  bssid[6];
	uint8_t  ssid_len;
	uint8_t  ssid[32];
	uint32_t freq_mhz;
	int8_t   signal_dbm;
	uint8_t  mac[6];
	uint32_t channels, tx_rate_100kbps;
	uint8_t  phy_mode;
	uint8_t  mcs;
	uint8_t  nss;
	uint8_t  bw_code;
};

typedef int (*nw_packet_reader)(void *context, size_t offset, void *destination, size_t length);

struct nw_wifi_events {
	void (*scan_done)(void);
	void (*connect_done)(int result);
	void (*link_lost)(int reason);
	void (*rx)(const uint8_t *eth, size_t len);
	void (*rx_flush)(void);
	void (*rx_packet)(void *context, size_t length, nw_packet_reader reader);
	void (*link_update)(const struct nw_wifi_status *status);
};

#define NW_WIFI_SCAN_FREQUENCIES_MAX 32

void     nw_wifi_buffer_stats_get(struct nw_buffer_stats *out);
void     nw_wifi_buffer_pool_configure(size_t maximum_bytes);
void     nw_wifi_buffer_pool_trim(void);
void     nw_wifi_set_events(const struct nw_wifi_events *ev);
int      nw_wifi_scan(const uint8_t *ssid, size_t len);
int      nw_wifi_scan_frequencies(const uint8_t *ssid, size_t len, const uint32_t *mhz, size_t count);
int      nw_wifi_bss_count(void);
int      nw_wifi_bss_get(int i, struct nw_bss_info *out);
int      nw_wifi_connect(const uint8_t *ssid, size_t len, const uint8_t *bssid, const char *pass, size_t plen);
void     nw_wifi_disconnect(void);
void     nw_wifi_power(int enabled);
int      nw_wifi_tx(const uint8_t *eth, size_t len);
int      nw_wifi_tx_packet(void *context, size_t length, nw_packet_reader reader, void (*release)(void *));
void     nw_wifi_status_get(struct nw_wifi_status *st);
void     nw_wifi_tx_reasons(char *text, int size);
void     nw_wifi_link_state(char *text, int size);
int      nw_wifi_start(const struct lx_platform *p, const struct nw_board *b);
void     nw_wifi_set_platform(const struct lx_platform *p);
int      nw_wifi_step(void);
void     nw_wifi_irq_mode(int delivered);
void     nw_wifi_irq_pending(uint32_t vectors);
void     nw_wifi_poll(void);
unsigned nw_wifi_wait_ms(unsigned maximum);
void     nw_wifi_stop(void);
extern struct nw_wifi_stats nw_wifi_stats;
extern volatile uint64_t nw_wifi_where[4];
#endif /* NW_ABI_H */

/* Wuji Stage 2a extension exported by build-wuji-ath12k.py */
int nw_wifi_direct_scan(void);
void nw_wifi_set_ps_default(int enabled);
int nw_wifi_set_ps(int enabled, int timeout_ms);
int nw_wifi_ps_retryable(int status);
void wuji_wifi_display_power_notify(bool off);
void wuji_wifi_net_kick_keepalive(void);

#ifndef NW_CONTROL_H
#define NW_CONTROL_H
#define NW_CONTROL_NAME        "org.unixnu.wifi.control"
#define NW_CONTROL_MAGIC       0x3143574eU
#define NW_CONTROL_VERSION     1
#define NW_CONTROL_MAX_MESSAGE 65536U
#define NW_CONTROL_HEADER_SIZE 40U
#define NW_CONTROL_GET_SESSION 1
enum nw_control_status {
	NW_CONTROL_OK, NW_CONTROL_INVALID, NW_CONTROL_BUSY, NW_CONTROL_NOT_READY,
	NW_CONTROL_AUTH_FAILED, NW_CONTROL_TIMED_OUT, NW_CONTROL_UNSUPPORTED,
	NW_CONTROL_NO_MEMORY, NW_CONTROL_NOT_FOUND, NW_CONTROL_DRIVER_FAILED,
	NW_CONTROL_STALE, NW_CONTROL_STATUS_MAX
};
#endif /* NW_CONTROL_H */

#ifndef NW_CONTROL_ENDPOINT_H
#define NW_CONTROL_ENDPOINT_H
enum nw_control_send_result { NW_CONTROL_SEND_OK, NW_CONTROL_SEND_AGAIN, NW_CONTROL_SEND_CLOSED };
struct nw_control_transport {
	void *context;
	int (*send)(void *context, uint64_t session, const void *bytes, size_t length);
	void (*wake)(void *context);
};
struct nw_control_stats {
	uint64_t accepted, dispatched, replies, events, malformed, stale_sessions, rx_full, tx_full, send_retries;
	size_t rx_bytes, tx_bytes;
	unsigned rx_items, tx_items;
	uint64_t connections, disconnections, active_session;
	unsigned last_operation, last_status;
};
int  nw_wifi_control_transport_set(const struct nw_control_transport *transport);
int  nw_wifi_control_attach(uint64_t *session);
void nw_wifi_control_detach(uint64_t session);
int  nw_wifi_control_receive(uint64_t session, size_t length, int (*reader)(void *, void *, size_t), void *context);
void nw_wifi_control_writable(uint64_t session);
void nw_wifi_control_stats_get(struct nw_control_stats *stats);
#endif /* NW_CONTROL_ENDPOINT_H */

/* ---- Stage 1 (wuji_wifi_pcie.cpp) -> Stage 2 (wuji_wifi_stage2.cpp) Handoff ---- */
enum wuji_wifi_mode {
	WUJI_WIFI_MODE_OFF    = 0,
	WUJI_WIFI_MODE_STAGE1 = 1, /* PCIe0 link + EP 17cb:110e + BAR0 + SMMU only */
	WUJI_WIFI_MODE_STAGE2 = 2, /* Stage 2a: LUN4 FW + DMA + iMSI + MHI/QMI + direct scan */
	WUJI_WIFI_MODE_STAGE3 = 3, /* Stage 2b: Full iPadOS 27 en0 + IO80211 + wpa_supplicant */
};

struct wuji_wifi_pcie_handoff {
	volatile uint8_t *dm_core_va;   /* SM8850 PCIe0 DBI @ 0x0400000000 (DesignWare iMSI 0x820..0x830) */
	volatile uint8_t *ep_cfg_va;    /* Endpoint PCIe config space (4 KiB via iATU CFG0) */
	volatile uint8_t *bar0_va;      /* Endpoint BAR0 MMIO (2 MiB @ 0x40400000) */
	uint32_t          bar0_size;
	uint16_t          device_id;    /* 0x110e */
	uint16_t          ep_pcie_cap;  /* Cap ID 0x10 offset inside EP config space */
	uint16_t          ep_msi_cap;   /* Cap ID 0x05 offset inside EP config space */
	uint16_t          smmu_slot;
	uint16_t          smmu_bank;
	int (*enable_bus_master)(bool enable); /* Toggles RP + EP CMD bit 2 after SMMU/DMA/iMSI armed */
};

/*
 * Synchronously derive deterministic Wuji MAC from /chosen/unique-chip-id and
 * publish /chosen/mac-address-wifi0 + /arm-io/wlan/local-mac-address before
 * wifid launches (called at early boot when wuji-wifi >= 3).
 */
void   wuji_wifi_board_mac(uint8_t out[6]);
void   wuji_wifi_stage2_publish_mac_early(void);

/*
 * Bring up Stage 2a (mode == 2) or Stage 2b (mode >= 3) on top of a live
 * Stage 1 PCIe0 link handoff. Idempotent; returns 0 on success.
 */
int    wuji_wifi_stage2_start(unsigned mode, const struct wuji_wifi_pcie_handoff *handoff);

/* Symmetrically stop Stage 2 worker, iMSI, Bus Master, kern_control, and DMA arena. */
void   wuji_wifi_stage2_stop(const char *reason);

/* Trigger a Stage 2a direct AP scan (or Stage 2b scan if supplicant attached). */
int    wuji_wifi_stage2_scan(void);

/* Wake the wireless worker thread immediately (called from TX / kern_control). */
void   wuji_wifi_stage2_wake(void);

/* Formatted logging routed into Wuji boot log + console. */
void   wuji_wifi_stage2_logf(int level, const char *fmt, ...) __attribute__((format(printf, 2, 3)));

/* Boot-time UFS LUN4 readiness wait budget (wuji_ufs verified-root scan takes ~66s). */
#define WUJI_WIFI_LUN4_WAIT_MAX_MS   120000U
#define WUJI_WIFI_LUN4_WAIT_STEP_MS    1000U

enum wuji_wifi_wait_action {
	WUJI_WAIT_DONE    = 0,
	WUJI_WAIT_RETRY   = 1,
	WUJI_WAIT_STOPPED = 2,
	WUJI_WAIT_TIMEOUT = 3,
	WUJI_WAIT_FAIL    = 4,
};

static inline enum wuji_wifi_wait_action
wuji_wifi_lun4_wait_step(bool ready, bool retryable, bool stop_req,
                         uint32_t waited_ms, uint32_t max_ms, uint32_t step_ms,
                         uint32_t *sleep_ms_out)
{
	if (sleep_ms_out) *sleep_ms_out = 0U;
	if (ready) return WUJI_WAIT_DONE;
	if (stop_req) return WUJI_WAIT_STOPPED;
	if (!retryable) return WUJI_WAIT_FAIL;
	if (waited_ms >= max_ms) return WUJI_WAIT_TIMEOUT;
	uint32_t rem = max_ms - waited_ms;
	uint32_t s   = (step_ms == 0U || step_ms > rem) ? rem : step_ms;
	if (sleep_ms_out) *sleep_ms_out = s;
	return WUJI_WAIT_RETRY;
}

/* Control socket org.unixnu.wifi.control accepts clients only once WMI+en0 are up. */
static inline bool
wuji_wifi_ctl_ready(unsigned mode, uint32_t nw_stage, bool net_started)
{
	return mode >= WUJI_WIFI_MODE_STAGE3 && nw_stage >= 4U && net_started;
}

/* Compact one-line status and multi-line AP scan dump for USB diag console. */
size_t wuji_wifi_stage2_format_status(char *buf, size_t len);
size_t wuji_wifi_stage2_format_scan(char *buf, size_t len);

#ifdef __cplusplus
}
#endif

#endif /* WUJI_WIFI_STAGE2_H */
