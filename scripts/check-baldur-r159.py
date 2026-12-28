#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host ASan+UBSan verification for all R159 freestanding modules:
  1. Track 6 (Apple ID / FairPlay): BaldurFairPlayIdentity.h deterministic
     identity derivation + diagnostic formatter + boot-arg patch presence.
  2. Track 1 (Iris VPU 4.0 Phase-1): BaldurIrisMmu.c dynamic SMMU Stage-1
     allocator/TLBIASID + BaldurIrisBufVpu4x.c buffer math + BaldurIrisHfiGen2.c
     64B wire + BaldurIrisSession.c end-to-end mock H.264 IDR decode + CRC32.
  3. Track 3 (Camera Phase-1): BaldurCamClock.c Kaanapali GCC+CAMCC TITAN_TOP
     + CCI2 enable, exact reverse rollback on every timeout step, and
     isolated-rail guard check (zero shared rails touched).
  4. Track 4 (DP Cadence + Opt-In DSC 1.2/FEC): BaldurDpDsc.h VESA DSC 1.2a
     8-bpc 4-slice PPS builder + DP 1.4a SDP BCH parity & packing +
     tb-zc-relbuf-split deferred relbuf & zc_early_reuse fuse state machine.
"""
from __future__ import annotations

import argparse
from pathlib import Path
import plistlib
import struct
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]

FAIRPLAY_TEST_SRC = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "BaldurFairPlayIdentity.h"

int main(void) {
    assert(baldur_fp_key_wanted("serial-number"));
    assert(baldur_fp_key_wanted("mlb-serial-number"));
    assert(baldur_fp_key_wanted("unique-device-id"));
    assert(baldur_fp_key_wanted("product-id"));
    assert(!baldur_fp_key_wanted("unknown-key"));

    /* FairPlayIOKit caller gets product-id & unique-device-id; non-FP caller gets NONE */
    assert(baldur_fp_answer_for("product-id", 1, baldur_fp_bundle, sizeof(baldur_fp_bundle)) == BALDUR_FP_PRODUCT_ID);
    assert(baldur_fp_answer_for("serial-number", 1, baldur_fp_bundle, sizeof(baldur_fp_bundle)) == BALDUR_FP_SERIAL);
    assert(baldur_fp_answer_for("mlb-serial-number", 1, baldur_fp_bundle, sizeof(baldur_fp_bundle)) == BALDUR_FP_MLB);
    assert(baldur_fp_answer_for("unique-device-id", 0, baldur_fp_bundle, sizeof(baldur_fp_bundle)) == BALDUR_FP_DEVICE_ID);
    assert(baldur_fp_answer_for("product-id", 1, "com.apple.Photos", 17) == BALDUR_FP_NONE);

    uint8_t digestA[32], digestB[32];
    for (unsigned i = 0; i < 32U; ++i) {
        digestA[i] = (uint8_t)(i * 7U + 3U);
        digestB[i] = (uint8_t)(i * 11U + 5U);
    }
    uint8_t serA[BALDUR_FP_SERIAL_BYTES], serA2[BALDUR_FP_SERIAL_BYTES], serB[BALDUR_FP_SERIAL_BYTES];
    uint8_t mlbA[BALDUR_FP_MLB_BYTES], devA[BALDUR_FP_DEVICE_ID_BYTES];
    baldur_fp_serial_from_digest(digestA, serA);
    baldur_fp_serial_from_digest(digestA, serA2);
    baldur_fp_serial_from_digest(digestB, serB);
    baldur_fp_mlb_from_digest(digestA, mlbA);
    baldur_fp_device_id_from_digest(digestA, devA);
    assert(memcmp(serA, serA2, sizeof(serA)) == 0);
    assert(memcmp(serA, serB, sizeof(serA)) != 0);
    assert(strlen((const char *)serA) == BALDUR_FP_SERIAL_CHARS);
    assert(strlen((const char *)mlbA) == BALDUR_FP_MLB_CHARS);
    assert(memcmp(devA, digestA, BALDUR_FP_DEVICE_ID_BYTES) == 0);

    struct baldur_fairplay_diag d = {};
    d.aes_registered = 1U;
    d.vmm_hide_hits = 4U;
    d.fairplay_uses = 2U;
    d.aks_lock_state = 0U;
    d.aks_refkey_enabled = 1U;
    char txt[BALDUR_FAIRPLAY_DIAG_TEXT];
    size_t n = baldur_fairplay_diag_text(&d, "adid,fairplayd,akd", txt, sizeof(txt));
    assert(n > 60U && strstr(txt, "aks_sls=0") != NULL && strstr(txt, "aks_refkey=1") != NULL &&
           strstr(txt, "vmm_hide=adid,fairplayd,akd") != NULL);
    puts("  [1/4] FairPlay identity & diag formatter PASS");
    return 0;
}
"""

IRIS_PHASE1_TEST_SRC = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "BaldurIrisMmu.h"
#include "BaldurIrisBufVpu4x.h"
#include "BaldurIrisHfiGen2.h"
#include "BaldurIrisSession.h"
#include "BaldurIrisTestBitstreams.h"

/* ---- 1. Mock SMMU + 4 KiB page pool for BaldurIrisMmu ---- */
struct mock_smmu {
    uint8_t *pool;
    uint64_t pool_pa;
    size_t   used_pages;
    uint32_t tlb_syncs;
};

static bool mmu_alloc_pt(void *ctx, uint64_t **va_out, uint64_t *pa_out, void **handle_out) {
    struct mock_smmu *m = (struct mock_smmu *)ctx;
    if (m->used_pages >= 64U) return false;
    size_t off = m->used_pages++ * 4096U;
    memset(m->pool + off, 0, 4096U);
    *va_out = (uint64_t *)(m->pool + off);
    *pa_out = m->pool_pa + off;
    *handle_out = m->pool + off;
    return true;
}
static void mmu_free_pt(void *ctx, void *handle) { (void)ctx; (void)handle; }
static void mmu_clean(void *ctx, const void *va, size_t bytes) { (void)ctx; (void)va; (void)bytes; }
static bool mmu_tlb_sync(void *ctx) { ((struct mock_smmu *)ctx)->tlb_syncs++; return true; }

static void test_iris_mmu(void) {
    struct mock_smmu m;
    memset(&m, 0, sizeof(m));
    m.pool = (uint8_t *)aligned_alloc(4096U, 64U * 4096U);
    assert(m.pool != NULL);
    m.pool_pa = 0x100000000ULL;
    uint64_t *l1 = (uint64_t *)calloc(512U, sizeof(uint64_t));
    uint64_t *l2 = (uint64_t *)calloc(512U, sizeof(uint64_t));
    assert(l1 && l2);

    struct baldur_iris_mmu_ops ops = { &m, mmu_alloc_pt, mmu_free_pt, mmu_clean, mmu_tlb_sync };
    struct baldur_iris_mmu mmu;
    assert(baldur_iris_mmu_init(&mmu, &ops, l1, l2));

    uint64_t pagesA[4] = { 0x200000000ULL, 0x200001000ULL, 0x200002000ULL, 0x200003000ULL };
    uint32_t iovaA = baldur_iris_mmu_map_pages(&mmu, pagesA, 4U);
    assert(iovaA == BALDUR_IRIS_DYN_IOVA_BASE);
    assert(m.tlb_syncs == 1U);

    uint64_t pagesB[2] = { 0x200010000ULL, 0x200011000ULL };
    uint32_t iovaB = baldur_iris_mmu_map_pages(&mmu, pagesB, 2U);
    /* Must separate allocations by 4 KiB guard hole */
    assert(iovaB == iovaA + 4U * 4096U + 4096U);
    assert(mmu.active_maps == 2U && mmu.active_pages == 6U);

    assert(baldur_iris_mmu_unmap(&mmu, iovaA));
    assert(baldur_iris_mmu_unmap(&mmu, iovaB));
    assert(mmu.active_maps == 0U && mmu.active_pages == 0U);
    baldur_iris_mmu_teardown(&mmu);
    free(l2); free(l1); free(m.pool);
}

static void test_iris_buf_and_bitstream(void) {
    struct baldur_iris_dec_buf_plan plan;
    assert(baldur_iris_vpu4x_plan_decode(BALDUR_IRIS_CODEC_H264, 128U, 128U, 4U, &plan));
    assert(plan.raw.y_stride == 128U && plan.raw.uv_stride == 128U);
    assert(plan.raw.y_bytes >= 128U * 128U && plan.raw.total_bytes >= 24576U);
    assert(plan.persist_bytes >= 512U * 1024U && plan.bin_bytes > 0U && plan.line_bytes >= 286976U &&
           plan.comv_bytes > 0U && plan.non_comv_bytes >= 311296U);

    assert(baldur_iris_vpu4x_plan_decode(BALDUR_IRIS_CODEC_HEVC, 3840U, 2160U, 4U, &plan));
    assert(plan.raw.y_stride == 3840U && plan.raw.total_bytes >= 3840U * 2160U * 3U / 2U);

    /* R164 (R04/R05/R14): Verify P010 10-bit linear layout & all 4 VPU 4.0 codecs (H264/HEVC/VP9/AV1) */
    struct baldur_iris_nv12_layout lin;
    assert(baldur_iris_vpu4x_linear_layout(192U, 128U, false, &lin));
    assert(lin.y_stride == 256U && lin.y_bytes == 32768U && lin.total_bytes == 49152U);
    assert(baldur_iris_vpu4x_linear_layout(1920U, 1080U, true, &lin));
    assert(lin.y_stride == 3840U && lin.y_scanlines == 1088U && lin.uv_scanlines == 544U);
    assert(lin.y_bytes == 4177920U && lin.total_bytes == 6266880U);
    assert((((lin.y_stride / 2U) << 16) | lin.y_scanlines) == 0x07800440U);
    assert(baldur_iris_vpu4x_linear_layout(129U, 65U, false, &lin) && lin.total_bytes == 36864U);

    assert(baldur_iris_vpu4x_plan_decode_ex(BALDUR_IRIS_CODEC_HEVC, 1920U, 1088U, 8U, true, &plan));
    assert(plan.line_bytes >= 0x1D7800U && plan.raw.y_stride == 3840U && plan.dpb_bytes > 0U);
    assert(baldur_iris_vpu4x_plan_decode_ex(BALDUR_IRIS_CODEC_VP9, 1920U, 1080U, 8U, true, &plan));
    assert(plan.line_bytes >= 0x1D7800U && plan.raw.total_bytes == 6266880U);
    assert(baldur_iris_vpu4x_plan_decode_ex(BALDUR_IRIS_CODEC_AV1, 1920U, 1080U, 8U, false, &plan));
    assert(plan.persist_bytes == 2023424U && plan.raw.total_bytes == 3133440U);

    assert(sizeof(baldur_iris_test_h264_128x128) == 307U);
    assert(baldur_iris_test_h264_128x128[0] == 0x00U && baldur_iris_test_h264_128x128[3] == 0x01U);
    /* Verify freestanding CRC32 against known IEEE 802.3 vector "123456789" -> 0xCBF43926 */
    const uint8_t vec[9] = { '1','2','3','4','5','6','7','8','9' };
    assert(baldur_iris_crc32_plane(vec, 9U, 9U, 1U) == 0xCBF43926U);
}

