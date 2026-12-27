/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Baldur HTP v81 freestanding FastRPC skel entry. Multi-worker builds
 * use the compute v81 QuRT headers and dynamically resolved QuRT APIs.
 * Exposes `baldur_htp_skel_handle_invoke` over standard Qualcomm FastRPC ABI:
 *   - open  (sc=0x00020001): returns handle=1
 *   - close (sc=0x01000010): closes handle=1
 *   - method 2 (sc=0x02000100): get_caps (0 in, 1 out: BhCaps 32B)
 *   - method 3 (sc=0x03030100): exec_ops (in0=Op[], in1=X, in2=W, out0=Y)
 *   - method 4 (sc=0x04020200): xor_smoke (in0=header[4]{magic,op,nonce,0}, in1=src, out0=dst, out1=receipt[5])
 */
#include <stddef.h>
#include <stdint.h>
#include "bh.h"

#if defined(__hexagon__) && defined(BH_HAP_POWER)
#include <HAP_power.h>
static U power_client;
static int power_rc;

/* The vote belongs to the FastRPC session. Destroy it before unloading
 * the skel. The OS still owns the thermal envelope and DCVS policy. */
static int start_power(void)
{
    HAP_power_request_t req = {0};
    req.type = HAP_power_set_apptype;
    req.apptype = HAP_POWER_COMPUTE_CLIENT_CLASS;
    int rc = HAP_power_set(&power_client, &req);
    if (rc) return rc;
    req = (HAP_power_request_t){0};
    req.type = HAP_power_set_DCVS_v3;
    req.dcvs_v3.set_dcvs_enable = TRUE;
    req.dcvs_v3.dcvs_enable = TRUE;
    req.dcvs_v3.set_bus_params = TRUE;
    req.dcvs_v3.bus_params.min_corner = HAP_DCVS_VCORNER_MAX;
    req.dcvs_v3.bus_params.target_corner = HAP_DCVS_VCORNER_MAX;
    req.dcvs_v3.bus_params.max_corner = HAP_DCVS_VCORNER_MAX;
    req.dcvs_v3.set_core_params = TRUE;
    req.dcvs_v3.core_params.min_corner = HAP_DCVS_VCORNER_MAX;
    req.dcvs_v3.core_params.target_corner = HAP_DCVS_VCORNER_MAX;
    req.dcvs_v3.core_params.max_corner = HAP_DCVS_VCORNER_MAX;
    req.dcvs_v3.set_sleep_disable = TRUE;
    req.dcvs_v3.sleep_disable = HAP_DCVS_LPM_LEVEL1;
    rc = HAP_power_set(&power_client, &req);
    if (rc) return rc;
    req = (HAP_power_request_t){0};
    req.type = HAP_power_set_HVX;
    req.hvx.power_up = TRUE;
    return HAP_power_set(&power_client, &req);
}
#endif

typedef struct {
    void  *pv;
    size_t nLen;
} BhRpcBuf;

typedef union {
    BhRpcBuf buf;
    uint64_t h64;
    uint32_t h;
} BhRpcArg;

#ifdef __hexagon__
_Static_assert(sizeof(BhRpcArg) == 8, "Hexagon 32-bit FastRPC arg ABI");
extern int qurt_hvx_lock(int mode);
extern int qurt_hvx_unlock(void);

/* Freestanding hidden compiler-rt helpers so libbaldur_htp_skel.so has ZERO libc/libgcc deps! */
__attribute__((visibility("hidden")))
void *memcpy(void *dst, const void *src, size_t n)
{
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    for (size_t i = 0; i < n; ++i) d[i] = s[i];
    return dst;
}

__attribute__((visibility("hidden")))
void *__hexagon_memcpy_likely_aligned_min32bytes_mult8bytes(void *dst, const void *src, size_t n)
{
    return memcpy(dst, src, n);
}

__attribute__((visibility("hidden")))
uint32_t __hexagon_udivsi3(uint32_t a, uint32_t b)
{
    if (!b) return 0U;
    uint32_t q = 0U, r = 0U;
    for (int i = 31; i >= 0; --i) {
        r = (r << 1) | ((a >> i) & 1U);
        if (r >= b) { r -= b; q |= (1U << i); }
    }
    return q;
}

