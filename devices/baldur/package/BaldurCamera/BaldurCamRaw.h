/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef BALDUR_CAM_RAW_H
#define BALDUR_CAM_RAW_H
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

/* Gen4 IFE Lite RDI0. Each frame uses five L3 tables with a hole
 * before the next frame. This domain maps only the two RAW10 buffers. */
#define BALDUR_RAW_STRIDE 4080U
#define BALDUR_RAW_BYTES (2448U * BALDUR_RAW_STRIDE)
#define BALDUR_RAW_ALLOC ((BALDUR_RAW_BYTES + 0x3fffU) & ~0x3fffU)
#define BALDUR_RAW_TABLE_BYTES 0xc000U
#define BALDUR_RAW_IOVA(i) (0x30000000U + (i) * 0xa00000U)
#define BALDUR_RAW_SID 0x1c00U
#define BALDUR_RAW_BURST 32U

/* One packed RAW10 group is stamped before DMA. A stale buffer
 * or duplicate completion must not count as another frame. */
static inline bool baldur_raw_row_fresh(const uint8_t *row)
{
	for (unsigned i = 0; i < 5; ++i) if (row[i] != 0xa5) return true;
	return false;
}

static inline bool baldur_raw_yuy_range(const uint8_t *p)
{
	return p[0] >= 16 && p[0] <= 235 && p[2] >= 16 && p[2] <= 235 &&
	       p[1] >= 16 && p[1] <= 240 && p[3] >= 16 && p[3] <= 240;
}

static inline bool
baldur_raw_pt_init(uint64_t *pt, uint64_t pa)
{
	if (!pt || !pa || (pa & 0xfffU) || pa > (1ULL << 40) - BALDUR_RAW_TABLE_BYTES) return false;
	pt[0] = (pa + 0x1000U) | 3U;
	for (unsigned i = 0; i < 10; ++i)
		pt[512U + (BALDUR_RAW_IOVA(0) >> 21) + i] = (pa + 0x2000U + 4096U * i) | 3U;
	return true;
}

static inline bool
baldur_raw_pt_map(uint64_t *pt, unsigned slot, uint32_t offset, uint64_t pa)
{
	if (!pt || slot >= 2 || offset >= BALDUR_RAW_ALLOC || (offset & 0xfffU) ||
	    !pa || (pa & 0xfffU) || pa >= (1ULL << 40)) return false;
	uint64_t *entry = &pt[1024U + slot * 2560U + offset / 4096U];
	if (*entry) return false;
	*entry = pa | (3ULL << 53) | 0xf47U; /* WBWA, RW, Inner-SH, AF, nG, XN */
	return true;
}
#endif
