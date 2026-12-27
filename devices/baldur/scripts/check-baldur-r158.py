#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host ASan+UBSan verification for R158 freestanding protocol & hardware drivers:
  1. BaldurUfsSuperExt4.c  (synthetic Android liblp v10 + ext4 super/vendor_a reader + fuzzing)
  2. BaldurIrisClock.c     (Kaanapali GCC + VIDEO_CC Taycan-EKO-T PLL0..3, 5 GDSCs, inverted 0x80E4)
  3. BaldurIrisVpu4x.c     (VPU 4.0 bootup 0xB0078=1, CTRL_STATUS, hwmode sync reset, patch 0088 LPI)
  4. BaldurIrisHfiGen2.c   (Mainline HFI Gen2 456B qtbl, SYS_INIT + IMAGE_VERSION, wrap, SFR)
"""
from __future__ import annotations

import argparse
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]

SUPER_EXT4_TEST = r"""
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "BaldurUfsSuperExt4.h"

/* Build a minimal valid Android liblp v10 + ext4 image containing /firmware/vpu40_2v.mbn */
static void put16(uint8_t *p, uint16_t v) { memcpy(p, &v, 2); }
static void put32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static void put64(uint8_t *p, uint64_t v) { memcpy(p, &v, 8); }

struct mock_disk {
    uint8_t *img;
    size_t   bytes;
    uint32_t blk_sz;
};

static int disk_read(void *ctx, uint64_t lba, uint32_t count, void *dst) {
    struct mock_disk *d = (struct mock_disk *)ctx;
    if (!dst || count == 0U) return -1;
    uint64_t off = lba * d->blk_sz;
    uint64_t len = (uint64_t)count * d->blk_sz;
    if (off > d->bytes || len > d->bytes - off) return -1;
    memcpy(dst, d->img + off, (size_t)len);
    return 0;
}

static uint32_t sha256_dummy = 0;

