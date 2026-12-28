/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "BaldurScmiMemlatProto.h"
#include "BaldurScmiCpufreqProto.h"

#if !defined(__BYTE_ORDER__) || \
    __BYTE_ORDER__ != __ORDER_LITTLE_ENDIAN__
#error MEMLAT_requires_little_endian
#endif

_Static_assert(sizeof(MlPrefix) == 16, "prefix");
_Static_assert(sizeof(MlEvents) == 28, "events");
_Static_assert(sizeof(MlNode) == 36, "node");
_Static_assert(sizeof(MlScalar) == 12, "scalar");
_Static_assert(sizeof(MlPair) == 4, "pair");
_Static_assert(sizeof(MlMap) == 52, "map");

static const uint32_t hw[3] = {0, 1, 3};
static const uint32_t low[3] = {547000, 282000, 0};
static const uint32_t high[3] = {5333000, 1350000, 1};
static const uint32_t base[4] = {0, 4, 7, 11};

/* group, index, cpu mask, IPM ceiling, BE stall, row count */
const MlMon ml_mon[11] = {
	/* DDR */
	{0, 0, 0x3f, 20000000, 1, 6, {
		{787, 547}, {960, 1353}, {1200, 1555},
		{1536, 2092}, {2534, 3187}, {3552, 3686}
	}},
	{0, 1, 0xc0, 20000000, 1, 8, {
		{614, 547}, {864, 1353}, {1382, 2092},
		{2131, 3187}, {2726, 3686}, {3513, 4224},
		{3916, 4780}, {4185, 5333}
	}},
	{0, 2, 0xff, 0, 0, 2, {
		{2035, 547}, {4185, 2092}
	}},
	{0, 3, 0xc0, 20000000, 1, 2, {
		{2726, 547}, {4185, 4224}
	}},

	/* LLCC */
	{1, 0, 0x3f, 20000000, 1, 5, {
		{787, 282}, {960, 350}, {1536, 533},
		{2534, 806}, {3552, 933}
	}},
	{1, 1, 0xc0, 20000000, 1, 8, {
		{614, 282}, {864, 350}, {1382, 533},
		{2131, 806}, {2726, 933}, {3513, 1066},
		{3916, 1211}, {4185, 1350}
	}},
	{1, 2, 0xff, 0, 0, 2, {
		{2035, 282}, {4185, 533}
	}},

	/* DDR_QOS_MOBILE */
	{2, 0, 0xff, 20000000, 1, 2, {
		{2035, 0}, {4185, 1}
	}},
	{2, 1, 0xc0, 20000000, 1, 2, {
		{1574, 0}, {4185, 1}
	}},
	{2, 2, 0xc0, 20000000, 1, 2, {
		{2131, 0}, {4185, 1}
	}},
	{2, 3, 0xc0, 0, 0, 2, {
		{3513, 0}, {4185, 1}
	}}
};

uint32_t ml_clamp(unsigned g, uint32_t v)
{
	if (g >= 3) return 0;

	return v < low[g] ? low[g] :
	       v > high[g] ? high[g] : v;
}

int ml_validate(const MlMon *m)
{
	if (!m || m->group >= 3 ||
	    !m->mask || (m->mask & ~255U) ||
	    !m->n || m->n > 10 || m->stall > 100)
		return -1;

	unsigned g = m->group;

	if (m->idx >= base[g + 1] - base[g])
		return -1;

	for (unsigned k = 0; k < m->n; k++) {
		uint32_t v = m->row[k].mem *
			(g == 2 ? 1U : 1000U);

		if (!m->row[k].cpu || ml_clamp(g, v) != v)
			return -1;

		if (k &&
		    (m->row[k].cpu <= m->row[k - 1].cpu ||
		     m->row[k].mem < m->row[k - 1].mem))
			return -1;
	}

	return 0;
}

