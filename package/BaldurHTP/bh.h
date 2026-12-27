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
    ATTN, CAUSAL, LUT4, FUSED_MM, MM12, Q4_TILE
};

enum { BH_FEATURE_LUT4 = 1U, BH_FEATURE_FUSED_MM = 2U, BH_FEATURE_SPARSE = 4U,
       BH_FEATURE_MM12 = 8U, BH_FEATURE_Q4_TILE = 16U, BH_FEATURE_Q4_STREAM = 32U };

/* One output tile covers 64 GGML Q4_0 rows. Each group of 32 input
 * channels contributes eight vectors of packed nibbles and one vector
 * of FP16 scales. No expansion of the original 18 bytes per block. */
static inline void bh_tile_q4(B *dst, const B *src, U n, U k)
{
    for (U t=0; t<n; t+=64) {
        for (U b=0; b<k/32; ++b, dst+=1152) {
            for (U r=0; r<64; ++r) {
                const B *s=src+((t+r)*(k/32)+b)*18;
                __builtin_memcpy(dst+1024+4*(r%32)+2*(r/32),s,2);
                for (U g=0; g<4; ++g)
                    __builtin_memcpy(dst+512*(r/32)+128*g+4*(r%32),s+2+4*g,4);
            }
        }
    }
}

/* vrmpy multiplies unsigned nibbles by signed bytes. Fold the -8
 * zero point into one correction shared by every output row. */
typedef struct {
    U scale;
    int32_t correction;
    U words[8];
} BhQ8Tile;
_Static_assert(sizeof(BhQ8Tile)==40,"Q8 tile ABI");
static inline void bh_tile_q8(BhQ8Tile *out, const B *src, U k)
{
    for (U b=0; b<k/32; ++b, src+=34) {
        out[b].scale=(U)src[0]|((U)src[1]<<8);
        int sum=0;
        for (U i=0; i<32; ++i) sum+=(int8_t)src[2+i];
        out[b].correction=-8*sum;
        __builtin_memcpy(out[b].words,src+2,32);
    }
}

/* Lossless subset of binary16. Scale by eight in the exponent, including
 * subnormals. Require one free exponent bit and three zero fraction bits.
 * Each group contains two byte vectors and one shared nibble vector. */
static inline U bh_scaled(U h)
{
    U m = h & 0x7fff;
    U v = m >= 1024 ? m+3072 : m >= 512 ? 2*m+2048 :
          m >= 256 ? 4*m+1024 : 8*m;
    return v | (h & 0x8000);
}

static inline int bh_pack12(B *out, const uint16_t *w, U n, U k)
{
    if (!n || n%4 || !k || k%64) return 0;
    U invalid=0;
    for (U row=0; row<n; row+=4) {
        for (U col=0; col<k; col+=64, out+=384) {
            for (U j=0; j<128; ++j) {
                const uint16_t *p=w+(row+j/64)*k+col+j%64;
                U a=bh_scaled(*p), b=bh_scaled(p[2*k]);
                invalid |= (a | b) & 0x4007;
                invalid |= (*p & 0x7fff) >= 0x3400 || (p[2*k] & 0x7fff) >= 0x3400;
                out[j]=(B)((a>>7 & 127) | (a>>8 & 128));
                out[128+j]=(B)((b>>7 & 127) | (b>>8 & 128));
                out[256+j]=(B)((a<<1 & 240) | (b>>3 & 15));
            }
        }
        if (invalid) return 0;
    }
    return 1;
}

/* A sparse linear chain shares one vector of 64 batch elements per
 * channel. Keep the schedule and packed constants in a single buffer. */
enum { BH_LAYERS=8, BH_COLS=512, BH_DEGREE=8, BH_BATCH=64, BH_LINE=128 };

/* Method 8 uses one command/input mapping, up to 14 read-only slabs and
 * a separate response/output mapping. One outstanding vector per stream.
 * All offsets are relative to the specified slab, never host addresses. */
enum { BH_Q4_SLABS=14, BH_Q4_IN=BH_LINE+256*sizeof(BhQ8Tile),
       BH_Q4_OUT=BH_LINE+8192*sizeof(float) };
typedef struct { U seq, slab, offset, n, k; } BhQ4Request;
typedef struct { U seq, ticks; } BhQ4Response;

static inline int bh_q4_range(BhQ4Request r, U bytes)
{
    return r.n && !(r.n%64) && r.n<=8192 && r.k && !(r.k%32) && r.k<=8192 &&
           !(r.offset%128) && r.offset<=bytes && r.n*(r.k/32)*18<=bytes-r.offset;
}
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
typedef struct __attribute__((aligned(128))) {
    B route[BH_LINE];
    U diag, weight, in, out, relu;
    float bias;
} BhProject;
int bh_project_plan(const BhSparse *s, BhProject *p);
#ifdef __HVX__
void bh_project_run(const BhProject *p, U layers, const H *x, H *y, B *scratch);
#endif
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