__attribute__((visibility("hidden")))
float __extendhfsf2(uint16_t h)
{
    uint32_t sign = ((uint32_t)h & 0x8000U) << 16;
    uint32_t exp  = (h >> 10) & 0x1FU;
    uint32_t frac = h & 0x03FFU;
    uint32_t bits;
    if (exp == 0U) {
        if (frac == 0U) {
            bits = sign;
        } else {
            exp = 1U;
            while ((frac & 0x0400U) == 0U) { frac <<= 1; exp--; }
            frac &= 0x03FFU;
            bits = sign | ((exp + 112U) << 23) | (frac << 13);
        }
    } else if (exp == 31U) {
        bits = sign | 0x7F800000U | (frac << 13);
    } else {
        bits = sign | ((exp + 112U) << 23) | (frac << 13);
    }
    union { uint32_t u; float f; } out = { bits };
    return out.f;
}

__attribute__((visibility("hidden")))
uint16_t __truncsfhf2(float f)
{
    return bh_half(f);
}
#endif

#ifndef BH_WORKERS
#define BH_WORKERS 1
#endif

_Static_assert(BH_WORKERS >= 1 && BH_WORKERS <= 8, "HVX context count");
static uint8_t g_scratch[BH_WORKERS][SLICE] __attribute__((aligned(128)));
static U workers = 1U;

#if BH_WORKERS > 1
#include <qurt_thread.h>
#include <qurt_sem.h>

__attribute__((visibility("hidden")))
void *memset(void *dst, int c, size_t n)
{
    B *p = (B *)dst;
    for (size_t i = 0; i < n; ++i) p[i] = (B)c;
    return dst;
}

/* The invoking FastRPC thread executes partition 0. A worker owns its
 * stack, scratch banks and two counting semaphores until joined on close.
 * No worker holds an HVX context while waiting for more work. */
typedef struct __attribute__((aligned(128))) {
    qurt_thread_t tid;
    qurt_sem_t go, done;
    const Job *job;
    U id, count;
    int status;
} Worker;

static Worker pool[BH_WORKERS - 1];
static B stacks[BH_WORKERS - 1][16384] __attribute__((aligned(128)));
static U busy;

static void worker_main(void *ptr)
{
    Worker *w = (Worker *)ptr;
    for (;;) {
        qurt_sem_down(&w->go);
        const Job *job = w->job;
        if (!job) break;
        int rc = qurt_hvx_lock(1);
        if (!rc) {
            rc = run(*job, w->id, w->count, g_scratch[w->id]);
            int unlock = qurt_hvx_unlock();
            if (!rc) rc = unlock;
        }
        w->status = rc;
        qurt_sem_up(&w->done);
    }
    qurt_thread_exit(0);
}

static void start_workers(void)
{
    const int prio = qurt_thread_get_priority(qurt_thread_get_id());
    while (workers < BH_WORKERS) {
        Worker *w = &pool[workers - 1];
        qurt_thread_attr_t attr;
        qurt_thread_attr_init(&attr);
        qurt_thread_attr_set_stack_size(&attr, sizeof(stacks[0]));
        qurt_thread_attr_set_stack_addr(&attr, stacks[workers - 1]);
        qurt_thread_attr_set_detachstate(&attr, QURT_THREAD_ATTR_CREATE_JOINABLE);
        qurt_thread_attr_set_priority(&attr, prio > 0 && prio < 255 ? prio : 192);
        w->id = workers;
        qurt_sem_init_val(&w->go, 0);
        qurt_sem_init_val(&w->done, 0);
        if (qurt_thread_create(&w->tid, &attr, worker_main, w)) {
            qurt_sem_destroy(&w->done);
            qurt_sem_destroy(&w->go);
            break;
        }
        ++workers;
    }
}

static int stop_workers(void)
{
    while (workers > 1) {
        Worker *w = &pool[workers - 2];
        w->job = NULL;
        qurt_sem_up(&w->go);
        int status = 0;
        if (qurt_thread_join(w->tid, &status)) return BAD;
        qurt_sem_destroy(&w->done);
        qurt_sem_destroy(&w->go);
        --workers;
    }
    return 0;
}
#endif

static int run_partitioned(const Job *job)
{
    U count = 1;
#if BH_WORKERS > 1
    const Op *d = &job->d;
    U tiles = d->op == Q4_TILE ? d->n / 64 :
        (d->op <= I8 || d->op == LUT4 || d->op == FUSED_MM || d->op == MM12) ? (d->n + 7U) / 8U :
        d->op <= AVGP ? job->z.oh * job->z.ow :
        d->op >= ATTN ? (d->m + 15U) / 16U : d->m;
    count = tiles < workers ? tiles : workers;
    /* Single-vector projections saturate memory bandwidth before all
     * contexts are busy. Keep all workers for multi-row and LUT4 jobs. */
    if (count>3 && (d->op==MM12 || (d->op==MM && d->m==1 && job->z.wb>=(8U<<20))))
        count=3;
    for (U i = 1; i < count; ++i) {
        Worker *w = &pool[i - 1];
        w->job = job;
        w->count = count;
        qurt_sem_up(&w->go);
    }
#endif
    int rc = run(*job, 0U, count, g_scratch[0]);
#if BH_WORKERS > 1
    /* Every producer must finish before the next op consumes its slice.
     * Also drain on error, before the caller can unmap RPC buffers. */
    for (U i = 1; i < count; ++i) {
        Worker *w = &pool[i - 1];
        qurt_sem_down(&w->done);
        if (!rc) rc = w->status;
    }
#endif
    return rc;
}