static void test_iris_r167_buffers(void) {
    struct baldur_iris_dec_buf_plan p;
    struct baldur_iris_int_list l;

    /* H.264 & HEVC preserve original 5-buffer descriptor list with zero PARTIAL */
    assert(baldur_iris_vpu4x_plan_decode_ex(BALDUR_IRIS_CODEC_H264, 1920U, 1088U, 4U, false, &p));
    assert(p.partial_bytes == 0U && p.dpb_count == 4U && p.comv_count == 4U);
    assert(baldur_iris_list(&p, &l) && l.count == 5U &&
           l.d[3].type == BALDUR_HFI_BUF_NON_COMV && l.d[4].type == BALDUR_HFI_BUF_LINE);

    assert(baldur_iris_vpu4x_plan_decode_ex(BALDUR_IRIS_CODEC_HEVC, 1920U, 1088U, 8U, true, &p));
    assert(p.partial_bytes == 0U && p.dpb_count == 8U && p.comv_count == 8U);
    assert(baldur_iris_list(&p, &l) && l.count == 5U &&
           l.d[3].type == BALDUR_HFI_BUF_NON_COMV && l.d[4].type == BALDUR_HFI_BUF_LINE);

    /* VP9 1080p 8-bit & 10-bit: exact Kaanapali VPU 4.0 geometry, 3 internal buffers */
    assert(baldur_iris_vpu4x_plan_decode_ex(BALDUR_IRIS_CODEC_VP9, 1920U, 1088U, 8U, false, &p));
    assert(p.persist_bytes == 18190336U && p.bin_bytes == 15667200U && p.line_bytes == 1843200U);
    assert(p.comv_bytes == 0U && p.non_comv_bytes == 0U && p.partial_bytes == 0U);
    assert(p.comv_count == 0U && p.dpb_count == 8U);
    assert(baldur_iris_list(&p, &l) && l.count == 3U);
    assert(l.d[0].type == BALDUR_HFI_BUF_PERSIST && l.d[0].port == BALDUR_HFI_PORT_NONE);
    assert(l.d[1].type == BALDUR_HFI_BUF_BIN && l.d[2].type == BALDUR_HFI_BUF_LINE);

    assert(baldur_iris_vpu4x_plan_decode_ex(BALDUR_IRIS_CODEC_VP9, 1920U, 1088U, 8U, true, &p));
    assert(p.line_bytes == 2686976U && p.raw.y_stride == 3840U && p.raw.total_bytes == 6266880U);

    /* AV1 1080p 8-bit, 4K 10-bit, 128x128: exact Kaanapali VPU 4.0 geometry, DRAP=0, 11 DPBs, PARTIAL_DATA */
    assert(baldur_iris_vpu4x_plan_decode_ex(BALDUR_IRIS_CODEC_AV1, 1920U, 1088U, 8U, false, &p));
    assert(p.persist_bytes == 2023424U && p.bin_bytes == 15667200U && p.line_bytes == 1765376U);
    assert(p.comv_bytes == 6082560U && p.non_comv_bytes == 0U && p.partial_bytes == 4628480U);
    assert(p.min_output_count == 8U && p.dpb_count == 11U && p.comv_count == 8U);
    assert(baldur_iris_list(&p, &l) && l.count == 5U);
    assert(l.d[0].type == BALDUR_HFI_BUF_PERSIST && l.d[1].type == BALDUR_HFI_BUF_BIN &&
           l.d[2].type == BALDUR_HFI_BUF_COMV && l.d[3].type == BALDUR_HFI_BUF_LINE &&
           l.d[4].type == BALDUR_HFI_BUF_PARTIAL_DATA &&
           l.d[4].port == BALDUR_HFI_PORT_BITSTREAM && l.d[4].bytes == 4628480U);

    assert(baldur_iris_vpu4x_plan_decode_ex(BALDUR_IRIS_CODEC_AV1, 3840U, 2176U, 8U, true, &p));
    assert(p.line_bytes == 3657728U && p.comv_bytes == 22978560U &&
           p.partial_bytes == 16818176U && p.dpb_count == 11U);
    assert(baldur_iris_list(&p, &l) && l.count == 5U);
    struct baldur_iris_int_list next = l;
    assert(baldur_iris_keep_mask(&l, &next, 8, 8, true) == 31U);
    assert(baldur_iris_keep_mask(&l, &next, 8, 8, false) == 1U);
    assert(baldur_iris_keep_mask(&l, &next, 8, 11, true) == 27U);
    next.d[1].bytes += 4096U;
    next.d[3].port = BALDUR_HFI_PORT_NONE;
    assert(baldur_iris_keep_mask(&l, &next, 8, 8, true) == 21U);

    assert(baldur_iris_vpu4x_plan_decode_ex(BALDUR_IRIS_CODEC_AV1, 128U, 128U, 4U, false, &p));
    assert(p.comv_bytes == 24576U && p.partial_bytes == 106496U);

    assert(!baldur_iris_vpu4x_plan_decode_ex(BALDUR_IRIS_CODEC_AV1, 1920U, 1088U, 0U, false, &p));
    assert(!baldur_iris_vpu4x_plan_decode_ex(BALDUR_IRIS_CODEC_AV1, 1920U, 1088U, 25U, false, &p));
}

static void test_iris_r167_av1(void) {
    struct baldur_av1_scan r;
#define AV1_CASE(bytes, valid, is_sync) do {                 \
    static const uint8_t b[] = bytes;                        \
    bool ok = baldur_av1_scan_obus(                          \
        b, (uint32_t)sizeof(b) - 1U,                         \
        false, false, false, &r);                            \
    assert(ok == (valid));                                   \
    if (ok) assert(r.sync == (is_sync));                     \
} while (0)
    AV1_CASE("\x0a\x01\x00\x32\x01\x10", true, true);
    AV1_CASE("\x12\x00\x0a\x01\x00\x1a\x01\x10", true, true);
    assert(r.td == 2U);
    AV1_CASE("\x0a\x01\x00\x32\x01\x30", true, false);
    AV1_CASE("\x0a\x01\x00\x32\x01\x00", true, false);
    assert(!r.shown);
    AV1_CASE("\x0a\x01\x00\x1a\x01\x88", true, false);
    assert(r.shown);
    AV1_CASE("\x0a\x01\x18\x32\x01\x00", true, true);
    AV1_CASE("\x0a\x01\x00\x32\x01\x20\x32\x01\x30", true, false);
    assert(r.shown);
    AV1_CASE("\x0a\x01\x00\x32\x01\x10\x32\x01\x30", false, false);
    AV1_CASE("\x0a\x01\x00\x32\x81\x00\x10", true, true);
    AV1_CASE("\x0a\x01\x00\x36\x20\x01\x10", true, true);
    AV1_CASE("\x0a\x01\x00\x30\x10", true, true);
    AV1_CASE("\x0a\x01\x00\x32\x01\x80", false, false);
    AV1_CASE("\x0a\x01\x00\x32\x02\x10", false, false);
    AV1_CASE("\x0a\x01\x00\x32\x80\x80\x80\x80\x80\x80\x80\x80\x00", false, false);
    AV1_CASE("\x0a\x01\x00", false, false);
    AV1_CASE("\x32\x01\x10", false, false);
    AV1_CASE("\x0a\x01\x00\x32\x01\x10\x12\x00", false, false);
    AV1_CASE("\x0a\x01\x08\x1a\x01\x10", false, false);
#undef AV1_CASE

    const uint8_t cfg[] = { 0x0a, 0x01, 0x00 };
    assert(baldur_av1_scan_obus(cfg, sizeof(cfg), false, false, true, &r));
    assert(r.known && !r.reduced && !r.frame);

    const uint8_t external[] = { 0x32, 0x01, 0x10 };
    assert(baldur_av1_scan_obus(external, sizeof(external), true, false, false, &r));
    assert(r.key && r.shown && !r.sync);
}

static void test_iris_r167_vp9(void) {
    bool sync = false, hidden = false;
    const uint8_t key0[] = { 0x82, 0x49, 0x83, 0x42 };
    const uint8_t key2[] = { 0x92, 0x49, 0x83, 0x42 };
    const uint8_t inter[] = { 0x86, 0x00 };
    const uint8_t altref[] = { 0x84, 0x00 };
    const uint8_t existing[] = { 0x88 };
    const uint8_t super[] = { 0x84, 0x00, 0x86, 0x00, 0xc1, 0x02, 0x02, 0xc1 };
    const uint8_t broken[] = { 0x84, 0x00, 0x86, 0x00, 0xc1, 0x02, 0xff, 0xc1 };
    /* Single frame whose last entropy byte happens to equal 0xC1 (VP9 B.2.1 header marker mismatch) */
    const uint8_t random_c1_tail[] = { 0x86, 0x00, 0x12, 0x34, 0x56, 0xc1 };

    assert(baldur_vp9_scan(key0, sizeof(key0), 0U, &sync, &hidden) && sync && !hidden);
    assert(baldur_vp9_scan(key2, sizeof(key2), 2U, &sync, &hidden) && sync && !hidden);
    assert(!baldur_vp9_scan(key2, sizeof(key2), 0U, &sync, &hidden));
    assert(baldur_vp9_scan(inter, sizeof(inter), 0U, &sync, &hidden) && !sync && !hidden);
    assert(baldur_vp9_scan(altref, sizeof(altref), 0U, &sync, &hidden) && !sync && hidden);
    assert(baldur_vp9_scan(existing, sizeof(existing), 0U, &sync, &hidden) && !sync && !hidden);
    assert(baldur_vp9_scan(super, sizeof(super), 0U, &sync, &hidden) && !sync && !hidden);
    assert(!baldur_vp9_scan(broken, sizeof(broken), 0U, &sync, &hidden));
    assert(!baldur_vp9_scan(key0, 0U, 0U, &sync, &hidden));
    assert(baldur_vp9_scan(random_c1_tail, sizeof(random_c1_tail), 0U, &sync, &hidden) && !sync && !hidden);
}

/* ---- 2. Mock VPU Firmware responding to BaldurIrisSession over real 456B qtbl ---- */
struct mock_qhdr {
    uint32_t status, start_addr;
    uint16_t queue_type, header_type;
    uint32_t q_size, pkt_size, pkt_drop_cnt, rx_wm, tx_wm, rx_req, tx_req;
    uint32_t rx_irq_status, tx_irq_status, read_idx, write_idx;
};
struct mock_qtbl {
    uint32_t version, size, qhdr0_offset, qhdr_size, num_q, num_active_q;
    uint64_t device_addr;
    char name[256];
    struct mock_qhdr q_hdr[3];
};
struct mock_hfi_hdr {
    uint32_t size, session_id, header_id, reserved[4], num_packets;
};
struct mock_hfi_pkt {
    uint32_t size, type, flags, payload_info, port, packet_id, reserved[2];
};

struct mock_alloc {
    uint32_t iova;
    uint32_t size;
    uint8_t *va;
    bool live;
};

