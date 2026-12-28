#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host ASan/UBSan unit tests for SPMI v8 Observer, SMEM Item 403 PON decoder & VRM rail blocklist."""

import argparse
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile


IOKIT_LOCKS_H = r'''
#pragma once
struct IOLock { int held; };
inline IOLock *IOLockAlloc(void) { return new IOLock{0}; }
inline void IOLockFree(IOLock *l) { delete l; }
inline void IOLockLock(IOLock *l) { if (l) l->held = 1; }
inline bool IOLockTryLock(IOLock *l) { if (!l || l->held) return false; l->held = 1; return true; }
inline void IOLockUnlock(IOLock *l) { if (l) l->held = 0; }
'''

IOKIT_LIB_H = r'''
#pragma once
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
inline void IODelay(unsigned) {}
inline void IOSleep(unsigned) {}
inline void *IOMallocData(size_t sz) { return calloc(1, sz ? sz : 1); }
inline void IOFreeData(void *p, size_t) { free(p); }
'''

IOKIT_DEVMEM_H = r'''
#pragma once
#include <stdint.h>
enum {
    kIODirectionIn = 1,
    kIOMapAnywhere = 1,
    kIOMapInhibitCache = 2,
    kIOMapWriteCombineCache = 4,
};
uint8_t *host_lookup_pa(uint64_t pa, uint64_t len);

class IOMemoryMap {
    uint8_t *va_;
    uint64_t len_;
public:
    IOMemoryMap(uint8_t *v, uint64_t l) : va_(v), len_(l) {}
    uintptr_t getVirtualAddress() const { return reinterpret_cast<uintptr_t>(va_); }
    uint64_t getLength() const { return len_; }
    void release() { delete this; }
};

class IOMemoryDescriptor {
protected:
    uint64_t pa_;
    uint64_t len_;
public:
    IOMemoryDescriptor(uint64_t pa, uint64_t len) : pa_(pa), len_(len) {}
    virtual ~IOMemoryDescriptor() = default;
    static IOMemoryDescriptor *withPhysicalAddress(uint64_t pa, uint64_t len, int) {
        uint8_t *p = host_lookup_pa(pa, len);
        return p ? new IOMemoryDescriptor(pa, len) : nullptr;
    }
    IOMemoryMap *map(unsigned) {
        uint8_t *p = host_lookup_pa(pa_, len_);
        return p ? new IOMemoryMap(p, len_) : nullptr;
    }
    void release() { delete this; }
};

class IODeviceMemory : public IOMemoryDescriptor {
public:
    using IOMemoryDescriptor::IOMemoryDescriptor;
    static IODeviceMemory *withRange(uint64_t pa, uint64_t len) {
        uint8_t *p = host_lookup_pa(pa, len);
        return p ? new IODeviceMemory(pa, len) : nullptr;
    }
};
'''

PEXPERT_H = r'''
#pragma once
#include <stdbool.h>
#include <stddef.h>
bool host_parse_boot_argn(const char *name, void *val, size_t sz);
#define PE_parse_boot_argn(n, v, s) host_parse_boot_argn((n), (v), (s))
'''

