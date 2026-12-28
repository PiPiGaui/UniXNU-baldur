/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Lenovo Legion Tab Y700 Gen 5 (TB323FU / baldur, SM8850P / Kaanapali)
 * Shared Platform IPC, Power Manager, SPMI/RPMh/TLMM, GENI I2C, UFS LUN 4
 * Read-Only Firmware Loader, and Oryon SCMI CPUFreq Public C API.
 */
#ifndef BALDUR_PLATFORM_IPC_H
#define BALDUR_PLATFORM_IPC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Shared Apps RSC DRV2 (0x18920000) & AOSS QMP (0x0C300000) atomic locks */
extern volatile uint32_t baldur_rpmh_drv2_owner;
extern volatile uint32_t baldur_aoss_qmp_owner;

/* Shared SM8850P IPCC (0x01106000, GIC SPI 246 / INTID 278) Demux Hub */
typedef void (*baldur_ipcc_handler_t)(void *ctx, uint16_t client, uint16_t signal);
int  baldur_ipcc_ensure_init(void);
int  baldur_ipcc_register(uint16_t client, uint16_t signal,
                          baldur_ipcc_handler_t fn, void *ctx);
void baldur_ipcc_unregister(uint16_t client, uint16_t signal,
                            baldur_ipcc_handler_t fn, void *ctx);
int  baldur_ipcc_send(uint16_t client, uint16_t signal);
void baldur_ipcc_get_stats(uint32_t *irqs, uint32_t *unhandled, uint32_t *storm_masked);
int  baldur_aoss_qmp_send_msg(const char *msg, uint32_t timeout_ms);

enum BaldurProxyStage {
	kBaldurAdspPre, kBaldurAdspOn, kBaldurAdspEnd,
	kBaldurCdspPre, kBaldurCdspOn, kBaldurCdspEnd, kBaldurProxyCount
};
void baldur_sleep_proxy_record(enum BaldurProxyStage stage);

/* ADSP cold-boot serialization state shared with WCN/Wi-Fi boot worker:
 * 0 = off/not scheduled, 1 = cold-booting (PAS/RPMh active), 2 = settled (ready or failed). */
uint32_t baldur_adsp_boot_state(void);
void     baldur_adsp_set_boot_state(uint32_t state);

/* Shared telemetry counters updated by Touch & Display drivers for CPUFreq governor */
extern volatile uint32_t baldur_input_touch_events;
extern volatile uint32_t baldur_screen_state; /* bit 0 = screen OFF */
void baldur_pm_state_notify(void);

/* Unified kernel logger */
__attribute__((format(printf, 1, 2))) void baldur_boot_log(const char *fmt, ...);

/* Platform IPC bootstrap (called once from Macos27Services) */
void   baldur_platform_ipc_start(void);
/* Read-only boot reset reason logger (SPMI v8 Observer PON/SDAM2 + SMEM item 403). */
void   baldur_log_boot_reset_reason_once(void);
size_t baldur_get_boot_reset_reason(char *buf, size_t cap);

/* ---- Refcounted WCN7860 Power Manager (Wi-Fi 7 + Bluetooth 6.0) ---- */
enum baldur_wcn_radio {
	BALDUR_WCN_WLAN = 0U,
	BALDUR_WCN_BT   = 1U,
};

#define BALDUR_WCN_OWNER_WLAN (1U << BALDUR_WCN_WLAN)
#define BALDUR_WCN_OWNER_BT   (1U << BALDUR_WCN_BT)

int      baldur_wcn_power_get(unsigned radio);
int      baldur_wcn_power_put(unsigned radio);
unsigned baldur_wcn_power_owners(void);
uint32_t baldur_wcn_power_rail_mask(void);
int      baldur_wcn_set_bt_en(bool high);
int      baldur_wcn_vote_pcie0_phy_rails(uint32_t *mask_out);

/* ---- Generic SM8850P RPMh VRM / Clock Voter & SPMI v8 EE0 GPIO ---- */
int baldur_rpmh_vote_vrm(const char *name, const char *alt_name,
                         uint32_t mv, uint32_t mode, bool enable);
