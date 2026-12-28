/* SPDX-License-Identifier: GPL-2.0 */
/* GC08A8, 19.2 MHz, four data lanes. Program in standby until the
 * receiver and its DMA buffers are ready. Board sequence from 0045. */
#ifndef BALDUR_GC08A8_H
#define BALDUR_GC08A8_H

#include <stdbool.h>
#include <string.h>
#include "../BaldurHardware.h"
#include "BaldurCamSensorTables.h"
#include "QcomCamCci.h"

struct BaldurGcMode {
	uint32_t completed, bus_rc;
	uint16_t reg, expected, observed;
	uint16_t width, height, vts;
	uint8_t lanes, stream;
};

static inline bool
baldur_gc08a8_prepare(const QcomCamOps *io, uint32_t region, struct BaldurGcMode *st)
{
	static const struct BaldurCamReg controls[] = {
		{ 0x0340, 2548, 2 }, { 0x0204, 1024, 2 }, { 0x0202, 2532, 2 },
		{ 0x0101, 0, 1 }, { 0x008c, 0, 1 },
	};
	const uint32_t master = BALDUR_CAM_FRONT_CCI_MASTER;
	const uint8_t addr = BALDUR_CAM_FRONT_I2C_ADDR;
	const struct BaldurCamReg standby = { 0x0100, 0, 1 };
	const unsigned count = sizeof(kBaldurGc08a8Init) / sizeof(kBaldurGc08a8Init[0]);
	const unsigned extra = sizeof(controls) / sizeof(controls[0]);
	memset(st, 0, sizeof(*st));
	for (unsigned i = 0; i < 1u + count + extra; ++i) {
		const struct BaldurCamReg *r = i == 0 ? &standby :
		    (i <= count ? &kBaldurGc08a8Init[i - 1] : &controls[i - 1 - count]);
		st->reg = r->reg;
		st->expected = r->val;
		st->bus_rc = qcom_cam_cci_write_reg(io, region, master, addr, r->reg, r->val, r->width);
		if (st->bus_rc) return false;
		st->completed = i + 1;
	}
	const struct BaldurCamReg verify[] = {
		{ 0x0100, 0, 1 }, { 0x0114, 3, 1 }, { 0x034c, 3264, 2 },
		{ 0x034e, 2448, 2 }, { 0x0340, 2548, 2 },
	};
	for (unsigned i = 0; i < sizeof(verify) / sizeof(verify[0]); ++i) {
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