static int exec_plan(const Op *plan, U cnt,
                     const B *x, U nx,
                     const B *w, U nw,
                     B *y, U ny)
{
    if (!plan || !cnt || cnt > 64U || !x || !y || !nx || !ny || nx > LIMIT || ny > LIMIT) {
        return BAD;
    }
    Job jobs[64];
    U top = 0U;
    for (U i = 0U; i < cnt; ++i) {
        Op d = plan[i];
        Shape z;
        int e = shape(d, &z);
        if (e) return e;
        U prev = d.x >> 31;
        U off  = d.x & 0x7fffffffU;
        if (((off | d.w | d.y) & 127U) || d.y < top ||
            (L)off + z.xb > (prev ? top : (L)nx) ||
            (L)d.w + z.wb > (L)nw ||
            (L)d.y + z.yb > (L)ny) {
            return BAD;
        }
        if (z.wb && !w) return BAD;
        jobs[i] = (Job){ d, z, (prev ? y : x) + off, w ? (w + d.w) : NULL, y + d.y };
        top = d.y + z.yb;
    }

#ifdef __hexagon__
    if (qurt_hvx_lock(1) != 0) return 1;
#endif
    int rc = 0;
    for (U i = 0U; i < cnt && !rc; ++i) {
        rc = run_partitioned(&jobs[i]);
    }
#ifdef __hexagon__
    int urc = qurt_hvx_unlock();
    if (!rc && urc) rc = urc;
#endif
    return rc;
}

#ifdef __hexagon__
#include <hexagon_protos.h>
/* v81 Qtimer low word, also available in single-worker SDK-free builds. */
static inline U timer_ticks(void)
{
    U ticks;
    __asm__ volatile("%0 = c30" : "=r"(ticks));
    return ticks;
}

/* Keep the model slabs mapped while ggml alternates between projection
 * and CPU nodes. Retire on idle, at a time limit, or at an explicit stop.
 * An idle exit racing a post is retried with a fresh mapping by the host. */
static int q4_stream(BhRpcArg *p, U slabs)
{
    if (!slabs || slabs>BH_Q4_SLABS) return BAD;
    B *x=p[0].buf.pv, *y=p[slabs+1].buf.pv;
    if (!x || !y || (((uintptr_t)x|(uintptr_t)y)&127U) ||
        p[0].buf.nLen!=BH_Q4_IN || p[slabs+1].buf.nLen!=BH_Q4_OUT) return BAD;
    for (U i=1;i<=slabs;++i) {
        if (!p[i].buf.pv || ((uintptr_t)p[i].buf.pv&127U) ||
            !p[i].buf.nLen || p[i].buf.nLen>LIMIT) return BAD;
    }
    if (qurt_hvx_lock(1)) return BAD;
    U prev=0, start=timer_ticks(), active=start;
    int rc=0;
    for (;;) {
        Q6_dcinva_A(x);
        __asm__ volatile("barrier" ::: "memory");
        U seq=*(volatile U *)x;
        U now=timer_ticks();
        if (seq==UINT32_MAX || now-active>=192000U || now-start>=9600000U) break;
        if (seq==prev) continue;
        BhQ4Request r=*(volatile BhQ4Request *)x;
        if (seq!=prev+1 || r.seq!=seq || r.slab>=slabs ||
            !bh_q4_range(r,p[r.slab+1].buf.nLen)) { rc=BAD; break; }
        Job job={.d={.op=Q4_TILE,.m=1,.n=r.n,.k=r.k},.x=x+BH_LINE,
                 .w=(B *)p[r.slab+1].buf.pv+r.offset,.y=y+BH_LINE};
        rc=shape(job.d,&job.z);
        if (rc) break;
        for (U i=0;i<job.z.xb;i+=64) Q6_dcinva_A(x+BH_LINE+i);
        __asm__ volatile("barrier" ::: "memory");
        rc=run_partitioned(&job);
        if (rc) break;
        for (U i=0;i<job.z.yb;i+=64) Q6_dccleana_A(y+BH_LINE+i);
        __asm__ volatile("barrier" ::: "memory");
        volatile BhQ4Response *ack=(volatile BhQ4Response *)y;
        ack->ticks=timer_ticks()-now;
        ack->seq=seq;
        Q6_dccleana_A(y);
        __asm__ volatile("barrier" ::: "memory");
        prev=seq;
        active=timer_ticks();
    }
    int urc=qurt_hvx_unlock();
    return rc ? rc : urc;
}