struct mock_vpu {
    struct baldur_iris_hfi_state *hfi;
    uint8_t *uc_va;
    uint32_t next_iova;
    struct mock_alloc allocs[64];
    uint32_t alloc_cnt;
    uint32_t dpb_cnt;
    uint32_t opb_seen;
    uint32_t crop_8b_seen;
    uint32_t stride_8b_seen;
    uint32_t color_32p_seen;
    uint32_t psc_sent;
    uint32_t psc_resumed;
    uint32_t in_done;
    uint32_t out_done;
};

struct mock_pkt_spec {
    uint32_t type;
    uint32_t flags;
    uint32_t pinfo;
    uint32_t port;
    const void *pl;
    uint32_t pl_sz;
};

static void mock_push_multi(struct mock_vpu *v, uint32_t sid,
                            const struct mock_pkt_spec *specs, uint32_t count) {
    struct mock_qtbl *qt = (struct mock_qtbl *)v->uc_va;
    struct mock_qhdr *mq = &qt->q_hdr[1];
    uint8_t *qbase = v->uc_va + BALDUR_IRIS_QTBL_BYTES + BALDUR_IRIS_IFACEQ_QUEUE_SIZE;
    uint8_t pktbuf[512];
    struct mock_hfi_hdr hdr = {};
    uint32_t total = (uint32_t)sizeof(hdr);
    for (uint32_t i = 0; i < count; ++i) total += (uint32_t)sizeof(struct mock_hfi_pkt) + specs[i].pl_sz;
    assert(total <= sizeof(pktbuf) && (total & 3U) == 0U);
    hdr.size = total;
    hdr.session_id = sid;
    hdr.header_id = 1U;
    hdr.num_packets = count;
    memcpy(pktbuf, &hdr, sizeof(hdr));
    uint32_t off = (uint32_t)sizeof(hdr);
    for (uint32_t i = 0; i < count; ++i) {
        struct mock_hfi_pkt pkt = {};
        pkt.size = (uint32_t)sizeof(pkt) + specs[i].pl_sz;
        pkt.type = specs[i].type;
        pkt.flags = specs[i].flags;
        pkt.payload_info = specs[i].pinfo;
        pkt.port = specs[i].port;
        pkt.packet_id = i + 1U;
        memcpy(pktbuf + off, &pkt, sizeof(pkt));
        off += (uint32_t)sizeof(pkt);
        if (specs[i].pl && specs[i].pl_sz) {
            memcpy(pktbuf + off, specs[i].pl, specs[i].pl_sz);
            off += specs[i].pl_sz;
        }
    }
    uint32_t words = total / 4U;
    uint32_t qwords = mq->q_size;
    uint32_t widx = mq->write_idx;
    for (uint32_t i = 0; i < words; ++i) {
        uint32_t w = 0;
        memcpy(&w, pktbuf + i * 4U, 4U);
        memcpy(qbase + ((widx + i) % qwords) * 4U, &w, 4U);
    }
    mq->write_idx = (widx + words) % qwords;
}

static void mock_push_msg(struct mock_vpu *v, uint32_t sid, uint32_t type, uint32_t flags,
                          uint32_t pinfo, uint32_t port, const void *pl, uint32_t pl_sz) {
    struct mock_pkt_spec spec = { type, flags, pinfo, port, pl, pl_sz };
    mock_push_multi(v, sid, &spec, 1U);
}

static void mock_fw_step(struct mock_vpu *v) {
    struct mock_qtbl *qt = (struct mock_qtbl *)v->uc_va;
    struct mock_qhdr *cq = &qt->q_hdr[0];
    uint8_t *qbase = v->uc_va + BALDUR_IRIS_QTBL_BYTES;
    uint32_t qwords = cq->q_size;
    while (cq->read_idx != cq->write_idx) {
        uint32_t ridx = cq->read_idx;
        uint32_t hdr_bytes = 0;
        memcpy(&hdr_bytes, qbase + ridx * 4U, 4U);
        uint32_t words = hdr_bytes / 4U;
        uint8_t raw[1024];
        assert(hdr_bytes <= sizeof(raw));
        for (uint32_t i = 0; i < words; ++i) {
            memcpy(raw + i * 4U, qbase + ((ridx + i) % qwords) * 4U, 4U);
        }
        cq->read_idx = (ridx + words) % qwords;

        struct mock_hfi_hdr hdr;
        struct mock_hfi_pkt pkt;
        memcpy(&hdr, raw, sizeof(hdr));
        memcpy(&pkt, raw + sizeof(hdr), sizeof(pkt));
        const uint8_t *pl = raw + sizeof(hdr) + sizeof(pkt);
        if (pkt.type == BALDUR_HFI_CMD_OPEN) {
            uint32_t sid = 0;
            memcpy(&sid, pl, 4U);
            mock_push_msg(v, sid, BALDUR_HFI_CMD_OPEN, BALDUR_HFI_FW_FLAGS_SUCCESS,
                          BALDUR_HFI_PAYLOAD_NONE, BALDUR_HFI_PORT_NONE, NULL, 0U);
        } else if (pkt.type == BALDUR_HFI_CMD_START || pkt.type == BALDUR_HFI_CMD_STOP ||
                   pkt.type == BALDUR_HFI_CMD_CLOSE || pkt.type == BALDUR_HFI_CMD_DRAIN ||
                   pkt.type == BALDUR_HFI_CMD_RESUME) {
            if (pkt.type == BALDUR_HFI_CMD_STOP || pkt.type == BALDUR_HFI_CMD_CLOSE ||
                pkt.type == BALDUR_HFI_CMD_DRAIN) {
                assert((pkt.flags & BALDUR_HFI_HOST_FLAGS_NON_DISCARD) != 0U);
            }
            if (pkt.type == BALDUR_HFI_CMD_RESUME) {
                v->psc_resumed++;
            }
            mock_push_msg(v, hdr.session_id, pkt.type, BALDUR_HFI_FW_FLAGS_SUCCESS,
                          BALDUR_HFI_PAYLOAD_NONE, pkt.port, NULL, 0U);
            if (pkt.type == BALDUR_HFI_CMD_DRAIN) {
                mock_push_msg(v, hdr.session_id, BALDUR_HFI_INFO_DRAIN_LAST, BALDUR_HFI_FW_FLAGS_INFO,
                              BALDUR_HFI_PAYLOAD_NONE, BALDUR_HFI_PORT_RAW, NULL, 0U);
            }
        } else if (pkt.type == BALDUR_HFI_PROP_RAW_RESOLUTION) {
            assert(0 && "decoder must not send encoder HFI_PROP_RAW_RESOLUTION");
        } else if (pkt.type == BALDUR_HFI_PROP_SIGNAL_COLOR) {
            if (pkt.port == BALDUR_HFI_PORT_BITSTREAM) {
                assert(pkt.payload_info == BALDUR_HFI_PAYLOAD_32_PACKED);
                v->color_32p_seen++;
            } else {
                assert(pkt.payload_info == BALDUR_HFI_PAYLOAD_U32);
            }
        } else if (pkt.type == BALDUR_HFI_PROP_CROP_OFFSETS) {
            assert(pkt.payload_info == BALDUR_HFI_PAYLOAD_64_PACKED && pkt.size == sizeof(pkt) + 8U);
            v->crop_8b_seen++;
        } else if (pkt.type == BALDUR_HFI_PROP_LINEAR_STRIDE) {
            assert(pkt.payload_info == BALDUR_HFI_PAYLOAD_64_PACKED && pkt.size == sizeof(pkt) + 8U);
            v->stride_8b_seen++;
        } else if (pkt.type == BALDUR_HFI_PROP_OPB_ENABLE) {
            uint32_t val = 0U;
            memcpy(&val, pl, 4U);
            assert(val == 1U);
            v->opb_seen++;
        } else if (pkt.type == BALDUR_HFI_CMD_BUFFER) {
            struct baldur_iris_hfi_buffer hb;
            memcpy(&hb, pl, sizeof(hb));
            if (hb.type == BALDUR_HFI_BUF_PERSIST && (hb.flags & BALDUR_HFI_BUF_HOST_FLAG_RELEASE) == 0U) {
                assert(hb.buffer_size >= 512U * 1024U);
            } else if (hb.type == BALDUR_HFI_BUF_DPB && (hb.flags & BALDUR_HFI_BUF_HOST_FLAG_RELEASE) == 0U) {
                assert(hb.buffer_size >= 64U * 1024U);
                v->dpb_cnt++;
            } else if (hb.type == BALDUR_HFI_BUF_BITSTREAM) {
                /* Emit realistic VPU 4.0 initial PSC (Baseline profile=0, Level 3.0=9, 128x128) */
                uint32_t res = (128U << 16) | 128U;
                uint32_t prof = 0U, lvl = 9U, mino = 4U;
                mock_push_msg(v, hdr.session_id, BALDUR_HFI_PROP_BITSTREAM_RES, 0U,
                              BALDUR_HFI_PAYLOAD_U32, BALDUR_HFI_PORT_BITSTREAM, &res, 4U);
                mock_push_msg(v, hdr.session_id, BALDUR_HFI_PROP_PROFILE, 0U,
                              BALDUR_HFI_PAYLOAD_U32_ENUM, BALDUR_HFI_PORT_BITSTREAM, &prof, 4U);
                mock_push_msg(v, hdr.session_id, BALDUR_HFI_PROP_LEVEL, 0U,
                              BALDUR_HFI_PAYLOAD_U32_ENUM, BALDUR_HFI_PORT_BITSTREAM, &lvl, 4U);
                mock_push_msg(v, hdr.session_id, BALDUR_HFI_PROP_BUF_FW_MIN_OUT, 0U,
                              BALDUR_HFI_PAYLOAD_U32, BALDUR_HFI_PORT_BITSTREAM, &mino, 4U);
                mock_push_msg(v, hdr.session_id, BALDUR_HFI_CMD_SETTINGS_CHANGE, BALDUR_HFI_FW_FLAGS_SUCCESS,
                              BALDUR_HFI_PAYLOAD_NONE, BALDUR_HFI_PORT_BITSTREAM, NULL, 0U);
                v->psc_sent++;
                /* Patch 0094 regression test: stale input error flag on release must be ignored */
                hb.flags |= BALDUR_HFI_BUF_FW_FLAG_RELEASE_DONE | 0x00000100U;
                mock_push_msg(v, hdr.session_id, BALDUR_HFI_CMD_BUFFER, BALDUR_HFI_FW_FLAGS_SUCCESS,
                              BALDUR_HFI_PAYLOAD_STRUCTURE, pkt.port, &hb, sizeof(hb));
                v->in_done++;
            } else if (hb.type == BALDUR_HFI_BUF_RAW && (hb.flags & BALDUR_HFI_BUF_HOST_FLAG_RELEASE) == 0U) {
                for (uint32_t k = 0; k < v->alloc_cnt; ++k) {
                    if (v->allocs[k].live && v->allocs[k].iova == (uint32_t)hb.base_address && v->allocs[k].va) {
                        memset(v->allocs[k].va, 235, 128U * 32U);
                        memset(v->allocs[k].va + 128U * 32U, 209, 128U * 32U);
                        memset(v->allocs[k].va + 128U * 64U, 144, 128U * 32U);
                        memset(v->allocs[k].va + 128U * 96U, 17, 128U * 32U);
                        memset(v->allocs[k].va + 128U * 128U, 128, 128U * 64U);
                    }
                }
                hb.data_size = 24576U;
                hb.flags |= BALDUR_HFI_BUF_FW_FLAG_RELEASE_DONE | BALDUR_HFI_BUF_FW_FLAG_LAST;
                mock_push_msg(v, hdr.session_id, BALDUR_HFI_CMD_BUFFER, BALDUR_HFI_FW_FLAGS_SUCCESS,
                              BALDUR_HFI_PAYLOAD_STRUCTURE, pkt.port, &hb, sizeof(hb));
                v->out_done++;
            } else if ((hb.flags & BALDUR_HFI_BUF_HOST_FLAG_RELEASE) != 0U) {
                hb.flags |= BALDUR_HFI_BUF_FW_FLAG_RELEASE_DONE;
                mock_push_msg(v, hdr.session_id, BALDUR_HFI_CMD_BUFFER, BALDUR_HFI_FW_FLAGS_SUCCESS,
                              BALDUR_HFI_PAYLOAD_STRUCTURE, pkt.port, &hb, sizeof(hb));
            }
        }
    }
}

