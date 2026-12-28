/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef BALDUR_SLEEP_STATS_H
#define BALDUR_SLEEP_STATS_H

#include "BaldurQcomSmem.h"

/* IOPM serializes sleep/wake messages. Pair one board transition with the
 * matching resume, including an aborted descent, and ignore repeat messages. */
struct BaldurSleepCycle {
	bool active;
	bool transition(bool entering)
	{
		if (active == entering) return false;
		active = entering;
		return true;
	}
};

static inline uint64_t baldur_sleep_stage_us(uint64_t start, uint64_t end, uint64_t hz)
{
	if (!start || end <= start || !hz || end - start > UINT64_MAX / 1000000ULL) return 0;
	return ((end - start) * 1000000ULL) / hz;
}

/* The SMEM sleep record and RPMh v4 record have the same wire layout. */
struct RpmhSleepCounter {
	uint32_t tag, count;
	uint64_t entry, exit, ticks;
};
static_assert(sizeof(RpmhSleepCounter) == 32, "sleep record size");

/* Shared counters account completed intervals at exit. Include an open
 * one through our sample tick, without mutating the firmware record. */
struct BaldurSleepSample {
	RpmhSleepCounter record;
	uint64_t when;
	int rc;
};
static inline bool baldur_sleep_account(const BaldurSleepSample &s, uint64_t &value)
{
	const RpmhSleepCounter &r = s.record;
	if (s.rc || !s.when || !r.tag || r.tag == UINT32_MAX ||
	    r.entry > s.when || r.exit > s.when) return false;
	const uint64_t open = r.entry > r.exit ? s.when - r.entry : 0;
	if (open > UINT64_MAX - r.ticks) return false;
	value = r.ticks + open;
	return true;
}

static inline bool baldur_sleep_diff(const BaldurSleepSample &a, const BaldurSleepSample &b,
                                    uint64_t &asleep)
{
	uint64_t first = 0, last = 0;
	if (b.when <= a.when || b.record.tag != a.record.tag ||
	    b.record.count < a.record.count || b.record.ticks < a.record.ticks ||
	    !baldur_sleep_account(a, first) || !baldur_sleep_account(b, last) ||
	    last < first || last - first > b.when - a.when) return false;
	asleep = last - first;
	return true;
}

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
constexpr uint32_t kBaldurDdrRows = 20;
constexpr uint32_t kBaldurDdrWords = 28;
constexpr uint32_t kBaldurCxWords = 12;
static inline uint32_t
baldur_vote_offset(uint32_t magic, uint32_t count)
{
	if (magic != 0xa1157a75U || count == 0 || count > kBaldurDdrRows) return 0;
	const uint32_t offset = kBaldurDdrStats + 8 + count * 16;
	return offset + kBaldurDdrWords * 4 <= 0x400 ? offset : 0;
}

/* PMK8850 PON_HLOS exposes the power key on line 7. The observer must
 * never acknowledge another driver's latch. Only a new assertion after
 * an idle, unlatched sample can represent a press between polls. */
struct BaldurPonPoll {
	bool held, armed;

	/* Accept level on the first new press and latch on an intervening tap.
	 * A key already down on entry needs a release before it can wake. */
	uint32_t sample(bool rtOk, uint8_t rt, bool latOk, uint8_t lat)
	{
		if (rtOk && !held && (rt & 0x80U)) return 1;
		if (armed && latOk && (lat & 0x80U)) return 3;
		if (rtOk && !(rt & 0x80U)) {
			held = false;
			if (latOk && !(lat & 0x80U)) armed = true;
		}
		return 0;
	}
};

/* DRV2 uses the third six-bit field in DRV_PRNT_CHLD_CONFIG. The
 * channel@0 table places three active TCS before sleep (3,4) and wake
 * (5,6). Read command descriptors only for these four sets. */
static inline uint32_t
baldur_rsc_commands(uint32_t id, uint32_t cfg)
{
	const uint32_t major = (id >> 16) & 0xffU;
	const uint32_t slots = (cfg >> 12) & 0x3fU;
	const uint32_t cmds = cfg >> 27;
	return major >= 3 && major != 0xffU && slots >= 7 && cmds <= 24 ? cmds : 0;
}
#endif