/* Method 7 processes a short burst with a single FastRPC mapping. Each
 * direction owns its payload and its own sequence cache line. A new
 * request may only be posted after the previous reply has been read. */
static int sparse_stream(BhRpcArg *p)
{
    B *x=p[0].buf.pv, *w=p[1].buf.pv, *y=p[2].buf.pv;
    U nx=p[0].buf.nLen, nw=p[1].buf.nLen, ny=p[2].buf.nLen;
    enum { workspace=(2*BH_COLS+128)*BH_LINE };
    if(!x || !w || !y || nx<=BH_LINE || ny<=BH_LINE ||
       (((uintptr_t)x|(uintptr_t)y)&127U) || nw>SLICE-workspace) return BAD;
    BhSparse *s=(BhSparse *)(g_scratch[0]+workspace);
    __builtin_memcpy(s,w,nw);
    if(bh_sparse_check(s,nw,nx-BH_LINE,ny-BH_LINE)) return BAD;
#ifdef __HVX__
    BhProject *plan=(BhProject *)g_scratch[0];
    _Static_assert(sizeof(BhProject)*BH_LAYERS+BH_DEGREE*BH_LINE<=workspace,"projection scratch");
    int project=bh_project_plan(s,plan);
#endif
    U in=s->k*BH_LINE, out=s->n[s->layers-1]*BH_LINE;
    if(qurt_hvx_lock(1)) return BAD;
    U prev=0, start=timer_ticks(), active=start;
    int rc=0;
    for (;;) {
        Q6_dcinva_A(x);
        __asm__ volatile("barrier" ::: "memory");
        U seq=*(volatile U *)x;
        if(seq==0xffffffffU) break;
        U now=timer_ticks();
        /* 19.2 MHz counter, bounded to 4 ms idle or 125 ms total. */
        if(now-active>=76800U || now-start>=2400000U) break;
        if(seq==prev) continue;
        for(U i=0;i<in;i+=64) Q6_dcinva_A(x+BH_LINE+i);
        __asm__ volatile("barrier" ::: "memory");
#ifdef __HVX__
        if(project)
            bh_project_run(plan,s->layers,(const H *)(x+BH_LINE),(H *)(y+BH_LINE),
                           (B *)(plan+BH_LAYERS));
        else
#endif
            rc=bh_sparse_run(s,(const H *)(x+BH_LINE),(H *)(y+BH_LINE),g_scratch[0]);
        if(rc) break;
        for(U i=0;i<out;i+=64) Q6_dccleana_A(y+BH_LINE+i);
        __asm__ volatile("barrier" ::: "memory");
        ((volatile U *)y)[1]=timer_ticks()-now;
        *(volatile U *)y=seq;
        Q6_dccleana_A(y);
        __asm__ volatile("barrier" ::: "memory");
        prev=seq;
        active=timer_ticks();
    }
    int urc=qurt_hvx_unlock();
    return rc ? rc : urc;
}
#endif

