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

/* Gunyah RM RPC v1. All IDs and parcel handles are assigned by RM. */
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

/* Gunyah RM v1 shared normal memory, one contiguous extent and two
 * ACL entries. These are wire structures, never kernel object addresses. */
static constexpr uint32_t kBaldurRmShare = 0x51000013;
static constexpr uint32_t kBaldurRmReclaim = 0x51000015;
static constexpr uint32_t kBaldurRmConfigure = 0x56000009;
static constexpr uint32_t kBaldurRmInit = 0x5600000b;
static constexpr uint32_t kBaldurRmResources = 0x56000020;
static constexpr uint32_t kBaldurRmStart = 0x56000004;
static constexpr uint32_t kBaldurRmStop = 0x56000005;
static constexpr uint32_t kBaldurRmReset = 0x56000006;
static constexpr uint32_t kBaldurRmExited = 0x56100001;
static constexpr uint32_t kBaldurRmStatus = 0x56100008;
static constexpr uint32_t kBaldurRmInvalidHandle = ~0U;

struct BaldurRmAcl {
	uint16_t vmid;
	uint8_t perms, reserved;
};

struct BaldurRmShare {
	uint32_t typeFlags, label, aclCount;
	BaldurRmAcl guest, host;
	uint32_t regionCount;
	uint64_t start, length;
	uint32_t attributes;
};
static constexpr size_t kBaldurShareBytes = offsetof(BaldurRmShare, attributes) + 4;
static_assert(kBaldurShareBytes == 44 && offsetof(BaldurRmShare, start) == 24, "RM share layout");

struct BaldurRmImage {
	uint16_t vmid, auth;
	uint32_t handle;
	uint64_t offset, length, dtOffset, dtSize;
};
static_assert(sizeof(BaldurRmImage) == 40, "RM image layout");

static inline bool
baldur_rm_share(BaldurRmShare *p, uint16_t host, uint16_t guest,
                uint64_t start, uint64_t length, bool executable)
{
	if (!p || host == guest || !guest || guest == 0xffff || host == 0xffff ||
	    !start || !length || ((start | length) & 0x3fff) || start > UINT64_MAX - length)
		return false;
	*p = {0, 0, 2, {guest, static_cast<uint8_t>(executable ? 7 : 6), 0},
	      {host, 7, 0}, 1, start, length, 0};
	return true;
}

static inline bool
baldur_rm_match(const BaldurRmReply *rep, size_t size, const BaldurRmHeader &req)
{
	return rep && size >= 12 && rep->header.api == req.api && rep->header.type == 2 &&
	       rep->header.seq == req.seq && rep->header.msg == req.msg &&
	       (rep->error || size >= sizeof(*rep) ||
	        (req.msg != kBaldurRmGetVmid && req.msg != kBaldurRmAlloc &&
	         req.msg != kBaldurRmShare && req.msg != kBaldurRmResources));
}
#endif