int baldur_rpmh_vote_clk(const char *name, const char *alt_name, bool enable);
/* Serialized DP worker only. Release after restoring the original MDP clock,
 * including cleanup of an unsuccessful boost. May sleep. */
bool baldur_rpmh_mdp_boost(bool enable);
int baldur_rpmh_vote_audio_rails(uint32_t *mask_out);
int baldur_rpmh_vote_usb_rails(uint32_t *mask_out);
int baldur_rpmh_vote_camera_rails(bool rear, bool enable);
/* Isolated front GC08A8 sensor rails ONLY (L16B_E0, L18B_E0, L10B_E0 + C11A_E0).
 * Never touches shared L1D_E0 / L3D_E0 / L11B_E0 / L3I_E0 rails! */
int baldur_rpmh_vote_cam_front_isolated_rails(bool enable);
/* Caller holds the camera lock. Never vote on the panel's L11B or the PHY here. */
int baldur_rpmh_vote_cam_rear_sensor_rails(bool enable, uint32_t *mask);
/* Shared refcounted MMCX/MXC >= NOM + MMNOC MM1 vote for CAMCC TITAN_TOP_GDSC. */
int baldur_rpmh_vote_camcc_rails(bool enable);
int baldur_rpmh_vote_video_rails(bool enable);
int baldur_rpmh_gmu_read(uint32_t *cx, uint32_t *mx);
/* CDSP proxy rails: xo.lvl + cx.lvl (>=NOM) + shared refcounted mxc.lvl (>=NOM) + nsp.lvl.
 * On disable (SMP2P HANDOVER), drops nsp.lvl->0 and releases CDSP mxc refcount without lowering
 * active Video/Cam or ever writing cx.lvl=0. */
int baldur_rpmh_vote_cdsp_proxy(bool enable);
/* Strictly read-only cmd-db / SPMI / TLMM / GCC inspection helpers (zero hardware writes). */
uint32_t baldur_cmddb_lookup(const char *name, const char *alt_name);
int baldur_spmi_probe_channel(uint32_t bus, uint32_t ppid, uint32_t *apid_out,
                              uint32_t *owner_out, uint8_t *type_out, uint8_t *sub_out);
int baldur_tlmm_read_cfg(uint32_t pin, uint32_t *cfg_out, uint32_t *inout_out);
int baldur_gcc_read32(uint32_t off, uint32_t *val_out);

/* SPMI v8 EE0 GPIO helper with mandatory PERPH_TYPE==0x10 safety check */
int baldur_spmi_set_gpio(uint32_t bus, uint32_t ppid, uint8_t vin,
                         uint8_t out_src, bool is_alt_func);
/* Extended SPMI v8 EE0 GPIO control: explicit 0x44 OUT_SRC (e.g. func2=3, low=0, high=0x80)
 * and explicit 0x46 EN_CTL (enable=true -> 0x80, enable=false -> 0x00). */
int baldur_spmi_config_gpio_ex(uint32_t bus, uint32_t ppid, uint8_t vin,
                               uint8_t out_src, bool enable);
/* Read-only SPMI v8 observer register read (cached mapping for PON/sensor polling). */
int baldur_spmi_read8(uint32_t bus, uint32_t ppid, uint8_t reg, uint8_t *val_out);
/* HLOS EE0-verified SPMI v8 channel 1-byte register write (e.g. PMIH0108 eUSB2 repeater). */
int baldur_spmi_write8(uint32_t bus, uint32_t ppid, uint8_t reg, uint8_t val);

/* ---- TLMM GPIO / Pinmux helper (handles SM8850 eGPIO BIT(11)/BIT(12)) ---- */
int  baldur_tlmm_config_gpio(uint32_t pin, bool output, bool high,
                             uint32_t pull, uint32_t drv_str);
int  baldur_tlmm_config_func(uint32_t pin, uint32_t func,
                             uint32_t pull, uint32_t drv_str);