static bool s_alloc_buf(void *ctx, uint32_t bytes, struct baldur_iris_buf_mem *out) {
    struct mock_vpu *v = (struct mock_vpu *)ctx;
    uint32_t aligned = (bytes + 4095U) & ~4095U;
    out->va = (uint8_t *)calloc(1U, aligned);
    assert(out->va != NULL);
    out->iova = v->next_iova;
    out->size = aligned;
    out->handle = out->va;
    v->next_iova += aligned + 4096U;
    if (v->alloc_cnt < 64U) {
        v->allocs[v->alloc_cnt].iova = out->iova;
        v->allocs[v->alloc_cnt].size = aligned;
        v->allocs[v->alloc_cnt].va = out->va;
        v->allocs[v->alloc_cnt].live = true;
        v->alloc_cnt++;
    }
    return true;
}
static void s_free_buf(void *ctx, struct baldur_iris_buf_mem *buf) {
    struct mock_vpu *v = (struct mock_vpu *)ctx;
    if (buf && buf->va) {
        for (uint32_t k = 0; k < v->alloc_cnt; ++k) {
            if (v->allocs[k].va == buf->va) v->allocs[k].live = false;
        }
        free(buf->va);
        buf->va = NULL;
    }
}
static void s_sync(void *ctx, const void *va, size_t bytes) { (void)ctx; (void)va; (void)bytes; }
static void s_raise_irq(void *ctx) { mock_fw_step((struct mock_vpu *)ctx); }
static bool s_wait_msg(void *ctx, uint32_t timeout_ms) {
    (void)timeout_ms;
    struct mock_vpu *v = (struct mock_vpu *)ctx;
    mock_fw_step(v);
    return baldur_iris_hfi_drain_msgq(v->hfi) > 0U;
}

static void test_iris_session_decode(void) {
    uint8_t *uc = (uint8_t *)calloc(1U, BALDUR_IRIS_UC_MAP_BYTES);
    assert(uc != NULL);
    struct baldur_iris_hfi_state hfi;
    assert(baldur_iris_hfi_init_region(&hfi, uc, BALDUR_IRIS_UC_MAP_BYTES, 0x25800000U));

    struct mock_vpu vpu = {};
    vpu.hfi = &hfi;
    vpu.uc_va = uc;
    vpu.next_iova = 0x26000000U;

    struct baldur_iris_session_ops sops = {
        &vpu, s_alloc_buf, s_free_buf, s_sync, s_sync, s_raise_irq, s_wait_msg
    };
    struct baldur_iris_decode_result res = {};
    bool ok = baldur_iris_session_decode_frame(&hfi, &sops, 1U, BALDUR_IRIS_CODEC_H264,
                                               128U, 128U,
                                               baldur_iris_test_h264_128x128,
                                               (uint32_t)sizeof(baldur_iris_test_h264_128x128),
                                               0U, 0U, &res);
    assert(ok && res.ok);
    assert(res.raw_data_size == 24576U && res.raw_done_events >= 1U && res.psc_events >= 1U);
    assert(vpu.crop_8b_seen >= 2U && vpu.stride_8b_seen >= 1U && vpu.opb_seen >= 1U && vpu.dpb_cnt >= 4U);
    assert(vpu.color_32p_seen >= 1U && vpu.psc_sent == 1U && vpu.psc_resumed >= 1U);
    assert(vpu.in_done == 1U && vpu.out_done >= 1U);
    free(uc);
}

struct hfi_capture {
    uint32_t raw_cnt;
    uint32_t raw_pic[8];
    bool     raw_corrupt[8];
    uint32_t psc_cnt;
    uint32_t psc_seen_res;
    uint32_t psc_seen_mino;
    uint32_t last_res;
    uint32_t last_mino;
    uint32_t total_cbs;
};

static void hfi_cap_cb(void *ctx, uint32_t sid, uint32_t type, uint32_t flags,
                       uint32_t port, uint32_t payload_info,
                       const uint8_t *payload, uint32_t payload_bytes,
                       const struct baldur_hfi_frame_info *frame) {
    (void)sid; (void)flags; (void)port; (void)payload_info;
    struct hfi_capture *c = (struct hfi_capture *)ctx;
    c->total_cbs++;
    if (type == BALDUR_HFI_CMD_BUFFER && payload && payload_bytes >= sizeof(struct baldur_iris_hfi_buffer)) {
        struct baldur_iris_hfi_buffer b;
        memcpy(&b, payload, sizeof(b));
        if (b.type == BALDUR_HFI_BUF_RAW && c->raw_cnt < 8U) {
            c->raw_pic[c->raw_cnt] = frame ? frame->picture : 0U;
            c->raw_corrupt[c->raw_cnt] = frame ? frame->corrupt : false;
            c->raw_cnt++;
        }
    } else if (type == BALDUR_HFI_PROP_BITSTREAM_RES && payload && payload_bytes >= 4U) {
        memcpy(&c->last_res, payload, 4U);
    } else if (type == BALDUR_HFI_PROP_BUF_FW_MIN_OUT && payload && payload_bytes >= 4U) {
        memcpy(&c->last_mino, payload, 4U);
    } else if (type == BALDUR_HFI_CMD_SETTINGS_CHANGE) {
        c->psc_cnt++;
        c->psc_seen_res = c->last_res;
        c->psc_seen_mino = c->last_mino;
    }
}

static void test_iris_r167_multipkt_hfi(void) {
    uint8_t *uc = (uint8_t *)calloc(1U, BALDUR_IRIS_UC_MAP_BYTES);
    assert(uc != NULL);
    struct baldur_iris_hfi_state hfi;
    assert(baldur_iris_hfi_init_region(&hfi, uc, BALDUR_IRIS_UC_MAP_BYTES, 0x25800000U));
    struct mock_vpu vpu = {};
    vpu.hfi = &hfi;
    vpu.uc_va = uc;
    struct hfi_capture cap = {};
    hfi.session_cb = hfi_cap_cb;
    hfi.session_cb_ctx = &cap;

    struct baldur_iris_hfi_buffer raw = {};
    raw.type = BALDUR_HFI_BUF_RAW;
    raw.index = 0U;
    raw.data_size = 4096U;
    raw.flags = BALDUR_HFI_BUF_FW_FLAG_RELEASE_DONE;
    uint32_t noshow = BALDUR_HFI_PICTURE_NOSHOW;

    /* H1: PICTURE_TYPE NOSHOW then RAW */
    struct mock_pkt_spec h1[2] = {
        { BALDUR_HFI_PROP_PICTURE_TYPE, 0U, BALDUR_HFI_PAYLOAD_U32, BALDUR_HFI_PORT_RAW, &noshow, 4U },
        { BALDUR_HFI_CMD_BUFFER, BALDUR_HFI_FW_FLAGS_SUCCESS, BALDUR_HFI_PAYLOAD_STRUCTURE, BALDUR_HFI_PORT_RAW, &raw, sizeof(raw) },
    };
    mock_push_multi(&vpu, 7U, h1, 2U);
    assert(baldur_iris_hfi_drain_msgq(&hfi) == 1U);
    assert(cap.raw_cnt == 1U && cap.raw_pic[0] == BALDUR_HFI_PICTURE_NOSHOW && !cap.raw_corrupt[0]);

    /* H2: RAW then PICTURE_TYPE NOSHOW (order-independent pre-scan!) */
    struct mock_pkt_spec h2[2] = {
        { BALDUR_HFI_CMD_BUFFER, BALDUR_HFI_FW_FLAGS_SUCCESS, BALDUR_HFI_PAYLOAD_STRUCTURE, BALDUR_HFI_PORT_RAW, &raw, sizeof(raw) },
        { BALDUR_HFI_PROP_PICTURE_TYPE, 0U, BALDUR_HFI_PAYLOAD_U32, BALDUR_HFI_PORT_RAW, &noshow, 4U },
    };
    mock_push_multi(&vpu, 7U, h2, 2U);
    assert(baldur_iris_hfi_drain_msgq(&hfi) == 1U);
    assert(cap.raw_cnt == 2U && cap.raw_pic[1] == BALDUR_HFI_PICTURE_NOSHOW && !cap.raw_corrupt[1]);

    /* H3: Visible RAW after H1/H2 has zero leaked NOSHOW */
    mock_push_msg(&vpu, 7U, BALDUR_HFI_CMD_BUFFER, BALDUR_HFI_FW_FLAGS_SUCCESS,
                  BALDUR_HFI_PAYLOAD_STRUCTURE, BALDUR_HFI_PORT_RAW, &raw, sizeof(raw));
    assert(baldur_iris_hfi_drain_msgq(&hfi) == 1U);
    assert(cap.raw_cnt == 3U && cap.raw_pic[2] == 0U && !cap.raw_corrupt[2]);

    /* H5: NOSHOW + INFO_DATA_CORRUPT preserves corruption bit in message-scoped frame_info */
    struct mock_pkt_spec h5[3] = {
        { BALDUR_HFI_CMD_BUFFER, BALDUR_HFI_FW_FLAGS_SUCCESS, BALDUR_HFI_PAYLOAD_STRUCTURE, BALDUR_HFI_PORT_RAW, &raw, sizeof(raw) },
        { BALDUR_HFI_PROP_PICTURE_TYPE, 0U, BALDUR_HFI_PAYLOAD_U32, BALDUR_HFI_PORT_RAW, &noshow, 4U },
        { BALDUR_HFI_INFO_DATA_CORRUPT, BALDUR_HFI_FW_FLAGS_INFO, BALDUR_HFI_PAYLOAD_NONE, BALDUR_HFI_PORT_RAW, NULL, 0U },
    };
    mock_push_multi(&vpu, 7U, h5, 3U);
    assert(baldur_iris_hfi_drain_msgq(&hfi) == 1U);
    assert(cap.raw_cnt == 4U && cap.raw_pic[3] == BALDUR_HFI_PICTURE_NOSHOW && cap.raw_corrupt[3]);

    /* H14: PSC command BEFORE BITSTREAM_RES & MIN_OUT in same message delivers props first */
    uint32_t res = (1920U << 16) | 1088U;
    uint32_t mino = 8U;
    struct mock_pkt_spec h14[3] = {
        { BALDUR_HFI_CMD_SETTINGS_CHANGE, BALDUR_HFI_FW_FLAGS_SUCCESS, BALDUR_HFI_PAYLOAD_NONE, BALDUR_HFI_PORT_BITSTREAM, NULL, 0U },
        { BALDUR_HFI_PROP_BITSTREAM_RES, 0U, BALDUR_HFI_PAYLOAD_U32, BALDUR_HFI_PORT_BITSTREAM, &res, 4U },
        { BALDUR_HFI_PROP_BUF_FW_MIN_OUT, 0U, BALDUR_HFI_PAYLOAD_U32, BALDUR_HFI_PORT_BITSTREAM, &mino, 4U },
    };
    mock_push_multi(&vpu, 7U, h14, 3U);
    assert(baldur_iris_hfi_drain_msgq(&hfi) == 1U);
    assert(cap.psc_cnt == 1U && cap.psc_seen_res == res && cap.psc_seen_mino == 8U);

    /* H12: Multi-packet response crossing ring wrap boundary */
    struct mock_qtbl *qt = (struct mock_qtbl *)uc;
    struct mock_qhdr *mq = &qt->q_hdr[1];
    mq->read_idx = mq->q_size - 10U;
    mq->write_idx = mq->q_size - 10U;
    mock_push_multi(&vpu, 7U, h2, 2U);
    assert(baldur_iris_hfi_drain_msgq(&hfi) == 1U);
    assert(cap.raw_cnt == 5U && cap.raw_pic[4] == BALDUR_HFI_PICTURE_NOSHOW);

    /* H13: Truncated second packet produces ZERO callback side effects */
    uint32_t before_cbs = cap.total_cbs;
    uint32_t widx = mq->write_idx;
    uint32_t qwords = mq->q_size;
    uint8_t *qbase = uc + BALDUR_IRIS_QTBL_BYTES + BALDUR_IRIS_IFACEQ_QUEUE_SIZE;
    uint8_t badmsg[96] = {};
    struct mock_hfi_hdr bh = {};
    struct mock_hfi_pkt bp1 = {};
    struct mock_hfi_pkt bp2 = {};
    bh.size = 96U; bh.session_id = 7U; bh.header_id = 9U; bh.num_packets = 2U;
    bp1.size = 32U; bp1.type = BALDUR_HFI_CMD_SETTINGS_CHANGE; bp1.port = BALDUR_HFI_PORT_BITSTREAM;
    bp2.size = 64U; bp2.type = BALDUR_HFI_PROP_PICTURE_TYPE; /* overflows 96B message! */
    memcpy(badmsg, &bh, sizeof(bh));
    memcpy(badmsg + 32U, &bp1, sizeof(bp1));
    memcpy(badmsg + 64U, &bp2, sizeof(bp2));
    for (uint32_t i = 0; i < 24U; ++i) {
        uint32_t w = 0;
        memcpy(&w, badmsg + i * 4U, 4U);
        memcpy(qbase + ((widx + i) % qwords) * 4U, &w, 4U);
    }
    mq->write_idx = (widx + 24U) % qwords;
    assert(baldur_iris_hfi_drain_msgq(&hfi) == 1U);
    assert(cap.total_cbs == before_cbs);

    free(uc);
}

