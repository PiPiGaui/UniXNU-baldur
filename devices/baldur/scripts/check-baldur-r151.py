#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host ASan+UBSan verification for R151 freestanding protocol & state machines.

Tests the REAL production sources directly (no duplicated logic):
  1. package/BaldurPlatformIpc/BaldurScmiCpufreqProto.c (CPU Joint DVFS + per-cluster T1)
  2. package/BaldurUsbDp/BaldurBatteryProtocol.h        (PD DEF-PD-01..06 + fast-restore)
  3. package/BaldurAudio/wuji_aw88480_proto.c           (AW882xx 0x2308 SmartPA + ext I2C)
  4. package/BaldurA840/BaldurA840Core.c                (R67 GPUSS smoothing + TSENS5 DDR)
"""
import argparse
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]

ADSP_SLEEP_TEST = r"""
#include <assert.h>
#include <string.h>
#include "wuji_adsp_pas_proto.h"
#include "wuji_qcom_smp2p.h"

static void test_lp0_handover(void) {
    /* Synthetic cmd-db. Deliberately put MC0 before optional LP0. */
    static const char names[][8] = {"lcx.lvl", "lmx.lvl", "MC0", "LP0", "SH0", "SN0"};
    uint8_t db[144 + sizeof(names) / 8 * 24 + 4] = {0};
    db[4] = 0xdb; db[5] = 0x30; db[6] = 0x03; db[7] = 0x0c;
    db[8] = 1; db[12] = 6 * 24; db[14] = 6;
    db[sizeof(db) - 2] = 1;
    for (unsigned i = 0; i < 6; ++i) {
        uint8_t *entry = db + 144 + i * 24;
        memcpy(entry, names[i], 8);
        entry[16] = (uint8_t)(4 * (i + 1));
        if (i < 2) entry[20] = 4;
    }
    struct wuji_adsp_rpmh_plan plan;
    const uint32_t handover = WUJI_ADSP_SMP2P_HANDOVER;
    assert(wuji_adsp_plan_rpmh(db, sizeof(db), &plan) == 0);
    assert(plan.bcm_count == 4 && plan.lp0_addr == 16);
    assert(!wuji_adsp_lp0_release_addr(&plan, handover, false));
    assert(!wuji_adsp_lp0_release_addr(&plan, WUJI_ADSP_SMP2P_READY, true));
    assert(!wuji_adsp_lp0_release_addr(&plan, handover | WUJI_ADSP_SMP2P_FATAL, true));
    const uint32_t addr = wuji_adsp_lp0_release_addr(&plan, handover, true);
    const uint32_t data = WUJI_ADSP_BCM_VOTE_OFF;
    QcomRscLayout layout = qcom_rsc_layout(0x40300);
    QcomRpmhWrite cmd[9];
    assert(qcom_rpmh_active_request(&layout, 1, &addr, &data, 1, cmd, 9) == 9);
    assert(cmd[3].value == 16 && cmd[4].value == 0x40000000 && cmd[6].value == 1);
    db[144 + 3 * 24 + 16] = 12; /* aliases MC0 */
    assert(wuji_adsp_plan_rpmh(db, sizeof(db), &plan) == 0);
    assert(!wuji_adsp_lp0_release_addr(&plan, handover, true));
    db[144 + 3 * 24] = 'X'; /* absent, compact list starts with MC0 */
    assert(wuji_adsp_plan_rpmh(db, sizeof(db), &plan) == 0);
    assert(plan.bcm_count == 3 && plan.bcm[0].address == 12);
    assert(!wuji_adsp_lp0_release_addr(&plan, handover, true));
}

int main(void) {
    test_lp0_handover();
    QcomSmp2p p = {0};
    uint32_t words[QCOM_SMP2P_ITEM_BYTES / 4] = {0};
    assert(wuji_adsp_sleepstate(&p, 0, 1) < 0);
    qcom_smp2p_init_out(&p, words, 0, 2);
    int master = qcom_smp2p_add_entry(&p, "master-kernel");
    int state = qcom_smp2p_add_entry(&p, "sleepstate");
    assert(master == 0 && state == 1);
    assert(qcom_smp2p_update(&p, master, 0xff, 6) == 1);
    assert(qcom_smp2p_update(&p, state, 0xff, 0xa5) == 1);
    assert(wuji_adsp_sleepstate(&p, state, 1) == 1);
    assert(qcom_smp2p_out_value(&p, state) == 0x10a5);
    assert(wuji_adsp_sleepstate(&p, state, 1) == 0);
    assert(wuji_adsp_sleepstate(&p, state, 0) == 1);
    assert(qcom_smp2p_out_value(&p, state) == 0xa5);
    assert(wuji_adsp_sleepstate(&p, state, 0) == 0);
    assert(wuji_adsp_sleepstate(&p, state, 1) == 1);
    assert(wuji_adsp_sleepstate(&p, -1, 1) < 0);
    assert(wuji_adsp_sleepstate(&p, QCOM_SMP2P_MAX_ENTRIES, 0) < 0);
    assert(qcom_smp2p_out_value(&p, state) == 0x10a5);
    QcomSmp2p view = {.in = words};
    assert(!qcom_smp2p_check_in(view.in, 2, 0));
    assert(qcom_smp2p_check_in(view.in, 0, 2) < 0);
    assert(qcom_smp2p_find_in(&view, "sleepstate") == state);
    assert(qcom_smp2p_find_in(&view, "missing") < 0);
    assert(qcom_smp2p_out_value(&p, master) == 6);
    return 0;
}
"""

CPUFREQ_TEST = r"""
#include <assert.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include "BaldurScmiCpufreqProto.h"

static void init_domains(struct wuji_scmi_domain doms[WUJI_SCMI_MAX_DOMAINS]) {
    memset(doms, 0, sizeof(struct wuji_scmi_domain) * WUJI_SCMI_MAX_DOMAINS);
    for (uint32_t d = 0; d < 2; ++d) {
        doms[d].domain_id = d;
        doms[d].opp_count = 20;
        for (uint32_t i = 0; i < 20; ++i) {
            doms[d].opp_perf[i] = 100 + i * 10;
            doms[d].opp_mhz[i]  = (d == 0 ? 1000 : 1200) + i * 150;
        }
        doms[d].cur_idx = 0;
    }
}

int main(void) {
    struct wuji_scmi_domain doms[WUJI_SCMI_MAX_DOMAINS];
    init_domains(doms);
    struct wuji_cpufreq_gov g;
    uint32_t out[WUJI_SCMI_MAX_DOMAINS] = {0, 0};
    uint16_t busy_hi[2] = {900, 900};
    uint16_t busy_mid[2] = {300, 300};
    uint16_t busy_idle[2] = {0, 0};

    /* 1. Default policy=0: no throttling below 110C (R163 110/115/120C); legacy global Tier 1 caps BOTH dom0 and dom1 when hottest >= 110C */
    wuji_cpufreq_gov_init(&g, 3, doms, 2);
    assert(g.joint_policy == 0U && g.tier1_c == 110U);
    g.dom_temp_dc[0] = 950;
    g.dom_temp_dc[1] = 1095;
    wuji_cpufreq_gov_step_ex(&g, doms, 2, 900, 0, 0, 1095, WUJI_THERM_VALID, busy_hi, out);
    assert(g.therm_tier == 0U && g.dom_tier[0] == 0U && g.dom_tier[1] == 0U);
    assert(out[0] == g.max_idx[0] && out[1] == g.max_idx[1]);

    g.dom_temp_dc[0] = 900;
    g.dom_temp_dc[1] = 1105;
    wuji_cpufreq_gov_step_ex(&g, doms, 2, 1000, 0, 0, 1105, WUJI_THERM_VALID, busy_hi, out);
    assert(g.therm_tier == 1U);
    assert(g.dom_tier[0] == 1U && g.dom_tier[1] == 1U);
    assert(out[0] < g.max_idx[0] && out[1] < g.max_idx[1]);

    /* 2. Per-cluster Tier 1 (bit 0): dom1 hot (110.5C), dom0 cool (90C) -> dom0 stays Tier 0! */
    wuji_cpufreq_gov_init(&g, 3, doms, 2);
    g.joint_policy = WUJI_CPU_JOINT_PER_CLUSTER_T1;
    g.dom_temp_dc[0] = 900;
    g.dom_temp_dc[1] = 1105;
    wuji_cpufreq_gov_step_ex(&g, doms, 2, 1000, 0, 0, 1105, WUJI_THERM_VALID, busy_hi, out);
    assert(g.therm_tier == 1U);
    assert(g.dom_tier[1] == 1U);
    assert(g.dom_tier[0] == 0U); /* sibling 110.5 - 6.0 = 104.5 < 110.0 */
    assert(out[0] == g.max_idx[0]);
    assert(out[1] < g.max_idx[1]);

    /* 2b. Sibling coupling (-6.0 C): dom1 at 114.5C -> eff_dc[0]=108.5C (still T0); dom1 at 115.0C -> global T2 hard wall */
    g.dom_temp_dc[0] = 900;
    g.dom_temp_dc[1] = 1145;
    wuji_cpufreq_gov_step_ex(&g, doms, 2, 1100, 0, 0, 1145, WUJI_THERM_VALID, busy_hi, out);
    assert(g.therm_tier == 1U && g.dom_tier[0] == 0U && g.dom_tier[1] == 1U);

    g.dom_temp_dc[0] = 900;
    g.dom_temp_dc[1] = 1150;
    wuji_cpufreq_gov_step_ex(&g, doms, 2, 1200, 0, 0, 1150, WUJI_THERM_VALID, busy_hi, out);
    assert(g.therm_tier == 2U && g.dom_tier[0] == 2U && g.dom_tier[1] == 2U);

    /* 2c. Per-domain R95 dom_hold_cool prevents dom1 from relaxing below Tier 1 (and runtime tier1_c=70 & 120 work) */
    wuji_cpufreq_gov_init(&g, 3, doms, 2);
    g.joint_policy = WUJI_CPU_JOINT_PER_CLUSTER_T1;
    g.tier1_c = 70U;
    g.dom_temp_dc[0] = 600;
    g.dom_temp_dc[1] = 710;
    wuji_cpufreq_gov_step_ex(&g, doms, 2, 2000, 0, 0, 710, WUJI_THERM_VALID, busy_hi, out);
    assert(g.dom_tier[1] == 1U && g.dom_tier[0] == 0U);
    g.dom_temp_dc[1] = 650;
    g.dom_hold_cool[1] = 1U;
    wuji_cpufreq_gov_step_ex(&g, doms, 2, 2100, 0, 0, 650, WUJI_THERM_VALID, busy_hi, out);
    assert(g.dom_tier[1] == 1U);
    g.dom_hold_cool[1] = 0U;
    wuji_cpufreq_gov_step_ex(&g, doms, 2, 2200, 0, 0, 650, WUJI_THERM_VALID, busy_hi, out);
    assert(g.dom_tier[1] == 0U);

    /* 2c-max: R169 tier1_c=114 -> trips 114/117/120 C (strictly <= 120C die wall); >114 clamps to 110/115/120 */
    {
        int32_t tr[3];
        wuji_therm_compute_trips(114U, tr);
        assert(tr[0] == 1140 && tr[1] == 1170 && tr[2] == 1200);
        wuji_therm_compute_trips(120U, tr);
        assert(tr[0] == 1100 && tr[1] == 1150 && tr[2] == 1200);
        wuji_cpufreq_gov_init(&g, 3, doms, 2);
        g.tier1_c = 114U;
        g.dom_temp_dc[0] = 1130; g.dom_temp_dc[1] = 1135;
        wuji_cpufreq_gov_step_ex(&g, doms, 2, 2210, 0, 0, 1135, WUJI_THERM_VALID, busy_hi, out);
        assert(g.therm_tier == 0U && out[0] == g.max_idx[0] && out[1] == g.max_idx[1]);
        g.dom_temp_dc[1] = 1200;
        wuji_cpufreq_gov_step_ex(&g, doms, 2, 2220, 0, 0, 1200, WUJI_THERM_VALID, busy_hi, out);
        assert(g.therm_tier == 3U);
    }

    /* 2d. Emergency / 120C / Limited / unmeasured are always hard walls (and Battery T3 -> OPP0) */
    wuji_cpufreq_gov_init(&g, 3, doms, 2);
    g.dom_temp_dc[0] = 500;
    g.dom_temp_dc[1] = 500;
    wuji_cpufreq_gov_step_ex(&g, doms, 2, 2250, 0, 0, 1200, WUJI_THERM_VALID, busy_hi, out);
    assert(g.therm_tier == 3U && g.dom_tier[0] == 3U && g.dom_tier[1] == 3U);
    wuji_cpufreq_gov_step_ex(&g, doms, 2, 2260, 0, 0, 1200, WUJI_THERM_VALID | WUJI_THERM_ON_BATTERY, busy_hi, out);
    assert(g.therm_tier == 3U && out[0] == 0U && out[1] == 0U);
    wuji_cpufreq_gov_init(&g, 3, doms, 2);
    wuji_cpufreq_gov_step_ex(&g, doms, 2, 2300, 0, 0, 500, WUJI_THERM_VALID | WUJI_THERM_EMERGENCY, busy_hi, out);
    assert(g.therm_tier == 3U && g.dom_tier[0] == 3U && g.dom_tier[1] == 3U);

    /* 3. Display activity boost (bit 1): smooth ramp at busy=300 (>=60%/50%) and full at busy=500 (>=65%/60%) */
    wuji_cpufreq_gov_init(&g, 3, doms, 2);
    g.joint_policy = WUJI_CPU_JOINT_DISP_BOOST;
    g.dom_temp_dc[0] = 500; g.dom_temp_dc[1] = 500;
    wuji_cpufreq_gov_step_ex(&g, doms, 2, 3000, 0, 0, 500, WUJI_THERM_VALID | WUJI_THERM_EXT_ACTIVE, busy_mid, out);
    assert(out[0] >= (g.max_idx[0] * 60U) / 100U);
    assert(out[1] >= (g.max_idx[1] * 50U) / 100U);
    uint16_t busy_500[2] = {500, 500};
    wuji_cpufreq_gov_step_ex(&g, doms, 2, 3020, 0, 0, 500, WUJI_THERM_VALID | WUJI_THERM_EXT_ACTIVE, busy_500, out);
    assert(out[0] >= (g.max_idx[0] * 65U) / 100U);
    assert(out[1] >= (g.max_idx[1] * 60U) / 100U);

    /* Idle busy=0 + no touch -> no display boost pin */
    wuji_cpufreq_gov_init(&g, 3, doms, 2);
    g.joint_policy = WUJI_CPU_JOINT_DISP_BOOST;
    wuji_cpufreq_gov_step_ex(&g, doms, 2, 4000, 0, 0, 500, WUJI_THERM_VALID | WUJI_THERM_EXT_ACTIVE, busy_idle, out);
    assert(out[0] < (g.max_idx[0] * 65U) / 100U);

    /* Screen off clears display hold and ignores busy */
    wuji_cpufreq_gov_step_ex(&g, doms, 2, 4050, 0, 0, 500, WUJI_THERM_VALID | WUJI_THERM_SCREEN_OFF | WUJI_THERM_EXT_ACTIVE, busy_hi, out);
    assert(g.disp_hold_until_ms == 0ULL && g.ext_hold_until_ms == 0ULL && g.batt_small_unlocked == 0U);

    /* 4. R161 AC/Bypass aggressive dual-cluster profile (default when !ON_BATTERY && !LEGACY) */
    {
        wuji_cpufreq_gov_init(&g, 3, doms, 2);
        assert(g.batt_small_cap_pct == 65U);
        g.dom_temp_dc[0] = 500; g.dom_temp_dc[1] = 500;
        uint16_t busy_ac[2] = {550, 500};
        wuji_cpufreq_gov_step_ex(&g, doms, 2, 5000, 0, 0, 500, WUJI_THERM_VALID, busy_ac, out);
        assert(g.eff_power_mode == WUJI_SCHED_PROFILE_AC);
        assert(out[0] == g.max_idx[0] && out[1] == g.max_idx[1]); /* hi_busy 550/500 jumps straight to 100% */
        /* Idle stays at OPP0 even on AC */
        wuji_cpufreq_gov_init(&g, 3, doms, 2);
        g.dom_temp_dc[0] = 500; g.dom_temp_dc[1] = 500;
        wuji_cpufreq_gov_step_ex(&g, doms, 2, 5100, 0, 0, 500, WUJI_THERM_VALID, busy_idle, out);
        assert(out[0] == 0U && out[1] == 0U);
    }

    /* 5. R161 Battery profile: cap small cluster (65%), keep Prime full-speed, auto-unlock for FPS */
    {
        wuji_cpufreq_gov_init(&g, 3, doms, 2);
        g.joint_policy = WUJI_CPU_JOINT_MASK;
        g.dom_temp_dc[0] = 500; g.dom_temp_dc[1] = 500;
        const uint32_t expected_cap = (g.max_idx[0] * 65U) / 100U;
        /* 5a. Background heavy on small, Prime idle -> small capped at 65%, NOT unlocked */
        uint16_t busy_bg[2] = {900, 100};
        wuji_cpufreq_gov_step_ex(&g, doms, 2, 6000, 0, 0, 500, WUJI_THERM_VALID | WUJI_THERM_ON_BATTERY, busy_bg, out);
        assert(g.eff_power_mode == WUJI_SCHED_PROFILE_BATTERY);
        assert(g.batt_small_unlocked == 0U);
        assert(out[0] <= expected_cap && out[0] == expected_cap);
        /* 5b. Idle on battery -> OPP0 on both clusters */
        wuji_cpufreq_gov_init(&g, 3, doms, 2);
        g.joint_policy = WUJI_CPU_JOINT_MASK;
        g.dom_temp_dc[0] = 500; g.dom_temp_dc[1] = 500;
        wuji_cpufreq_gov_step_ex(&g, doms, 2, 6100, 0, 0, 500, WUJI_THERM_VALID | WUJI_THERM_ON_BATTERY, busy_idle, out);
        assert(out[0] == 0U && out[1] == 0U);
        /* 5c. Frame-rate-first escape hatch: Prime busy >= 650 + EXT_ACTIVE -> small IMMEDIATELY unlocks to 100% */
        uint16_t busy_fps[2] = {800, 700};
        wuji_cpufreq_gov_step_ex(&g, doms, 2, 6200, 0, 0, 500,
                                 WUJI_THERM_VALID | WUJI_THERM_ON_BATTERY | WUJI_THERM_EXT_ACTIVE, busy_fps, out);
        assert(g.batt_small_unlocked == 1U);
        assert(out[0] == g.max_idx[0] && out[1] == g.max_idx[1]);
        /* Hold stays active inside 200 ms window */
        wuji_cpufreq_gov_step_ex(&g, doms, 2, 6350, 0, 0, 500,
                                 WUJI_THERM_VALID | WUJI_THERM_ON_BATTERY, busy_bg, out);
        assert(g.batt_small_unlocked == 1U && out[0] == g.max_idx[0]);
        /* After 200 ms with Prime idle, cap re-engages cleanly */
        wuji_cpufreq_gov_step_ex(&g, doms, 2, 6450, 0, 0, 500,
                                 WUJI_THERM_VALID | WUJI_THERM_ON_BATTERY, busy_bg, out);
        assert(g.batt_small_unlocked == 0U && out[0] == expected_cap);
        /* 5d. Prime >= 850 alone unlocks small cluster too */
        uint16_t busy_p850[2] = {800, 860};
        wuji_cpufreq_gov_step_ex(&g, doms, 2, 6600, 0, 0, 500,
                                 WUJI_THERM_VALID | WUJI_THERM_ON_BATTERY, busy_p850, out);
        assert(g.batt_small_unlocked == 1U && out[0] == g.max_idx[0] && out[1] == g.max_idx[1]);
        /* 5e. Thermal wall >= 110C clears battery unlock hold AND overrides cap strictly */
        g.dom_temp_dc[0] = 1105; g.dom_temp_dc[1] = 1105;
        wuji_cpufreq_gov_step_ex(&g, doms, 2, 6650, 0, 0, 1105,
                                 WUJI_THERM_VALID | WUJI_THERM_ON_BATTERY | WUJI_THERM_EXT_ACTIVE, busy_fps, out);
        assert(g.therm_tier == 1U && g.batt_small_unlocked == 0U && g.batt_unlock_until_ms == 0ULL &&
               out[0] <= (g.max_idx[0] * 70U) / 100U && out[1] <= (g.max_idx[1] * 55U) / 100U);
        /* 5f. Custom small-core cap bounds (0->65, 10->40, 150->100, 50->50) */
        wuji_cpufreq_gov_init(&g, 3, doms, 2);
        g.dom_temp_dc[0] = 500; g.dom_temp_dc[1] = 500;
        g.batt_small_cap_pct = 10U;
        wuji_cpufreq_gov_step_ex(&g, doms, 2, 7000, 0, 0, 500, WUJI_THERM_VALID | WUJI_THERM_ON_BATTERY, busy_bg, out);
        assert(out[0] == (g.max_idx[0] * 40U) / 100U);
        g.batt_small_cap_pct = 150U;
        wuji_cpufreq_gov_step_ex(&g, doms, 2, 7050, 0, 0, 500, WUJI_THERM_VALID | WUJI_THERM_ON_BATTERY, busy_bg, out);
        assert(out[0] == g.max_idx[0]);
        g.batt_small_cap_pct = 50U;
        wuji_cpufreq_gov_step_ex(&g, doms, 2, 7100, 0, 0, 500, WUJI_THERM_VALID | WUJI_THERM_ON_BATTERY, busy_bg, out);
        assert(out[0] == (g.max_idx[0] * 50U) / 100U);
        /* 5g. Screen off clears unlock hold AND still clamps saturated E-core to battery cap */
        g.cur_idx[0] = g.max_idx[0];
        wuji_cpufreq_gov_step_ex(&g, doms, 2, 7150, 0, 0, 500,
                                 WUJI_THERM_VALID | WUJI_THERM_ON_BATTERY | WUJI_THERM_SCREEN_OFF, busy_fps, out);
        assert(g.batt_small_unlocked == 0U && g.batt_unlock_until_ms == 0ULL &&
               out[0] <= (g.max_idx[0] * 50U) / 100U);
        /* A stream has a finite floor while blanked, and releases it. */
        g.cur_idx[0] = g.cur_idx[1] = 0U;
        const uint32_t off = WUJI_THERM_VALID | WUJI_THERM_SCREEN_OFF | WUJI_THERM_ON_BATTERY;
        wuji_cpufreq_gov_step_ex(&g, doms, 2, 7200, 0, 0, 500,
                                 off | WUJI_CPU_CAMERA_CONVERT, busy_bg, out);
        assert(out[0] == (g.max_idx[0] + 2) / 3 && out[1] == (g.max_idx[1] + 2) / 3);
        wuji_cpufreq_gov_step_ex(&g, doms, 2, 7300, 0, 0, 500, off, busy_bg, out);
        assert(out[0] == 0U && out[1] == 0U);
        wuji_cpufreq_gov_step_ex(&g, doms, 2, 7400, 0, 0, 500, off | WUJI_CPU_VM, busy_bg, out);
        assert(out[0] == (g.max_idx[0] + 2) / 3 && out[1] == (g.max_idx[1] + 2) / 3);
        wuji_cpufreq_gov_step_ex(&g, doms, 2, 7500, 0, 0, 500, off, busy_bg, out);
        assert(out[0] == 0U && out[1] == 0U);
        wuji_cpufreq_gov_step_ex(&g, doms, 2, 7600, 0, 0, 500, off | WUJI_CPU_VIDEO_SETUP, busy_bg, out);
        assert(out[0] == (g.max_idx[0] + 2) / 3 && out[1] == (g.max_idx[1] + 2) / 3);
        wuji_cpufreq_gov_step_ex(&g, doms, 2, 7700, 0, 0, 500, off, busy_bg, out);
        assert(out[0] == 0U && out[1] == 0U);
        /* 5h. Legacy R160 profile flag reports mode=3 and matches R160 threshold */
        wuji_cpufreq_gov_init(&g, 3, doms, 2);
        g.dom_temp_dc[0] = 500; g.dom_temp_dc[1] = 500;
        wuji_cpufreq_gov_step_ex(&g, doms, 2, 8000, 0, 0, 500,
                                 WUJI_THERM_VALID | WUJI_THERM_PROFILE_LEGACY, busy_bg, out);
        assert(g.eff_power_mode == WUJI_SCHED_PROFILE_LEGACY && out[0] == g.max_idx[0]);
        /* 5i. R163 Battery E-core video decode unlock (850 enter / 550 renew, tied to DISP_ACTIVE only) */
        wuji_cpufreq_gov_init(&g, 3, doms, 2);
        g.joint_policy = WUJI_CPU_JOINT_MASK;
        const uint32_t bat = WUJI_THERM_VALID | WUJI_THERM_ON_BATTERY;
        const uint32_t frame = bat | WUJI_THERM_DISP_ACTIVE;
        uint16_t e[2] = {849, 0};
        wuji_cpufreq_gov_step_ex(&g, doms, 2, 9000, 0, 0, 500, frame, e, out);
        assert(!g.batt_small_unlocked && out[0] == expected_cap);
        e[0] = 850;
        wuji_cpufreq_gov_step_ex(&g, doms, 2, 9010, 0, 0, 500, bat, e, out);
        assert(g.batt_unlock_until_ms == 9200 && out[0] == g.max_idx[0]);
        e[0] = 549;
        wuji_cpufreq_gov_step_ex(&g, doms, 2, 9020, 0, 0, 500, frame, e, out);
        assert(g.batt_unlock_until_ms == 9200);
        e[0] = 550;
        wuji_cpufreq_gov_step_ex(&g, doms, 2, 9030, 0, 0, 500, frame, e, out);
        assert(g.batt_unlock_until_ms == 9230);
        e[0] = 1000;
        wuji_cpufreq_gov_step_ex(&g, doms, 2, 9230, 0, 0, 500, bat, e, out);
        assert(g.batt_small_unlocked && out[0] == g.max_idx[0]);
        wuji_cpufreq_gov_step_ex(&g, doms, 2, 9231, 0, 0, 500, bat | WUJI_THERM_EXT_ACTIVE, e, out);
        assert(!g.batt_small_unlocked && out[0] == expected_cap);
    }

    /* 6. R170 Low Power Mode (WUJI_THERM_LOW_POWER): 50% Perf / 65% Prime caps, 75% saturated unlock, no peak burst, faster step-down */
    {
        wuji_cpufreq_gov_init(&g, 3, doms, 2);
        g.joint_policy = WUJI_CPU_JOINT_MASK;
        g.dom_temp_dc[0] = 500; g.dom_temp_dc[1] = 500;
        const uint32_t lpm_flags = WUJI_THERM_VALID | WUJI_THERM_ON_BATTERY | WUJI_THERM_LOW_POWER | WUJI_THERM_DISP_ACTIVE;
        const uint32_t lpm_d0 = (g.max_idx[0] * 50U) / 100U;
        const uint32_t lpm_d0_sat = (g.max_idx[0] * 75U) / 100U;
        const uint32_t lpm_d1 = (g.max_idx[1] * 65U) / 100U;

        /* 6a. High load + touch event: peak_until_ms stays 0, Perf <= 50%, Prime <= 65% */
        uint16_t busy_lpm[2] = {950, 800};
        wuji_cpufreq_gov_step_ex(&g, doms, 2, 10000, 1, 10, 500, lpm_flags, busy_lpm, out);
        assert(g.peak_until_ms[0] == 0ULL && g.peak_until_ms[1] == 0ULL);
        assert(g.batt_small_unlocked == 0U);
        assert(out[0] == lpm_d0 && out[1] == lpm_d1);

        /* 6b. Prime saturated (>= 900) + DISP_ACTIVE -> unlocks Perf to 75% (not 100%), Prime still <= 65% */
        uint16_t busy_sat[2] = {950, 920};
        wuji_cpufreq_gov_step_ex(&g, doms, 2, 10020, 1, 10, 500, lpm_flags, busy_sat, out);
        assert(g.batt_small_unlocked == 1U);
        assert(out[0] == lpm_d0_sat && out[1] == lpm_d1);

        /* 6c. Faster step-down (50 ms cadence, step=4 when busy < 350) */
        g.cur_idx[0] = lpm_d0; g.cur_idx[1] = lpm_d1;
        g.last_step_down_ms = 10020ULL;
        g.batt_unlock_until_ms = 0ULL;
        uint16_t busy_cool[2] = {100, 100};
        wuji_cpufreq_gov_step_ex(&g, doms, 2, 10070, 1, 10, 500, WUJI_THERM_VALID | WUJI_THERM_ON_BATTERY | WUJI_THERM_LOW_POWER, busy_cool, out);
        assert(out[0] == (lpm_d0 > 4U ? lpm_d0 - 4U : 0U));
        assert(out[1] == (lpm_d1 > 4U ? lpm_d1 - 4U : 0U));

        /* 6d. Thermal Tier 2 (42% Prime) & Tier 3 (OPP0 on battery) strictly override LPM caps */
        g.dom_temp_dc[0] = 1155; g.dom_temp_dc[1] = 1155;
        wuji_cpufreq_gov_step_ex(&g, doms, 2, 10100, 1, 10, 1155, lpm_flags, busy_sat, out);
        assert(g.therm_tier == 2U && out[1] <= (g.max_idx[1] * 42U) / 100U);
        g.dom_temp_dc[0] = 1205; g.dom_temp_dc[1] = 1205;
        wuji_cpufreq_gov_step_ex(&g, doms, 2, 10150, 1, 10, 1205,
                                 lpm_flags | WUJI_CPU_CAMERA_CONVERT, busy_sat, out);
        assert(g.therm_tier == 3U && out[0] == 0U && out[1] == 0U);
    }

    puts("PASS CPUFREQ Joint DVFS + R161 AC/Battery + R170 Low Power Mode (50%/65% caps, 75% sat-unlock, thermal wall)");
    return 0;
}
"""

BATTERY_TEST = r"""
#include <cassert>
#include <climits>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include "BaldurBatteryProtocol.h"

