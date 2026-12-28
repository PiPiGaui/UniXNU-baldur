/* SPDX-License-Identifier: GPL-2.0 */
/* GC08A8, 19.2 MHz, four data lanes. Program in standby until the
 * receiver and its DMA buffers are ready. Board sequence from 0045. */
#ifndef BALDUR_GC08A8_H
#define BALDUR_GC08A8_H

#include "BaldurCamMode.h"

static inline bool
baldur_gc08a8_prepare(const QcomCamOps *io, uint32_t region, struct BaldurSensorMode *st)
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
		if (!baldur_sensor_write(io, region, master, addr, r, st)) return false;
	}
	const struct BaldurCamReg verify[] = {
		{ 0x0100, 0, 1 }, { 0x0114, 3, 1 }, { 0x034c, 3264, 2 },
		{ 0x034e, 2448, 2 }, { 0x0340, 2548, 2 },
	};
	return baldur_sensor_verify(io, region, master, addr, verify, sizeof(verify) / sizeof(verify[0]), st);
}
#endif
