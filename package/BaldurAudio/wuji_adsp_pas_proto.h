/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Lenovo Legion Y700 Wuji (TB324ZC / SM8850) Hexagon ADSP PAS pure-C protocol
 * and validation layer (freestanding C11, -mgeneral-regs-only, ASan+UBSan tested).
 */
#ifndef WUJI_ADSP_PAS_PROTO_H
#define WUJI_ADSP_PAS_PROTO_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "wuji_adsp_iface.h"
#include "wuji_qcom_mdt.h"
#include "wuji_qcom_rpmh.h"

#ifdef __cplusplus
extern "C" {
#endif

/* SM8850 ADSP BCM vote encoding verified from canoe_v2.dts rproc_ddr/crypto_ddr
 * and live SM8850 silicon bring-up: valid | commit | x=0x400 | y=0x400. */
#define WUJI_ADSP_BCM_VOTE_ON  ((1U << 30) | (1U << 29) | (0x400U << 14) | 0x400U)
/* The last command in a zero-bandwidth BCM batch commits with VALID clear. */
#define WUJI_ADSP_BCM_VOTE_OFF (1U << 30)

/* Shared RPMh DRV2 & AOSS QMP CAS lock owner tag ('ADSP') */
#define WUJI_ADSP_LOCK_OWNER   0x41445350U

/* SM8850 ADSP SMEM/SMP2P/GLINK item IDs & PID */
#define WUJI_ADSP_REMOTE_PID     2U
#define WUJI_ADSP_ITEM_SMP2P_IN  443U
#define WUJI_ADSP_ITEM_SMP2P_OUT 429U
#define WUJI_ADSP_ITEM_CRASH     423U
#define WUJI_ADSP_ITEM_GLINK_DSC 478U
#define WUJI_ADSP_ITEM_GLINK_TX  479U
#define WUJI_ADSP_ITEM_GLINK_RX  480U
#define WUJI_ADSP_GLINK_FIFO_SZ  0x4000U /* 16 KiB */

/* SMP2P slave-kernel status bits */
#define WUJI_ADSP_SMP2P_FATAL     (1U << 0)
#define WUJI_ADSP_SMP2P_READY     (1U << 1)
#define WUJI_ADSP_SMP2P_HANDOVER  (1U << 2)
#define WUJI_ADSP_SMP2P_STOP_ACK  (1U << 3)

/* Resolved boot-arg execution policy */
struct wuji_adsp_boot_policy {
	bool enabled;       /* true if wuji-adsp >= 1 */
	bool read_only;     /* true if wuji-adsp-ro=1 (survey only, zero hardware writes) */
	bool boot_pas;      /* true if PAS cold boot + GLINK should run */
	uint32_t sns_mode;  /* 0=off, 1=probe/FastRPC only, 2=full QMI SNS IMU streaming */
};

/*
 * Resolve boot policy from kernel boot-args:
 *   - wuji-adsp=0 (or unset): 100% inert (enabled=false, boot_pas=false, sns_mode=0)
 *   - wuji-adsp=1: PAS cold boot + GLINK probe (sns_mode=0 unless wuji-sns explicitly set);
 *                  if wuji-adsp-ro=1, stops after read-only survey.
 *   - wuji-adsp=2: PAS cold boot + GLINK + full SNS IMU live rotation
 *                  (sns_mode defaults to 2 unless overridden by wuji-sns=0|1|2).
 */
struct wuji_adsp_boot_policy wuji_adsp_resolve_policy(uint32_t adsp_arg,
                                                      bool has_adsp_ro, uint32_t adsp_ro,
                                                      bool has_sns_arg, uint32_t sns_arg);

/* Strict carveout validation against exact verified Wuji TB324ZC regions:
 *   - adsp_dtb: 0xA1380000, size 0x00080000 (512 KiB)
 *   - adsp:     0xA1400000, size 0x04600000 (exact 70.00 MiB)
 * Returns QcomMdtOk (0) only if all PT_LOAD segments & rounded span fit strictly inside. */
int wuji_adsp_validate_dtb_mdt(const QcomMdtImage *img);
int wuji_adsp_validate_adsp_mdt(const QcomMdtImage *img);

/*
 * Check whether physical address range [pa, pa + len) lies inside one of the
 * SM8850 ADSP Normal-NC carveouts (cmd-db/SMEM 0x81C60000..0x81F00000 or
 * ADSP DTB+ADSP 0xA1380000..0xA5A00000). Mirrors the XNU pmap.c Normal-NC rule.
 */
bool wuji_adsp_pa_is_normal_nc(uint64_t pa, uint64_t len);

/* Look up all SM8850 ADSP proxy resources in cmd-db (lcx.lvl, lmx.lvl, xo.lvl, LP0/MC0/SH0/SN0). */
struct wuji_adsp_rpmh_plan {
	QcomRpmhResource lcx;
	QcomRpmhResource lmx;
	QcomRpmhResource xo;
	QcomRpmhResource bcm[4]; /* LP0, MC0, SH0, SN0 */
	uint32_t         lp0_addr; /* zero when absent or aliased */
	uint32_t         lcx_max_idx;
	uint32_t         lmx_max_idx;
	uint32_t         xo_max_idx;
	uint8_t          has_xo;
	uint8_t          bcm_count;
};

int wuji_adsp_plan_rpmh(const uint8_t *cmd_db, size_t cmd_db_bytes,
                        struct wuji_adsp_rpmh_plan *out);

/* Only a completed boot request on the LPASS-only path can be retired. */
uint32_t wuji_adsp_lp0_release_addr(const struct wuji_adsp_rpmh_plan *plan,
                                    uint32_t slave_bits, bool boot_voted);

#ifdef __cplusplus
}
#endif

#endif /* WUJI_ADSP_PAS_PROTO_H */