static void set_base(BaldurBatteryProtocol &p, int fcc, int max_fcc, int temp, int ma, int uv, int adapter) {
    p.valid = (1u << BaldurBatteryProtocol::Count) - 1u;
    p.raw[BaldurBatteryProtocol::Capacity]    = 8000u;
    p.raw[BaldurBatteryProtocol::Status]      = 1u; /* charging */
    p.raw[BaldurBatteryProtocol::Online]      = 1u;
    p.raw[BaldurBatteryProtocol::Voltage]     = 4200000u;
    p.raw[BaldurBatteryProtocol::Current]     = uint32_t(-ma * 1000);
    p.raw[BaldurBatteryProtocol::Temperature] = uint32_t(temp);
    p.raw[BaldurBatteryProtocol::UsbVoltage]  = uint32_t(uv);
    p.raw[BaldurBatteryProtocol::UsbCurrent]  = 3000000u;
    p.raw[BaldurBatteryProtocol::UsbType]     = 1u;
    p.raw[BaldurBatteryProtocol::Adapter]     = uint32_t(adapter);
    p.raw[BaldurBatteryProtocol::Maximum]     = uint32_t(max_fcc);
    p.raw[BaldurBatteryProtocol::Limit]       = uint32_t(fcc);
    p.percent    = 80;
    p.charging   = 1;
    p.external   = 1;
    p.millivolts = 4200;
    p.milliamps  = ma;
}

static int dummy_send(const void *, uint32_t) { return 0; }