int main(void) {
    assert(sizeof(struct baldur_iris_hfi_buffer) == 64U);
    test_iris_mmu();
    test_iris_buf_and_bitstream();
    test_iris_r167_buffers();
    test_iris_r167_av1();
    test_iris_r167_vp9();
    test_iris_r167_multipkt_hfi();
    test_iris_session_decode();
    puts("  [2/5] Iris VPU 4.0 MMU + VPU4x bufs + R167 AV1/VP9/HFI + Session decode PASS");
    return 0;
}
"""

CAM_CLOCK_TEST_SRC = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "BaldurCamClock.h"
#include "BaldurGc08a8.h"
#include "BaldurS5kjns.h"
#include "BaldurCamRaw.h"

static struct {
    uint8_t bytes[65536];
    uint16_t reg;
    uint32_t fifo[5], irq, data;
    unsigned n, writes, fail_at, bad_width, rear, delay, stream_test, polls;
} sensor;

static uint32_t cci_read(void *ctx, uint32_t region, uint32_t off) {
    (void)ctx;
    assert(region == 0);
    const unsigned m = sensor.rear ? 0 : 1;
    if (off == CCI2_IRQ_STATUS_0) return sensor.irq;
    if (off == CCI2_Q_CUR_WORD_CNT(m, 0) || off == CCI2_Q_CUR_WORD_CNT(m, 1)) return sensor.n;
    if (off == CCI2_READ_BUF_LEVEL(m)) return 1;
    assert(off == CCI2_READ_DATA(m));
    return sensor.data;
}

static void cci_write(void *ctx, uint32_t region, uint32_t off, uint32_t val) {
    (void)ctx;
    assert(region == 0);
    const unsigned m = sensor.rear ? 0 : 1;
    if (off == CCI2_Q_LOAD_DATA(m, 0) || off == CCI2_Q_LOAD_DATA(m, 1)) {
        assert(sensor.n < 5);
        sensor.fifo[sensor.n++] = val;
    }
    if (off == CCI2_IRQ_CLEAR_0) sensor.irq &= ~val;
    if (off != CCI2_QUEUE_START) return;
    assert(sensor.fifo[0] == (((sensor.rear ? 0x56U : 0x31U) << 4) | CCI2_OP_SET_PARAM));
    uint32_t cmd = sensor.fifo[1], len = (cmd >> 4) & 15U;
    if (val == (2U << (2 * m))) {
        assert(sensor.n == 2 && (cmd & 15U) == CCI2_OP_READ && (len == 1 || len == 2));
        assert(sensor.stream_test || sensor.writes == (sensor.rear ? 327U : 444U));
        sensor.data = ((uint32_t)sensor.bytes[sensor.reg] << 8) |
                      ((uint32_t)sensor.bytes[sensor.reg + 1U] << 16);
        if (sensor.bad_width && sensor.reg == 0x034c) sensor.data ^= 1U << 16;
        sensor.irq = m ? CCI2_IRQ_M1_RD_DONE : CCI2_IRQ_M0_RD_DONE;
    } else {
        assert(val == (1U << (2 * m)) && (cmd & 15U) == CCI2_OP_WRITE && len >= 2 && len <= 4);
        assert(sensor.n == 3 + (len >> 2));
        assert(sensor.fifo[sensor.n - 1] == (CCI2_OP_REPORT | CCI2_REPORT_IRQ_EN));
        sensor.reg = (uint16_t)((cmd & 0xff00U) | ((cmd >> 16) & 255U));
        sensor.irq = m ? CCI2_IRQ_M1_Q0_REPORT : CCI2_IRQ_M0_Q0_REPORT;
        if (len > 2) {
            ++sensor.writes;
            if (sensor.rear) {
                assert(len == 4);
                if (sensor.reg == 0x0100 && !sensor.stream_test) assert(!(cmd >> 24) && !sensor.fifo[2]);
                if (sensor.writes == 7) assert(sensor.delay == 15000);
                if (sensor.writes == 49) assert(sensor.delay == 20000);
            } else {
                assert(sensor.reg != 0x0100 || (len == 3 && (cmd >> 24) == 0));
                if (sensor.writes == 1) assert(sensor.reg == 0x0100);
                if (sensor.writes == 19) assert(sensor.reg == 0x039a && (cmd >> 24) == 0x43);
                if (sensor.writes == 284) assert(sensor.reg == 0x0344 && (cmd >> 24) == 0);
            }
            if (sensor.writes == sensor.fail_at)
                sensor.irq = m ? CCI2_IRQ_M1_Q0_NACK_ERR : CCI2_IRQ_M0_Q0_NACK_ERR;
            else {
                sensor.bytes[sensor.reg] = (uint8_t)(cmd >> 24);
                if (len == 4) sensor.bytes[sensor.reg + 1U] = (uint8_t)sensor.fifo[2];
            }
        }
    }
    sensor.n = 0;
}

static void cci_delay(void *ctx, uint32_t us) {
    (void)ctx;
    if (us == 100) return; /* CCI NACK recovery */
    if (sensor.stream_test) {
        assert(us == 5000);
        ++sensor.polls;
        return;
    }
    assert((sensor.writes == 6 && sensor.reg == 0x6010 && us == 15000) ||
           (sensor.writes == 48 && sensor.reg == 0xb134 && us == 5000));
    sensor.delay += us;
}

static void check_s5kjns(void) {
    assert(baldur_s5kjns_id(0xee38) == 0x38ee && baldur_s5kjns_id(0x38ee) == 0x38ee);
    assert(baldur_s5kjns_id(0x38ef) != 0x38ee && baldur_s5kjns_id(0) == 0);
    QcomCamOps io = {.rd32 = cci_read, .wr32 = cci_write, .udelay = cci_delay};
    struct BaldurSensorMode st;
    memset(&sensor, 0, sizeof(sensor));
    sensor.rear = 1;
    assert(baldur_s5kjns_prepare(&io, 0, &st));
    assert(st.completed == 327 && !st.stream && st.width == 4080 && st.height == 3072);
    assert(st.vts == 3184 && st.lanes == 4 && sensor.bytes[0x601] == 2);
    sensor.stream_test = 1;
    assert(!baldur_s5kjns_bars(&io));
    assert(!baldur_s5kjns_stream(&io, true));
    assert(sensor.bytes[0x100] == 1 && !sensor.bytes[0x101]);
    sensor.bytes[0x005] = 0xff;
    assert(!baldur_s5kjns_stream(&io, false));
    assert(sensor.polls == 1 && !sensor.bytes[0x100]);
    sensor.bytes[0x005] = sensor.bytes[0x601] = 0;
    assert(baldur_s5kjns_bars(&io) != 0);
    assert(baldur_s5kjns_stream(&io, false) == CCI2_ERR_TIMEOUT);
    assert(sensor.polls == 21);
    memset(&sensor, 0, sizeof(sensor));
    sensor.rear = 1;
    sensor.fail_at = 48;
    assert(!baldur_s5kjns_prepare(&io, 0, &st));
    assert(sensor.writes == 48 && st.completed == 47 && st.reg == 0xb134);
    assert(st.bus_rc == CCI2_IRQ_M0_Q0_NACK_ERR && sensor.delay == 15000);
    memset(&sensor, 0, sizeof(sensor));
    sensor.rear = sensor.bad_width = 1;
    assert(!baldur_s5kjns_prepare(&io, 0, &st));
    assert(!st.bus_rc && st.reg == 0x034c && st.expected == 4080 && st.observed == 4081);
}

static void check_raw_mapping(void) {
    static uint64_t pt[0x14000 / 8];
    uint8_t stamp[5] = {0xa5,0xa5,0xa5,0xa5,0xa5};
    assert(!baldur_raw_row_fresh(stamp));
    stamp[4] = 0;
    assert(baldur_raw_row_fresh(stamp));
    uint8_t pair[4] = {16, 16, 235, 240};
    assert(baldur_raw_yuy_range(pair));
    pair[2] = 236;
    assert(!baldur_raw_yuy_range(pair));
    pair[2] = 16; pair[1] = 241;
    assert(!baldur_raw_yuy_range(pair));
    assert(BALDUR_RAW_BURST >= 2 && !(BALDUR_RAW_BURST & 1));
    assert(baldur_gc08_pattern(8) == 0x10 && baldur_gc08_pattern(12) == 0x10);
    assert(baldur_gc08_pattern(13) == 0xff);
    assert(baldur_gc08_primary(baldur_gc08_pattern(9),0x88888888U,0x525af0));
    assert(baldur_gc08_primary(baldur_gc08_pattern(10),0x66666666U,0x8c3925));
    assert(baldur_gc08_primary(baldur_gc08_pattern(11),0x11111111U,0x29f06e));
    assert(!baldur_gc08_primary(5,0x11111111U,0x525af0));
    for (unsigned rear = 0; rear < 2; ++rear) {
        const struct BaldurRawLayout l = baldur_raw_layout(rear);
        assert(l.stride == (rear ? 5104U : 4080U));
        assert(l.bytes == (rear ? 0xef4000U : 0x986700U));
        assert(l.alloc == (rear ? 0xef8000U : 0x988000U));
        assert(l.table_bytes == (rear ? 0x14000U : 0xc000U));
        assert(l.blocks == (rear ? 8U : 5U));
        assert(l.stride % 16 == 0 && l.bytes % 256 == 0 && l.bytes < l.alloc);
        assert(l.stride - l.width / 4 * 5 == (rear ? 4U : 0U));
        assert(baldur_raw_iova(&l, 1) == (rear ? 0x31000000U : 0x30a00000U));
        assert((((l.height-1) * l.stride) & ~255U) + 512U <= l.bytes);
        memset(pt, 0, sizeof(pt));
        assert(!baldur_raw_pt_init(pt, 4095, &l));
        assert(baldur_raw_pt_init(pt, 0x100000000ULL, &l));
        assert(pt[0] == 0x100001003ULL && pt[1] == 0);
        assert(!pt[512 + 383] && !pt[512 + 384 + l.blocks * 2]);
        for (unsigned i = 0; i < l.blocks * 2; ++i)
            assert(pt[512 + 384 + i] == 0x100002003ULL + 4096 * i);
        for (unsigned slot = 0; slot < 2; ++slot) {
            unsigned base = 1024 + slot * l.blocks * 512;
            for (unsigned i = 0; i < l.alloc / 4096U; ++i) {
                uint64_t pa = 0x200000000ULL + slot * 0x2000000 + i * 8192;
                assert(baldur_raw_pt_map(pt, slot, i * 4096, pa, &l));
                assert(pt[base + i] == (pa | (3ULL << 53) | 0xf47));
            }
            for (unsigned i = l.alloc / 4096U; i < l.blocks * 512U; ++i) assert(pt[base + i] == 0);
            assert(!baldur_raw_pt_map(pt, slot, 0, 4096, &l));
            assert(!baldur_raw_pt_map(pt, slot, l.alloc, 4096, &l));
        }
        assert(!baldur_raw_pt_map(pt, 2, 0, 4096, &l));
    }
}

static void check_gc08a8(void) {
    const uint8_t data[11] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11};
    uint32_t words[5];
    for (unsigned n = 1; n <= 11; ++n) {
        unsigned count = qcom_cam_cci_encode_write(0x31, data, n, words);
        assert(count == 3 + (n >> 2) && words[count - 1] == (CCI2_OP_REPORT | CCI2_REPORT_IRQ_EN));
        for (unsigned i = 1; i <= n; ++i)
            assert(((words[1 + (i >> 2)] >> (8 * (i & 3))) & 255U) == i);
    }
    QcomCamOps io = {.rd32 = cci_read, .wr32 = cci_write};
    struct BaldurSensorMode st;
    assert(baldur_gc08a8_prepare(&io, 0, &st));
    assert(st.completed == 444 && !st.stream && st.width == 3264 && st.height == 2448);
    assert(st.vts == 2548 && st.lanes == 4);
    memset(&sensor, 0, sizeof(sensor));
    sensor.fail_at = 19;
    assert(!baldur_gc08a8_prepare(&io, 0, &st));
    assert(sensor.writes == 19 && st.completed == 18 && st.reg == 0x039a && st.bus_rc == CCI2_IRQ_M1_Q0_NACK_ERR);
    memset(&sensor, 0, sizeof(sensor));
    sensor.bad_width = 1;
    assert(!baldur_gc08a8_prepare(&io, 0, &st));
    assert(!st.bus_rc && st.reg == 0x034c && st.expected == 3264 && st.observed == 3265);
}

struct mock_cam_hw {
    uint32_t gcc_ahb, gcc_xo;
    uint32_t gcc_hf, pll[11], extra[0x1400/4];
    uint32_t drv_xo, drv_ahb, gdsc_cbcr, sleep_cbcr;
    uint32_t slow_cmd, slow_cfg, core_ahb, top_ahb;
    uint32_t titan_gdscr, titan_cfg;
    uint32_t cci0_cmd, cci0_cfg, cci0_cbcr;
    uint32_t cci2_cmd, cci2_cfg, cci2_cbcr;
    uint32_t fail_off;
};

static uint32_t *gcc_slot(struct mock_cam_hw *h, uint32_t off) {
    if (off == BALDUR_GCC_CAMERA_HF_AXI_CBCR) return &h->gcc_hf;
    if (off == BALDUR_GCC_CAMERA_AHB_CBCR) return &h->gcc_ahb;
    if (off == BALDUR_GCC_CAMERA_XO_CBCR)  return &h->gcc_xo;
    assert(0 && "unexpected GCC offset");
    return NULL;
}

static uint32_t *camcc_slot(struct mock_cam_hw *h, uint32_t off) {
    if (off <= 0x28) return &h->pll[off/4];
    switch (off) {
    case BALDUR_CAMCC_DRV_XO_CBCR:        return &h->drv_xo;
    case BALDUR_CAMCC_DRV_AHB_CBCR:       return &h->drv_ahb;
    case BALDUR_CAMCC_GDSC_CBCR:          return &h->gdsc_cbcr;
    case BALDUR_CAMCC_SLEEP_CBCR:         return &h->sleep_cbcr;
    case BALDUR_CAMCC_SLOW_AHB_CMD_RCGR:  return &h->slow_cmd;
    case BALDUR_CAMCC_SLOW_AHB_CFG_RCGR:  return &h->slow_cfg;
    case BALDUR_CAMCC_CORE_AHB_CBCR:      return &h->core_ahb;
    case BALDUR_CAMCC_CAM_TOP_AHB_CBCR:   return &h->top_ahb;
    case BALDUR_CAMCC_TITAN_TOP_GDSCR:    return &h->titan_gdscr;
    case BALDUR_CAMCC_TITAN_TOP_CFG_GDSCR:return &h->titan_cfg;
    case BALDUR_CAMCC_CCI_0_CMD_RCGR:     return &h->cci0_cmd;
    case BALDUR_CAMCC_CCI_0_CFG_RCGR:     return &h->cci0_cfg;
    case BALDUR_CAMCC_CCI_0_CBCR:         return &h->cci0_cbcr;
    case BALDUR_CAMCC_CCI_2_CMD_RCGR:     return &h->cci2_cmd;
    case BALDUR_CAMCC_CCI_2_CFG_RCGR:     return &h->cci2_cfg;
    case BALDUR_CAMCC_CCI_2_CBCR:         return &h->cci2_cbcr;
    default:
        assert(off >= 0x20000 && off < 0x21400 && (off & 3) == 0);
        return &h->extra[(off - 0x20000)/4];
    }
}

static uint32_t m_gcc_rd(void *ctx, uint32_t off) { return *gcc_slot((struct mock_cam_hw *)ctx, off); }
static void m_gcc_wr(void *ctx, uint32_t off, uint32_t val) {
    struct mock_cam_hw *h = (struct mock_cam_hw *)ctx;
    uint32_t *p = gcc_slot(h, off);
    if (off == h->fail_off) { *p = val | BALDUR_CAM_CBCR_CLK_OFF; return; }
    /* Real Kaanapali silicon invariant: CAM_TOP_AHB_CBCR stays CLK_OFF unless TITAN_TOP_GDSC is already ON. */
    if (off == BALDUR_CAMCC_CAM_TOP_AHB_CBCR && (val & BALDUR_CAM_CBCR_ENABLE) != 0U &&
        (h->titan_cfg & BALDUR_CAM_GDSCR_PWR_ON) == 0U) {
        *p = val | BALDUR_CAM_CBCR_CLK_OFF | 0x08000000U;
        return;
    }
    *p = (val & BALDUR_CAM_CBCR_ENABLE) ? (val & ~BALDUR_CAM_CBCR_CLK_OFF) : (val | BALDUR_CAM_CBCR_CLK_OFF);
}
static uint32_t m_cam_rd(void *ctx, uint32_t off) { return *camcc_slot((struct mock_cam_hw *)ctx, off); }
static void m_cam_wr(void *ctx, uint32_t off, uint32_t val) {
    struct mock_cam_hw *h = (struct mock_cam_hw *)ctx;
    uint32_t *p = camcc_slot(h, off);
    if (off <= 0x28) {
        *p = val;
        if (off == 4 && val && h->fail_off != 4) h->pll[0] |= 1U << 31;
        if (off == 4 && !val) h->pll[0] &= ~(1U << 31);
        return;
    }
    const uint32_t roots[] = {0x200dc,0x212cc,0x21064,0x21144,0x21170,0x20044,0x20064};
    for (unsigned i = 0; i < 7; ++i) {
        if (off == roots[i]) { *p = off == h->fail_off ? val : (val & ~1U); return; }
        if (off == roots[i] + 4) { *p = val; return; }
    }
    if (off == BALDUR_CAMCC_TITAN_TOP_GDSCR) {
        *p = val;
        if (off == h->fail_off) return;
        if ((val & BALDUR_CAM_GDSCR_SW_COLLAPSE) == 0U) h->titan_cfg |= BALDUR_CAM_GDSCR_PWR_ON;
        else h->titan_cfg &= ~BALDUR_CAM_GDSCR_PWR_ON;
        return;
    }
    if (off == BALDUR_CAMCC_SLOW_AHB_CMD_RCGR || off == BALDUR_CAMCC_CCI_0_CMD_RCGR || off == BALDUR_CAMCC_CCI_2_CMD_RCGR) {
        *p = (off == h->fail_off) ? val : (val & ~BALDUR_CAM_RCGR_UPDATE);
        return;
    }
    if (off == BALDUR_CAMCC_SLOW_AHB_CFG_RCGR || off == BALDUR_CAMCC_CCI_0_CFG_RCGR || off == BALDUR_CAMCC_CCI_2_CFG_RCGR) {
        *p = val;
        return;
    }
    if (off == h->fail_off) { *p = val | BALDUR_CAM_CBCR_CLK_OFF; return; }
    /* Real Kaanapali silicon invariant: CAM_TOP_AHB_CBCR stays CLK_OFF unless TITAN_TOP_GDSC is already ON. */
    if (off == BALDUR_CAMCC_CAM_TOP_AHB_CBCR && (val & BALDUR_CAM_CBCR_ENABLE) != 0U &&
        (h->titan_cfg & BALDUR_CAM_GDSCR_PWR_ON) == 0U) {
        *p = val | BALDUR_CAM_CBCR_CLK_OFF | 0x08000000U;
        return;
    }
    *p = (val & BALDUR_CAM_CBCR_ENABLE) ? (val & ~BALDUR_CAM_CBCR_CLK_OFF) : (val | BALDUR_CAM_CBCR_CLK_OFF);
}

static void init_cold_hw(struct mock_cam_hw *h) {
    memset(h, 0, sizeof(*h));
    h->gcc_ahb = h->gcc_xo = h->drv_xo = h->drv_ahb = h->gdsc_cbcr =
        h->sleep_cbcr = h->core_ahb = h->top_ahb = h->cci0_cbcr = h->cci2_cbcr = BALDUR_CAM_CBCR_CLK_OFF;
    h->titan_gdscr = BALDUR_CAM_GDSCR_SW_COLLAPSE;
    h->gcc_hf = BALDUR_CAM_CBCR_CLK_OFF;
    h->pll[0] = 0x100;
    h->pll[4] = 0x480000;
    h->pll[6] = 9;
}

int main(void) {
    check_gc08a8();
    check_s5kjns();
    check_raw_mapping();
    struct mock_cam_hw hw;
    struct baldur_cam_clk_ops ops = { &hw, m_gcc_rd, m_gcc_wr, m_cam_rd, m_cam_wr, NULL };
    struct baldur_cam_clk_state st;

    /* 1. Happy path enable + reverse disable restores all branches & GDSC */
    init_cold_hw(&hw);
    assert(baldur_cam_clk_cci_enable(&ops, &st, false) == BALDUR_CAM_CLK_OK);
    assert(hw.cci0_cbcr == BALDUR_CAM_CBCR_CLK_OFF);
    assert((hw.cci2_cbcr & BALDUR_CAM_CBCR_CLK_OFF) == 0U);
    assert((hw.titan_cfg & BALDUR_CAM_GDSCR_PWR_ON) != 0U);
    assert(st.owned_mask == 0x3FFU);
    struct baldur_cam_rx_clocks rx;
    assert(baldur_cam_rx_enable(&ops, &st, &rx) == 0);
    assert(st.owned_mask == 0x3fffffU && rx.pll_owned && (rx.lock_mode & (1U << 31)));
    assert(hw.pll[4] == 0x48003e && hw.pll[5] == 0x8000 && hw.pll[6] == 0x840f);
    assert(*camcc_slot(&hw, 0x20048) == 0x301 && *camcc_slot(&hw, 0x212d0) == 0x202);
    baldur_cam_rx_disable(&ops, &st, &rx);
    assert(st.owned_mask == 0x3ffU && hw.pll[0] == 0x100 && hw.pll[4] == 0x480000);
    assert(!*camcc_slot(&hw, 0x20048) && !*camcc_slot(&hw, 0x212d0));
    hw.fail_off = 4;
    assert(baldur_cam_rx_enable(&ops, &st, &rx) == BALDUR_CAM_CLK_ERR_RX_PLL);
    assert(st.owned_mask == 0x3ffU && hw.pll[6] == 9);
    hw.fail_off = 0x21170;
    assert(baldur_cam_rx_enable(&ops, &st, &rx) == BALDUR_CAM_CLK_ERR_RX_ROOT);
    assert(st.owned_mask == 0x3ffU && hw.pll[6] == 9 && !*camcc_slot(&hw, 0x21174));
    hw.fail_off = 0x2005c;
    assert(baldur_cam_rx_enable(&ops, &st, &rx) == BALDUR_CAM_CLK_ERR_RX_GATE);
    assert(st.owned_mask == 0x3ffU && hw.pll[6] == 9 && !(*camcc_slot(&hw, 0x20060) & 1U));
    hw.fail_off = 0;
    baldur_cam_clk_cci_disable(&ops, &st);
    assert(st.owned_mask == 0U);
    assert((hw.cci2_cbcr & BALDUR_CAM_CBCR_ENABLE) == 0U);
    assert((hw.titan_gdscr & BALDUR_CAM_GDSCR_SW_COLLAPSE) != 0U);
    assert((hw.gcc_ahb & BALDUR_CAM_CBCR_ENABLE) == 0U);
    assert((hw.gcc_xo & BALDUR_CAM_CBCR_ENABLE) == 0U);

    /* 2. Fault injection at TITAN_TOP_GDSCR rolls back every prior clock cleanly */
    init_cold_hw(&hw);
    hw.fail_off = BALDUR_CAMCC_TITAN_TOP_GDSCR;
    assert(baldur_cam_clk_cci_enable(&ops, &st, false) == BALDUR_CAM_CLK_ERR_TITAN_GDSC);
    assert(st.owned_mask == 0U);
    assert((hw.top_ahb & BALDUR_CAM_CBCR_ENABLE) == 0U);
    assert((hw.gcc_xo & BALDUR_CAM_CBCR_ENABLE) == 0U);
    assert((hw.gcc_ahb & BALDUR_CAM_CBCR_ENABLE) == 0U);

    /* 3. Fault injection at CCI2_CBCR rolls back TITAN_TOP_GDSC + all clocks */
    init_cold_hw(&hw);
    hw.fail_off = BALDUR_CAMCC_CCI_2_CBCR;
    assert(baldur_cam_clk_cci_enable(&ops, &st, false) == BALDUR_CAM_CLK_ERR_CCI_CBCR);
    assert(st.owned_mask == 0U);
    assert((hw.titan_gdscr & BALDUR_CAM_GDSCR_SW_COLLAPSE) != 0U);
    assert((hw.gcc_ahb & BALDUR_CAM_CBCR_ENABLE) == 0U);

    /* CCI0 must restore its root even if the gate times out. Leave CCI2 alone. */
    for (unsigned fail = 0; fail < 2; ++fail) {
        init_cold_hw(&hw);
        hw.cci0_cfg = 0x303;
        hw.cci2_cfg = 0x105;
        hw.fail_off = fail ? 0x21268 : 0;
        int rc = baldur_cam_clk_cci_enable(&ops, &st, true);
        if (!fail) {
            assert(rc == 0 && st.rear && !hw.cci0_cfg && hw.cci0_cbcr == 1U);
            assert(hw.cci2_cfg == 0x105 && hw.cci2_cbcr == BALDUR_CAM_CBCR_CLK_OFF);
            assert(!baldur_cam_rx_enable(&ops, &st, &rx));
            assert(*camcc_slot(&hw, 0x20068) == 0x301 && *camcc_slot(&hw, 0x2007c) == 1);
            assert(*camcc_slot(&hw, 0x20080) == 1 && !*camcc_slot(&hw, 0x20048));
            assert(!*camcc_slot(&hw, 0x2005c) && !*camcc_slot(&hw, 0x20060));
            baldur_cam_rx_disable(&ops, &st, &rx);
            assert(!*camcc_slot(&hw, 0x20068) && !(*camcc_slot(&hw, 0x20080) & 1));
            hw.fail_off = 0x2007c;
            assert(baldur_cam_rx_enable(&ops, &st, &rx) == BALDUR_CAM_CLK_ERR_RX_GATE);
            assert(st.owned_mask == 0x3ff && !(*camcc_slot(&hw, 0x20080) & 1));
            baldur_cam_clk_cci_disable(&ops, &st);
        } else {
            assert(rc == BALDUR_CAM_CLK_ERR_CCI_CBCR && st.last_reg == 0x21268);
        }
        assert(!st.owned_mask && hw.cci0_cfg == 0x303 && hw.cci2_cfg == 0x105);
        assert(!(hw.cci0_cbcr & 1U) && hw.cci2_cbcr == BALDUR_CAM_CBCR_CLK_OFF);
        assert(hw.titan_gdscr & BALDUR_CAM_GDSCR_SW_COLLAPSE);
    }
    puts("  [3/4] Camera Phase-1 Kaanapali GCC+CAMCC clock & rollback tests PASS");
    return 0;
}
"""

