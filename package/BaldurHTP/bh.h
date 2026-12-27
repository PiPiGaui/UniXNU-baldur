// SPDX-License-Identifier: BSD-2-Clause
#pragma once

#include <stdint.h>

typedef uint8_t  B;
typedef uint32_t U;
typedef uint64_t L;
typedef __fp16   H;

enum {
    MM=1, MM32, Q4, Q8, I8,
    CONV, MAXP, AVGP,
    LN, RMS, SM,
    SILU, GELU, RELU,
    ADD, MUL,
    ATTN, CAUSAL, LUT4, FUSED_MM
};

enum { BH_FEATURE_LUT4 = 1U, BH_FEATURE_FUSED_MM = 2U };
/* FUSED_MM uses d.r for post-ops. N FP16 biases follow the matrix. */
enum { BH_BIAS = 1U, BH_RELU = 2U };

enum {
    BAD=14,
    UNSUP=20,
    SPACE=2,
    BANK=131072,
    SLICE=262144,
    LIMIT=1<<27
};

typedef struct {
    U op;
    U x, w, y;
    U m, n, k;
    U ih, iw, r, s, t, p;
    float a;
} Op;

typedef struct {
    U xb, wb, yb;
    U oh, ow;
    U dx, dw;
} Shape;

typedef struct {
    Op d;
    Shape z;
    const B *x, *w;
    B *y;
} Job;

typedef struct {
    U abi;
    U arch;
    U hvx_bytes;
    U workers;
    U last_vtcm_bytes;
    U hmx_enabled;
    U max_k;
    U max_ops;
} BhCaps;

_Static_assert(sizeof(Op)==56,"Op ABI");
_Static_assert(sizeof(BhCaps)==32,"Caps ABI");

int shape(Op d, Shape *z);
int run(Job j, U id, U nt, B *vtcm);
