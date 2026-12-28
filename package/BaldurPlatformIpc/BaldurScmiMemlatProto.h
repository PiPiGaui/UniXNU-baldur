/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef BALDUR_MEMLAT_PROTO_H
#define BALDUR_MEMLAT_PROTO_H

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
	uint32_t ext, lo, hi, param;
} MlPrefix;

typedef struct {
	uint32_t mask, hw, kind, idx;
	char name[20];
} MlNode;

typedef struct {
	uint32_t n, hw, id[5];
} MlEvents;

typedef struct {
	uint16_t cpu, mem;
} MlPair;

typedef struct {
	uint32_t hw, idx, n;
	MlPair row[10];
} MlMap;

typedef struct {
	uint32_t hw, idx, val;
} MlScalar;

typedef struct {
	uint32_t group, idx, mask, ipm, stall, n;
	MlPair row[10];
} MlMon;

typedef int (*MlXfer)(
	void *,
	uint32_t,
	uint32_t,
	const uint32_t *,
	uint32_t,
	uint32_t *,
	uint32_t *
);

typedef struct {
	MlXfer xfer;
	void *ctx;
	uint32_t serial, param;
	int32_t status;
	int running, mode, rollback;
} Ml;

typedef struct {
	uint32_t max[3], valid, bad;
	uint32_t qos_raw[4];
} MlVotes;

extern const MlMon ml_mon[11];

int ml_validate(const MlMon *);
uint32_t ml_clamp(unsigned, uint32_t);

int ml_reply(
	volatile const uint32_t *,
	uint32_t,
	uint32_t *,
	uint32_t *
);

int ml_telemetry_base(Ml *, uint64_t *);
int ml_start(Ml *);
int ml_stop(Ml *);
int ml_floor(Ml *, int);
int ml_read(Ml *, MlVotes *);

#ifdef __cplusplus
}
#endif

#endif