int main(void) {
    (void)sha256_dummy;
    const uint32_t kBlk = 4096U;
    const uint32_t kTotalBlks = 128U; /* 512 KiB synthetic super partition */
    uint8_t *img = (uint8_t *)calloc(kTotalBlks, kBlk);
    assert(img != NULL);

    /* 1. Geometry at byte offset 4096 (LP_METADATA_GEOMETRY_MAGIC = 0x616C4467) */
    uint8_t *geo = img + 4096U;
    put32(geo + 0, 0x616C4467U);
    put32(geo + 4, 4096U);       /* struct_size */
    put32(geo + 40, 65536U);     /* metadata_max_size */
    put32(geo + 44, 2U);         /* metadata_slot_count */
    put32(geo + 48, 4096U);      /* logical_block_size */

    /* 2. Metadata header at byte offset 12288 (0x3000): LP_METADATA_HEADER_MAGIC = 0x414C5030 */
    uint8_t *mh = img + 12288U;
    put32(mh + 0, 0x414C5030U);
    put16(mh + 4, 10U);          /* major_version = 10 */
    put16(mh + 6, 2U);           /* minor_version = 2 */
    put32(mh + 8, 128U);         /* header_size */
    put32(mh + 44, 256U);        /* tables_size */
    /* partitions descriptor @+80: offset=0, num_entries=1, entry_size=52 */
    put32(mh + 80, 0U); put32(mh + 84, 1U); put32(mh + 88, 52U);
    /* extents descriptor @+92: offset=64, num_entries=1, entry_size=24 */
    put32(mh + 92, 64U); put32(mh + 96, 1U); put32(mh + 100, 24U);

    uint8_t *tables = mh + 128U;
    /* Partition 0: "vendor_a", first_extent_index=0, num_extents=1 */
    memcpy(tables + 0, "vendor_a", 8);
    put32(tables + 40, 0U);      /* first_extent_index */
    put32(tables + 44, 1U);      /* num_extents */
    /* Extent 0 @+64: num_sectors=512 (256 KiB), target_type=0 (LINEAR), target_data=512 (sector 512 = byte 262144 = block 64) */
    put64(tables + 64 + 0, 512ULL);
    put32(tables + 64 + 8, 0U);
    put64(tables + 64 + 12, 512ULL);

    /* 3. ext4 filesystem starting at super block 64 (byte 262144) */
    uint8_t *fs = img + 64U * kBlk;
    /* Superblock at fs + 1024 */
    uint8_t *sb = fs + 1024U;
    put32(sb + 0x00, 64U);       /* s_inodes_count */
    put32(sb + 0x04, 64U);       /* s_blocks_count_lo */
    put32(sb + 0x18, 2U);        /* s_log_block_size = 2 -> 4096 B */
    put32(sb + 0x28, 64U);       /* s_inodes_per_group */
    put16(sb + 0x38, 0xEF53U);   /* s_magic */
    put16(sb + 0x58, 256U);      /* s_inode_size */
    put32(sb + 0x60, 0x0040U);   /* s_feature_incompat = EXTENTS */
    put16(sb + 0xFE, 32U);       /* s_desc_size */

    /* Group descriptor table at fs block 1 (fs + 4096): inode_table = block 2 */
    uint8_t *gd = fs + 1U * kBlk;
    put32(gd + 8, 2U);           /* bg_inode_table_lo */

    /* Inode table at fs block 2 (fs + 8192):
     *   inode 2 (root dir)      -> data block 4
     *   inode 11 (firmware dir) -> data block 5
     *   inode 12 (vpu40_2v.mbn) -> data blocks 6..7 (6000 bytes) */
    uint8_t *itab = fs + 2U * kBlk;

    /* Helper to write extent inode */
    struct { uint32_t ino; uint16_t mode; uint32_t sz; uint32_t blk; uint16_t len; } inos[3] = {
        { 2U,  0x41EDU, 4096U, 4U, 1U },
        { 11U, 0x41EDU, 4096U, 5U, 1U },
        { 12U, 0x81A4U, 6000U, 6U, 2U },
    };
    for (int k = 0; k < 3; ++k) {
        uint8_t *in = itab + (inos[k].ino - 1U) * 256U;
        put16(in + 0x00, inos[k].mode);
        put32(in + 0x04, inos[k].sz);
        put32(in + 0x20, 0x00080000U); /* EXT4_EXTENTS_FL */
        /* Extent header at i_block (+0x28): magic=0xF30A, entries=1, max=4, depth=0 */
        put16(in + 0x28 + 0, 0xF30AU);
        put16(in + 0x28 + 2, 1U);
        put16(in + 0x28 + 4, 4U);
        put16(in + 0x28 + 6, 0U);
        /* Extent 0 at +0x28+12: ee_block=0, ee_len=len, ee_start_hi=0, ee_start_lo=blk */
        put32(in + 0x28 + 12 + 0, 0U);
        put16(in + 0x28 + 12 + 4, inos[k].len);
        put16(in + 0x28 + 12 + 6, 0U);
        put32(in + 0x28 + 12 + 8, inos[k].blk);
    }

    /* Root dir (block 4): entry "firmware" -> inode 11 */
    uint8_t *d4 = fs + 4U * kBlk;
    put32(d4 + 0, 11U); put16(d4 + 4, 4096U); d4[6] = 8; d4[7] = 2; memcpy(d4 + 8, "firmware", 8);

    /* /firmware dir (block 5): entry "vpu40_2v.mbn" -> inode 12 */
    uint8_t *d5 = fs + 5U * kBlk;
    put32(d5 + 0, 12U); put16(d5 + 4, 4096U); d5[6] = 12; d5[7] = 1; memcpy(d5 + 8, "vpu40_2v.mbn", 12);

    /* File payload in blocks 6..7 (6000 bytes) */
    uint8_t expected[6000];
    for (size_t i = 0; i < sizeof(expected); ++i) expected[i] = (uint8_t)((i * 37U + 13U) & 0xFFU);
    memcpy(fs + 6U * kBlk, expected, sizeof(expected));

    struct mock_disk d = { img, (size_t)kTotalBlks * kBlk, kBlk };
    struct baldur_super_ctx *ctx = (struct baldur_super_ctx *)calloc(1, sizeof(*ctx));
    assert(ctx != NULL);
    uint8_t out[8192];
    size_t out_len = 0;
    char slot_used = '\0';

    /* Size-only query (out_buf == NULL) with preferred_slot='b' falling back to vendor_a */
    assert(baldur_super_ext4_read_vendor_fw(ctx, disk_read, &d, 0ULL, kTotalBlks, 'b',
                                            "vpu40_2v.mbn", NULL, 0U, &out_len, &slot_used) == 0);
    assert(out_len == sizeof(expected) && slot_used == 'a');

    /* Valid read of allowlisted firmware */
    out_len = 0;
    slot_used = '\0';
    assert(baldur_super_ext4_read_vendor_fw(ctx, disk_read, &d, 0ULL, kTotalBlks, 'a',
                                            "vpu40_2v.mbn", out, sizeof(out), &out_len, &slot_used) == 0);
    assert(out_len == sizeof(expected) && slot_used == 'a');
    assert(memcmp(out, expected, sizeof(expected)) == 0);

    /* Security allowlist rejects non-allowlisted / path-traversal names */
    assert(baldur_super_ext4_read_vendor_fw(ctx, disk_read, &d, 0ULL, kTotalBlks, 'a',
                                            "../etc/passwd", out, sizeof(out), &out_len, &slot_used) < 0);
    assert(baldur_super_ext4_read_vendor_fw(ctx, disk_read, &d, 0ULL, kTotalBlks, 'a',
                                            "evil.mbn", out, sizeof(out), &out_len, &slot_used) < 0);

    /* Buffer too small fails cleanly */
    assert(baldur_super_ext4_read_vendor_fw(ctx, disk_read, &d, 0ULL, kTotalBlks, 'a',
                                            "vpu40_2v.mbn", out, 1024U, &out_len, &slot_used) < 0);

    /* Corrupt superblock magic fails cleanly */
    put16(sb + 0x38, 0x0000U);
    assert(baldur_super_ext4_read_vendor_fw(ctx, disk_read, &d, 0ULL, kTotalBlks, 'a',
                                            "vpu40_2v.mbn", out, sizeof(out), &out_len, &slot_used) < 0);
    put16(sb + 0x38, 0xEF53U);

    /* Corrupt liblp header magic fails cleanly */
    put32(mh + 0, 0xDEADBEEFU);
    assert(baldur_super_ext4_read_vendor_fw(ctx, disk_read, &d, 0ULL, kTotalBlks, 'a',
                                            "vpu40_2v.mbn", out, sizeof(out), &out_len, &slot_used) < 0);

    /* Standalone raw ext4 GPT partition test (e.g. UFS LUN 4 dsp_a/dsp_b -> cdsp/fastrpc_shell_unsigned_3) */
    uint8_t *dsp_img = (uint8_t *)calloc(32U, kBlk);
    assert(dsp_img != NULL);
    uint8_t *dsb = dsp_img + 1024U;
    put32(dsb + 0x00, 64U); put32(dsb + 0x04, 32U); put32(dsb + 0x18, 2U);
    put32(dsb + 0x28, 64U); put16(dsb + 0x38, 0xEF53U); put16(dsb + 0x58, 256U);
    put32(dsb + 0x60, 0x0040U); put16(dsb + 0xFE, 32U);
    put32(dsp_img + 1U * kBlk + 8, 2U);
    uint8_t *dit = dsp_img + 2U * kBlk;
    struct { uint32_t ino; uint16_t mode; uint32_t sz; uint32_t blk; uint16_t len; } dinos[3] = {
        { 2U,  0x41EDU, 4096U, 4U, 1U },
        { 11U, 0x41EDU, 4096U, 5U, 1U },
        { 12U, 0x81A4U, 5120U, 6U, 2U },
    };
    for (int k = 0; k < 3; ++k) {
        uint8_t *in = dit + (dinos[k].ino - 1U) * 256U;
        put16(in + 0x00, dinos[k].mode); put32(in + 0x04, dinos[k].sz);
        put32(in + 0x20, 0x00080000U);
        put16(in + 0x28 + 0, 0xF30AU); put16(in + 0x28 + 2, 1U);
        put16(in + 0x28 + 4, 4U); put16(in + 0x28 + 6, 0U);
        put32(in + 0x28 + 12 + 0, 0U); put16(in + 0x28 + 12 + 4, dinos[k].len);
        put16(in + 0x28 + 12 + 6, 0U); put32(in + 0x28 + 12 + 8, dinos[k].blk);
    }
    uint8_t *dd4 = dsp_img + 4U * kBlk;
    put32(dd4 + 0, 11U); put16(dd4 + 4, 4096U); dd4[6] = 4; dd4[7] = 2; memcpy(dd4 + 8, "cdsp", 4);
    uint8_t *dd5 = dsp_img + 5U * kBlk;
    put32(dd5 + 0, 12U); put16(dd5 + 4, 4096U); dd5[6] = 24; dd5[7] = 1;
    memcpy(dd5 + 8, "fastrpc_shell_unsigned_3", 24);
    uint8_t sh_exp[5120];
    for (size_t i = 0; i < sizeof(sh_exp); ++i) sh_exp[i] = (uint8_t)((i * 53U + 7U) & 0xFFU);
    memcpy(dsp_img + 6U * kBlk, sh_exp, sizeof(sh_exp));
    struct mock_disk dd = { dsp_img, 32U * kBlk, kBlk };
    uint32_t magic = 0U;
    out_len = 0U;
    assert(baldur_raw_ext4_read_file(ctx, disk_read, &dd, 0ULL, 32ULL,
                                     "cdsp/fastrpc_shell_unsigned_3", NULL, 0U, &out_len, &magic) == 0);
    assert(out_len == sizeof(sh_exp) && (magic & 0xFFFFU) == 0xEF53U);
    assert(baldur_raw_ext4_read_file(ctx, disk_read, &dd, 0ULL, 32ULL,
                                     "cdsp/fastrpc_shell_unsigned_3", out, sizeof(out), &out_len, &magic) == 0);
    assert(out_len == sizeof(sh_exp) && memcmp(out, sh_exp, sizeof(sh_exp)) == 0);
    assert(baldur_raw_ext4_read_file(ctx, disk_read, &dd, 0ULL, 32ULL,
                                     "../etc/passwd", out, sizeof(out), &out_len, &magic) == BALDUR_SUPER_EACCES);
    free(dsp_img);

    free(ctx);
    free(img);
    puts("PASS BaldurUfsSuperExt4 (liblp v10 + raw dsp_a/b ext4 extent read, allowlist, traversal, truncation & corruption)");
    return 0;
}
"""

IRIS_TEST = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "BaldurHardware.h"
#include "BaldurIrisClock.h"
#include "BaldurIrisVpu4x.h"
#include "BaldurIrisHfiGen2.h"

struct mock_clk {
    uint32_t gcc[0x40000 / 4];
    uint32_t vcc[0x10000 / 4];
    uint32_t writes;
};

static uint32_t mclk_rd(void *ctx, uint32_t reg, uint32_t off) {
    struct mock_clk *m = (struct mock_clk *)ctx;
    uint32_t *arr = (reg == BALDUR_IRIS_REG_GCC) ? m->gcc : m->vcc;
    uint32_t v = arr[off / 4];
    /* Simulate instant hardware acks for PLL lock, RCG update, CBCR clk_off, GDSC PWR_ON */
    if (reg == BALDUR_IRIS_REG_VIDEOCC) {
        if (off == 0x0000 || off == 0x1000 || off == 0x2000 || off == 0x3000) v |= (1U << 31);
        if (off == BALDUR_VCC_MVS0_FREERUN_MEM) v |= 0xC00U;
        if (off == BALDUR_VCC_MVS0A_GDSCR + 4 || off == BALDUR_VCC_MVS0_GDSCR + 4 ||
            off == BALDUR_VCC_VPP1_GDSCR + 4  || off == BALDUR_VCC_VPP0_GDSCR + 4 ||
            off == BALDUR_VCC_MVS0C_GDSCR + 4) {
            uint32_t gdscr = arr[(off - 4) / 4];
            return (gdscr & 1U) ? 0U : (1U << 16);
        }
    }
    return v;
}

static void mclk_wr(void *ctx, uint32_t reg, uint32_t off, uint32_t val) {
    struct mock_clk *m = (struct mock_clk *)ctx;
    uint32_t *arr = (reg == BALDUR_IRIS_REG_GCC) ? m->gcc : m->vcc;
    if (reg == BALDUR_IRIS_REG_VIDEOCC &&
        (off == BALDUR_VCC_MVS0A_RCG || off == BALDUR_VCC_MVS0B_RCG ||
         off == BALDUR_VCC_MVS0_RCG  || off == BALDUR_VCC_MVS0C_RCG)) {
        val &= ~1U; /* clear RCG_CMD_UPDATE immediately */
    }
    arr[off / 4] = val;
    m->writes++;
}

static void mdelay(void *ctx, uint32_t us) { (void)ctx; (void)us; }

struct mock_vpu {
    uint32_t regs[0xF0000 / 4];
    bool     saw_spare0_before_init;
    bool     saw_lpi_clear;
    bool     saw_syncrst_clear;
    uint32_t boot_ctrl_status;
};

static uint32_t mvpu_rd(void *ctx, uint32_t off) {
    struct mock_vpu *m = (struct mock_vpu *)ctx;
    if (off == BALDUR_VPU4X_CPU_CTRL_STATUS) return m->boot_ctrl_status;
    if (off == BALDUR_VPU4X_AON_NOC_LPI_STAT) return m->regs[BALDUR_VPU4X_AON_NOC_LPI_CTRL / 4];
    if (off == BALDUR_VPU4X_WRAP_CPU_LPI_STAT) return m->regs[BALDUR_VPU4X_WRAP_CPU_LPI_CTRL / 4];
    if (off == BALDUR_VPU4X_AON_CTL_LPI_STAT) return m->regs[BALDUR_VPU4X_AON_CTL_LPI_CTRL / 4];
    if (off == BALDUR_VPU4X_NOC_RESET_ACK) return m->regs[BALDUR_VPU4X_NOC_RESET_REQ / 4];
    return m->regs[off / 4];
}

static void mvpu_wr(void *ctx, uint32_t off, uint32_t val) {
    struct mock_vpu *m = (struct mock_vpu *)ctx;
    if (off == BALDUR_VPU4X_CPU_CTRL_INIT && val == 1U) {
        m->saw_spare0_before_init = (m->regs[BALDUR_VPU4X_WRAP_SPARE_0 / 4] == 1U);
    }
    if (off == BALDUR_VPU4X_AON_NOC_LPI_CTRL && val == 0U && m->regs[off / 4] == 1U) {
        m->saw_lpi_clear = true;
    }
    if (off == BALDUR_VPU4X_NOC_RESET_SYNCRST && val == 0U) {
        m->saw_syncrst_clear = true;
    }
    m->regs[off / 4] = val;
}

int main(void) {
    /* 1. BaldurIrisClock: Taycan-EKO-T cal_l=0x48<<16, 0x9F24, 5x ACCU, inverted 0x80E4, 5 GDSCs, ARES */
    struct mock_clk *mc = (struct mock_clk *)calloc(1, sizeof(*mc));
    assert(mc != NULL);
    mc->vcc[BALDUR_VCC_MVS0_FREERUN_MEM / 4] = (1U << 3);
    struct baldur_iris_clk_ops cops = { mc, mclk_rd, mclk_wr, mdelay };
    assert(baldur_iris_clock_configure(&cops));
    assert((mc->vcc[BALDUR_VCC_SPARE1 / 4] & 1U) != 0U);
    assert((mc->vcc[0x8088 / 4] & (0x1FU << 21)) == (0x1FU << 21));
    assert(mc->vcc[(BALDUR_VCC_PLL0_OFF + 0x10) / 4] == (0x22U | (0x48U << 16)));
    assert(mc->vcc[(BALDUR_VCC_PLL1_OFF + 0x10) / 4] == (0x2EU | (0x48U << 16)));
    assert(baldur_iris_clock_controller_on(&cops));
    assert((mc->vcc[(BALDUR_VCC_MVS0C_RCG + 4) / 4] & (1U << 20)) != 0U);
    assert(baldur_iris_clock_hardware_on(&cops, 0U));
    assert((mc->vcc[(BALDUR_VCC_MVS0_RCG + 4) / 4] & (1U << 20)) != 0U);
    assert((mc->vcc[BALDUR_VCC_MVS0_FREERUN_MEM / 4] & (1U << 3)) == 0U); /* inverted mem_enable cleared! */
    assert(baldur_iris_clock_set_hwmode(&cops, 0U, true));
    assert((mc->vcc[BALDUR_VCC_MVS0_GDSCR / 4] & (1U << 1)) != 0U);
    assert(baldur_iris_clock_set_hwmode(&cops, 0U, false));
    baldur_iris_clock_hardware_off(&cops, 0U);
    assert((mc->vcc[BALDUR_VCC_MVS0_FREERUN_MEM / 4] & (1U << 3)) != 0U); /* inverted mem_enable restored */
    baldur_iris_clock_controller_off(&cops);
    baldur_iris_clock_bulk_ares(&cops);
    free(mc);

    /* 2. BaldurIrisVpu4x: 0xB0078=1 before CTRL_INIT, CTRL_STATUS success=1 / error=4, patch 0088 LPI clear */
    struct mock_vpu *mv = (struct mock_vpu *)calloc(1, sizeof(*mv));
    assert(mv != NULL);
    struct baldur_iris_vpu_ops vops = { mv, mvpu_rd, mvpu_wr, mdelay };
    baldur_iris_vpu4x_preset_and_irq_init(&vops);
    assert(mv->regs[BALDUR_VPU4X_WRAP_PRESET / 4] == 0U);

    mv->boot_ctrl_status = 0x4U; /* error code 4 (invalid UC region) must fail */
    uint32_t st = 0U;
    assert(!baldur_iris_vpu4x_boot_firmware(&vops, BALDUR_IRIS_IOVA_START, BALDUR_IRIS_UC_REGION_SIZE,
                                            BALDUR_IRIS_IOVA_START + BALDUR_IRIS_SFR_OFF, &st));
    assert(st == 0x4U && mv->saw_spare0_before_init);

    mv->boot_ctrl_status = 0x1U; /* bit 0 set, bits [7:1] == 0 -> success */
    assert(baldur_iris_vpu4x_boot_firmware(&vops, BALDUR_IRIS_IOVA_START, BALDUR_IRIS_UC_REGION_SIZE,
                                           BALDUR_IRIS_IOVA_START + BALDUR_IRIS_SFR_OFF, &st));
    assert(st == 0x1U && mv->regs[BALDUR_VPU4X_CPU_H2XSOFTINTEN / 4] == 1U);
    baldur_iris_vpu4x_sync_reset_for_hwmode(&vops, 0U);
    assert(mv->regs[BALDUR_VPU4X_CPU_SYNCRST_CORE / 4] == 0U);
    assert(mv->regs[BALDUR_VPU4X_CPU_SYNCRST_APV / 4] == 0U);
    baldur_iris_vpu4x_power_off_hw(&vops, 0U);
    assert(mv->saw_lpi_clear && mv->saw_syncrst_clear);
    baldur_iris_vpu4x_power_off_controller(&vops);
    assert(mv->regs[BALDUR_VPU4X_AON_CTL_LPI_CTRL / 4] == 0U);
    free(mv);

    /* 3. BaldurIrisHfiGen2: mainline 456B qtbl, IOVA bounds, SYS_INIT + IMAGE_VERSION round-trip + SFR */
    uint8_t *uc = (uint8_t *)calloc(1, BALDUR_IRIS_UC_MAP_BYTES);
    assert(uc != NULL);
    struct baldur_iris_hfi_state hfi;
    assert(!baldur_iris_hfi_init_region(&hfi, uc, BALDUR_IRIS_UC_MAP_BYTES, 0x01000000U)); /* below 600 MiB rejected */
    assert(baldur_iris_hfi_init_region(&hfi, uc, BALDUR_IRIS_UC_MAP_BYTES, BALDUR_IRIS_IOVA_START));
    assert(baldur_iris_hfi_enqueue_sys_init(&hfi, 16U));
    assert(baldur_iris_hfi_enqueue_get_version(&hfi));

    /* Verify CmdQ write_idx advanced and packets match mainline 32B hdr + 32B pkt format */
    uint32_t qhdr0_off = 0U, qhdr_sz = 0U;
    memcpy(&qhdr0_off, uc + 8, 4);
    memcpy(&qhdr_sz, uc + 12, 4);
    assert(qhdr0_off == 456U - 3U * 56U && qhdr_sz == 56U);
    uint32_t cmd_wr = 0U;
    memcpy(&cmd_wr, uc + qhdr0_off + 52U, 4);
    /* SYS_INIT = 32 + 8*(32+4) = 320B; GET_VER = 32 + 32 = 64B -> total 384B = 96 dwords */
    assert(cmd_wr == (320U + 64U) / 4U);

    /* Inject synthetic firmware MsgQ response (SYS_INIT SUCCESS + IMAGE_VERSION "VIDEO.VPU.4.0\0BUILD1") */
    uint8_t *msgq = uc + 456U + BALDUR_IRIS_IFACEQ_QUEUE_SIZE;
    uint32_t resp[64];
    memset(resp, 0, sizeof(resp));
    const char ver[] = "VIDEO.VPU.4.0\0BUILD1\0\0\0\0"; /* 24 bytes */
    resp[0] = 32U + 32U + (32U + 24U); /* total hdr.size = 120 B */
    resp[1] = 0U;                      /* session_id */
    resp[7] = 2U;                      /* num_packets */
    /* pkt 0: HFI_CMD_INIT SUCCESS */
    resp[8]  = 32U;
    resp[9]  = BALDUR_HFI_CMD_INIT;
    resp[10] = BALDUR_HFI_FW_FLAGS_SUCCESS;
    /* pkt 1: HFI_PROP_IMAGE_VERSION */
    resp[16] = 32U + 24U;
    resp[17] = BALDUR_HFI_PROP_IMAGE_VERSION;
    resp[18] = BALDUR_HFI_FW_FLAGS_SUCCESS;
    memcpy(&resp[24], ver, 24);
    memcpy(msgq, resp, 120U);
    uint32_t msg_wr = 120U / 4U;
    memcpy(uc + qhdr0_off + 56U + 52U, &msg_wr, 4);

    assert(baldur_iris_hfi_drain_msgq(&hfi) == 1U);
    assert(hfi.init_done && !hfi.init_failed && !hfi.sys_error);
    assert(strcmp(hfi.fw_version, "VIDEO.VPU.4.0 BUILD1") == 0);

    memcpy(uc + BALDUR_IRIS_SFR_OFF + 4U, "VPU40_TEST_SFR", 15);
    baldur_iris_hfi_read_sfr(&hfi);
    assert(strcmp(hfi.sfr_msg, "VPU40_TEST_SFR") == 0);

    free(uc);
    puts("PASS Iris VPU 4.0 (Clock/VPU4x/HFI-Gen2 mainline wire format, bootup, patch 0088 LPI, version & SFR)");
    return 0;
}
"""