int main() {
    /* 1. DEF-PD-01: hot-reset orphan 100 mA FCC automatically recovered to firmware max */
    {
        BaldurBatteryProtocol p = {};
        p.enabled = true;
        p.path = 1;
        set_base(p, 100000, 5000000, 3000, 0, 9000000, 8);
        const char *st = p.policy();
        assert(strcmp(st, "restoring") == 0);
        assert(p.bootChecked);
        assert(p.saved == 5000000u);
        assert(p.pending == 5000000u);
    }

    /* 2. DEF-PD-02: JEITA lowered max clamps restore target */
    {
        BaldurBatteryProtocol p = {};
        p.enabled = true;
        p.path = 1;
        p.ownerPath = 1;
        p.bootChecked = true;
        p.saved = 5000000u;
        p.restoring = true;
        set_base(p, 100000, 3200000, 4400, 0, 9000000, 8);
        const char *st = p.policy();
        assert(strcmp(st, "restoring") == 0);
        assert(p.pending == 3200000u);
    }

    /* 3. Fast-restore on heavy discharge (<-500 mA) triggers in 1 poll + exponential cooldown */
    {
        BaldurBatteryProtocol p = {};
        p.enabled = true;
        p.path = 1;
        p.ownerPath = 1;
        p.bootChecked = true;
        p.saved = 5000000u;
        set_base(p, 100000, 5000000, 3000, -600, 9000000, 8);
        const char *st = p.policy();
        assert(strcmp(st, "restoring") == 0);
        assert(p.deficit == 3u && p.deficitTrips == 1u && p.cooldown == 12u);
        assert(p.pending == 5000000u);
    }

    /* 4. 3 deficit trips -> adapter-weak latch until sink changes */
    {
        BaldurBatteryProtocol p = {};
        p.enabled = true;
        p.path = 1;
        p.bootChecked = true;
        p.deficitTrips = 3u;
        set_base(p, 5000000, 5000000, 3000, 1200, 9000000, 8);
        assert(strcmp(p.policy(), "adapter-weak") == 0);
        assert(p.pending == 0u);
        /* Sink change clears deficitTrips */
        p.tick(1, dummy_send, true, 2u);
        assert(p.deficitTrips == 0u);
    }

    /* 5. Dual PD sinks (path == 3) rejected as no-fast-pd and forces restore if held */
    {
        BaldurBatteryProtocol p = {};
        p.enabled = true;
        p.path = 3;
        p.bootChecked = true;
        set_base(p, 5000000, 5000000, 3000, 1200, 9000000, 8);
        assert(strcmp(p.policy(), "no-fast-pd") == 0);
        p.saved = 5000000u;
        p.ownerPath = 1u;
        set_base(p, 100000, 5000000, 3000, 0, 9000000, 8);
        assert(strcmp(p.policy(), "restoring") == 0);
    }

    /* 6. R162: physical detach (path==0, heavy discharge <-500 mA) must NOT incur fake cooldown */
    {
        BaldurBatteryProtocol p = {};
        p.enabled = true;
        p.path = 0;
        p.ownerPath = 1;
        p.bootChecked = true;
        p.saved = 5000000u;
        set_base(p, 100000, 5000000, 3000, -1800, 0, 0);
        p.external = 0; p.charging = 0;
        p.raw[BaldurBatteryProtocol::Online] = 0u;
        const char *st = p.policy();
        assert(strcmp(st, "restoring") == 0);
        assert(p.deficit == 0u && p.deficitTrips == 0u && p.cooldown == 0u);
    }

    /* 7. R171 bypass SoC threshold (<50% screen-on normal fast charge, >=50% bypass, 2% hysteresis, <80% screen-off) */
    {
        /* auto disabled or unknown SoC never enables bypass */
        assert(!baldur_pd_should_enable(false, 50, 80, false, false));
        assert(!baldur_pd_should_enable(true, 50, -1, false, false));
        assert(!baldur_pd_should_enable(true, 0, -1, false, false));
        /* Screen ON, default minPct=50: <50% normal fast charge, >=50% engages bypass */
        assert(!baldur_pd_should_enable(true, 50, 13, false, false));
        assert(!baldur_pd_should_enable(true, 50, 49, false, false));
        assert(baldur_pd_should_enable(true, 50, 50, false, false));
        assert(baldur_pd_should_enable(true, 50, 80, false, false));
        /* Hysteresis while already holding at 50%: 49% & 48% stay holding; 47% drops back to fast charge */
        assert(baldur_pd_should_enable(true, 50, 49, false, true));
        assert(baldur_pd_should_enable(true, 50, 48, false, true));
        assert(!baldur_pd_should_enable(true, 50, 47, false, true));
        /* Screen OFF overnight: charges to max(80, minPct)=80% before engaging bypass */
        assert(!baldur_pd_should_enable(true, 50, 50, true, false));
        assert(!baldur_pd_should_enable(true, 50, 79, true, false));
        assert(baldur_pd_should_enable(true, 50, 80, true, false));
        assert(baldur_pd_should_enable(true, 50, 78, true, true));
        assert(!baldur_pd_should_enable(true, 50, 77, true, true));
        /* Custom minPct=90 raises both screen-on and screen-off thresholds to 90% */
        assert(!baldur_pd_should_enable(true, 90, 85, false, false));
        assert(!baldur_pd_should_enable(true, 90, 85, true, false));
        assert(baldur_pd_should_enable(true, 90, 90, true, false));
        /* minPct=0 preserves legacy always-bypass on screen ON, still keeps 80% overnight on screen OFF */
        assert(baldur_pd_should_enable(true, 0, 15, false, false));
        assert(!baldur_pd_should_enable(true, 0, 79, true, false));
        assert(baldur_pd_should_enable(true, 0, 80, true, false));
    }

    puts("PASS BATTERY PD Protocol (DEF-PD-01 orphan recovery, DEF-PD-02 JEITA clamp, <-500mA fast-restore, adapter-weak, sinks==3, detach-no-cooldown, R171 <50% fast-charge)");
    return 0;
}
"""

AUDIO_TEST = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "wuji_aw88480_proto.h"

/* Assert that external I2C4 routing never touches direct GENI SE4 / GCC_52008 fallback */
volatile uint32_t baldur_gcc_52008_owner = 0U;
int wuji_geni_i2c_init(struct wuji_geni_i2c *g) {
    (void)g; abort();
}
int wuji_geni_i2c_set_bus_khz(struct wuji_geni_i2c *i2c, uint32_t khz) {
    (void)i2c; (void)khz; abort();
}
int wuji_geni_i2c_write(struct wuji_geni_i2c *i2c, uint8_t addr, const uint8_t *tx, size_t len) {
    (void)i2c; (void)addr; (void)tx; (void)len; abort();
}
int wuji_geni_i2c_write_read(struct wuji_geni_i2c *i2c, uint8_t addr,
                             const uint8_t *tx, size_t tx_len, uint8_t *rx, size_t rx_len) {
    (void)i2c; (void)addr; (void)tx; (void)tx_len; (void)rx; (void)rx_len; abort();
}

struct mock_pa {
    uint16_t regs[2][256];
    unsigned ext_ensures, ext_reads, ext_writes;
    uint32_t tlmm_io[2];
};

static int pa_idx(uint8_t addr) {
    if (addr == WUJI_AW88480_ADDR_LEFT)  return 0;
    if (addr == WUJI_AW88480_ADDR_RIGHT) return 1;
    return -1;
}

static int mock_ensure(void *ctx, uint32_t khz) {
    struct mock_pa *m = (struct mock_pa *)ctx;
    assert(khz == 400U);
    m->ext_ensures++;
    return 0;
}

static int mock_r16(void *ctx, uint8_t addr, uint8_t reg, uint16_t *out) {
    struct mock_pa *m = (struct mock_pa *)ctx;
    int idx = pa_idx(addr);
    assert(idx >= 0);
    m->ext_reads++;
    if (reg == WUJI_AW88480_REG_ID) {
        *out = WUJI_AW88480_CHIP_ID;
        return 0;
    }
    if (reg == WUJI_AW88480_REG_SYSST) {
        *out = WUJI_AW88480_SYSST_FULL_READY;
        return 0;
    }
    *out = m->regs[idx][reg];
    return 0;
}

static int mock_w16(void *ctx, uint8_t addr, uint8_t reg, uint16_t val) {
    struct mock_pa *m = (struct mock_pa *)ctx;
    int idx = pa_idx(addr);
    assert(idx >= 0);
    m->ext_writes++;
    m->regs[idx][reg] = val;
    return 0;
}

static void mock_delay(void *ctx, uint32_t us) { (void)ctx; (void)us; }

static uint32_t rst_rd(void *ctx, uint32_t off) {
    uint32_t *slot = (uint32_t *)ctx;
    return (off == WUJI_AUD_TLMM_IO_OFF) ? *slot : 0U;
}
static void rst_wr(void *ctx, uint32_t off, uint32_t val) {
    uint32_t *slot = (uint32_t *)ctx;
    if (off == WUJI_AUD_TLMM_IO_OFF) *slot = val;
}

int main(void) {
    /* Hardware invariants (TB323FU) */
    assert(WUJI_AW88480_ADDR_LEFT  == 0x34U);
    assert(WUJI_AW88480_ADDR_RIGHT == 0x37U);
    assert(WUJI_AW88480_CHIP_ID    == 0x2308U);
    assert(WUJI_AUD_GPIO_RST_L     == 114U);
    assert(WUJI_AUD_GPIO_RST_R     == 71U);
    assert(WUJI_AUD_TLMM_PA        == 0x0F100000ULL);
    assert(WUJI_AW88480_MIN_ATTEN_CAP == 48U);

    /* Safety attenuation floor & volume curve */
    assert(wuji_aw88480_clamp_atten(0U)   == 48U);
    assert(wuji_aw88480_clamp_atten(47U)  == 48U);
    assert(wuji_aw88480_clamp_atten(48U)  == 48U);
    assert(wuji_aw88480_clamp_atten(9999U)== WUJI_AW88480_VOL_MUTE);
    assert(wuji_aw88480_vol_pct_to_atten(0U)   == WUJI_AW88480_VOL_MUTE);
    assert(wuji_aw88480_vol_pct_to_atten(100U) == 48U);

    /* External I2C4 orchestrator bring-up, start, volume/mute, stop */
    struct mock_pa m;
    memset(&m, 0, sizeof(m));
    struct wuji_aw88480_hw hw;
    struct wuji_aw88480_hw_ops ops;
    memset(&ops, 0, sizeof(ops));
    ops.tlmm_rst_l.ctx  = &m.tlmm_io[0]; ops.tlmm_rst_l.rd32 = rst_rd; ops.tlmm_rst_l.wr32 = rst_wr;
    ops.tlmm_rst_r.ctx  = &m.tlmm_io[1]; ops.tlmm_rst_r.rd32 = rst_rd; ops.tlmm_rst_r.wr32 = rst_wr;
    ops.delay_us        = mock_delay;
    ops.ext_i2c_ctx     = &m;
    ops.ext_i2c_ensure  = mock_ensure;
    ops.ext_reg_read16  = mock_r16;
    ops.ext_reg_write16 = mock_w16;

    wuji_aw88480_hw_init_struct(&hw, &ops);
    assert(wuji_aw88480_hw_bringup(&hw, false, NULL, 0, 32U) == 0);
    assert(hw.ext_i2c_active);
    assert(hw.ready_mask == WUJI_AUD_CH_BOTH);
    assert(m.ext_ensures >= 1U && m.ext_reads >= 2U && m.ext_writes >= 4U);
    assert((m.tlmm_io[0] & WUJI_AUD_TLMM_IO_OUT_BIT) != 0U);
    assert((m.tlmm_io[1] & WUJI_AUD_TLMM_IO_OUT_BIT) != 0U);

    assert(wuji_aw88480_hw_start_amps(&hw) == 0);
    assert(hw.left.state == WUJI_AW88480_ST_RUNNING && hw.right.state == WUJI_AW88480_ST_RUNNING);
    assert(wuji_aw88480_hw_set_volume(&hw, 100U) == 0);
    assert(hw.left.cur_atten == 48U && hw.right.cur_atten == 48U);
    assert(wuji_aw88480_hw_set_mute(&hw, true) == 0);
    assert(hw.muted && (m.regs[0][WUJI_AW88480_REG_SYSCTRL] & WUJI_AW88480_SYSCTRL_HMUTE));
    assert(wuji_aw88480_hw_stop_amps(&hw) == 0);
    assert((m.regs[0][WUJI_AW88480_REG_SYSCTRL] & WUJI_AW88480_SYSCTRL_PWDN) != 0U);

    /* R156: Synthetic AW_CFG_HDR_VER_0_0_0_1 (64B DDEs, TB323FU AW88461 PID 0x2308) parser + apply */
    {
        uint8_t acf[80 + 3 * 64 + 3 * (64 + 6 * 4)];
        memset(acf, 0, sizeof(acf));
        /* Header: ddt_num=3 @0x38, hdr_off=80 @0x3C, hdr_ver=0x00000001 @0x40 */
        acf[0x38] = 3; acf[0x3C] = 80; acf[0x40] = 1;
        const uint32_t sub_sz = 64 + 6 * 4;
        const uint32_t sub_offs[3] = { 80 + 3 * 64, 80 + 3 * 64 + sub_sz, 80 + 3 * 64 + 2 * sub_sz };
        const uint16_t dde_dev[3]  = { 0, 0, 1 };
        const uint16_t dde_prof[3] = { 10 /* Voice - skip */, 0 /* Left Music */, 0 /* Right Music */ };
        for (int i = 0; i < 3; ++i) {
            uint8_t *d = acf + 80 + i * 64;
            d[0] = 2; /* AW_DEV_TYPE_ID */
            memcpy(d + 4, "aw88461", 7);
            d[0x14] = (uint8_t)(dde_dev[i] & 0xFF); d[0x15] = (uint8_t)(dde_dev[i] >> 8);
            d[0x1A] = (uint8_t)(dde_prof[i] & 0xFF); d[0x1B] = (uint8_t)(dde_prof[i] >> 8);
            d[0x1C] = 4; /* ACF_SEC_TYPE_HDR_REG */
            d[0x20] = (uint8_t)(sub_sz & 0xFF); d[0x21] = (uint8_t)(sub_sz >> 8);
            d[0x24] = (uint8_t)(sub_offs[i] & 0xFF); d[0x25] = (uint8_t)(sub_offs[i] >> 8);
            uint8_t *s = acf + sub_offs[i];
            s[0x08] = 0; /* DATA_TYPE_REGISTER */
            s[0x20] = 2; /* reg_byte_len */
            s[0x24] = 2; /* data_byte_len */
            s[0x3C] = 6; /* reg_num (5 valid + 0xFF sentinel) */
            const uint16_t pairs[6][2] = {
                { 0x04, 0xF240 },
                { 0x05, 0xC00B },
                { 0x08, (uint16_t)(i == 0 ? 0x1111 : (i == 1 ? 0x4550 : 0x4558)) },
                { 0x5E, 0x0651 },
                { 0x60, 0xCB12 },
                { 0xFF, 0x0000 }, /* AW_REG_NONE sentinel - must be skipped! */
            };
            for (int j = 0; j < 6; ++j) {
                s[64 + j * 4 + 0] = (uint8_t)(pairs[j][0] & 0xFF);
                s[64 + j * 4 + 1] = (uint8_t)(pairs[j][0] >> 8);
                s[64 + j * 4 + 2] = (uint8_t)(pairs[j][1] & 0xFF);
                s[64 + j * 4 + 3] = (uint8_t)(pairs[j][1] >> 8);
            }
        }
        struct wuji_aw88480_acf_profile pl, pr;
        assert(wuji_aw88480_acf_extract_music(acf, sizeof(acf), 0U, &pl) == 0);
        assert(wuji_aw88480_acf_extract_music(acf, sizeof(acf), 1U, &pr) == 0);
        assert(pl.chip_id == WUJI_AW88480_CHIP_ID && pr.chip_id == WUJI_AW88480_CHIP_ID);
        assert(pl.reg_count == 5U && pr.reg_count == 5U);
        assert(pl.regs[2].reg == 0x08 && pl.regs[2].val == 0x4550);
        assert(pr.regs[2].reg == 0x08 && pr.regs[2].val == 0x4558);

        memset(&m, 0, sizeof(m));
        m.regs[0][0xFF] = 0xBEEF; m.regs[1][0xFF] = 0xBEEF;
        wuji_aw88480_hw_init_struct(&hw, &ops);
        assert(wuji_aw88480_hw_bringup(&hw, false, acf, sizeof(acf), 32U) == 0);
        assert(hw.left.acf_regs_applied == 5U && hw.right.acf_regs_applied == 5U);
        assert(m.regs[0][0x08] == 0x4550 && m.regs[1][0x08] == 0x4558);
        assert(m.regs[0][0x60] == 0xCB12 && m.regs[1][0x60] == 0xCB12);
        assert(m.regs[0][0x5E] == 0x0651 && m.regs[1][0x5E] == 0x0651);
        assert((m.regs[0][0x04] & (1U << 13)) == 0U); /* I2STXEN cleared */
        assert((m.regs[0][0x04] & WUJI_AW88480_SYSCTRL_SAFE_OFF) == WUJI_AW88480_SYSCTRL_SAFE_OFF);
        assert(m.regs[0][0xFF] == 0xBEEF && m.regs[1][0xFF] == 0xBEEF); /* sentinel never written */
    }

    puts("PASS AUDIO AW88480/0x2308 SmartPA (TB323FU pins, ext I2C4 routing, v0.0.0.1 ACF, -6 dB safety clamp, start/mute/stop)");
    return 0;
}
"""

GPUSS_HOST = r"""
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define MIN(a,b) ((a)<(b)?(a):(b))
#define MAX(a,b) ((a)>(b)?(a):(b))
#define NSEC_PER_MSEC 1000000ULL
#define NSEC_PER_USEC 1000ULL
static int (*baldur_power_source_state)(void);
#define SYSCTL_HANDLER_ARGS (void *oidp, void *arg1, int arg2, struct sysctl_req *req)
#define SYSCTL_PROC(...)
#define VM_PROT_READ 1
struct sysctl_req { void *newptr; size_t newlen; };
static int sysctl_io_number(struct sysctl_req *req, int val, size_t sz, int *out, int *chg) {
    (void)req; (void)sz; *out = val; *chg = 0; return 0;
}
typedef uintptr_t vm_offset_t;

static volatile uint32_t baldur_screen_state;
static uint32_t gpu_bw_policy;
#define GPU_BW_POLICY_DDR_DECOUPLE (1u << 1)
static void gpu_dcvs_wake(uint32_t k) { (void)k; }

static const struct { uint32_t hz, level; } gpu_opps[] = {
    { 160000000, 0x32 }, { 191000000, 0x33 }, { 222000000, 0x34 }, { 282000000, 0x36 },
    { 342000000, 0x38 }, { 382000000, 0x3c }, { 422000000, 0x40 }, { 461000000, 0x4c },
    { 500000000, 0x50 }, { 578000000, 0x80 }, { 646000000, 0x90 }, { 726000000, 0xc0 },
    { 826000000, 0xe0 }, { 902000000, 0x100 }, { 1000000000, 0x180 }, { 1050000000, 0x1a0 },
    { 1100000000, 0x1b0 }, { 1200000000, 0x1c0 },
};

static uint32_t fake_tsens5[12];
static uint64_t fake_clock_ns = 1000000000ULL;
static int32_t fake_cpu_dc = 500;
static uint32_t fake_therm_settings = (110u << 8);
static uint32_t fake_cpu_tier = 0u;

static uint64_t mach_absolute_time(void) { fake_clock_ns += 50000000ULL; return fake_clock_ns; }
static void absolutetime_to_nanoseconds(uint64_t t, uint64_t *out) { *out = t; }
static vm_offset_t ml_io_map_with_prot(uint64_t pa, uint32_t sz, int prot) {
    (void)sz; (void)prot;
    assert(pa == 0x0c22e000ull);
    return (vm_offset_t)fake_tsens5;
}
static uint32_t gpu_rd(vm_offset_t base, uint32_t off) {
    assert(base == (vm_offset_t)fake_tsens5);
    assert(off >= 0xa0u && off < 0xa0u + 12u * 4u);
    return fake_tsens5[(off - 0xa0u) / 4u];
}
static uint32_t baldur_thermal_settings_fn(void) { return fake_therm_settings; }
static int32_t baldur_cpu_temp_dc_fn(void) { return fake_cpu_dc; }
static uint32_t baldur_cpu_thermal_tier_fn(void) { return fake_cpu_tier; }
static uint32_t (*baldur_thermal_settings)(void) = baldur_thermal_settings_fn;
static int32_t (*baldur_cpu_temp_dc)(void) = baldur_cpu_temp_dc_fn;
static uint32_t (*baldur_cpu_thermal_tier)(void) = baldur_cpu_thermal_tier_fn;
"""