HOST_HARNESS_CPP = r'''
#include <assert.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <algorithm>
#include <map>
#include <string>
#include <vector>

#ifndef __APPLE__
static size_t host_strlcpy(char *dst, const char *src, size_t cap) {
    size_t slen = strlen(src);
    if (cap) {
        size_t n = slen >= cap ? cap - 1 : slen;
        memcpy(dst, src, n);
        dst[n] = '\0';
    }
    return slen;
}
#define strlcpy host_strlcpy
#endif

#include "BaldurHardware.h"
#include "BaldurGccArbiter.h"
#include "BaldurGeniI2c.h"
#include "BaldurPlatformIpc.h"
#include "BaldurArmCpu/BaldurGunyahProbe.h"
#include "BaldurQcomRpmh.h"
#include "BaldurSleepStats.h"
#include "BaldurQcomSmem.h"
#include "BaldurUfsFat.h"

struct MmioRegion {
    uint64_t pa;
    std::vector<uint8_t> buf;
};
static std::vector<MmioRegion *> g_regions;
static uint32_t g_pon_log_arg = 1U;
static int g_spmi_fault_mode = 0; /* 0=ok, 1=bus_err(0xE), 2=timeout(0) */
static std::map<uint32_t, uint8_t> g_pmic_regs; /* key = (apid << 8) | reg */

struct RscCmdRecord {
    uint32_t msg_id, addr, data;
};
static std::vector<RscCmdRecord> g_rsc_cmds;

uint8_t *host_lookup_pa(uint64_t pa, uint64_t len) {
    for (MmioRegion *r : g_regions) {
        if (r->pa == pa && r->buf.size() >= len) return r->buf.data();
    }
    return nullptr;
}

bool host_parse_boot_argn(const char *name, void *val, size_t sz) {
    if (strcmp(name, "baldur-pon-log") == 0 && sz == sizeof(uint32_t)) {
        memcpy(val, &g_pon_log_arg, sizeof(uint32_t));
        return true;
    }
    return false;
}

static MmioRegion *find_region_by_ptr(volatile uint8_t *base, uint32_t off, uint64_t *rel_out) {
    const uintptr_t p = reinterpret_cast<uintptr_t>(const_cast<uint8_t *>(base)) + off;
    for (MmioRegion *r : g_regions) {
        const uintptr_t lo = reinterpret_cast<uintptr_t>(r->buf.data());
        const uintptr_t hi = lo + r->buf.size();
        if (p >= lo && p + 4U <= hi) {
            *rel_out = p - lo;
            return r;
        }
    }
    assert(false && "MMIO access outside mapped region");
    return nullptr;
}

static uint32_t host_mmio_rd32(volatile uint8_t *b, uint32_t off) {
    uint64_t rel = 0;
    MmioRegion *r = find_region_by_ptr(b, off, &rel);
    uint32_t v = 0;
    memcpy(&v, r->buf.data() + rel, 4U);
    return v;
}

static void host_mmio_wr32(volatile uint8_t *b, uint32_t off, uint32_t v) {
    uint64_t rel = 0;
    MmioRegion *r = find_region_by_ptr(b, off, &rel);
    memcpy(r->buf.data() + rel, &v, 4U);

    if (r->pa == BALDUR_SPMI_OBSRVR_PA || r->pa == BALDUR_SPMI_CHNLS_PA) {
        uint8_t *core = host_lookup_pa(BALDUR_SPMI_CORE_PA, 16);
        uint32_t ver = 0;
        if (core) memcpy(&ver, core, 4U);
        const bool is_v8 = ver >= 0x80000000U;
        const uint32_t stride = (r->pa == BALDUR_SPMI_OBSRVR_PA)
                                ? (is_v8 ? 0x20U : 0x1000U)
                                : (is_v8 ? 0x200U : 0x1000U);
        const uint32_t apid = (uint32_t)(rel / stride);
        const uint32_t reg_in_ch = (uint32_t)(rel % stride);
        if (reg_in_ch == 0x00U) {
            const uint32_t op = (v >> 27) & 0x1FU;
            const uint8_t target_reg = (uint8_t)((v >> 4) & 0xFFU);
            const uint32_t st = (g_spmi_fault_mode == 2) ? 0U :
                                (g_spmi_fault_mode == 1) ? 0x3U : 0x1U;
            memcpy(r->buf.data() + (size_t)apid * stride + 0x08U, &st, 4U);
            if (op == 1U && g_spmi_fault_mode == 0) {
                const auto it = g_pmic_regs.find((apid << 8) | target_reg);
                const uint32_t data = (it != g_pmic_regs.end()) ? it->second : 0U;
                memcpy(r->buf.data() + (size_t)apid * stride + 0x18U, &data, 4U);
            } else if (op == 0U && g_spmi_fault_mode == 0) {
                uint32_t wdata = 0;
                memcpy(&wdata, r->buf.data() + (size_t)apid * stride + 0x10U, 4U);
                g_pmic_regs[(apid << 8) | target_reg] = (uint8_t)(wdata & 0xFFU);
            }
        }
    } else if (r->pa == BALDUR_APPS_RSC_DRV2_PA) {
        const uint32_t tcs = BALDUR_APPS_RSC_TCS_OFF;
        if (rel == tcs + 0x24U && v == 0x01010000U) {
            uint32_t en_mask = 0;
            memcpy(&en_mask, r->buf.data() + tcs + 0x2CU, 4U);
            for (uint32_t c = 0; c < 4U; ++c) {
                if (!(en_mask & (1U << c))) continue;
                uint32_t mid = 0, addr = 0, dat = 0;
                memcpy(&mid,  r->buf.data() + tcs + 0x34U + c * 0x18U, 4U);
                memcpy(&addr, r->buf.data() + tcs + 0x38U + c * 0x18U, 4U);
                memcpy(&dat,  r->buf.data() + tcs + 0x3CU + c * 0x18U, 4U);
                g_rsc_cmds.push_back({mid, addr, dat});
                const uint32_t done_stat = 0x00010100U;
                memcpy(r->buf.data() + tcs + 0x40U + c * 0x18U, &done_stat, 4U);
            }
            const uint32_t idle = 1U;
            memcpy(r->buf.data() + tcs + 0x28U, &idle, 4U);
        }
    }
}

/* Unused subsystem link stubs */
extern "C" {
__attribute__((weak)) int native_ufs_part_find(const char *, uint32_t *, uint64_t *, uint64_t *) { return -1; }
__attribute__((weak)) int native_ufs_part_find_ab(const char *, uint32_t *, uint64_t *, uint64_t *) { return 0; }
__attribute__((weak)) char native_ufs_active_slot_suffix(void) { return 'a'; }
__attribute__((weak)) int native_ufs_part_read(uint32_t, uint64_t, uint32_t, void *) { return 0; }
void baldur_cpufreq_schedule_start(void) {}
void baldur_c4_prepare(void) {}
void baldur_memlat_schedule_start(void) {}
int qcom_cmd_db_find(const uint8_t *, size_t, const char *, QcomRpmhResource *) { return QcomRpmhMissing; }
int qcom_rpmh_level_index(const QcomRpmhResource *, uint32_t, uint32_t *) { return QcomRpmhNoLevel; }
int baldur_gcc_52008_mmio_rmw(volatile uint32_t *, uint32_t, uint32_t, uint32_t, uint32_t *, uint32_t *) { return 0; }
int baldur_gcc_52010_mmio_rmw(volatile uint32_t *, uint32_t, uint32_t, uint32_t, uint32_t *, uint32_t *) { return 0; }
int wuji_geni_i2c_read_info(struct wuji_geni_i2c *) { return 0; }
int wuji_geni_i2c_init(struct wuji_geni_i2c *) { return 0; }
int wuji_geni_i2c_probe_addr(struct wuji_geni_i2c *, uint8_t) { return 0; }
int wuji_geni_i2c_write(struct wuji_geni_i2c *, uint8_t, const uint8_t *, size_t) { return 0; }
int wuji_geni_i2c_read(struct wuji_geni_i2c *, uint8_t, uint8_t *, size_t) { return 0; }
int wuji_geni_i2c_write_read(struct wuji_geni_i2c *, uint8_t, const uint8_t *, size_t, uint8_t *, size_t) { return 0; }
int wuji_fat16_mount(struct wuji_fat16_vol *, wuji_block_read_fn, void *, uint32_t, uint64_t, uint64_t) { return -1; }
int wuji_fat16_read_file(struct wuji_fat16_vol *, const char *, void *, size_t, size_t *) { return -1; }
bool wuji_wifi_fw_map_name(const char *, char *, size_t) { return false; }
bool wuji_fat_map_qca_bt_fw(const char *, char *, size_t) { return false; }
int wuji_fat_bt_read_file(struct wuji_fat16_vol *, const char *, void *, size_t, size_t *) { return -1; }
}

#include "baldur_power_mgr_instrumented.inc"

/* Reference SM8850P / PMK8850 PON Gen3 + XBL SMEM Item 403 classifier verifying
 * warm/hard/WDOG/UVLO/PS_HOLD decoding across valid & malformed records. */
enum PonReasonMask : uint32_t {
    PON_RSN_INVALID  = 0U,
    PON_RSN_KPDPWR   = 1U << 0,
    PON_RSN_PS_HOLD  = 1U << 1,
    PON_RSN_WARM     = 1U << 2,
    PON_RSN_HARD     = 1U << 3,
    PON_RSN_WDOG     = 1U << 4,
    PON_RSN_UVLO     = 1U << 5,
    PON_RSN_OVERTEMP = 1U << 6,
};

/* XBL SMEM Item 403 64-bit layout on Kaanapali/PMK8850:
 *   lo[15:0]  = signature / version (0x504F = "OP"/"PO" or 0x0001..0x0003)
 *   lo[23:16] = pon_on_reason (bit7=KPDPWR, bit5=USB_CHG, bit1=HARD_RESET, bit0=SMPL)
 *   lo[31:24] = warm_reset_reason1 (bit7=KPDPWR, bit6=RESIN, bit2=PMIC_WDOG, bit1=PS_HOLD, bit0=SOFT)
 *   hi[7:0]   = fault_reason1 (bit7=AVDD_RB, bit6=UVLO, bit5=OVLO, bit2=GP_FAULT0)
 *   hi[15:8]  = fault_reason2 (bit7=OTST3, bit3=PBS_WDOG)
 *   hi[23:16] = s3_reset_reason (bit7=KPDPWR_AND_RESIN, bit6=PBS_NACK, bit4=WDOG_BITE)
 *   hi[31:24] = poff_reason1 (bit7=KPDPWR, bit1=PS_HOLD) */
static uint32_t decode_smem403_reason(uint32_t lo, uint32_t hi, uint32_t sz) {
    if (sz < 8U) return PON_RSN_INVALID;
    const uint16_t magic = (uint16_t)(lo & 0xFFFFU);
    if (magic != 0x504FU && (magic == 0U || magic > 3U)) return PON_RSN_INVALID;
    const uint8_t on_rsn   = (uint8_t)((lo >> 16) & 0xFFU);
    const uint8_t warm_rsn = (uint8_t)((lo >> 24) & 0xFFU);
    const uint8_t fault1   = (uint8_t)(hi & 0xFFU);
    const uint8_t fault2   = (uint8_t)((hi >> 8) & 0xFFU);
    const uint8_t s3_rsn   = (uint8_t)((hi >> 16) & 0xFFU);
    const uint8_t poff_rsn = (uint8_t)((hi >> 24) & 0xFFU);
    uint32_t mask = 0U;
    if (on_rsn & 0x80U) mask |= PON_RSN_KPDPWR;
    if (warm_rsn != 0U) mask |= PON_RSN_WARM;
    if ((on_rsn & 0x02U) || (s3_rsn & 0x80U) || (!warm_rsn && (poff_rsn & 0x02U)))
        mask |= PON_RSN_HARD;
    if ((warm_rsn & 0x02U) || (poff_rsn & 0x02U)) mask |= PON_RSN_PS_HOLD;
    if ((warm_rsn & 0x04U) || (fault2 & 0x08U) || (s3_rsn & 0x10U)) mask |= PON_RSN_WDOG;
    if (fault1 & 0x40U) mask |= PON_RSN_UVLO;
    if (fault2 & 0x80U) mask |= PON_RSN_OVERTEMP;
    return mask;
}

static void put32(std::vector<uint8_t> &b, size_t off, uint32_t v) {
    assert(off + 4U <= b.size());
    memcpy(b.data() + off, &v, 4U);
}
static void put16(std::vector<uint8_t> &b, size_t off, uint16_t v) {
    assert(off + 2U <= b.size());
    memcpy(b.data() + off, &v, 2U);
}

static void build_global_smem(std::vector<uint8_t> &smem, uint32_t toc_magic, uint32_t prt_magic,
                              uint16_t canary, uint16_t item_id, uint32_t payload_sz,
                              const uint8_t *payload, uint32_t raw_size_override = 0) {
    std::fill(smem.begin(), smem.end(), 0);
    const uint32_t total = (uint32_t)smem.size();
    const uint32_t pt_off = total - 4096U;
    put32(smem, pt_off + 0U, toc_magic);
    put32(smem, pt_off + 4U, 1U);
    put32(smem, pt_off + 8U, 1U); /* 1 entry */
    const uint32_t part_off = 0x1000U;
    const uint32_t part_sz  = 0x4000U;
    put32(smem, pt_off + 32U, part_off);
    put32(smem, pt_off + 36U, part_sz);
    put16(smem, pt_off + 44U, QCOM_SMEM_HOST_GLOBAL);
    put16(smem, pt_off + 46U, QCOM_SMEM_HOST_GLOBAL);
    put32(smem, pt_off + 48U, 32U);

    put32(smem, part_off + 0U, prt_magic);
    put16(smem, part_off + 4U, QCOM_SMEM_HOST_GLOBAL);
    put16(smem, part_off + 6U, QCOM_SMEM_HOST_GLOBAL);
    put32(smem, part_off + 8U, part_sz);
    const uint32_t padded = (payload_sz + 7U) & ~7U;
    put32(smem, part_off + 12U, 32U + 16U + padded); /* offset_free_uncached */
    put32(smem, part_off + 16U, part_sz);            /* offset_free_cached */

    const uint32_t hdr = part_off + 32U;
    put16(smem, hdr + 0U, canary);
    put16(smem, hdr + 2U, item_id);
    put32(smem, hdr + 4U, padded);
    put32(smem, hdr + 8U, raw_size_override ? raw_size_override : (padded - payload_sz));
    if (payload && payload_sz && hdr + 16U + payload_sz <= smem.size()) {
        memcpy(smem.data() + hdr + 16U, payload, payload_sz);
    }
}

static void reset_spmi_cache(void) {
    unmapWin(gSpmiObsWin);
    for (unsigned i = 0; i < 8U; ++i) gSpmiApidCacheVal[i] = -1;
    gBootResetLogged = 0U;
    memset(gBootResetReason, 0, sizeof(gBootResetReason));
    g_spmi_fault_mode = 0;
}

static void test_spmi_v8_observer_and_bounds(MmioRegion &core, MmioRegion &cmap,
                                             MmioRegion &own0, MmioRegion &own1) {
    reset_spmi_cache();
    g_pmic_regs.clear();

    /* Configure SPMI v8: version 0x80020000, bus0_cnt = 64, bus1_cnt = 32 */
    put32(core.buf, 0x00U, 0x80020000U);
    put32(core.buf, 0x04U, 64U);
    put32(core.buf, 0x08U, 32U);

    /* APID 5 -> bus0 PPID 0x008 (PON_PBS), owned by EE2 (AOP/PBS, NOT EE0!)
     * APID 9 -> bus0 PPID 0x013 (PON_HLOS), owned by EE1
     * APID 12 -> bus0 PPID 0x071 (SDAM2), owned by EE0
     * APID 70 -> bus1 PPID 0x198C (13-bit v8 PPID!), owned by EE0 */
    put32(cmap.buf, 5U * 4U,  0x80000008U); put32(own0.buf, 5U * 4U,  2U);
    put32(cmap.buf, 9U * 4U,  0x80000013U); put32(own0.buf, 9U * 4U,  1U);
    put32(cmap.buf, 12U * 4U, 0x80000071U); put32(own0.buf, 12U * 4U, 0U);
    put32(cmap.buf, 70U * 4U, 0x8000198CU); put32(own1.buf, (70U - 64U) * 4U, 0U);

    g_pmic_regs[(5U << 8) | 0x04U] = 0x01U;
    g_pmic_regs[(70U << 8) | 0x10U] = 0xA7U;

    /* Invalid arguments */
    uint8_t val = 0;
    assert(baldur_spmi_read8(0U, 0x008U, 0x04U, nullptr) == -EINVAL);
    assert(baldur_spmi_read8(2U, 0x008U, 0x04U, &val) == -EINVAL);
    assert(baldur_spmi_read8(0U, 0x2000U, 0x04U, &val) == -EINVAL);
    assert(baldur_spmi_read8(0U, 0x999U, 0x04U, &val) == -ENOENT);

    /* Non-EE0 PON_PBS channel MUST succeed via read-only v8 Observer, but fail write with -EACCES! */
    assert(baldur_spmi_read8(0U, 0x008U, 0x04U, &val) == 0 && val == 0x01U);
    assert(baldur_spmi_write8(0U, 0x008U, 0x04U, 0x55U) == -EACCES);

    /* Bus 1 13-bit v8 PPID (0x198C) lookup + EE0 write + Observer read */
    assert(baldur_spmi_read8(1U, 0x198CU, 0x10U, &val) == 0 && val == 0xA7U);
    assert(baldur_spmi_write8(1U, 0x198CU, 0x10U, 0x5CU) == 0);
    assert(baldur_spmi_read8(1U, 0x198CU, 0x10U, &val) == 0 && val == 0x5CU);

    /* SPMI fault bits (0xE -> -EIO) and timeout (-> -ETIMEDOUT) */
    g_spmi_fault_mode = 1;
    assert(baldur_spmi_read8(0U, 0x008U, 0x04U, &val) == -EIO);
    g_spmi_fault_mode = 2;
    assert(baldur_spmi_read8(0U, 0x008U, 0x04U, &val) == -ETIMEDOUT);
    g_spmi_fault_mode = 0;

    /* Out-of-range Observer APID check in legacy 0x1000 stride mode (4096 * 0x1000 >= 0x400000) */
    reset_spmi_cache();
    put32(core.buf, 0x00U, 0x02000000U); /* pre-v8 => 512 channels, stride 0x1000 */
    gSpmiObsIsV8 = false;
    gSpmiApidCacheBus[0] = 0U;
    gSpmiApidCachePpid[0] = 0x123U;
    gSpmiApidCacheVal[0] = 4096; /* 4096 * 0x1000 + 0x20 > 0x400000 */
    assert(baldur_spmi_read8(0U, 0x123U, 0x04U, &val) == -ERANGE);
    put32(core.buf, 0x00U, 0x80020000U);
}

static void test_smem_403_bounds_and_reset_reasons(MmioRegion &smem_reg) {
    {
        std::vector<uint8_t> mem(32768, 0);
        const uint8_t record[32] = {0, 0, 0, 0, 9};
        QcomSmem sm = {mem.data(), (uint32_t)mem.size()};
        uint32_t off = 0;
        build_global_smem(mem, 0x434F5424U, 0x54525024U, 0xA5A5U, 631U, 32U, record);
        assert(!baldur_sleep_item(sm, QCOM_SMEM_HOST_GLOBAL, 631, off));
        assert(qcom_smem_read32(&sm, off+4) == 9);
        assert(baldur_sleep_item(sm, 5, 631, off) == QcomSmemNoPartition);
        assert(baldur_sleep_item(sm, QCOM_SMEM_HOST_GLOBAL, 607, off) == QcomSmemMissing);
        build_global_smem(mem, 0x434F5424U, 0x54525024U, 0xA5A5U, 631U, 24U, record);
        assert(baldur_sleep_item(sm, QCOM_SMEM_HOST_GLOBAL, 631, off) == QcomSmemCorrupt);
        /* No transition across the window, then exit and re-entry. */
        BaldurSleepSample a = {{1, 4, 90, 80, 50}, 100, 0};
        BaldurSleepSample b = {a.record, 220, 0};
        uint64_t ticks = 0;
        assert(baldur_sleep_diff(a, b, ticks) && ticks == 120);
        b.record = {1, 4, 90, 130, 90};
        assert(baldur_sleep_diff(a, b, ticks) && ticks == 30);
        b.record = {1, 5, 200, 130, 90};
        assert(baldur_sleep_diff(a, b, ticks) && ticks == 50);
        a.record = {1, 4, 40, 90, 50};
        b.record = a.record;
        assert(baldur_sleep_diff(a, b, ticks) && !ticks);
        b.record = {1, 5, 200, 90, 50};
        assert(baldur_sleep_diff(a, b, ticks) && ticks == 20);
        b.record.entry = 221;
        assert(!baldur_sleep_diff(a, b, ticks));
        b.record = {1, 1, 0, 0, 0};
        assert(!baldur_sleep_diff(a, b, ticks));
        b.record = {1, 5, 200, 0, UINT64_MAX};
        assert(!baldur_sleep_diff(a, b, ticks));
        b.record = {1, 5, 190, 188, 169};
        assert(!baldur_sleep_diff(a, b, ticks));
        b.record = a.record;
        b.rc = -1;
        assert(!baldur_sleep_diff(a, b, ticks));
        BaldurSleepCycle cycle = {};
        assert(!cycle.transition(false));
        assert(cycle.transition(true) && !cycle.transition(true));
        assert(cycle.transition(false) && !cycle.transition(false));
        assert(cycle.transition(true) && cycle.transition(false));
        assert(baldur_sleep_stage_us(100, 19300, 19200000) == 1000);
        assert(baldur_sleep_stage_us(100, 100, 19200000) == 0);
        assert(baldur_sleep_stage_us(100, 99, 19200000) == 0);
        assert(baldur_sleep_stage_us(0, 100, 19200000) == 0);
        assert(baldur_sleep_stage_us(100, UINT64_MAX, 19200000) == 0);
        assert(baldur_sleep_stage_us(100, 200, 0) == 0);
        /* Boot-held power, unrelated RESIN, sticky latch and lost samples. */
        BaldurPonPoll key = {true, false};
        assert(key.sample(true, 0x80, true, 0x80) == 0 && key.held);
        assert(key.sample(true, 0, true, 0x80) == 0 && !key.held && !key.armed);
        assert(key.sample(true, 0, false, 0) == 0 && !key.armed);
        assert(key.sample(true, 0x40, true, 0x40) == 0 && key.armed);
        assert(key.sample(false, 0, false, 0x80) == 0);
        assert(key.sample(true, 0x10, true, 0x80) == 3);
        key = {true, false};
        assert(key.sample(true, 0x10, true, 0x80) == 0);
        assert(key.sample(true, 0x90, false, 0) == 1);
        const uint32_t cfg = (8U << 12) | (24U << 27);
        assert(baldur_rsc_commands(0x40500, cfg) == 24);
        assert(!baldur_rsc_commands(0x20000, cfg) && !baldur_rsc_commands(0, cfg));
        assert(!baldur_rsc_commands(0x40500, cfg - (2U << 12)));
        assert(!baldur_rsc_commands(0x40500, cfg + (1U << 27)));
        assert(!baldur_vote_offset(0, 10) && !baldur_vote_offset(0xa1157a75U, 0));
        assert(!baldur_vote_offset(0xa1157a75U, 21));
        for (uint32_t i = 1; i <= kBaldurDdrRows; i++) {
            assert(baldur_vote_offset(0xa1157a75U, i) == 0xc0 + 16*i);
            assert(0xc0 + i*16 + kBaldurDdrWords*4 <= 0x400);
        }
        assert(baldur_vote_offset(0xa1157a75U, 20) == 0x200);
    }
    /* 1. Tight ASan heap buffer tests on qcom_smem_partition / qcom_smem_find directly */
    {
        std::vector<uint8_t> tight(32768, 0);
        const uint8_t payload[8] = {0x4F, 0x50, 0x80, 0x02, 0x00, 0x00, 0x00, 0x02};
        build_global_smem(tight, 0x434F5424U, 0x54525024U, 0xA5A5U, 403U, 8U, payload);
        QcomSmem qs = { tight.data(), (uint32_t)tight.size() };
        QcomSmemPartition part = {};
        uint32_t off = 0, sz = 0;
        assert(qcom_smem_partition(&qs, QCOM_SMEM_HOST_GLOBAL, QCOM_SMEM_HOST_GLOBAL, &part) == QcomSmemOk);
        assert(qcom_smem_find(&qs, &part, 403U, &off, &sz) == QcomSmemOk && sz == 8U);

        /* Bad $TOC magic -> QcomSmemNoTable */
        build_global_smem(tight, 0xDEADBEEFU, 0x54525024U, 0xA5A5U, 403U, 8U, payload);
        assert(qcom_smem_partition(&qs, QCOM_SMEM_HOST_GLOBAL, QCOM_SMEM_HOST_GLOBAL, &part) == QcomSmemNoTable);

        /* Bad $PRT magic -> QcomSmemBadPartition */
        build_global_smem(tight, 0x434F5424U, 0xBAD00000U, 0xA5A5U, 403U, 8U, payload);
        assert(qcom_smem_partition(&qs, QCOM_SMEM_HOST_GLOBAL, QCOM_SMEM_HOST_GLOBAL, &part) == QcomSmemBadPartition);

        /* Bad item canary -> QcomSmemCorrupt */
        build_global_smem(tight, 0x434F5424U, 0x54525024U, 0x1234U, 403U, 8U, payload);
        assert(qcom_smem_partition(&qs, QCOM_SMEM_HOST_GLOBAL, QCOM_SMEM_HOST_GLOBAL, &part) == QcomSmemOk);
        assert(qcom_smem_find(&qs, &part, 403U, &off, &sz) == QcomSmemCorrupt);

        /* Oversized padding_data > padded size -> QcomSmemCorrupt (no OOB read!) */
        build_global_smem(tight, 0x434F5424U, 0x54525024U, 0xA5A5U, 403U, 8U, payload, 0x0000FFFFU);
        assert(qcom_smem_find(&qs, &part, 403U, &off, &sz) == QcomSmemCorrupt);
    }

    /* 2. End-to-end baldur_log_boot_reset_reason_once + warm/hard/WDOG/UVLO/PS_HOLD decoding */
    struct Case {
        const char *name;
        uint32_t lo, hi;
        uint8_t sdam48;
        uint32_t expect_mask;
    } cases[] = {
        { "cold_kpdpwr",   0x0080504FU, 0x00000000U, 0x02U, PON_RSN_KPDPWR },
        { "warm_ps_hold",  0x0280504FU, 0x02000000U, 0x04U, PON_RSN_KPDPWR | PON_RSN_WARM | PON_RSN_PS_HOLD },
        { "hard_ps_hold",  0x0082504FU, 0x02800000U, 0x06U, PON_RSN_KPDPWR | PON_RSN_HARD | PON_RSN_PS_HOLD },
        { "wdog_bite",     0x0480504FU, 0x00100800U, 0x0CU, PON_RSN_KPDPWR | PON_RSN_WARM | PON_RSN_WDOG },
        { "uvlo_brownout", 0x0080504FU, 0x00000040U, 0x10U, PON_RSN_KPDPWR | PON_RSN_UVLO },
        { "overtemp_otst3",0x0080504FU, 0x00008000U, 0x12U, PON_RSN_KPDPWR | PON_RSN_OVERTEMP },
    };

    g_pmic_regs[(5U << 8) | 0x04U] = 0x01U; /* PON_PBS type = 0x01 */
    g_pmic_regs[(5U << 8) | 0x05U] = 0x0EU;
    g_pmic_regs[(9U << 8) | 0x04U] = 0x01U;
    g_pmic_regs[(9U << 8) | 0x10U] = 0x80U;
    g_pmic_regs[(12U << 8) | 0x04U] = 0x2EU;

    for (const auto &c : cases) {
        reset_spmi_cache();
        g_pmic_regs[(12U << 8) | 0x48U] = c.sdam48;
        uint8_t raw8[8];
        memcpy(raw8, &c.lo, 4U);
        memcpy(raw8 + 4, &c.hi, 4U);
        build_global_smem(smem_reg.buf, 0x434F5424U, 0x54525024U, 0xA5A5U, 403U, 8U, raw8);

        baldur_log_boot_reset_reason_once();
        char out[256] = {};
        size_t n = baldur_get_boot_reset_reason(out, sizeof(out));
        assert(n > 0 && n < sizeof(out));
        char expect_tag[64];
        snprintf(expect_tag, sizeof(expect_tag), "smem403[global]=%08x_%08x", c.hi, c.lo);
        assert(strstr(out, expect_tag) != nullptr);

        uint32_t sm_lo = 0, sm_hi = 0, sm_sz = 0;
        const char *sm_src = nullptr;
        assert(readSmemPon403(&sm_lo, &sm_hi, &sm_sz, &sm_src));
        assert(strcmp(sm_src, "global") == 0 && sm_lo == c.lo && sm_hi == c.hi && sm_sz == 8U);
        assert(decode_smem403_reason(sm_lo, sm_hi, sm_sz) == c.expect_mask);

        /* Truncation & null-pointer bounds checks on baldur_get_boot_reset_reason */
        char tiny[8] = {};
        assert(baldur_get_boot_reset_reason(nullptr, 16U) == 0U);
        assert(baldur_get_boot_reset_reason(tiny, 0U) == 0U);
        assert(baldur_get_boot_reset_reason(tiny, sizeof(tiny)) == n && tiny[7] == '\0');
    }

    /* Invalid SMEM 403 magic & truncated 4-byte item must decode to PON_RSN_INVALID */
    assert(decode_smem403_reason(0x0280BEEFU, 0x02000000U, 8U) == PON_RSN_INVALID);
    assert(decode_smem403_reason(0x0280504FU, 0x00000000U, 4U) == PON_RSN_INVALID);

    /* Legacy TOC fallback at 0x40 + 403*16 with out-of-bounds overflow guard */
    std::fill(smem_reg.buf.begin(), smem_reg.buf.end(), 0);
    const uint32_t e = 0x40U + 403U * 16U;
    put32(smem_reg.buf, e + 0U, 1U);
    put32(smem_reg.buf, e + 4U, 0xFFFFFFFCU); /* off + sz wraps 32-bit, must be caught by uint64_t check! */
    put32(smem_reg.buf, e + 8U, 8U);
    uint32_t lo = 0, hi = 0, sz = 0;
    const char *src = nullptr;
    assert(!readSmemPon403(&lo, &hi, &sz, &src) && strcmp(src, "none") == 0);
}

static void populate_cmd_db(std::vector<uint8_t> &db) {
    std::fill(db.begin(), db.end(), 0);
    static const struct { const char *name; uint32_t addr; } entries[] = {
        { "L1D_E0",  0x30100U }, { "L11B_E0", 0x30200U }, { "L3D_E0",  0x30300U },
        { "L3I_E0",  0x30400U }, { "L12B_E0", 0x30500U }, { "L15B_E0", 0x30600U },
        { "L3K_E1",  0x40100U }, { "L6K_E1",  0x40200U }, { "L10B_E0", 0x40300U },
        { "L7B_E0",  0x40400U }, { "L6B_E0",  0x40500U }, { "L18B_E0", 0x40600U },
        { "L16B_E0", 0x40700U }, { "divclk1", 0x50100U },
    };
    const uint32_t cnt = (uint32_t)(sizeof(entries) / sizeof(entries[0]));
    put32(db, 0x04U, 0x0C0330DBU);
    put32(db, 0x08U, 0x00000001U); /* slv=1, hoff=0 */
    put32(db, 0x0CU, cnt << 16);
    for (uint32_t i = 0; i < cnt; ++i) {
        char key[8] = {};
        for (size_t k = 0; k < 8 && entries[i].name[k]; ++k) key[k] = entries[i].name[k];
        memcpy(db.data() + 0x90U + i * 0x18U, key, 8U);
        put32(db, 0x90U + i * 0x18U + 0x10U, entries[i].addr);
    }
}

static void test_protected_vrm_rail_blocklist(MmioRegion &db, MmioRegion &rsc) {
    populate_cmd_db(db.buf);
    std::fill(rsc.buf.begin(), rsc.buf.end(), 0);
    put32(rsc.buf, 0x00U, 0x00030000U); /* RSC major v3 */
    put32(rsc.buf, BALDUR_APPS_RSC_TCS_OFF + 0x28U, 1U); /* TCS idle */

    static const struct { const char *pri; const char *alt; uint32_t addr; } blocked[6] = {
        { "L1D_E0",  "ldod1",  0x30100U },
        { "L11B_E0", "ldob11", 0x30200U },
        { "L3D_E0",  "ldod3",  0x30300U },
        { "L3I_E0",  "ldoi3",  0x30400U },
        { "L12B_E0", "ldob12", 0x30500U },
        { "L15B_E0", "ldob15", 0x30600U },
    };

    for (const auto &b : blocked) {
        /* enable=true: L11B_E0 (internal panel core VDD) MUST be enable-only (1 cmd, never voltage write!);
         * other protected shared rails vote normally when mv >= minMv (3 commands: mode, mv, en=1). */
        g_rsc_cmds.clear();
        assert(baldur_rpmh_vote_vrm(b.pri, b.alt, 1800U, 7U, true) == 0);
        if (strcmp(b.pri, "L11B_E0") == 0) {
            assert(g_rsc_cmds.size() == 1U);
            assert(g_rsc_cmds[0].addr == b.addr + 4U && g_rsc_cmds[0].data == 1U);
            /* Also verify rear-cam 1072 mV request never mutates L11B_E0 voltage */
            g_rsc_cmds.clear();
            assert(baldur_rpmh_vote_vrm(b.pri, b.alt, 1072U, 7U, true) == 0);
            assert(g_rsc_cmds.size() == 1U && g_rsc_cmds[0].addr == b.addr + 4U && g_rsc_cmds[0].data == 1U);
        } else {
            assert(g_rsc_cmds.size() == 3U);
            assert(g_rsc_cmds[2].addr == b.addr + 4U && g_rsc_cmds[2].data == 1U);
        }

        /* enable=false via primary name, alt_name, or null pair MUST be blocked (0 RSC writes!) */
        g_rsc_cmds.clear();
        assert(baldur_rpmh_vote_vrm(b.pri, b.alt, 0U, 0U, false) == 0);
        assert(baldur_rpmh_vote_vrm(b.pri, nullptr, 0U, 0U, false) == 0);
        assert(baldur_rpmh_vote_vrm("NONEXIST", b.alt, 0U, 0U, false) == 0);
        assert(baldur_rpmh_vote_vrm(nullptr, b.alt, 0U, 0U, false) == 0);
        assert(g_rsc_cmds.empty());
    }

    /* Under-voltage request on shared rail L1D_E0 (< 1200 mV) MUST degrade to enable-only (1 cmd) */
    g_rsc_cmds.clear();
    assert(baldur_rpmh_vote_vrm("L1D_E0", "ldod1", 1000U, 5U, true) == 0);
    assert(g_rsc_cmds.size() == 1U && g_rsc_cmds[0].addr == 0x30104U && g_rsc_cmds[0].data == 1U);

    /* Non-blocklisted rail (L3K_E1) MUST still emit addr+4 = 0 on enable=false */
    g_rsc_cmds.clear();
    assert(baldur_rpmh_vote_vrm("L3K_E1", "ldok3", 0U, 0U, false) == 0);
    assert(g_rsc_cmds.size() == 1U && g_rsc_cmds[0].addr == 0x40104U && g_rsc_cmds[0].data == 0U);

    /* Rear camera power-off disables private rails (L10B, L7B, L6B + divclk1) while
     * NEVER sending enable=0 to shared critical L11B_E0, L3I_E0, or L1D_E0! */
    g_rsc_cmds.clear();
    assert(baldur_rpmh_vote_camera_rails(true, false) == 0);
    for (const auto &cmd : g_rsc_cmds) {
        for (const auto &b : blocked) {
            assert(!(cmd.addr == b.addr + 4U && cmd.data == 0U));
        }
    }
    assert(g_rsc_cmds.size() == 4U); /* L10B_E0, L7B_E0, L6B_E0, divclk1 only */
}

static void test_tmr_flight_recorder_recovery(MmioRegion &flight) {
    std::fill(flight.buf.begin(), flight.buf.end(), 0);
    gFlightRec = nullptr;
    gFlightBase = nullptr;
    if (gFlightWin.map) { gFlightWin.map->release(); gFlightWin.map = nullptr; }
    gFlightWin.va = nullptr;
    gLastFlightSummary[0] = '\0';

    /* 1. Cold boot arms all 3 replicas with kFlightMagicLive */
    initFlightRecorderOnce();
    assert(gFlightRec != nullptr && gFlightBase != nullptr);
    char summary[2048] = {};
    assert(baldur_get_last_flight(summary, sizeof(summary)) > 0);
    assert(strstr(summary, "prev=cold") != nullptr);

    /* 2. Record heartbeat + panic ring tail into all 3 replicas */
    baldur_flight_record_heartbeat(123456ULL, 420, 410, 384, 768, 1200, 0, 0, 4300, -120, 0, 1);
    for (unsigned i = 0; i < kFlightRecReplicas; ++i)
        assert(flightValid(*reinterpret_cast<const BaldurFlightRec *>(flight.buf.data() + i * kFlightRecStride)));
    const char *msg = "panic(cpu 0): SError pc=0xfffffe0012345678 esr=0xbf000002 far=0x03d00048";
    uint8_t ring[256] = {};
    memcpy(ring, msg, strlen(msg));
    baldur_flight_record_panic(ring, (uint32_t)strlen(msg), 256U);

    /* 3. Corrupt DIFFERENT bits in ALL THREE replicas simultaneously (magic, panic_len, text, checksum) */
    flight.buf[0U * kFlightRecStride + 0] ^= 0x01U; /* replica 0 magic: 0x424c504f (exact R172b 1-bit flip!) */
    flight.buf[0U * kFlightRecStride + offsetof(BaldurFlightRec, panic_text) + 5] ^= 0x40U;
    flight.buf[1U * kFlightRecStride + offsetof(BaldurFlightRec, panic_len)] ^= 0x80U;
    flight.buf[1U * kFlightRecStride + offsetof(BaldurFlightRec, panic_text) + 20] ^= 0x08U;
    flight.buf[2U * kFlightRecStride + offsetof(BaldurFlightRec, checksum)] ^= 0x10U;
    flight.buf[2U * kFlightRecStride + offsetof(BaldurFlightRec, panic_text) + 40] ^= 0x04U;

    /* 4. Simulate next boot: NO single replica is valid, so TMR bit-wise majority vote MUST reconstruct bit-exact panic! */
    gFlightRec = nullptr;
    gFlightBase = nullptr;
    if (gFlightWin.map) { gFlightWin.map->release(); gFlightWin.map = nullptr; }
    gFlightWin.va = nullptr;
    gLastFlightSummary[0] = '\0';
    initFlightRecorderOnce();

    memset(summary, 0, sizeof(summary));
    assert(baldur_get_last_flight(summary, sizeof(summary)) > 0);
    assert(strstr(summary, "prev=panic-tmr") != nullptr);
    assert(strstr(summary, "pc=0xfffffe0012345678") != nullptr);
    assert(strstr(summary, "esr=0xbf000002") != nullptr);

    /* 5. Torn-write test: replica 0 has 1-bit-flipped panic (BLPO), replicas 1 & 2 still hold older heartbeat (BLFR).
     * Recovery MUST surface the torn panic-raw rather than letting 2 older heartbeats outvote it! */
    baldur_flight_record_heartbeat(200000ULL, 430, 420, 384, 768, 1200, 0, 0, 4300, -100, 0, 1);
    std::vector<uint8_t> hb_rep1(flight.buf.begin() + 1U * kFlightRecStride,
                                 flight.buf.begin() + 1U * kFlightRecStride + sizeof(BaldurFlightRec));
    std::vector<uint8_t> hb_rep2(flight.buf.begin() + 2U * kFlightRecStride,
                                 flight.buf.begin() + 2U * kFlightRecStride + sizeof(BaldurFlightRec));
    const char *torn_msg = "BALDUR ABORT esr=0x96000010 pc=0xfffffe00deadbeef far=0x03d00090";
    memset(ring, 0, sizeof(ring));
    memcpy(ring, torn_msg, strlen(torn_msg));
    baldur_flight_record_panic(ring, (uint32_t)strlen(torn_msg), 256U);
    /* Restore replicas 1 & 2 to older heartbeat and flip 1 bit in replica 0 magic */
    memcpy(flight.buf.data() + 1U * kFlightRecStride, hb_rep1.data(), sizeof(BaldurFlightRec));
    memcpy(flight.buf.data() + 2U * kFlightRecStride, hb_rep2.data(), sizeof(BaldurFlightRec));
    flight.buf[0] ^= 0x01U;

    gFlightRec = nullptr;
    gFlightBase = nullptr;
    if (gFlightWin.map) { gFlightWin.map->release(); gFlightWin.map = nullptr; }
    gFlightWin.va = nullptr;
    gLastFlightSummary[0] = '\0';
    initFlightRecorderOnce();

    memset(summary, 0, sizeof(summary));
    assert(baldur_get_last_flight(summary, sizeof(summary)) > 0);
    assert(strstr(summary, "prev=panic-raw") != nullptr);
    assert(strstr(summary, "pc=0xfffffe00deadbeef") != nullptr);

    auto rearm = [&]() {
        gFlightRec = nullptr;
        gFlightBase = nullptr;
        if (gFlightWin.map) { gFlightWin.map->release(); gFlightWin.map = nullptr; }
        gFlightWin.va = nullptr;
        initFlightRecorderOnce();
        assert(baldur_get_last_flight(summary, sizeof(summary)) > 0);
    };
    /* Correlated errors defeat the original 2-of-3 vote. */
    for (unsigned trial = 0; trial < 2; ++trial) {
        baldur_flight_record_heartbeat(300000ULL, 440, 410, 384, 768, 1200, 0, 0, 4300, -120, 0, 1);
        for (unsigned r = 0; r < kFlightRecReplicas; ++r) {
            flight.buf[r * kFlightRecStride + offsetof(BaldurFlightRec, seq)] ^= 0x20;
            for (unsigned k = 0; k < kLiveCopies; ++k) {
                auto *p = flightLiveAt(flight.buf.data(), r, k);
                if (k < 2 || trial) p[offsetof(BaldurFlightRec, seq)] ^= 0x20;
            }
        }
        rearm();
        assert(strstr(summary, trial ? "prev=corrupt" : "prev=heartbeat-spread seq=1 up_ms=300000"));
    }
    // Real warm-reset patterns, followed by stale tails under blank and
    // partially written panic headers. Valid shadows cannot hide a panic.
    for (uint32_t raw : {0x004c0652u,0x000c4650u,0u,0x424c504eu}) {
        baldur_flight_record_heartbeat(303000ULL, 440, 410, 384, 768, 1200, 0, 0, 4300, -120, 0, 1);
        for (unsigned r = 0; r < kFlightRecReplicas; ++r) {
            auto *rec = flightReplicaAt(flight.buf.data(),r);
            rec->magic = raw;
            rec->version = 0;
            if (raw == kFlightMagicPanic) rec->panic_flag = 1;
        }
        rearm();
        if (!raw || raw == kFlightMagicPanic) assert(!strstr(summary,"prev=heartbeat"));
        else {
            assert(strstr(summary,"prev=heartbeat-spread seq=1 up_ms=303000"));
            assert(strstr(summary,raw == 0x004c0652u ? "primary_magic=004c0652" : "primary_magic=000c4650"));
        }
    }
    /* A complementary but stale first pair used to hide later stages. */
    for (unsigned i = 0; i < kFlightRecReplicas; ++i) {
        auto *r = flightReplicaAt(flight.buf.data(),i);
        r->reserved[0] = i ? 0xa8403007 : 0xa8403003;
        r->reserved[1] = ~r->reserved[0];
    }
    rearm();
    assert(gPrevTrace.tag == 0xa8403007 && !gPrevTrace.window);
    for (auto s : kPhaseOrder) assert(baldur_ifpc_mark(0xa8403000 | s));
    auto *base = flight.buf.data();
    gpuPhaseAt(base, 0, 8)->tag ^= 4;
    gpuPhaseAt(base, 1, 8)->tick ^= 16;
    gpuPhaseAt(base, 2, 8)->window ^= 32;
    baldur_flight_record_heartbeat(312000ULL, 440, 410, 384, 768, 1200, 0, 0, 4300, -120, 0, 1);
    // A reset lost stages 2, 8 and 6 and bit 30 of the primary heartbeat magic.
    GpuTrace before;
    gpuTraceRead(base, before);
    for (unsigned r = 0; r < kFlightRecReplicas; ++r) {
        flightReplicaAt(base,r)->magic ^= 0x40000000u;
        for (unsigned k = 0; k <= 3; ++k)
            for (unsigned stage : {2u,3u,7u}) gpuPhaseAt(base,r,stage,k)->tick ^= 8u;
    }
    rearm();
    assert(strstr(summary,"prev=heartbeat-spread"));
    assert(!memcmp(before.tick,gPrevTrace.tick,sizeof(before.tick)));
    assert(gPrevTrace.tag == 0xa8403007 && gPrevTrace.window == 1 && gPrevTrace.mask == 0x1ff);
    assert(strstr(summary, "ifpc=a8403007"));
    for (auto s : kPhaseOrder) assert(baldur_ifpc_mark(0xa8403000 | s));
    for (unsigned i = 0; i < 5; ++i) assert(baldur_ifpc_mark(0xa8403000 | kPhaseOrder[i]));
    for (unsigned k = 0; k <= kLiveCopies; ++k) {
        gpuPhaseAt(base,0,4,k)->check ^= 1;
        gpuPhaseAt(base,1,4,k)->check ^= 1;
    }
    rearm();
    assert(gPrevTrace.tag == 0xa8403008 && gPrevTrace.window == 2 && gPrevTrace.mask == 15);
    rearm();
    assert(!gPrevTrace.tag && !gPrevTrace.window);
}

/* Use the kernel state machine with a scripted RM queue. Delays span
 * calls and a failed reclaim must retain both the allocation and VMID. */
namespace RmTest {
static BaldurRmProbe probe;
static const BaldurRmInfo queues = {992,993,8,240,8,240,14,15};
static uint8_t memory[kLinuxRam];
static BaldurRmHeader req;
static unsigned allocations, shares, resets, releases, delay, fragment, rxWaits;
static bool denied, failReclaim, failInit, isShared, alive, inUse;
static bool damageWord, wrongOrigin, timerEarly;
static bool wrongIrq;
static unsigned activeRegions, failAt;
static BaldurLinuxPool pool;
static bool failTx;
static unsigned peerCase, wakeOpen, wakeClose;
static uint32_t primaryIrq = 994, secondaryIrq = 995;
static uint8_t assembly[804];
static size_t assembled;
static uint32_t notification;

static int transfer(bool send, uint64_t channel, void *buf, size_t n, size_t *received, bool push) {
    uint8_t *p = static_cast<uint8_t *>(buf);
    if (send) {
        assert(channel == queues.tx && n >= 8 && n <= 240);
        BaldurRmHeader packet;
        memcpy(&packet,p,8);
        if (packet.msg == kBaldurRmShare && probe.mode == 9) {
            if (!assembled) {
                assert(packet.type == 13);
                req = packet;
                assembled = 8;
            } else {
                assert(packet.type == 12 && packet.seq == req.seq);
                if (failTx) {failTx = false; return 61;}
            }
            assert(packet.api == 0x21 && assembled + n-8 <= sizeof(assembly));
            memcpy(assembly+assembled,p+8,n-8);
            assembled += n-8;
            if (!push) {assert(n == 240 && assembled < sizeof(assembly)); return 0;}
            assert(assembled == sizeof(assembly) && n == 108);
            n = assembled;
            assembled = 0;
            p = assembly;
        } else {
            assert(push && !assembled && packet.api == 0x21 && packet.type == 1);
            req = packet;
        }
        uint32_t id = 0;
        if (n >= 12) memcpy(&id, p+8, 4);
        if (req.msg == kBaldurRmGetVmid) assert(n == 8);
        else if (req.msg == kBaldurRmAlloc) { assert(!id && n == 12); ++allocations; }
        else if (req.msg == kBaldurRmShare) {
            BaldurRmShare s = {};
            unsigned regions = probe.mode == 9 ? 48 : 1;
            assert(n == 52 + 16*(regions - 1) && !isShared);
            memcpy(&s, p+8, kBaldurShareBytes);
            assert(s.aclCount == 2 && s.guest.vmid == 128 && s.host.vmid == 3);
            assert(s.guest.perms == (probe.mode == 3 ? 6 : 7) && s.host.perms == 7);
            assert(s.regionCount == regions && !memcmp(p+n-4,"\0\0\0\0",4));
            for (unsigned i=0; i<regions; ++i) {
                uint64_t range[2];
                memcpy(range,p+32+i*16,16);
                assert(range[0] == 0x400000000ULL + i*0x800000ULL);
                assert(range[1] == (probe.mode == 3 ? 0x4000 : probe.mode == 9 ? 0x80000 : kBaldurGuestBytes));
            }
            ++shares;
            isShared = !denied;
        } else if (req.msg == kBaldurRmReclaim) {
            assert(n == 16 && id == 0x12345678 && isShared && !alive);
            if (!failReclaim) isShared = false;
        } else if (req.msg == kBaldurRmRelease) {
            assert(id == 128 && !isShared && !alive); ++releases;
        } else if (req.msg == kBaldurRmConfigure) {
            BaldurRmImage img;
            assert(n == sizeof(img)+8 && isShared);
            memcpy(&img,p+8,sizeof(img));
            assert(img.vmid == 128 && img.handle == 0x12345678 && img.dtOffset == kBaldurGuestDtb);
            assert(!memcmp(memory+img.dtOffset,"\xd0\x0d\xfe\xed",4));
            const char *dt = reinterpret_cast<const char *>(memory + img.dtOffset);
            assert(std::string(dt, img.dtSize).find("memory@") == std::string::npos);
        } else {
            assert(id == (req.msg == kBaldurRmStop ? 0x10080U : 128U) && isShared);
            if (req.msg == kBaldurRmStop) assert(n == 16 && p[12] == 3);
            if (req.msg == kBaldurRmReset) { ++resets; alive = false; notification = kBaldurRmStatus; }
            if (req.msg == kBaldurRmResources) fragment = 1;
            if (req.msg == kBaldurRmStart) alive = true;
            if (req.msg == kBaldurRmStop) { alive = false; notification = kBaldurRmExited; }
        }
        return 0;
    }
    assert(channel == queues.rx && n == 240);
    if (delay && req.msg == kBaldurRmShare) { --delay; return 60; }
    memset(p,0,n);
    if (notification) {
        BaldurRmHeader h = {0x21,3,0,notification};
        memcpy(p,&h,8);
        p[8] = 128;
        p[12] = notification == kBaldurRmStatus ? 11 : 0;
        notification = 0; *received = 16;
        return 0;
    }
    BaldurRmReply r = {req,0,0};
    r.header.type = 2; *received = 12;
    if (req.msg == kBaldurRmAlloc) { r.value = 128; *received = 16; }
    if (req.msg == kBaldurRmGetVmid) { r.value = 3; *received = 16; }
    if (req.msg == kBaldurRmShare) { r.value = 0x12345678; *received = 16; if (denied) r.error = 7; }
    if (req.msg == kBaldurRmReclaim && failReclaim) r.error = 3;
    if (req.msg == kBaldurRmInit && failInit) r.error = 4;
    if (req.msg == kBaldurRmResources) {
        if (fragment++ == 1) {
            r.header.type = 6; r.value = 6; *received = 240;
        } else {
            r.header.type = 4;
            memcpy(p,&r.header,8);
            p[16] = 0x67;
            memcpy(p+28,&primaryIrq,4);
            *received = 48;
            return 0;
        }
    }
    memcpy(p,&r,sizeof(r));
    if (req.msg == kBaldurRmResources) {
        p[236] = 4;
        if (probe.smp && peerCase != 1) {
            // Secondary before primary. The primary cap is in the continuation.
            p[192] = 4; p[200] = peerCase == 2 ? 0 : 1;
            p[204] = peerCase == 3 ? 0x67 : 0x68;
            memcpy(p+216,&secondaryIrq,4);
        }
    }
    return 0;
}
static int run(uint64_t cap, uint32_t *state, BaldurVcpuTiming *timing) {
    assert(timing == (cap == 0x68 ? &probe.peer.timing : &probe.timing));
    if (cap == 0x68) {
        assert(probe.smp && alive && isShared);
        if (peerCase == 5) return -1;
        *state = probe.peer.runs == 1 ? 2 : (probe.peer.runs == 2 ? 1 : 0x100);
        return 0;
    }
    assert(cap == 0x67 && alive && isShared);
    uint32_t word;
    memcpy(&word,memory+kBaldurGuestMailbox,4);
    uint32_t out[] = {4, word ^ (word >> 13) ^ (word << 19)};
    memcpy(memory+kBaldurGuestMailbox+4,out,sizeof(out));
    if (probe.mode == 6) {
        assert(!memcmp(memory,kBaldurGuestTask,sizeof(kBaldurGuestTask)));
        for (uint32_t i = 0; i < 16; ++i) {
            uint32_t insn, pc = 0x800 + 128*i;
            memcpy(&insn,memory+pc,4);
            assert((insn >> 26) == 5 && ((pc + (insn << 2)) & 0xfffffff) == (i == 8 ? 4 : 8));
        }
        uint32_t sum = 101;
        for (uint32_t i = 0; i < 1024; ++i) {
            uint32_t v;
            memcpy(&v,memory+0x5000+4*i,4);
            assert(v == word + i*3);
            v = v*7+42;
            sum += v;
            memcpy(memory+0x6000+4*i,&v,4);
        }
        uint32_t result[] = {sum,19200000,7,timerEarly ? 4095U : 4103U,
                             0x56001760,0,0x56001761,wrongOrigin ? 5U : 0U};
        memcpy(memory+0x4008,result,sizeof(result));
        if (damageWord) memory[0x6fff] ^= 0x80;
    } else if (probe.mode == 7) {
        assert(!memcmp(memory,kBaldurGuestIrq,sizeof(kBaldurGuestIrq)));
        for (uint32_t i = 0; i < 16; ++i) {
            uint32_t insn, pc = 0x800 + 128*i;
            memcpy(&insn,memory+pc,4);
            assert((insn >> 26) == 5 && ((pc + (insn << 2)) & 0xfffffff) == (i == 5 ? 4 : 8));
        }
        uint32_t result[] = {word + 27,19200000,5,4200,wrongIrq ? 30U : 27U,1,5,0,0x12,1U << 27};
        memcpy(memory+0x4008,result,sizeof(result));
    } else if (probe.mode == 9) {
        assert(!memcmp(memory,kLinuxBoot,sizeof(kLinuxBoot)));
        assert(!memcmp(memory+kLinuxEntry,probe.app->linuxImage,probe.app->in.imageBytes));
        const std::string dt(reinterpret_cast<const char *>(memory+kBaldurGuestDtb),kBaldurGuestDtBytes);
        assert((dt.find("cpu@1") != std::string::npos) == probe.smp);
        assert(dt.find("ramoops.mem_address=0x80020000") != std::string::npos &&
               dt.find("reserved-memory") == std::string::npos &&
               (uint8_t)dt[44] == 0x80 && (uint8_t)dt[60] == 0x80 && dt[61] == 2 &&
               dt.find("arm,armv8-timer") != std::string::npos &&
               dt.find("baldur,input") != std::string::npos && dt.find("input") != std::string::npos);
        uint32_t result[] = {0xedfe0dd0,19200000,0x80100000,0,0xc50838};
        memcpy(memory+0x4008,result,sizeof(result));
        uint32_t ring[] = {0x43474244,5,damageWord ? kLinuxConsoleBytes : 5U};
        memcpy(memory+kLinuxConsole,ring,sizeof(ring));
        memcpy(memory+kLinuxConsole+12,"hello",5);
    } else if (probe.mode == 8 && (probe.app->in.flags & BALDUR_VM_RTOS)) {
        uint32_t branch, n;
        memcpy(&branch, memory, 4);
        memcpy(&n, memory+0x4020, 4);
        assert(branch == 0x14004000 && n == 5 && !memcmp(memory+kAppText,BALDUR_VM_RTOS_TAG,8));
        assert(!memcmp(memory+kAppInput,"input",5) && !memory[kGuestVector] && !memory[kAppTables+0x10]);
        uint32_t result[] = {5,19200000,0,160000,0x80808,wrongOrigin ? 0U : 4U,5,~word,0xd2,
                             wrongIrq ? 0U : 1U<<27,0,0xc50838};
        memcpy(memory+0x4008,result,sizeof(result));
        memcpy(memory+kAppOutput,"bytes",5);
    } else if (probe.mode == 8) {
        assert(!memcmp(memory, kAppMonitor, sizeof(kAppMonitor)));
        assert(!memcmp(memory+kAppInput, "input", 5));
        assert(!memcmp(memory+kAppText, "test", 4));
        for (uint32_t i = 0; i < 16; ++i) {
            uint32_t insn, pc = 0x800 + 128*i;
            memcpy(&insn,memory+pc,4);
            assert((insn >> 26) == 5 && ((pc + (insn << 2)) & 0xfffffff) == (i == 8 ? 4 : i == 9 ? 8 : 12));
        }
        uint32_t result[] = {damageWord ? BALDUR_VM_IO + 1 : 6U,19200000,0,57,0x5600176d,0,5,~word,0xd2,1U<<27};
        memcpy(memory+0x4008,result,sizeof(result));
        memcpy(memory+kAppOutput,"result",6);
        if (probe.app->in.flags & BALDUR_VM_PAGED) {
            auto word64 = [](unsigned off) { uint64_t v; memcpy(&v,memory+off,8); return v; };
            assert(word64(0x20010) == 0x80021003 && word64(0x21000) == 0x80022003);
            auto leaf = [&](unsigned idx) { return word64(0x22000 + idx*8); };
            const uint64_t uxn = 1ULL << 54, pxn = 1ULL << 53, nx = uxn | pxn;
            assert(leaf(0) == (uxn | 0x80000783) && leaf(4) == (nx | 0x80004703));
            assert(leaf(7) == (pxn | 0x800077c3) && word64(0x7000) == 0x14000000d402eda1ULL);
            assert(leaf(8) == (nx | 0x800087c3) && leaf(12) == (nx | 0x8000c743));
            assert(leaf(16) == (pxn | 0x800107c3) && leaf(48) == (nx | 0x8000c703));
            assert(leaf(21) == (pxn | 0x800157c3));
            if (probe.app->in.flags & BALDUR_VM_SEGMENTS) {
                assert(leaf(22) == (nx | 0x80016743) && leaf(31) == (nx | 0x8001f743));
                assert(word64(0x16000) == 0x1729 && !word64(0x1fff8));
            } else {
                assert(leaf(22) == (pxn | 0x800167c3) && !leaf(24));
            }
            assert(!leaf(32) && !leaf(34) && !leaf(0xdf) && !leaf(0xf0));
            assert(leaf(0xe0) == (nx | 0x800e0743) && leaf(0xef) == (nx | 0x800ef743));
            const uint32_t ctrl = 0x1005;
            memcpy(memory+0x4034,&ctrl,4);
        }
    }
    *state = 0x100;
    notification = kBaldurRmExited;
    return 0;
}
static int alloc(BaldurGuestRam *ram, size_t len) {
    if (failAt && activeRegions == failAt) return ENOMEM;
    assert(activeRegions < kLinuxPieces && len <= kBaldurGuestBytes);
    auto *p = memory + activeRegions*len;
    *ram = {p,p,0x400000000ULL + activeRegions*0x800000ULL};
    ++activeRegions;
    inUse = true;
    return 0;
}
static void unpin(BaldurGuestRam *) {
    assert(inUse && activeRegions && !isShared && !alive);
    inUse = --activeRegions != 0;
}
static void check() {
    BaldurVcpuTiming timing = {};
    assert(timing.delayNs(200, 200, 19200000) == 0);
    assert(timing.delayNs(199, 200, 19200000) == 0);
    assert(timing.delayNs(201, 200, 19200000) == 53);
    assert(timing.delayNs(2600, 200, 19200000) == 125000);
    assert(timing.delayNs(9800, 200, 19200000) == 500000);
    assert(timing.delayNs(19400, 200, 19200000) == 1000000);
    assert(timing.delayNs(UINT64_MAX, 0, 19200000) == 1000000);
    assert(timing.delayNs(1, 0, 0) == 1000000);
    assert(timing.delayNs(1, 0, UINT64_MAX) == 1000000);
    assert(timing.timed == 9 && timing.expired == 2 && timing.shortened == 3);
    const BaldurRmOps ops = {transfer,run,alloc,unpin,[](const void *, size_t) {assert(!isShared);},
                             [](bool receive) {if (receive) ++rxWaits;},
                             []() -> uint64_t {static uint64_t us; return ++us;},&pool,
                             [](BaldurRmSecondary *peer) {
                                 if (peerCase == 4) return EAGAIN;
                                 peer->execute(run, [](bool){});
                                 return 0;
                             },
                             [](BaldurVcpuTiming &main, BaldurVcpuTiming *peer, bool enable) {
                                 static uint32_t seq[2];
                                 assert(alive && isShared);
                                 assert(&main == &probe.timing && !main.secondary);
                                 assert((peer != nullptr) == probe.smp);
                                 if (enable) { assert(wakeOpen == wakeClose); ++wakeOpen; }
                                 else { assert(wakeOpen == wakeClose+1); ++wakeClose; }
                                 main.signal = main.virq && enable ? seq : nullptr;
                                 if (peer) {
                                     assert(peer->secondary && (enable || peerCase == 4 || probe.peer.done));
                                     peer->signal = peer->virq && enable ? seq+1 : nullptr;
                                     assert(peer->waitInRun(2) == (peer->signal != nullptr));
                                 }
                                 assert(main.waitInRun(1) == (main.signal != nullptr));
                                 assert(!main.waitInRun(2) && main.waitInRun(8) && !main.waitInRun(3));
                             }};
    char status[512];
    auto test = [&](int mode) {return probe.execute(ops,queues,mode,status,sizeof(status));};
    assert(!test(1) && !allocations);
    assert(!test(2) && allocations == 1 && releases == 1);
    delay = 500;
    assert(test(3) == ETIMEDOUT && inUse && isShared && rxWaits == 500);
    assert(test(2) == EBUSY && test(1) == EBUSY);
    failReclaim = true;
    assert(test(3) == EIO && inUse && isShared && shares == 1);
    failReclaim = false;
    assert(!test(3) && !inUse && probe.verified && !isShared && shares == 1);
    denied = true;
    assert(test(3) == EIO && !inUse && !isShared && probe.firstRmError == 7);
    denied = false;
    failInit = true;
    assert(test(4) == EIO && !inUse && !isShared && resets == 1 && !probe.verified);
    failInit = false;
    assert(!test(4) && probe.resourceCount == 6 && probe.verified && !probe.runs);
    assert(!test(5) && probe.verified && probe.runs == 1 && probe.el == 4 && probe.exited);
    assert(resets == 3 && !inUse && releases == allocations);
    assert(!test(6) && probe.verified && strstr(status,"origin=0/0 words=1024"));
    for (bool *fault : {&damageWord, &wrongOrigin, &timerEarly}) {
        *fault = true;
        assert(test(6) == EIO && !probe.verified && !inUse && !isShared && releases == allocations);
        *fault = false;
    }
    assert(!test(7) && probe.verified && strstr(status,"iar=27 irqs=1 origin=5"));
    wrongIrq = true;
    assert(test(7) == EIO && !probe.verified && !inUse && !isShared);
    wrongIrq = false;
    assert(test(8) == EINVAL && allocations == releases);
    static BaldurVmJob job;
    job.in.version = BALDUR_VM_ABI;
    job.in.imageBytes = 4;
    job.in.inputBytes = 5;
    memcpy(job.in.image, "test",4);
    memcpy(job.in.input, "input",5);
    auto app = [&]() {return probe.execute(ops,queues,8,status,sizeof(status),&job);};
    assert(!app() && probe.verified && job.out.outputBytes == 6 && !memcmp(job.out.output,"result",6));
    assert(probe.prepareUs == 1 && probe.phaseUs[BaldurRmProbe::Share] == 3 &&
           probe.phaseUs[BaldurRmProbe::Run] == 1 && probe.phaseUs[BaldurRmProbe::Release] == 2);
    job.in.flags = BALDUR_VM_NO_FLOOR;
    assert(!app() && probe.verified && !job.sctlr);
    job.in.flags = 16;
    assert(app() == EINVAL && allocations == releases);
    job.in.flags = BALDUR_VM_SEGMENTS;
    assert(app() == EINVAL && allocations == releases);
    job.in.flags = BALDUR_VM_POLL;
    assert(!app() && probe.verified && !job.sctlr && strstr(status,"paged=0"));
    job.in.flags = BALDUR_VM_PAGED | BALDUR_VM_POLL;
    assert(!app() && probe.verified && job.sctlr == 0x1005 && strstr(status,"paged=1"));
    job.in.flags = BALDUR_VM_PAGED;
    assert(!app() && probe.verified && job.sctlr == 0x1005 && strstr(status,"paged=1 sctlr=1005"));
    job.in.flags |= BALDUR_VM_SEGMENTS;
    job.in.imageBytes = BALDUR_VM_RX_BYTES + 2;
    job.in.image[BALDUR_VM_RX_BYTES] = 0x29;
    job.in.image[BALDUR_VM_RX_BYTES+1] = 0x17;
    assert(!app() && probe.verified && strstr(status,"segments=1"));
    damageWord = true;
    assert(app() == EIO && !probe.verified && job.out.outputBytes == 0 && !inUse && !isShared);
    damageWord = false;
    job.in.flags = BALDUR_VM_RTOS | BALDUR_VM_SEGMENTS;
    assert(app() == EINVAL && allocations == releases);
    memcpy(job.in.image,BALDUR_VM_RTOS_TAG,8);
    assert(!app() && probe.verified && job.out.origin == 4 && job.out.detail == 0x80808 &&
           job.out.outputBytes == 5 && !memcmp(job.out.output,"bytes",5));
    for (bool *fault : {&wrongIrq, &wrongOrigin}) {
        *fault = true;
        assert(app() == EIO && !inUse && !isShared && allocations == releases && !job.out.outputBytes);
        *fault = false;
    }
    job.in.flags |= BALDUR_VM_PAGED;
    assert(app() == EINVAL && allocations == releases);
    job.in.flags = BALDUR_VM_PAGED | BALDUR_VM_SEGMENTS;
    assert(app() == EINVAL && allocations == releases);
    memcpy(job.in.image,"test",4);
    job.in.imageBytes = BALDUR_VM_IMAGE+1;
    assert(app() == EINVAL && allocations == releases);
    static uint64_t arm64[8] = {0,0,4096,10,0,0,0,0x644d5241};
    job.linuxImage = reinterpret_cast<const uint8_t *>(arm64);
    job.in.imageBytes = sizeof(arm64);
    job.in.flags = 0;
    auto boot = [&]() {return probe.execute(ops,queues,9,status,sizeof(status),&job);};
    delay = 500;
    failTx = true;
    assert(boot() == EIO && inUse && activeRegions == 48 && !isShared && probe.sent == 232);
    assert(app() == EBUSY && assembled == 240);
    assert(boot() == ETIMEDOUT && inUse && activeRegions == 48 && isShared && app() == EBUSY);
    assert(!boot() && !inUse && !isShared && probe.verified && job.out.outputBytes == 5);
    assert(job.bootArg == 0x80100000 && !memcmp(job.out.output,"hello",5));
    job.in.flags = BALDUR_LINUX_SMP;
    assert(!boot() && probe.peer.runs == 3 && probe.peer.active == 1 && probe.peer.done);
    assert(!probe.peer.cap && !inUse && !isShared && !alive && probe.verified);
    assert(probe.timing.virq == 994 && probe.peer.timing.virq == 995 && !probe.timing.signal);
    assert(wakeOpen == 2 && wakeClose == wakeOpen);
    job.in.flags |= BALDUR_VM_POLL;
    assert(!boot() && wakeOpen == 2 && wakeClose == 2);
    job.in.flags = BALDUR_LINUX_SMP;
    secondaryIrq = primaryIrq;
    assert(!boot() && !probe.timing.virq && !probe.peer.timing.virq);
    primaryIrq = 993; secondaryIrq = 1020;
    assert(!boot() && !probe.timing.virq && !probe.peer.timing.virq);
    primaryIrq = 994; secondaryIrq = 995;
    for (peerCase = 1; peerCase <= 5; ++peerCase) {
        assert(wakeOpen == wakeClose);
        assert(boot() == (peerCase <= 3 ? ENODEV : (peerCase == 4 ? EAGAIN : EIO)));
        assert(!inUse && !alive && !isShared && allocations == releases && !probe.verified);
    }
    assert(wakeOpen == wakeClose && !probe.timing.signal && !probe.peer.timing.signal);
    peerCase = 0;
    job.in.flags = 0;
    failAt = 6;
    assert(boot() == ENOMEM && !inUse && !activeRegions && !isShared && allocations == releases);
    failAt = 0;
    static uint8_t large[kBaldurGuestBytes + 7];
    memcpy(large,arm64,sizeof(arm64));
    large[kBaldurGuestBytes + 6] = 0x42;
    const uint64_t imageSize = sizeof(large);
    memcpy(large+16,&imageSize,8);
    job.in.imageBytes = sizeof(large);
    job.linuxImage = large;
    assert(!boot() && !inUse && !activeRegions && probe.verified);
    job.in.imageBytes = sizeof(arm64);
    job.linuxImage = reinterpret_cast<const uint8_t *>(arm64);
    pool.set(true,unpin);
    assert(!boot() && !probe.reused && pool.full && activeRegions == 48 && !isShared);
    memset(memory,0xab,sizeof(memory));
    failAt = 1;
    assert(!boot() && probe.reused && pool.full && activeRegions == 48);
    assert(!memory[0x30000] && !memory[kLinuxEntry-1] && !memory[kLinuxEntry+64] && !memory[kLinuxRam-1]);
    delay = 500;
    assert(boot() == ETIMEDOUT && probe.reused && !pool.full && activeRegions == 48);
    pool.set(false,unpin);
    assert(activeRegions == 48 && !boot() && !inUse && !pool.full);
    failAt = 0;
    pool.set(true,unpin);
    assert(!boot() && pool.full && !probe.reused);
    pool.set(false,unpin);
    assert(!inUse && !activeRegions && !pool.full);
    damageWord = true;
    assert(boot() == EIO && !inUse && !isShared && !job.out.outputBytes);
    damageWord = false;
    for (auto i : {1,2,3,7}) {
        arm64[i] ^= 1ULL << 31;
        assert(boot() == EINVAL);
        arm64[i] ^= 1ULL << 31;
    }
    job.in.inputBytes = BALDUR_LINUX_INPUT + 1;
    assert(boot() == EINVAL && allocations == releases);
    const uint32_t head[] = {0x43474244,3,kLinuxConsoleBytes - 12};
    memcpy(memory,head,sizeof(head));
    memcpy(memory+12,"abc",3);
    memcpy(memory+kLinuxConsoleBytes-2,"xy",2);
    const uint32_t box[7] = {0,4,0xedfe0dd0,19200000,0,0,0};
    assert(baldur_linux_result(job,box,memory,1) && job.out.outputBytes == BALDUR_VM_IO);
    assert(!memcmp(job.out.output + BALDUR_VM_IO - 5, "xyabc", 5));
    puts("PASS Gunyah RM guest lifecycle, Linux console, late reply, reclaim retry and fragmented vCPU resources");
}
} // namespace RmTest

int main(void) {
    RmTest::check();
    uint32_t info[18] = {3U << 16, 40, 32, 1U << 31};
    info[8] = 3; info[9] = 12; info[10] = 4;
    info[12] = 51; info[13] = 52;
    info[14] = info[16] = 8; info[15] = info[17] = 240;
    BaldurRmInfo rm = {};
    assert(baldur_gunyah_rm_info(info, sizeof(info), &rm));
    assert(rm.tx_irq == 51 && rm.rx_irq == 52 && rm.tx_depth == 8 && rm.rx_size == 240);
    assert(rm.tx == (12ULL << 32 | 3ULL) && rm.rx == 4);
    BaldurRmHeader req = {0x21, 1, 7, kBaldurRmGetVmid};
    BaldurRmReply rep = {{0x21, 2, 7, kBaldurRmGetVmid}, 0, 2};
    assert(baldur_rm_match(&rep, 16, req) && !baldur_rm_match(&rep, 12, req));
    rep.header.seq++;
    assert(!baldur_rm_match(&rep, 16, req));
    rep.header.seq = req.seq;
    rep.header.msg = req.msg = kBaldurRmRelease;
    assert(baldur_rm_match(&rep, 12, req));
    rep.header.type = 6;
    assert(!baldur_rm_match(&rep, 16, req));
    assert(!baldur_gunyah_rm_info(info, sizeof(info) - 1, &rm));
    info[3] = 0;
    assert(!baldur_gunyah_rm_info(info, sizeof(info), &rm));
    MmioRegion core  {BALDUR_SPMI_CORE_PA,     std::vector<uint8_t>(0x3000U, 0)};
    MmioRegion cmap  {BALDUR_SPMI_CHNL_MAP_PA, std::vector<uint8_t>(0x8000U, 0)};
    MmioRegion own0  {BALDUR_SPMI_OWNER0_PA,   std::vector<uint8_t>(0x8000U, 0)};
    MmioRegion own1  {BALDUR_SPMI_OWNER1_PA,   std::vector<uint8_t>(0x8000U, 0)};
    MmioRegion obs   {BALDUR_SPMI_OBSRVR_PA,   std::vector<uint8_t>(0x400000U, 0)};
    MmioRegion chn   {BALDUR_SPMI_CHNLS_PA,    std::vector<uint8_t>(0x400000U, 0)};
    MmioRegion smem  {BALDUR_SMEM_PA,          std::vector<uint8_t>(BALDUR_SMEM_SIZE, 0)};
    MmioRegion db    {BALDUR_CMD_DB_PA,        std::vector<uint8_t>(BALDUR_CMD_DB_SIZE, 0)};
    MmioRegion rsc   {BALDUR_APPS_RSC_DRV2_PA, std::vector<uint8_t>(BALDUR_APPS_RSC_DRV2_SIZE, 0)};
    MmioRegion flight{kFlightRecPa,            std::vector<uint8_t>(kFlightRecTotalSize, 0)};
    g_regions = {&core, &cmap, &own0, &own1, &obs, &chn, &smem, &db, &rsc, &flight};

    test_spmi_v8_observer_and_bounds(core, cmap, own0, own1);
    test_smem_403_bounds_and_reset_reasons(smem);
    test_protected_vrm_rail_blocklist(db, rsc);
    test_tmr_flight_recorder_recovery(flight);
    puts("check-baldur-pon: all SPMI v8 Observer, SMEM 403 PON, VRM blocklist & TMR Flight Recorder tests passed");
    return 0;
}
'''


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--sanitize", action="store_true", default=True,
                        help="compile with ASan+UBSan (enabled by default)")
    parser.add_argument("--no-sanitize", dest="sanitize", action="store_false")
    args = parser.parse_args()

    root = Path(__file__).resolve().parents[1]
    ipc_dir = root / "package" / "BaldurPlatformIpc"
    pkg_dir = root / "package"
    pwr_src = (ipc_dir / "BaldurPowerMgr.cpp").read_text(encoding="utf-8")

    # Hook low-level rd32/wr32 to deterministic host MMIO emulator; strip Mach-O weak_import
    old_rd = (
        "inline uint32_t rd32(volatile uint8_t *b, uint32_t off)\n{\n"
        "\tuint32_t v = *reinterpret_cast<volatile uint32_t *>(b + off);\n"
        "\t__asm__ volatile(\"dsb ld\" ::: \"memory\");\n"
        "\treturn v;\n}"
    )
    old_wr = (
        "inline void wr32(volatile uint8_t *b, uint32_t off, uint32_t v)\n{\n"
        "\t__asm__ volatile(\"dsb st\" ::: \"memory\");\n"
        "\t*reinterpret_cast<volatile uint32_t *>(b + off) = v;\n"
        "\t__asm__ volatile(\"dsb sy\" ::: \"memory\");\n}"
    )
    assert old_rd in pwr_src and old_wr in pwr_src, "unexpected rd32/wr32 signature in BaldurPowerMgr.cpp"
    instrumented = (
        pwr_src
        .replace("__attribute__((weak_import))", "__attribute__((weak))")
        .replace(old_rd, "inline uint32_t rd32(volatile uint8_t *b, uint32_t off) { return host_mmio_rd32(b, off); }")
        .replace(old_wr, "inline void wr32(volatile uint8_t *b, uint32_t off, uint32_t v) { host_mmio_wr32(b, off, v); }")
    )

    cc = shutil.which("clang") or shutil.which("gcc")
    cxx = shutil.which("clang++") or shutil.which("g++")
    if not cc or not cxx:
        print("no host C/C++ compiler found", file=sys.stderr)
        return 1

    common_flags = ["-O1", "-g", "-Wall", "-Wextra", "-Werror"]
    if args.sanitize:
        common_flags += ["-fsanitize=address,undefined", "-fno-sanitize-recover=all"]

    with tempfile.TemporaryDirectory() as tmp:
        td = Path(tmp)
        (td / "IOKit").mkdir()
        (td / "pexpert").mkdir()
        (td / "IOKit" / "IOLocks.h").write_text(IOKIT_LOCKS_H, encoding="utf-8")
        (td / "IOKit" / "IOLib.h").write_text(IOKIT_LIB_H, encoding="utf-8")
        (td / "IOKit" / "IODeviceMemory.h").write_text(IOKIT_DEVMEM_H, encoding="utf-8")
        (td / "pexpert" / "pexpert.h").write_text(PEXPERT_H, encoding="utf-8")
        (td / "baldur_power_mgr_instrumented.inc").write_text(instrumented, encoding="utf-8")
        harness = td / "test_pon.cpp"
        harness.write_text(HOST_HARNESS_CPP, encoding="utf-8")
        smem_obj = td / "smem.o"
        super_obj = td / "super_ext4.o"
        exe = td / "test_pon"

        inc = [f"-I{td}", f"-I{ipc_dir}", f"-I{pkg_dir}"]
        subprocess.run([cc, "-std=c11", *common_flags, *inc, "-c",
                        str(ipc_dir / "BaldurQcomSmem.c"), "-o", str(smem_obj)], check=True)
        subprocess.run([cc, "-std=c11", *common_flags, *inc, "-c",
                        str(ipc_dir / "BaldurUfsSuperExt4.c"), "-o", str(super_obj)], check=True)
        subprocess.run([cxx, "-std=c++17", *common_flags, *inc,
                        str(harness), str(smem_obj), str(super_obj), "-o", str(exe)], check=True)
        subprocess.run([str(exe)], check=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
