/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Lenovo Legion Tab Y700 Gen 5 (TB323FU / baldur, SM8850P / Kaanapali)
 * Strictly Read-Only Android `super` (liblp v10) + ext4 Extent Firmware Reader.
 */
#include "BaldurUfsSuperExt4.h"

#include <string.h>

static uint16_t rd_le16(const uint8_t *p)
{
	return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t rd_le32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
	       ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t rd_le64(const uint8_t *p)
{
	return (uint64_t)rd_le32(p) | ((uint64_t)rd_le32(p + 4U) << 32);
}

bool baldur_super_fw_name_allowed(const char *fw_name)
{
	if (!fw_name || !fw_name[0]) return false;
	static const char *const kAllowed[] = {
		"vpu40_2v.mbn",
		"gen80200_gmu.bin",
		"gen80200_sqe.fw",
		"gen80200_aqe.fw",
		"gen80200_zap.mbn",
		"novatek_ts_fw.bin",
		"aw882xx_acf.bin",
		"dsp/cdsp/fastrpc_shell_unsigned_3",
		"dsp/cdsp/fastrpc_shell_unsigned",
		"dsp/fastrpc_shell_unsigned_3",
		"dsp/cdsp/fastrpc_shell_3",
		"lib/rfsa/adsp/fastrpc_shell_unsigned_3",
	};
	for (size_t i = 0; i < sizeof(kAllowed) / sizeof(kAllowed[0]); ++i) {
		if (strcmp(fw_name, kAllowed[i]) == 0) return true;
	}
	return false;
}

bool baldur_dsp_fw_name_allowed(const char *rel_path)
{
	if (!rel_path || !rel_path[0]) return false;
	static const char *const kDspAllowed[] = {
		"cdsp/fastrpc_shell_unsigned_3",
		"cdsp/fastrpc_shell_unsigned",
		"fastrpc_shell_unsigned_3",
		"cdsp/fastrpc_shell_3",
		"adsp/fastrpc_shell_unsigned_3",
	};
	for (size_t i = 0; i < sizeof(kDspAllowed) / sizeof(kDspAllowed[0]); ++i) {
		if (strcmp(rel_path, kDspAllowed[i]) == 0) return true;
	}
	return false;
}

static int super_read_raw(struct baldur_super_ctx *s, uint64_t off, size_t len, uint8_t *dst)
{
	if (!s || !s->read_fn || !dst) return BALDUR_SUPER_EINVAL;
	if (len == 0U) return BALDUR_SUPER_OK;
	const uint64_t total_bytes = s->super_blocks * (uint64_t)BALDUR_SUPER_BLK_BYTES;
	if (s->super_blocks > (UINT64_MAX / BALDUR_SUPER_BLK_BYTES) ||
	    off > total_bytes || len > total_bytes - off) {
		return BALDUR_SUPER_ERANGE;
	}
	size_t done = 0U;
	while (done < len) {
		const uint64_t cur = off + done;
		const uint64_t rel_lba = cur / BALDUR_SUPER_BLK_BYTES;
		const size_t blk_off = (size_t)(cur % BALDUR_SUPER_BLK_BYTES);
		const size_t take = (len - done < BALDUR_SUPER_BLK_BYTES - blk_off)
		    ? (len - done) : (BALDUR_SUPER_BLK_BYTES - blk_off);

		/* Fast path: full aligned 4 KiB blocks read directly into dst (up to 64 blocks). */
		if (blk_off == 0U && (len - done) >= BALDUR_SUPER_BLK_BYTES) {
			uint32_t blks = (uint32_t)((len - done) / BALDUR_SUPER_BLK_BYTES);
			if (blks > 64U) blks = 64U;
			if (s->read_fn(s->read_ctx, s->super_first_lba + rel_lba, blks, dst + done) != 0) {
				return BALDUR_SUPER_EIO;
			}
			done += (size_t)blks * BALDUR_SUPER_BLK_BYTES;
			continue;
		}

		if (!s->cached_valid || s->cached_lba != rel_lba) {
			if (s->read_fn(s->read_ctx, s->super_first_lba + rel_lba, 1U, s->blk) != 0) {
				s->cached_valid = false;
				return BALDUR_SUPER_EIO;
			}
			s->cached_lba = rel_lba;
			s->cached_valid = true;
		}
		memcpy(dst + done, s->blk + blk_off, take);
		done += take;
	}
	return BALDUR_SUPER_OK;
}

static int part_read_raw(struct baldur_super_ctx *s, uint64_t off, size_t len, uint8_t *dst)
{
	if (!s || !dst) return BALDUR_SUPER_EINVAL;
	if (len == 0U) return BALDUR_SUPER_OK;
	if (off > s->part_bytes || len > s->part_bytes - off) return BALDUR_SUPER_ERANGE;

	size_t done = 0U;
	while (done < len) {
		const uint64_t cur = off + done;
		bool found = false;
		for (uint32_t i = 0U; i < s->part_ext_count; ++i) {
			const struct baldur_super_linear_ext *e = &s->part_exts[i];
			if (cur >= e->logical_off && cur < e->logical_off + e->length) {
				const uint64_t in_ext = cur - e->logical_off;
				const uint64_t avail = e->length - in_ext;
				const size_t take = (len - done < avail) ? (len - done) : (size_t)avail;
				const int rc = super_read_raw(s, e->phys_off + in_ext, take, dst + done);
				if (rc != BALDUR_SUPER_OK) return rc;
				done += take;
				found = true;
				break;
			}
		}
		if (!found) return BALDUR_SUPER_ERANGE;
	}
	return BALDUR_SUPER_OK;
}

static int find_lp_partition(struct baldur_super_ctx *s, const char *part_name)
{
	uint8_t geo[52];
	int rc = super_read_raw(s, 4096ULL, sizeof(geo), geo);
	if (rc != BALDUR_SUPER_OK) return rc;
	const uint32_t g_magic = rd_le32(geo + 0U);
	const uint32_t g_size  = rd_le32(geo + 4U);
	const uint32_t max_md  = rd_le32(geo + 40U);
	const uint32_t slots   = rd_le32(geo + 44U);
	if (g_magic != 0x616C4467U || g_size < 52U || slots == 0U || max_md < 128U || max_md > 262144U) {
		return BALDUR_SUPER_ENOENT;
	}

	/* Android liblp primary metadata slot 0 starts at byte offset 12288 (3 * 4096). */
	const uint64_t md_off = 12288ULL;
	uint8_t hdr[128];
	rc = super_read_raw(s, md_off, sizeof(hdr), hdr);
	if (rc != BALDUR_SUPER_OK) return rc;
	const uint32_t h_magic   = rd_le32(hdr + 0U);
	const uint16_t h_major   = rd_le16(hdr + 4U);
	const uint32_t hdr_size  = rd_le32(hdr + 8U);
	const uint32_t tbl_size  = rd_le32(hdr + 44U);
	if (h_magic != 0x414C5030U || h_major != 10U || hdr_size < 104U ||
	    hdr_size > max_md || tbl_size > max_md - hdr_size) {
		return BALDUR_SUPER_ENOENT;
	}

	const uint32_t parts_off  = rd_le32(hdr + 80U);
	const uint32_t parts_num  = rd_le32(hdr + 84U);
	const uint32_t parts_size = rd_le32(hdr + 88U);
	const uint32_t exts_off   = rd_le32(hdr + 92U);
	const uint32_t exts_num   = rd_le32(hdr + 96U);
	const uint32_t exts_size  = rd_le32(hdr + 100U);

	if (parts_size < 52U || parts_size > 128U || exts_size < 24U || exts_size > 64U ||
	    parts_num == 0U || parts_num > 256U || exts_num > 1024U) {
		return BALDUR_SUPER_ENOENT;
	}
	if ((uint64_t)parts_off + (uint64_t)parts_num * parts_size > tbl_size ||
	    (uint64_t)exts_off + (uint64_t)exts_num * exts_size > tbl_size) {
		return BALDUR_SUPER_ERANGE;
	}

	const size_t want_len = strlen(part_name);
	if (want_len == 0U || want_len >= 36U) return BALDUR_SUPER_EINVAL;

	for (uint32_t i = 0U; i < parts_num; ++i) {
		uint8_t pe[128];
		rc = super_read_raw(s, md_off + hdr_size + parts_off + (uint64_t)i * parts_size,
		                    parts_size, pe);
		if (rc != BALDUR_SUPER_OK) return rc;
		char pname[37];
		memcpy(pname, pe, 36U);
		pname[36] = '\0';
		if (strcmp(pname, part_name) != 0) continue;

		const uint32_t first_ext = rd_le32(pe + 40U);
		const uint32_t ext_cnt   = rd_le32(pe + 44U);
		if (ext_cnt == 0U || ext_cnt > BALDUR_SUPER_MAX_EXTENTS ||
		    first_ext > exts_num || ext_cnt > exts_num - first_ext) {
			return BALDUR_SUPER_ENOENT;
		}
		s->part_ext_count = 0U;
		s->part_bytes = 0ULL;
		for (uint32_t k = 0U; k < ext_cnt; ++k) {
			uint8_t ee[64];
			rc = super_read_raw(s, md_off + hdr_size + exts_off +
			                    (uint64_t)(first_ext + k) * exts_size, exts_size, ee);
			if (rc != BALDUR_SUPER_OK) return rc;
			const uint64_t num_sectors = rd_le64(ee + 0U);
			const uint32_t target_type = rd_le32(ee + 8U);
			const uint64_t target_data = rd_le64(ee + 12U);
			if (target_type != 0U || num_sectors == 0U ||
			    num_sectors > (UINT64_MAX / 512ULL) ||
			    target_data > (UINT64_MAX / 512ULL)) {
				return BALDUR_SUPER_ENOENT;
			}
			const uint64_t ext_len = num_sectors * 512ULL;
			const uint64_t ext_phys = target_data * 512ULL;
			if (s->part_ext_count > 0U &&
			    s->part_exts[s->part_ext_count - 1U].phys_off +
			    s->part_exts[s->part_ext_count - 1U].length == ext_phys) {
				s->part_exts[s->part_ext_count - 1U].length += ext_len;
			} else {
				struct baldur_super_linear_ext *dst = &s->part_exts[s->part_ext_count++];
				dst->logical_off = s->part_bytes;
				dst->phys_off = ext_phys;
				dst->length = ext_len;
			}
			s->part_bytes += ext_len;
		}
		return s->part_bytes >= 4096ULL ? BALDUR_SUPER_OK : BALDUR_SUPER_ENOENT;
	}
	return BALDUR_SUPER_ENOENT;
}

static int ext4_mount(struct baldur_super_ctx *s)
{
	uint8_t sb[256];
	const int rc = part_read_raw(s, 1024ULL, sizeof(sb), sb);
	if (rc != BALDUR_SUPER_OK) return rc;
	if (rd_le16(sb + 0x38U) != 0xEF53U) return BALDUR_SUPER_ENOENT;

	const uint32_t log_bs = rd_le32(sb + 0x18U);
	if (log_bs > 2U) return BALDUR_SUPER_ENOENT; /* support 1K/2K/4K ext4 blocks */
	s->fs_block_size = 1024U << log_bs;
	s->inodes_per_group = rd_le32(sb + 0x28U);
	s->inode_size = rd_le16(sb + 0x58U);
	if (s->inode_size == 0U) s->inode_size = 128U;
	s->first_data_block = rd_le32(sb + 0x14U);
	s->desc_size = rd_le16(sb + 0xFEU);
	if (s->desc_size < 32U) s->desc_size = 32U;
	if (s->inodes_per_group == 0U || s->inode_size < 128U || s->inode_size > 1024U ||
	    s->desc_size > 256U) {
		return BALDUR_SUPER_ENOENT;
	}
	s->gd_off = (uint64_t)(s->first_data_block + 1U) * (uint64_t)s->fs_block_size;
	return BALDUR_SUPER_OK;
}

static int ext4_read_inode(struct baldur_super_ctx *s, uint32_t ino, uint8_t inode_raw[128])
{
	if (ino == 0U) return BALDUR_SUPER_ENOENT;
	const uint32_t group = (ino - 1U) / s->inodes_per_group;
	const uint32_t index = (ino - 1U) % s->inodes_per_group;

	uint8_t gd[64];
	const size_t gd_read = s->desc_size >= 64U ? 64U : 32U;
	int rc = part_read_raw(s, s->gd_off + (uint64_t)group * s->desc_size, gd_read, gd);
	if (rc != BALDUR_SUPER_OK) return rc;
	const uint64_t itbl_lo = rd_le32(gd + 8U);
	const uint64_t itbl_hi = (gd_read >= 64U) ? rd_le32(gd + 40U) : 0ULL;
	const uint64_t itbl_blk = (itbl_hi << 32) | itbl_lo;
	if (itbl_blk > (UINT64_MAX / s->fs_block_size)) return BALDUR_SUPER_ERANGE;
	const uint64_t off = itbl_blk * (uint64_t)s->fs_block_size + (uint64_t)index * s->inode_size;
	return part_read_raw(s, off, 128U, inode_raw);
}

typedef int (*ext4_extent_cb)(struct baldur_super_ctx *s, uint32_t lblk,
                              uint16_t len_blks, uint64_t pblk, void *arg);

static int ext4_walk_extents(struct baldur_super_ctx *s, const uint8_t *node,
                             size_t node_bytes, uint32_t max_depth,
                             ext4_extent_cb cb, void *arg, uint32_t *visited_out)
{
	if (node_bytes < 12U) return BALDUR_SUPER_ERANGE;
	const uint16_t magic   = rd_le16(node + 0U);
	const uint16_t entries = rd_le16(node + 2U);
	const uint16_t depth   = rd_le16(node + 6U);
	if (magic != 0xF30AU || depth > 3U || depth > max_depth) return BALDUR_SUPER_ENOENT;
	if ((size_t)entries > (node_bytes - 12U) / 12U) return BALDUR_SUPER_ERANGE;

	for (uint16_t i = 0U; i < entries; ++i) {
		if (++(*visited_out) > 4096U) return BALDUR_SUPER_ERANGE;
		const uint8_t *ent = node + 12U + (size_t)i * 12U;
		if (depth == 0U) {
			const uint32_t lblk = rd_le32(ent + 0U);
			const uint16_t elen = rd_le16(ent + 4U);
			const uint64_t hi   = rd_le16(ent + 6U);
			const uint64_t lo   = rd_le32(ent + 8U);
			if (elen == 0U || elen > 32768U) continue; /* skip empty/unwritten extent */
			const int rc = cb(s, lblk, elen, (hi << 32) | lo, arg);
			if (rc != BALDUR_SUPER_OK) return rc;
		} else {
			const uint64_t lo = rd_le32(ent + 4U);
			const uint64_t hi = rd_le16(ent + 8U);
			const uint64_t child_blk = (hi << 32) | lo;
			if (child_blk > (UINT64_MAX / s->fs_block_size)) return BALDUR_SUPER_ERANGE;
			uint8_t *buf = s->ext_blk[depth - 1U];
			int rc = part_read_raw(s, child_blk * (uint64_t)s->fs_block_size, s->fs_block_size, buf);
			if (rc != BALDUR_SUPER_OK) return rc;
			rc = ext4_walk_extents(s, buf, s->fs_block_size, depth - 1U, cb, arg, visited_out);
			if (rc != BALDUR_SUPER_OK) return rc;
		}
	}
	return BALDUR_SUPER_OK;
}

struct dir_find_arg {
	const char *want;
	size_t      want_len;
	uint32_t    found_ino;
};

static int dir_extent_cb(struct baldur_super_ctx *s, uint32_t lblk,
                         uint16_t len_blks, uint64_t pblk, void *arg)
{
	(void)lblk;
	struct dir_find_arg *d = (struct dir_find_arg *)arg;
	if (d->found_ino != 0U) return BALDUR_SUPER_OK;
	for (uint16_t b = 0U; b < len_blks; ++b) {
		const uint64_t blk_off = (pblk + (uint64_t)b) * (uint64_t)s->fs_block_size;
		const int rc = part_read_raw(s, blk_off, s->fs_block_size, s->dir_blk);
		if (rc != BALDUR_SUPER_OK) return rc;
		size_t off = 0U;
		while (off + 8U <= s->fs_block_size) {
			const uint32_t child = rd_le32(s->dir_blk + off);
			const uint16_t rec_len = rd_le16(s->dir_blk + off + 4U);
			const uint8_t name_len = s->dir_blk[off + 6U];
			if (rec_len < 8U || off + rec_len > s->fs_block_size) break;
			if (child != 0U && name_len == d->want_len &&
			    off + 8U + name_len <= off + rec_len &&
			    memcmp(s->dir_blk + off + 8U, d->want, d->want_len) == 0) {
				d->found_ino = child;
				return BALDUR_SUPER_OK;
			}
			off += rec_len;
		}
	}
	return BALDUR_SUPER_OK;
}

static int ext4_dir_lookup(struct baldur_super_ctx *s, uint32_t dir_ino,
                           const char *name, uint32_t *out_ino)
{
	uint8_t inode_raw[128];
	int rc = ext4_read_inode(s, dir_ino, inode_raw);
	if (rc != BALDUR_SUPER_OK) return rc;
	const uint32_t flags = rd_le32(inode_raw + 32U);
	if ((flags & 0x80000U) == 0U) return BALDUR_SUPER_ENOENT;

	struct dir_find_arg d = { name, strlen(name), 0U };
	uint32_t visited = 0U;
	rc = ext4_walk_extents(s, inode_raw + 40U, 60U, 3U, dir_extent_cb, &d, &visited);
	if (rc != BALDUR_SUPER_OK) return rc;
	if (d.found_ino == 0U) return BALDUR_SUPER_ENOENT;
	*out_ino = d.found_ino;
	return BALDUR_SUPER_OK;
}

struct file_copy_arg {
	uint8_t *dst;
	size_t   file_size;
};

static int file_extent_cb(struct baldur_super_ctx *s, uint32_t lblk,
                          uint16_t len_blks, uint64_t pblk, void *arg)
{
	struct file_copy_arg *f = (struct file_copy_arg *)arg;
	const uint64_t log_off = (uint64_t)lblk * (uint64_t)s->fs_block_size;
	if (log_off >= f->file_size) return BALDUR_SUPER_OK;
	uint64_t take = (uint64_t)len_blks * (uint64_t)s->fs_block_size;
	if (take > f->file_size - log_off) take = f->file_size - log_off;
	return part_read_raw(s, pblk * (uint64_t)s->fs_block_size, (size_t)take, f->dst + log_off);
}

int baldur_super_ext4_read_vendor_fw(struct baldur_super_ctx *s,
                                     baldur_super_block_read_fn read_fn,
                                     void *read_ctx,
                                     uint64_t super_first_lba,
                                     uint64_t super_blocks,
                                     char preferred_slot,
                                     const char *fw_name,
                                     uint8_t *out_buf,
                                     size_t out_cap,
                                     size_t *out_size,
                                     char *slot_used_out)
{
	if (!s || !read_fn || !fw_name || !out_size || super_blocks < 16ULL) {
		return BALDUR_SUPER_EINVAL;
	}
	*out_size = 0U;
	if (slot_used_out) *slot_used_out = '\0';
	if (!baldur_super_fw_name_allowed(fw_name)) {
		return BALDUR_SUPER_EACCES;
	}

	memset(s, 0, sizeof(*s));
	s->read_fn = read_fn;
	s->read_ctx = read_ctx;
	s->super_first_lba = super_first_lba;
	s->super_blocks = super_blocks;

	const char slots[2] = {
		(preferred_slot == 'b') ? 'b' : 'a',
		(preferred_slot == 'b') ? 'a' : 'b',
	};
	int rc = BALDUR_SUPER_ENOENT;
	for (unsigned si = 0U; si < 2U; ++si) {
		char pname[16] = "vendor_a";
		pname[7] = slots[si];
		rc = find_lp_partition(s, pname);
		if (rc != BALDUR_SUPER_OK) continue;
		rc = ext4_mount(s);
		if (rc != BALDUR_SUPER_OK) continue;

		uint32_t file_ino = 0U;
		if (strchr(fw_name, '/') == NULL) {
			uint32_t fw_dir_ino = 0U;
			rc = ext4_dir_lookup(s, 2U, "firmware", &fw_dir_ino);
			if (rc != BALDUR_SUPER_OK) continue;
			rc = ext4_dir_lookup(s, fw_dir_ino, fw_name, &file_ino);
			if (rc != BALDUR_SUPER_OK) continue;
		} else {
			uint32_t cur_ino = 2U;
			const char *p = fw_name;
			rc = BALDUR_SUPER_OK;
			while (*p) {
				while (*p == '/') ++p;
				if (!*p) break;
				const char *slash = strchr(p, '/');
				const size_t clen = slash ? (size_t)(slash - p) : strlen(p);
				if (clen == 0U || clen >= 64U) {
					rc = BALDUR_SUPER_EINVAL;
					break;
				}
				char comp[64];
				memcpy(comp, p, clen);
				comp[clen] = '\0';
				uint32_t next_ino = 0U;
				rc = ext4_dir_lookup(s, cur_ino, comp, &next_ino);
				if (rc != BALDUR_SUPER_OK) break;
				cur_ino = next_ino;
				p = slash ? (slash + 1) : (p + clen);
			}
			if (rc != BALDUR_SUPER_OK || cur_ino == 2U) continue;
			file_ino = cur_ino;
		}

		uint8_t finode[128];
		rc = ext4_read_inode(s, file_ino, finode);
		if (rc != BALDUR_SUPER_OK) return rc;
		const uint32_t flags = rd_le32(finode + 32U);
		if ((flags & 0x80000U) == 0U) return BALDUR_SUPER_ENOENT;
		const uint64_t fsize = (uint64_t)rd_le32(finode + 4U) |
		                       ((uint64_t)rd_le32(finode + 108U) << 32);
		if (fsize == 0ULL || fsize > BALDUR_SUPER_MAX_FW_BYTES) {
			return BALDUR_SUPER_EFBIG;
		}
		*out_size = (size_t)fsize;
		if (slot_used_out) *slot_used_out = slots[si];
		if (!out_buf) {
			return BALDUR_SUPER_OK;
		}
		if (out_cap < (size_t)fsize) {
			return BALDUR_SUPER_ERANGE;
		}
		memset(out_buf, 0, (size_t)fsize);
		struct file_copy_arg farg = { out_buf, (size_t)fsize };
		uint32_t visited = 0U;
		return ext4_walk_extents(s, finode + 40U, 60U, 3U, file_extent_cb, &farg, &visited);
	}
	return rc;
}

int baldur_raw_ext4_read_file(struct baldur_super_ctx *s,
                              baldur_super_block_read_fn read_fn,
                              void *read_ctx,
                              uint64_t part_first_lba,
                              uint64_t part_blocks,
                              const char *rel_path,
                              uint8_t *out_buf,
                              size_t out_cap,
                              size_t *out_size,
                              uint32_t *sb_magic_out)
{
	if (sb_magic_out) *sb_magic_out = 0U;
	if (!s || !read_fn || !rel_path || !out_size || part_blocks < 4ULL) {
		return BALDUR_SUPER_EINVAL;
	}
	*out_size = 0U;
	if (!baldur_dsp_fw_name_allowed(rel_path)) {
		return BALDUR_SUPER_EACCES;
	}
	if (part_blocks > (UINT64_MAX / BALDUR_SUPER_BLK_BYTES)) {
		return BALDUR_SUPER_ERANGE;
	}

	memset(s, 0, sizeof(*s));
	s->read_fn = read_fn;
	s->read_ctx = read_ctx;
	s->super_first_lba = part_first_lba;
	s->super_blocks = part_blocks;
	s->part_ext_count = 1U;
	s->part_exts[0].logical_off = 0ULL;
	s->part_exts[0].phys_off = 0ULL;
	s->part_exts[0].length = part_blocks * (uint64_t)BALDUR_SUPER_BLK_BYTES;
	s->part_bytes = s->part_exts[0].length;

	if (sb_magic_out) {
		uint8_t probe[64];
		if (part_read_raw(s, 1024ULL, sizeof(probe), probe) == BALDUR_SUPER_OK) {
			/* Pack low 16b ext4 magic (@+0x38) and high 16b of offset 1024 word0 (e.g. EROFS 0xE0F5E1E2) */
			const uint32_t w0 = rd_le32(probe + 0U);
			const uint16_t ext4m = rd_le16(probe + 0x38U);
			*sb_magic_out = ((w0 & 0xFFFFU) << 16) | ext4m;
		}
	}

	int rc = ext4_mount(s);
	if (rc != BALDUR_SUPER_OK) return rc;

	uint32_t cur_ino = 2U;
	const char *p = rel_path;
	while (*p) {
		while (*p == '/') ++p;
		if (!*p) break;
		const char *slash = strchr(p, '/');
		const size_t clen = slash ? (size_t)(slash - p) : strlen(p);
		if (clen == 0U || clen >= 64U) return BALDUR_SUPER_EINVAL;
		char comp[64];
		memcpy(comp, p, clen);
		comp[clen] = '\0';
		uint32_t next_ino = 0U;
		rc = ext4_dir_lookup(s, cur_ino, comp, &next_ino);
		if (rc != BALDUR_SUPER_OK) return rc;
		cur_ino = next_ino;
		p = slash ? (slash + 1) : (p + clen);
	}
	if (cur_ino == 2U) return BALDUR_SUPER_ENOENT;

	uint8_t finode[128];
	rc = ext4_read_inode(s, cur_ino, finode);
	if (rc != BALDUR_SUPER_OK) return rc;
	const uint32_t flags = rd_le32(finode + 32U);
	if ((flags & 0x80000U) == 0U) return BALDUR_SUPER_ENOENT;
	const uint64_t fsize = (uint64_t)rd_le32(finode + 4U) |
	                       ((uint64_t)rd_le32(finode + 108U) << 32);
	if (fsize == 0ULL || fsize > BALDUR_SUPER_MAX_FW_BYTES) {
		return BALDUR_SUPER_EFBIG;
	}
	*out_size = (size_t)fsize;
	if (!out_buf) return BALDUR_SUPER_OK;
	if (out_cap < (size_t)fsize) return BALDUR_SUPER_ERANGE;

	memset(out_buf, 0, (size_t)fsize);
	struct file_copy_arg farg = { out_buf, (size_t)fsize };
	uint32_t visited = 0U;
	return ext4_walk_extents(s, finode + 40U, 60U, 3U, file_extent_cb, &farg, &visited);
}