DP_DSC_TEST_SRC = r"""
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include "BaldurDpDsc.h"

int main(void) {
    uint8_t pps[128];
    assert(baldur_dp_dsc_build_pps_8bpc_8bpp(pps, 3840U, 2160U, 960U, 108U));
    assert(pps[0] == 0x12U); /* DSC v1.2 */
    assert(pps[3] == 0x89U); /* bpc=8, linebuf_depth=9 */
    assert(pps[4] == 0x30U && pps[5] == 0x80U); /* block_pred=1, convert_rgb=1, bpp=8.0 (128) */
    assert(((uint16_t)pps[6] << 8 | pps[7]) == 2160U);
    assert(((uint16_t)pps[8] << 8 | pps[9]) == 3840U);
    assert(((uint16_t)pps[10] << 8 | pps[11]) == 108U);
    assert(((uint16_t)pps[12] << 8 | pps[13]) == 960U);
    assert(((uint16_t)pps[14] << 8 | pps[15]) == 960U); /* chunk_size = 960 B */

    /* Reject misaligned slice dimensions */
    assert(!baldur_dp_dsc_build_pps_8bpc_8bpp(pps, 3840U, 2160U, 1000U, 108U));

    uint32_t hdr[2], body[32];
    baldur_dp_dsc_pack_sdp(pps, hdr, body);
    /* HB0=0x00 -> PB0=0x00; HB1=0x10; HB2=0x7F; HB3=0x00 */
    assert((hdr[0] & 0xFFFFU) == 0x0000U);
    assert(((hdr[0] >> 16) & 0xFFU) == 0x10U);
    assert((hdr[1] & 0xFFU) == 0x7FU);
    assert((body[0] & 0xFFU) == 0x12U);

    /* Ensure external DSC_2/3 NEVER overlap internal DSI DSC_0 */
    assert(BALDUR_DPU_DSC2_COMMON != BALDUR_DPU_DSC0_COMMON);
    assert(BALDUR_DPU_DSC3_COMMON != BALDUR_DPU_DSC0_COMMON);
    puts("  [4/5] DP 1.4a DSC 1.2 PPS + SDP packing & isolation tests PASS");
    return 0;
}
"""

