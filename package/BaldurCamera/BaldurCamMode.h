/* SPDX-License-Identifier: GPL-2.0 */
#ifndef BALDUR_CAM_MODE_H
#define BALDUR_CAM_MODE_H

#include <stdbool.h>
#include <string.h>
#include "../BaldurHardware.h"
#include "BaldurCamSensorTables.h"
#include "QcomCamCci.h"

struct BaldurSensorMode {
	uint32_t completed, bus_rc;
	uint16_t reg, expected, observed;
	uint16_t width, height, vts;
	uint8_t lanes, stream;
};

static inline bool
baldur_sensor_write(const QcomCamOps *io, uint32_t region, uint32_t master, uint8_t addr,
                    const struct BaldurCamReg *r, struct BaldurSensorMode *st)
{
	st->reg = r->reg;
	st->expected = r->val;
	st->bus_rc = qcom_cam_cci_write_reg(io, region, master, addr, r->reg, r->val, r->width);
	if (st->bus_rc) return false;
	++st->completed;
	return true;
}

static inline bool
baldur_sensor_verify(const QcomCamOps *io, uint32_t region, uint32_t master, uint8_t addr,
                     const struct BaldurCamReg *verify, unsigned count, struct BaldurSensorMode *st)
{
	for (unsigned i = 0; i < count; ++i) {
		uint8_t b[2] = { 0, 0 };
		const struct BaldurCamReg *r = &verify[i];
		st->reg = r->reg;
		st->expected = r->val;
		st->bus_rc = qcom_cam_cci_read_reg(io, region, master, addr, r->reg, 2, b, r->width);
		if (st->bus_rc) return false;
		st->observed = r->width == 1 ? b[0] : (uint16_t)(((uint16_t)b[0] << 8) | b[1]);
		switch (r->reg) {
		case 0x0100: st->stream = b[0]; break;
		case 0x0114: st->lanes = b[0] + 1; break;
		case 0x034c: st->width = st->observed; break;
		case 0x034e: st->height = st->observed; break;
		case 0x0340: st->vts = st->observed; break;
		}
		if (st->observed != st->expected) return false;
	}
	st->reg = st->expected = st->observed = 0;
	return true;
}
#endif