GPUSS_TEST = r"""
static void set_gpuss_all(int32_t dc, unsigned valid_mask) {
    for (unsigned i = 0; i < 11; ++i) {
        fake_tsens5[i] = (valid_mask & (1u << i)) ? ((1u << 21) | ((uint32_t)dc & 0xfffu)) : 0u;
    }
}
static void set_ddr_ch11(int32_t dc, bool valid) {
    fake_tsens5[11] = valid ? ((1u << 21) | ((uint32_t)dc & 0xfffu)) : 0u;
}

int main(void) {
    (void)&gpuss_smooth_ctl;
    (void)&gpu_tj_step_ctl;
    struct gpu_thermal_state s;
    memset(&s, 0, sizeof(s));
    const uint32_t top = (uint32_t)(sizeof(gpu_opps) / sizeof(gpu_opps[0]));

    /* Part A: Legacy 110/115/120C mode (hw.baldur_gpu_tj_step=0) + R67 smoothing + DDR ch11 */
    gpu_tj_step_enabled = 0u;
    gpuss_request = 0x102u;
    gpuss_smooth_enabled = 1u;
    gpu_bw_policy = GPU_BW_POLICY_DDR_DECOUPLE;

    /* Tick 1..3: qualify 3 full 11/11 TSENS5 scans & seed IIR at 104.0 C (no throttle below 110 C); DDR at 93.0 C -> cool */
    set_gpuss_all(1040, GPUSS_ALL);
    set_ddr_ch11(930, true);
    gpu_thermal_sample(&s, top, true, true);
    gpu_thermal_sample(&s, top, true, true);
    gpu_thermal_sample(&s, top, true, true);
    assert(s.gpuss_ready && s.source == 1u && s.tier == 0u && s.filt_valid && s.filt_dc == 1040);
    assert(s.ddr_valid && !s.ddr_hot);

    /* Single-tick spike to 112.0 C smoothed -> (3*1040 + 1120 + 2)/4 = 1060 < 1100 => NO Tier 1 chatter! */
    set_gpuss_all(1120, GPUSS_ALL);
    gpu_thermal_sample(&s, top, true, true);
    assert(s.tier == 0u && s.filt_dc == 1060);

    /* Sustained 112.5 C enters Tier 1 with 15-tick dwell */
    set_gpuss_all(1125, GPUSS_ALL);
    for (int k = 0; k < 12 && s.tier == 0u; ++k) gpu_thermal_sample(&s, top, true, true);
    assert(s.tier == 1u && s.hold_ticks == 15u);

    /* Immediate cooling to 104.0 C MUST stay in Tier 1 during 15-tick dwell + 3-tick confirm */
    set_gpuss_all(1040, GPUSS_ALL);
    for (int k = 0; k < 15; ++k) {
        gpu_thermal_sample(&s, top, true, true);
        assert(s.tier == 1u);
    }
    /* Incomplete (<11 ch) scan MUST NEVER relax Tier 1 */
    set_gpuss_all(950, GPUSS_ALL & ~(1u << 3));
    for (int k = 0; k < 5; ++k) {
        gpu_thermal_sample(&s, top, true, true);
        assert(s.tier == 1u);
    }
    /* Full 11-ch scan <= 107.0 C relaxes only after 3 consecutive cool ticks */
    set_gpuss_all(1040, GPUSS_ALL);
    gpu_thermal_sample(&s, top, true, true); assert(s.tier == 1u && s.cool_streak == 1u);
    gpu_thermal_sample(&s, top, true, true); assert(s.tier == 1u && s.cool_streak == 2u);
    gpu_thermal_sample(&s, top, true, true); assert(s.tier == 0u && s.cool_streak == 0u);

    /* Safety invariant: direct GPUSS raw peak >= 115.0 C escalates to Tier 2 with ZERO delay! */
    set_gpuss_all(1155, GPUSS_ALL);
    gpu_thermal_sample(&s, top, true, true);
    assert(s.tier == 2u);

    /* Safety invariant: direct GPUSS raw peak >= 120.0 C escalates to Tier 3 with ZERO delay! */
    set_gpuss_all(1205, GPUSS_ALL);
    gpu_thermal_sample(&s, top, true, true);
    assert(s.tier == 3u);

    /* CPU-proxy smoothing (mode 0, source == 2): transient spike does NOT falsely slam GPU to 578 MHz! */
    memset(&s, 0, sizeof(s));
    gpuss_request = 0u;
    baldur_screen_state = 0u;
    fake_cpu_dc = 1040;
    gpu_thermal_sample(&s, top, true, true);
    assert(s.source == 2u && s.tier == 0u && s.cpu_filt_dc == 1040);
    fake_cpu_dc = 1120;
    gpu_thermal_sample(&s, top, true, true);
    assert(s.tier == 0u && s.cpu_filt_dc == 1060);
    fake_cpu_dc = 1125;
    for (int k = 0; k < 12 && s.tier == 0u; ++k) gpu_thermal_sample(&s, top, true, true);
    assert(s.tier == 1u && s.hold_ticks == 15u);
    fake_cpu_dc = 1155;
    gpu_thermal_sample(&s, top, true, true);
    assert(s.tier == 1u && s.cpu_filt_dc < 1150);
    for (int k = 0; k < 16 && s.tier < 2u; ++k) gpu_thermal_sample(&s, top, true, true);
    assert(s.tier == 2u);
    /* R163 live repro: single CPU spike 105->120.5C smooths to 108.9C < 110C -> GPU stays 1200 MHz! */
    memset(&s, 0, sizeof(s));
    fake_cpu_dc = 1050;
    gpu_thermal_sample(&s, top, false, true);
    fake_cpu_dc = 1205;
    gpu_thermal_sample(&s, top, false, true);
    assert(s.source == 2u && s.cpu_filt_dc == 1089 && !s.tier && s.ceiling == top);
    /* IIR rounding guard: sustained 1150 and 1200 never stick at 1149 or 1199 */
    for (int trip = 1150; trip <= 1200; trip += 50) {
        memset(&s, 0, sizeof(s));
        fake_cpu_dc = trip - 1;
        gpu_thermal_sample(&s, top, false, true);
        fake_cpu_dc = trip;
        gpu_thermal_sample(&s, top, false, true);
        assert(s.cpu_filt_dc == trip && s.tier == (trip == 1150 ? 2u : 3u));
    }
    /* Independent GPUSS (mode=2, 3 full scans): cool GPU 78C stays 1200 MHz even during CPU spike! */
    memset(&s, 0, sizeof(s));
    gpuss_request = 0x102u;
    set_gpuss_all(780, GPUSS_ALL);
    fake_cpu_dc = 1050;
    gpu_thermal_sample(&s, top, false, true);
    gpu_thermal_sample(&s, top, false, true);
    gpu_thermal_sample(&s, top, false, true);
    fake_cpu_dc = 1205;
    gpu_thermal_sample(&s, top, false, true);
    assert(s.source == 1u && s.cpu_filt_dc == 1089 && !s.tier && s.ceiling == top);
    set_gpuss_all(1150, GPUSS_ALL);
    gpu_thermal_sample(&s, top, false, true);
    assert(s.source == 1u && s.tier == 2u && gpu_opps[s.ceiling - 1].hz == 826000000u);
    fake_cpu_dc = 500;

    /* R158: Panel-asleep active GPU overrides cool OPP0-parked CPU proxy even in default mode=0! */
    memset(&s, 0, sizeof(s));
    gpuss_request = 0u;
    gpuss_asleep_enabled = 1u;
    baldur_screen_state = 1u;
    fake_cpu_dc = 520;
    set_gpuss_all(1155, GPUSS_ALL);
    gpu_thermal_sample(&s, top, true, true);
    assert(s.gpuss.valid && s.tier == 2u);
    set_gpuss_all(1205, GPUSS_ALL);
    gpu_thermal_sample(&s, top, true, true);
    assert(s.tier == 3u);
    baldur_screen_state = 0u;

    /* TSENS5 ch11 DDR hysteresis: >=95.0C sets ddr_hot, 93.0C stays hot, <=92.0C clears, invalid keeps fail-closed */
    memset(&s, 0, sizeof(s));
    gpuss_request = 0x102u;
    set_gpuss_all(500, GPUSS_ALL);
    set_ddr_ch11(950, true); gpu_thermal_sample(&s, top, true, true); assert(s.ddr_valid && s.ddr_hot);
    set_ddr_ch11(930, true); gpu_thermal_sample(&s, top, true, true); assert(s.ddr_valid && s.ddr_hot);
    set_ddr_ch11(920, true); gpu_thermal_sample(&s, top, true, true); assert(s.ddr_valid && !s.ddr_hot);
    set_ddr_ch11(955, true); gpu_thermal_sample(&s, top, true, true); assert(s.ddr_hot);
    set_ddr_ch11(500, false); gpu_thermal_sample(&s, top, true, true); assert(!s.ddr_valid && s.ddr_hot);

    /* Part B: R169 stepped 115..120C GPU thermal ladder (hw.baldur_gpu_tj_step=1, default) */
    memset(&s, 0, sizeof(s));
    gpu_tj_step_enabled = 1u;
    gpuss_request = 0x102u;
    gpuss_smooth_enabled = 1u;
    gpu_bw_policy = GPU_BW_POLICY_DDR_DECOUPLE;
    fake_cpu_dc = 700;
    fake_cpu_tier = 0u;
    set_ddr_ch11(700, true);
    set_gpuss_all(700, GPUSS_ALL);
    /* First 2 cool scans stay 1200 MHz without false 8s wake clamp; 3rd enters staged cleanly at step 0 (1200 MHz) */
    gpu_thermal_sample(&s, top, false, true); assert(gpu_opps[s.ceiling - 1].hz == 1200000000u && !s.staged);
    gpu_thermal_sample(&s, top, false, true); assert(gpu_opps[s.ceiling - 1].hz == 1200000000u && !s.staged);
    gpu_thermal_sample(&s, top, false, true); assert(s.staged && s.step == 0u && gpu_opps[s.ceiling - 1].hz == 1200000000u);
    /* Sustains full 1200 MHz right up to 114.9 C! */
    set_gpuss_all(1149, GPUSS_ALL);
    gpu_thermal_sample(&s, top, false, true);
    assert(s.staged && s.step == 0u && s.tier == 0u && gpu_opps[s.ceiling - 1].hz == 1200000000u);
    static const struct { int32_t dc; uint32_t step; uint32_t mhz; } ladder[] = {
        { 1150, 1u, 1100u }, { 1160, 2u, 1050u }, { 1170, 3u, 1000u },
        { 1180, 4u, 826u  }, { 1190, 5u, 578u  }, { 1200, 6u, 160u  },
    };
    for (unsigned i = 0; i < 6; ++i) {
        set_gpuss_all(ladder[i].dc, GPUSS_ALL);
        gpu_thermal_sample(&s, top, false, true);
        assert(s.staged && s.step == ladder[i].step && gpu_opps[s.ceiling - 1].hz == ladder[i].mhz * 1000000u);
    }
    /* Single-step recovery after >= 2.0s cool hold (40 ticks @ 50 ms) */
    set_gpuss_all(900, GPUSS_ALL);
    for (int k = 0; k < 41; ++k) gpu_thermal_sample(&s, top, false, true);
    assert(s.step == 5u && gpu_opps[s.ceiling - 1].hz == 578000000u);
    /* Single transient TSENS5 ch11 DDR blip (<300 ms) MUST NOT drop 1200 MHz to 1000 MHz! */
    s.step = 0u;
    set_gpuss_all(620, GPUSS_ALL);
    set_ddr_ch11(650, true);
    gpu_thermal_sample(&s, top, false, true);
    set_ddr_ch11(650, false);
    gpu_thermal_sample(&s, top, false, true);
    assert(s.staged && s.step == 0u && gpu_opps[s.ceiling - 1].hz == 1200000000u);
    set_ddr_ch11(650, true);
    gpu_thermal_sample(&s, top, false, true);
    /* Single transient TSENS5 ADC conversion blip (<300 ms) MUST NOT drop 1200 MHz to 826 MHz! */
    set_gpuss_all(620, GPUSS_ALL);
    gpu_thermal_sample(&s, top, false, true);
    assert(s.staged && s.step == 0u && gpu_opps[s.ceiling - 1].hz == 1200000000u);
    set_gpuss_all(620, GPUSS_ALL & ~(1u << 2));
    gpu_thermal_sample(&s, top, false, true);
    assert(s.staged && s.step == 0u && s.source == 1u && gpu_opps[s.ceiling - 1].hz == 1200000000u);
    /* Sustained incomplete TSENS5 scans (>300 ms = 7 ticks @ 50 ms) MUST fail-closed to >= step 4 (<=826 MHz) */
    for (int k = 0; k < 7; ++k) gpu_thermal_sample(&s, top, false, true);
    assert(s.staged && s.step >= 4u && gpu_opps[s.ceiling - 1].hz <= 826000000u);

    /* A 10 Hz desktop redraw split over two submits keeps the short
     * wake vote. The first real touch or a second fast frame gets UI. */
    struct gpu_ui_window ui = {0};
    const uint32_t peak = 1200000000u;
    uint64_t now = 0;
    for (int i = 0; i < 12; i++) {
        now += 100 * NSEC_PER_MSEC;
        const uint32_t k = GPU_KICK_DISPLAY | GPU_KICK_RESUME;
        assert(gpu_isolated_frame(&ui, now, k, 1, 0, false, false));
        assert(gpu_ui_floor_ex(&ui, now, k, 1, 1, 0, false, DCVS_UI_HZ, peak, true) == DCVS_WAKE_HZ);
        assert(gpu_ui_floor_ex(&ui, now + 8*NSEC_PER_MSEC, 0, 1, 0, 0, false, DCVS_UI_HZ, peak, true) == DCVS_WAKE_HZ);
        assert(gpu_ui_floor_ex(&ui, now + 64*NSEC_PER_MSEC, 0, 0, 0, 0, false, DCVS_UI_HZ, peak, true) == DCVS_AC_DISP_HZ);
        assert(!ui.ui_until);
    }
    now += 16 * NSEC_PER_MSEC;
    assert(!gpu_isolated_frame(&ui, now, GPU_KICK_DISPLAY, 0, 0, false, false));
    assert(gpu_ui_floor(&ui, now, GPU_KICK_DISPLAY, 1, 0, 0, false, peak) == DCVS_UI_HZ);
    assert(!gpu_isolated_frame(&ui, now, GPU_KICK_TOUCH, 0, 0, false, false));
    assert(!gpu_isolated_frame(&ui, now, GPU_KICK_PANEL_WAKE, 0, 0, false, false));
    assert(!gpu_isolated_frame(&ui, now, 0, 0, 0, false, true));
    assert(!gpu_isolated_frame(&ui, now, 0, 2, 0, false, false));
    assert(!gpu_isolated_frame(&ui, now, 0, 1, 5500*NSEC_PER_USEC, false, false));
    assert(!gpu_isolated_frame(&ui, now, 0, 0, 0, true, false));
    puts("PASS desktop refresh, UI input, motion and GPU queue");
    puts("PASS GPUSS+CPU-Proxy Smoothing, R169 Stepped 115..120C Ladder & TSENS5 DDR");
    return 0;
}
"""

DPU13_TEST = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "BaldurDpuProto.h"
#include "BaldurDpuDisplay.h"

