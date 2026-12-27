// SPDX-License-Identifier: BSD-2-Clause
// Standalone llama-bench adapter for the Baldur FastRPC skel.
#include "bh.h"
#include <dlfcn.h>
#include <time.h>
#include <pthread.h>
#include <sched.h>
typedef struct {void *ptr; size_t len;} b_arg;
/* Keep immutable packed weights in 4 KiB aligned subranges of larger
 * mappings. Leave room for the loader and RPC buffers in the 32 slots. */
enum { B_SLAB_BYTES=108U<<20, B_SLAB_COUNT=15, B_WEIGHTS=384 };
typedef struct {
    const void *source;
    B *tile;
    U n, k;
} b_weight;
static pthread_mutex_t b_lock=PTHREAD_MUTEX_INITIALIZER;
static struct {
    void *dl, *w;
    uint64_t handle, bytes, calls, elapsed;
    uint64_t packed, hits, copied, pack_ns;
    uint64_t batches, operators, vectors;
    U features, used, slabs;
    BhCaps caps;
    b_weight resident[B_WEIGHTS];
    B *slab[B_SLAB_COUNT];
    size_t length[B_SLAB_COUNT];
    B *in, *out;
    pthread_t stream;
    U running, done, posted;
    int result;
    uint64_t bursts, replies, ticks;
    void *(*alloc)(int,uint32_t,int);
    int (*import_input)(const void *,size_t);
    int (*invoke)(uint64_t,uint32_t,b_arg *);
    int (*close)(uint64_t);
    void (*release)(void *);
    void (*deinit)(void);
} b_rpc;

/* Only the RPC worker enters libcdsprpc while a stream is active.
 * The calling thread holds b_lock until the vector is copied out.
 * Join the worker before changing any mappings, even on a timeout. */
static void *b_worker(void *unused) {
    (void)unused;
    b_arg args[BH_Q4_SLABS+2];
    const U count=b_rpc.slabs;
    args[0]=(b_arg){b_rpc.in,BH_Q4_IN};
    for (U i=0;i<count;++i)
        args[1+i]=(b_arg){b_rpc.slab[i],b_rpc.length[i]};
    args[count+1]=(b_arg){b_rpc.out,BH_Q4_OUT};
    b_rpc.result=b_rpc.invoke(b_rpc.handle,0x08000100U|((count+1)<<16),args);
    __atomic_store_n(&b_rpc.done,1U,__ATOMIC_RELEASE);
    return NULL;
}

static void b_finish(void) {
    if (!b_rpc.running) return;
    __atomic_store_n((U *)b_rpc.in,UINT32_MAX,__ATOMIC_RELEASE);
    GGML_ASSERT(!pthread_join(b_rpc.stream,NULL));
    b_rpc.running=0;
    if (b_rpc.result) GGML_ABORT("baldur: Q4 stream failed %d",b_rpc.result);
}

static int b_stream(B *w,const BhQ8Tile *q,float *y,U n,U k) {
    if (!(b_rpc.features&BH_FEATURE_Q4_STREAM) || !b_rpc.slabs ||
        b_rpc.slabs>BH_Q4_SLABS || w==b_rpc.w) return 0;
    U s=0;
    while (s<b_rpc.slabs &&
           (uintptr_t)w-(uintptr_t)b_rpc.slab[s]>=b_rpc.length[s]) ++s;
    if (s==b_rpc.slabs) return 0;
    if (!b_rpc.in) b_rpc.in=b_rpc.alloc(25,0,BH_Q4_IN);
    if (!b_rpc.out) b_rpc.out=b_rpc.alloc(25,0,BH_Q4_OUT);
    if (!b_rpc.in || !b_rpc.out) return 0;
    BhQ4Request *cmd=(BhQ4Request *)b_rpc.in;
    BhQ4Response *ack=(BhQ4Response *)b_rpc.out;
    for (U trial=0;trial<2;++trial) {
        if (__atomic_load_n(&b_rpc.done,__ATOMIC_ACQUIRE)) b_finish();
        if (!b_rpc.running) {
            b_rpc.posted=0;
            __atomic_store_n(&ack->seq,0U,__ATOMIC_RELEASE);
        }
        cmd->n=n;
        cmd->k=k;
        cmd->slab=s;
        cmd->offset=(U)(w-b_rpc.slab[s]);
        memcpy(b_rpc.in+BH_LINE,q,k/32*sizeof(*q));
        U seq=++b_rpc.posted;
        __atomic_store_n(&cmd->seq,seq,__ATOMIC_RELEASE);
        if (!b_rpc.running) {
            __atomic_store_n(&b_rpc.done,0U,__ATOMIC_RELAXED);
            if (pthread_create(&b_rpc.stream,NULL,b_worker,NULL)) return 0;
            b_rpc.running=1;
            ++b_rpc.bursts;
        }
        for (U spin=0;;++spin) {
            if (__atomic_load_n(&ack->seq,__ATOMIC_ACQUIRE)==seq) {
                memcpy(y,b_rpc.out+BH_LINE,n*sizeof(*y));
                ++b_rpc.replies;
                b_rpc.ticks+=ack->ticks;
                return 1;
            }
            if (__atomic_load_n(&b_rpc.done,__ATOMIC_ACQUIRE)) break;
            if ((spin&0xffffU)==0xffffU) sched_yield();
        }
        b_finish();
    }
    return 0;
}