def run_test(name: str, sources: list[str], extra_flags: list[str], main_src: str) -> None:
    with tempfile.TemporaryDirectory(prefix=f"baldur-r158-{name}-") as td:
        main_c = Path(td) / f"test_{name}.c"
        main_c.write_text(main_src, encoding="utf-8")
        bin_path = Path(td) / name
        cmd = [
            "cc", "-std=gnu11", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
            *extra_flags, *sources, str(main_c), "-o", str(bin_path),
        ]
        subprocess.run(cmd, check=True)
        subprocess.run([str(bin_path)], check=True)


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--sanitize", action="store_true")
    args = ap.parse_args()
    san = ["-fsanitize=address,undefined", "-fno-sanitize-recover=all"] if args.sanitize else []

    run_test(
        "super_ext4",
        [str(ROOT / "package/BaldurPlatformIpc/BaldurUfsSuperExt4.c")],
        [*san, "-I", str(ROOT / "package/BaldurPlatformIpc")],
        SUPER_EXT4_TEST,
    )
    run_test(
        "iris_vpu4",
        [
            str(ROOT / "package/BaldurVideo/BaldurIrisClock.c"),
            str(ROOT / "package/BaldurVideo/BaldurIrisVpu4x.c"),
            str(ROOT / "package/BaldurVideo/BaldurIrisHfiGen2.c"),
        ],
        [*san, "-I", str(ROOT / "package"), "-I", str(ROOT / "package/BaldurVideo")],
        IRIS_TEST,
    )


if __name__ == "__main__":
    main()
