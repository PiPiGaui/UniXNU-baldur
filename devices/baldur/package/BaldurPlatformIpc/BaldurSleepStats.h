/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef BALDUR_SLEEP_STATS_H
#define BALDUR_SLEEP_STATS_H

#include "BaldurQcomSmem.h"

/* The SMEM sleep record and RPMh v4 record have the same wire layout. */
struct RpmhSleepCounter {
	uint32_t tag, count;
	uint64_t entry, exit, ticks;
};
static_assert(sizeof(RpmhSleepCounter) == 32, "sleep record size");

static inline int
baldur_sleep_item(const QcomSmem &smem, uint16_t host, uint16_t item, uint32_t &off)
{
	QcomSmemPartition part = {};
	const uint16_t local = host == QCOM_SMEM_HOST_GLOBAL ? QCOM_SMEM_HOST_GLOBAL : QCOM_SMEM_HOST_APPS;
	int rc = qcom_smem_partition(&smem, local, host, &part);
	if (rc) return rc;
	uint32_t bytes = 0;
	rc = qcom_smem_find(&smem, &part, item, &off, &bytes);
	if (rc) return rc;
	if ((off & 7U) || bytes < sizeof(RpmhSleepCounter) ||
	    (uint64_t)off + bytes > smem.size) return QcomSmemCorrupt;
	return 0;
}

/* Both AOP requests reuse the same scratch following the DDR frequency
 * records. Capture one reply before asking for the other. */
constexpr uint32_t kBaldurDdrStats = 0xb8;
constexpr uint32_t kBaldurDdrWords = 28;
constexpr uint32_t kBaldurCxWords = 12;
static inline uint32_t
baldur_vote_offset(uint32_t magic, uint32_t count)
{
	if (magic != 0xa1157a75U || count == 0 || count > 20) return 0;
	const uint32_t offset = kBaldurDdrStats + 8 + count * 16;
	return offset + kBaldurDdrWords * 4 <= 0x400 ? offset : 0;
}
#endif