void baldur_ggml_drop(void);
void baldur_ggml_drop(void) {
    pthread_mutex_lock(&b_lock);
    if (!b_rpc.handle) {
        pthread_mutex_unlock(&b_lock);
        return;
    }
    b_finish();
    if (b_rpc.in) b_rpc.release(b_rpc.in);
    if (b_rpc.out) b_rpc.release(b_rpc.out);
    if (b_rpc.replies)
        fprintf(stderr,"baldur: stream replies=%llu bursts=%llu single=%llu dsp_ms=%.3f\n",
            (unsigned long long)b_rpc.replies,(unsigned long long)b_rpc.bursts,
            (unsigned long long)(b_rpc.calls-b_rpc.replies),b_rpc.ticks/19200.);
    for (U i=0; i<b_rpc.slabs; ++i) {
        b_rpc.release(b_rpc.slab[i]);
        free(b_rpc.slab[i]);
    }
    if (b_rpc.w) b_rpc.release(b_rpc.w);
    if (b_rpc.handle) b_rpc.close(b_rpc.handle);
    if (b_rpc.deinit) b_rpc.deinit();
    fprintf(stderr,"baldur: v81 Q4_0 completed=%llu weights=%llu rpc_ms=%.3f\n",
        (unsigned long long)b_rpc.calls,(unsigned long long)b_rpc.bytes,b_rpc.elapsed/1e6);
    fprintf(stderr,"baldur: packed=%llu hits=%llu copied=%llu entries=%u slabs=%u setup_ms=%.3f\n",
        (unsigned long long)b_rpc.packed,(unsigned long long)b_rpc.hits,
        (unsigned long long)b_rpc.copied,b_rpc.used,b_rpc.slabs,b_rpc.pack_ns/1e6);
#ifdef BALDUR_HEXAGON_QUEUE
    fprintf(stderr,"baldur: queue=%llu ops=%llu vectors=%llu\n",
        (unsigned long long)b_rpc.batches,(unsigned long long)b_rpc.operators,
        (unsigned long long)b_rpc.vectors);
#endif
    dlclose(b_rpc.dl);
    memset(&b_rpc,0,sizeof(b_rpc));
    pthread_mutex_unlock(&b_lock);
}

static void b_begin(void) {
    b_rpc.dl = dlopen("/usr/local/lib/libcdsprpc.dylib",RTLD_NOW|RTLD_LOCAL);
    if (!b_rpc.dl) GGML_ABORT("baldur: %s",dlerror());
    int (*ctrl)(uint32_t,void*,uint32_t) = dlsym(b_rpc.dl,"remote_session_control");
    int (*open64)(const char*,uint64_t*) = dlsym(b_rpc.dl,"remote_handle64_open");
    b_rpc.alloc=dlsym(b_rpc.dl,"rpcmem_alloc");
    b_rpc.import_input=dlsym(b_rpc.dl,"baldur_rpcmem_import_input");
    b_rpc.invoke=dlsym(b_rpc.dl,"remote_handle64_invoke");
    b_rpc.close=dlsym(b_rpc.dl,"remote_handle64_close");
    b_rpc.release=dlsym(b_rpc.dl,"rpcmem_free");
    b_rpc.deinit=dlsym(b_rpc.dl,"rpcmem_deinit");
    GGML_ASSERT(ctrl && open64 && b_rpc.alloc && b_rpc.invoke && b_rpc.close && b_rpc.release && b_rpc.deinit);
    int cfg[2]={3,1};
    GGML_ASSERT(!ctrl(2,cfg,sizeof(cfg)));
    GGML_ASSERT(!open64("file:///libbaldur_htp_skel.so?baldur_htp_skel_handle_invoke&_modver=1.0&_dom=cdsp",&b_rpc.handle));
    static int registered;
    if (!registered) {
        GGML_ASSERT(atexit(baldur_ggml_drop)==0);
        registered=1;
    }
    BhCaps caps={0};
    b_arg arg={&caps,sizeof(caps)};
    GGML_ASSERT(!b_rpc.invoke(b_rpc.handle,0x02000100U,&arg));
    GGML_ASSERT(caps.abi==1 && caps.arch==81 && caps.hvx_bytes==128);
    b_rpc.caps=caps;
    arg=(b_arg){&b_rpc.features,sizeof(b_rpc.features)};
    if (b_rpc.invoke(b_rpc.handle,0x05000100U,&arg)) b_rpc.features=0;
    const char *stream=getenv("BALDUR_GGML_STREAM");
    if (stream && !strcmp(stream,"0")) b_rpc.features&=~BH_FEATURE_Q4_STREAM;
    b_rpc.w=b_rpc.alloc(25,0,16<<20);
    GGML_ASSERT(b_rpc.w);
    fprintf(stderr,"baldur: real HTP v%u workers=%u HVX=%u\n",caps.arch,caps.workers,caps.hvx_bytes);
}