int main(void) {
    /* 1. Cursor aperture fits cleanly between primary splash FB and DP Slot 0 */
    assert(BALDUR_DPU_CURSOR_FIRST >= BALDUR_SPLASH_FB_PA + (uint64_t)BALDUR_PANEL_STRIDE * BALDUR_PANEL_HEIGHT);
    assert(BALDUR_DPU_CURSOR_FIRST + BALDUR_DPU_CURSOR_SLOTS * BALDUR_DPU_CURSOR_SLOT_BYTES <= BALDUR_DPU_OVERLAY_FIRST);
    assert(BALDUR_DPU_SMMU_SIZE == 0x00200000ULL);
    assert(BALDUR_DPU_SLOT_BASE == 0x40000000U);

    /* 2. SMR/S2CR lookup accepts both TYPE=0 (translation) and TYPE=1 (bypass), rejects TYPE=2 (fault) */
    uint32_t smrs[8] = {0}, s2crs[8] = {0}, sctlrs[16] = {0};
    uint32_t smr_idx = 99U, old_s2cr = 0U;
    smrs[2]  = (1U << 31) | BALDUR_DPU_SMMU_SID;
    s2crs[2] = (1U << 16) | 0x00100007U; /* TYPE=1 bypass with attr bits */
    assert(baldur_dpu_find_smr_bank(smrs, s2crs, 8U, 16U, BALDUR_DPU_SMMU_SID, &smr_idx, &old_s2cr) == BALDUR_DPU_SMMU_BYPASS_BANK);
    assert(smr_idx == 2U && old_s2cr == s2crs[2]);
    const uint32_t new_s2cr = baldur_dpu_smmu_s2cr_for_bank(old_s2cr, 14U);
    assert(((new_s2cr >> 16) & 3U) == 0U && (new_s2cr & 0xFFU) == 14U && (new_s2cr & 0x00100000U) != 0U);
    s2crs[2] = (2U << 16) | 5U; /* TYPE=2 fault -> reject */
    assert(baldur_dpu_find_smr_bank(smrs, s2crs, 8U, 16U, BALDUR_DPU_SMMU_SID, &smr_idx, &old_s2cr) == ~0U);
    s2crs[2] = 5U; /* TYPE=0 translation -> CB 5 */
    assert(baldur_dpu_find_smr_bank(smrs, s2crs, 8U, 16U, BALDUR_DPU_SMMU_SID, &smr_idx, &old_s2cr) == 5U);
    assert(baldur_dpu_pick_free_bank(smrs, s2crs, 8U, sctlrs, 16U) == 14U);

    /* 3. Page table init: L1[1] -> 4x32 MiB slots @ 0x40000000, L1[2] & L1[3] -> 1 GiB identity blocks */
    uint64_t *pt = (uint64_t *)calloc(BALDUR_DPU_PT_TOTAL_PAGES * 512U, sizeof(uint64_t));
    assert(pt != NULL);
    const uint64_t pt_pa = 0x100000000ULL;
    assert(baldur_dpu_pt_init_tables(pt, pt_pa, BALDUR_SPLASH_FB_PA, (uint64_t)BALDUR_PANEL_STRIDE * BALDUR_PANEL_HEIGHT));
    assert(pt[0] == 0ULL);
    assert(pt[1] == ((pt_pa + 0x1000ULL) | 3ULL));
    assert(pt[2] == baldur_dpu_smmu_l1_block(2ULL << 30));
    assert(pt[3] == baldur_dpu_smmu_l1_block(3ULL << 30));
    uint64_t sample_pages[4] = { 0x120000000ULL, 0x120001000ULL, 0x120002000ULL, 0x120003000ULL };
    assert(baldur_dpu_pt_map_slot(pt, 0U, sample_pages, 4U) == 0x40000000U);
    assert(baldur_dpu_pt_map_slot(pt, 3U, sample_pages, 4U) == 0x46000000U);
    assert(baldur_dpu_pt_map_slot(pt, 4U, sample_pages, 4U) == 0U);
    free(pt);

    /* 4. Zero-conflict cursor overlay split & bounds enforcement */
    struct baldur_dpu_overlay cur = {
        .iova = (uint32_t)BALDUR_DPU_CURSOR_FIRST,
        .stride = 256U, .src_x = 0U, .src_y = 0U,
        .dst_x = BALDUR_PANEL_LINK_WIDTH - 16U, .dst_y = 100U, .width = 64U, .height = 64U
    };
    struct baldur_dpu_overlay_rect rects[2];
    assert(baldur_dpu_split_overlay(&cur, true, rects) == 3U);
    /* Oversized cursor exceeding 384 KiB cursor slot must be rejected */
    cur.stride = 4096U; cur.width = 512U; cur.height = 512U;
    assert(baldur_dpu_split_overlay(&cur, true, rects) == 0U);

    /* 5. 50,000-event randomized fuzzing of 3-buffer hardware panel flip state machine */
    struct baldur_dpu_panel_flip f;
    const uint32_t iovas[3] = { 0x40000000U, 0x42000000U, 0x44000000U };
    assert(baldur_dpu_panel_flip_init(&f, iovas, BALDUR_PANEL_STRIDE));
    /* R169: invalid init MUST fail atomically without mutating existing f.iova[] */
    const uint32_t bad_iovas[3] = { 0x50000000U, 0x52000000U, 0x52000000U };
    assert(!baldur_dpu_panel_flip_init(&f, bad_iovas, BALDUR_PANEL_STRIDE));
    assert(f.iova[0] == iovas[0] && f.iova[1] == iovas[1] && f.iova[2] == iovas[2]);
    uint32_t hw_addr = iovas[0], rng = 0x15415415U;
    unsigned submits = 0, vblanks = 0;
    for (unsigned step = 0; step < 50000U; ++step) {
        rng = rng * 1664525U + 1013904223U;
        const unsigned action = rng % 3U;
        if (action == 0U && f.writing == BALDUR_DPU_PANEL_FLIP_NONE) {
            int s = baldur_dpu_panel_flip_acquire(&f);
            assert(s >= 0 && s < 3);
            assert((uint8_t)s != f.scanout && (uint8_t)s != f.pending);
        } else if (action == 1U && f.writing != BALDUR_DPU_PANEL_FLIP_NONE) {
            uint32_t prog = 0U;
            assert(baldur_dpu_panel_flip_submit(&f, f.writing, &prog));
            ++submits;
        } else {
            if (f.pending != BALDUR_DPU_PANEL_FLIP_NONE && (rng & 8U)) {
                hw_addr = iovas[f.pending];
            }
            uint32_t next_prog = 0U;
            (void)baldur_dpu_panel_flip_vblank(&f, hw_addr, &next_prog);
            ++vblanks;
        }
        /* Core safety invariant: active scanout, pending flip, and writing slot NEVER collide */
        if (f.pending != BALDUR_DPU_PANEL_FLIP_NONE) assert(f.pending != f.scanout);
        if (f.writing != BALDUR_DPU_PANEL_FLIP_NONE) {
            assert(f.writing != f.scanout && f.writing != f.pending);
        }
        if (f.ready != BALDUR_DPU_PANEL_FLIP_NONE) {
            assert(f.ready != f.scanout && f.ready != f.pending && f.ready != f.writing);
        }
    }
    assert(submits > 5000U && vblanks > 5000U);

    /* 6. 4-slot external DP zero-copy LRU cache: full-page hash, same-slot rejection & 50,000-event fuzzing */
    struct baldur_dpu_zc_cache zc;
    baldur_dpu_zc_init(&zc);
    assert(baldur_dpu_zc_active_count(&zc) == 0U);
    /* Verify full-page hash detects ANY interior lower-half page mutation (not just first/mid/last) */
    uint64_t hpages[64];
    for (uint32_t i = 0U; i < 64U; ++i) hpages[i] = 0x900000000ULL + (uint64_t)i * 0x1000ULL;
    const uint64_t h0 = baldur_dpu_zc_hash_pages(hpages, 64U);
    assert(h0 != 0ULL && h0 == baldur_dpu_zc_hash_pages(hpages, 64U));
    hpages[48] += 0x100000ULL; /* mutate lower-half interior page */
    const uint64_t h1 = baldur_dpu_zc_hash_pages(hpages, 64U);
    assert(h1 != 0ULL && h1 != h0);
    /* Steady-state 3-buffer swapchain (1,000 frames): exactly 3 misses + 997 hits + 0 evictions */
    for (unsigned fr = 0U; fr < 1000U; ++fr) {
        const unsigned b = fr % 3U;
        const uint64_t cookie = 0x100000ULL + b;
        const uint64_t phash = 0xA000000000000001ULL + b;
        bool hit = false;
        int slot = baldur_dpu_zc_lookup_or_pick(&zc, cookie, 0ULL, 8100U, phash, &hit);
        assert(slot >= 0 && slot < (int)BALDUR_DPU_SLOTS);
        assert(slot != zc.shown_slot);
        if (fr < 3U) assert(!hit);
        else assert(hit);
        const uint32_t iova = BALDUR_DPU_SLOT_BASE + (uint32_t)slot * BALDUR_DPU_SLOT_BYTES;
        assert(baldur_dpu_zc_commit(&zc, slot, cookie, 0ULL, 8100U, phash, iova));
        assert(baldur_dpu_zc_active_count(&zc) >= 1U);
        /* Double-pending before latch must be rejected */
        bool hit2 = false;
        assert(baldur_dpu_zc_lookup_or_pick(&zc, cookie, 0ULL, 8100U, phash, &hit2) == -1);
        (void)baldur_dpu_zc_on_latched(&zc, slot);
        assert(zc.shown_slot == slot && zc.pending_slot == -1);
    }
    assert(zc.misses == 3ULL && zc.hits == 997ULL && zc.evictions == 0ULL && zc.same_slot_rejects == 0ULL);

    /* R157: Re-submitting the exact shown_slot surface must be rejected (-1 -> static fallback) */
    {
        const int curShown = zc.shown_slot;
        const uint64_t curCookie = zc.slots[curShown].cookie;
        const uint64_t curHash   = zc.slots[curShown].pa_hash;
        bool sameHit = false;
        assert(baldur_dpu_zc_lookup_or_pick(&zc, curCookie, 0ULL, 8100U, curHash, &sameHit) == -1);
        assert(!sameHit && zc.same_slot_rejects == 1ULL);
        assert(!baldur_dpu_zc_commit(&zc, curShown, curCookie, 0ULL, 8100U, curHash,
                                     BALDUR_DPU_SLOT_BASE + (uint32_t)curShown * BALDUR_DPU_SLOT_BYTES));
    }

    /* Non-hit commit targeting shown_slot must be rejected */
    assert(!baldur_dpu_zc_commit(&zc, zc.shown_slot, 0x999999ULL, 0ULL, 8100U,
                                 0xBEEFCAFE00000001ULL,
                                 BALDUR_DPU_SLOT_BASE + (uint32_t)zc.shown_slot * BALDUR_DPU_SLOT_BYTES));

    /* 50,000-event 6-buffer thrashing + static fallback + cancel + invalidate fuzzing */
    baldur_dpu_zc_init(&zc);
    uint32_t zrng = 0x15515515U;
    for (unsigned step = 0U; step < 50000U; ++step) {
        zrng = zrng * 1664525U + 1013904223U;
        const unsigned act = zrng % 10U;
        if (act < 6U && zc.pending_slot < 0) {
            const unsigned b = (zrng >> 8) % 6U;
            const uint64_t cookie = 0x200000ULL + b;
            const uint64_t phash  = 0xB000000000000001ULL + b;
            bool hit = false;
            int slot = baldur_dpu_zc_lookup_or_pick(&zc, cookie, 0ULL, 8100U, phash, &hit);
            if (slot < 0) {
                /* Same-slot rejection against shown_slot -> static fallback cleanly switches off it */
                assert(!hit);
                continue;
            }
            assert(slot >= 0 && slot < (int)BALDUR_DPU_SLOTS);
            assert(slot != zc.shown_slot && slot != zc.pending_slot);
            const uint32_t iova = BALDUR_DPU_SLOT_BASE + (uint32_t)slot * BALDUR_DPU_SLOT_BYTES;
            assert(baldur_dpu_zc_commit(&zc, slot, cookie, 0ULL, 8100U, phash, iova));
        } else if (act == 6U && zc.pending_slot >= 0) {
            int p = zc.pending_slot;
            (void)baldur_dpu_zc_on_latched(&zc, p);
            assert(zc.shown_slot == p && zc.pending_slot == -1);
        } else if (act == 7U && zc.pending_slot >= 0) {
            baldur_dpu_zc_cancel_pending(&zc);
            assert(zc.pending_slot == -1);
        } else if (act == 8U && zc.pending_slot < 0) {
            (void)baldur_dpu_zc_on_latched(&zc, -1); /* static fallback latch */
            assert(zc.shown_slot == -1 && baldur_dpu_zc_active_count(&zc) == 0U);
        } else if (act == 9U && baldur_dpu_zc_active_count(&zc) == 0U) {
            baldur_dpu_zc_invalidate_all(&zc);
        }
    }
    assert(zc.hits > 1000ULL && zc.evictions > 1000ULL && zc.same_slot_rejects > 100ULL);

    /* 7. R158: ARMv8 SMMU TCR encoding & VFP=0 4K120 unsafe VSync flip window guard */
    assert(((BALDUR_DPU_SMMU_TCR_64GB >> 30) & 3U) == 2U); /* TG1=4K (not reserved 0) */
    assert(((BALDUR_DPU_SMMU_TCR_64GB >> 23) & 1U) == 1U); /* EPD1=1 */
    assert(((BALDUR_DPU_SMMU_TCR_64GB >> 12) & 3U) == 2U); /* SH0=Outer */
    assert(((BALDUR_DPU_SMMU_TCR_64GB >> 8)  & 15U) == 0U); /* ORGN0=IRGN0=NC */
    assert((BALDUR_DPU_SMMU_TCR_64GB & 0x3FU) == 28U);     /* T0SZ=28 (36-bit VA) */
    assert((BALDUR_DPU_SMMU_TCR2_40BIT & (1U << 4)) != 0U); /* AS=1 (16-bit ASID) */
    for (uint32_t line = 0U; line <= 2300U; ++line) {
        const bool want = (line < 2287U) && (line < 8U || line >= 2263U);
        assert(baldur_dpu_line_in_unsafe_window(line, 2287U, 24U, 8U) == want);
    }
    assert(!baldur_dpu_line_in_unsafe_window(0U, 0U, 24U, 8U));
    assert(!baldur_dpu_line_in_unsafe_window(5U, 20U, 24U, 8U));

    /* 8. R165: Stock TB323FU fixed-link-clock dfps_custom (30/60/90/120/144/165 Hz) */
    {
        struct baldur_dpu_dsi_timing dsi[2];
        struct baldur_dpu_intf_timing intf[2];
        memset(dsi, 0, sizeof(dsi));
        memset(intf, 0, sizeof(intf));
        for (unsigned i = 0; i < 2; ++i) {
            dsi[i].active_h = 0x014E0050U;
            dsi[i].active_v = 0x0D2E014EU;
            dsi[i].total    = 0x0D4701A7U;
            dsi[i].hsync    = 0x00100000U;
            intf[i].timing_en        = 1U;
            intf[i].config           = BALDUR_INTF_CFG_PROG_FETCH | BALDUR_INTF_CFG_FLUSH_SNAPSHOT;
            intf[i].config2          = BALDUR_INTF_CFG2_WIDEBUS | BALDUR_INTF_CFG2_DATA_HCTL;
            intf[i].hsync_ctl        = 0x01A80010U;
            intf[i].vsync_period     = 0x0015FF40U;
            intf[i].vsync_pulse      = 0x000006A0U;
            intf[i].disp_v_start     = 0x00022930U;
            intf[i].disp_v_end       = 0x0015D42FU;
            intf[i].disp_hctl        = 0x014D0050U;
            intf[i].disp_data_hctl   = 0x00EE0050U;
            intf[i].prog_fetch_start = 0x0015FD99U;
            intf[i].prog_flush_snap  = 0x0015F000U;
            intf[i].prog_dr_start    = 0x00000D47U;
        }
        uint32_t out_w = 0, out_d = 0, bad = 99U;
        assert(baldur_dpu_dfps_validate_baseline(dsi, intf, &out_w, &out_d, &bad));
        assert(bad == 0U && out_w == 254U && out_d == 159U);

        /* Baseline mismatch rejection: DSI0!=DSI1, wrong widebus, wrong total, disabled timing */
        dsi[1].total ^= 1U;
        assert(!baldur_dpu_dfps_validate_baseline(dsi, intf, NULL, NULL, &bad) && (bad & 1U));
        dsi[1].total = dsi[0].total;
        intf[0].timing_en = 0U;
        assert(!baldur_dpu_dfps_validate_baseline(dsi, intf, NULL, NULL, &bad) && (bad & 2U));
        intf[0].timing_en = 1U;
        intf[0].disp_data_hctl = 0x00D00050U; intf[1].disp_data_hctl = 0x00D00050U;
        assert(!baldur_dpu_dfps_validate_baseline(dsi, intf, NULL, NULL, &bad) && (bad & (1U << 6)));
        intf[0].disp_data_hctl = 0x00EE0050U; intf[1].disp_data_hctl = 0x00EE0050U;

        /* Snap helper */
        assert(baldur_dpu_dfps_snap_hz(120000U) == 120U);
        assert(baldur_dpu_dfps_snap_hz(165018U) == 165U);
        assert(baldur_dpu_dfps_snap_hz(144020U) == 144U);
        assert(baldur_dpu_dfps_snap_hz(90010U)  == 90U);
        assert(baldur_dpu_dfps_snap_hz(60000U)  == 60U);
        assert(baldur_dpu_dfps_snap_hz(30000U)  == 30U);
        assert(baldur_dpu_dfps_snap_hz(75000U)  == 0U);

        /* Bit-exact precomputed registers for ALL 6 modes (verified against Lenovo msm_drm.ko) */
        struct exp_mode {
            uint32_t hz, h, v, pf;
            uint32_t ah, av, tot, hs, vp, vpw, vs, ve, hc, dh, pf_start, dr;
        };
        const struct exp_mode modes[6] = {
            { 120U, 424U,  3400U,  2U, 0x014E0050U, 0x0D2E014EU, 0x0D4701A7U, 0x01A80010U,
              0x0015FF40U, 0x000006A0U, 0x00022930U, 0x0015D42FU, 0x014D0050U, 0x00EE0050U, 0x0015FD99U, 0x00000D47U },
            { 165U, 336U,  3120U, 26U, 0x011E0020U, 0x0C160036U, 0x0C2F014FU, 0x01500010U,
              0x000FFF00U, 0x00000540U, 0x000046E0U, 0x000FDCDFU, 0x011D0020U, 0x00BE0020U, 0x000FDE31U, 0x00000C17U },
            { 144U, 336U,  3575U, 42U, 0x011E0020U, 0x0C160036U, 0x0DF6014FU, 0x01500010U,
              0x00125430U, 0x00000540U, 0x000046E0U, 0x000FDCDFU, 0x011D0020U, 0x00BE0020U, 0x00121E61U, 0x00000DCEU },
            {  90U, 616U,  3120U,  6U, 0x018E0090U, 0x0C160036U, 0x0C2F0267U, 0x02680010U,
              0x001D5380U, 0x000009A0U, 0x000081F0U, 0x001D14EFU, 0x018D0090U, 0x012E0090U, 0x001D4779U, 0x00000C2BU },
            {  60U, 424U,  6800U,  2U, 0x014E0050U, 0x0D2E014EU, 0x1A8F01A7U, 0x01A80010U,
              0x002BFE80U, 0x000006A0U, 0x00022930U, 0x0015D42FU, 0x014D0050U, 0x00EE0050U, 0x002BFCD9U, 0x00001A8FU },
            {  30U, 424U, 13600U,  2U, 0x014E0050U, 0x0D2E014EU, 0x351F01A7U, 0x01A80010U,
              0x0057FD00U, 0x000006A0U, 0x00022930U, 0x0015D42FU, 0x014D0050U, 0x00EE0050U, 0x0057FB59U, 0x0000351FU },
        };
        const uint32_t snap_lead = intf[0].vsync_period - intf[0].prog_flush_snap;
        for (unsigned k = 0; k < 6U; ++k) {
            struct baldur_dpu_dfps_plan p;
            assert(baldur_dpu_dfps_plan(&dsi[0], &intf[0], modes[k].hz, &p));
            assert(p.valid && p.target_hz == modes[k].hz);
            assert(p.htotal == modes[k].h && p.vtotal == modes[k].v && p.fetch_lines == modes[k].pf);
            assert(p.dsi_active_h == modes[k].ah && p.dsi_active_v == modes[k].av && p.dsi_total == modes[k].tot);
            assert(p.intf_hsync_ctl == modes[k].hs && p.intf_vsync_period == modes[k].vp && p.intf_vsync_pulse == modes[k].vpw);
            assert(p.intf_v_start == modes[k].vs && p.intf_v_end == modes[k].ve);
            assert(p.intf_hctl == modes[k].hc && p.intf_data_hctl == modes[k].dh);
            assert(p.has_prog_fetch && p.intf_prog_fetch_start == modes[k].pf_start && p.intf_prog_dr_start == modes[k].dr);
            assert(p.has_flush_snap && p.intf_prog_flush_snap == p.intf_vsync_period - snap_lead);
        }
        struct baldur_dpu_dfps_plan badp;
        assert(!baldur_dpu_dfps_plan(&dsi[0], &intf[0], 0U, &badp));
        assert(!baldur_dpu_dfps_plan(&dsi[0], &intf[0], 75U, &badp));
        assert(!baldur_dpu_dfps_plan(&dsi[0], &intf[0], 164U, &badp));

        /* Watchdog health rules: clean 500 ms passes; underrun/FIFO/flush/skew/cadence drift all fail */
        assert(baldur_dpu_dfps_watchdog_ok(165U, 500000ULL, 83U, 82U, 0U, 0U, 0U, 0U));
        assert(baldur_dpu_dfps_watchdog_ok(144U, 500000ULL, 72U, 72U, 0U, 0U, 0U, 0U));
        assert(baldur_dpu_dfps_watchdog_ok(120U, 500000ULL, 60U, 60U, 0U, 0U, 0U, 0U));
        assert(baldur_dpu_dfps_watchdog_ok(90U,  500000ULL, 45U, 45U, 0U, 0U, 0U, 0U));
        assert(baldur_dpu_dfps_watchdog_ok(60U,  500000ULL, 30U, 30U, 0U, 0U, 0U, 0U));
        assert(baldur_dpu_dfps_watchdog_ok(30U,  500000ULL, 15U, 15U, 0U, 0U, 0U, 0U));
        assert(!baldur_dpu_dfps_watchdog_ok(165U, 500000ULL, 83U, 83U, 1U, 0U, 0U, 0U)); /* ur1 */
        assert(!baldur_dpu_dfps_watchdog_ok(165U, 500000ULL, 83U, 83U, 0U, 1U, 0U, 0U)); /* ur2 */
        assert(!baldur_dpu_dfps_watchdog_ok(165U, 500000ULL, 83U, 83U, 0U, 0U, 1U, 0U)); /* DSI FIFO overflow */
        assert(!baldur_dpu_dfps_watchdog_ok(165U, 500000ULL, 83U, 83U, 0U, 0U, 8U, 0U)); /* DSI FIFO underflow */
        assert(!baldur_dpu_dfps_watchdog_ok(165U, 500000ULL, 83U, 83U, 0U, 0U, 0U, 1U)); /* pending flush */
        assert(!baldur_dpu_dfps_watchdog_ok(165U, 500000ULL, 83U, 81U, 0U, 0U, 0U, 0U)); /* skew > 1 */
        assert(!baldur_dpu_dfps_watchdog_ok(165U, 500000ULL, 60U, 60U, 0U, 0U, 0U, 0U)); /* stuck at 120Hz */
    }

    printf("PASS DPU13 SMMU/Cursor/3-Buffer Flip/ZC-LRU/VSync-Guard/DFPS-6Mode (S2CR bypass->CB, L1[1..3], %u submits / %u vblanks, ZC hits=%llu evict=%llu same_rej=%llu)\n",
           submits, vblanks, (unsigned long long)zc.hits, (unsigned long long)zc.evictions,
           (unsigned long long)zc.same_slot_rejects);
    return 0;
}
"""

AUDIO_GPR_TEST = r"""
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "wuji_audio_gpr_proto.h"