VT_CAPS_TEST_SRC = r"""
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "BaldurVtCaps.h"

static void emit(uint32_t codec, uint64_t reqId) {
    uint8_t uuid[16] = {
        0x10, 0x21, 0x32, 0x43, 0x54, 0x65, 0x76, 0x87,
        0x98, 0xa9, 0xba, 0xcb, 0xdc, 0xed, 0xfe, 0x0f
    };
    vtwire::Plist plist;
    int top = baldur_vt_caps::irisCapabilityDictionary(plist, codec, true, true);
    assert(top >= 0 && plist.ok());
    uint8_t msg[4096];
    vtwire::Writer w(msg, sizeof(msg));
    w.header(vtwire::cc("dcap"), vtwire::FlagReply, uuid, reqId);
    w.plist(vtwire::cc(",dca"), plist, top);
    w.u32(vtwire::cc(",ver"), 6);
    assert(w.ok());

    /* Undersized buffer check: Writer::ok() must go false */
    uint8_t tiny[64];
    vtwire::Writer wtiny(tiny, sizeof(tiny));
    wtiny.header(vtwire::cc("dcap"), vtwire::FlagReply, uuid, reqId);
    wtiny.plist(vtwire::cc(",dca"), plist, top);
    wtiny.u32(vtwire::cc(",ver"), 6);
    assert(!wtiny.ok());

    uint32_t n = w.size();
    assert(fwrite(&n, sizeof(n), 1, stdout) == 1);
    assert(fwrite(msg, 1, n, stdout) == n);
}

int main() {
    emit(vtwire::cc("hvc1"), 0x1111222233334444ULL);
    emit(vtwire::cc("vp09"), 0x5555666677778888ULL);
    emit(vtwire::cc("av01"), 0x9999aaaabbbbccccULL);
    vtwire::Plist bad;
    assert(baldur_vt_caps::irisCapabilityDictionary(bad, vtwire::cc("zzzz"), true, true) < 0);
    return 0;
}
"""