/* Finish each slab in userspace before publishing it to the read-only
 * IOVA. Never change the bytes of a slab after it has been imported. */
void baldur_ggml_pack(struct ggml_tensor **weights,size_t count);
void baldur_ggml_pack(struct ggml_tensor **weights,size_t count) {
    pthread_mutex_lock(&b_lock);
    if (!b_rpc.handle) b_begin();
    if (!b_rpc.import_input || !(b_rpc.features&BH_FEATURE_Q4_TILE) || b_rpc.used) {
        pthread_mutex_unlock(&b_lock);
        return;
    }
    const uint64_t t=clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    size_t cursor[B_SLAB_COUNT]={0};
    b_weight plan[B_WEIGHTS];
    U bucket[B_WEIGHTS];
    U used=0,slabs=0;
    for (size_t i=0;i<count && used<B_WEIGHTS;i++) {
        const struct ggml_tensor *a=weights[i];
        if (a->type!=GGML_TYPE_Q4_0 || !a->buffer || !a->data ||
            ggml_backend_buffer_get_usage(a->buffer)!=GGML_BACKEND_BUFFER_USAGE_WEIGHTS ||
#ifdef BALDUR_HEXAGON_QUEUE
            strncmp(ggml_backend_buffer_name(a->buffer),"HTP",3) ||
#else
            !ggml_backend_buffer_is_host(a->buffer) ||
#endif
            !ggml_is_contiguous(a) ||
            a->ne[0]<=0 || a->ne[0]>8192 || a->ne[0]%32 ||
            a->ne[1]<=0 || a->ne[1]>8192 || a->ne[1]%64 || a->ne[2]!=1 || a->ne[3]!=1 ||
            ggml_nbytes(a)>(16U<<20)) continue;
        size_t span=(ggml_nbytes(a)+4095)&~(size_t)4095;
        U s=0;
        while (s<slabs && cursor[s]+span>B_SLAB_BYTES) ++s;
        if (s==slabs) {
            if (slabs==B_SLAB_COUNT) continue;
            ++slabs;
        }
        bucket[used]=s;
        plan[used++]=(b_weight){a->data,NULL,(U)a->ne[1],(U)a->ne[0]};
        cursor[s]+=span;
    }
    for (U s=0;s<slabs;s++) {
        const size_t len=(cursor[s]+16383)&~(size_t)16383;
        void *base=NULL;
        if (posix_memalign(&base,16384,len)) break;
        size_t offset=0;
        U start=b_rpc.used;
        for (U j=0;j<used;j++) {
            if (bucket[j]!=s) continue;
            size_t size=plan[j].n*(plan[j].k/32)*18, span=(size+4095)&~(size_t)4095;
            plan[j].tile=(B *)base+offset;
            bh_tile_q4(plan[j].tile,plan[j].source,plan[j].n,plan[j].k);
            b_rpc.resident[b_rpc.used++]=plan[j];
            memset((B *)base+offset+size,0,span-size);
            offset+=span;
        }
        memset((B *)base+offset,0,len-offset);
        if (b_rpc.import_input(base,len)) {
            b_rpc.used=start;
            free(base);
            break;
        }
        b_rpc.length[b_rpc.slabs]=len;
        b_rpc.slab[b_rpc.slabs++]=base;
        b_rpc.packed+=offset;
    }
    b_rpc.pack_ns+=clock_gettime_nsec_np(CLOCK_UPTIME_RAW)-t;
    fprintf(stderr,"baldur: resident Q4_0 entries=%u slabs=%u bytes=%llu setup_ms=%.3f\n",
        b_rpc.used,b_rpc.slabs,(unsigned long long)b_rpc.packed,b_rpc.pack_ns/1e6);
    pthread_mutex_unlock(&b_lock);
}