/* rx capacity is four words, including status. */
int ml_reply(volatile const uint32_t *s,
             uint32_t h,
             uint32_t *rx,
             uint32_t *nr)
{
	if (!s || !rx || !nr) return -1;

	*nr = 0;

	if ((s[1] & 3U) != 1U) return -4;

	uint32_t len = s[5];

	if (s[6] != h ||
	    len < 8 ||
	    len > 0x1e8 ||
	    (len & 3U) ||
	    len > 20)
		return -5;

	*nr = (len - 4) / 4;

	for (unsigned i = 0; i < *nr; i++)
		rx[i] = s[7 + i];

	return 0;
}

/* Kaanapali CPUCP telemetry. Vendor GET, algorithm 0x454c454d45545259,
 * parameter zero. The reply contains one 64-bit physical address. */
int ml_telemetry_base(Ml *m, uint64_t *base)
{
	if (!m || !m->running || !m->xfer || !base) return -1;
	*base = 0;
	const uint32_t tx[] = {0, 0x45545259U, 0x454c454dU, 0};
	uint32_t rx[4] = {0}, n = 0;
	const uint32_t seq = ++m->serial;
	const uint32_t h = wuji_scmi_make_header(0x11, 0x80, (uint16_t)(seq & 1023U));
	const int rc = m->xfer(m->ctx, seq, h, tx, 4, rx, &n);
	if (rc) return rc;
	if (!n || n > 4) return -5;
	if (rx[0]) return -6;
	if (n != 3) return -5;
	*base = rx[1] | ((uint64_t)rx[2] << 32);
	return 0;
}

static int call(Ml *m, unsigned cmd, unsigned p,
                const void *body, unsigned bytes,
                uint32_t *value)
{
	uint32_t tx[17] = {0};
	uint32_t rx[4] = {0};
	uint32_t n = 0;

	MlPrefix pre = {
		0, 0x4d4c4154U, 0x4d45U, p
	};

	if (!m || !m->xfer ||
	    bytes > 52 || (bytes & 3U) ||
	    (bytes && !body) ||
	    (!cmd && (bytes || p)))
		return -1;

	m->param = p;
	m->status = INT32_MIN;

	if (cmd)
		__builtin_memcpy(tx, &pre, sizeof(pre));

	if (bytes)
		__builtin_memcpy(tx + 4, body, bytes);

	uint32_t seq = ++m->serial;

	uint32_t h = wuji_scmi_make_header(
		(uint8_t)cmd, 0x80,
		(uint16_t)(seq & 1023)
	);

	int r = m->xfer(
		m->ctx, seq, h, tx,
		cmd ? 4 + bytes / 4 : 0,
		rx, &n
	);

	if (r) return r;
	if (!n || n > 4) return -5;

	m->status = (int32_t)rx[0];

	if (m->status) return -6;

	if (!value)
		return n == 1 ? 0 : -5;

	if (n < 2 || (!cmd && n != 2))
		return -5;

	*value = rx[1];
	return 0;
}

static int scalar(Ml *m, const MlMon *a,
                  unsigned p, uint32_t v,
                  uint32_t *out)
{
	MlScalar s = {hw[a->group], a->idx, v};

	return call(
		m, out ? 0x11 : 0x10,
		p, &s, sizeof(s), out
	);
}

#define ML_TRY(x) do { \
	int res_ = (x); \
	if (res_) return res_; \
} while (0)

#define ML_SET(p, obj) \
	ML_TRY(call(m, 0x10, p, &(obj), sizeof(obj), NULL))