static uint32_t rd32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

int main(void) {
    uint8_t pkt[WUJI_GPR_MAX_PACKET];
    struct wuji_gpr_packet dec;

    /* 1. PRM HW_MACRO / HW_DCODEC vote (0x08001032) & TX_CORE_MCLK (0x30C) */
    uint32_t n = wuji_ar_prm_vote(pkt, sizeof(pkt), WUJI_GPR_PORT_PRM, 11U, WUJI_AR_HW_MACRO, 1);
    assert(n > WUJI_GPR_HEADER_BYTES && wuji_gpr_decode(pkt, n, &dec) == WUJI_GPR_OK);
    assert(dec.src_port == WUJI_GPR_PORT_PRM && dec.dst_port == WUJI_AR_PRM_IID);
    assert(dec.opcode == WUJI_AR_OP_PRM_REQUEST && dec.token == 11U);
    assert(rd32(dec.payload + 16U + 4U) == 0x08001032U);
    assert(rd32(dec.payload + 16U + 16U) == WUJI_AR_HW_MACRO);

    n = wuji_ar_prm_clock(pkt, sizeof(pkt), WUJI_GPR_PORT_PRM, 12U,
                          WUJI_AR_CLK_ID_TX_CORE_MCLK, WUJI_AR_TX_CORE_MCLK_HZ, WUJI_AR_CLK_ATTR_COUPLE_NO);
    assert(n > WUJI_GPR_HEADER_BYTES && wuji_gpr_decode(pkt, n, &dec) == WUJI_GPR_OK);
    assert(dec.opcode == WUJI_AR_OP_PRM_REQUEST);
    assert(rd32(dec.payload + 16U + 20U) == WUJI_AR_CLK_ID_TX_CORE_MCLK);
    assert(rd32(dec.payload + 16U + 24U) == WUJI_AR_TX_CORE_MCLK_HZ);

    /* 2. Mic CODEC_DMA_SOURCE BE & capture stream FE builders (dual 2ch & mono 1ch) */
    const struct wuji_ar_format f2 = { 48000U, 16U, 2U };
    const struct wuji_ar_format f1 = { 48000U, 16U, 1U };
    n = wuji_ar_open_mic_device(pkt, sizeof(pkt), WUJI_GPR_PORT_APM, 13U);
    assert(n > WUJI_GPR_HEADER_BYTES && wuji_gpr_decode(pkt, n, &dec) == WUJI_GPR_OK);
    assert(dec.opcode == WUJI_AR_OP_GRAPH_OPEN && dec.dst_port == WUJI_AR_APM_IID);

    n = wuji_ar_config_mic_device(pkt, sizeof(pkt), WUJI_GPR_PORT_APM, 14U, &f2, 0x3U);
    assert(n > WUJI_GPR_HEADER_BYTES && wuji_gpr_decode(pkt, n, &dec) == WUJI_GPR_OK);
    assert(dec.opcode == WUJI_AR_OP_SET_CFG);
    assert(wuji_ar_config_mic_device(pkt, sizeof(pkt), WUJI_GPR_PORT_APM, 14U, &f1, 0U) == 0U);

    n = wuji_ar_open_capture_stream(pkt, sizeof(pkt), WUJI_GPR_PORT_APM, 15U);
    assert(n > WUJI_GPR_HEADER_BYTES && wuji_gpr_decode(pkt, n, &dec) == WUJI_GPR_OK);
    n = wuji_ar_config_capture_stream(pkt, sizeof(pkt), WUJI_GPR_PORT_APM, 16U, &f2);
    assert(n > WUJI_GPR_HEADER_BYTES && wuji_gpr_decode(pkt, n, &dec) == WUJI_GPR_OK);

    /* 3. wuji_ar_read() -> AR_OP_READ targeting CAP_SHMEM (0x6024) */
    const uint64_t micAddr = wuji_ar_encode_dsp_addr(WUJI_AR_MIC_DMA_PA_DEFAULT);
    n = wuji_ar_read(pkt, sizeof(pkt), WUJI_GPR_PORT_APM, 5U, micAddr, 0xBEEF0001U, 7680U);
    assert(n == WUJI_GPR_HEADER_BYTES + 32U && wuji_gpr_decode(pkt, n, &dec) == WUJI_GPR_OK);
    assert(dec.dst_port == WUJI_AR_IID_CAP_SHMEM && dec.opcode == WUJI_AR_OP_READ && dec.token == 5U);
    assert(rd32(dec.payload + 8U) == 0xBEEF0001U && rd32(dec.payload + 12U) == 7680U);

    /* 4. R157 critical bugfix: READ_DONE must set offset=0 even with nonzero timestamp_lsw at d+20! */
    uint8_t rdDonePayload[28];
    memset(rdDonePayload, 0, sizeof(rdDonePayload));
    uint32_t words[7] = {
        0U,                                   /* status = OK */
        (uint32_t)(micAddr & 0xFFFFFFFFULL),  /* addr lo */
        (uint32_t)(micAddr >> 32),            /* addr hi */
        0xBEEF0001U,                          /* handle */
        7680U,                                /* data_bytes */
        0xDEADBEEFU,                          /* timestamp_lsw (MUST NOT become offset!) */
        0x00001234U,                          /* timestamp_msw */
    };
    memcpy(rdDonePayload, words, sizeof(words));
    struct wuji_gpr_packet rp = {
        .dst_domain = WUJI_GPR_DOMAIN_APPS, .src_domain = WUJI_GPR_DOMAIN_ADSP,
        .src_port = WUJI_AR_IID_CAP_SHMEM, .dst_port = WUJI_GPR_PORT_APM,
        .token = 5U, .opcode = WUJI_AR_OP_READ_DONE
    };
    n = wuji_gpr_encode(pkt, sizeof(pkt), &rp, rdDonePayload, sizeof(rdDonePayload));
    assert(n > WUJI_GPR_HEADER_BYTES);
    struct wuji_ar_answer ans;
    assert(wuji_ar_parse(pkt, n, &ans) == WUJI_AR_ANS_READ_DONE);
    assert(ans.status == 0U && ans.handle == 0xBEEF0001U && ans.data_bytes == 7680U);
    assert(ans.address == micAddr && ans.offset == 0U);

    puts("PASS AUDIO GPR Capture (PRM HW_MACRO/DCODEC/TX_MCLK, CODEC_DMA_TX3, AR_OP_READ, READ_DONE offset==0)");
    return 0;
}
"""


TOUCH_TEST = r"""
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "BaldurNt36536.h"

static void ack(void *ctx, uint32_t val)
{
    assert(val == 0 && *(unsigned *)ctx == 1);
    *(unsigned *)ctx = val;
}

static int fake(void *ctx, const uint8_t *tx, uint8_t *rx, size_t len)
{
    unsigned *sticky = ctx;

    /* ACK must already have happened before SPI begins. */
    assert(*sticky == 0);
    assert(len == 110 && tx[0] == 0);

    /* A second edge arrives mid-SPI and must survive into the next poll. */
    *sticky = 1;

    memset(rx, 0, len);
    rx[2] = 0x09;
    rx[4] = 100;
    rx[6] = 200;
    return 0;
}

int main(void)
{
    /* TLMM rising-edge latch configuration across all 16-bit masks. */
    for (uint32_t v = 0; v < 65536u; ++v)
        assert(nvt_latch_cfg(v) == ((v & ~31u) | 0x16u));

    assert(nvt_due(UINT32_MAX, 1, 0, 2) == NVT_BAD);
    assert(nvt_due(0, 3999, 0, 4000) == NVT_WAIT);
    assert(nvt_due(0, 4000, 0, 4000) == NVT_FALLBACK);
    assert(nvt_due(1, 4000, 4000, 4000) == NVT_EDGE);
    assert(nvt_due(0, 4000, 4000, 4000) == NVT_CONFIRM);

    /* Torn-frame protection and genuine lift confirmation. */
    uint64_t due = 0;
    assert(nvt_defer_lift(true, 0, 100, &due));
    assert(due == 2100);
    assert(nvt_defer_lift(true, 0, 2099, &due));
    assert(due == 2100);
    assert(!nvt_defer_lift(true, 1, 2100, &due));
    assert(!due);
    assert(nvt_defer_lift(true, 0, 3000, &due));
    assert(!nvt_defer_lift(true, 0, 5000, &due));
    assert(!due);

    /* ACK-before-SPI ordering and real SPI decoder. */
    struct baldur_touch_frame f = {0};
    struct baldur_touch_frame p = {0}, n, pkt;
    unsigned sticky = 1;
    uint8_t tx[128], rx[128];
    struct baldur_nvt_dev dev = {
        .ops = { &sticky, fake, NULL },
        .tx_buf = tx,
        .rx_buf = rx
    };

    assert(nvt_due(sticky, 5, 0, 4000) == NVT_EDGE);
    assert(!nvt_read_due(&dev, &f, NVT_EDGE, ack));
    assert(f.count == 1 && f.contacts[0].x == 100 && f.contacts[0].y == 200);
    /* A post-SPI ACK would destroy this mid-SPI edge. */
    assert(nvt_due(sticky, 55, 0, 4055) == NVT_EDGE);

    /* Duplicate IDs, reordered slots, and single-unit MOVE sensitivity. */
    f.count = 3;
    f.contacts[0] = (struct baldur_touch_contact){0, 1, 100, 200, 1};
    f.contacts[1] = f.contacts[0];
    f.contacts[2] = (struct baldur_touch_contact){9, 1, 300, 400, 1};
    assert(!nvt_prepare_direct(&f, &p, &n, &pkt));
    assert(n.count == 2 && pkt.count == 2 && n.contacts[1].id == 10);

    p = n;
    f.contacts[0] = f.contacts[2];
    f.count = 2;
    assert(nvt_prepare_direct(&f, &p, &n, &pkt));

    f.contacts[1].x++;
    assert(!nvt_prepare_direct(&f, &p, &n, &pkt));

    /* Same count, different ID set generates explicit release slot. */
    f.contacts[1].id = 1;
    assert(!nvt_prepare_direct(&f, &p, &n, &pkt));
    assert(pkt.count == 3 && !pkt.contacts[2].active && pkt.contacts[2].id == 1);

    /* Verify HID release Confidence=1 (0x04) in slot[0]. */
    uint8_t b[BALDUR_HID_TOUCH_RPT_LEN];
    baldur_nvt_encode_touch_hid(&pkt, 0x1234, b);
    assert(b[13] == 4 && b[14] == 1 && b[15] == 100 && b[17] == 200);
    assert(b[61] == 3 && b[62] == 0x34 && b[63] == 0x12);

    /* Failed publication retains previous contacts; committed release empties state. */
    f.count = 0;
    assert(!nvt_prepare_direct(&f, &p, &n, &pkt));
    assert(pkt.count == 2);
    assert(!nvt_prepare_direct(&f, &p, &n, &pkt));
    assert(pkt.count == 2);
    p = n;
    assert(!nvt_prepare_direct(&f, &p, &n, &pkt));
    assert(!pkt.count);

    /* 64-entry rate ring and 64-bit timestamps. */
    struct nvt_rate r = {0};
    uint64_t avg, m, t = 5000000000ULL;
    nvt_rate_push(&r, t);
    assert(!nvt_rate_get(&r, t, &avg, &m));
    for (unsigned i = 0; i < 70; ++i)
        nvt_rate_push(&r, t += 4000);
    assert(nvt_rate_get(&r, t, &avg, &m) == 250);
    assert(avg == 4000 && m == 4000);
    nvt_rate_push(&r, t += 24000);
    assert(nvt_rate_get(&r, t, &avg, &m) == 232);
    assert(avg == 4317 && m == 24000);
    assert(!nvt_rate_get(&r, t + 100000, &avg, &m));

    r = (struct nvt_rate){0};
    for (unsigned i = 0; i < 32; ++i)
        nvt_rate_push(&r, t += 6061);
    assert(nvt_rate_get(&r, t, &avg, &m) == 165);
    assert(m == 6061);

    puts("PASS NT36536 R166 (TLMM rising-edge latch, ACK-before-SPI, HID dedup/release, 64-entry rate ring)");
    return 0;
}
"""


MEMLAT_TEST = r"""
#include <stdint.h>
#include <assert.h>
#include <stdio.h>

#include "BaldurScmiMemlatProto.h"
#include "BaldurScmiCpufreqProto.h"

static uint32_t digest;
static uint32_t calls;
static uint32_t count;
static uint32_t fail;
static uint32_t fail2;
static uint32_t writes[24];
static uint32_t monitor[24];

static int trace;
static int partial;

static void word(uint32_t v)
{
    for (unsigned i = 0; i < 4; i++) {
        digest = (digest ^ (v & 255U)) * 16777619U;
        v >>= 8;
    }
    count++;
}

static int mock(void *ctx,
                uint32_t seq,
                uint32_t h,
                const uint32_t *w,
                uint32_t n,
                uint32_t *rx,
                uint32_t *nr)
{
    (void)ctx;

    unsigned cmd = h & 255U;

    assert(h == (((seq & 1023U) << 18) | 0x20000U | cmd));

    *nr = 1;
    rx[0] = 0;

    if (!cmd) {
        assert(n == 0);
        *nr = 2;
        rx[1] = 0x10000;
        return 0;
    }

    assert(n >= 4 && n <= 17);
    assert(!w[0]);
    if (w[1] == 0x45545259U) {
        assert(cmd == 0x11 && n == 4 && w[2] == 0x454c454dU && !w[3]);
        rx[0] = partial == 2 ? (uint32_t)-3 : 0;
        rx[1] = 0x1d839000U;
        rx[2] = 1;
        *nr = partial ? 2 : 3;
        return 0;
    }
    assert(w[1] == 0x4d4c4154U);
    assert(w[2] == 0x4d45U);

    calls++;

    if (trace) {
        word(cmd);
        word(n);

        for (unsigned i = 0; i < n; i++)
            word(w[i]);

        if (calls == 13) {
            assert(w[3] == 32);
            assert(n == 17);
            assert(w[6] == 8);
            assert(w[7] == 0x02230266U);
            assert(w[14] == 0x14d51059U);
            assert(!w[15] && !w[16]);
        }
    } else if (cmd == 0x11) {
        assert(n == 7);
        assert(w[3] == 35);
        assert(w[6] == 0);

        if (partial && calls == 2) {
            rx[0] = (uint32_t)-3;
            return 0;
        }

        *nr = 2;
        rx[1] = w[4] == 0 ?
            (w[5] == 1 ? 5333000U : 547000U) :
            w[4] == 1 ? 1350000U :
            (partial ? 2U : w[5] & 1U);

    } else if (cmd == 0x13) {
        assert(n == 4 && w[3] == 37);

    } else {
        assert(cmd == 0x10);
        assert(n == 7);
        assert(w[3] == 33);
        assert(calls <= 24);

        writes[calls - 1] = w[6];
        monitor[calls - 1] = 10 * w[4] + w[5];
    }

    if (calls == fail) return -3;

    if (calls == fail2)
        rx[0] = (uint32_t)-2;

    return 0;
}

static int deny(void *ctx,
                uint32_t h,
                const uint32_t *tx,
                uint32_t n,
                uint32_t *rx,
                uint32_t cap,
                uint32_t *nr)
{
    (void)ctx;

    assert((h & 255) == 6);
    assert(!tx[0]);
    assert(n == 1 && cap >= 1);

    rx[0] = (uint32_t)-3;
    *nr = 1;

    return 0;
}

