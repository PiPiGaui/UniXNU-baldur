/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Lenovo Legion Tab Y700 Gen 5 (TB323FU / baldur, SM8850P / Kaanapali)
 * Strictly Read-Only Android `super` (liblp v10) + ext4 Extent Firmware Reader.
 *
 * Reads allowlisted /vendor/firmware/<name> blobs (e.g. vpu40_2v.mbn) directly
 * from UFS LUN 0 `super` -> `vendor_a`/`vendor_b` without writing a single block.
 * Pure freestanding C11, zero dynamic allocation, host ASan/UBSan testable.
 */
#ifndef BALDUR_UFS_SUPER_EXT4_H
#define BALDUR_UFS_SUPER_EXT4_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define BALDUR_SUPER_BLK_BYTES     4096U
#define BALDUR_SUPER_MAX_FW_BYTES  (8U * 1024U * 1024U)
#define BALDUR_SUPER_MAX_EXTENTS   8U

enum baldur_super_rc {
	BALDUR_SUPER_OK        = 0,
	BALDUR_SUPER_EINVAL    = -22,
	BALDUR_SUPER_EACCES    = -13,
	BALDUR_SUPER_ENOENT    = -2,
	BALDUR_SUPER_EIO       = -5,
	BALDUR_SUPER_EFBIG     = -27,
	BALDUR_SUPER_ERANGE    = -34,
};

typedef int (*baldur_super_block_read_fn)(void *ctx, uint64_t lba_4k,
                                          uint32_t count_4k, void *dst);

struct baldur_super_linear_ext {
	uint64_t logical_off;
	uint64_t phys_off;
	uint64_t length;
};

/* Heap-allocated scratch context (avoids placing 4 KiB+ buffers on kernel stack). */
struct baldur_super_ctx {
	baldur_super_block_read_fn read_fn;
	void                      *read_ctx;
	uint64_t                   super_first_lba;
	uint64_t                   super_blocks;
	uint64_t                   cached_lba;
	bool                       cached_valid;
	uint8_t                    blk[BALDUR_SUPER_BLK_BYTES];
	uint8_t                    dir_blk[BALDUR_SUPER_BLK_BYTES];
	uint8_t                    ext_blk[3][BALDUR_SUPER_BLK_BYTES];
	struct baldur_super_linear_ext part_exts[BALDUR_SUPER_MAX_EXTENTS];
	uint32_t                   part_ext_count;
	uint64_t                   part_bytes;
	uint32_t                   fs_block_size;
	uint32_t                   inodes_per_group;
	uint32_t                   inode_size;
	uint32_t                   first_data_block;
	uint32_t                   desc_size;
	uint64_t                   gd_off;
};

/* Allowlist check for strictly read-only vendor firmware basenames. */
bool baldur_super_fw_name_allowed(const char *fw_name);

/* Allowlist check for strictly read-only dsp_a/dsp_b partition relative paths. */
bool baldur_dsp_fw_name_allowed(const char *rel_path);

/*
 * Locate and read /firmware/<fw_name> from Android `super` -> vendor_<slot>.
 * If out_buf == NULL, queries the exact file size into *out_size and returns 0.
 * If out_buf != NULL, requires out_cap >= file_size and copies exact file bytes.
 * Never performs any write operation.
 */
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
                                     char *slot_used_out);

/*
 * Read an allowlisted relative path (e.g. "cdsp/fastrpc_shell_unsigned_3")
 * directly from a raw GPT ext4 partition (such as UFS LUN 4 `dsp_a`/`dsp_b`).
 * If out_buf == NULL, queries the exact file size into *out_size and returns 0.
 * Never performs any write operation.
 */
int baldur_raw_ext4_read_file(struct baldur_super_ctx *s,
                              baldur_super_block_read_fn read_fn,
                              void *read_ctx,
                              uint64_t part_first_lba,
                              uint64_t part_blocks,
                              const char *rel_path,
                              uint8_t *out_buf,
                              size_t out_cap,
                              size_t *out_size,
                              uint32_t *sb_magic_out);

#ifdef __cplusplus
}
#endif

#endif /* BALDUR_UFS_SUPER_EXT4_H */
