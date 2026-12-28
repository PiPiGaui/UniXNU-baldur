/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef BALDUR_GUNYAH_H
#define BALDUR_GUNYAH_H

#include <stdint.h>
#include <stddef.h>

/* Gunyah v1 address-space info area, little-endian. Only the endpoint
 * geometry is diagnostic. Do not copy capability IDs into the report. */
struct BaldurRmInfo {
	uint32_t tx_irq, rx_irq, tx_depth, tx_size, rx_depth, rx_size;
};

static inline bool
baldur_gunyah_rm_info(const uint32_t *area, size_t bytes, BaldurRmInfo *rm)
{
	if (!area || !rm || (reinterpret_cast<uintptr_t>(area) & 3U)) return false;
	size_t limit = bytes;
	for (size_t i = 0; i + 16 <= limit; i += 16) {
		const uint32_t *d = area + i / 4;
		const uint32_t flags = __atomic_load_n(&d[3], __ATOMIC_ACQUIRE);
		const uint32_t off = d[2];
		if (!off) break;
		if (!(flags & (1U << 31))) continue;
		if (off < i + 16 || off > bytes || d[1] > bytes - off) return false;
		if (off < limit) limit = off;
		if (d[0] != (3U << 16)) continue; // owner RM, id 0
		if (d[1] != 40 || (off & 3U)) return false;
		const uint32_t *q = area + off / 4 + 4;
		*rm = { q[0], q[1], q[2], q[3], q[4], q[5] };
		return true;
	}
	return false;
}
#endif
