/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef BALDUR_CAM_RAW_H
#define BALDUR_CAM_RAW_H
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

/* Gen4 IFE Lite RDI0. Map only the two page-rounded RAW10 buffers.
 * Leave the rest of each 2 MiB block unmapped as a guard. */
struct BaldurRawLayout {
	uint32_t width, height, stride, bytes, alloc, blocks, table_bytes;
};

static inline struct BaldurRawLayout baldur_raw_layout(bool rear)
{
	struct BaldurRawLayout l;
	l.width = rear ? 4080U : 3264U;
	l.height = rear ? 3072U : 2448U;
	/* VFE_BUS_WM_FRAME_INCR uses 16-byte rows. S5KJNS has
	 * 5100 bytes of packed samples followed by four padding bytes. */
	l.stride = (l.width / 4U * 5U + 15U) & ~15U;
	l.bytes = l.height * l.stride;
	/* Keep a checked tail even when the frame ends on a VM page. */
	l.alloc = (l.bytes + 0x4000U) & ~0x3fffU;
	l.blocks = (l.alloc + 0x1fffffU) >> 21;
	l.table_bytes = ((2U + 2U * l.blocks) * 4096U + 0x3fffU) & ~0x3fffU;
	return l;
}

static inline uint32_t baldur_raw_iova(const struct BaldurRawLayout *l, unsigned slot)
{
	return 0x30000000U + slot * (l->blocks << 21);
}

#define BALDUR_RAW_SID 0x1c00U
#define BALDUR_RAW_BURST 32U

/* One packed RAW10 group is stamped before DMA. A stale buffer
 * or duplicate completion must not count as another frame. */
static inline bool baldur_raw_row_fresh(const uint8_t *row)
{
	for (unsigned i = 0; i < 5; ++i) if (row[i] != 0xa5) return true;
	return false;
}

/* GC08A8 pattern numbers per the sensor driver. Bits 3..0 are
 * top-left, top-right, bottom-left, bottom-right in an RGGB cell. */
static inline uint8_t baldur_gc08_pattern(int mode)
{
	switch (mode) {
	case 7: case 8: case 12: return 0x10;
	case 9: return 5;
	case 10: return 6;
	case 11: return 7;
	default: return 0xff;
	}
}

static inline bool baldur_gc08_primary(uint8_t pattern, uint32_t cfa, uint32_t yuv)
{
	const unsigned u = (yuv >> 8) & 255, v = yuv & 255;
	switch (pattern) {
	case 5: return cfa == 0x88888888U && v > 192 && u < 128;
	case 6: return cfa == 0x66666666U && v < 112 && u < 112;
	case 7: return cfa == 0x11111111U && u > 192 && v < 128;
	default: return false;
	}
}

static inline bool baldur_raw_yuy_range(const uint8_t *p)
{
	return p[0] >= 16 && p[0] <= 235 && p[2] >= 16 && p[2] <= 235 &&
	       p[1] >= 16 && p[1] <= 240 && p[3] >= 16 && p[3] <= 240;
}

static inline bool
baldur_raw_pt_init(uint64_t *pt, uint64_t pa, const struct BaldurRawLayout *l)
{
	if (!pt || !pa || (pa & 0xfffU) || pa > (1ULL << 40) - l->table_bytes) return false;
	pt[0] = (pa + 0x1000U) | 3U;
	for (unsigned i = 0; i < 2U * l->blocks; ++i)
		pt[512U + (baldur_raw_iova(l, 0) >> 21) + i] = (pa + 0x2000U + 4096U * i) | 3U;
	return true;
}

static inline bool
baldur_raw_pt_map(uint64_t *pt, unsigned slot, uint32_t offset, uint64_t pa,
                  const struct BaldurRawLayout *l)
{
	if (!pt || slot >= 2 || offset >= l->alloc || (offset & 0xfffU) ||
	    !pa || (pa & 0xfffU) || pa >= (1ULL << 40)) return false;
	uint64_t *entry = &pt[1024U + slot * (l->blocks * 512U) + offset / 4096U];
	if (*entry) return false;
	*entry = pa | (3ULL << 53) | 0xf47U; /* WBWA, RW, Inner-SH, AF, nG, XN */
	return true;
}
#endif