__attribute__((visibility("default")))
int baldur_htp_skel_handle_invoke(uint64_t h, uint32_t sc, BhRpcArg *p)
{
    if (!p) return BAD;
    /* Standard FastRPC multi-domain open/close */
    if (sc == 0x00020001U) {
#if defined(__hexagon__) && defined(BH_HAP_POWER)
        power_rc = start_power();
#endif
#if BH_WORKERS > 1
        start_workers();
#endif
        p[2].h64 = 1ULL;
        return 0;
    }
    if (sc == 0x01000010U) {
        if (p[0].h64 != 1ULL) return BAD;
#if BH_WORKERS > 1
        if (__atomic_exchange_n(&busy, 1U, __ATOMIC_ACQUIRE)) return BAD;
        int rc = stop_workers();
#if defined(__hexagon__) && defined(BH_HAP_POWER)
        HAP_power_destroy(&power_client);
#endif
        __atomic_store_n(&busy, 0U, __ATOMIC_RELEASE);
        return rc;
#else
#if defined(__hexagon__) && defined(BH_HAP_POWER)
        HAP_power_destroy(&power_client);
#endif
        return 0;
#endif
    }
    if (h != 1ULL) return BAD;
#if defined(__hexagon__) && defined(BH_HAP_POWER)
    if (sc == 0x06000100U) {
        if (!p[0].buf.pv || p[0].buf.nLen != sizeof(int)) return BAD;
        *(int *)p[0].buf.pv = power_rc;
        return 0;
    }
#endif

    /* Method 2: get_caps (0 in, 1 out) */
    if (sc == 0x02000100U) {
        if (!p[0].buf.pv || p[0].buf.nLen != sizeof(BhCaps)) return BAD;
        BhCaps caps = { 1U, 81U, 128U, workers, SLICE, 0U, 8192U, 64U };
        __builtin_memcpy(p[0].buf.pv, &caps, sizeof(caps));
        return 0;
    }

    /* Method 5: optional features, preserving the 32-byte v1 caps. */
    if (sc == 0x05000100U) {
        if (!p[0].buf.pv || p[0].buf.nLen != sizeof(U)) return BAD;
        *(U *)p[0].buf.pv = BH_FEATURE_LUT4 | BH_FEATURE_FUSED_MM | BH_FEATURE_MM12 |
            BH_FEATURE_Q4_TILE;
#ifdef __hexagon__
        *(U *)p[0].buf.pv |= BH_FEATURE_SPARSE|BH_FEATURE_Q4_STREAM;
#endif
        return 0;
    }

#ifdef __hexagon__
    if ((sc&0xff00ffffU)==0x08000100U) {
        U nin=(sc>>16)&255U;
        if (nin<2 || nin>BH_Q4_SLABS+1) return BAD;
#if BH_WORKERS > 1
        if (__atomic_exchange_n(&busy,1U,__ATOMIC_ACQUIRE)) return BAD;
#endif
        int rc=q4_stream(p,nin-1);
#if BH_WORKERS > 1
        __atomic_store_n(&busy,0U,__ATOMIC_RELEASE);
#endif
        return rc;
    }
    if(sc==0x07020100U) {
#if BH_WORKERS > 1
        if (__atomic_exchange_n(&busy, 1U, __ATOMIC_ACQUIRE)) return BAD;
#endif
        int rc=sparse_stream(p);
#if BH_WORKERS > 1
        __atomic_store_n(&busy, 0U, __ATOMIC_RELEASE);
#endif
        return rc;
    }
#endif

    /* Method 3: exec_ops (3 in: Op[], X, W; 1 out: Y) */
    if (sc == 0x03030100U) {
        if (!p[0].buf.pv || !p[0].buf.nLen || (p[0].buf.nLen % sizeof(Op)) != 0U) return BAD;
        U cnt = (U)(p[0].buf.nLen / sizeof(Op));
#if BH_WORKERS > 1
        if (__atomic_exchange_n(&busy, 1U, __ATOMIC_ACQUIRE)) return BAD;
#endif
        int rc = exec_plan((const Op *)p[0].buf.pv, cnt,
                         (const B *)p[1].buf.pv, (U)p[1].buf.nLen,
                         (const B *)p[2].buf.pv, (U)p[2].buf.nLen,
                         (B *)p[3].buf.pv, (U)p[3].buf.nLen);
#if BH_WORKERS > 1
        __atomic_store_n(&busy, 0U, __ATOMIC_RELEASE);
#endif
        return rc;
    }

    /* Method 4: xor_smoke (2 in: hdr[4], src; 2 out: dst, receipt[5]) */
    if (sc == 0x04020200U) {
        if (!p[0].buf.pv || p[0].buf.nLen != 16U ||
            !p[1].buf.pv || !p[2].buf.pv || p[1].buf.nLen != p[2].buf.nLen ||
            (p[1].buf.nLen & 3U) != 0U ||
            !p[3].buf.pv || p[3].buf.nLen != 20U) {
            return BAD;
        }
        const uint32_t *hdr = (const uint32_t *)p[0].buf.pv;
        const uint32_t *src = (const uint32_t *)p[1].buf.pv;
        uint32_t *dst       = (uint32_t *)p[2].buf.pv;
        uint32_t *rcpt      = (uint32_t *)p[3].buf.pv;
        const uint32_t key  = hdr[2];
        const size_t nwords = p[1].buf.nLen >> 2;
        for (size_t i = 0; i < nwords; ++i) {
            dst[i] = src[i] ^ key;
        }
        rcpt[0] = hdr[0];
        rcpt[1] = hdr[1];
        rcpt[2] = hdr[2];
        rcpt[3] = 81U;
        rcpt[4] = 1U;
        return 0;
    }

    return UNSUP;
}