/* TLMM function pinmux with optional SM8850 strong I2C pull-up (BIT(13)) & save/restore. */
int  baldur_tlmm_config_i2c_func(uint32_t pin, uint32_t func, uint32_t pull,
                                 uint32_t drv_str, bool strong_pull, uint32_t *saved_cfg_out);
int  baldur_tlmm_restore_cfg(uint32_t pin, uint32_t saved_cfg);
int  baldur_tlmm_set_out(uint32_t pin, bool high);
int  baldur_tlmm_read_in(uint32_t pin);

/* ---- Shared Apps-SMMU (0x15000000) Mutex & CB Software Reservations ---- */
enum baldur_smmu_cb_owner {
	BALDUR_SMMU_OWNER_FREE = 0U,
	BALDUR_SMMU_OWNER_DPU  = 1U,
	BALDUR_SMMU_OWNER_IRIS = 2U,
	BALDUR_SMMU_OWNER_CDSP = 3U,
	BALDUR_SMMU_OWNER_CAMERA = 4U,
};

int      baldur_apps_smmu_lock(void);
void     baldur_apps_smmu_unlock(void);
void     baldur_apps_smmu_reserve_cb(uint32_t bank, uint32_t owner);
void     baldur_apps_smmu_release_cb(uint32_t bank, uint32_t owner);
uint32_t baldur_apps_smmu_cb_owner(uint32_t bank);

/* ---- Kernel-level Polled GENI I2C Bus Manager (I2C4 Audio, I2C5 FSA4480, I2C12 Backlight) ---- */
enum baldur_i2c_bus_id {
	BALDUR_I2C_BUS_4_AUDIO     = 0U, /* QUP1 SE4 0x00A90000 (AW882xx @ 0x34/0x37) */
	BALDUR_I2C_BUS_5_USBC      = 1U, /* QUP1 SE5 0x00A94000 (FSA4480 @ 0x43/0x42) */
	BALDUR_I2C_BUS_12_BACKLIGHT = 2U, /* QUP2 SE4 0x00890000 (AW99706 @ 0x76) */
	BALDUR_I2C_BUS_COUNT       = 3U,
};

int baldur_i2c_ensure_bus(unsigned bus_id, uint32_t khz);
int baldur_i2c_probe(unsigned bus_id, uint8_t addr);
int baldur_i2c_write(unsigned bus_id, uint8_t addr, const uint8_t *tx, size_t len);
int baldur_i2c_read(unsigned bus_id, uint8_t addr, uint8_t *rx, size_t len);
int baldur_i2c_write_read(unsigned bus_id, uint8_t addr,
                          const uint8_t *tx, size_t tx_len,
                          uint8_t *rx, size_t rx_len);
int baldur_i2c_reg_write8(unsigned bus_id, uint8_t addr, uint8_t reg, uint8_t val);
int baldur_i2c_reg_read8(unsigned bus_id, uint8_t addr, uint8_t reg, uint8_t *val_out);
int baldur_i2c_reg_write16_be(unsigned bus_id, uint8_t addr, uint8_t reg, uint16_t val);
int baldur_i2c_reg_read16_be(unsigned bus_id, uint8_t addr, uint8_t reg, uint16_t *val_out);

/* ---- Strictly Read-Only UFS LUN 4 Firmware Loader (modem_a/b & bluetooth_a/b) ---- */
/* Caller frees *out_buf with IOFreeData(*out_buf, *out_len). */
int baldur_ufs_read_modem_file(const char *path, uint8_t **out_buf, size_t *out_len);
int baldur_ufs_read_wifi_fw(const char *fw_key, uint8_t **out_buf, size_t *out_len);
int baldur_ufs_read_bt_fw(const char *req_name, uint8_t **out_buf, size_t *out_len);
int baldur_ufs_read_vendor_fw(const char *fw_name, uint8_t **out_buf, size_t *out_len);
int baldur_ufs_read_dsp_fw(const char *rel_path, uint8_t **out_buf, size_t *out_len);

