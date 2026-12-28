/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef WUJI_ADSP_SMP2P_H
#define WUJI_ADSP_SMP2P_H

#include "../BaldurPlatformIpc/BaldurQcomSmp2p.h"

/* The board's sleepstate-out belongs to LPASS. Bit 12 means AP awake.
 * The caller rings the SMP2P doorbell only after a change. */
static inline int
wuji_adsp_sleepstate(QcomSmp2p *p, int entry, int awake)
{
    if (!p || !p->out || (unsigned)entry >= QCOM_SMP2P_MAX_ENTRIES) return -1;
    return qcom_smp2p_update(p, entry, 1U << 12, awake ? 1U << 12 : 0U);
}
#endif