int ml_start(Ml *m)
{
	if (!m || m->running || m->serial)
		return -1;

	for (unsigned i = 0; i < 11; i++) {
		const MlMon *a = &ml_mon[i];

		if (ml_validate(a) ||
		    base[a->group] + a->idx != i)
			return -1;
	}

	uint32_t ver = 0;
	uint32_t period = 4;
	uint32_t method = 1;

	ML_TRY(call(m, 0, 0, NULL, 0, &ver));

	if (ver != 0x10000U)
		return -7;

	MlEvents common = {
		5, 255, {2, 0, 255, 255, 255}
	};

	ML_SET(18, common);

	for (unsigned g = 0; g < 3; g++) {
		MlNode group = {
			255, hw[g], 0, 0, {0}
		};

		MlEvents events = {
			3, hw[g], {5, 255, 255, 0, 0}
		};

		ML_SET(16, group);
		ML_SET(19, events);

		for (unsigned i = base[g];
		     i < base[g + 1]; i++) {

			const MlMon *a = &ml_mon[i];

			MlNode node = {
				a->mask, hw[g], !a->ipm,
				a->idx, "mon_0"
			};

			node.name[4] = (char)('0' + a->idx);

			ML_SET(17, node);

			ML_TRY(scalar(m, a, 23, a->ipm, NULL));
			ML_TRY(scalar(m, a, 25, a->stall, NULL));

			MlMap map = {
				hw[g], a->idx, a->n, {{0, 0}}
			};

			/* ml_mon is static. All unused wire rows are zero-filled. */
			__builtin_memcpy(map.row, a->row, sizeof(map.row));

			ML_SET(32, map);

			ML_TRY(scalar(m, a, 33, low[g], NULL));
			ML_TRY(scalar(m, a, 34, high[g], NULL));
		}
	}

	ML_SET(31, period);
	ML_SET(39, method);

	ML_TRY(call(m, 0x12, 36, NULL, 0, NULL));

	m->running = 1;
	m->mode = 0;

	return 0;
}

int ml_stop(Ml *m)
{
	if (!m || !m->running) return -1;

	ML_TRY(call(m, 0x13, 37, NULL, 0, NULL));

	m->running = 0;
	return 0;
}

#undef ML_SET
#undef ML_TRY

static int set_min(Ml *m, unsigned i, int mode)
{
	const MlMon *a = &ml_mon[i];
	unsigned g = a->group;

	return scalar(
		m, a, 33,
		ml_clamp(g, mode ? high[g] : low[g]),
		NULL
	);
}

int ml_floor(Ml *m, int mode)
{
	if (!m || !m->running || (unsigned)mode > 1)
		return -1;

	int old = m->mode;

	if (old == mode) return 0;
	if (old < 0 && mode) return -8;

	m->rollback = 0;

	for (unsigned i = 0; i < 11; i++) {
		int r = set_min(m, i, mode);

		if (!r) continue;

		int32_t first = m->status;

		if (old >= 0) {
			/*
			 * Include the failed slot because a timeout
			 * can occur after firmware applied its write.
			 */
			for (unsigned j = i + 1; j > 0; j--) {
				int rr = set_min(m, j - 1, old);

				if (rr && !m->rollback)
					m->rollback = rr;

				if (rr == -2)
					break;
			}

			if (m->rollback)
				m->mode = -1;
		}

		m->status = first;
		return r;
	}

	m->mode = mode;
	return 0;
}

int ml_read(Ml *m, MlVotes *v)
{
	if (!m || !m->running || !v)
		return -1;

	*v = (MlVotes){0};

	int first = 0;
	int32_t st = 0;

	for (unsigned i = 0; i < 11; i++) {
		const MlMon *a = &ml_mon[i];

		unsigned g = a->group;
		uint32_t raw = 0;

		int r = scalar(m, a, 35, 0, &raw);

		if (r) {
			if (!first) {
				first = r;
				st = m->status;
			}

			if (r == -2 || r == -3 || r == -4)
				break;

			continue;
		}

		if (g == 2U) {
			v->qos_raw[a->idx] = raw;
			raw = (raw != 0U) ? 1U : 0U;
		}
		if (raw > high[g] ||
		    (raw && raw < low[g])) {
			v->bad |= 1U << i;
			continue;
		}

		v->valid |= 1U << i;

		if (raw > v->max[g])
			v->max[g] = raw;
	}

	if (first)
		m->status = st;

	return first;
}