def check_static_invariants() -> None:
    # Verify FairPlay boot-args patch is registered in series & board.toml removed aks-sls=3
    series = (ROOT / "patches/xnu/core/series").read_text(encoding="utf-8")
    if "0020-baldur-builtin-boot-args.patch" not in series:
        raise SystemExit("FAIL: 0020-baldur-builtin-boot-args.patch missing from series")
    board = (ROOT / "board.toml").read_text(encoding="utf-8")
    mac_idx = board.find('[os_overrides."macos-27.3-26C5035r"]')
    assert mac_idx > 0
    if '"aks-sls=3"' in board[mac_idx:]:
        raise SystemExit("FAIL: board.toml macOS section still contains aks-sls=3")

    # Verify Camera Phase-1 isolated rails NEVER include shared rails
    pwr_cpp = (ROOT / "package/BaldurPlatformIpc/BaldurPowerMgr.cpp").read_text(encoding="utf-8")
    iso_idx = pwr_cpp.find("kFrontCamIsolatedRails[3]")
    assert iso_idx > 0
    iso_block = pwr_cpp[iso_idx:iso_idx + 400]
    for forbidden in ("L1D_E0", "L3D_E0", "L11B_E0", "L3I_E0", "L12B_E0", "L15B_E0"):
        if forbidden in iso_block:
            raise SystemExit(f"FAIL: shared rail {forbidden} found in kFrontCamIsolatedRails!")
    if '"C11A_E0"' not in (ROOT / "package/BaldurHardware.h").read_text(encoding="utf-8"):
        raise SystemExit("FAIL: C11A_E0 missing from BaldurHardware.h")

    # Verify DP cadence lift & opt-in DSC invariants
    ext_inc = (ROOT / "package/BaldurGopDisplay/BaldurExtSwap.inc").read_text(encoding="utf-8")
    for needle in ("tb-zc-relbuf-split", "zc-early-reuse", "TbExtStage::CleanedZc", "tbExtFlushDeferredRelbuf"):
        if needle not in ext_inc:
            raise SystemExit(f"FAIL: missing {needle!r} in BaldurExtSwap.inc")
    scan_inc = (ROOT / "package/BaldurDpuDisplay/BaldurDpScanout.inc").read_text(encoding="utf-8")
    if "IODelay(15);" not in scan_inc or "unsigned mode = 1U; /* R159 (A2)" not in scan_inc:
        raise SystemExit("FAIL: BaldurDpScanout.inc missing A2 VSync/settlePolls fix")
    print("check-baldur-r159: static source invariants PASS")


def compile_and_run(cc: str, td: Path, name: str, src: str, extra_c: list[Path], inc: list[Path], no_san: bool) -> None:
    c_file = td / f"{name}.c"
    exe = td / name
    c_file.write_text(src, encoding="utf-8")
    cmd = [cc, "-std=c11", "-O1", "-g", "-Wall", "-Wextra", "-Werror"]
    if not no_san:
        cmd += ["-fsanitize=address,undefined", "-fno-omit-frame-pointer"]
    for d in inc:
        cmd += ["-I", str(d)]
    cmd += [str(c_file)] + [str(p) for p in extra_c] + ["-o", str(exe)]
    subprocess.run(cmd, check=True)
    subprocess.run([str(exe)], check=True)


def parse_vtpv_message(raw: bytes) -> tuple[bytes, int, bytes, int, dict[bytes, tuple[bytes, bytes]]]:
    assert len(raw) >= 48
    hsize, hmagic, mtype, flags = struct.unpack(">I4s4sI", raw[:16])
    assert hsize == 48 and hmagic == b"vtpv"
    uuid = raw[16:32]
    req_id = struct.unpack(">Q", raw[32:40])[0]
    params: dict[bytes, tuple[bytes, bytes]] = {}
    off = 48
    while off < len(raw):
        asize, atype = struct.unpack(">I4s", raw[off:off + 8])
        assert asize >= 16 and off + asize <= len(raw) and atype == b"para"
        key = raw[off + 8:off + 12]
        ptype = raw[off + 12:off + 16]
        val = raw[off + 16:off + asize]
        params[key] = (ptype, val)
        off += asize
    assert off == len(raw)
    return mtype, flags, uuid, req_id, params


def compile_and_run_vt_caps(cxx: str, td: Path, no_san: bool) -> None:
    cpp_file = td / "test_vt_caps.cpp"
    exe = td / "test_vt_caps"
    cpp_file.write_text(VT_CAPS_TEST_SRC, encoding="utf-8")
    cmd = [cxx, "-std=c++17", "-O1", "-g", "-Wall", "-Wextra", "-Werror"]
    if not no_san:
        cmd += ["-fsanitize=address,undefined", "-fno-omit-frame-pointer"]
    cmd += ["-I", str(ROOT / "package/BaldurVideo"), str(cpp_file), "-o", str(exe)]
    subprocess.run(cmd, check=True)
    out = subprocess.run([str(exe)], check=True, stdout=subprocess.PIPE).stdout

    expected_uuid = bytes([0x10, 0x21, 0x32, 0x43, 0x54, 0x65, 0x76, 0x87,
                           0x98, 0xa9, 0xba, 0xcb, 0xdc, 0xed, 0xfe, 0x0f])
    msgs = []
    pos = 0
    while pos < len(out):
        mlen = struct.unpack("<I", out[pos:pos + 4])[0]
        pos += 4
        msgs.append(out[pos:pos + mlen])
        pos += mlen
    assert len(msgs) == 3

    # 1. HEVC (hvc1)
    mtype, flags, uuid, req, params = parse_vtpv_message(msgs[0])
    assert mtype == b"dcap" and flags == 4 and uuid == expected_uuid and req == 0x1111222233334444
    assert b",err" not in params
    assert params[b",ver"][0] == b"=u32" and struct.unpack(">I", params[b",ver"][1])[0] == 6
    assert params[b",dca"][0] == b"=pls"
    hevc = plistlib.loads(params[b",dca"][1])
    assert hevc["VTSupportedProfiles"] == [1, 2]
    for pkey in ("1", "2"):
        ent = hevc["VTPerProfileSupport"][pkey]
        assert ent["VTIsHardwareAccelerated"] is True
        assert ent["VTMaxDecodeLevel"] == 153 and ent["VTMaxPlaybackLevel"] == 153

    # 2. VP9 (vp09)
    mtype, flags, uuid, req, params = parse_vtpv_message(msgs[1])
    assert mtype == b"dcap" and flags == 4 and req == 0x5555666677778888
    vp9 = plistlib.loads(params[b",dca"][1])
    assert vp9["VTSupportedProfiles"] == [0, 2]
    for pkey in ("0", "2"):
        ent = vp9["VTPerProfileSupport"][pkey]
        assert ent["VTIsHardwareAccelerated"] is True
        assert ent["VTMaxDecodeLevel"] == 51 and ent["VTMaxPlaybackLevel"] == 51

    # 3. AV1 (av01)
    mtype, flags, uuid, req, params = parse_vtpv_message(msgs[2])
    assert mtype == b"dcap" and flags == 4 and req == 0x9999aaaabbbbcccc
    av1 = plistlib.loads(params[b",dca"][1])
    assert av1["VTSupportedProfiles"] == [0]
    m0 = av1["VTPerProfileSupport"]["0"]
    assert m0["VTIsHardwareAccelerated"] is True
    assert m0["VTMaxDecodeLevel"] == 13 and m0["VTMaxPlaybackLevel"] == 13
    assert m0["VTChromaSubsampling"] == ["110"]
    assert m0["VTColorDepth"] == ["08", "10"]
    print("  [5/5] VideoToolbox dcap/,dca v6 bplist00 wire (HEVC/VP9/AV1) PASS")


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cc", default="clang")
    parser.add_argument("--cxx", default="clang++")
    parser.add_argument("--no-sanitizers", action="store_true")
    args = parser.parse_args()

    check_static_invariants()

    with tempfile.TemporaryDirectory(prefix="baldur-r159-check-") as td_s:
        td = Path(td_s)
        compile_and_run(
            args.cc, td, "test_fairplay", FAIRPLAY_TEST_SRC,
            [], [ROOT / "package/BaldurMacos27Services"], args.no_sanitizers,
        )
        compile_and_run(
            args.cc, td, "test_iris_phase1", IRIS_PHASE1_TEST_SRC,
            [
                ROOT / "package/BaldurVideo/BaldurIrisMmu.c",
                ROOT / "package/BaldurVideo/BaldurIrisBufVpu4x.c",
                ROOT / "package/BaldurVideo/BaldurIrisHfiGen2.c",
                ROOT / "package/BaldurVideo/BaldurIrisSession.c",
            ],
            [ROOT / "package/BaldurVideo", ROOT / "package"], args.no_sanitizers,
        )
        compile_and_run(
            args.cc, td, "test_cam_clock", CAM_CLOCK_TEST_SRC,
            [ROOT / "package/BaldurCamera/BaldurCamClock.c", ROOT / "package/BaldurCamera/QcomCamCci.c"],
            [ROOT / "package/BaldurCamera", ROOT / "package"], args.no_sanitizers,
        )
        compile_and_run(
            args.cc, td, "test_dp_dsc", DP_DSC_TEST_SRC,
            [], [ROOT / "package/BaldurUsbDp", ROOT / "package"], args.no_sanitizers,
        )
        compile_and_run_vt_caps(args.cxx, td, args.no_sanitizers)
    print("check-baldur-r159: ALL R159/R167 ASan+UBSan checks PASS")


if __name__ == "__main__":
    main()
