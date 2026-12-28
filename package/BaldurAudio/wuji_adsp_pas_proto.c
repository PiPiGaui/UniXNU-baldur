/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Lenovo Legion Y700 Wuji (TB324ZC / SM8850) Hexagon ADSP PAS pure-C protocol
 * and validation implementation (-mgeneral-regs-only, zero FP/SIMD).
 */
#include "wuji_adsp_pas_proto.h"

struct wuji_adsp_boot_policy
wuji_adsp_resolve_policy(uint32_t adsp_arg,
                         bool has_adsp_ro, uint32_t adsp_ro,
                         bool has_sns_arg, uint32_t sns_arg)
{
	struct wuji_adsp_boot_policy pol = { false, false, false, 0U };
	if (adsp_arg == 0U) {
		return pol;
	}
	pol.enabled = true;
	if (has_adsp_ro && adsp_ro != 0U) {
		pol.read_only = true;
		pol.boot_pas  = false;
		pol.sns_mode  = 0U;
		return pol;
	}
	pol.boot_pas = true;
	if (has_sns_arg) {
		pol.sns_mode = (sns_arg > 2U) ? 2U : sns_arg;
	} else {
		/* wuji-adsp=1: PAS + GLINK probe; wuji-adsp=2: full SNS IMU live rotation */
		pol.sns_mode = (adsp_arg >= 2U) ? 2U : 0U;
	}
	return pol;
}

int
wuji_adsp_validate_dtb_mdt(const QcomMdtImage *img)
{
	return qcom_mdt_validate_region(img, WUJI_PA_ADSP_DTB, WUJI_SZ_ADSP_DTB);
}

int
wuji_adsp_validate_adsp_mdt(const QcomMdtImage *img)
{
	return qcom_mdt_validate_region(img, WUJI_PA_ADSP, WUJI_SZ_ADSP);
}

bool
wuji_adsp_pa_is_normal_nc(uint64_t pa, uint64_t len)
{
	if (len == 0ULL || pa > UINT64_MAX - len) {
		return false;
	}
	const uint64_t end = pa + len;
	/* cmd-db (0x81C60000..0x81C80000) + SMEM (0x81D00000..0x81F00000) */
	if (pa >= WUJI_PA_CMD_DB && end <= (WUJI_PA_SMEM + WUJI_SZ_SMEM)) {
		return true;
	}
	/* ADSP DTB (0xA1380000..0xA1400000) + ADSP carveout (0xA1400000..0xA5A00000) */
	if (pa >= WUJI_PA_ADSP_DTB && end <= (WUJI_PA_ADSP + WUJI_SZ_ADSP)) {
		return true;
	}
	return false;
}

int
wuji_adsp_plan_rpmh(const uint8_t *cmd_db, size_t cmd_db_bytes,
                    struct wuji_adsp_rpmh_plan *out)
{
	if (!cmd_db || !out || cmd_db_bytes < 144U) {
		return QcomRpmhArgument;
	}
	*out = (struct wuji_adsp_rpmh_plan){ 0 };

	int rc = qcom_cmd_db_find(cmd_db, cmd_db_bytes, "lcx.lvl", &out->lcx);
	if (rc != QcomRpmhOk) return rc;
	rc = qcom_cmd_db_find(cmd_db, cmd_db_bytes, "lmx.lvl", &out->lmx);
	if (rc != QcomRpmhOk) return rc;
	rc = qcom_rpmh_level_index(&out->lcx, 0xFFFFFFFFU, &out->lcx_max_idx);
	if (rc != QcomRpmhOk) return rc;
	rc = qcom_rpmh_level_index(&out->lmx, 0xFFFFFFFFU, &out->lmx_max_idx);
	if (rc != QcomRpmhOk) return rc;

	/* Optional xo.lvl ARC vote */
	if (qcom_cmd_db_find(cmd_db, cmd_db_bytes, "xo.lvl", &out->xo) == QcomRpmhOk &&
	    qcom_rpmh_level_index(&out->xo, 0xFFFFFFFFU, &out->xo_max_idx) == QcomRpmhOk) {
		out->has_xo = 1U;
	}

	/* Optional SM8850 ADSP interconnect BCM votes (rproc_ddr + crypto_ddr) */
	static const char *const kBcmNames[4] = { "LP0", "MC0", "SH0", "SN0" };
	for (unsigned i = 0U; i < 4U; ++i) {
		QcomRpmhResource r;
		if (qcom_cmd_db_find(cmd_db, cmd_db_bytes, kBcmNames[i], &r) == QcomRpmhOk) {
			out->bcm[out->bcm_count++] = r;
			/* Missing optional resources compact the array. Never infer LP0
			 * from bcm[0] or release an address shared with another vote. */
			if (i == 0U) out->lp0_addr = r.address;
			else if (r.address == out->lp0_addr) out->lp0_addr = 0U;
		}
	}
	if (out->lp0_addr == out->lcx.address || out->lp0_addr == out->lmx.address ||
	    (out->has_xo && out->lp0_addr == out->xo.address)) out->lp0_addr = 0U;
	return QcomRpmhOk;
}

uint32_t
wuji_adsp_lp0_release_addr(const struct wuji_adsp_rpmh_plan *plan,
                           uint32_t slave_bits, bool boot_voted)
{
	if (!plan || !boot_voted || !(slave_bits & WUJI_ADSP_SMP2P_HANDOVER) ||
	    (slave_bits & WUJI_ADSP_SMP2P_FATAL)) return 0U;
	return plan->lp0_addr;
}