/* First thermal tier in whole degrees C. Both values must be 55..120, or
 * (0, 0) to restore 110/110. Invalid pairs leave the live policy unchanged. */
int      baldur_thermal_configure(uint32_t cpu_c, uint32_t gpu_c);
uint32_t baldur_thermal_settings(void);  /* cpu_c | (gpu_c << 8) */
int32_t  baldur_cpu_temp_dc(void);       /* hottest TSENS point in 0.1 C, -1000 if unavailable */
uint32_t baldur_cpu_thermal_tier(void);  /* 0..3, latest governor sample */

/* ---- Persistent Warm-Reset Flight Recorder (0xAF000000 in UEFI NoHob DBI_Dump) ---- */
size_t baldur_get_last_flight(char *buf, size_t cap);
void   baldur_flight_record_heartbeat(uint64_t uptime_ms,
                                      int32_t cpu_dc, int32_t gpu_dc,
                                      uint32_t d0_mhz, uint32_t d1_mhz,
                                      uint32_t gpu_cap_mhz,
                                      uint32_t cpu_tier, uint32_t gpu_tier,
                                      int32_t batt_mv, int32_t batt_ma,
                                      int ext_pwr, uint32_t eff_mode);
void   baldur_flight_record_panic(const uint8_t *ring, uint32_t ring_pos, uint32_t ring_cap);

/* ---- SM8850P Oryon Dual-Cluster SCMI CPUFreq ---- */
void   baldur_cpufreq_schedule_start(void);
void   baldur_cpufreq_kick_touch(void);
void   baldur_cpufreq_wake_now(void);
void   baldur_cpufreq_camera_convert(bool active);
void   baldur_cpufreq_vm(bool active);
void   baldur_cpufreq_set_mode(uint32_t mode);
size_t baldur_cpufreq_format_diag(char *buf, size_t cap);

/* ---- SM8850P CPUCP SCMI MEMLAT, Opt-In Per-Core PSCI C4 Retention & Sleep/PowerOff ---- */
int      baldur_cpucp_telemetry_base(uint64_t *base);
void     baldur_memlat_schedule_start(void);
void     baldur_c4_prepare(void);
int      baldur_c4_get(void);
int      baldur_c4_set(int mode);
int      baldur_c4_auto_get(void);
int      baldur_c4_auto_set(int mode);
void     baldur_c4_auto_update(bool screen_off, bool low_power);
uint32_t baldur_c4_mask_get(void);
int      baldur_c4_mask_set(uint32_t mask);
size_t   baldur_c4_stats(char *buf, size_t cap);
size_t   baldur_hypervisor_status(char *buf, size_t cap);
int      baldur_vm_pool(int value);
int      baldur_vm_wake_irq(int value);
int      baldur_rm_probe(int mode, char *buf, size_t cap);
struct BaldurVmRequest;
struct BaldurVmReply;
int      baldur_vm_run(const struct BaldurVmRequest *in, struct BaldurVmReply *out,
                       char *buf, size_t cap);
int      baldur_linux_run(uint8_t **packet, size_t bytes, struct BaldurVmReply *out,
                          char *buf, size_t cap);
bool     baldur_poweroff_ready(void);
int      baldur_power_mode_get(void); /* 0=auto, 1=low power, 2=high power */

/* R170: Unified Display-Sleep / Lock request channel (Apple Menu Sleep & Power Button tap). */
#define BALDUR_SLEEP_REQ_LOCK  (1U << 0) /* Short power tap: lock screen + display sleep */
#define BALDUR_SLEEP_REQ_MENU  (1U << 1) /* Apple Menu Sleep / pmset sleepnow: display sleep */
void     baldur_request_display_sleep(bool lock_screen);
void     baldur_on_demand_sleep_request(uint32_t reason);
void     baldur_sleep_start(void);
bool     baldur_system_is_sleeping(void);

#ifdef __cplusplus
}
#endif

#endif /* BALDUR_PLATFORM_IPC_H */
