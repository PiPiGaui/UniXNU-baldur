/* SPDX-License-Identifier: GPL-2.0 */
/* TB323FU S5KJNS. Four-lane RAW10, 19.2 MHz input, 672 MHz link.
 * The board table in BaldurCamSensorTables.h concatenates the reset,
 * initialization and 4080x3072 sequences from tb323fu-linux 0045. */
#ifndef BALDUR_S5KJNS_H
#define BALDUR_S5KJNS_H

#include "BaldurCamMode.h"

/* On this board 0x0000 reads ee 38 immediately after RESET deassertion.
 * The initialization sequence restores 38 ee. Other registers are BE16. */
static inline uint16_t baldur_s5kjns_id(uint16_t raw)
{
	return raw == 0xee38U ? BALDUR_CAM_REAR_CHIP_ID : raw;
}

static inline bool
baldur_s5kjns_prepare(const QcomCamOps *io, uint32_t region, struct BaldurSensorMode *st)
{
	const uint32_t master = BALDUR_CAM_REAR_CCI_MASTER;
	const uint8_t addr = BALDUR_CAM_REAR_I2C_ADDR;
	const unsigned count = sizeof(kBaldurS5kjnsInit) / sizeof(kBaldurS5kjnsInit[0]);
	const struct BaldurCamReg controls[] = {
		{ 0x0100, 0, 2 }, { 0x0600, 2, 2 } /* standby, internal colour bars */
	};
	const struct BaldurCamReg verify[] = {
		{ BALDUR_CAM_REAR_CHIP_ID_REG, BALDUR_CAM_REAR_CHIP_ID, 2 },
		{ 0x0100, 0, 2 }, { 0x0114, 0x0301, 2 }, { 0x034c, 4080, 2 },
		{ 0x034e, 3072, 2 }, { 0x0340, 3184, 2 }, { 0x0342, 5840, 2 },
		{ 0x0600, 2, 2 }
	};
	if (!io || !io->udelay || !st) return false;
	memset(st, 0, sizeof(*st));
	for (unsigned i = 0; i < count; ++i) {
		const struct BaldurCamReg *r = &kBaldurS5kjnsInit[i];
		if (!baldur_sensor_write(io, region, master, addr, r, st)) return false;
		if (i == 5) io->udelay(io->ctx, 15000);  /* reset ends with 0x6010 */
		if (i == 47) io->udelay(io->ctx, 5000);  /* init ends with 0xb134 */
	}
	for (unsigned i = 0; i < sizeof(controls) / sizeof(controls[0]); ++i)
		if (!baldur_sensor_write(io, region, master, addr, &controls[i], st)) return false;
	return baldur_sensor_verify(io, region, master, addr, verify, sizeof(verify) / sizeof(verify[0]), st);
}
/* Verify internal bars again immediately before arming the receiver. */
static inline uint32_t
baldur_s5kjns_bars(const QcomCamOps *io)
{
	const uint32_t m = BALDUR_CAM_REAR_CCI_MASTER;
	const uint8_t a = BALDUR_CAM_REAR_I2C_ADDR;
	uint32_t rc = qcom_cam_cci_write_reg(io, 0, m, a, 0x6028, 0x4000, 2);
	if (rc) return rc;
	uint8_t pattern[2] = {0, 0};
	rc = qcom_cam_cci_read_reg(io, 0, m, a, 0x0600, 2, pattern, 2);
	if (rc) return rc;
	return (pattern[0] == 0 && pattern[1] == 2) ? 0 : CCI2_ERR_BAD_ARG;
}

static inline uint32_t
baldur_s5kjns_stream(const QcomCamOps *io, bool enable)
{
	const uint32_t m = BALDUR_CAM_REAR_CCI_MASTER;
	const uint8_t a = BALDUR_CAM_REAR_I2C_ADDR;
	uint32_t rc = qcom_cam_cci_write_reg(io, 0, m, a, 0x0100, enable ? 0x0100 : 0, 2);
	if (enable) return rc;
	for (unsigned i = 0; i < 20; ++i) {
		uint8_t count = 0;
		io->udelay(io->ctx, 5000);
		uint32_t err = qcom_cam_cci_read_reg(io, 0, m, a, 0x0005, 2, &count, 1);
		if (!err && count == 0xff) return rc;
	}
	return rc ? rc : CCI2_ERR_TIMEOUT;
}
#endif
