// SPDX-License-Identifier: BSD-2-Clause
#pragma once

#include <stdint.h>

typedef uint8_t  B;
typedef uint32_t U;
typedef uint64_t L;
typedef __fp16   H;

/* Finite saturation and round-to-nearest-even. Rounding can carry
 * into the exponent, including at the subnormal to normal boundary. */
static inline uint16_t bh_half(float f)
{
    U bits;
    __builtin_memcpy(&bits, &f, sizeof(bits));
    U sign = (bits >> 16) & 0x8000U;
    U frac = bits & 0x7fffffU;
    int e = (int)((bits >> 23) & 255U) - 127;
    if (e == 128) return (uint16_t)(sign | (frac ? 0x7e00U : 0x7c00U));
    if (e > 15) return (uint16_t)(sign | 0x7bffU);
    if (e < -25) return (uint16_t)sign;
    U shift = 13U, base = (U)(e+15) << 10;
    if (e < -14) {
        frac |= 0x800000U;
        shift = (U)(-1-e);
        base = 0;
    }
    U bias = ((1U << (shift-1)) - 1) + ((frac >> shift) & 1U);
    U h = base + ((frac+bias) >> shift);
    return (uint16_t)(sign | (h < 0x7c00U ? h : 0x7bffU));
}

enum {
    MM=1, MM32, Q4, Q8, I8,
    CONV, MAXP, AVGP,
    LN, RMS, SM,
    SILU, GELU, RELU,
    ADD, MUL,
    ATTN, CAUSAL, LUT4, FUSED_MM
};

enum { BH_FEATURE_LUT4 = 1U, BH_FEATURE_FUSED_MM = 2U, BH_FEATURE_SPARSE = 4U };

/* A sparse linear chain shares one vector of 64 batch elements per
 * channel. Keep the schedule and packed constants in a single buffer. */
enum { BH_LAYERS=8, BH_COLS=512, BH_DEGREE=8, BH_BATCH=64, BH_LINE=128 };
typedef struct {
    U layers, k, n[BH_LAYERS], relu;
} BhSparse;

typedef struct {
    float bias;
    U count;
    struct { uint16_t column, half; } pairs[BH_DEGREE];
} BhRow;

/* Six interleaving shuffle stages transpose tiles with reversed axis
 * bits. Apply this involution once at pack time to both channel axes. */
static inline U bh_channel(U c) {
    return (c & ~63U) | ((c&1)<<5) | ((c&2)<<3) | ((c&4)<<1) |
           ((c&8)>>1) | ((c&16)>>3) | ((c&32)>>5);
}

int bh_sparse_check(const BhSparse *spec, U nw, U nx, U ny);
int bh_sparse_run(const BhSparse *spec, const H *x, H *y, B *scratch);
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