#ifdef BALDUR_HEXAGON_QUEUE
/* Narrow C ABI between the Darwin ggml-hexagon queue and the same
 * FastRPC client. This build has no ggml-cpu mul_mat interception. */
static void b_q4(const struct ggml_tensor *,const void *,float *);
int baldur_ggml_device(unsigned *workers);
void baldur_ggml_project(void *w,const float *x,float *y,U n,U k);
void baldur_ggml_ack(U ops,uint64_t vectors);

void baldur_ggml_ack(U ops,uint64_t vectors) {
    pthread_mutex_lock(&b_lock);
    ++b_rpc.batches;
    b_rpc.operators+=ops;
    b_rpc.vectors+=vectors;
    pthread_mutex_unlock(&b_lock);
}

int baldur_ggml_device(unsigned *workers) {
    pthread_mutex_lock(&b_lock);
    if (!b_rpc.handle) b_begin();
    *workers=b_rpc.caps.workers;
    int arch=(int)b_rpc.caps.arch;
    pthread_mutex_unlock(&b_lock);
    return arch;
}

void baldur_ggml_project(void *w,const float *x,float *y,U n,U k) {
    struct ggml_tensor t={.type=GGML_TYPE_Q4_0,.ne={k,n,1,1},
        .nb={18,(k/32)*18,n*(k/32)*18,n*(k/32)*18},.data=w};
    block_q8_0 q8[8192/32];
    type_traits_cpu[GGML_TYPE_Q8_0].from_float(x,q8,k);
    b_q4(&t,q8,y);
}
#endif

static B *b_weight_tile(const struct ggml_tensor *a,U n,U k,size_t bytes) {
    if (!(b_rpc.features&BH_FEATURE_Q4_TILE) || n%64) return NULL;
    for (U i=0;i<b_rpc.used;i++) {
        const b_weight *w=&b_rpc.resident[i];
        if (w->source==a->data && w->n==n && w->k==k) {
            ++b_rpc.hits;
            return w->tile;
        }
    }
    bh_tile_q4(b_rpc.w,a->data,n,k);
    b_rpc.copied+=bytes;
    return b_rpc.w;
}

static void b_q4(const struct ggml_tensor *a, const void *q8, float *y) {
    pthread_mutex_lock(&b_lock);
    if (!b_rpc.handle) b_begin();
    Op op={.op=Q4,.m=1,.n=(U)a->ne[1],.k=(U)a->ne[0]};
    const size_t bytes=ggml_nbytes(a);
    GGML_ASSERT(bytes<=16U<<20 && bytes==op.n*(op.k/32)*18);
    B *w=b_weight_tile(a,op.n,op.k,bytes);
    BhQ8Tile q[8192/32];
    b_arg args[4]={{&op,sizeof(op)},{(void*)q8,(op.k/32)*34},{w,bytes},{y,op.n*sizeof(float)}};
    if (w) {
        op.op=Q4_TILE;
        bh_tile_q8(q,q8,op.k);
        args[1]=(b_arg){q,(op.k/32)*sizeof(*q)};
    } else {
        memcpy(b_rpc.w,a->data,bytes);
        b_rpc.copied+=bytes;
        args[2].ptr=b_rpc.w;
    }
    const uint64_t t=clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    if (!w || !b_stream(w,q,y,op.n,op.k)) {
        b_finish();
        int rc=b_rpc.invoke(b_rpc.handle,0x03030100U,args);
        if (rc) GGML_ABORT("baldur: Q4_0 invoke failed %d",rc);
    }
    b_rpc.elapsed+=clock_gettime_nsec_np(CLOCK_UPTIME_RAW)-t;
    if (b_rpc.calls<7) {
        float worst=0;
        for (U n=0;n<op.n;++n) {
            float v=0;
            type_traits_cpu[GGML_TYPE_Q4_0].vec_dot(op.k,&v,0,(const char*)a->data+n*a->nb[1],0,q8,0,1);
            float e=fabsf(v-y[n]);
            if (!isfinite(e) || e>0.002f+fabsf(v)*0.002f) GGML_ABORT("Q4_0 mismatch row=%u cpu=%f htp=%f",n,v,y[n]);
            if (e>worst) worst=e;
        }
        fprintf(stderr,"baldur: Q4_0 %u x %u checked=%u max_err=%g\n",op.n,op.k,op.n,worst);
    }
    b_rpc.bytes+=bytes;
    ++b_rpc.calls;
    pthread_mutex_unlock(&b_lock);
}
