#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host ASan/UBSan test suite for R173 SM8850P Hexagon HTP v81 CDSP FastRPC, MMU, and FAT16 allowlist."""
from __future__ import annotations

import argparse
import shutil
import subprocess
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent

TEST_C = r'''
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "BaldurCdspProto.h"
#include "BaldurCdspMmu.h"
#include "BaldurUfsFat.h"
#include "QcomFastrpcListener.h"

struct fake_mmu_ctx {
    uint64_t next_pa;
    uint32_t allocs;
    uint32_t frees;
    uint32_t tlb_syncs;
    bool     fail_alloc;
    bool     fail_tlb;
};

static bool fake_alloc_pt(void *ctx, uint64_t **va_out, uint64_t *pa_out, void **hdl_out)
{
    struct fake_mmu_ctx *c = (struct fake_mmu_ctx *)ctx;
    if (c->fail_alloc) return false;
    void *p = NULL;
    if (posix_memalign(&p, 4096U, 4096U) != 0 || !p) return false;
    c->allocs++;
    c->next_pa += 4096ULL;
    *va_out = (uint64_t *)p;
    *pa_out = c->next_pa;
    *hdl_out = p;
    return true;
}

static void fake_free_pt(void *ctx, void *hdl)
{
    struct fake_mmu_ctx *c = (struct fake_mmu_ctx *)ctx;
    c->frees++;
    free(hdl);
}

static void fake_clean(void *ctx, const void *va, size_t bytes)
{
    (void)ctx; (void)va; (void)bytes;
}

static bool fake_tlb(void *ctx)
{
    struct fake_mmu_ctx *c = (struct fake_mmu_ctx *)ctx;
    c->tlb_syncs++;
    return !c->fail_tlb;
}

static void test_proto_and_wc(void)
{
    /* 1. DSP IOVA encoding: (cb_reg << 56) | iova32 */
    assert(baldur_cdsp_dsp_addr(1U, 0x10000000U) == 0x0100000010000000ULL);
    assert(baldur_cdsp_dsp_addr(6U, 0x10204000U) == 0x0600000010204000ULL);

    /* 2. Context token & low-4-bit PD mask match */
    uint64_t ctx = baldur_cdsp_make_ctx(42ULL, 1U, 0U);
    assert((ctx >> 16) == 42ULL);
    assert(((ctx >> 6) & 0x3FFULL) == 1ULL);
    assert((ctx & 0x3FULL) == 0ULL);
    assert(baldur_cdsp_ctx_matches(ctx | 2ULL, ctx));
    assert(!baldur_cdsp_ctx_matches(ctx + (1ULL << 16), ctx));

    /* 3. Response v1 (12B) & v2 (24B + early wakeup) parsing */
    uint8_t raw24[24];
    memset(raw24, 0, sizeof(raw24));
    for (int i = 0; i < 8; ++i) raw24[i] = (uint8_t)(ctx >> (8 * i));
    raw24[12] = 1U; /* rsp_flags = 1 */
    raw24[20] = 2U; /* version = 2 -> early wakeup */
    struct baldur_fastrpc_rsp rsp;
    assert(baldur_cdsp_parse_rsp(raw24, sizeof(raw24), &rsp) == 0);
    assert(rsp.ctx == ctx);
    assert(rsp.is_early_wakeup);
    raw24[12] = 2U;
    assert(!baldur_cdsp_parse_rsp(raw24, 24, &rsp) && rsp.is_early_wakeup);
    raw24[12] = 3U;
    assert(!baldur_cdsp_parse_rsp(raw24, 24, &rsp) && !rsp.is_early_wakeup);
    raw24[12] = 0U; /* final response */
    assert(baldur_cdsp_parse_rsp(raw24, sizeof(raw24), &rsp) == 0);
    assert(!rsp.is_early_wakeup);
    assert(baldur_cdsp_parse_rsp(raw24, 11U, &rsp) != 0);

    /* 4. Invoke plan: mixed inline + zero-copy DMA args, plain 32-bit rpra.pv vs SID<<56 pages.addr */
    assert(BALDUR_CDSP_SLOT_SIZE == 0x40000U);
    assert(BALDUR_CDSP_ARENA_IOVA_SIZE == 0x80000U);
    assert(BALDUR_CDSP_LISTENER_IOVA == 0x10040000U);
    uint8_t *arena = (uint8_t *)calloc(1U, BALDUR_CDSP_ARENA_IOVA_SIZE);
    assert(arena != NULL);
    memset(arena, 0xAA, 4096U); /* verify metadata page gets fully zeroed */

    uint32_t in_val = 0x12345678U;
    uint32_t out_val = 0U;
    struct baldur_cdsp_karg args[3];
    memset(args, 0, sizeof(args));
    args[0].ptr = &in_val;  args[0].len = 4U;   args[0].is_dma = false;
    args[1].len = 8192U;    args[1].is_dma = true;
    args[1].dma_iova = 0x10200000U; args[1].dma_span = 8192U;
    args[2].ptr = &out_val; args[2].len = 4U;   args[2].is_dma = false;

    const uint32_t sc = BALDUR_FRPC_SCALARS_MAKE(0U, 2U, 1U);
    struct baldur_cdsp_invoke_plan plan;
    assert(baldur_cdsp_prepare_invoke(arena, BALDUR_CDSP_ARENA_IOVA_BASE, BALDUR_CDSP_SLOT_SIZE,
                                      1U, 0U, 1001, 7ULL, BALDUR_FRPC_HDL_DSP_UTILS, sc,
                                      args, 3U, &plan) == 0);
    assert(plan.msg.pid == 1001);
    assert(plan.msg.addr == 0x0100000010000000ULL);
    assert(plan.msg.size == 4096ULL);

    const struct baldur_fastrpc_remote_buf *rpra = (const struct baldur_fastrpc_remote_buf *)arena;
    const struct baldur_fastrpc_invoke_buf *ibuf = (const struct baldur_fastrpc_invoke_buf *)(arena + 3U * 16U);
    const struct baldur_fastrpc_phy_page *pages  = (const struct baldur_fastrpc_phy_page *)(arena + 3U * 16U + 3U * 8U);

    /* Inline arg 0 */
    assert(rpra[0].pv == 0x10004000ULL);
    assert(pages[0].addr == 0x0100000010004000ULL);
    assert(ibuf[0].num == 1U && ibuf[0].pgidx == 0U);
    /* Zero-copy DMA arg 1 */
    assert(rpra[1].pv == 0x10200000ULL); /* plain 32-bit IOVA! */
    assert(pages[1].addr == 0x0100000010200000ULL);
    assert(pages[1].size == 8192ULL);
    /* Trailer zeroed */
    for (size_t i = 3U * 40U; i < 4096U; ++i) assert(arena[i] == 0U);

    /* Simulate DSP writing out_val into inline arg 2 */
    uint32_t fake_reply = 0xCAFEBABEU;
    memcpy(arena + plan.arg_arena_off[2], &fake_reply, 4U);
    baldur_cdsp_complete_invoke(arena, &plan, sc, args, 3U);
    assert(out_val == 0xCAFEBABEU);
    uint32_t cnt = 255U, attr[256] = {0};
    struct baldur_cdsp_karg info[] = {{&cnt, 4, false, 0, 0}, {attr+1, 1020, false, 0, 0}};
    assert(!baldur_cdsp_prepare_invoke(arena, 0x10000000, 0x40000, 1, 0, 1001, 8,
                                      2, 0x10100, info, 2, &plan));
    assert(sizeof(plan.msg) == 40 && plan.msg.pid == 0 && plan.msg.size == 4096);
    assert(rpra[1].len == 1020 && rpra[1].pv == 0x10005000);
    memcpy(arena + plan.arg_arena_off[1] + 20, &fake_reply, 4);
    baldur_cdsp_complete_invoke(arena, &plan, 0x10100, info, 2);
    assert(attr[0] == 0 && attr[6] == fake_reply);
    free(arena);

    /* 5. Carveout bounds & WC zero/copy */
    assert(baldur_cdsp_carveout_in_bounds(0x9B500000ULL, 0x01900000ULL, 0x9B500000ULL, 0x01900000ULL));
    assert(!baldur_cdsp_carveout_in_bounds(0x9B500000ULL, 0x01900001ULL, 0x9B500000ULL, 0x01900000ULL));
    assert(!baldur_cdsp_carveout_in_bounds(0x9CE80000ULL, 0x1000ULL, 0x9CE00000ULL, 0x80000ULL));
    uint8_t src[137], dst[137];
    for (size_t i = 0; i < sizeof(src); ++i) src[i] = (uint8_t)(i * 3U + 1U);
    memset(dst, 0xFF, sizeof(dst));
    baldur_cdsp_wc_copy(dst + 3, src + 1, 129U);
    assert(memcmp(dst + 3, src + 1, 129U) == 0);
    baldur_cdsp_wc_zero(dst + 3, 129U);
    for (size_t i = 3; i < 132; ++i) assert(dst[i] == 0U);
    assert(dst[2] == 0xFFU && dst[132] == 0xFFU);
}

static void test_mmu(void)
{
    uint64_t l1[512], l2_0[512];
    memset(l1, 0, sizeof(l1));
    memset(l2_0, 0, sizeof(l2_0));
    struct fake_mmu_ctx fctx = { 0x880000000ULL, 0U, 0U, 0U, false, false };
    struct baldur_cdsp_mmu_ops ops = { &fctx, fake_alloc_pt, fake_free_pt, fake_clean, fake_tlb };
    struct baldur_cdsp_mmu *mmu = (struct baldur_cdsp_mmu *)calloc(1U, sizeof(*mmu));
    assert(mmu != NULL);
    assert(baldur_cdsp_mmu_init(mmu, &ops, l1, l2_0));

    uint64_t frames[1024];
    for (uint32_t i = 0; i < 1024U; ++i) frames[i] = 0x900000000ULL + (uint64_t)i * 4096ULL;

    /* Map 4 MiB (1024 pages) -> crosses 2 L3 tables */
    uint32_t a = baldur_cdsp_mmu_map_pages(mmu, frames, 1024U);
    assert(a == BALDUR_CDSP_DYN_IOVA_BASE);
    /* Second small map (16 KiB) must leave a 4 KiB guard hole */
    uint32_t b = baldur_cdsp_mmu_map_input(mmu, frames, 4U);
    assert(b);
    const uint64_t ro = (1ULL << 7) | (3ULL << 53);
    const uint32_t slot = (b - BALDUR_CDSP_DYN_IOVA_BASE) / BALDUR_CDSP_MMU_L3_SPAN;
    assert((mmu->l3[slot].va[(b >> 12) & 511U] & ro) == ro);
    assert(!(mmu->l3[0].va[0] & ro));
    assert(b == a + 1024U * 4096U + 4096U);
    /* Third >=1 MiB map (256 pages) must be 1 MiB aligned for Hexagon QuRT */
    uint32_t m1 = baldur_cdsp_mmu_map_pages(mmu, frames, 256U);
    assert(m1 != 0U && (m1 & 0xFFFFFU) == 0U && m1 >= b + 4U * 4096U + 4096U);
    assert(baldur_cdsp_mmu_unmap(mmu, m1));
    assert(mmu->active_maps == 2U && mmu->active_pages == 1028U);

    /* Unmap first and confirm reuse + L3 cleanup */
    assert(baldur_cdsp_mmu_unmap(mmu, a));
    uint32_t c = baldur_cdsp_mmu_map_pages(mmu, frames, 16U);
    assert(c == BALDUR_CDSP_DYN_IOVA_BASE);

    /* OOM rollback must leave counts intact */
    fctx.fail_alloc = true;
    assert(baldur_cdsp_mmu_map_pages(mmu, frames, 600U) == 0U);
    fctx.fail_alloc = false;

    baldur_cdsp_mmu_teardown(mmu);
    assert(mmu->active_maps == 0U && mmu->active_pages == 0U);
    assert(fctx.allocs == fctx.frees);
    /* A timed-out TLBSYNC must pin the L3 pages and prevent immediate reuse. */
    const uint32_t parked = baldur_cdsp_mmu_map_pages(mmu, frames, 1024U);
    assert(parked && mmu->active_maps == 1);
    const uint32_t freed = fctx.frees;
    fctx.fail_tlb = true;
    assert(!baldur_cdsp_mmu_unmap(mmu, parked));
    assert(mmu->sync_failed && fctx.frees == freed && mmu->active_maps == 1);
    assert(!baldur_cdsp_mmu_map_pages(mmu, frames, 4U));
    baldur_cdsp_mmu_teardown(mmu);
    assert(fctx.frees == freed);
    /* The fake hardware is gone. Dispose of the mock allocations only. */
    for (unsigned i = 0; i < BALDUR_CDSP_MMU_MAX_L3; ++i)
        free(mmu->l3[i].handle);
    free(mmu);
}

static void test_fat_allowlist(void)
{
    assert(wuji_fat16_path_allowed("image/cdsp.mdt"));
    assert(wuji_fat16_path_allowed("image/cdsp_dtb.mdt"));
    assert(wuji_fat16_path_allowed("image/cdspr.jsn"));
    assert(wuji_fat16_path_allowed("image/cdsp.b00"));
    assert(wuji_fat16_path_allowed("image/cdsp.b42"));
    assert(wuji_fat16_path_allowed("image/cdsp_dtb.b00"));
    assert(wuji_fat16_path_allowed("image/cdsp_dtb.b09"));
    assert(!wuji_fat16_path_allowed("image/cdsp_dtb.b10"));
    assert(!wuji_fat16_path_allowed("image/cdsp.b0a"));
    assert(!wuji_fat16_path_allowed("../image/cdsp.mdt"));
    assert(wuji_fat16_path_allowed("image/adsp.mdt"));
}

static uint8_t fake_skel_bytes[8] = { 0x7f, 'E', 'L', 'F', 1, 1, 1, 0 };

static int fake_read_file(void *ctx, const char *path, uint8_t **out_buf, uint32_t *out_len)
{
    (void)ctx;
    if (strcmp(path, "libbaldur_htp_skel.so") == 0) {
        *out_buf = fake_skel_bytes;
        *out_len = sizeof(fake_skel_bytes);
        return 0;
    }
    return -1;
}

static void test_listener(void)
{
    uint8_t *heap = (uint8_t *)calloc(1U, FLIS_HEAP_MIN_BYTES);
    assert(heap != NULL);
    QcomFastrpcListener flis;
    qcom_flis_init(&flis, fake_read_file, NULL, NULL, NULL, NULL, NULL);

    /* Open apps_std via reverse remotectl */
    uint8_t *in = heap + FLIS_IN_OFF;
    uint32_t cur = 0U;
    qcom_flis_w32(in + cur, 8U); cur += 4U; cur = (cur + 7U) & ~7U;
    qcom_flis_w32(in + cur, 9U); qcom_flis_w32(in + cur + 4U, 64U); cur += 8U;
    qcom_flis_w32(in + cur, 9U); cur += 4U; cur = (cur + 7U) & ~7U;
    memcpy(in + cur, "apps_std", 9U); cur += 9U;
    qcom_flis_w32(in + cur, 8U); cur += 4U;
    qcom_flis_w32(in + cur, 64U); cur += 4U;

    uint32_t prev_len = 0U;
    int32_t rc = qcom_flis_dispatch(&flis, heap, FLIS_H_REMOTECTL, 0x00020200U, cur, &prev_len);
    assert(rc == FLIS_AEE_SUCCESS && prev_len > 16U);
    assert(qcom_flis_r32(heap + FLIS_PREV_OFF + 8U) == FLIS_H_APPS_STD);

    /* Read-only guard: reject fwrite (mid=5) */
    rc = qcom_flis_dispatch(&flis, heap, FLIS_H_APPS_STD, 0x05000000U, 0U, &prev_len);
    assert(rc == FLIS_AEE_EUNSUP);

    /* Read-only guard: reject fopen mode "wb" */
    uint32_t fd = 0U;
    assert(qcom_flis_open_file(&flis, "libbaldur_htp_skel.so", "wb", &fd) == FLIS_AEE_EFILE);
    assert(qcom_flis_open_file(&flis, "libbaldur_htp_skel.so", "rb", &fd) == FLIS_AEE_SUCCESS && fd == 1U);

    qcom_flis_shutdown(&flis);
    free(heap);
}

int main(void)
{
    test_proto_and_wc();
    test_mmu();
    test_fat_allowlist();
    test_listener();
    printf("PASS R173 CDSP Proto + MMU + Listener + FAT16 allowlist\n");
    return 0;
}
'''


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("--sanitize", action="store_true")
    args = ap.parse_args()

    cc = shutil.which("clang") or shutil.which("cc") or shutil.which("gcc")
    if not cc:
        raise SystemExit("No C compiler found")

    with tempfile.TemporaryDirectory() as td:
        td_path = Path(td)
        harness = td_path / "test_cdsp.c"
        harness.write_text(TEST_C, encoding="utf-8")
        exe = td_path / "test_cdsp"
        cmd = [
            cc, "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
            f"-I{ROOT / 'package/BaldurCdsp'}",
            f"-I{ROOT / 'package/BaldurPlatformIpc'}",
            str(harness),
            str(ROOT / "package/BaldurCdsp/BaldurCdspProto.c"),
            str(ROOT / "package/BaldurCdsp/BaldurCdspMmu.c"),
            str(ROOT / "package/BaldurPlatformIpc/BaldurUfsFat.c"),
            "-o", str(exe),
        ]
        if args.sanitize:
            cmd.extend(["-fsanitize=address,undefined", "-fno-omit-frame-pointer"])
        subprocess.run(cmd, check=True)
        res = subprocess.run([str(exe)], check=True, text=True, capture_output=True)
        print(res.stdout.strip())


if __name__ == "__main__":
    main()
