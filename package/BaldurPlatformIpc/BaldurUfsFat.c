/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Lenovo Legion Y700 Wuji (TB324ZC / SM8850) strictly read-only UFS LUN 4
 * GPT + FAT16 + VFAT LFN firmware loader for WCN7860 (Peach, 17cb:110e).
 */
#include "BaldurUfsFat.h"
#include <string.h>

#if defined(KERNEL)
extern void *IOMallocData(size_t size);
extern void IOFreeData(void *address, size_t size);
#define WUJI_FAT_HEAP_ALLOC(sz)    IOMallocData(sz)
#define WUJI_FAT_HEAP_FREE(p, sz)  IOFreeData((p), (sz))
#else
#include <stdlib.h>
#define WUJI_FAT_HEAP_ALLOC(sz)    malloc(sz)
#define WUJI_FAT_HEAP_FREE(p, sz)  free(p)
#endif

static uint16_t
rd_le16(const uint8_t *p)
{
	return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t
rd_le32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
	       ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t
rd_le64(const uint8_t *p)
{
	return (uint64_t)rd_le32(p) | ((uint64_t)rd_le32(p + 4) << 32);
}

static char
ascii_upper(char c)
{
	return (c >= 'a' && c <= 'z') ? (char)(c - ('a' - 'A')) : c;
}

static char
ascii_lower(char c)
{
	return (c >= 'A' && c <= 'Z') ? (char)(c + ('a' - 'A')) : c;
}

static bool
is_pow2_u32(uint32_t v)
{
	return v != 0U && (v & (v - 1U)) == 0U;
}

static bool
range_fits_u64(uint64_t off, uint64_t len, uint64_t limit)
{
	return off <= limit && len <= limit - off;
}

static uint32_t
crc32_update(uint32_t crc, const uint8_t *p, size_t len)
{
	for (size_t i = 0; i < len; ++i) {
		crc ^= p[i];
		for (unsigned b = 0; b < 8U; ++b) {
			crc = (crc >> 1) ^ ((crc & 1U) ? 0xEDB88320U : 0U);
		}
	}
	return crc;
}

uint32_t
wuji_gpt_crc32(const void *data, size_t len)
{
	if (!data && len > 0U) {
		return 0U;
	}
	return crc32_update(0xFFFFFFFFU, (const uint8_t *)data, len) ^ 0xFFFFFFFFU;
}

/* ---- Strictly Read-Only GPT Parser (4 KiB / 512 B sectors) ---- */

static bool
gpt_name_equals(const uint8_t *utf16le_36, const char *ascii_name)
{
	size_t i = 0;
	for (; i < 36U; ++i) {
		uint16_t ch = rd_le16(utf16le_36 + i * 2U);
		if (ch == 0U) {
			return ascii_name[i] == '\0';
		}
		if (ascii_name[i] == '\0' || ch > 0x7FU || (char)ch != ascii_name[i]) {
			return false;
		}
	}
	return ascii_name[36] == '\0';
}

static bool
gpt_guid_nonzero(const uint8_t guid[16])
{
	uint8_t acc = 0;
	for (unsigned i = 0; i < 16U; ++i) {
		acc |= guid[i];
	}
	return acc != 0U;
}

int
wuji_gpt_find_part(wuji_block_read_fn read_blocks, void *ctx,
                   uint32_t block_bytes, uint64_t disk_blocks,
                   const char *part_name, struct wuji_gpt_part *out)
{
	if (!read_blocks || !part_name || !part_name[0] || !out) {
		return WUJI_FAT16_ERR_ARG;
	}
	if (block_bytes < 512U || block_bytes > WUJI_FAT16_MAX_SECTOR_BYTES || !is_pow2_u32(block_bytes)) {
		return WUJI_FAT16_ERR_ARG;
	}
	if (disk_blocks != 0U && disk_blocks < 4ULL) {
		return WUJI_FAT16_ERR_BAD_GPT;
	}

	/* Heap-allocate single 4 KiB sector buffer so 16 KiB XNU 4K kernel stacks never overflow */
	uint8_t *buf = (uint8_t *)WUJI_FAT_HEAP_ALLOC(WUJI_FAT16_MAX_SECTOR_BYTES);
	if (!buf) {
		return WUJI_FAT16_ERR_IO;
	}
	int rc = WUJI_FAT16_ERR_BAD_GPT;

	/* Read primary GPT header at LBA 1 */
	if (read_blocks(ctx, 1ULL, 1U, buf) != 0) {
		rc = WUJI_FAT16_ERR_IO;
		goto done;
	}
	if (memcmp(buf, "EFI PART", 8) != 0) {
		goto done;
	}
	if (rd_le32(buf + 8) != 0x00010000U || rd_le32(buf + 20) != 0U) {
		goto done;
	}
	uint32_t hdr_size = rd_le32(buf + 12);
	if (hdr_size < 92U || hdr_size > block_bytes) {
		goto done;
	}
	uint32_t expect_hdr_crc = rd_le32(buf + 16);
	uint64_t my_lba         = rd_le64(buf + 24);
	uint64_t first_usable   = rd_le64(buf + 40);
	uint64_t last_usable    = rd_le64(buf + 48);
	uint64_t part_lba       = rd_le64(buf + 72);
	uint32_t num_parts      = rd_le32(buf + 80);
	uint32_t ent_size       = rd_le32(buf + 84);
	uint32_t expect_arr_crc = rd_le32(buf + 88);

	memset(buf + 16, 0, 4);
	if (wuji_gpt_crc32(buf, hdr_size) != expect_hdr_crc) {
		goto done;
	}

	if (my_lba != 1ULL || first_usable > last_usable || part_lba < 2ULL) {
		goto done;
	}
	if (num_parts == 0U || num_parts > 256U || ent_size < 128U || ent_size > 512U ||
	    (ent_size & (ent_size - 1U)) != 0U || (block_bytes % ent_size) != 0U) {
		goto done;
	}

	uint64_t arr_bytes  = (uint64_t)num_parts * (uint64_t)ent_size;
	uint64_t arr_blocks = (arr_bytes + block_bytes - 1ULL) / block_bytes;
	if (part_lba > ~0ULL - arr_blocks) {
		goto done;
	}
	if (disk_blocks != 0U && (part_lba + arr_blocks > disk_blocks || last_usable >= disk_blocks)) {
		goto done;
	}

	/* Stream partition array once: validate CRC32 over all entries AND locate target */
	uint32_t arr_crc = 0xFFFFFFFFU;
	uint64_t rem_bytes = arr_bytes;
	uint32_t ent_idx = 0;
	bool found = false;
	struct wuji_gpt_part match;
	memset(&match, 0, sizeof(match));

	for (uint64_t b = 0; b < arr_blocks; ++b) {
		if (read_blocks(ctx, part_lba + b, 1U, buf) != 0) {
			rc = WUJI_FAT16_ERR_IO;
			goto done;
		}
		size_t chunk = rem_bytes < block_bytes ? (size_t)rem_bytes : (size_t)block_bytes;
		arr_crc = crc32_update(arr_crc, buf, chunk);
		rem_bytes -= chunk;

		for (size_t off = 0; off + ent_size <= chunk && ent_idx < num_parts; off += ent_size, ++ent_idx) {
			const uint8_t *e = buf + off;
			if (!gpt_guid_nonzero(e)) {
				continue;
			}
			if (!found && gpt_name_equals(e + 56, part_name)) {
				uint64_t first = rd_le64(e + 32);
				uint64_t last  = rd_le64(e + 40);
				if (first < first_usable || last < first || last > last_usable) {
					goto done;
				}
				if (disk_blocks != 0U && last >= disk_blocks) {
					goto done;
				}
				match.first_lba = first;
				match.last_lba  = last;
				match.num_blocks = last - first + 1ULL;
				match.entry_index = ent_idx;
				found = true;
			}
		}
	}

	if ((arr_crc ^ 0xFFFFFFFFU) != expect_arr_crc) {
		goto done;
	}
	if (!found) {
		rc = WUJI_FAT16_ERR_NOT_FOUND;
		goto done;
	}
	*out = match;
	rc = WUJI_FAT16_OK;

done:
	WUJI_FAT_HEAP_FREE(buf, WUJI_FAT16_MAX_SECTOR_BYTES);
	return rc;
}

/* ---- Partition Byte Reader (Zero Writes, Block-Aligned Fast Path) ---- */

static int
part_read_bytes(struct wuji_fat16_vol *vol, uint64_t offset, void *dst, size_t len, bool is_fat)
{
	if (!range_fits_u64(offset, len, vol->part_bytes)) {
		return WUJI_FAT16_ERR_RANGE;
	}
	uint8_t *out = (uint8_t *)dst;
	uint32_t bs = vol->block_bytes;

	while (len > 0U) {
		uint64_t rel_lba = offset / bs;
		size_t within = (size_t)(offset % bs);

		if (!is_fat && within == 0U && len >= bs) {
			uint32_t runs = (uint32_t)(len / bs);
			if (runs > 256U) {
				runs = 256U;
			}
			if (vol->read_blocks(vol->read_ctx, vol->part_first_lba + rel_lba, runs, out) != 0) {
				return WUJI_FAT16_ERR_IO;
			}
			size_t took = (size_t)runs * bs;
			out += took;
			offset += took;
			len -= took;
		} else {
			uint64_t *cache_lba = is_fat ? &vol->cached_fat_lba : &vol->cached_lba;
			uint8_t  *cache_buf = is_fat ? vol->fat_buf : vol->block_buf;
			if (*cache_lba != rel_lba) {
				*cache_lba = UINT64_MAX;
				if (vol->read_blocks(vol->read_ctx, vol->part_first_lba + rel_lba, 1U, cache_buf) != 0) {
					return WUJI_FAT16_ERR_IO;
				}
				*cache_lba = rel_lba;
			}
			size_t avail = bs - within;
			size_t take = len < avail ? len : avail;
			memcpy(out, cache_buf + within, take);
			out += take;
			offset += take;
			len -= take;
		}
	}
	return WUJI_FAT16_OK;
}

/* ---- FAT16 Mount & Cluster Navigation ---- */

int
wuji_fat16_mount(struct wuji_fat16_vol *vol,
                 wuji_block_read_fn read_blocks, void *ctx,
                 uint32_t block_bytes,
                 uint64_t part_first_lba, uint64_t part_blocks)
{
	if (!vol || !read_blocks || part_blocks == 0U) {
		return WUJI_FAT16_ERR_ARG;
	}
	if (block_bytes < 512U || block_bytes > WUJI_FAT16_MAX_SECTOR_BYTES || !is_pow2_u32(block_bytes)) {
		return WUJI_FAT16_ERR_ARG;
	}
	if (part_blocks > UINT64_MAX / block_bytes || part_first_lba > UINT64_MAX - part_blocks) {
		return WUJI_FAT16_ERR_ARG;
	}

	memset(vol, 0, sizeof(*vol));
	vol->read_blocks    = read_blocks;
	vol->read_ctx       = ctx;
	vol->part_first_lba = part_first_lba;
	vol->part_blocks    = part_blocks;
	vol->block_bytes    = block_bytes;
	vol->part_bytes     = part_blocks * (uint64_t)block_bytes;
	vol->cached_lba     = UINT64_MAX;
	vol->cached_fat_lba = UINT64_MAX;

	uint8_t bpb[512];
	int rc = part_read_bytes(vol, 0ULL, bpb, sizeof(bpb), false);
	if (rc != WUJI_FAT16_OK) {
		return rc;
	}

	/* Standard FAT boot sector signature */
	if (bpb[510] != 0x55U || bpb[511] != 0xAAU) {
		return WUJI_FAT16_ERR_BAD_FS;
	}

	uint32_t bps      = rd_le16(bpb + 11);
	uint32_t spc      = bpb[13];
	uint32_t rsvd     = rd_le16(bpb + 14);
	uint32_t nfats    = bpb[16];
	uint32_t root_cnt = rd_le16(bpb + 17);
	uint32_t tot16    = rd_le16(bpb + 19);
	uint32_t fat16_sz = rd_le16(bpb + 22);
	uint32_t tot32    = rd_le32(bpb + 32);

	if (bps < 512U || bps > WUJI_FAT16_MAX_SECTOR_BYTES || !is_pow2_u32(bps)) {
		return WUJI_FAT16_ERR_BAD_FS;
	}
	if (spc == 0U || !is_pow2_u32(spc) || rsvd == 0U || nfats == 0U || nfats > 4U) {
		return WUJI_FAT16_ERR_BAD_FS;
	}
	/* Strictly FAT16: fat16_sz != 0 and root_cnt != 0 */
	if (fat16_sz == 0U || root_cnt == 0U) {
		return WUJI_FAT16_ERR_BAD_FS;
	}
	uint32_t total_sectors = tot16 != 0U ? tot16 : tot32;
	if (total_sectors == 0U) {
		return WUJI_FAT16_ERR_BAD_FS;
	}

	uint64_t fs_bytes = (uint64_t)total_sectors * (uint64_t)bps;
	if (fs_bytes > vol->part_bytes) {
		return WUJI_FAT16_ERR_BAD_FS;
	}

	uint64_t root_bytes   = (uint64_t)root_cnt * 32ULL;
	uint64_t root_sectors = (root_bytes + bps - 1ULL) / bps;
	uint64_t fat_sectors  = (uint64_t)nfats * (uint64_t)fat16_sz;
	uint64_t data_sector  = (uint64_t)rsvd + fat_sectors + root_sectors;
	if (data_sector >= total_sectors) {
		return WUJI_FAT16_ERR_BAD_FS;
	}

	uint64_t data_sectors = (uint64_t)total_sectors - data_sector;
	uint64_t clusters     = data_sectors / spc;
	/* FAT specification: FAT12 has 1 <= clusters < 4085; FAT16 has 4085 <= clusters < 65525 */
	if (clusters == 0ULL || clusters >= 65525ULL) {
		return WUJI_FAT16_ERR_BAD_FS;
	}
	bool is_fat12 = (clusters < 4085ULL);
	uint64_t fat_bytes = (uint64_t)fat16_sz * (uint64_t)bps;
	uint64_t need_fat_bytes = is_fat12 ? (((clusters + 2ULL) * 3ULL + 1ULL) / 2ULL)
	                                   : ((clusters + 2ULL) * 2ULL);
	if (need_fat_bytes > fat_bytes) {
		return WUJI_FAT16_ERR_BAD_FS;
	}
	if ((uint64_t)bps * (uint64_t)spc > (1024ULL * 1024ULL)) {
		return WUJI_FAT16_ERR_BAD_FS;
	}

	vol->sector_bytes  = bps;
	vol->cluster_bytes = bps * spc;
	vol->root_entries  = root_cnt;
	vol->clusters      = (uint32_t)clusters;
	vol->fat_offset    = (uint64_t)rsvd * (uint64_t)bps;
	vol->fat_bytes     = fat_bytes;
	vol->root_offset   = ((uint64_t)rsvd + fat_sectors) * (uint64_t)bps;
	vol->root_bytes    = root_bytes;
	vol->data_offset   = data_sector * (uint64_t)bps;
	vol->is_fat12      = is_fat12;
	vol->mounted       = true;
	return WUJI_FAT16_OK;
}

static bool
cluster_valid(const struct wuji_fat16_vol *vol, uint32_t c)
{
	return c >= 2U && c < vol->clusters + 2U;
}

static uint64_t
cluster_offset(const struct wuji_fat16_vol *vol, uint32_t c)
{
	return vol->data_offset + (uint64_t)(c - 2U) * (uint64_t)vol->cluster_bytes;
}

static int
fat16_next_cluster(struct wuji_fat16_vol *vol, uint32_t c, uint32_t *next_out)
{
	if (!cluster_valid(vol, c)) {
		return WUJI_FAT16_ERR_DAMAGED;
	}
	uint8_t raw[2];
	if (vol->is_fat12) {
		uint64_t off = (uint64_t)c + ((uint64_t)c >> 1);
		if (off + 2ULL > vol->fat_bytes) {
			return WUJI_FAT16_ERR_DAMAGED;
		}
		int rc = part_read_bytes(vol, vol->fat_offset + off, raw, 2U, true);
		if (rc != WUJI_FAT16_OK) {
			return rc;
		}
		uint16_t raw16 = rd_le16(raw);
		uint16_t val   = (c & 1U) ? (uint16_t)(raw16 >> 4) : (uint16_t)(raw16 & 0x0FFFU);
		if (val == 0x0FF7U || val == 0x0000U || val == 0x0001U) {
			return WUJI_FAT16_ERR_DAMAGED;
		}
		/* Normalize FAT12 EOF (0xFF8..0xFFF) to canonical 0xFFF8U sentinel */
		*next_out = (val >= 0x0FF8U) ? 0xFFF8U : (uint32_t)val;
		return WUJI_FAT16_OK;
	}
	int rc = part_read_bytes(vol, vol->fat_offset + (uint64_t)c * 2ULL, raw, 2U, true);
	if (rc != WUJI_FAT16_OK) {
		return rc;
	}
	uint16_t val = rd_le16(raw);
	if (val == 0xFFF7U || val == 0x0000U || val == 0x0001U) {
		return WUJI_FAT16_ERR_DAMAGED;
	}
	*next_out = (uint32_t)val;
	return WUJI_FAT16_OK;
}

/* ---- VFAT LFN Assembly + 8.3 SFN Checksum ---- */

struct wuji_lfn_state {
	uint16_t chars[260];
	uint8_t  total_parts;
	uint8_t  next_seq;
	uint8_t  checksum;
	bool     valid;
};

static uint8_t
sfn_checksum(const uint8_t sfn[11])
{
	uint8_t sum = 0;
	for (unsigned i = 0; i < 11U; ++i) {
		sum = (uint8_t)(((sum & 1U) ? 0x80U : 0U) + (sum >> 1) + sfn[i]);
	}
	return sum;
}

static void
lfn_feed(struct wuji_lfn_state *lfn, const uint8_t entry[32])
{
	static const uint8_t kSlots[13] = {
		1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30
	};
	/* VFAT LFN entries must have entry[12]==0 and first_cluster (entry[26..27])==0 */
	if (entry[12] != 0U || entry[26] != 0U || entry[27] != 0U) {
		lfn->valid = false;
		return;
	}
	uint8_t ord = entry[0];
	uint8_t seq = (uint8_t)(ord & 0x1FU);
	if (seq == 0U || seq > 20U) {
		lfn->valid = false;
		return;
	}
	if ((ord & 0x40U) != 0U) {
		memset(lfn, 0, sizeof(*lfn));
		lfn->valid       = true;
		lfn->total_parts = seq;
		lfn->next_seq    = seq;
		lfn->checksum    = entry[13];
	} else {
		if (!lfn->valid || lfn->next_seq <= 1U || seq != (uint8_t)(lfn->next_seq - 1U) ||
		    entry[13] != lfn->checksum) {
			lfn->valid = false;
			return;
		}
		lfn->next_seq = seq;
	}
	size_t base = (size_t)(seq - 1U) * 13U;
	for (unsigned k = 0; k < 13U; ++k) {
		lfn->chars[base + k] = rd_le16(entry + kSlots[k]);
	}
}

static bool
lfn_matches(const struct wuji_lfn_state *lfn, const uint8_t sfn_entry[32],
            const char *name, size_t name_len)
{
	if (!lfn->valid || lfn->next_seq != 1U) {
		return false;
	}
	if (sfn_checksum(sfn_entry) != lfn->checksum) {
		return false;
	}
	size_t max_chars = (size_t)lfn->total_parts * 13U;
	size_t actual_len = 0;
	while (actual_len < max_chars) {
		uint16_t ch = lfn->chars[actual_len];
		if (ch == 0x0000U || ch == 0xFFFFU) {
			break;
		}
		++actual_len;
	}
	if (actual_len != name_len) {
		return false;
	}
	for (size_t i = 0; i < actual_len; ++i) {
		uint16_t ch = lfn->chars[i];
		if (ch > 0x7FU || ascii_upper((char)ch) != ascii_upper(name[i])) {
			return false;
		}
	}
	return true;
}

static bool
encode_sfn(const char *name, size_t len, uint8_t out[11])
{
	memset(out, ' ', 11);
	if (len == 0U || name[0] == '.') {
		return false;
	}
	size_t dot = len;
	for (size_t i = 0; i < len; ++i) {
		char c = name[i];
		if (c == '.') {
			if (dot != len) {
				return false; /* multiple dots not representable as plain 8.3 */
			}
			dot = i;
		} else if ((unsigned char)c < 0x20U || c == '/' || c == '\\' || c == ' ') {
			return false;
		}
	}
	size_t base_len = dot;
	size_t ext_len  = (dot < len) ? (len - dot - 1U) : 0U;
	if (base_len == 0U || base_len > 8U || ext_len > 3U) {
		return false;
	}
	for (size_t i = 0; i < base_len; ++i) {
		out[i] = (uint8_t)ascii_upper(name[i]);
	}
	for (size_t i = 0; i < ext_len; ++i) {
		out[8U + i] = (uint8_t)ascii_upper(name[dot + 1U + i]);
	}
	return true;
}

static int
fat16_dir_lookup(struct wuji_fat16_vol *vol, uint32_t dir_cluster,
                 const char *name, size_t name_len, struct wuji_fat16_file *out)
{
	uint8_t chunk[512];
	uint8_t want_sfn[11];
	bool has_sfn = encode_sfn(name, name_len, want_sfn);
	struct wuji_lfn_state lfn;
	memset(&lfn, 0, sizeof(lfn));

	bool is_root = (dir_cluster == 0U);
	uint32_t cluster = dir_cluster;
	uint32_t walked = 0U;

	for (;;) {
		uint64_t at, left;
		if (is_root) {
			at   = vol->root_offset;
			left = vol->root_bytes;
		} else {
			if (!cluster_valid(vol, cluster) || ++walked > vol->clusters) {
				return WUJI_FAT16_ERR_DAMAGED;
			}
			at   = cluster_offset(vol, cluster);
			left = vol->cluster_bytes;
		}

		while (left > 0U) {
			size_t n = left < sizeof(chunk) ? (size_t)left : sizeof(chunk);
			int rc = part_read_bytes(vol, at, chunk, n, false);
			if (rc != WUJI_FAT16_OK) {
				return rc;
			}
			for (size_t off = 0; off + 32U <= n; off += 32U) {
				const uint8_t *d = chunk + off;
				if (d[0] == 0x00U) {
					return WUJI_FAT16_ERR_NOT_FOUND;
				}
				if (d[0] == 0xE5U) {
					lfn.valid = false;
					continue;
				}
				if ((d[11] & 0x3FU) == 0x0FU) {
					lfn_feed(&lfn, d);
					continue;
				}
				bool matched = lfn_matches(&lfn, d, name, name_len);
				lfn.valid = false;
				if ((d[11] & 0x08U) != 0U) {
					continue; /* volume label */
				}
				if (!matched && has_sfn) {
					matched = true;
					for (unsigned i = 0; i < 11U; ++i) {
						if (ascii_upper((char)d[i]) != (char)want_sfn[i]) {
							matched = false;
							break;
						}
					}
				}
				if (!matched) {
					continue;
				}
				out->first_cluster = rd_le16(d + 26);
				out->size          = rd_le32(d + 28);
				out->is_dir        = (d[11] & 0x10U) != 0U;
				return WUJI_FAT16_OK;
			}
			at   += n;
			left -= n;
		}

		if (is_root) {
			return WUJI_FAT16_ERR_NOT_FOUND;
		}
		uint32_t next = 0;
		int rc = fat16_next_cluster(vol, cluster, &next);
		if (rc != WUJI_FAT16_OK) {
			return rc;
		}
		if (next >= 0xFFF8U) {
			return WUJI_FAT16_ERR_NOT_FOUND;
		}
		cluster = next;
	}
}

int
wuji_fat16_open(struct wuji_fat16_vol *vol, const char *path,
                struct wuji_fat16_file *out)
{
	if (!vol || !vol->mounted || !path || !out) {
		return WUJI_FAT16_ERR_ARG;
	}
	struct wuji_fat16_file cur = { 0U, 0U, true };
	const char *p = path;
	while (*p != '\0') {
		while (*p == '/') {
			++p;
		}
		if (*p == '\0') {
			break;
		}
		size_t seg_len = 0;
		while (p[seg_len] != '\0' && p[seg_len] != '/') {
			++seg_len;
		}
		if (!cur.is_dir) {
			return WUJI_FAT16_ERR_NOT_DIR;
		}
		int rc = fat16_dir_lookup(vol, cur.first_cluster, p, seg_len, &cur);
		if (rc != WUJI_FAT16_OK) {
			return rc;
		}
		p += seg_len;
	}
	*out = cur;
	return WUJI_FAT16_OK;
}

int
wuji_fat16_read(struct wuji_fat16_vol *vol, const struct wuji_fat16_file *file,
                uint64_t offset, void *dst, size_t len)
{
	if (!vol || !vol->mounted || !file || (!dst && len > 0U)) {
		return WUJI_FAT16_ERR_ARG;
	}
	if (file->is_dir) {
		return WUJI_FAT16_ERR_IS_DIR;
	}
	if (!range_fits_u64(offset, len, file->size)) {
		return WUJI_FAT16_ERR_RANGE;
	}
	if (len == 0U) {
		return WUJI_FAT16_OK;
	}

	uint32_t cluster = file->first_cluster;
	uint32_t tortoise = cluster;
	uint32_t steps = 0U;
	uint32_t walked  = 0U;
	uint64_t skip    = offset / vol->cluster_bytes;
	while (skip > 0U) {
		if (!cluster_valid(vol, cluster) || ++walked > vol->clusters) {
			return WUJI_FAT16_ERR_DAMAGED;
		}
		uint32_t next = 0;
		int rc = fat16_next_cluster(vol, cluster, &next);
		if (rc != WUJI_FAT16_OK) {
			return rc;
		}
		if (next == file->first_cluster) {
			return WUJI_FAT16_ERR_DAMAGED;
		}
		cluster = next;
		if ((++steps & 1U) == 0U) {
			uint32_t tnext = 0;
			rc = fat16_next_cluster(vol, tortoise, &tnext);
			if (rc != WUJI_FAT16_OK) {
				return rc;
			}
			tortoise = tnext;
			if (cluster == tortoise) {
				return WUJI_FAT16_ERR_DAMAGED;
			}
		}
		--skip;
	}

	uint8_t *out    = (uint8_t *)dst;
	uint64_t within = offset % vol->cluster_bytes;
	while (len > 0U) {
		if (!cluster_valid(vol, cluster)) {
			return WUJI_FAT16_ERR_DAMAGED;
		}
		/* Coalesce consecutive clusters into a single read */
		uint32_t last = cluster;
		uint32_t next = 0;
		uint64_t span = vol->cluster_bytes - within;
		for (;;) {
			if (++walked > vol->clusters) {
				return WUJI_FAT16_ERR_DAMAGED;
			}
			int rc = fat16_next_cluster(vol, last, &next);
			if (rc != WUJI_FAT16_OK) {
				return rc;
			}
			if (next == file->first_cluster) {
				return WUJI_FAT16_ERR_DAMAGED;
			}
			if ((++steps & 1U) == 0U && cluster_valid(vol, tortoise)) {
				uint32_t tnext = 0;
				rc = fat16_next_cluster(vol, tortoise, &tnext);
				if (rc != WUJI_FAT16_OK) {
					return rc;
				}
				tortoise = tnext;
				if (next == tortoise) {
					return WUJI_FAT16_ERR_DAMAGED;
				}
			}
			if (span >= len || next != last + 1U || !cluster_valid(vol, next)) {
				break;
			}
			last = next;
			span += vol->cluster_bytes;
		}

		size_t take = span < len ? (size_t)span : len;
		int rc = part_read_bytes(vol, cluster_offset(vol, cluster) + within, out, take, false);
		if (rc != WUJI_FAT16_OK) {
			return rc;
		}
		out    += take;
		len    -= take;
		within  = 0ULL;
		cluster = next;
	}
	return WUJI_FAT16_OK;
}

/* ---- Peach Firmware Allowlist & Ath12k Key Mapping ---- */

static bool
streq_ci(const char *a, const char *b)
{
	while (*a != '\0' && *b != '\0') {
		if (ascii_lower(*a) != ascii_lower(*b)) {
			return false;
		}
		++a;
		++b;
	}
	return *a == '\0' && *b == '\0';
}

static int
hex_digit(char c)
{
	if (c >= '0' && c <= '9') return c - '0';
	if (c >= 'a' && c <= 'f') return c - 'a' + 10;
	if (c >= 'A' && c <= 'F') return c - 'A' + 10;
	return -1;
}

static bool
has_dotdot(const char *s)
{
	if (!s) return false;
	for (size_t i = 0U; s[i] != '\0' && s[i + 1U] != '\0'; ++i) {
		if (s[i] == '.' && s[i + 1U] == '.') {
			return true;
		}
	}
	return false;
}

bool
wuji_fat16_path_allowed(const char *path)
{
	static const char *const kFixedPaths[] = {
		"image/peach/amss20.bin",
		"image/peach/phy_ucode20.elf",
		"image/peach/aux_ucode20.elf",
		"image/peach/qdss_trace_config_v2.cfg",
		"image/peach/regdb.bin",
		"image/peach/bdwlan.elf",
		"image/peach/Data20.msc",
		"image/adsp.mdt",
		"image/adsp_dtb.mdt",
		"image/cdsp.mdt",
		"image/cdsp_dtb.mdt",
		"image/cdspr.jsn",
	};
	if (!path || path[0] == '\0' || path[0] == '/' || has_dotdot(path)) {
		return false;
	}
	for (size_t i = 0; i < sizeof(kFixedPaths) / sizeof(kFixedPaths[0]); ++i) {
		if (streq_ci(path, kFixedPaths[i])) {
			return true;
		}
	}
	/* Allow image/peach/bdwlan.e01 .. image/peach/bdwlan.eff */
	static const char kBdfPrefix[] = "image/peach/bdwlan.e";
	const size_t plen = sizeof(kBdfPrefix) - 1U;
	const size_t path_len = strlen(path);
	if (path_len == plen + 2U) {
		bool match = true;
		for (size_t i = 0; i < plen; ++i) {
			if (ascii_lower(path[i]) != kBdfPrefix[i]) {
				match = false;
				break;
			}
		}
		if (match) {
			int hi = hex_digit(path[plen]);
			int lo = hex_digit(path[plen + 1U]);
			if (hi >= 0 && lo >= 0) {
				int val = (hi << 4) | lo;
				return val >= 0x01 && val <= 0xFF;
			}
		}
	}
	/* Allow strictly image/adsp.b00 .. image/adsp.b99 (decimal 2-digit split segments) */
	static const char kAdspSegPrefix[] = "image/adsp.b";
	const size_t alen = sizeof(kAdspSegPrefix) - 1U;
	if (path_len == alen + 2U) {
		bool match = true;
		for (size_t i = 0; i < alen; ++i) {
			if (ascii_lower(path[i]) != kAdspSegPrefix[i]) {
				match = false;
				break;
			}
		}
		if (match &&
		    path[alen] >= '0' && path[alen] <= '9' &&
		    path[alen + 1U] >= '0' && path[alen + 1U] <= '9') {
			return true;
		}
	}
	/* Allow strictly image/adsp_dtb.b00 .. image/adsp_dtb.b09 */
	static const char kAdspDtbPrefix[] = "image/adsp_dtb.b";
	const size_t dlen = sizeof(kAdspDtbPrefix) - 1U;
	if (path_len == dlen + 2U) {
		bool match = true;
		for (size_t i = 0; i < dlen; ++i) {
			if (ascii_lower(path[i]) != kAdspDtbPrefix[i]) {
				match = false;
				break;
			}
		}
		if (match && path[dlen] == '0' &&
		    path[dlen + 1U] >= '0' && path[dlen + 1U] <= '9') {
			return true;
		}
	}
	/* Allow strictly image/cdsp.b00 .. image/cdsp.b99 (decimal 2-digit split segments) */
	static const char kCdspSegPrefix[] = "image/cdsp.b";
	const size_t clen = sizeof(kCdspSegPrefix) - 1U;
	if (path_len == clen + 2U) {
		bool match = true;
		for (size_t i = 0; i < clen; ++i) {
			if (ascii_lower(path[i]) != kCdspSegPrefix[i]) {
				match = false;
				break;
			}
		}
		if (match &&
		    path[clen] >= '0' && path[clen] <= '9' &&
		    path[clen + 1U] >= '0' && path[clen + 1U] <= '9') {
			return true;
		}
	}
	/* Allow strictly image/cdsp_dtb.b00 .. image/cdsp_dtb.b09 */
	static const char kCdspDtbPrefix[] = "image/cdsp_dtb.b";
	const size_t cdlen = sizeof(kCdspDtbPrefix) - 1U;
	if (path_len == cdlen + 2U) {
		bool match = true;
		for (size_t i = 0; i < cdlen; ++i) {
			if (ascii_lower(path[i]) != kCdspDtbPrefix[i]) {
				match = false;
				break;
			}
		}
		if (match && path[cdlen] == '0' &&
		    path[cdlen + 1U] >= '0' && path[cdlen + 1U] <= '9') {
			return true;
		}
	}
	return false;
}

static bool
copy_path(const char *src, char *dst, size_t cap)
{
	size_t n = strlen(src);
	if (n + 1U > cap) {
		return false;
	}
	memcpy(dst, src, n + 1U);
	return true;
}

bool
wuji_wifi_fw_map_name(const char *fw_key, char *out_path, size_t out_cap)
{
	if (!fw_key || !fw_key[0] || !out_path || out_cap < 32U) {
		return false;
	}
	/* Strip optional leading path components (ath12k passes basename or ath12k/.../name) */
	const char *base = fw_key;
	for (const char *p = fw_key; *p != '\0'; ++p) {
		if (*p == '/') {
			base = p + 1;
		}
	}
	if (!base[0] || has_dotdot(fw_key)) {
		return false;
	}

	if (streq_ci(base, "amss.bin") || streq_ci(base, "amss20.bin")) {
		return copy_path("image/peach/amss20.bin", out_path, out_cap);
	}
	if (streq_ci(base, "m3.bin") || streq_ci(base, "phy_ucode20.elf")) {
		return copy_path("image/peach/phy_ucode20.elf", out_path, out_cap);
	}
	if (streq_ci(base, "aux_ucode.bin") || streq_ci(base, "aux_ucode20.elf")) {
		return copy_path("image/peach/aux_ucode20.elf", out_path, out_cap);
	}
	if (streq_ci(base, "qdss_trace_config.cfg") ||
	    streq_ci(base, "qdss_trace_config.bin") ||
	    streq_ci(base, "qdss_trace_config_v2.cfg")) {
		return copy_path("image/peach/qdss_trace_config_v2.cfg", out_path, out_cap);
	}
	if (streq_ci(base, "regdb.bin")) {
		return copy_path("image/peach/regdb.bin", out_path, out_cap);
	}
	/* Raw API-1 BDF only; never map API-2 board-2.bin to raw ELF (causes invalid board magic) */
	if (streq_ci(base, "board.bin") || streq_ci(base, "bdwlan.elf")) {
		return copy_path("image/peach/bdwlan.elf", out_path, out_cap);
	}
	if (streq_ci(base, "Data.msc") || streq_ci(base, "Data20.msc")) {
		return copy_path("image/peach/Data20.msc", out_path, out_cap);
	}
	/* Dynamic OTP board_id BDF: bdwlan.e01 .. bdwlan.eff */
	if (strlen(base) == 10U &&
	    ascii_lower(base[0]) == 'b' && ascii_lower(base[1]) == 'd' &&
	    ascii_lower(base[2]) == 'w' && ascii_lower(base[3]) == 'l' &&
	    ascii_lower(base[4]) == 'a' && ascii_lower(base[5]) == 'n' &&
	    base[6] == '.' && ascii_lower(base[7]) == 'e') {
		int hi = hex_digit(base[8]);
		int lo = hex_digit(base[9]);
		if (hi >= 0 && lo >= 0 && ((hi << 4) | lo) >= 0x01) {
			static const char kHex[] = "0123456789abcdef";
			char buf[32];
			memcpy(buf, "image/peach/bdwlan.e", 20);
			buf[20] = kHex[hi];
			buf[21] = kHex[lo];
			buf[22] = '\0';
			return copy_path(buf, out_path, out_cap);
		}
	}
	return false;
}

int
wuji_fat16_read_file(struct wuji_fat16_vol *vol, const char *path,
                     void *dst, size_t dst_cap, size_t *size_out)
{
	if (!vol || !vol->mounted || !path || !size_out) {
		return WUJI_FAT16_ERR_ARG;
	}
	if (!wuji_fat16_path_allowed(path)) {
		return WUJI_FAT16_ERR_DENIED;
	}
	struct wuji_fat16_file f;
	int rc = wuji_fat16_open(vol, path, &f);
	if (rc != WUJI_FAT16_OK) {
		return rc;
	}
	if (f.is_dir) {
		return WUJI_FAT16_ERR_IS_DIR;
	}
	if (f.size == 0U || f.size > WUJI_FAT16_MAX_FILE_BYTES) {
		return WUJI_FAT16_ERR_TOO_BIG;
	}
	*size_out = f.size;
	if (dst == NULL) {
		return dst_cap == 0U ? WUJI_FAT16_OK : WUJI_FAT16_ERR_ARG;
	}
	if (dst_cap < f.size) {
		return WUJI_FAT16_ERR_RANGE;
	}
	return wuji_fat16_read(vol, &f, 0ULL, dst, f.size);
}

/* ---- WCN7860 Brahma Bluetooth Firmware Allowlist & QcaBluetooth Key Mapping ---- */

static bool
has_prefix_ci(const char *s, const char *prefix, size_t plen)
{
	for (size_t i = 0U; i < plen; ++i) {
		if (s[i] == '\0' || ascii_lower(s[i]) != ascii_lower(prefix[i])) {
			return false;
		}
	}
	return true;
}

static bool
bt_ext_hex_ok(const char *ext)
{
	/* Matches ".b<hex2..4>" (e.g. .b34, .b2e, .b0234) */
	if (!ext || ext[0] != '.' || ascii_lower(ext[1]) != 'b') {
		return false;
	}
	size_t n = strlen(ext + 2);
	if (n < 2U || n > 4U) {
		return false;
	}
	for (size_t i = 0U; i < n; ++i) {
		if (hex_digit(ext[2U + i]) < 0) {
			return false;
		}
	}
	return true;
}

bool
wuji_fat_bt_path_allowed(const char *path)
{
	static const char kDir[] = "image/";
	if (!path || path[0] == '\0' || path[0] == '/' || has_dotdot(path)) {
		return false;
	}
	if (!has_prefix_ci(path, kDir, sizeof(kDir) - 1U)) {
		return false;
	}
	const char *base = path + (sizeof(kDir) - 1U);
	/* Reject nested subdirectories under image/ */
	for (const char *p = base; *p != '\0'; ++p) {
		if (*p == '/' || *p == '\\') {
			return false;
		}
	}
	/* Allow image/brhbtfw<XX>.(tlv|mbn|ver) */
	if (has_prefix_ci(base, "brhbtfw", 7U) && strlen(base) == 13U &&
	    hex_digit(base[7]) >= 0 && hex_digit(base[8]) >= 0) {
		return streq_ci(base + 9, ".tlv") ||
		       streq_ci(base + 9, ".mbn") ||
		       streq_ci(base + 9, ".ver");
	}
	/* Allow image/brhbtnv<XX>.bin or image/brhbtnv<XX>.b<hex2..4> */
	if (has_prefix_ci(base, "brhbtnv", 7U) && strlen(base) >= 13U &&
	    hex_digit(base[7]) >= 0 && hex_digit(base[8]) >= 0) {
		return streq_ci(base + 9, ".bin") || bt_ext_hex_ok(base + 9);
	}
	return false;
}

bool
wuji_fat_map_qca_bt_fw(const char *req, char *out_path, size_t out_cap)
{
	if (!req || !req[0] || !out_path || out_cap < 24U || has_dotdot(req)) {
		return false;
	}
	/* Direct allowlisted image/brhbt* path: normalize to lowercase */
	if (wuji_fat_bt_path_allowed(req)) {
		size_t n = strlen(req);
		if (n + 1U > out_cap) {
			return false;
		}
		for (size_t i = 0U; i < n; ++i) {
			out_path[i] = ascii_lower(req[i]);
		}
		out_path[n] = '\0';
		return true;
	}
	/* Translate QcaBluetooth / Linux btqca.c WCN7850 paths ("qca/hmt*") -> "image/brh*" */
	const char *base = req;
	if (has_prefix_ci(req, "qca/", 4U)) {
		base = req + 4;
	}
	for (const char *p = base; *p != '\0'; ++p) {
		if (*p == '/' || *p == '\\') {
			return false;
		}
	}

	char buf[32];
	/* qca/hmtbtfw<XX>.tlv|.mbn -> image/brhbtfw<XX>.tlv|.mbn */
	if (has_prefix_ci(base, "hmtbtfw", 7U) && strlen(base) == 13U &&
	    hex_digit(base[7]) >= 0 && hex_digit(base[8]) >= 0 &&
	    (streq_ci(base + 9, ".tlv") || streq_ci(base + 9, ".mbn"))) {
		memcpy(buf, "image/brhbtfw", 13U);
		buf[13] = ascii_lower(base[7]);
		buf[14] = ascii_lower(base[8]);
		buf[15] = '.';
		buf[16] = ascii_lower(base[10]);
		buf[17] = ascii_lower(base[11]);
		buf[18] = ascii_lower(base[12]);
		buf[19] = '\0';
		return copy_path(buf, out_path, out_cap);
	}
	/* qca/hmtnv<XX>.bin|.b<hex2..4> -> image/brhbtnv<XX>.bin|.b<hex2..4> */
	if (has_prefix_ci(base, "hmtnv", 5U) && strlen(base) >= 11U &&
	    hex_digit(base[5]) >= 0 && hex_digit(base[6]) >= 0) {
		const char *ext = base + 7;
		if (!streq_ci(ext, ".bin") && !bt_ext_hex_ok(ext)) {
			return false;
		}
		size_t ext_len = strlen(ext);
		if (15U + ext_len + 1U > sizeof(buf)) {
			return false;
		}
		memcpy(buf, "image/brhbtnv", 13U);
		buf[13] = ascii_lower(base[5]);
		buf[14] = ascii_lower(base[6]);
		for (size_t i = 0U; i < ext_len; ++i) {
			buf[15U + i] = ascii_lower(ext[i]);
		}
		buf[15U + ext_len] = '\0';
		return copy_path(buf, out_path, out_cap);
	}
	return false;
}

int
wuji_fat_bt_read_file(struct wuji_fat16_vol *vol, const char *path,
                      void *dst, size_t dst_cap, size_t *size_out)
{
	static const uint32_t kMaxBtFwBytes = 4U * 1024U * 1024U;
	if (!vol || !vol->mounted || !path || !size_out) {
		return WUJI_FAT16_ERR_ARG;
	}
	if (!wuji_fat_bt_path_allowed(path)) {
		return WUJI_FAT16_ERR_DENIED;
	}
	struct wuji_fat16_file f;
	int rc = wuji_fat16_open(vol, path, &f);
	if (rc != WUJI_FAT16_OK) {
		return rc;
	}
	if (f.is_dir) {
		return WUJI_FAT16_ERR_IS_DIR;
	}
	if (f.size == 0U || f.size > kMaxBtFwBytes) {
		return WUJI_FAT16_ERR_TOO_BIG;
	}
	*size_out = f.size;
	if (dst == NULL) {
		return dst_cap == 0U ? WUJI_FAT16_OK : WUJI_FAT16_ERR_ARG;
	}
	if (dst_cap < f.size) {
		return WUJI_FAT16_ERR_RANGE;
	}
	return wuji_fat16_read(vol, &f, 0ULL, dst, f.size);
}
