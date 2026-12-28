/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef BALDUR_GUNYAH_H
#define BALDUR_GUNYAH_H

#include <stdint.h>
#include <stddef.h>

/* Gunyah v1 address-space info area, little-endian. Only the endpoint
 * geometry is diagnostic. Do not copy capability IDs into the report. */
struct BaldurRmInfo {
	uint32_t tx_irq, rx_irq, tx_depth, tx_size, rx_depth, rx_size;
	uint64_t tx, rx;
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
		const uint32_t *q = area + off / 4;
		*rm = { q[4], q[5], q[6], q[7], q[8], q[9],
		        q[0] | ((uint64_t)q[1] << 32), q[2] | ((uint64_t)q[3] << 32) };
		return true;
	}
	return false;
}

/* Gunyah RM RPC v1. The diagnostic requests only its own VMID and
 * optionally a dynamic ID which it returns to RM in the same call. */
struct BaldurRmHeader {
	uint8_t api, type;
	uint16_t seq;
	uint32_t msg;
};
struct BaldurRmReply {
	BaldurRmHeader header;
	uint32_t error, value;
};
static_assert(sizeof(BaldurRmHeader) == 8 && sizeof(BaldurRmReply) == 16, "RM wire layout");
static constexpr uint32_t kBaldurRmGetVmid = 0x56000024;
static constexpr uint32_t kBaldurRmAlloc = 0x56000001;
static constexpr uint32_t kBaldurRmRelease = 0x56000002;

static inline bool
baldur_rm_match(const BaldurRmReply *rep, size_t size, const BaldurRmHeader &req)
{
	return rep && size >= 12 && rep->header.api == req.api && rep->header.type == 2 &&
	       rep->header.seq == req.seq && rep->header.msg == req.msg &&
	       (rep->error || req.msg == kBaldurRmRelease || size >= sizeof(*rep));
}
#endif