int main(void)
{
    uint32_t s[128] = {0};
    uint32_t rx[4], n;
    uint32_t h = 0x60011U;

    s[1] = 1;
    s[5] = 12;
    s[6] = h;
    s[7] = 0;
    s[8] = 5333000;

    assert(!ml_reply(s, h, rx, &n));
    assert(n == 2 && rx[1] == 5333000);

    assert(ml_reply(s, h ^ (1U << 18), rx, &n) == -5);

    s[1] = 3;
    assert(ml_reply(s, h, rx, &n) == -4);

    s[1] = 0;
    assert(ml_reply(s, h, rx, &n) == -4);

    s[1] = 1;

    const uint32_t bad[] = {
        0, 4, 9, 24, 0x1ec, UINT32_MAX
    };

    for (unsigned i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        s[5] = bad[i];
        assert(ml_reply(s, h, rx, &n) == -5);
        assert(n == 0);
    }

    s[5] = 8;
    s[7] = (uint32_t)-2;

    assert(!ml_reply(s, h, rx, &n));
    assert(n == 1 && (int32_t)rx[0] == -2);

    unsigned rows = 0;

    for (unsigned i = 0; i < 11; i++) {
        assert(!ml_validate(&ml_mon[i]));
        rows += ml_mon[i].n;
    }

    assert(rows == 41);

    MlMon a = ml_mon[1];

    a.n = 11;
    assert(ml_validate(&a));

    a.n = 0;
    assert(ml_validate(&a));

    a = ml_mon[1];
    a.group = 3;
    assert(ml_validate(&a));

    a = ml_mon[1];
    a.idx = 4;
    assert(ml_validate(&a));

    a = ml_mon[1];
    a.mask = 256;
    assert(ml_validate(&a));

    a = ml_mon[1];
    a.row[1].cpu = a.row[0].cpu;
    assert(ml_validate(&a));

    a = ml_mon[7];
    a.row[1].mem = 2;
    assert(ml_validate(&a));

    assert(ml_clamp(0, 0) == 547000);
    assert(ml_clamp(0, UINT32_MAX) == 5333000);

    assert(ml_clamp(1, 0) == 282000);
    assert(ml_clamp(1, UINT32_MAX) == 1350000);

    assert(ml_clamp(2, 0) == 0);
    assert(ml_clamp(2, 2) == 1);

    Ml m = {.xfer = mock};

    trace = 1;
    digest = 2166136261U;

    assert(!ml_start(&m));
    assert(m.running);
    assert(m.serial == 77);

    assert(calls == 76);
    assert(count == 887);
    assert(digest == 0x3a4a3eadU);

    trace = 0;
    calls = 0;

    assert(ml_floor(&m, -1));
    assert(ml_floor(&m, 2));
    assert(!ml_floor(&m, 0));
    assert(!calls);

    assert(!ml_floor(&m, 1));
    assert(calls == 11 && m.mode == 1);
    assert(writes[0] == 5333000);
    assert(writes[4] == 1350000);
    assert(writes[10] == 1);

    calls = 0;

    assert(!ml_floor(&m, 0));
    assert(calls == 11 && !m.mode);
    assert(writes[0] == 547000);
    assert(writes[4] == 282000);
    assert(writes[10] == 0);

    /* Timed-out fifth write, then complete rollback. */
    calls = 0;
    fail = 5;

    assert(ml_floor(&m, 1) == -3);
    assert(!m.mode && !m.rollback);
    assert(calls == 10);

    for (unsigned i = 0; i < 5; i++)
        assert(monitor[i] == monitor[9 - i]);

    assert(writes[5] == 282000);
    assert(writes[9] == 547000);

    /* Second failure during restoration. */
    calls = 0;
    fail2 = 6;

    assert(ml_floor(&m, 1) == -3);
    assert(m.mode == -1);
    assert(m.rollback == -6);
    assert(ml_floor(&m, 1) == -8);

    fail = fail2 = calls = 0;

    assert(!ml_floor(&m, 0));
    assert(!m.mode && calls == 11);

    MlVotes v;

    calls = 0;
    m.serial = 1023;

    uint64_t base = 0;
    const uint32_t param = m.param;
    const int32_t status = m.status;
    assert(!ml_telemetry_base(&m, &base) && base == 0x11d839000ULL && m.serial == 1024);
    partial = 1;
    assert(ml_telemetry_base(&m, &base) == -5 && !base);
    partial = 2;
    assert(ml_telemetry_base(&m, &base) == -6 && !base);
    assert(param == m.param && status == m.status && !m.mode);
    partial = 0;
    m.serial = 1023;
    assert(!ml_read(&m, &v));
    assert(calls == 11);
    assert(v.valid == 0x7ff);
    assert(!v.bad);
    assert(v.max[0] == 5333000);
    assert(v.max[1] == 1350000);
    assert(v.max[2] == 1);

    partial = 1;
    calls = 0;

    assert(ml_read(&m, &v) == -6);
    assert(v.valid == 0x7fd);
    assert(v.bad == 0);
    assert(v.max[2] == 1U && v.qos_raw[0] == 2U && v.qos_raw[3] == 2U);
    assert(v.max[0] == 547000);
    assert(m.status == -3);

    assert(!ml_stop(&m));
    assert(!m.running);
    assert(ml_floor(&m, 1));

    Ml broken = {.xfer = mock};

    trace = 1;
    calls = 0;
    fail2 = 5;

    assert(ml_start(&broken) == -6);
    assert(!broken.running);
    assert(calls == 5);
    assert(broken.status == -2);
    assert(broken.param == 23);

    struct wuji_scmi_transport tr = {NULL, deny};
    struct wuji_limits z;

    assert(wuji_limits_capture(&tr, 0, 0, 0, 0, &z) == -3);

    assert(!z.io && z.st == -3);

    puts("PASS R167 MEMLAT wire, maps, votes, rollback and PDP status");

    return 0;
}
"""

A840_IFPC_TEST = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "BaldurA840Ifpc.h"

struct mock_gpu {
    uint32_t aperture;
    uint32_t aperture_writes;
    uint32_t reads;
};

static uint32_t mock_rd(void *ctx, uint32_t reg) {
    struct mock_gpu *g = (struct mock_gpu *)ctx;
    g->reads++;
    return 0xA0000000u ^ (g->aperture & 0x0007f000u) ^ reg;
}

static void mock_wr(void *ctx, uint32_t reg, uint32_t val) {
    struct mock_gpu *g = (struct mock_gpu *)ctx;
    assert(reg == BALDUR_A840_CP_APERTURE_CNTL_HOST);
    g->aperture = val;
    g->aperture_writes++;
}

int main(void) {
    assert(BALDUR_A840_GMU_KEEPALIVE == 0x1f7e4u);
    assert(BALDUR_A840_GMU_PWR_CLK_STATUS == 0x1f7e8u);
    assert(BALDUR_A840_GMU_RPMH_POWER_STATE == 0x1f7e9u);
    assert(BALDUR_A840_GMU_ALWAYS_ON_COUNTER_L == 0x1f840u);
    assert(BALDUR_A840_GMU_ALWAYS_ON_COUNTER_H == 0x1f841u);
    assert(BALDUR_A840_GMU_CGC_MODE_CNTL == 0x23b09u);
    assert(baldur_a840_ahb_config(150u, 3410u) == 0x1b11u);
    assert(baldur_a840_ahb_config(128u, 2048u) == 0x1b10u);
    assert(baldur_a840_ahb_config(128u, 2049u) == 0x1b11u);
    assert(baldur_a840_ahb_config(150u, 1100u) == 0u);
    assert(baldur_a840_ahb_config(0u, 3410u) == 0u);
    assert(baldur_a840_ahb_config(UINT32_MAX, UINT32_MAX) == 0u);
    assert(BALDUR_A840_GMU_CGC_DELAY_CNTL == 0x23b0au);
    assert(BALDUR_A840_GMU_CGC_HYST_CNTL == 0x23b0bu);
    assert(BALDUR_A840_GMU_AO_AHB_FENCE_CTRL == 0x23b10u);
    assert(BALDUR_A840_RBBM_CLOCK_CNTL_GLOBAL == 0x0009au);
    assert(BALDUR_A840_RBBM_CGC_GLOBAL_LOAD_CMD == 0x0009bu);
    assert(BALDUR_A840_RBBM_CGC_P2S_TRIG_CMD == 0x0009cu);
    assert(BALDUR_A840_RBBM_CGC_P2S_STATUS == 0x0009fu);
    assert(BALDUR_A840_GMU_OOB_PERF_SET_REQ == (1u << 28));
    assert(BALDUR_A840_GMU_OOB_PERF_SET_ACK == (1u << 30));
    assert(BALDUR_A840_GMU_OOB_PERF_SET_CLR == (1u << 29));
    assert(BALDUR_A840_IFPC_GLOBAL_COUNT == 17u && BALDUR_A840_IFPC_PROTECT_COUNT == 54u);
    assert(BALDUR_A840_DYN_ENTRY_COUNT == 31u && BALDUR_A840_DYN_TRIPLET_COUNT == 65u);
    assert(BALDUR_A840_PWRUP_TOTAL_BYTES == 1748u);
    assert(BALDUR_A840_PWRUP_TOTAL_BYTES <= 0x2000u);
    assert(BALDUR_A840_GMU_IDLE_PAIR_BASE == 0x1c400u + (0x10007f98u - 0x10004000u) / 4u);
    struct baldur_a840_idle_sample sample = {0};
    sample.pipe[2] = 0x007fffffu;
    sample.cp2gmu = 6;
    sample.pairs[8] = sample.pairs[9] = 22;
    assert(baldur_a840_idle_blockers(&sample) == 0);
    sample.pipe[0] = 1u << 31;
    sample.pipe[2] |= 1u << 23;
    sample.cp2gmu |= 8;
    sample.context = sample.keep = sample.preempt = 1;
    sample.pairs[9]++;
    assert(baldur_a840_idle_blockers(&sample) == 0x87du);
    sample.cp2gmu = 1;
    sample.pairs[0]++;
    assert(baldur_a840_idle_blockers(&sample) == 0x8fdu);

    const uint16_t pri[] = {0, 0x40, 0x80}, sec[] = {0, 0x32, 0x40, 0, 0};
    const unsigned ns = baldur_a840_arc_count(sec, 5);
    uint32_t vote = 0;
    assert(ns == 3 && baldur_a840_arc_count(sec, 1) == 0);
    const uint32_t fw_header[] = {0, 0, 2, 0x50030021u};
    const uint32_t other_header[] = {0, 0, 2, 0x50030020u};
    assert(baldur_a840_vrb_header(fw_header) && !baldur_a840_vrb_header(other_header));
    uint32_t vrb[BALDUR_A840_VRB_WORDS] = {1024};
    const uint32_t va_vrb = 0x6000c000u;
    assert(!baldur_a840_vrb_ready(vrb, va_vrb, va_vrb, va_vrb));
    vrb[18] = 1;
    assert(baldur_a840_vrb_ready(vrb, va_vrb, va_vrb, va_vrb));
    assert(!baldur_a840_vrb_ready(vrb, va_vrb, va_vrb, 0));
    assert(!baldur_a840_vrb_ready(vrb, va_vrb, 0, va_vrb));
    assert(!baldur_a840_vrb_ready(vrb, 0, 0, 0));
    vrb[0] = 4096;
    assert(!baldur_a840_vrb_ready(vrb, va_vrb, va_vrb, va_vrb));
    assert(baldur_a840_gmu_corner(pri, 3, 1, sec, ns, 2));
    assert(!baldur_a840_gmu_corner(pri, 3, 1, sec, ns, 1));
    assert(!baldur_a840_gmu_corner(pri, 3, 3, sec, ns, 2));
    assert(!baldur_a840_gmu_corner(pri, 3, 0, sec, ns, ~0u));
    assert(baldur_a840_debug_khz(4098, 16386, 0x4000) == 19200);
    assert(baldur_a840_debug_khz(0, 16386, 0x4000) == 0);
    assert(baldur_a840_debug_khz(71, 71, 0x4000) == 0);
    assert(baldur_a840_debug_khz(1, 2, 0x1000) == 0);
    assert(baldur_a840_debug_khz(1, 0x1ffffff, 0x4000) == 0);
    assert(baldur_a840_clock_matches(baldur_a840_debug_khz(42699, 170702, 0x4000), 200000));
    assert(baldur_a840_clock_matches(baldur_a840_debug_khz(101420, 405419, 0x4000), 475000));
    assert(!baldur_a840_clock_matches(200000, 475000));
    assert(baldur_a840_arc_vote(0x32, pri, 3, sec, ns, &vote) && vote == 0x00400201u);
    assert(baldur_a840_arc_vote(0x80, pri, 3, sec, ns, &vote) && vote == 0x00800202u);
    assert(baldur_a840_arc_vote(0, pri, 3, sec, ns, &vote) && vote == 0);
    assert(!baldur_a840_arc_vote(0x81, pri, 3, sec, ns, &vote));
    assert(!baldur_a840_arc_vote(0x40, pri, 3, sec, 0, &vote));
    for (unsigned i = 0; i < 32; ++i) {
        uint32_t dep = baldur_a840_gx_dependency(i);
        assert((dep >> 14) == 0x3ffff && ((dep >> 8) & 63u) == i && (dep & 255u) == 255u);
    }
    uint32_t table[BALDUR_A840_DCVS_CX + 4] = {2, 2, 0, 0xffffffff, 0, 0x400201, 0xffffc2ff, 160000};
    table[BALDUR_A840_DCVS_CX + 2] = 0x380101;
    table[BALDUR_A840_DCVS_CX + 3] = 475000;
    const uint32_t gx[] = {0, 0xffffffff, 0, 0x400201, baldur_a840_gx_dependency(2), 160000};
    const uint32_t cx[] = {0, 0, 0x380101, 475000};
    struct baldur_a840_dcvs_diff dcvs = baldur_a840_check_dcvs(table, gx, 2, cx, 2);
    assert(dcvs.gx == 2 && dcvs.cx == 2 && !dcvs.gx_vote && !dcvs.dependency &&
           !dcvs.gx_freq && !dcvs.cx_vote && !dcvs.cx_freq);
    table[6] &= 0x0fffffff;
    ++table[BALDUR_A840_DCVS_CX + 3];
    dcvs = baldur_a840_check_dcvs(table, gx, 2, cx, 2);
    assert(dcvs.dependency == 1 && dcvs.cx_freq == 1 && !dcvs.gx_vote && !dcvs.cx_vote && !dcvs.gx_freq);
    const uint32_t msg[] = {0x104a0f, 0, 1, 19, 3};
    uint32_t ring[] = {1, 19, 3, 0, 0, 0, 0x104a0f, 0};
    assert(baldur_a840_minbw_payload(1, true, true, 12) == 0x00011e00u);
    assert(!baldur_a840_minbw_payload(0, true, true, 12));
    assert(!baldur_a840_minbw_payload(1, false, true, 12));
    assert(!baldur_a840_minbw_payload(1, true, false, 12));
    assert(!baldur_a840_minbw_payload(1, true, true, 1));
    assert(baldur_a840_table_ack(msg[0], 0x01030f, msg[0] | (1u << 19)));
    assert(!baldur_a840_table_ack(msg[0], 0x01020f, msg[0]));
    assert(!baldur_a840_table_ack(msg[0], 0x01030f, msg[0] ^ 1u));
    assert(!baldur_a840_table_ack(msg[0], 0x01030f, msg[0] ^ (1u << 20)));
    assert(!baldur_a840_table_ack(msg[0], 0x00030f, msg[0]));
    assert(!baldur_a840_hfi_diff(ring, 8, 6, msg, 5));
    ++ring[1];
    assert(baldur_a840_hfi_diff(ring, 8, 6, msg, 5) == 1);
    assert(baldur_a840_hfi_diff(ring, 8, 8, msg, 5) == UINT32_MAX);
    table[0] = 33;
    assert(baldur_a840_check_dcvs(table, gx, 2, cx, 2).gx == 33);
    assert(baldur_a840_gx_wait_config(0xf8223800u, 0x04070000u) == 0xf822f800u);
    assert(baldur_a840_gx_wait_config(0xf8223007u, 0x04070000u) == 0xf822f807u);
    assert(baldur_a840_gx_wait_config(0xf8223800u, 0x04060000u) == 0xf8223800u);
    assert(baldur_a840_gx_wait_config(0, 0x04070000u) == 0);
    assert(baldur_a840_clock_vote(0x08000000u) == 0x08000001u);
    assert(baldur_a840_clock_vote(0x08000003u) == 0x08000003u);
    assert(baldur_a840_clock_vote(0x88000002u) == 0x88000003u);
    unsigned votes = 0;
    for (unsigned i = 0; i < BALDUR_A840_GPUCC_COUNT; ++i) {
        unsigned bit = baldur_a840_gpucc_order[i];
        assert(bit < 11 && !(votes & (1u << bit)));
        votes |= 1u << bit;
        if (i == 5) assert(votes == 0x707u);
    }
    assert(votes == 0x7ffu);
    assert(baldur_a840_cgc_mode(0) == 0 && baldur_a840_cgc_mode(1) == 0x02220000u);
    assert(baldur_a840_gbif_gate_off(0x20023001u, 1) == 0x20003001u);
    assert(baldur_a840_gbif_gate_off(0x20023001u, 0) == 0x20023000u);
    assert(baldur_a840_gx_wait_config(UINT32_MAX, UINT32_MAX) == UINT32_MAX);

    uint8_t buf[4096];
    memset(buf, 0xCC, sizeof(buf));
    struct mock_gpu g = { 0xdeadbeefu, 0u, 0u };
    size_t written = 0;

    /* Reject undersized buffer cleanly */
    assert(baldur_a840_ifpc_pack_pwrup(mock_rd, mock_wr, &g, 0x7u, buf, BALDUR_A840_PWRUP_TOTAL_BYTES - 1u, &written) == -1);

    /* Pack with slice_mask=0x6 (first active slice = 1) */
    assert(baldur_a840_ifpc_pack_pwrup(mock_rd, mock_wr, &g, 0x6u, buf, sizeof(buf), &written) == 0);
    assert(written == BALDUR_A840_PWRUP_TOTAL_BYTES);
    assert(g.aperture == 0u);
    assert(g.reads == 71u + 48u + 65u);

    const uint32_t *w = (const uint32_t *)(const void *)buf;
    assert(w[0] == 0u && w[1] == 0u && w[2] == 0u);
    assert(w[3] == 0x00413047u);
    /* First IFPC entry (0x0440) and last CP_PROTECT_GLOBAL (0x088f) */
    assert(w[4] == 0x0440u && w[5] == (0xA0000000u ^ 0x0440u));
    assert(w[4 + 70 * 2] == 0x088fu && w[4 + 70 * 2 + 1] == (0xA0000000u ^ 0x088fu));
    assert(w[4 + 16 * 2] == 0x08b6u);
    for (unsigned i = 0; i < 53; ++i)
        assert(w[4 + (17 + i) * 2] == 0x0850u + i);
    /* First pwrup fixed (0xae6b) and last bicubic (0xb619) */
    const uint32_t *pw = w + 4 + 71 * 2;
    assert(pw[0] == 0xae6bu && pw[47 * 2] == 0xb619u);
    /* Dynamic triplets: word[0] MUST be (pipe << 12) WITHOUT slice bit; value read WITH slice 1 (1<<16) */
    const uint32_t *dyn = pw + 48 * 2;
    assert(dyn[0] == (1u << 12) && dyn[1] == 0x8600u);
    assert(dyn[2] == (0xA0000000u ^ ((1u << 12) | (1u << 16)) ^ 0x8600u));
    /* Only slot 15 is implemented in the per-pipe restore list. */
    const unsigned expected[] = {0, 31, 22, 4, 2, 2, 2, 2};
    unsigned counts[8] = {0}, terminal[8] = {0}, prev = 0;
    for (unsigned t = 0; t < BALDUR_A840_DYN_TRIPLET_COUNT; ++t) {
        const uint32_t pipe = dyn[t * 3] >> 12, reg = dyn[t * 3 + 1];
        assert(pipe >= 1 && pipe <= 7 && pipe >= prev && dyn[t * 3] == pipe << 12);
        assert(dyn[t * 3 + 2] == (0xA0000000u ^ (pipe << 12) ^ (1u << 16) ^ reg));
        assert(reg < 0x08a0u || reg >= 0x08afu);
        if (reg == 0x08afu) ++terminal[pipe];
        ++counts[pipe];
        prev = pipe;
    }
    for (unsigned i = 1; i <= 7; ++i) {
        assert(counts[i] == expected[i]);
        assert(terminal[i] == (i <= 3 ? 1u : 0u));
    }
    /* Tail bytes untouched */
    assert(buf[BALDUR_A840_PWRUP_TOTAL_BYTES] == 0xCCu);

    uint32_t live[BALDUR_A840_PWRUP_TOTAL_BYTES / 4];
    memcpy(live, w, sizeof(live));
    const struct baldur_a840_profile profile = baldur_a840_sample_profile(live);
    assert(profile.sp == (0xA0000000u ^ 0xae03u) && profile.sp2 == (0xA0000000u ^ 0xae09u));
    assert(profile.rb_br == (0xA0000000u ^ 0x11000u ^ 0x8e04u));
    assert(profile.rb_bv == (0xA0000000u ^ 0x12000u ^ 0x8e04u));
    struct baldur_a840_reg_delta diff = baldur_a840_ifpc_diff(w, live);
    assert(!diff.layout && !diff.reg && !diff.values[0] && !diff.values[1] && !diff.values[2]);
    live[3] = 0xffffffff;
    assert(baldur_a840_sample_profile(live).rb_bv == profile.rb_bv);
    live[4 + 2*71] ^= 8;
    live[4 + 2*(71+48)] ^= 0x1000;
    live[5] ^= 4;
    live[5 + 2*71] ^= 1;
    live[sizeof(live)/4-1] ^= 2;
    diff = baldur_a840_ifpc_diff(w, live);
    assert(diff.layout == 3 && diff.reg == 0x440 && diff.saved == w[5] && diff.live == live[5]);
    assert(diff.values[0] == 1 && diff.values[1] == 1 && diff.values[2] == 1);

    /* Load-gated OOB pause policy */
    assert(!baldur_a840_ifpc_should_pause(10u, 900u, true, true, 0u, 1000u, true));  /* screen off => ALWAYS release */
    assert(!baldur_a840_ifpc_should_pause(10u, 900u, true, false, 0u, 20u, false));  /* 50ms debounce */
    assert(baldur_a840_ifpc_should_pause(5u, 200u, true, false, 0u, 60u, false));    /* OPP >= 5 pauses */
    assert(baldur_a840_ifpc_should_pause(2u, 400u, false, false, 0u, 60u, false));   /* busy >= 35% pauses */
    assert(baldur_a840_ifpc_should_pause(1u, 0u, false, false, 100u, 500u, true));   /* <150ms quiet stays paused */
    assert(!baldur_a840_ifpc_should_pause(1u, 0u, false, false, 150u, 500u, true));  /* >=150ms quiet resumes IFPC */

    puts("PASS R173 A840 GMU IFPC+HWCG offsets, OOB_PERFCOUNTER_SET, 71/48/65 pwrup_reglist (1748 B), and load-gate policy");
    return 0;
}
"""

