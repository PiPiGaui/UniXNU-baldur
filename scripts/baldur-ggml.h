// SPDX-License-Identifier: BSD-2-Clause
// Standalone llama-bench adapter for the Baldur FastRPC skel.
#include "bh.h"
#include <dlfcn.h>
#include <time.h>
#include <pthread.h>
typedef struct {void *ptr; size_t len;} b_arg;
static struct {
    void *dl, *w;
    uint64_t handle, bytes, calls, elapsed;
    int (*invoke)(uint64_t,uint32_t,b_arg *);
    int (*close)(uint64_t);
    void (*release)(void *);
    void (*deinit)(void);
} b_rpc;

static void b_finish(void) {
    if (b_rpc.w) b_rpc.release(b_rpc.w);
    if (b_rpc.handle) b_rpc.close(b_rpc.handle);
    if (b_rpc.deinit) b_rpc.deinit();
    fprintf(stderr,"baldur: v81 Q4_0 completed=%llu weights=%llu rpc_ms=%.3f\n",
        (unsigned long long)b_rpc.calls,(unsigned long long)b_rpc.bytes,b_rpc.elapsed/1e6);
}

static void b_begin(void) {
    b_rpc.dl = dlopen("/usr/local/lib/libcdsprpc.dylib",RTLD_NOW|RTLD_LOCAL);
    if (!b_rpc.dl) GGML_ABORT("baldur: %s",dlerror());
    int (*ctrl)(uint32_t,void*,uint32_t) = dlsym(b_rpc.dl,"remote_session_control");
    int (*open64)(const char*,uint64_t*) = dlsym(b_rpc.dl,"remote_handle64_open");
    void *(*alloc)(int,uint32_t,int) = dlsym(b_rpc.dl,"rpcmem_alloc");
    b_rpc.invoke=dlsym(b_rpc.dl,"remote_handle64_invoke");
    b_rpc.close=dlsym(b_rpc.dl,"remote_handle64_close");
    b_rpc.release=dlsym(b_rpc.dl,"rpcmem_free");
    b_rpc.deinit=dlsym(b_rpc.dl,"rpcmem_deinit");
    GGML_ASSERT(ctrl && open64 && alloc && b_rpc.invoke && b_rpc.close && b_rpc.release && b_rpc.deinit);
    int cfg[2]={3,1};
    GGML_ASSERT(!ctrl(2,cfg,sizeof(cfg)));
    GGML_ASSERT(!open64("file:///libbaldur_htp_skel.so?baldur_htp_skel_handle_invoke&_modver=1.0&_dom=cdsp",&b_rpc.handle));
    atexit(b_finish);
    BhCaps caps={0};
    b_arg arg={&caps,sizeof(caps)};
    GGML_ASSERT(!b_rpc.invoke(b_rpc.handle,0x02000100U,&arg));
    GGML_ASSERT(caps.abi==1 && caps.arch==81 && caps.hvx_bytes==128);
    b_rpc.w=alloc(25,0,16<<20);
    GGML_ASSERT(b_rpc.w);
    fprintf(stderr,"baldur: real HTP v%u workers=%u HVX=%u\n",caps.arch,caps.workers,caps.hvx_bytes);
}

static void b_q4(const struct ggml_tensor *a, const void *q8, float *y) {
    static pthread_mutex_t lock=PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&lock);
    if (!b_rpc.handle) b_begin();
    Op op={.op=Q4,.m=1,.n=(U)a->ne[1],.k=(U)a->ne[0]};
    const size_t bytes=ggml_nbytes(a);
    GGML_ASSERT(bytes<=16U<<20 && bytes==op.n*(op.k/32)*18);
    memcpy(b_rpc.w,a->data,bytes);
    b_arg args[4]={{&op,sizeof(op)},{(void*)q8,(op.k/32)*34},{b_rpc.w,bytes},{y,op.n*sizeof(float)}};
    const uint64_t t=clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    int rc=b_rpc.invoke(b_rpc.handle,0x03030100U,args);
    if (rc) GGML_ABORT("baldur: Q4_0 invoke failed %d",rc);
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
    pthread_mutex_unlock(&lock);
}