DISP_STANDBY_TEST = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include "BaldurDisplayStandbyProto.h"

int main(void) {
    /* 1. Verify exact LP DCS 0-param & 1-param little-endian short-write packets */
    assert(baldur_dsi_pack_dcs_short(0u, 0x28u, false, 0u, true) == 0x80050028u);
    assert(baldur_dsi_pack_dcs_short(0u, 0x10u, false, 0u, true) == 0x80050010u);
    assert(baldur_dsi_pack_dcs_short(0u, 0x11u, false, 0u, true) == 0x80050011u);
    assert(baldur_dsi_pack_dcs_short(0u, 0x29u, false, 0u, true) == 0x80050029u);
    assert(baldur_dsi_pack_dcs_short(0u, 0x51u, true, 0xFFu, true) == 0x8015FF51u);

    /* 2. Verify NO gateable Kaanapali CBCR is ever a forbidden AON/AHB/GDSC/RSCC register */
    for (uint32_t i = 0; i < BALDUR_DISP_STANDBY_GATE_COUNT; ++i) {
        assert(!baldur_disp_cbcr_is_forbidden(baldur_disp_standby_cbcrs[i].offset));
    }
    assert(baldur_disp_cbcr_is_forbidden(BALDUR_DISPCC_MDP_CBCR));
    assert(baldur_disp_cbcr_is_forbidden(BALDUR_DISPCC_AHB_CBCR));
    assert(baldur_disp_cbcr_is_forbidden(BALDUR_DISPCC_MDSS_GDSC));
    assert(baldur_disp_cbcr_is_forbidden(BALDUR_DISPCC_INT2_GDSC));
    assert(baldur_disp_cbcr_is_forbidden(BALDUR_DISPCC_RSCC_AHB_CBCR));
    assert(baldur_disp_cbcr_is_forbidden(BALDUR_DISPCC_XO_CBCR));

    /* 3. Verify baseline-filtered & DP-aware gate mask */
    uint32_t base[BALDUR_DISP_STANDBY_GATE_COUNT];
    for (uint32_t i = 0; i < BALDUR_DISP_STANDBY_GATE_COUNT; ++i) base[i] = 0x00000001u; /* running */
    base[8] = 0x80000000u; /* esync0 halted at baseline -> must NOT gate */
    const uint32_t no_dp = baldur_disp_standby_gate_mask(base, false);
    const uint32_t wi_dp = baldur_disp_standby_gate_mask(base, true);
    assert((no_dp & (1u << 8)) == 0u);
    assert((no_dp & (1u << 11)) != 0u && (no_dp & (1u << 12)) != 0u);
    assert((wi_dp & (1u << 11)) == 0u && (wi_dp & (1u << 12)) == 0u); /* DP active protects VSYNC + MDP_LUT */
    assert((wi_dp & 0xFFu) == 0xFFu); /* DSI0/1 private clocks still gated */

    /* 4. Verify patch 0065 pre-sleep 120 Hz guard & patch 0097 slave-before-master order */
    assert(baldur_disp_standby_pre_sleep_hz(BALDUR_DISP_STANDBY_AUDIT, 60u) == 0u);
    assert(baldur_disp_standby_pre_sleep_hz(BALDUR_DISP_STANDBY_DCS, 60u) == 120u);
    assert(baldur_disp_standby_pre_sleep_hz(BALDUR_DISP_STANDBY_DCS_CLK, 30u) == 120u);
    assert(baldur_disp_standby_pre_sleep_hz(BALDUR_DISP_STANDBY_DCS_CLK, 120u) == 0u);
    assert(baldur_disp_standby_pre_sleep_hz(BALDUR_DISP_STANDBY_DCS_CLK, 165u) == 0u);
    uint32_t order[2] = { 0, 0 };
    baldur_disp_standby_intf_order(order);
    assert(baldur_dsi_short_dma_ctrl(0xE1000000u) == 0x14000000u);
    assert(baldur_dsi_short_dma_ctrl(0x14000000u) == 0x14000000u);
    assert(BALDUR_DSI_CLK_FORCE_ON == 0x200b3fu && BALDUR_DSI_TPG_SHORT_FIFO == 0x30006u);
    assert(BALDUR_DSI_V210_TPG_DMA_DATA == 0x17cu && BALDUR_DSI_V210_CMD_CFG == 0x390u);
    struct baldur_disp_wake_frames w = {0};
    assert(!baldur_disp_wake_sample(&w, 4, 9, true, 8, 0, 0));
    assert(!baldur_disp_wake_sample(&w, 5, 9, true, 8, 0, 0));
    assert(!baldur_disp_wake_sample(&w, 5, 10, true, 8, 0, 0) && w.clean == 1);
    assert(!baldur_disp_wake_sample(&w, 6, 11, true, 0x2008, 0, 0) && !w.valid);
    assert(!baldur_disp_wake_sample(&w, 7, 12, true, 8, 0x80, 0));
    assert(!baldur_disp_wake_sample(&w, 8, 13, true, 8, 0, 1));
    assert(!baldur_disp_wake_sample(&w, 9, 14, false, 8, 0, 0));
    assert(!baldur_disp_wake_sample(&w, 10, 15, true, 8, 0, 0));
    assert(!baldur_disp_wake_sample(&w, 0xffffffffu, 20, true, 8, 0, 0));
    assert(!baldur_disp_wake_sample(&w, 0, 21, true, 8, 0, 0));
    assert(baldur_disp_wake_sample(&w, 1, 22, true, 8, 0, 0));
    assert(order[0] == 0x00190000u && order[1] == 0x0018F000u);

    /* 5. Verify DSI CMD DMA PA is VM16K-aligned and disjoint from BaldurAudio [0xD0000000, 0xD0020000) */
    assert((BALDUR_DSI_CMD_DMA_PA_DEFAULT & 0x3FFFULL) == 0ULL);
    assert(BALDUR_DSI_CMD_DMA_PA_DEFAULT >= 0xD0020000ULL);
    assert(BALDUR_DSI_CMD_DMA_PA_DEFAULT + BALDUR_DSI_CMD_DMA_MAP_SIZE <= 0xD0080000ULL);
    assert(BALDUR_PANEL_DELAY_ON_29_MS == 40u);

    puts("PASS R172 SM8850P Display Standby LP DCS, Kaanapali 13-CBCR DP-safe mask, patch 0065/0097 & DMA PA");
    return 0;
}
"""

ARMCPU_SLEEP_TEST = r"""
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include "ArmCpuSleep.h"

int main(void) {
    uint32_t saved[ARMCPU_SLEEP_SPI_WORDS] = { 0 };
    uint32_t keep[ARMCPU_SLEEP_SPI_WORDS] = { 0 };
    saved[1] = (1u << 5) | (1u << 9);
    const uint32_t wake[2] = { 32u + 5u, 32u + 7u };
    armcpu_sleep_keep(saved, wake, 2u, keep);
    assert(keep[1] == (1u << 5));
    assert(armcpu_sleep_armed(keep) == 1);

    uint32_t pend[ARMCPU_SLEEP_SPI_WORDS] = { 0 };
    pend[1] = (1u << 5) | (1u << 9);
    assert(armcpu_sleep_pending_source(pend, keep) == 37u);

    uint64_t tick_at = 1000u;
    assert(armcpu_sleep_timer(999u, 5000u, &tick_at, 1000u) == ArmcpuTimerNothing);
    assert(armcpu_sleep_timer(1000u, 5000u, &tick_at, 1000u) == ArmcpuTimerTick && tick_at == 2000u);
    assert(armcpu_sleep_timer(5000u, 5000u, &tick_at, 1000u) == ArmcpuTimerWake);

    assert(armcpu_sleep_deep_state(0x0200c354u, 0x80001000ULL, 0, 0) == 0x0200c354u);
    assert(armcpu_sleep_deep_state(0x0200c354u, 0x80001000ULL, 1, 0) == 0u);
    assert(armcpu_sleep_deep_state(0x0200c354u, 0x80001000ULL, 1, 1) == 0x0200c354u);
    assert(armcpu_sleep_deep_after_inline(0x0200c354u, 0) == 0x0200c354u);
    assert(armcpu_sleep_deep_after_inline(0x0200c354u, -2) == 0u);
    assert(ArmcpuDeepSlotCount == ARMCPU_SLEEP_DEEP_SLOTS);
    assert(armcpu_sleep_ss3_ready(0x0200c354u, 0, armcpu_sleep_next(ARMCPU_SLEEP_NEVER, 500), 0, 0));
    assert(!armcpu_sleep_ss3_ready(0x0200c354u, -1, 500, 0, 0));
    assert(!armcpu_sleep_ss3_ready(0x0200c354u, 0, ARMCPU_SLEEP_NEVER, 0, 0));
    assert(!armcpu_sleep_ss3_ready(0x0200c354u, 0, 500, 1, 0));
    assert(!armcpu_sleep_ss3_ready(0x0200c354u, 0, 500, 0, 1));
    assert(!armcpu_sleep_ss3_ready(0x01000054u, 0, 500, 0, 0));

    puts("PASS R172 ArmCpuSleep wake-mask, timer, and PSCI deep-state helpers");
    return 0;
}
"""


def gpuss_source() -> str:
    core = (ROOT / "package/BaldurA840/BaldurA840Core.c").read_text(encoding="utf-8")
    a = core.index("#define GPUSS_ALL 0x7ffu")
    b = core.index("static uint32_t\ngpu_thermal_limit(", a)
    kicks = core[core.index("enum { GPU_KICK_RESUME"):core.index("static uint32_t gpu_follow_enabled;")]
    hz = core[core.index("#define DCVS_WAKE_HZ"):core.index("enum gpu_boost_reason {")]
    ui = core[core.index("struct gpu_ui_window {"):core.index("#define UCHE_CLIENT_PF_A8XX")]
    return GPUSS_HOST + kicks + core[a:b] + hz + ui + GPUSS_TEST


def run_test(name: str, compiler: str, std: str, sources: list[str], extra_flags: list[str], stdin_src: str | None = None):
    with tempfile.TemporaryDirectory(prefix=f"baldur-{name}-") as td:
        bin_path = Path(td) / name
        cmd = [compiler, std, "-O1", "-g", "-Wall", "-Wextra", "-Werror", *extra_flags, *sources, "-o", str(bin_path)]
        if stdin_src is not None:
            cmd[-2:-2] = ["-x", "c++" if compiler == "c++" else "c", "-"]
        subprocess.run(cmd, input=stdin_src, text=True if stdin_src is not None else False, check=True)
        subprocess.run([str(bin_path)], check=True)


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--sanitize", action="store_true")
    args = ap.parse_args()
    san = ["-fsanitize=address,undefined", "-fno-sanitize-recover=all"] if args.sanitize else []

    # 1. CPU Joint DVFS
    with tempfile.TemporaryDirectory(prefix="baldur-cpufreq-") as td:
        main_c = Path(td) / "test_cpufreq.c"
        main_c.write_text(CPUFREQ_TEST, encoding="utf-8")
        run_test(
            "cpufreq", "cc", "-std=gnu11",
            [str(ROOT / "package/BaldurPlatformIpc/BaldurScmiCpufreqProto.c"), str(main_c)],
            [*san, "-I", str(ROOT / "package/BaldurPlatformIpc")],
        )

    # 1b. R167 CPUCP SCMI MEMLAT (11 monitors / 41 pairs / FNV-1a 0x3A4A3EAD / rollback) + PDP limits status
    ipc = ROOT / "package/BaldurPlatformIpc"
    run_test(
        "memlat",
        "cc",
        "-std=gnu11",
        [
            str(ipc / "BaldurScmiMemlatProto.c"),
            str(ipc / "BaldurScmiCpufreqProto.c"),
        ],
        [*san, "-I", str(ipc)],
        stdin_src=MEMLAT_TEST,
    )

    # 2. Battery PD protocol
    run_test(
        "battery", "c++", "-std=c++17",
        [],
        [*san, "-I", str(ROOT / "package/BaldurUsbDp")],
        stdin_src=BATTERY_TEST,
    )

    # 3. Audio AW88480 / 0x2308 SmartPA
    with tempfile.TemporaryDirectory(prefix="baldur-audio-") as td:
        main_c = Path(td) / "test_audio.c"
        main_c.write_text(AUDIO_TEST, encoding="utf-8")
        run_test(
            "audio", "cc", "-std=gnu11",
            [
                str(ROOT / "package/BaldurAudio/wuji_aw88480_proto.c"),
                str(main_c),
            ],
            [*san, "-I", str(ROOT / "package/BaldurAudio"), "-I", str(ROOT / "package/BaldurPlatformIpc")],
        )

    # 4. GPUSS R67 smoothing + CPU-proxy smoothing + TSENS5 DDR (95/98/101 C)
    run_test("gpuss", "cc", "-std=gnu11", [], san, stdin_src=gpuss_source())

    # 5. DPU13 SMMU SID 0x0800 + zero-conflict cursor + 3-buffer flip state machine + ZC full-page hash
    with tempfile.TemporaryDirectory(prefix="baldur-dpu13-") as td:
        main_c = Path(td) / "test_dpu13.c"
        main_c.write_text(DPU13_TEST, encoding="utf-8")
        run_test(
            "dpu13", "cc", "-std=gnu11",
            [str(ROOT / "package/BaldurDpuDisplay/BaldurDpuProto.c"), str(main_c)],
            [*san, "-I", str(ROOT / "package"), "-I", str(ROOT / "package/BaldurDpuDisplay")],
        )

    # 6. AudioReach GPR capture builders + READ_DONE offset==0 fix
    with tempfile.TemporaryDirectory(prefix="baldur-audio-gpr-") as td:
        main_c = Path(td) / "test_audio_gpr.c"
        main_c.write_text(AUDIO_GPR_TEST, encoding="utf-8")
        run_test(
            "audio_gpr", "cc", "-std=gnu11",
            [str(ROOT / "package/BaldurAudio/wuji_audio_gpr_proto.c"), str(main_c)],
            [*san, "-I", str(ROOT / "package/BaldurAudio")],
        )

    # 7. NT36536 TLMM rising-edge latch, ACK-before-SPI, HID dedup/release, and 64-entry rate ring
    touch = ROOT / "package/BaldurTouch"
    run_test(
        "touch",
        "cc",
        "-std=gnu11",
        [str(touch / "BaldurNt36536.c")],
        [*san, "-I", str(touch)],
        stdin_src=TOUCH_TEST,
    )

    # 8. R172 Adreno 840 GMU IFPC offsets, 71/48/65 pwrup_reglist packer, and load-gate policy
    run_test(
        "a840_ifpc",
        "cc",
        "-std=gnu11",
        [],
        [*san, "-I", str(ROOT / "package/BaldurA840")],
        stdin_src=A840_IFPC_TEST,
    )

    # 9. R172 SM8850P Dual-DSI v2.10 LP DCS, Kaanapali 13-CBCR DP-safe gate mask, patch 0065/0097 & DMA PA
    run_test(
        "disp_standby",
        "cc",
        "-std=gnu11",
        [],
        [*san, "-I", str(ROOT / "package/BaldurDpuDisplay")],
        stdin_src=DISP_STANDBY_TEST,
    )

    # 10. R172 ArmCpuSleep wake-mask, virtual timer & PSCI deep-state helpers
    run_test(
        "armcpu_sleep",
        "cc",
        "-std=gnu11",
        [],
        [*san, "-I", str(ROOT / "package/BaldurArmCpu")],
        stdin_src=ARMCPU_SLEEP_TEST,
    )

    # 11. LPASS boot bandwidth handover and AP sleep notification.
    run_test(
        "adsp_sleep",
        "cc",
        "-std=gnu11",
        [str(ROOT / "package/BaldurPlatformIpc/BaldurQcomSmp2p.c"),
         str(ROOT / "package/BaldurPlatformIpc/BaldurQcomRpmh.c"),
         str(ROOT / "package/BaldurPlatformIpc/BaldurQcomMdt.c"),
         str(ROOT / "package/BaldurAudio/wuji_adsp_pas_proto.c")],
        [*san, "-I", str(ROOT / "package/BaldurAudio")],
        stdin_src=ADSP_SLEEP_TEST,
    )


if __name__ == "__main__":
    main()
