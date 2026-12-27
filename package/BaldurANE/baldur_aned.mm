// SPDX-License-Identifier: BSD-2-Clause-Patent
/*
 * Lenovo Legion Tab Y700 Gen 5 (TB323FU / baldur, SM8850P / Kaanapali)
 * baldur-aned: Userspace Virtual ANE Daemon bridging AppleVirtIONeuralEngineDevice
 * (_ANEVirtualClient Selector 0x10 CFDictionary protocol) to BaldurMilParser +
 * BaldurMilLowering + BaldurAneCache/Arena + Hexagon HTP v81 (libcdsprpc.dylib).
 */
#import <CoreFoundation/CoreFoundation.h>
#import <Foundation/Foundation.h>
#import <IOKit/IOCFSerialize.h>
#import <IOKit/IOCFUnserialize.h>
#import <IOKit/IOKitLib.h>
#import <IOSurface/IOSurface.h>
#import <mach/mach.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <mutex>
#include <pthread/qos.h>
#include <string>
#include <thread>
#include <sys/sysctl.h>
#include <time.h>
#include <unistd.h>
#include <unordered_map>
#include <vector>

#include "BaldurMilLowering.h"
#include "BaldurMilParser.h"
#include "BaldurVirtAne.h"
#include "BaldurANESession.h"
#include "../BaldurHTP/bh.h"

namespace {

volatile sig_atomic_t gStop = 0;
bool gVerbose = true;

void onSignal(int) { gStop = 1; }

/* ---- Optional libcdsprpc.dylib Hexagon HTP v81 Backend ---- */

struct RemoteBuf {
    void  *pv;
    size_t nLen;
};
union RemoteArg {
    RemoteBuf buf;
    uint32_t  h;
    uint64_t  h64;
};
struct RemoteUnsignedCfg {
    int domain;
    int enable;
};

using FnSessCtrl = int (*)(uint32_t, void *, uint32_t);
using FnOpen64   = int (*)(const char *, uint64_t *);
using FnClose64  = int (*)(uint64_t);
using FnInvoke64 = int (*)(uint64_t, uint32_t, RemoteArg *);
using FnRpcAlloc = void *(*)(int, uint32_t, int);
using FnRpcFree  = void (*)(void *);
using FnRpcDeinit = void (*)(void);

struct HtpBackend {
    void       *dl = nullptr;
    FnSessCtrl  sessCtrl = nullptr;
    FnOpen64    open64 = nullptr;
    FnClose64   close64 = nullptr;
    FnInvoke64  invoke64 = nullptr;
    FnRpcAlloc  rpcAlloc = nullptr;
    FnRpcFree   rpcFree = nullptr;
    FnRpcDeinit rpcDeinit = nullptr;
    uint64_t    skelHandle = 0;
    uint32_t    caps[8] = {};
    uint32_t    features = 0;
    bool        live = false;
    bool        probedOk = false;
    double      lastUseSec = 0.0;
    double      idleReleaseSec = 0.0; /* keep HTP session warm (pass --idle-release N to release) */
    struct DmaBuf {
        void  *ptr = nullptr;
        size_t cap = 0;
    };
    DmaBuf      dmaX, dmaW, dmaY;
    int (*importInput)(const void *, size_t) = nullptr;
    struct Resident {
        const baldur::Tensor *tensor = nullptr;
        void *ptr = nullptr;
        size_t width = 0;
        bool compact = false;
    };
    Resident resident[8] = {};

    using Slab = baldur::LutData::Slab;
    std::vector<std::shared_ptr<const Slab>> paletteSlabs;
    size_t paletteBytes=0, mappedMatrices=0;
    uint64_t paletteHits=0, paletteCopies=0;
    bool paletteFull=false;

    static bool packedLayout(const baldur::Tensor &tw,size_t N,size_t K) {
        const auto &lut=tw.lut;
        const auto &ls=lut.lutShape;
        return tw.type==baldur::F16 && lut.indexType==baldur::U4 && lut.valid() &&
            N && N<=65536 && K && K<=8192 && !(N%8) && !(K%256) &&
            ls.size()>=3 && ls[0]==static_cast<int64_t>(N/8) &&
            ls[ls.size()-2]==16 && ls.back()==1 &&
            std::all_of(ls.begin()+1,ls.end()-2,[](auto d) { return d==1; }) &&
            lut.indexSize()==N*K/2 && lut.lut.size()>=N*4;
    }

    const Slab *mapPalette(const baldur::Tensor &t) {
        const auto &slab=t.lut.slab;
        if (!slab || !importInput || !rpcFree) return nullptr;
        for (const auto &loaded:paletteSlabs)
            if (loaded==slab) return slab.get();
        // Leave room for the LM head, the transport and the activation buffers.
        if (paletteFull || paletteSlabs.size()>=14 ||
            paletteBytes+slab->bytes>(1392ULL<<20) ||
            importInput(slab->base.get(),slab->bytes)) {
            paletteFull=true;
            return nullptr;
        }
        paletteSlabs.push_back(slab);
        paletteBytes+=slab->bytes;
        mappedMatrices+=slab->matrices;
        return slab.get();
    }

    static double nowSec() {
        struct timespec ts = {};
        clock_gettime(CLOCK_MONOTONIC, &ts);
        return static_cast<double>(ts.tv_sec) + static_cast<double>(ts.tv_nsec) * 1e-9;
    }

    void *ensureDma(DmaBuf &b, size_t need) {
        if (!rpcAlloc || !rpcFree || need == 0 || need > 120U * 1024U * 1024U) return nullptr;
        const size_t aligned = (need + 4095U) & ~size_t(4095U);
        if (b.ptr && b.cap >= aligned) return b.ptr;
        if (b.ptr) {
            rpcFree(b.ptr);
            b.ptr = nullptr;
            b.cap = 0;
        }
        void *p = rpcAlloc(25, 0, static_cast<int>(aligned));
        if (!p) return nullptr;
        b.ptr = p;
        b.cap = aligned;
        return p;
    }

    /* One in-flight sparse graph at a time. Keep the FastRPC call alive
     * for a short burst. The worker never touches MIL or IOSurface state. */
    std::thread stream;
    std::atomic<bool> streamDone{true};
    const void *streamPlan = nullptr;
    int streamResult = 0;
    uint32_t posted = 0;
    uint64_t replies = 0, bursts = 0;
    uint64_t sparseTicks=0, sparseNs=0, directReplies=0, relayNs=0;

    void finishBurst() {
        if (!stream.joinable()) return;
        if (!streamDone.load(std::memory_order_acquire))
            __atomic_store_n(static_cast<uint32_t *>(dmaX.ptr), UINT32_MAX, __ATOMIC_RELEASE);
        stream.join();
        streamPlan = nullptr;
    }

    const void *runSparse(const std::vector<uint8_t> &plan, const void *src, size_t nx, size_t ny) {
        if (plan.empty() || !live || !src) return nullptr;
        for (int trial = 0; trial < 2; ++trial) {
            if (streamDone.load(std::memory_order_acquire) || streamPlan != plan.data())
                finishBurst();
            const bool start = !stream.joinable();
            if (start) {
                if (!ensureDma(dmaX, nx+BH_LINE) || !ensureDma(dmaY, ny+BH_LINE) ||
                    !ensureDma(dmaW, plan.size())) return nullptr;
                memcpy(dmaW.ptr, plan.data(), plan.size());
                streamPlan = plan.data();
                posted = 0;
                __atomic_store_n(static_cast<uint32_t *>(dmaY.ptr), 0U, __ATOMIC_RELEASE);
            }
            auto *x = static_cast<uint8_t *>(dmaX.ptr);
            auto *y = static_cast<uint8_t *>(dmaY.ptr);
            memcpy(x+BH_LINE, src, nx);
            const uint32_t seq = ++posted;
            __atomic_store_n(reinterpret_cast<uint32_t *>(x), seq, __ATOMIC_RELEASE);
            if (start) {
                streamDone.store(false, std::memory_order_release);
                ++bursts;
                stream = std::thread([this,nx,ny,nw=plan.size()] {
                    RemoteArg a[3] = {};
                    a[0].buf = {dmaX.ptr, nx+BH_LINE};
                    a[1].buf = {dmaW.ptr, nw};
                    a[2].buf = {dmaY.ptr, ny+BH_LINE};
                    streamResult = invoke64(skelHandle, 0x07020100U, a);
                    streamDone.store(true, std::memory_order_release);
                });
            }
            for (unsigned spin=0;;++spin) {
                if (__atomic_load_n(reinterpret_cast<uint32_t *>(y), __ATOMIC_ACQUIRE) == seq) {
                    sparseTicks+=reinterpret_cast<uint32_t *>(y)[1];
                    ++replies;
                    lastUseSec = nowSec();
                    return y+BH_LINE;
                }
                if (streamDone.load(std::memory_order_acquire)) break;
                if ((spin & 0xffffU) == 0xffffU) std::this_thread::yield();
            }
            finishBurst();
            if (streamResult) break;
        }
        return nullptr;
    }

    /* Tensor storage belongs to a compiled model. Drop its references
     * before any model replacement, eviction or idle session release. */
    void clearResident() {
        finishBurst();
        if (mappedMatrices || paletteCopies) {
            fprintf(stderr,"baldur-aned: resident LUT4 imported=%zu slabs=%zu bytes=%zu hits=%llu copied=%llu full=%u\n",
                mappedMatrices,paletteSlabs.size(),paletteBytes,
                (unsigned long long)paletteHits,(unsigned long long)paletteCopies,(unsigned)paletteFull);
        }
        for (const auto &slab:paletteSlabs) rpcFree(slab->base.get());
        paletteSlabs.clear();
        mappedMatrices=paletteBytes=0;
        paletteHits=paletteCopies=0;
        paletteFull=false;
        for (auto &slot : resident) {
            if (slot.ptr) rpcFree(slot.ptr);
            if (slot.compact) free(slot.ptr);
            slot = {};
        }
    }

    void *mapConstant(const baldur::Tensor &t, size_t n, size_t k, bool &compact) {
        const size_t bytes=n*k*2;
        if (!importInput || !rpcFree || bytes < (8U << 20) || bytes > (96U << 20) || t.data.size() != bytes)
            return nullptr;
        for (auto &slot : resident) {
            if (slot.tensor == &t) {
                if (slot.width != k) return nullptr;
                compact=slot.compact;
                return slot.ptr;
            }
            if (slot.tensor) continue;
            slot.tensor = &t;
            slot.width = k;
            const auto *src = t.data.data();
            const size_t reduced = bytes/4*3;
            if ((features & BH_FEATURE_MM12) && !(n%4) && !(k%64) && !(reduced%16384)) {
                void *buf=nullptr;
                if (!posix_memalign(&buf,16384,reduced)) {
                    if (bh_pack12(static_cast<uint8_t *>(buf),
                                  reinterpret_cast<const uint16_t *>(src),n,k) &&
                        !importInput(buf,reduced)) {
                        compact=slot.compact=true;
                        slot.ptr=buf;
                        fprintf(stderr,"baldur-aned: resident MM12 %zu x %zu bytes=%zu\n",n,k,reduced);
                        return buf;
                    }
                    free(buf);
                }
            }
            int rc = importInput(src, bytes);
            if (!rc) slot.ptr = const_cast<uint8_t *>(src);
            if (gVerbose) fprintf(stderr, "baldur-aned: import fp16 bytes=%zu page_offset=%zu rc=%d\n",
                bytes, reinterpret_cast<uintptr_t>(src) % 16384, rc);
            return slot.ptr;
        }
        return nullptr;
    }

    void freeDma() {
        clearResident();
        if (rpcFree) {
            if (dmaX.ptr) { rpcFree(dmaX.ptr); dmaX = {}; }
            if (dmaW.ptr) { rpcFree(dmaW.ptr); dmaW = {}; }
            if (dmaY.ptr) { rpcFree(dmaY.ptr); dmaY = {}; }
        }
    }

    bool loadLibrary() {
        if (dl) return true;
        dl = dlopen("/usr/local/lib/libcdsprpc.dylib", RTLD_NOW | RTLD_LOCAL);
        if (!dl) {
            fprintf(stderr, "baldur-aned: libcdsprpc.dylib not loaded (%s)\n", dlerror());
            return false;
        }
        sessCtrl  = reinterpret_cast<FnSessCtrl>(dlsym(dl, "remote_session_control"));
        open64    = reinterpret_cast<FnOpen64>(dlsym(dl, "remote_handle64_open"));
        close64   = reinterpret_cast<FnClose64>(dlsym(dl, "remote_handle64_close"));
        invoke64  = reinterpret_cast<FnInvoke64>(dlsym(dl, "remote_handle64_invoke"));
        rpcAlloc  = reinterpret_cast<FnRpcAlloc>(dlsym(dl, "rpcmem_alloc"));
        rpcFree   = reinterpret_cast<FnRpcFree>(dlsym(dl, "rpcmem_free"));
        importInput = reinterpret_cast<decltype(importInput)>(dlsym(dl, "baldur_rpcmem_import_input"));
        rpcDeinit = reinterpret_cast<FnRpcDeinit>(dlsym(dl, "rpcmem_deinit"));
        if (!sessCtrl || !open64 || !close64 || !invoke64) {
            fprintf(stderr, "baldur-aned: missing libcdsprpc symbols\n");
            return false;
        }
        return true;
    }

    bool openSession(bool logReady = true) {
        if (live) {
            lastUseSec = nowSec();
            return true;
        }
        if (!loadLibrary()) return false;
        RemoteUnsignedCfg cfg = { 3, 1 };
        int rc = sessCtrl(2U /* DSPRPC_CONTROL_UNSIGNED_MODULE */, &cfg, sizeof(cfg));
        if (rc != 0) {
            if (gVerbose) fprintf(stderr, "baldur-aned: UNSIGNED_MODULE failed rc=0x%x\n", rc);
            return false;
        }
        const char *uri =
            "file:///libbaldur_htp_skel.so?baldur_htp_skel_handle_invoke&_modver=1.0&_dom=cdsp";
        rc = open64(uri, &skelHandle);
        if (rc != 0 || skelHandle == 0) {
            if (rpcDeinit) rpcDeinit();
            skelHandle = 0;
            if (logReady || gVerbose) {
                fprintf(stderr, "baldur-aned: HTP skel open busy/failed rc=0x%x (will retry/fallback)\n", rc);
                fflush(stderr);
            }
            return false;
        }
        RemoteArg a = {};
        a.buf.pv = caps;
        a.buf.nLen = sizeof(caps);
        rc = invoke64(skelHandle, 0x02000100U, &a);
        if (rc != 0 || caps[0] != 1U || caps[1] != 81U) {
            fprintf(stderr, "baldur-aned: HTP get_caps failed rc=0x%x abi=%u arch=%u\n", rc, caps[0], caps[1]);
            close64(skelHandle);
            skelHandle = 0;
            if (rpcDeinit) rpcDeinit();
            return false;
        }
        features = 0;
        a.buf.pv = &features;
        a.buf.nLen = sizeof(features);
        if (invoke64(skelHandle, 0x05000100U, &a)) features = 0;
        live = true;
        probedOk = true;
        lastUseSec = nowSec();
        if (logReady || gVerbose) {
            fprintf(stderr, "baldur-aned: Hexagon HTP v%u LIVE (HVX=%uB workers=%u max_ops=%u)\n",
                    caps[1], caps[2], caps[3], caps[7]);
            fflush(stderr);
        }
        return true;
    }

    void releaseSession() {
        if (!live && !skelHandle) return;
        freeDma();
        if (replies) {
            fprintf(stderr,"baldur-aned: sparse HTP replies=%llu FastRPC=%llu direct=%llu dsp_us=%.2f rpc_us=%.2f dispatch_us=%.2f\n",
                (unsigned long long)replies,(unsigned long long)bursts,(unsigned long long)directReplies,
                sparseTicks/(19.2*replies),sparseNs/(1000.*replies),relayNs/(1000.*replies));
            sparseTicks=sparseNs=directReplies=relayNs=0;
            replies=bursts=0;
        }
        if (live && close64 && skelHandle) {
            close64(skelHandle);
        }
        skelHandle = 0;
        live = false;
        if (rpcDeinit) rpcDeinit();
        if (gVerbose) {
            fprintf(stderr, "baldur-aned: released idle CDSP/HTP session (available for direct libcdsprpc)\n");
            fflush(stderr);
        }
    }

    bool init() {
        const bool ok = openSession(true);
        if (ok && idleReleaseSec > 0.0) {
            releaseSession();
        }
        return ok;
    }

    bool ensureLive() {
        if (live) {
            lastUseSec = nowSec();
            return true;
        }
        return openSession(false);
    }

    void maybeReleaseIdle() {
        if (live && idleReleaseSec > 0.0 && (nowSec() - lastUseSec) >= idleReleaseSec) {
            releaseSession();
        }
    }

    int execOpsPreloaded(const std::vector<Op> &ops,
                         void *px, size_t nx,
                         void *pw, size_t nw,
                         void *py, size_t ny) {
        if (!live || ops.empty()) return -1;
        static uint8_t dummyW[128] = {};
        if (!pw || nw == 0) {
            pw = dummyW;
            nw = sizeof(dummyW);
        }
        RemoteArg a[4] = {};
        a[0].buf.pv = const_cast<Op *>(ops.data());
        a[0].buf.nLen = ops.size() * sizeof(Op);
        a[1].buf.pv = px;
        a[1].buf.nLen = nx;
        a[2].buf.pv = pw;
        a[2].buf.nLen = nw;
        a[3].buf.pv = py;
        a[3].buf.nLen = ny;
        const int rc = invoke64(skelHandle, 0x03030100U, a);
        if (rc == 0) {
            lastUseSec = nowSec();
        }
        return rc;
    }

    int execOps(const std::vector<Op> &ops,
                const uint8_t *x, size_t nx,
                const uint8_t *w, size_t nw,
                uint8_t *y, size_t ny) {
        if (!live || ops.empty()) return -1;
        /* Use zero-copy rpcmem SMMU DMA buffers whenever any arg exceeds the 64 KiB
         * inline FastRPC limit (or when rpcmem_alloc is available for large tensors). */
        const bool needDmaX = (nx > 65536U);
        const bool needDmaW = (nw > 65536U);
        const bool needDmaY = (ny > 65536U);
        void *px = const_cast<uint8_t *>(x);
        void *pw = const_cast<uint8_t *>(w);
        void *py = y;
        if (needDmaX) {
            px = ensureDma(dmaX, nx);
            if (!px) return -2;
            memcpy(px, x, nx);
        }
        if (needDmaW) {
            pw = ensureDma(dmaW, nw);
            if (!pw) return -2;
            memcpy(pw, w, nw);
        }
        if (needDmaY) {
            py = ensureDma(dmaY, ny);
            if (!py) return -2;
        }
        const int rc = execOpsPreloaded(ops, px, nx, pw, nw, py, ny);
        if (rc == 0 && needDmaY) {
            memcpy(y, py, ny);
        }
        return rc;
    }

    void shutdown() {
        releaseSession();
        if (dl) {
            dlclose(dl);
            dl = nullptr;
        }
    }
};

/* ---- Compiled MIL Model Store ---- */

struct Procedure {
    mutable bool triedSparse=false;
    mutable std::vector<uint8_t> sparse,input;
    baldur::Mil mil;
    baldur::BaldurHtpGraph graph;
    std::vector<uint32_t> inputs, outputs; // indices into model-wide symbol tables
};

struct CompiledModel {
    uint64_t               programHandle = 0;
    uint64_t               intermediateHandle = 0;
    std::string            cacheKey;
    std::vector<Procedure> procedures;
    std::vector<std::string> inputSymbols, outputSymbols;
};

// Store the indices directly in the layout consumed by the DSP. The smaller
// palette tables remain available to the CPU path. An idle session can unmap
// and later reimport the same slabs without recreating the weight vectors.
static void packDecodeWeights(CompiledModel &model) {
    using Lut=baldur::LutData;
    struct Entry { Lut *lut; size_t offset, table; };
    std::vector<Entry> pending;
    size_t used=0;
    auto flush=[&]() {
        if (!used) return true;
        const size_t bytes=(used+16383U)&~size_t(16383U);
        void *p=nullptr;
        if (posix_memalign(&p,16384,bytes)) return false;
        auto slab=std::make_shared<Lut::Slab>();
        slab->base.reset(static_cast<uint8_t *>(p),free);
        slab->bytes=bytes;
        slab->matrices=pending.size();
        for (size_t i=0;i<pending.size();++i) {
            const auto &entry=pending[i];
            auto &lut=*entry.lut;
            const size_t codes=lut.indices.size();
            auto *dst=slab->base.get()+entry.offset;
            memcpy(dst,lut.indices.data(),codes);
            memcpy(dst+codes,lut.lut.data(),entry.table);
            const size_t end=i+1<pending.size() ? pending[i+1].offset : bytes;
            memset(dst+codes+entry.table,0,end-entry.offset-codes-entry.table);
            lut.slab=slab;
            lut.offset=entry.offset;
            lut.length=codes;
            baldur::B().swap(lut.indices);
        }
        pending.clear();
        used=0;
        return true;
    };
    for (auto &proc:model.procedures) {
        auto &g=proc.graph;
        for (const auto &step:g.steps) {
            if ((step.code!=baldur::Conv && step.code!=baldur::Linear) || step.x.size()<2)
                continue;
            const auto &src=g.tensors[step.x[0]].shape;
            if (src.empty()) continue;
            const size_t axis=step.code==baldur::Conv ? 1U : src.size()-1;
            bool single=axis<src.size();
            for (size_t i=0;i<src.size();++i) if (i!=axis && src[i]!=1) single=false;
            auto &w=g.tensors[step.x[1]];
            const auto &shape=w.shape;
            if (!single || w.lut.slab ||
                !(shape.size()==2 || (shape.size()==4 && shape[2]==1 && shape[3]==1))) continue;
            const size_t n=shape[0], k=shape[1];
            if (!HtpBackend::packedLayout(w,n,k)) continue;
            const size_t bytes=n*k/2+n*4;
            if (bytes<(1U<<20) || bytes>(48U<<20)) continue;
            if (std::any_of(pending.begin(),pending.end(),
                [&](const Entry &entry) { return entry.lut==&w.lut; })) continue;
            const size_t span=(bytes+4095U)&~size_t(4095U);
            if (used+span>(112U<<20) && !flush()) return;
            pending.push_back({&w.lut,used,n*4});
            used+=span;
            if (used>=(96U<<20) && !flush()) return;
        }
    }
    flush();
}

struct DaemonState {
    std::mutex                                         mu;
    HtpBackend                                         htp;
    uint64_t                                           nextHandle = 0x1000ULL;
    std::unordered_map<uint64_t, CompiledModel>        models;
    std::unordered_map<std::string, uint64_t>          byHash;
    uint64_t                                           compiledOk = 0;
    uint64_t                                           compiledFallback = 0;
    uint64_t                                           evalOk = 0;
    uint64_t                                           evalErr = 0;
};

DaemonState gState;

/* ---- IOSurface helpers (global fast-path + kernel BAN_DAEMON_SURFACE_IO) ---- */

struct ActiveReqCtx {
    io_connect_t conn = IO_OBJECT_NULL;
    uint64_t     reqId = 0;
    uint64_t     slotIdx = 0;
    BanPayload  *packet = nullptr;
    const BanSessionEval *session = nullptr;
};

thread_local ActiveReqCtx gActiveReq;

bool readIOSurfaceBytes(uint32_t iosid, size_t maxLen, std::vector<uint8_t> &out,
                        size_t offset = 0, bool allowOOL = false) {
    out.clear();
    if (!iosid) return false;

    /* Fast path: global IOSurface */
    IOSurfaceRef surf = IOSurfaceLookup(iosid);
    if (surf) {
        kern_return_t kr = IOSurfaceLock(surf, kIOSurfaceLockReadOnly, nullptr);
        if (kr == KERN_SUCCESS) {
            const size_t allocSz = IOSurfaceGetAllocSize(surf);
            const size_t available = offset < allocSz ? allocSz - offset : 0;
            const size_t n = maxLen ? std::min(maxLen, available) : available;
            const void *base = IOSurfaceGetBaseAddress(surf);
            if (base && n > 0) {
                out.resize(n);
                memcpy(out.data(), static_cast<const uint8_t *>(base) + offset, n);
            }
            IOSurfaceUnlock(surf, kIOSurfaceLockReadOnly, nullptr);
        }
        CFRelease(surf);
        return !out.empty();
    }

    /* Kernel-assisted path for non-global IOSurfaces owned by caller task */
    if (gActiveReq.conn == IO_OBJECT_NULL || gActiveReq.reqId == 0) return false;
    uint64_t qIn[6] = { gActiveReq.reqId, gActiveReq.slotIdx, iosid, BAN_SURF_QUERY, 0, 0 };
    uint64_t totalSz = 0;
    uint32_t outCnt = 1;
    kern_return_t kr = IOConnectCallScalarMethod(gActiveReq.conn, BAN_DAEMON_SURFACE_IO,
                                                 qIn, 6U, &totalSz, &outCnt);
    if (kr != KERN_SUCCESS || totalSz == 0) {
        if (gVerbose) {
            fprintf(stderr, "baldur-aned:   BAN_SURF_QUERY(iosid=%u) failed kr=0x%x sz=%llu\n",
                    iosid, kr, static_cast<unsigned long long>(totalSz));
            fflush(stderr);
        }
        return false;
    }
    if (offset >= totalSz) return false;
    const size_t available = static_cast<size_t>(totalSz) - offset;
    const size_t want = maxLen ? std::min(maxLen, available) : available;
    if (want == 0 || want > 1024ULL * 1024ULL * 1024ULL) return false;
    out.resize(want);
    const size_t kSurfChunk = allowOOL ? BAN_SURF_CHUNK_MAX : 4096U;
    size_t done = 0;
    while (done < want) {
        const size_t chunk = (want - done > kSurfChunk) ? kSurfChunk : (want - done);
        uint64_t rIn[6] = { gActiveReq.reqId, gActiveReq.slotIdx, iosid, BAN_SURF_READ, offset + done, chunk };
        uint64_t rTotal = 0;
        uint32_t rCnt = 1;
        size_t outSz = chunk;
        kr = IOConnectCallMethod(gActiveReq.conn, BAN_DAEMON_SURFACE_IO,
                                 rIn, 6U, nullptr, 0,
                                 &rTotal, &rCnt, out.data() + done, &outSz);
        if (kr != KERN_SUCCESS || outSz != chunk) {
            if (gVerbose) {
                fprintf(stderr, "baldur-aned:   BAN_SURF_READ(iosid=%u off=%zu len=%zu) failed kr=0x%x got=%zu\n",
                        iosid, done, chunk, kr, outSz);
                fflush(stderr);
            }
            out.clear();
            return false;
        }
        done += chunk;
    }
    return true;
}

bool writeIOSurfaceBytes(uint32_t iosid, const void *src, size_t len) {
    if (!iosid || (!src && len > 0)) return false;

    /* Fast path: global IOSurface */
    IOSurfaceRef surf = IOSurfaceLookup(iosid);
    if (surf) {
        kern_return_t kr = IOSurfaceLock(surf, 0, nullptr);
        bool ok = false;
        if (kr == KERN_SUCCESS) {
            const size_t allocSz = IOSurfaceGetAllocSize(surf);
            void *base = IOSurfaceGetBaseAddress(surf);
            ok = (base != nullptr && len <= allocSz);
            if (ok && len > 0) memcpy(base, src, len);
            IOSurfaceUnlock(surf, 0, nullptr);
        }
        CFRelease(surf);
        return ok;
    }

    /* Kernel-assisted path for non-global IOSurfaces owned by caller task */
    if (gActiveReq.conn == IO_OBJECT_NULL || gActiveReq.reqId == 0) return false;
    const auto *p = static_cast<const uint8_t *>(src);
    /* Writes carry an input descriptor only, with no MIG structure reply. */
    constexpr size_t kSurfChunk = BAN_SURF_CHUNK_MAX;
    size_t done = 0;
    while (done < len) {
        const size_t chunk = (len - done > kSurfChunk) ? kSurfChunk : (len - done);
        uint64_t wIn[6] = { gActiveReq.reqId, gActiveReq.slotIdx, iosid, BAN_SURF_WRITE, done, chunk };
        uint64_t wTotal = 0;
        uint32_t wCnt = 1;
        kern_return_t kr = IOConnectCallMethod(gActiveReq.conn, BAN_DAEMON_SURFACE_IO,
                                               wIn, 6U, p + done, chunk,
                                               &wTotal, &wCnt, nullptr, nullptr);
        if (kr != KERN_SUCCESS) {
            if (gVerbose) {
                fprintf(stderr, "baldur-aned:   BAN_SURF_WRITE(iosid=%u off=%zu len=%zu) failed kr=0x%x\n",
                        iosid, done, chunk, kr);
                fflush(stderr);
            }
            return false;
        }
        done += chunk;
    }
    return true;
}

/* ---- Build Baldur HTP capabilities matching our 18-op v81 skel ---- */

baldur::Caps makeBaldurHtpCaps() {
    using namespace baldur;
    Caps c;
    c.abi = 1U;
    const U f16 = (1U << F16);
    const U f16_f32 = f16 | (1U << F32);
    const U all_num = f16_f32 | (1U << baldur::I8) | (1U << baldur::U8) |
                      (1U << baldur::I32) | (1U << baldur::B1);
    c.types[Conv]       = f16_f32;
    c.types[Linear]     = f16_f32;
    c.types[Matmul]     = f16_f32;
    c.types[LayerNorm]  = f16_f32;
    c.types[RMSNorm]    = f16_f32;
    c.types[BatchNorm]  = f16_f32;
    c.types[AvgPool]    = f16_f32;
    c.types[MaxPool]    = f16_f32;
    c.types[ReduceMean] = f16_f32;
    c.types[ReduceSum]  = f16_f32;
    c.types[ReduceMax]  = f16_f32;
    c.types[Add]        = f16_f32;
    c.types[Sub]        = f16_f32;
    c.types[Mul]        = f16_f32;
    c.types[RealDiv]    = f16_f32;
    c.types[Exp]        = f16_f32;
    c.types[Relu]       = f16_f32;
    c.types[Relu6]      = f16_f32;
    c.types[Clip]       = f16_f32;
    c.types[Sigmoid]    = f16_f32;
    c.types[Silu]       = f16_f32;
    c.types[Gelu]       = f16_f32;
    c.types[Softmax]    = f16_f32;
    c.types[Reshape]    = all_num;
    c.types[Transpose]  = all_num;
    c.types[Concat]     = all_num;
    c.types[SliceIndex] = all_num;
    c.types[SliceSize]  = all_num;
    c.types[Tile]       = all_num;
    c.types[Cast]       = all_num;
    c.types[Constant]   = all_num;
    c.types[PackNHWC]   = f16_f32;
    c.types[UnpackNCHW] = f16_f32;
    c.ioTypes           = all_num;
    c.maxArgBytes       = 128U * 1024U * 1024U;
    c.workspaceBytes    = 512U * 1024U * 1024U;
    c.dma               = true;
    c.foldBN            = true;
    c.hmxFp16           = true;
    c.hmxInt8           = true;
    c.skipWireSerialize = true;
    return c;
}

/* ---- Minimal FP16 <-> FP32 conversion for reference/glue ---- */

static inline float fp16ToFp32(uint16_t h) {
    uint32_t s = ((uint32_t)h & 0x8000U) << 16;
    uint32_t e = (h >> 10) & 0x1FU;
    uint32_t m = h & 0x03FFU;
    uint32_t bits = 0;
    if (e == 0) {
        if (m == 0) bits = s;
        else {
            e = 1;
            while ((m & 0x0400U) == 0) { m <<= 1; e--; }
            m &= 0x03FFU;
            bits = s | ((e + 112U) << 23) | (m << 13);
        }
    } else if (e == 31) {
        bits = s | 0x7F800000U | (m << 13);
    } else {
        bits = s | ((e + 112U) << 23) | (m << 13);
    }
    float f = 0.0f;
    memcpy(&f, &bits, sizeof(f));
    return f;
}

static inline uint16_t fp32ToFp16(float f) {
    return bh_half(f);
}

/* ---- Compact LUT4/LUT8 row dequantizer & Hexagon HTP v81 FP16 GEMM helper ---- */

static bool dequantizeLutRowsToFp16(const baldur::Tensor &tw,
                                    size_t N, size_t K,
                                    size_t rowStart, size_t rowCount,
                                    uint16_t *dstFp16) {
    const auto &ld = tw.lut;
    if (!ld.valid() || ld.lutShape.size() < 2) return false;
    const size_t lutRank = ld.lutShape.size();
    const size_t vecSize = static_cast<size_t>(ld.lutShape[lutRank - 1] > 0 ? ld.lutShape[lutRank - 1] : 1);
    const size_t numEntries = static_cast<size_t>(ld.lutShape[lutRank - 2] > 0 ? ld.lutShape[lutRank - 2] : 1);
    if (vecSize != 1 || numEntries == 0) return false;

    const size_t g0 = static_cast<size_t>(ld.lutShape[0] > 0 ? ld.lutShape[0] : 1);
    const size_t g1 = (lutRank >= 4 && ld.lutShape[1] > 0) ? static_cast<size_t>(ld.lutShape[1]) : 1U;
    if (g0 == 0 || g1 == 0 || (N % g0) != 0 || (K % g1) != 0) return false;
    const size_t blockRows = N / g0;
    const size_t blockCols = K / g1;

    const size_t lutCount = ld.lut.size() / ((tw.type == baldur::F16) ? 2U : 4U);
    if (g0 * g1 * numEntries > lutCount) return false;

    std::vector<uint16_t> lutFp16Tmp;
    const uint16_t *lut16 = nullptr;
    if (tw.type == baldur::F16) {
        lut16 = reinterpret_cast<const uint16_t *>(ld.lut.data());
    } else if (tw.type == baldur::F32) {
        lutFp16Tmp.resize(lutCount);
        const auto *lf = reinterpret_cast<const float *>(ld.lut.data());
        for (size_t i = 0; i < lutCount; ++i) lutFp16Tmp[i] = fp32ToFp16(lf[i]);
        lut16 = lutFp16Tmp.data();
    } else {
        return false;
    }

    const uint8_t *idxBytes = ld.indexData();
    const size_t idxBytesSz = ld.indexSize();

    if (ld.indexType == baldur::U4) {
        if (((rowStart + rowCount) * K + 1U) / 2U > idxBytesSz) return false;
        if (g1 == 1U) {
            for (size_t r = 0; r < rowCount; ++r) {
                const size_t n = rowStart + r;
                const uint16_t *tab = lut16 + (n / blockRows) * numEntries;
                uint16_t *outRow = dstFp16 + r * K;
                const size_t elemBase = n * K;
                if ((elemBase & 1U) == 0U) {
                    const uint8_t *src = idxBytes + (elemBase >> 1);
                    size_t k = 0;
                    for (; k + 1 < K; k += 2) {
                        const uint8_t b = src[k >> 1];
                        outRow[k]     = tab[(b & 0x0FU) % numEntries];
                        outRow[k + 1] = tab[((b >> 4) & 0x0FU) % numEntries];
                    }
                    if (k < K) outRow[k] = tab[(src[k >> 1] & 0x0FU) % numEntries];
                } else {
                    for (size_t k = 0; k < K; ++k) {
                        const size_t e = elemBase + k;
                        const uint8_t nib = (idxBytes[e >> 1] >> ((e & 1U) ? 4U : 0U)) & 0x0FU;
                        outRow[k] = tab[nib % numEntries];
                    }
                }
            }
        } else {
            for (size_t r = 0; r < rowCount; ++r) {
                const size_t n = rowStart + r;
                const size_t gr = n / blockRows;
                uint16_t *outRow = dstFp16 + r * K;
                const size_t elemBase = n * K;
                for (size_t k = 0; k < K; ++k) {
                    const size_t e = elemBase + k;
                    const uint8_t nib = (idxBytes[e >> 1] >> ((e & 1U) ? 4U : 0U)) & 0x0FU;
                    const uint16_t *tab = lut16 + (gr * g1 + (k / blockCols)) * numEntries;
                    outRow[k] = tab[nib % numEntries];
                }
            }
        }
        return true;
    }

    if (ld.indexType == baldur::U8) {
        if ((rowStart + rowCount) * K > idxBytesSz) return false;
        for (size_t r = 0; r < rowCount; ++r) {
            const size_t n = rowStart + r;
            const size_t gr = n / blockRows;
            uint16_t *outRow = dstFp16 + r * K;
            const uint8_t *src = idxBytes + n * K;
            if (g1 == 1U) {
                const uint16_t *tab = lut16 + gr * numEntries;
                for (size_t k = 0; k < K; ++k) outRow[k] = tab[src[k] % numEntries];
            } else {
                for (size_t k = 0; k < K; ++k) {
                    const uint16_t *tab = lut16 + (gr * g1 + (k / blockCols)) * numEntries;
                    outRow[k] = tab[src[k] % numEntries];
                }
            }
        }
        return true;
    }
    return false;
}

static bool runHtpGemmTiled(const uint16_t *xFp16,
                            const baldur::Tensor &tw,
                            const std::vector<float> &wvFallback,
                            bool transB,
                            size_t M, size_t N, size_t K,
                            float *outFp32,
                            const float *biasFp32, size_t biasLen,
                            bool *outRanOnHtp) {
    if (!gState.htp.live || M == 0 || N == 0 || K == 0 || K > 8192 || M > 65536 || N > 65536) {
        return false;
    }
    const auto &lut = tw.lut;
    const bool packed = transB && (gState.htp.features & BH_FEATURE_LUT4) &&
                        HtpBackend::packedLayout(tw,N,K);
    size_t rowBytes = packed ? K / 2 + 4 : K * 2;
    const size_t maxRows = (48U * 1024U * 1024U) / rowBytes;
    size_t tileN = std::min<size_t>(N, packed ? (maxRows & ~size_t(7)) : maxRows);
    void *mapped = nullptr;
    bool compact = false;
    if (M==1 && packed && N==tileN) {
        if (const auto *slab=gState.htp.mapPalette(tw)) {
            mapped=slab->base.get()+lut.offset;
            ++gState.htp.paletteHits;
        }
    }
    if (M == 1 && N <= 32768 && transB && tw.type == baldur::F16 && !tw.lut.valid() && !(N * rowBytes % 128))
        mapped = gState.htp.mapConstant(tw, N, K, compact);
    if (compact) rowBytes=K*3/2;
    if (mapped) tileN = N;
    if (tileN == 0) tileN = 1;

    const size_t xBytes = ((M * K * 2U + 127U) & ~size_t(127U));
    void *px = nullptr;
    std::vector<uint8_t> xInline;
    if (mapped || xBytes > 65536U) {
        px = gState.htp.ensureDma(gState.htp.dmaX, xBytes);
        if (!px) return false;
        memcpy(px, xFp16, M * K * 2U);
        if (xBytes > M * K * 2U) memset(static_cast<uint8_t *>(px) + M * K * 2U, 0, xBytes - M * K * 2U);
    } else {
        xInline.assign(xBytes, 0);
        memcpy(xInline.data(), xFp16, M * K * 2U);
        px = xInline.data();
    }

    std::vector<uint8_t> wInline, yInline;
    for (size_t n0 = 0; n0 < N; n0 += tileN) {
        const size_t curN = std::min(tileN, N - n0);
        const size_t wBytes = (curN * rowBytes + 127U) & ~size_t(127U);
        const size_t yBytes = ((M * curN * 2U + 127U) & ~size_t(127U));

        void *pw = mapped;
        if (mapped) {
            // Already mapped as an immutable tensor or a slab subrange.
        } else if (wBytes > 65536U) {
            pw = gState.htp.ensureDma(gState.htp.dmaW, wBytes);
            if (!pw) return false;
        } else {
            wInline.assign(wBytes, 0);
            pw = wInline.data();
        }
        auto *wp = static_cast<uint16_t *>(pw);
        if (mapped) {
            // Already resident for the lifetime of this session.
        } else if (packed) {
            const size_t bytes = curN * K / 2;
            gState.htp.paletteCopies+=bytes+curN*4;
            memcpy(pw, lut.indexData() + n0 * K / 2, bytes);
            memcpy(static_cast<uint8_t *>(pw) + bytes, lut.lut.data() + n0 * 4, curN * 4);
        } else if (transB && tw.lut.valid()) {
            if (!dequantizeLutRowsToFp16(tw, N, K, n0, curN, wp)) return false;
        } else if (transB && tw.type == baldur::F16 && tw.data.size() >= (n0 + curN) * K * 2U) {
            memcpy(wp, tw.data.data() + n0 * K * 2U, curN * K * 2U);
        } else if (transB && tw.type == baldur::F32 && tw.data.size() >= (n0 + curN) * K * 4U) {
            const auto *wf = reinterpret_cast<const float *>(tw.data.data()) + n0 * K;
            for (size_t i = 0; i < curN * K; ++i) wp[i] = fp32ToFp16(wf[i]);
        } else if (transB && wvFallback.size() >= (n0 + curN) * K) {
            const float *wf = wvFallback.data() + n0 * K;
            for (size_t i = 0; i < curN * K; ++i) wp[i] = fp32ToFp16(wf[i]);
        } else if (!transB && wvFallback.size() >= K * N) {
            for (size_t r = 0; r < curN; ++r) {
                const size_t col = n0 + r;
                for (size_t k = 0; k < K; ++k) wp[r * K + k] = fp32ToFp16(wvFallback[k * N + col]);
            }
        } else {
            return false;
        }
        if (!mapped && wBytes > curN * rowBytes) {
            memset(static_cast<uint8_t *>(pw) + curN * rowBytes, 0, wBytes - curN * rowBytes);
        }

        void *py = nullptr;
        if (mapped || yBytes > 65536U) {
            py = gState.htp.ensureDma(gState.htp.dmaY, yBytes);
            if (!py) return false;
        } else {
            yInline.assign(yBytes, 0);
            py = yInline.data();
        }

        Op op = {};
        op.op = packed ? ::LUT4 : compact ? ::MM12 : ::MM;
        op.m = static_cast<uint32_t>(M);
        op.n = static_cast<uint32_t>(curN);
        op.k = static_cast<uint32_t>(K);
        const int hrc = gState.htp.execOpsPreloaded({ op }, px, xBytes, pw, wBytes, py, yBytes);
        if (packed && gVerbose && !hrc) {
            fprintf(stderr, "baldur-aned: HTP LUT4 m=%zu n=%zu k=%zu bytes=%zu\n", M, curN, K, wBytes);
        }
        if (hrc != 0) {
            if (gVerbose) {
                fprintf(stderr, "baldur-aned: HTP MM(%zu,%zu,%zu) tile@%zu rc=0x%x\n",
                        M, curN, K, n0, static_cast<unsigned>(hrc));
                fflush(stderr);
            }
            return false;
        }

        const auto *yp = static_cast<const uint16_t *>(py);
        for (size_t m = 0; m < M; ++m) {
            float *dstRow = outFp32 + m * N + n0;
            const uint16_t *srcRow = yp + m * curN;
            if (biasFp32 && biasLen > 0) {
                for (size_t r = 0; r < curN; ++r) {
                    dstRow[r] = fp16ToFp32(srcRow[r]) + biasFp32[(n0 + r) % biasLen];
                }
            } else {
                for (size_t r = 0; r < curN; ++r) {
                    dstRow[r] = fp16ToFp32(srcRow[r]);
                }
            }
        }
        if (outRanOnHtp) *outRanOnHtp = true;
    }
    return true;
}

static std::vector<size_t> computeStrides(const baldur::D &shape) {
    std::vector<size_t> st(shape.size(), 1U);
    for (size_t d = shape.size(); d-- > 1;) {
        st[d - 1] = st[d] * static_cast<size_t>(shape[d] > 0 ? shape[d] : 1);
    }
    return st;
}

/* ---- Execute lowered BaldurHtpGraph on Hexagon HTP v81 (or exact fallback) ---- */

/* Only accept chains of FP16 linear layers with contiguous 64-row
 * input and output matrices. Constants are packed once per procedure. */
static bool packSparsePlan(const baldur::BaldurHtpGraph &g, std::vector<uint8_t> &out) {
    if (g.inputs.size()!=1 || g.outputs.size()!=1 || g.steps.empty()) return false;
    BhSparse hdr = {};
    std::vector<BhRow> rows;
    auto words = [](const baldur::Tensor &a) -> size_t {
        if (a.cpad || a.type!=baldur::F16 || a.shape.empty()) return 0;
        size_t n=1;
        for (int d : a.shape) {
            if (d<=0 || n>BH_COLS*BH_BATCH/static_cast<size_t>(d)) return 0;
            n*=d;
        }
        return n;
    };
    auto contiguous = [&](const baldur::Tensor &a) {
        if (!words(a) || a.shape.back()%32) return false;
        if (a.strides.empty()) return true;
        if (a.strides.size()!=a.shape.size()) return false;
        int stride=1;
        for (size_t i=a.shape.size();i--;) {
            if (a.shape[i]>1 && a.strides[i]!=stride) return false;
            stride*=a.shape[i];
        }
        return true;
    };
    uint32_t last=g.inputs.front();
    if (!contiguous(g.tensors[last]) || !contiguous(g.tensors[g.outputs.front()])) return false;
    for (const auto &st : g.steps) {
        if (st.x.empty() || st.x[0]!=last || st.y.size()!=1) return false;
        const auto &a=g.tensors[last];
        last=st.y[0];
        const auto &b=g.tensors[last];
        const size_t na=words(a), nb=words(b);
        if (!na || !nb) return false;
        if (st.code==baldur::Reshape && na==nb) continue;
        if (st.code==baldur::Relu && hdr.layers && na==nb) {
            hdr.relu|=1U<<(hdr.layers-1);
            continue;
        }
        if (st.code!=baldur::Linear || st.x.size()<2 || st.x.size()>3 || hdr.layers>=BH_LAYERS)
            return false;
        const auto &w=g.tensors[st.x[1]];
        const unsigned k=a.shape.back(), n=b.shape.back();
        if (na!=BH_BATCH*k || nb!=BH_BATCH*n || (k%64) || (n%64) ||
            w.type!=baldur::F16 || w.cpad || w.lut.valid() || w.shape.size()!=2 ||
            w.shape[0]!=static_cast<int>(n) || w.shape[1]!=static_cast<int>(k) ||
            w.data.size()!=2*n*k || rows.size()+n>2048) return false;
        if (!hdr.layers) hdr.k=k;
        else if (hdr.n[hdr.layers-1]!=k) return false;
        hdr.n[hdr.layers++]=n;
        const auto *data=reinterpret_cast<const uint16_t *>(w.data.data());
        const uint16_t *bias=nullptr;
        if (st.x.size()==3) {
            const auto &bt=g.tensors[st.x[2]];
            if (bt.type!=baldur::F16 || bt.data.size()!=2*n) return false;
            bias=reinterpret_cast<const uint16_t *>(bt.data.data());
        }
        for (unsigned index=0;index<n;++index) {
            const unsigned j=bh_channel(index);
            BhRow row={};
            if (bias) row.bias=fp16ToFp32(bias[j]);
            for (unsigned c=0;c<k;++c) {
                const uint16_t h=data[j*k+c];
                if (!(h&0x7fffU)) continue;
                if (row.count==BH_DEGREE || (h&0x7c00U)==0x7c00U) return false;
                row.pairs[row.count++]={static_cast<uint16_t>(bh_channel(c)),h};
            }
            rows.push_back(row);
        }
    }
    if (last!=g.outputs.front() || !hdr.layers) return false;
    out.resize(sizeof(hdr)+rows.size()*sizeof(BhRow));
    memcpy(out.data(), &hdr, sizeof(hdr));
    memcpy(out.data()+sizeof(hdr),rows.data(),rows.size()*sizeof(BhRow));
    return true;
}

bool executeProcedure(const Procedure &model,
                          const std::vector<uint32_t> &inSurfaces,
                          const std::vector<uint32_t> &outSurfaces,
                          bool *outRanOnHtp = nullptr) {
    if (outRanOnHtp) *outRanOnHtp = false;
    const auto &g = model.graph;
    if (inSurfaces.size() < g.inputs.size() || outSurfaces.size() < g.outputs.size()) {
        return false;
    }

    auto &backend=gState.htp;
    if (backend.ensureLive() && (backend.features & BH_FEATURE_SPARSE)) {
        if (!model.triedSparse) {
            model.triedSparse=true;
            packSparsePlan(g,model.sparse);
        }
        if (!model.sparse.empty()) {
            BhSparse hdr;
            memcpy(&hdr,model.sparse.data(),sizeof(hdr));
            const size_t nx=BH_LINE*hdr.k, ny=BH_LINE*hdr.n[hdr.layers-1];
            if (auto *s=gActiveReq.session; s && (s->inputBytes!=nx || s->outputBytes!=ny))
                return false;
            model.input.resize(nx);
            auto transfer=[&](uint32_t sid, uint32_t op, void *ptr, size_t bytes) {
                uint64_t args[6]={gActiveReq.reqId,gActiveReq.slotIdx,sid,op,0,bytes}, total=0;
                uint32_t count=1;
                bool read=op==BAN_SURF_READ;
                size_t reply=bytes;
                auto kr=IOConnectCallMethod(gActiveReq.conn,BAN_DAEMON_SURFACE_IO,
                    args,6U,read?nullptr:ptr,read?0:bytes,&total,&count,
                    read?ptr:nullptr,read?&reply:nullptr);
                return kr==KERN_SUCCESS && (!read || reply==bytes);
            };
            auto *packet=gActiveReq.packet;
            const bool direct=packet && packet->inputSid==inSurfaces[0] &&
                packet->inputSize>=nx && ny<=BAN_PAYLOAD_CAP;
            if (gActiveReq.session && !direct) return false;
            if (direct || transfer(inSurfaces[0],BAN_SURF_READ,model.input.data(),nx)) {
                uint64_t begin=clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
                const void *result=backend.runSparse(model.sparse,direct?packet->input:model.input.data(),nx,ny);
                backend.sparseNs+=clock_gettime_nsec_np(CLOCK_UPTIME_RAW)-begin;
                if (result && direct) {
                    ++backend.directReplies;
                    memcpy(packet->output[0],result,ny);
                    packet->outputSid[0]=outSurfaces[0];
                    packet->outputSize[0]=ny;
                    packet->outputCount=1;
                }
                if (result && (direct || transfer(outSurfaces[0],BAN_SURF_WRITE,const_cast<void *>(result),ny))) {
                    if (outRanOnHtp) *outRanOnHtp=true;
                    if (gVerbose) fprintf(stderr,"baldur-aned: sparse replies=%llu bursts=%llu\n",
                        (unsigned long long)backend.replies,(unsigned long long)backend.bursts);
                    return true;
                }
            }
        }
    }
    backend.finishBurst();
    if (gActiveReq.session) return false;

    /* Decode inputs and small constants into FP32 tensor table; keep large FP16/LUT4
     * weight matrices compact and stream directly into zero-copy HTP DMA buffers! */
    std::vector<std::vector<float>> vals(g.tensors.size());
    auto elemCount = [](const baldur::Tensor &t) -> size_t {
        size_t n = 1;
        for (int32_t d : t.shape) n *= (d > 0 ? static_cast<size_t>(d) : 1U);
        return n;
    };
    auto stridedSpan = [&](const baldur::Tensor &t, uint32_t sid, baldur::D &strides) -> size_t {
        const size_t n = elemCount(t);
        strides = t.strides;
        /* A plain main_ane tensor may be a byte view with 64-byte rows.
         * Prefer explicit MIL strides. Infer padding only from the exact
         * size of this view, never from the size of its shared allocation. */
        const size_t rank = t.shape.size();
        if (strides.empty() && rank >= 2 && t.shape.back() > 0 && gActiveReq.reqId) {
            const size_t eb = baldur::baldur_mil_element_bytes(t.type);
            const size_t width = static_cast<size_t>(t.shape.back());
            const size_t rows = n / width;
            const size_t pitch = (width * eb + 63U) & ~size_t(63U);
            if (eb && rows > 1 && pitch > width * eb && rows <= INT32_MAX / pitch) {
                uint64_t q[6] = { gActiveReq.reqId, gActiveReq.slotIdx, sid, BAN_SURF_QUERY, 0, 0 };
                uint64_t bytes = 0;
                uint32_t count = 1;
                if (IOConnectCallScalarMethod(gActiveReq.conn, BAN_DAEMON_SURFACE_IO, q, 6U, &bytes, &count)
                        == KERN_SUCCESS && bytes == rows * pitch) {
                    strides.resize(rank, 1);
                    size_t step = pitch / eb;
                    for (size_t d = rank - 1; d-- > 0;) {
                        strides[d] = static_cast<int32_t>(step);
                        step *= t.shape[d] > 0 ? static_cast<size_t>(t.shape[d]) : 1U;
                    }
                }
            }
        }
        if (strides.size() != rank || !rank) return n;
        size_t maxIdx = 0;
        for (size_t d = 0; d < t.shape.size(); ++d) {
            if (t.shape[d] > 1 && strides[d] > 0) {
                maxIdx += static_cast<size_t>(t.shape[d] - 1) * static_cast<size_t>(strides[d]);
            }
        }
        return (maxIdx + 1 > n) ? (maxIdx + 1) : n;
    };
    auto stridedOffset = [](size_t flat, const baldur::D &shape, const baldur::D &strides) -> size_t {
        if (strides.size() != shape.size() || shape.empty()) return flat;
        size_t off = 0;
        size_t rem = flat;
        for (size_t d = shape.size(); d-- > 0;) {
            const size_t dim = shape[d] > 0 ? static_cast<size_t>(shape[d]) : 1U;
            const size_t idx = rem % dim;
            rem /= dim;
            const size_t st = strides[d] > 0 ? static_cast<size_t>(strides[d]) : 1U;
            off += idx * st;
        }
        return off;
    };

    auto ensureFloatConst = [&](uint32_t tid) -> const std::vector<float> & {
        if (!vals[tid].empty()) return vals[tid];
        const auto &t = g.tensors[tid];
        const size_t n = elemCount(t);
        if (!t.data.empty()) {
            vals[tid].resize(n, 0.0f);
            if (t.type == baldur::F16 && t.data.size() >= n * 2) {
                const auto *p = reinterpret_cast<const uint16_t *>(t.data.data());
                for (size_t i = 0; i < n; ++i) vals[tid][i] = fp16ToFp32(p[i]);
            } else if (t.type == baldur::F32 && t.data.size() >= n * 4) {
                memcpy(vals[tid].data(), t.data.data(), n * 4);
            } else if (t.type == baldur::I32 && t.data.size() >= n * 4) {
                const auto *p = reinterpret_cast<const int32_t *>(t.data.data());
                for (size_t i = 0; i < n; ++i) vals[tid][i] = static_cast<float>(p[i]);
            }
        } else if (t.lut.valid() && t.shape.size() >= 2) {
            const size_t N = static_cast<size_t>(t.shape[0]);
            const size_t K = n / (N ? N : 1U);
            std::vector<uint16_t> tmp(n, 0);
            if (dequantizeLutRowsToFp16(t, N, K, 0, N, tmp.data())) {
                vals[tid].resize(n, 0.0f);
                for (size_t i = 0; i < n; ++i) vals[tid][i] = fp16ToFp32(tmp[i]);
            }
        }
        return vals[tid];
    };

    /* E5RT passes the shared KV state to each layer. If every consumer
     * takes a contiguous range of whole leading slices, read only those
     * ranges when consumed. Keep a normal materialized input otherwise. */
    std::vector<uint32_t> slicedInputs(g.tensors.size());
    for (size_t i = 0; i < g.inputs.size(); ++i) {
        const uint32_t tid = g.inputs[i];
        const auto &t = g.tensors[tid];
        const size_t n = elemCount(t);
        baldur::D strides;
        const size_t span = stridedSpan(t, inSurfaces[i], strides);
        const size_t eb = baldur::baldur_mil_element_bytes(t.type);
        if (t.type == baldur::F16 && strides.empty() && t.shape.size() > 1 &&
            n >= (1U << 20) && std::find(g.outputs.begin(), g.outputs.end(), tid) == g.outputs.end()) {
            bool sliceOnly = true;
            const size_t rank = t.shape.size();
            for (const auto &st : g.steps) {
                if (std::find(st.x.begin(), st.x.end(), tid) == st.x.end()) continue;
                if (st.code != baldur::SliceIndex || st.x[0] != tid || st.y.size() != 1 ||
                    st.a.size() < 3 * rank || st.a[0] < 0) { sliceOnly = false; break; }
                const auto &shape = g.tensors[st.y[0]].shape;
                if (shape.size() != rank || st.a[0] + shape[0] > t.shape[0]) { sliceOnly = false; break; }
                for (size_t d = 0; d < rank; ++d) {
                    if (st.a[2 * rank + d] != 1 || (d && (shape[d] != t.shape[d] || st.a[d])))
                        sliceOnly = false;
                }
            }
            if (sliceOnly) {
                slicedInputs[tid] = inSurfaces[i];
                continue;
            }
        }
        std::vector<uint8_t> raw;
        if (!readIOSurfaceBytes(inSurfaces[i], span * eb, raw, 0, true) || raw.size() < span * eb) {
            return false;
        }
        vals[tid].resize(n, 0.0f);
        if (t.type == baldur::F16) {
            const auto *p = reinterpret_cast<const uint16_t *>(raw.data());
            for (size_t k = 0; k < n; ++k) {
                vals[tid][k] = fp16ToFp32(p[stridedOffset(k, t.shape, strides)]);
            }
        } else if (t.type == baldur::F32) {
            const auto *p = reinterpret_cast<const float *>(raw.data());
            for (size_t k = 0; k < n; ++k) {
                vals[tid][k] = p[stridedOffset(k, t.shape, strides)];
            }
        } else if (t.type == baldur::I32) {
            const auto *p = reinterpret_cast<const int32_t *>(raw.data());
            for (size_t k = 0; k < n; ++k) {
                vals[tid][k] = static_cast<float>(p[stridedOffset(k, t.shape, strides)]);
            }
        } else if (t.type == baldur::B1 || t.type == baldur::U8) {
            const uint8_t *p = raw.data();
            for (size_t k = 0; k < n; ++k) {
                vals[tid][k] = static_cast<float>(p[stridedOffset(k, t.shape, strides)]);
            }
        }
    }

    /* Execute lowered BHG1 steps, dispatching Conv1x1/Linear/Matmul/Activations/Eltwise on Hexagon HTP v81 */
    /* A dense linear chain can keep all intermediates on the DSP.
     * Only claim a whole graph when every edge is accounted for. */
    auto linearPlan = [&]() -> bool {
        if (!gState.htp.live || !(gState.htp.features & BH_FEATURE_FUSED_MM) ||
            g.inputs.size() != 1 || g.outputs.size() != 1 || g.steps.size() < 2)
            return false;
        uint32_t last = g.inputs[0];
        std::vector<Op> ops;
        std::vector<uint8_t> wb;
        size_t ny = 0;
        auto padded = [](size_t n) { return (n + 127U) & ~size_t(127U); };
        for (const auto &st : g.steps) {
            if (st.x.empty() || st.x[0] != last || st.y.size() != 1) return false;
            const auto &a = g.tensors[last];
            last = st.y[0];
            const auto &b = g.tensors[last];
            if (a.type != baldur::F16 || b.type != baldur::F16 || a.cpad || b.cpad) return false;
            if (st.code == baldur::Reshape && elemCount(a) == elemCount(b)) continue;
            if (st.code == baldur::Relu && !ops.empty() && elemCount(a) == elemCount(b)) {
                ops.back().r |= BH_RELU;
                continue;
            }
            if (st.code != baldur::Linear || st.x.size() < 2 || st.x.size() > 3 ||
                ops.size() >= 64 || a.shape.empty() || a.shape.back() <= 0) return false;
            const auto &w = g.tensors[st.x[1]];
            const size_t k = a.shape.back(), m = elemCount(a) / k;
            if (w.shape.size() != 2 || w.shape[0] <= 0 || w.shape[1] != a.shape.back() ||
                w.type != baldur::F16 || w.cpad || k > 8192 || !m || m > 65536) return false;
            const size_t n = w.shape[0];
            if (n > 65536 || w.data.size() != 2*n*k || elemCount(b) != m*n ||
                ny + padded(2*m*n) > (48U << 20) ||
                wb.size() + padded(2*n*(k+1)) > (48U << 20)) return false;
            Op op = {};
            op.op = ::FUSED_MM;
            op.m = m; op.n = n; op.k = k;
            op.x = ops.empty() ? 0 : (0x80000000U | ops.back().y);
            op.w = wb.size(); op.y = ny;
            wb.insert(wb.end(), w.data.begin(), w.data.end());
            if (st.x.size() == 3) {
                const auto &bias = g.tensors[st.x[2]];
                if (bias.type != baldur::F16 || bias.data.size() != 2*n) return false;
                wb.insert(wb.end(), bias.data.begin(), bias.data.end());
                op.r |= BH_BIAS;
            }
            wb.resize(padded(wb.size()));
            ny += padded(2*m*n);
            ops.push_back(op);
        }
        if (last != g.outputs[0] || ops.empty()) return false;
        const auto &input = vals[g.inputs[0]];
        if (input.size() != elemCount(g.tensors[g.inputs[0]])) return false;
        std::vector<uint16_t> x(padded(input.size()*2)/2), y(ny/2);
        for (size_t i = 0; i < input.size(); ++i) x[i] = fp32ToFp16(input[i]);
        const int rc = gState.htp.execOps(ops, reinterpret_cast<const uint8_t *>(x.data()),
            x.size()*2, wb.data(), wb.size(), reinterpret_cast<uint8_t *>(y.data()), ny);
        if (gVerbose) fprintf(stderr, "baldur-aned: fused linear steps=%zu ops=%zu rpc=1 rc=%d\n",
                              g.steps.size(), ops.size(), rc);
        if (rc) return false;
        auto &dst = vals[last];
        dst.resize(elemCount(g.tensors[last]));
        const uint16_t *p = y.data() + ops.back().y/2;
        for (size_t i = 0; i < dst.size(); ++i) dst[i] = fp16ToFp32(p[i]);
        return true;
    };
    bool ranOnHtp = linearPlan();
    const bool fused = ranOnHtp;
    if (!fused) {
        for (size_t tid = 0; tid < g.tensors.size(); ++tid) {
            const auto &t = g.tensors[tid];
            if (!t.data.empty() && !t.lut.valid() && elemCount(t) <= 65536U)
                (void)ensureFloatConst(static_cast<uint32_t>(tid));
        }
    }
    /* A grouped-query KV slice is read once. Fold single-use reshapes
     * and a head repeat into the right operand offsets of batched MM. */
    struct KvView {
        std::vector<uint8_t> raw;
        size_t repeat = 1;
        bool folded = false;
    };
    std::vector<KvView> kv(g.tensors.size());
    auto deferKv = [&](uint32_t first, std::vector<uint8_t> &raw) {
        const auto &dims = g.tensors[first].shape;
        if (dims.size() != 4 || dims[0] != 1 || dims[1] <= 0 || dims[2] <= 0 || dims[3] <= 0)
            return false;
        uint32_t cur = first;
        std::vector<uint32_t> views;
        int repeat = 1;
        for (;;) {
            const baldur::Step *use = nullptr;
            if (std::find(g.outputs.begin(), g.outputs.end(), cur) != g.outputs.end()) return false;
            for (const auto &s : g.steps) {
                for (auto id : s.x) if (id == cur) {
                    if (use) return false;
                    use = &s;
                }
            }
            if (!use || use->y.size() != 1) return false;
            const auto &a = g.tensors[cur];
            const auto &b = g.tensors[use->y[0]];
            if (a.type != baldur::F16 || a.cpad) return false;
            if (use->code == baldur::Matmul && use->x.size() == 2 && use->x[1] == cur) {
                if (repeat <= 1 || a.shape != baldur::D{1, dims[1]*repeat, dims[2], dims[3]} ||
                    b.shape.size() != 4 || b.shape[0] != 1 || b.shape[1] != a.shape[1]) return false;
                for (auto id : views) kv[id].folded = true;
                kv[cur].repeat = repeat;
                kv[cur].raw = std::move(raw);
                return true;
            }
            if (use->code == baldur::Tile && repeat == 1 && b.shape.size() == 4 &&
                a.shape == baldur::D{dims[1], 1, dims[2], dims[3]} &&
                b.shape[0] == dims[1] && b.shape[2] == dims[2] && b.shape[3] == dims[3] &&
                b.shape[1] > 1 && b.shape[1] <= 64 / dims[1]) {
                repeat = b.shape[1];
            } else if (use->code != baldur::Reshape || elemCount(a) != elemCount(b)) return false;
            cur = use->y[0];
            views.push_back(cur);
            if (views.size() > g.steps.size()) return false;
        }
    };
    double byOp[64] = {};
    double stamp = gVerbose ? HtpBackend::nowSec() : 0;
    unsigned previous = 63;
    for (const auto &st : g.steps) {
        if (fused) break;
        if (gVerbose) {
            double now = HtpBackend::nowSec();
            byOp[previous] += now - stamp;
            stamp = now;
            previous = std::min<unsigned>(63, st.code);
        }
        if (st.y.empty()) continue;
        const uint32_t yid = st.y[0];
        const size_t yn = elemCount(g.tensors[yid]);
        if (kv[yid].folded) continue;
        if (st.code != baldur::SliceIndex || st.x.empty() || !slicedInputs[st.x[0]])
            vals[yid].assign(yn, 0.0f);

        if (st.code == baldur::Conv && st.x.size() >= 2 && st.a.size() >= 10) {
            const auto &tx = g.tensors[st.x[0]];
            const auto &tw = g.tensors[st.x[1]];
            const auto &xv = ensureFloatConst(st.x[0]);
            const float *biasPtr = (st.x.size() >= 3) ? ensureFloatConst(st.x[2]).data() : nullptr;
            const size_t biasLen = (st.x.size() >= 3) ? vals[st.x[2]].size() : 0U;
            const size_t B = static_cast<size_t>(tx.shape[0]);
            const size_t Cin = static_cast<size_t>(tx.shape[1]);
            const size_t H = static_cast<size_t>(tx.shape[2]);
            const size_t W = static_cast<size_t>(tx.shape[3]);
            const size_t Cout = static_cast<size_t>(tw.shape[0]);
            const size_t kH = static_cast<size_t>(tw.shape[2]);
            const size_t kW = static_cast<size_t>(tw.shape[3]);
            const bool is1x1Unit = (st.a[0] == 1 && kH == 1 && kW == 1 &&
                                    st.a[1] == 1 && st.a[2] == 1 &&
                                    st.a[6] == 0 && st.a[7] == 0 && st.a[8] == 0 && st.a[9] == 0);
            if (is1x1Unit) {
                const size_t S = H * W;
                const size_t M = B * S;
                std::vector<uint16_t> xFp16(M * Cin, 0);
                if (S == 1U) {
                    for (size_t i = 0; i < M * Cin && i < xv.size(); ++i) xFp16[i] = fp32ToFp16(xv[i]);
                } else {
                    for (size_t b = 0; b < B; ++b)
                        for (size_t c = 0; c < Cin; ++c)
                            for (size_t s = 0; s < S; ++s)
                                xFp16[(b * S + s) * Cin + c] = fp32ToFp16(xv[(b * Cin + c) * S + s]);
                }
                std::vector<float> tmpOut;
                float *dstBuf = (S == 1U) ? vals[yid].data() : (tmpOut.assign(M * Cout, 0.0f), tmpOut.data());
                bool ok = runHtpGemmTiled(xFp16.data(), tw, vals[st.x[1]], true,
                                          M, Cout, Cin, dstBuf, biasPtr, biasLen, &ranOnHtp);
                if (!ok) {
                    const auto &wv = ensureFloatConst(st.x[1]);
                    for (size_t m = 0; m < M; ++m) {
                        for (size_t n = 0; n < Cout; ++n) {
                            float acc = 0.0f;
                            for (size_t k = 0; k < Cin; ++k) {
                                acc += fp16ToFp32(xFp16[m * Cin + k]) * wv[n * Cin + k];
                            }
                            if (biasPtr && biasLen) acc += biasPtr[n % biasLen];
                            dstBuf[m * Cout + n] = acc;
                        }
                    }
                }
                if (S > 1U) {
                    for (size_t b = 0; b < B; ++b)
                        for (size_t c = 0; c < Cout; ++c)
                            for (size_t s = 0; s < S; ++s)
                                vals[yid][(b * Cout + c) * S + s] = tmpOut[(b * S + s) * Cout + c];
                }
            } else {
                const auto &wv = ensureFloatConst(st.x[1]);
                const auto &ty = g.tensors[yid];
                const size_t oH = static_cast<size_t>(ty.shape[2]);
                const size_t oW = static_cast<size_t>(ty.shape[3]);
                const size_t groups = static_cast<size_t>(st.a[0]);
                const size_t sH = static_cast<size_t>(st.a[1]), sW = static_cast<size_t>(st.a[2]);
                const size_t dH = static_cast<size_t>(st.a[3]), dW = static_cast<size_t>(st.a[4]);
                const int pT = st.a[6], pL = st.a[8];
                const size_t cinPerG = Cin / groups, coutPerG = Cout / groups;
                for (size_t b = 0; b < B; ++b)
                    for (size_t oc = 0; oc < Cout; ++oc) {
                        const size_t gIdx = oc / coutPerG;
                        for (size_t oh = 0; oh < oH; ++oh)
                            for (size_t ow = 0; ow < oW; ++ow) {
                                float acc = (biasPtr && biasLen) ? biasPtr[oc % biasLen] : 0.0f;
                                for (size_t ic = 0; ic < cinPerG; ++ic)
                                    for (size_t kh = 0; kh < kH; ++kh)
                                        for (size_t kw = 0; kw < kW; ++kw) {
                                            const int ih = static_cast<int>(oh * sH + kh * dH) - pT;
                                            const int iw = static_cast<int>(ow * sW + kw * dW) - pL;
                                            if (ih >= 0 && ih < static_cast<int>(H) && iw >= 0 && iw < static_cast<int>(W)) {
                                                const size_t xIdx = ((b * Cin + gIdx * cinPerG + ic) * H + ih) * W + iw;
                                                const size_t wIdx = ((oc * cinPerG + ic) * kH + kh) * kW + kw;
                                                acc += xv[xIdx] * wv[wIdx];
                                            }
                                        }
                                vals[yid][((b * Cout + oc) * oH + oh) * oW + ow] = acc;
                            }
                    }
            }
        } else if (st.code == baldur::Linear && st.x.size() >= 2) {
            const auto &tx = g.tensors[st.x[0]];
            const auto &tw = g.tensors[st.x[1]];
            const auto &xv = ensureFloatConst(st.x[0]);
            const float *biasPtr = (st.x.size() >= 3) ? ensureFloatConst(st.x[2]).data() : nullptr;
            const size_t biasLen = (st.x.size() >= 3) ? vals[st.x[2]].size() : 0U;
            const size_t K = tx.shape.empty() ? 1U : static_cast<size_t>(tx.shape.back());
            const size_t M = elemCount(tx) / K;
            const size_t N = elemCount(tw) / K;
            std::vector<uint16_t> xFp16(M * K, 0);
            for (size_t i = 0; i < M * K && i < xv.size(); ++i) xFp16[i] = fp32ToFp16(xv[i]);
            bool ok = runHtpGemmTiled(xFp16.data(), tw, vals[st.x[1]], true,
                                      M, N, K, vals[yid].data(), biasPtr, biasLen, &ranOnHtp);
            if (!ok) {
                const auto &wv = ensureFloatConst(st.x[1]);
                for (size_t m = 0; m < M; ++m) {
                    for (size_t n = 0; n < N; ++n) {
                        float acc = 0.0f;
                        for (size_t k = 0; k < K; ++k) acc += xv[m * K + k] * wv[n * K + k];
                        if (biasPtr && biasLen) acc += biasPtr[n % biasLen];
                        if (m * N + n < yn) vals[yid][m * N + n] = acc;
                    }
                }
            }
        } else if (st.code == baldur::Matmul && st.x.size() >= 2) {
            const auto &ta = g.tensors[st.x[0]];
            const auto &tb = g.tensors[st.x[1]];
            const auto &ty = g.tensors[yid];
            const auto &av = ensureFloatConst(st.x[0]);
            const auto &view = kv[st.x[1]];
            const auto &bv = view.raw.empty() ? ensureFloatConst(st.x[1]) : vals[st.x[1]];
            const auto *fp = view.raw.empty() ? nullptr : reinterpret_cast<const uint16_t *>(view.raw.data());
            const bool txA = (st.a.size() >= 1 && st.a[0] != 0);
            const bool txB = (st.a.size() >= 2 && st.a[1] != 0);
            const size_t ra = ta.shape.size(), rb = tb.shape.size(), ry = ty.shape.size();
            const size_t aRows = static_cast<size_t>(ta.shape[ra - 2]);
            const size_t aCols = static_cast<size_t>(ta.shape[ra - 1]);
            const size_t bRows = static_cast<size_t>(tb.shape[rb - 2]);
            const size_t bCols = static_cast<size_t>(tb.shape[rb - 1]);
            const size_t M = txA ? aCols : aRows;
            const size_t K = txA ? aRows : aCols;
            const size_t N = txB ? bRows : bCols;
            const size_t batchRank = ry - 2U;
            size_t totalBatches = 1U;
            for (size_t d = 0; d < batchRank; ++d) totalBatches *= static_cast<size_t>(ty.shape[d]);
            const size_t aMatSz = aRows * aCols;
            const size_t bMatSz = bRows * bCols;
            const size_t yMatSz = M * N;

            auto batchOffset = [&](size_t bIdx, const baldur::D &sh) -> size_t {
                const size_t br = sh.size() - 2U;
                size_t rem = bIdx;
                size_t off = 0, stride = 1;
                for (size_t d = batchRank; d-- > 0;) {
                    const size_t yDim = static_cast<size_t>(ty.shape[d]);
                    const size_t coord = rem % yDim;
                    rem /= yDim;
                    const int sIdx = static_cast<int>(br) - static_cast<int>(batchRank - d);
                    if (sIdx >= 0) {
                        const size_t sDim = static_cast<size_t>(sh[static_cast<size_t>(sIdx)]);
                        off += (sDim == 1U ? 0U : coord) * stride;
                        stride *= sDim;
                    }
                }
                return off;
            };

            /* Batch up to 64 heads into a single FastRPC execOps call on Hexagon HTP v81! */
            bool batchedOnHtp = false;
            if (gState.htp.live && totalBatches >= 1U && totalBatches <= 64U &&
                M <= 65536U && N <= 65536U && K <= 8192U) {
                const size_t xSlot = ((M * K * 2U + 127U) & ~size_t(127U));
                const size_t wSlot = ((N * K * 2U + 127U) & ~size_t(127U));
                const size_t ySlot = ((M * N * 2U + 127U) & ~size_t(127U));
                const size_t xTot = totalBatches * xSlot;
                const size_t wTot = (totalBatches / view.repeat) * wSlot;
                const size_t yTot = totalBatches * ySlot;
                if (xTot <= 48U * 1024U * 1024U && wTot <= 48U * 1024U * 1024U && yTot <= 48U * 1024U * 1024U) {
                    std::vector<uint8_t> xb(xTot, 0), wb(wTot, 0), yb(yTot, 0);
                    std::vector<Op> ops(totalBatches);
                    for (size_t b = 0; b < totalBatches; ++b) {
                        const float *aPtr = av.data() + batchOffset(b, ta.shape) * aMatSz;
                        const size_t wi = b / view.repeat;
                        auto *xp = reinterpret_cast<uint16_t *>(xb.data() + b * xSlot);
                        auto *wp = reinterpret_cast<uint16_t *>(wb.data() + wi * wSlot);
                        if (!txA) {
                            for (size_t i = 0; i < M * K; ++i) xp[i] = fp32ToFp16(aPtr[i]);
                        } else {
                            for (size_t m = 0; m < M; ++m)
                                for (size_t k = 0; k < K; ++k) xp[m * K + k] = fp32ToFp16(aPtr[k * M + m]);
                        }
                        if (fp) {
                            if (b % view.repeat == 0) {
                                const auto *p = fp + wi * bMatSz;
                                if (txB) memcpy(wp, p, bMatSz * 2);
                                else for (size_t n = 0; n < N; ++n)
                                    for (size_t k = 0; k < K; ++k) wp[n * K + k] = p[k * N + n];
                            }
                        } else {
                            const float *p = bv.data() + batchOffset(b, tb.shape) * bMatSz;
                            if (txB) for (size_t i = 0; i < N*K; ++i) wp[i] = fp32ToFp16(p[i]);
                            else for (size_t n = 0; n < N; ++n)
                                for (size_t k = 0; k < K; ++k) wp[n * K + k] = fp32ToFp16(p[k * N + n]);
                        }
                        Op op = {};
                        op.op = ::MM;
                        op.x = static_cast<uint32_t>(b * xSlot);
                        op.w = static_cast<uint32_t>(wi * wSlot);
                        op.y = static_cast<uint32_t>(b * ySlot);
                        op.m = static_cast<uint32_t>(M);
                        op.n = static_cast<uint32_t>(N);
                        op.k = static_cast<uint32_t>(K);
                        ops[b] = op;
                    }
                    if (gState.htp.execOps(ops, xb.data(), xTot, wb.data(), wTot, yb.data(), yTot) == 0) {
                        for (size_t b = 0; b < totalBatches; ++b) {
                            const auto *yp = reinterpret_cast<const uint16_t *>(yb.data() + b * ySlot);
                            float *dst = vals[yid].data() + b * yMatSz;
                            for (size_t i = 0; i < yMatSz; ++i) dst[i] = fp16ToFp32(yp[i]);
                        }
                        batchedOnHtp = true;
                        ranOnHtp = true;
                    }
                }
            }
            if (!batchedOnHtp) {
                for (size_t b = 0; b < totalBatches; ++b) {
                    const float *aPtr = av.data() + batchOffset(b, ta.shape) * aMatSz;
                    const size_t off = (batchOffset(b, tb.shape) / view.repeat) * bMatSz;
                    float *dst = vals[yid].data() + b * yMatSz;
                    for (size_t m = 0; m < M; ++m)
                        for (size_t n = 0; n < N; ++n) {
                            float acc = 0.0f;
                            for (size_t k = 0; k < K; ++k) {
                                const float va = txA ? aPtr[k * M + m] : aPtr[m * K + k];
                                const size_t bi = off + (txB ? n * K + k : k * N + n);
                                const float vb = fp ? fp16ToFp32(fp[bi]) : bv[bi];
                                acc += va * vb;
                            }
                            dst[m * N + n] = acc;
                        }
                }
            }
        } else if ((st.code == baldur::LayerNorm || st.code == baldur::RMSNorm) && !st.x.empty()) {
            const auto &xv = ensureFloatConst(st.x[0]);
            const auto &tx = g.tensors[st.x[0]];
            const float eps = st.f.empty() ? 1e-5f : st.f[0];
            size_t normSz = 1U;
            for (int ax : st.a) normSz *= static_cast<size_t>(tx.shape[static_cast<size_t>(ax)]);
            const size_t outer = yn / (normSz ? normSz : 1U);
            const float *gamma = (st.x.size() >= 2) ? ensureFloatConst(st.x[1]).data() : nullptr;
            const float *beta  = (st.code == baldur::LayerNorm && st.x.size() >= 3) ? ensureFloatConst(st.x[2]).data() : nullptr;
            for (size_t o = 0; o < outer; ++o) {
                const float *src = xv.data() + o * normSz;
                float *dst = vals[yid].data() + o * normSz;
                float mean = 0.0f;
                if (st.code == baldur::LayerNorm) {
                    for (size_t i = 0; i < normSz; ++i) mean += src[i];
                    mean /= static_cast<float>(normSz);
                }
                float var = 0.0f;
                for (size_t i = 0; i < normSz; ++i) {
                    const float d = src[i] - mean;
                    var += d * d;
                }
                const float invStd = 1.0f / sqrtf(var / static_cast<float>(normSz) + eps);
                for (size_t i = 0; i < normSz; ++i) {
                    float v = (src[i] - mean) * invStd;
                    if (gamma) v *= gamma[i];
                    if (beta) v += beta[i];
                    dst[i] = v;
                }
            }
        } else if ((st.code == baldur::ReduceMean || st.code == baldur::ReduceSum || st.code == baldur::ReduceMax) &&
                   !st.x.empty() && st.a.size() >= 2) {
            const auto &tx = g.tensors[st.x[0]];
            const auto &xv = ensureFloatConst(st.x[0]);
            const size_t rank = tx.shape.size();
            std::vector<bool> red(rank, false);
            size_t redCount = 1U;
            for (size_t j = 1; j < st.a.size(); ++j) {
                const size_t ax = static_cast<size_t>(st.a[j]);
                if (ax < rank && !red[ax]) {
                    red[ax] = true;
                    redCount *= static_cast<size_t>(tx.shape[ax]);
                }
            }
            const auto xSt = computeStrides(tx.shape);
            std::vector<size_t> outDimToIn;
            baldur::D keptShape;
            for (size_t d = 0; d < rank; ++d) {
                if (!red[d]) {
                    outDimToIn.push_back(d);
                    keptShape.push_back(tx.shape[d]);
                }
            }
            const auto ySt = computeStrides(keptShape);
            if (st.code == baldur::ReduceMax) vals[yid].assign(yn, -INFINITY);
            const size_t xn = elemCount(tx);
            for (size_t flat = 0; flat < xn; ++flat) {
                size_t rem = flat;
                size_t yFlat = 0;
                size_t kd = 0;
                for (size_t d = 0; d < rank; ++d) {
                    const size_t c = rem / xSt[d];
                    rem %= xSt[d];
                    if (!red[d]) {
                        yFlat += c * ySt[kd++];
                    }
                }
                if (st.code == baldur::ReduceMax) {
                    if (xv[flat] > vals[yid][yFlat]) vals[yid][yFlat] = xv[flat];
                } else {
                    vals[yid][yFlat] += xv[flat];
                }
            }
            if (st.code == baldur::ReduceMean && redCount > 0) {
                const float inv = 1.0f / static_cast<float>(redCount);
                for (size_t i = 0; i < yn; ++i) vals[yid][i] *= inv;
            }
        } else if ((st.code == baldur::Relu || st.code == baldur::Silu || st.code == baldur::Gelu) && !st.x.empty()) {
            const auto &xv = ensureFloatConst(st.x[0]);
            bool stepOnHtp = false;
            if (gState.htp.live && yn >= 64 && xv.size() >= yn) {
                size_t k = (yn <= 512) ? yn : 256U;
                if (yn % k != 0) k = 64U;
                const size_t m = (yn + k - 1U) / k;
                const size_t padded = m * k;
                if (m <= 65536U && padded * 2U <= 48U * 1024U * 1024U) {
                    std::vector<uint8_t> xb(((padded * 2 + 127) & ~127U), 0);
                    std::vector<uint8_t> yb(((padded * 2 + 127) & ~127U), 0);
                    auto *xp = reinterpret_cast<uint16_t *>(xb.data());
                    for (size_t i = 0; i < yn; ++i) xp[i] = fp32ToFp16(xv[i]);
                    Op op = {};
                    op.op = (st.code == baldur::Relu) ? ::RELU
                          : (st.code == baldur::Silu) ? ::SILU : ::GELU;
                    op.m = static_cast<uint32_t>(m);
                    op.n = 1U;
                    op.k = static_cast<uint32_t>(k);
                    if (gState.htp.execOps({ op }, xb.data(), xb.size(), nullptr, 0, yb.data(), yb.size()) == 0) {
                        const auto *yp = reinterpret_cast<const uint16_t *>(yb.data());
                        for (size_t i = 0; i < yn; ++i) vals[yid][i] = fp16ToFp32(yp[i]);
                        stepOnHtp = true;
                        ranOnHtp = true;
                    }
                }
            }
            if (!stepOnHtp) {
                if (st.code == baldur::Relu) {
                    for (size_t i = 0; i < yn && i < xv.size(); ++i) vals[yid][i] = xv[i] > 0.0f ? xv[i] : 0.0f;
                } else if (st.code == baldur::Silu) {
                    for (size_t i = 0; i < yn && i < xv.size(); ++i) vals[yid][i] = xv[i] / (1.0f + expf(-xv[i]));
                } else {
                    for (size_t i = 0; i < yn && i < xv.size(); ++i)
                        vals[yid][i] = 0.5f * xv[i] * (1.0f + erff(xv[i] * 0.70710678f));
                }
            }
        } else if (st.code == baldur::Sigmoid && !st.x.empty()) {
            const auto &xv = ensureFloatConst(st.x[0]);
            for (size_t i = 0; i < yn && i < xv.size(); ++i) vals[yid][i] = 1.0f / (1.0f + expf(-xv[i]));
        } else if (st.code == baldur::Exp && !st.x.empty()) {
            const auto &xv = ensureFloatConst(st.x[0]);
            for (size_t i = 0; i < yn && i < xv.size(); ++i) vals[yid][i] = expf(xv[i]);
        } else if (st.code == baldur::Softmax && !st.x.empty()) {
            const auto &tx = g.tensors[st.x[0]];
            const auto &xv = ensureFloatConst(st.x[0]);
            const int ax = st.a.empty() ? (static_cast<int>(tx.shape.size()) - 1) : st.a[0];
            size_t inner = 1U;
            for (size_t d = static_cast<size_t>(ax) + 1U; d < tx.shape.size(); ++d)
                inner *= static_cast<size_t>(tx.shape[d]);
            const size_t dim = static_cast<size_t>(tx.shape[static_cast<size_t>(ax)]);
            const size_t outer = yn / (dim * inner);
            for (size_t o = 0; o < outer; ++o)
                for (size_t in = 0; in < inner; ++in) {
                    float mx = -INFINITY;
                    for (size_t k = 0; k < dim; ++k) {
                        const float v = xv[(o * dim + k) * inner + in];
                        if (v > mx) mx = v;
                    }
                    float sum = 0.0f;
                    for (size_t k = 0; k < dim; ++k) {
                        const float e = expf(xv[(o * dim + k) * inner + in] - mx);
                        vals[yid][(o * dim + k) * inner + in] = e;
                        sum += e;
                    }
                    const float inv = sum > 0.0f ? (1.0f / sum) : 0.0f;
                    for (size_t k = 0; k < dim; ++k)
                        vals[yid][(o * dim + k) * inner + in] *= inv;
                }
        } else if ((st.code == baldur::Add || st.code == baldur::Sub ||
                    st.code == baldur::Mul || st.code == baldur::RealDiv) && st.x.size() >= 2) {
            const auto &ta = g.tensors[st.x[0]];
            const auto &tb = g.tensors[st.x[1]];
            const auto &ty = g.tensors[yid];
            const auto &a = ensureFloatConst(st.x[0]);
            const auto &b = ensureFloatConst(st.x[1]);
            bool stepOnHtp = false;
            if (gState.htp.live && (st.code == baldur::Add || st.code == baldur::Mul) &&
                yn >= 64 && ta.shape == ty.shape && tb.shape == ty.shape &&
                a.size() == yn && b.size() == yn) {
                size_t k = (yn <= 512) ? yn : 256U;
                if (yn % k != 0) k = 64U;
                const size_t m = (yn + k - 1U) / k;
                const size_t padded = m * k;
                if (m <= 65536U && padded * 2U <= 48U * 1024U * 1024U) {
                    std::vector<uint8_t> xb(((padded * 2 + 127) & ~127U), 0);
                    std::vector<uint8_t> wb(((padded * 2 + 127) & ~127U), 0);
                    std::vector<uint8_t> yb(((padded * 2 + 127) & ~127U), 0);
                    auto *xp = reinterpret_cast<uint16_t *>(xb.data());
                    auto *wp = reinterpret_cast<uint16_t *>(wb.data());
                    for (size_t i = 0; i < yn; ++i) {
                        xp[i] = fp32ToFp16(a[i]);
                        wp[i] = fp32ToFp16(b[i]);
                    }
                    Op op = {};
                    op.op = (st.code == baldur::Add) ? ::ADD : ::MUL;
                    op.m = static_cast<uint32_t>(m);
                    op.n = 1U;
                    op.k = static_cast<uint32_t>(k);
                    if (gState.htp.execOps({ op }, xb.data(), xb.size(), wb.data(), wb.size(), yb.data(), yb.size()) == 0) {
                        const auto *yp = reinterpret_cast<const uint16_t *>(yb.data());
                        for (size_t i = 0; i < yn; ++i) vals[yid][i] = fp16ToFp32(yp[i]);
                        stepOnHtp = true;
                        ranOnHtp = true;
                    }
                }
            }
            if (!stepOnHtp && !a.empty() && !b.empty()) {
                if (ta.shape == ty.shape && tb.shape == ty.shape) {
                    for (size_t i = 0; i < yn; ++i) {
                        vals[yid][i] = (st.code == baldur::Add) ? (a[i] + b[i])
                                     : (st.code == baldur::Sub) ? (a[i] - b[i])
                                     : (st.code == baldur::Mul) ? (a[i] * b[i])
                                                                : (a[i] / b[i]);
                    }
                } else {
                    const size_t ry = ty.shape.size();
                    const auto ySt = computeStrides(ty.shape);
                    const auto aStRaw = computeStrides(ta.shape);
                    const auto bStRaw = computeStrides(tb.shape);
                    std::vector<size_t> aSt(ry, 0U), bSt(ry, 0U);
                    for (size_t d = 0; d < ry; ++d) {
                        const int ai = static_cast<int>(ta.shape.size()) - static_cast<int>(ry - d);
                        if (ai >= 0 && ta.shape[static_cast<size_t>(ai)] > 1) aSt[d] = aStRaw[static_cast<size_t>(ai)];
                        const int bi = static_cast<int>(tb.shape.size()) - static_cast<int>(ry - d);
                        if (bi >= 0 && tb.shape[static_cast<size_t>(bi)] > 1) bSt[d] = bStRaw[static_cast<size_t>(bi)];
                    }
                    for (size_t flat = 0; flat < yn; ++flat) {
                        size_t rem = flat, ao = 0, bo = 0;
                        for (size_t d = 0; d < ry; ++d) {
                            const size_t c = rem / ySt[d];
                            rem %= ySt[d];
                            ao += c * aSt[d];
                            bo += c * bSt[d];
                        }
                        const float av = a[ao];
                        const float bv = b[bo];
                        vals[yid][flat] = (st.code == baldur::Add) ? (av + bv)
                                        : (st.code == baldur::Sub) ? (av - bv)
                                        : (st.code == baldur::Mul) ? (av * bv)
                                                                   : (av / bv);
                    }
                }
            }
        } else if (st.code == baldur::Transpose && !st.x.empty()) {
            const auto &tx = g.tensors[st.x[0]];
            const auto &ty = g.tensors[yid];
            const auto &xv = ensureFloatConst(st.x[0]);
            const size_t r = tx.shape.size();
            const auto xSt = computeStrides(tx.shape);
            const auto ySt = computeStrides(ty.shape);
            for (size_t flat = 0; flat < yn; ++flat) {
                size_t rem = flat, xOff = 0;
                for (size_t d = 0; d < r; ++d) {
                    const size_t c = rem / ySt[d];
                    rem %= ySt[d];
                    xOff += c * xSt[static_cast<size_t>(st.a[d])];
                }
                vals[yid][flat] = xv[xOff];
            }
        } else if (st.code == baldur::Concat && !st.x.empty() && !st.a.empty()) {
            const auto &ty = g.tensors[yid];
            const size_t ax = static_cast<size_t>(st.a[0]);
            size_t outer = 1U, inner = 1U;
            for (size_t d = 0; d < ax; ++d) outer *= static_cast<size_t>(ty.shape[d]);
            for (size_t d = ax + 1U; d < ty.shape.size(); ++d) inner *= static_cast<size_t>(ty.shape[d]);
            const size_t yAx = static_cast<size_t>(ty.shape[ax]);
            size_t dstOffAx = 0U;
            for (uint32_t xid : st.x) {
                const auto &tx = g.tensors[xid];
                const auto &xv = ensureFloatConst(xid);
                const size_t xAx = static_cast<size_t>(tx.shape[ax]);
                for (size_t o = 0; o < outer; ++o) {
                    memcpy(vals[yid].data() + (o * yAx + dstOffAx) * inner,
                           xv.data() + o * xAx * inner,
                           xAx * inner * sizeof(float));
                }
                dstOffAx += xAx;
            }
        } else if ((st.code == baldur::SliceIndex || st.code == baldur::SliceSize) && !st.x.empty()) {
            const auto &tx = g.tensors[st.x[0]];
            const auto &ty = g.tensors[yid];
            if (uint32_t sid = slicedInputs[st.x[0]]) {
                const size_t begin = static_cast<size_t>(st.a[0]) * (elemCount(tx) / tx.shape[0]);
                std::vector<uint8_t> raw;
                if (!readIOSurfaceBytes(sid, yn * 2, raw, begin * 2, true) || raw.size() != yn * 2)
                    return false;
                if (deferKv(yid, raw)) continue;
                vals[yid].resize(yn);
                const auto *data = reinterpret_cast<const uint16_t *>(raw.data());
                for (size_t k = 0; k < yn; ++k) vals[yid][k] = fp16ToFp32(data[k]);
                continue;
            }
            const auto &xv = ensureFloatConst(st.x[0]);
            const size_t rx = tx.shape.size();
            const bool hasSq = (st.code == baldur::SliceIndex && st.a.size() == rx * 4U);
            const auto xSt = computeStrides(tx.shape);
            const auto ySt = computeStrides(ty.shape);
            for (size_t flat = 0; flat < yn; ++flat) {
                size_t rem = flat, xOff = 0, yd = 0;
                for (size_t d = 0; d < rx; ++d) {
                    const size_t beg = static_cast<size_t>(st.a[d]);
                    const size_t str = (st.code == baldur::SliceIndex) ? static_cast<size_t>(st.a[2 * rx + d]) : 1U;
                    const bool sq = hasSq && (st.a[3 * rx + d] != 0);
                    size_t coord = 0;
                    if (!sq) {
                        coord = rem / ySt[yd];
                        rem %= ySt[yd];
                        ++yd;
                    }
                    xOff += (beg + coord * str) * xSt[d];
                }
                vals[yid][flat] = xv[xOff];
            }
        } else if (st.code == baldur::Tile && !st.x.empty()) {
            const auto &tx = g.tensors[st.x[0]];
            const auto &ty = g.tensors[yid];
            const auto &xv = ensureFloatConst(st.x[0]);
            const size_t r = tx.shape.size();
            const auto xSt = computeStrides(tx.shape);
            const auto ySt = computeStrides(ty.shape);
            for (size_t flat = 0; flat < yn; ++flat) {
                size_t rem = flat, xOff = 0;
                for (size_t d = 0; d < r; ++d) {
                    const size_t c = rem / ySt[d];
                    rem %= ySt[d];
                    xOff += (c % static_cast<size_t>(tx.shape[d])) * xSt[d];
                }
                vals[yid][flat] = xv[xOff];
            }
        } else if ((st.code == baldur::Reshape || st.code == baldur::PackNHWC ||
                    st.code == baldur::UnpackNCHW || st.code == baldur::Cast) && !st.x.empty()) {
            const auto &xv = ensureFloatConst(st.x[0]);
            for (size_t i = 0; i < yn && i < xv.size(); ++i) vals[yid][i] = xv[i];
        }
    }
    if (outRanOnHtp) *outRanOnHtp = ranOnHtp;

    if (gVerbose) {
        byOp[previous] += HtpBackend::nowSec() - stamp;
        if (!fused && g.steps.size() > 10) {
            fprintf(stderr, "baldur-aned: kernel_us");
            for (unsigned i = 0; i < 64; ++i)
                if (byOp[i] > 0.0001) fprintf(stderr, " %u=%.0f", i, byOp[i] * 1e6);
            fputc('\n', stderr);
        }
        auto logIO = [&](const char *tag, const baldur::V &ids) {
            for (size_t i = 0; i < ids.size() && i < 4; ++i) {
                const auto &t = g.tensors[ids[i]];
                const auto &v = vals[ids[i]];
                fprintf(stderr, "baldur-aned:   %s[%zu] shape=[", tag, i);
                for (size_t d = 0; d < t.shape.size(); ++d) fprintf(stderr, "%s%d", d ? "," : "", t.shape[d]);
                fprintf(stderr, "] strides=[");
                for (size_t d = 0; d < t.strides.size(); ++d) fprintf(stderr, "%s%d", d ? "," : "", t.strides[d]);
                fprintf(stderr, "] v[0..3]=[%.4f,%.4f,%.4f,%.4f]\n",
                        v.size() > 0 ? v[0] : 0.0f, v.size() > 1 ? v[1] : 0.0f,
                        v.size() > 2 ? v[2] : 0.0f, v.size() > 3 ? v[3] : 0.0f);
            }
        };
        logIO("IN", g.inputs);
        logIO("OUT", g.outputs);
        fflush(stderr);
    }

    /* Write outputs back to IOSurfaces (respecting E5RT tensor_buffer strides when set) */
    /* E5RT can expose an entire vector as a width-one byte view.
     * Send only the scores and let the owner scatter into its own rows. */
    auto *packet=gActiveReq.packet;
    if (packet && !g.outputs.empty() && g.outputs.size()<=BAN_PAYLOAD_OUTPUTS &&
        outSurfaces.size()==g.outputs.size()) {
        bool eligible=true;
        for (size_t i=0;i<g.outputs.size();++i) {
            const auto tid=g.outputs[i];
            const auto &t=g.tensors[tid];
            size_t n=elemCount(t);
            if (t.type!=baldur::F16 || t.shape.size()<2 || t.shape.back()!=1 ||
                !t.strides.empty() || !n || n>BAN_PAYLOAD_CAP/2 || vals[tid].size()!=n || !outSurfaces[i]) {
                eligible=false;
                break;
            }
        }
        if (eligible) {
            for (size_t i=0;i<g.outputs.size();++i) {
                const auto &v=vals[g.outputs[i]];
                auto *dest=reinterpret_cast<uint16_t *>(packet->output[i]);
                for (size_t k=0;k<v.size();k++) dest[k]=fp32ToFp16(v[k]);
                packet->outputSid[i]=outSurfaces[i];
                packet->outputSize[i]=v.size()*2;
                packet->columns|=1U<<i;
            }
            packet->outputCount=g.outputs.size();
            if (outRanOnHtp) *outRanOnHtp=ranOnHtp;
            return true;
        }
    }
    for (size_t i = 0; i < g.outputs.size(); ++i) {
        const uint32_t tid = g.outputs[i];
        const auto &t = g.tensors[tid];
        const size_t n = elemCount(t);
        baldur::D strides;
        const size_t span = stridedSpan(t, outSurfaces[i], strides);
        if (t.type == baldur::F16) {
            std::vector<uint16_t> out16(span, 0);
            const auto count = std::min(n, vals[tid].size());
            size_t delta = strides.empty() ? 1 : 0;
            if (strides.size() == t.shape.size()) {
                for (size_t d = 0; d < strides.size(); ++d) {
                    if (t.shape[d] > 1 && static_cast<size_t>(t.shape[d]) == n && strides[d] > 0)
                        delta = static_cast<size_t>(strides[d]);
                }
            }
            if (delta) {
                for (size_t k = 0; k < count; ++k)
                    out16[k * delta] = fp32ToFp16(vals[tid][k]);
            } else {
                for (size_t k = 0; k < count; ++k)
                    out16[stridedOffset(k, t.shape, strides)] = fp32ToFp16(vals[tid][k]);
            }
            if (gVerbose && i == 0) {
                uint64_t qIn[6] = { gActiveReq.reqId, gActiveReq.slotIdx, outSurfaces[i], BAN_SURF_QUERY, 0, 0 };
                uint64_t tsz = 0; uint32_t oc = 1;
                (void)IOConnectCallScalarMethod(gActiveReq.conn, BAN_DAEMON_SURFACE_IO, qIn, 6U, &tsz, &oc);
                fprintf(stderr, "baldur-aned:   OUT[0] sid=%u writeBytes=%zu surfAllocSz=%llu\n",
                        outSurfaces[i], out16.size() * 2, static_cast<unsigned long long>(tsz));
                fflush(stderr);
            }
            if (!writeIOSurfaceBytes(outSurfaces[i], out16.data(), out16.size() * 2)) return false;
        } else if (t.type == baldur::I32) {
            std::vector<int32_t> out32(span, 0);
            for (size_t k = 0; k < n && k < vals[tid].size(); ++k) {
                out32[stridedOffset(k, t.shape, strides)] = static_cast<int32_t>(vals[tid][k]);
            }
            if (!writeIOSurfaceBytes(outSurfaces[i], out32.data(), out32.size() * 4)) return false;
        } else {
            std::vector<float> out32(span, 0.0f);
            for (size_t k = 0; k < n && k < vals[tid].size(); ++k) {
                out32[stridedOffset(k, t.shape, strides)] = vals[tid][k];
            }
            if (!writeIOSurfaceBytes(outSurfaces[i], out32.data(), out32.size() * 4)) return false;
        }
    }
    return true;
}

/* ---- Selector 0x10 Dictionary Request Handler ---- */

NSDictionary *makeErrorDict(int64_t code) {
    return @{
        @"success": @(0LL),
        @"modelAttributeLength": @(0ULL),
        @"errorCode": @(code),
        @"errorLength": @(0ULL),
        @"state": @(0ULL),
        @"programHandle": @(0ULL),
        @"intermediateBufferHandle": @(0ULL),
        @"queueDepth": @(0),
        @"hwExecutionTime": @(0ULL),
        @"performanceStatsLength": @(0ULL),
    };
}

NSDictionary *makeOkDict(uint64_t ph, uint64_t ih, uint64_t state, uint64_t attrLen, NSString *cacheId) {
    NSMutableDictionary *d = [NSMutableDictionary dictionaryWithDictionary:@{
        @"success": @(1LL),
        @"modelAttributeLength": @(attrLen),
        @"errorCode": @(0LL),
        @"errorLength": @(0ULL),
        @"state": @(state),
        @"programHandle": @(ph),
        @"intermediateBufferHandle": @(ih),
        @"queueDepth": @(16),
        @"hwExecutionTime": @(100ULL),
        @"performanceStatsLength": @(0ULL),
        @"string_id": @(ph),
    }];
    if (cacheId && cacheId.length > 0) {
        d[@"modelCacheURLIdentifier"] = cacheId;
    }
    return d;
}

NSDictionary *makeLiveTensorDesc(const baldur::Tensor &t, NSString *symName) {
    const uint64_t eb = baldur::baldur_mil_element_bytes(t.type) ?: 2ULL;
    NSString *typeStr = @"Float16";
    if (t.type == baldur::F32) typeStr = @"Float32";
    else if (t.type == baldur::I8) typeStr = @"Int8";
    else if (t.type == baldur::U8) typeStr = @"UInt8";

    uint64_t batches = 1, channels = 1, depth = 1, height = 1, width = 1;
    const size_t r = t.shape.size();
    if (r == 1) {
        width = static_cast<uint64_t>(t.shape[0]);
    } else if (r == 2) {
        height = static_cast<uint64_t>(t.shape[0]);
        width  = static_cast<uint64_t>(t.shape[1]);
    } else if (r == 3) {
        channels = static_cast<uint64_t>(t.shape[0]);
        height   = static_cast<uint64_t>(t.shape[1]);
        width    = static_cast<uint64_t>(t.shape[2]);
    } else if (r >= 4) {
        batches  = static_cast<uint64_t>(t.shape[0]);
        channels = static_cast<uint64_t>(t.shape[1]);
        height   = static_cast<uint64_t>(t.shape[r - 2]);
        width    = static_cast<uint64_t>(t.shape[r - 1]);
        for (size_t d = 2; d + 2 < r; ++d) depth *= static_cast<uint64_t>(t.shape[d]);
    }

    uint64_t rowStride = width * eb;
    uint64_t planeStride = height * rowStride;
    uint64_t depthStride = planeStride;
    uint64_t batchStride = channels * depth * planeStride;

    if (t.strides.size() == r) {
        if (r == 2 && t.strides[0] > 0) {
            rowStride   = static_cast<uint64_t>(t.strides[0]) * eb;
            planeStride = height * rowStride;
            depthStride = planeStride;
            batchStride = channels * depth * planeStride;
        } else if (r == 3 && t.strides[1] > 0 && t.strides[0] > 0) {
            rowStride   = static_cast<uint64_t>(t.strides[1]) * eb;
            planeStride = static_cast<uint64_t>(t.strides[0]) * eb;
            depthStride = planeStride;
            batchStride = channels * depth * planeStride;
        } else if (r >= 4 && t.strides[r - 2] > 0 && t.strides[1] > 0) {
            rowStride   = static_cast<uint64_t>(t.strides[r - 2]) * eb;
            planeStride = static_cast<uint64_t>(t.strides[r - 3]) * eb;
            depthStride = static_cast<uint64_t>(t.strides[1]) * eb;
            batchStride = (t.strides[0] > 0)
                ? (static_cast<uint64_t>(t.strides[0]) * eb)
                : (channels * depth * planeStride);
        }
    }

    return @{
        @"BatchStride": @(batchStride),
        @"Batches": @(batches),
        @"Channels": @(channels),
        @"Depth": @(depth),
        @"DepthStride": @(depthStride),
        @"Height": @(height),
        @"Interleave": @(1),
        @"Name": symName,
        @"PlaneCount": @(1),
        @"PlaneStride": @(planeStride),
        @"RowStride": @(rowStride),
        @"Symbol": symName,
        @"Type": typeStr,
        @"Width": @(width),
    };
}

bool executeCompiledModel(const CompiledModel &model, uint32_t index,
                          const std::vector<uint32_t> &inputs,
                          const std::vector<uint32_t> &outputs, bool *ran) {
    if (index >= model.procedures.size()) return false;
    const auto &p = model.procedures[index];
    auto select = [](const auto &all, const auto &indices) {
        std::vector<uint32_t> selected;
        const bool local = all.size() == indices.size() &&
                           std::find(all.begin(), all.end(), 0U) == all.end();
        for (size_t i = 0; i < indices.size(); ++i) {
            size_t j = local ? i : indices[i];
            if (j >= all.size() || !all[j]) return std::vector<uint32_t>{};
            selected.push_back(all[j]);
        }
        return selected;
    };
    if (gVerbose && model.procedures.size() > 1)
        fprintf(stderr, "baldur-aned: procedure=%u %s inputs=%zu outputs=%zu\n",
                index, p.mil.funcName.c_str(), p.inputs.size(), p.outputs.size());
    return executeProcedure(p, select(inputs, p.inputs), select(outputs, p.outputs), ran);
}

uint64_t writeCompiledModelAttributes(const CompiledModel &cm, uint32_t attrSid, uint64_t fallbackLen) {
    if (!attrSid) return fallbackLen;

    NSMutableArray *inSyms = [NSMutableArray array];
    NSMutableArray *outSyms = [NSMutableArray array];
    NSMutableArray *inAlign = [NSMutableArray array];
    NSMutableArray *outAlign = [NSMutableArray array];
    NSMutableArray *procs = [NSMutableArray array];
    NSMutableArray *networks = [NSMutableArray array];
    NSMutableDictionary *ids = [NSMutableDictionary dictionary];
    for (const auto &s : cm.inputSymbols) {
        [inSyms addObject:[NSString stringWithUTF8String:s.c_str()]];
        [inAlign addObject:@0];
    }
    for (const auto &s : cm.outputSymbols) {
        [outSyms addObject:[NSString stringWithUTF8String:s.c_str()]];
        [outAlign addObject:@0];
    }
    for (size_t i = 0; i < cm.procedures.size(); ++i) {
        const auto &p = cm.procedures[i];
        NSString *name = [NSString stringWithUTF8String:p.mil.funcName.c_str()];
        NSMutableArray *ins = [NSMutableArray array], *outs = [NSMutableArray array];
        NSMutableArray *liveIn = [NSMutableArray array], *liveOut = [NSMutableArray array];
        for (size_t j = 0; j < p.inputs.size(); ++j) {
            [ins addObject:@(p.inputs[j])];
            [liveIn addObject:makeLiveTensorDesc(p.graph.tensors[p.graph.inputs[j]], inSyms[p.inputs[j]])];
        }
        for (size_t j = 0; j < p.outputs.size(); ++j) {
            [outs addObject:@(p.outputs[j])];
            [liveOut addObject:makeLiveTensorDesc(p.graph.tensors[p.graph.outputs[j]], outSyms[p.outputs[j]])];
        }
        ids[name] = @(i);
        [procs addObject:@{@"ANEFModelInputSymbolIndexArray": ins,
                           @"ANEFModelOutputSymbolIndexArray": outs,
                           @"ANEFModelProcedureID": @(i)}];
        [networks addObject:@{@"LiveInputList": liveIn, @"LiveOutputList": liveOut, @"Name": name}];
    }
    NSDictionary *attrs = @{
        @"ANEFModelDescription": @{
            @"ANEFModelInput16KAlignmentArray": inAlign,
            @"ANEFModelOutput16KAlignmentArray": outAlign,
            @"ANEFModelProcedures": procs,
            @"kANEFModelInputSymbolsArrayKey": inSyms,
            @"kANEFModelOutputSymbolsArrayKey": outSyms,
            @"kANEFModelProcedureNameToIDMapKey": ids,
        },
        @"NetworkStatusList": networks
    };

    NSError *jerr = nil;
    NSData *json = [NSJSONSerialization dataWithJSONObject:attrs options:0 error:&jerr];
    if (!json || json.length == 0) return fallbackLen;
    if (writeIOSurfaceBytes(attrSid, json.bytes, json.length)) {
        if (gVerbose) {
            fprintf(stderr, "baldur-aned:   wrote modelAttributes JSON (%lu B) to ioSID=%u (procedures=%zu)\n",
                    static_cast<unsigned long>(json.length), attrSid, cm.procedures.size());
            fflush(stderr);
        }
        return static_cast<uint64_t>(json.length);
    }
    if (gVerbose) {
        fprintf(stderr, "baldur-aned:   WARN failed to write modelAttributes JSON (%lu B) to ioSID=%u\n",
                static_cast<unsigned long>(json.length), attrSid);
        fflush(stderr);
    }
    return fallbackLen;
}

NSDictionary *handleDictionaryCommand(uint64_t clientID, NSDictionary *req) {
    NSNumber *cmdNum = [req[@"command"] isKindOfClass:NSNumber.class] ? req[@"command"] : nil;
    const int64_t cmd = cmdNum ? cmdNum.longLongValue : -1;

    if (gVerbose) {
        fprintf(stderr, "baldur-aned: [client=%llu] cmd=%lld keys=[",
                static_cast<unsigned long long>(clientID), cmd);
        NSArray *keys = [[req allKeys] sortedArrayUsingSelector:@selector(compare:)];
        for (NSUInteger i = 0; i < keys.count; ++i) {
            id k = keys[i];
            id v = req[k];
            if ([v isKindOfClass:NSNumber.class]) {
                fprintf(stderr, "%s%s=%lld", i ? "," : "", [k UTF8String], [v longLongValue]);
            } else if ([v isKindOfClass:NSString.class]) {
                fprintf(stderr, "%s%s=\"%s\"", i ? "," : "", [k UTF8String], [v UTF8String]);
            } else {
                fprintf(stderr, "%s%s=<%s>", i ? "," : "", [k UTF8String],
                        [NSStringFromClass([v class]) UTF8String]);
            }
        }
        fprintf(stderr, "]\n");
    }

    /* Extract optional local model directories from ioSIDModelInputPath / ioSIDModelSourceURLPath
     * so multi-hundred-MB weight blobs (e.g. 3B LLM 752 MB weights1.bin) can be loaded
     * directly from disk in ~200 ms instead of 190,000 x 4 KiB IOKit surface reads! */
    std::vector<std::string> candidateDirs;
    auto extractDirsFromSid = [&](NSString *sidKey, NSString *lenKey) {
        NSNumber *sidObj = [req[sidKey] isKindOfClass:NSNumber.class] ? req[sidKey] : nil;
        NSNumber *lenObj = [req[lenKey] isKindOfClass:NSNumber.class] ? req[lenKey] : nil;
        if (!sidObj || !lenObj) return;
        const size_t plen = lenObj.unsignedLongValue;
        if (plen == 0 || plen > 65536U) return;
        std::vector<uint8_t> raw;
        if (!readIOSurfaceBytes(sidObj.unsignedIntValue, plen, raw) || raw.empty()) return;
        /* Could be a plain UTF-8 path, file:// URL, or NSKeyedArchiver/plist containing a path */
        auto addPath = [&](NSString *p) {
            if (!p || p.length == 0) return;
            NSString *clean = p;
            if ([clean hasPrefix:@"file://"]) {
                NSURL *u = [NSURL URLWithString:clean];
                if (u && u.path.length > 0) clean = u.path;
            }
            if (![clean hasPrefix:@"/"]) return;
            BOOL isDir = NO;
            if ([[NSFileManager defaultManager] fileExistsAtPath:clean isDirectory:&isDir]) {
                NSString *dir = isDir ? clean : [clean stringByDeletingLastPathComponent];
                if (dir.length > 0) candidateDirs.push_back(dir.UTF8String);
            } else {
                NSString *dir = [clean stringByDeletingLastPathComponent];
                if (dir.length > 1) candidateDirs.push_back(dir.UTF8String);
            }
        };
        /* Scan raw bytes for any "/..." absolute path strings (works for raw UTF-8, XML, bplist, NKA) */
        size_t pos = 0;
        while (pos < raw.size()) {
            if (raw[pos] == '/') {
                size_t end = pos;
                while (end < raw.size() && raw[end] >= 0x20 && raw[end] < 0x7F &&
                       raw[end] != '"' && raw[end] != '\'' && raw[end] != '<' && raw[end] != '>') {
                    ++end;
                }
                if (end - pos >= 4) {
                    NSString *s = [[NSString alloc] initWithBytes:raw.data() + pos
                                                           length:end - pos
                                                         encoding:NSUTF8StringEncoding];
                    if (s) addPath(s);
                }
                pos = end;
            } else {
                ++pos;
            }
        }
    };
    extractDirsFromSid(@"ioSIDModelInputPath", @"modelInputPathLength");
    extractDirsFromSid(@"ioSIDModelSourceURLPath", @"sourceURLPathLength");
    if (gVerbose && !candidateDirs.empty()) {
        for (const auto &d : candidateDirs) {
            fprintf(stderr, "baldur-aned:   diskDir=\"%s\"\n", d.c_str());
        }
        fflush(stderr);
    }

    auto tryReadDiskFile = [&](const char *fname, size_t expectedLen, std::vector<uint8_t> &out) -> bool {
        if (!fname || !*fname || expectedLen == 0 || expectedLen > 1024ULL * 1024ULL * 1024ULL) return false;
        std::vector<std::string> tries;
        for (const auto &d : candidateDirs) {
            tries.push_back(d + "/" + fname);
            tries.push_back(d + "/weights/" + fname);
            tries.push_back(d + "/weights/weight.bin");
            tries.push_back(d + "/weight.bin");
        }
        for (const auto &path : tries) {
            FILE *fp = fopen(path.c_str(), "rb");
            if (!fp) continue;
            if (fseeko(fp, 0, SEEK_END) == 0) {
                off_t fsz = ftello(fp);
                if (fsz == static_cast<off_t>(expectedLen)) {
                    fseeko(fp, 0, SEEK_SET);
                    out.resize(expectedLen);
                    const size_t rd = fread(out.data(), 1, expectedLen, fp);
                    fclose(fp);
                    if (rd == expectedLen) {
                        if (gVerbose) {
                            fprintf(stderr, "baldur-aned:   FAST DISK LOAD \"%s\" (%zu B)\n", path.c_str(), rd);
                            fflush(stderr);
                        }
                        return true;
                    }
                    out.clear();
                    continue;
                }
            }
            fclose(fp);
        }
        return false;
    };

    /* Check if this dictionary carries model files (compileModel / loadModel) */
    NSNumber *numFilesObj = req[@"numModelFiles"];
    const uint32_t numFiles = numFilesObj ? numFilesObj.unsignedIntValue : 0U;
    std::string milText;
    baldur::B weightBytes;
    if (numFiles > 0U && numFiles <= 64U) {
        for (uint32_t i = 0U; i < numFiles; ++i) {
            NSString *fnKey = [NSString stringWithFormat:@"fileName%u", i];
            NSString *idKey = [NSString stringWithFormat:@"fileIOSID%u", i];
            NSString *lnKey = [NSString stringWithFormat:@"fileLength%u", i];
            NSString *fname = req[fnKey];
            NSNumber *iosid = req[idKey];
            NSNumber *flen  = req[lnKey];
            if (!fname || !iosid) continue;
            const char *cs = fname.UTF8String;
            const size_t wantLen = flen ? flen.unsignedLongValue : 0U;
            std::vector<uint8_t> raw;
            bool got = false;
            if (wantLen > 256U * 1024U && cs) {
                got = tryReadDiskFile(cs, wantLen, raw);
            }
            if (!got) {
                got = readIOSurfaceBytes(iosid.unsignedIntValue, wantLen, raw);
            }
            if (gVerbose) {
                fprintf(stderr, "baldur-aned:   file[%u] name=\"%s\" iosid=%u len=%u got=%zu\n",
                        i, cs ? cs : "?", iosid.unsignedIntValue,
                        flen ? flen.unsignedIntValue : 0U, raw.size());
                fflush(stderr);
            }
            if (!got || raw.empty()) continue;
            /* Detect Apple MIL text (model.mil or _ANEInMemoryModel's net.plist containing program(...)) */
            const bool isMilName = cs && (strstr(cs, "model.mil") != nullptr || strcmp(cs, "net.plist") == 0);
            const bool isMilBody = raw.size() >= 8 && memcmp(raw.data(), "program(", 8) == 0;
            /* Detect Apple weight.bin v2 (0xDEADBEEF blob sentinel at offset 64, or name weight.bin / data) */
            bool isWeightSentinel = false;
            if (raw.size() >= 68) {
                uint32_t sent = 0;
                memcpy(&sent, raw.data() + 64, 4);
                isWeightSentinel = (sent == 0xDEADBEEFU || sent == 0xF00DFACEU);
            }
            const bool isWeightName = cs && (strstr(cs, "weight") != nullptr ||
                                             strstr(cs, ".bin") != nullptr ||
                                             strcmp(cs, "data") == 0);
            if (isMilBody || (isMilName && !isWeightSentinel)) {
                milText.assign(reinterpret_cast<const char *>(raw.data()), raw.size());
            } else if (isWeightSentinel || isWeightName) {
                weightBytes = std::move(raw);
            }
        }
    }

    NSString *uuidObj = [req[@"uuid"] isKindOfClass:NSString.class] ? req[@"uuid"] : nil;
    const std::string uuidStr = uuidObj ? std::string(uuidObj.UTF8String) : std::string();
    NSNumber *inAttrLenObj = [req[@"modelAttributeLength"] isKindOfClass:NSNumber.class] ? req[@"modelAttributeLength"] : nil;
    const uint64_t inAttrLen = inAttrLenObj ? inAttrLenObj.unsignedLongLongValue : 0ULL;
    NSNumber *attrSidObj = [req[@"ioSIDModelAttributes"] isKindOfClass:NSNumber.class] ? req[@"ioSIDModelAttributes"] : nil;
    const uint32_t attrSid = attrSidObj ? attrSidObj.unsignedIntValue : 0U;

    /* Case 1: Evaluation request (has inputArrayCount & outputArrayCount) */
    NSNumber *inCntObj  = req[@"inputArrayCount"];
    NSNumber *outCntObj = req[@"outputArrayCount"];
    NSNumber *progObj   = req[@"programHandle"];
    if (inCntObj && outCntObj && progObj) {
        const uint64_t ph = progObj.unsignedLongLongValue;
        const uint32_t inCnt = inCntObj.unsignedIntValue;
        const uint32_t outCnt = outCntObj.unsignedIntValue;
        std::vector<uint32_t> inIds, outIds;
        for (uint32_t i = 0U; i < inCnt; ++i) {
            NSNumber *sid = req[[NSString stringWithFormat:@"inputArray%d", static_cast<int>(i)]];
            if (sid) inIds.push_back(sid.unsignedIntValue);
        }
        for (uint32_t i = 0U; i < outCnt; ++i) {
            NSNumber *sid = req[[NSString stringWithFormat:@"outputArray%d", static_cast<int>(i)]];
            if (sid) outIds.push_back(sid.unsignedIntValue);
        }
        std::lock_guard<std::mutex> lk(gState.mu);
        auto it = gState.models.find(ph);
        if (it == gState.models.end() && !uuidStr.empty()) {
            auto hit = gState.byHash.find(uuidStr);
            if (hit != gState.byHash.end()) it = gState.models.find(hit->second);
        }
        if (it == gState.models.end()) {
            gState.evalErr++;
            return makeErrorDict(2);
        }
        bool ranOnHtp = false;
        if (executeCompiledModel(it->second, [req[@"procedureIndex"] unsignedIntValue], inIds, outIds, &ranOnHtp)) {
            gState.evalOk++;
            fprintf(stderr, "baldur-aned: EVALUATE(0x10) OK! handle=0x%llx in=%zu out=%zu htp_live=%d ran_on_htp=%d\n",
                    static_cast<unsigned long long>(it->first), inIds.size(), outIds.size(),
                    gState.htp.live ? 1 : 0, ranOnHtp ? 1 : 0);
            fflush(stderr);
            return makeOkDict(it->second.programHandle, it->second.intermediateHandle, 3ULL, inAttrLen, uuidObj);
        }
        gState.evalErr++;
        return makeErrorDict(3);
    }

    /* Case 2: Unload execution instance (cmd == 3). Keep compiled graph cached
     * for E5RT cmd=5/cmd=2 cache hits until explicit purge (cmd == 6) or cap eviction. */
    if (cmd == 3 && progObj && numFiles == 0U) {
        return makeOkDict(0ULL, 0ULL, 0ULL, inAttrLen, uuidObj);
    }

    /* Case 3: Map / Unmap IOSurfaces (cmd == 13 or 14) */
    if ((cmd == 13 || cmd == 14) && progObj) {
        return makeOkDict(progObj.unsignedLongLongValue, progObj.unsignedLongLongValue | 0x80000000ULL, 3ULL, inAttrLen, uuidObj);
    }

    /* Case 4: Compiled model exists / cache lookup (cmd == 7 or ioSIDHashString) */
    if (cmd == 7 || req[@"ioSIDHashString"] != nil) {
        return makeErrorDict(0);
    }

    /* Case 5: Compile / Load with model.mil attached! */
    if (!milText.empty()) {
        if (gVerbose) {
            fprintf(stderr, "baldur-aned:   cmd=%lld MIL (%zu B) head:\n%.*s\n",
                    cmd, milText.size(),
                    static_cast<int>(milText.size() < 1200 ? milText.size() : 1200),
                    milText.c_str());
            fflush(stderr);
        }
        CompiledModel cm;
        std::string parseErr;
        std::vector<baldur::Mil> functions;
        if (!baldur::parseMilProgram(milText, weightBytes, functions, parseErr)) {
            fprintf(stderr, "baldur-aned: parseMil failed: %s\n", parseErr.c_str());
            fflush(stderr);
            std::lock_guard<std::mutex> lk(gState.mu);
            gState.compiledFallback++;
            return makeErrorDict(4);
        }
        const baldur::Caps caps = makeBaldurHtpCaps();
        std::vector<uint8_t>().swap(weightBytes);
        size_t nSteps = 0;
        auto symbol = [](std::vector<std::string> &table, std::string name) -> uint32_t {
            auto it = std::find(table.begin(), table.end(), name);
            if (it != table.end()) return static_cast<uint32_t>(it - table.begin());
            table.push_back(std::move(name));
            return static_cast<uint32_t>(table.size() - 1);
        };
        cm.procedures.reserve(functions.size());
        for (auto &mil : functions) {
            auto &p = cm.procedures.emplace_back();
            baldur::Report issues;
            if (!baldur::baldur_mil_lower(std::move(mil), caps, p.graph, issues)) {
                fprintf(stderr, "baldur-aned: MIL lowering fallback %s (%zu issues, first: %s %s)\n",
                        mil.funcName.c_str(), issues.size(),
                        issues.empty() ? "" : issues[0].op.c_str(),
                        issues.empty() ? "" : issues[0].reason.c_str());
                std::lock_guard<std::mutex> lk(gState.mu);
                gState.compiledFallback++;
                return makeErrorDict(5);
            }
            nSteps += p.graph.steps.size();
            if (mil.inputNames.size() != p.graph.inputs.size() ||
                mil.outputNames.size() != p.graph.outputs.size()) return makeErrorDict(5);
            for (const auto &name : mil.inputNames)
                p.inputs.push_back(symbol(cm.inputSymbols, name));
            for (const auto &name : mil.outputNames)
                p.outputs.push_back(symbol(cm.outputSymbols, name.ends_with("@output") ? name : name + "@output"));
            p.mil.funcName = std::move(mil.funcName);
            mil = {}; // the lowered graph owns this procedure's constants
        }
        if (cm.procedures.empty()) return makeErrorDict(5);
        packDecodeWeights(cm);

        std::lock_guard<std::mutex> lk(gState.mu);
        uint64_t ph = 0ULL;
        if (!uuidStr.empty()) {
            auto hit = gState.byHash.find(uuidStr);
            if (hit != gState.byHash.end()) ph = hit->second;
        }
        if (ph == 0ULL) ph = gState.nextHandle++;
        cm.programHandle = ph;
        cm.intermediateHandle = ph | 0x80000000ULL;
        cm.cacheKey = uuidStr;
        const size_t nIn = cm.inputSymbols.size();
        const size_t nOut = cm.outputSymbols.size();
        const uint64_t outAttrLen = writeCompiledModelAttributes(cm, attrSid, inAttrLen);
        if (gState.models.size() >= 256U && gState.models.find(ph) == gState.models.end()) {
            uint64_t oldestPh = UINT64_MAX;
            for (const auto &kv : gState.models) {
                if (kv.first < oldestPh) oldestPh = kv.first;
            }
            if (oldestPh != UINT64_MAX) {
                gState.htp.clearResident();
                gState.models.erase(oldestPh);
                for (auto bit = gState.byHash.begin(); bit != gState.byHash.end();) {
                    if (bit->second == oldestPh) bit = gState.byHash.erase(bit);
                    else ++bit;
                }
            }
        }
        if (gState.models.count(ph)) gState.htp.clearResident();
        gState.models[ph] = std::move(cm);
        if (!uuidStr.empty()) gState.byHash[uuidStr] = ph;
        gState.compiledOk++;
        fprintf(stderr, "baldur-aned: COMPILED/LOADED MIL OK! cmd=%lld handle=0x%llx steps=%zu in=%zu out=%zu htp=%d\n",
                cmd, static_cast<unsigned long long>(ph), nSteps, nIn, nOut,
                (gState.htp.live || gState.htp.probedOk) ? 1 : 0);
        fflush(stderr);
        const uint64_t st = (cmd == 1) ? 2ULL : 3ULL;
        return makeOkDict(ph, ph | 0x80000000ULL, st, outAttrLen, uuidObj);
    }

    /* Case 6: Purge compiled model (cmd == 6) */
    NSString *cacheIdObj = [req[@"modelCacheURLIdentifier"] isKindOfClass:NSString.class] ? req[@"modelCacheURLIdentifier"] : nil;
    const std::string cacheIdStr = cacheIdObj ? std::string(cacheIdObj.UTF8String) : std::string();
    if (cmd == 6) {
        std::lock_guard<std::mutex> lk(gState.mu);
        if (!cacheIdStr.empty()) {
            auto hit = gState.byHash.find(cacheIdStr);
            if (hit != gState.byHash.end()) {
                gState.htp.clearResident();
                gState.models.erase(hit->second);
                gState.byHash.erase(hit);
            }
        }
        return makeOkDict(0ULL, 0ULL, 0ULL, inAttrLen, cacheIdObj ? cacheIdObj : uuidObj);
    }

    /* Case 7: Load by modelCacheURLIdentifier (cmd=2 from CoreML E5RT) or uuid */
    if (!cacheIdStr.empty() || !uuidStr.empty()) {
        std::lock_guard<std::mutex> lk(gState.mu);
        auto hit = !cacheIdStr.empty() ? gState.byHash.find(cacheIdStr) : gState.byHash.end();
        if (hit == gState.byHash.end() && !uuidStr.empty()) {
            hit = gState.byHash.find(uuidStr);
        }
        if (hit != gState.byHash.end()) {
            const uint64_t ph = hit->second;
            auto mit = gState.models.find(ph);
            if (mit != gState.models.end()) {
                if (!uuidStr.empty()) gState.byHash[uuidStr] = ph;
                const uint64_t outAttrLen = writeCompiledModelAttributes(mit->second, attrSid, inAttrLen);
                fprintf(stderr, "baldur-aned: LOADED CACHED MODEL OK! cmd=%lld handle=0x%llx key=%s\n",
                        cmd, static_cast<unsigned long long>(ph), hit->first.c_str());
                fflush(stderr);
                return makeOkDict(ph, ph | 0x80000000ULL, 3ULL, outAttrLen, cacheIdObj ? cacheIdObj : uuidObj);
            }
            gState.byHash.erase(hit);
        }
    }

    /* Default: gracefully reject unrecognized command so CoreML falls back cleanly */
    return makeErrorDict(1);
}

kern_return_t dispatchSlot(uint64_t clientID,
                           BanSharedSlot &slot,
                           size_t *outLen) {
    @autoreleasepool {
        const uint32_t sel = slot.meta.selector;
        const size_t inLen = slot.meta.inStructSize;
        if (gVerbose) {
            fprintf(stderr, "baldur-aned: [client=%llu] sel=0x%x inSc=%u outScCap=%u inSt=%zu outStCap=%u\n",
                    static_cast<unsigned long long>(clientID), sel,
                    slot.meta.inScalarCount, slot.meta.outScalarCap,
                    inLen, slot.meta.outStructCap);
            fflush(stderr);
        }
        slot.meta.outScalarCount = 0U;

        /* Selector 0x11: validateNetworkCreate:uuid:function:directoryPath:scratchPadPath:milTextData:
         * 2040-byte (0x7f8) binary request struct:
         *   +0x000 uint64_t version
         *   +0x008 char     uuid[0x28]
         *   +0x030 char     function[0x28]
         *   +0x058 char     scratchPadPath[0x100]
         *   +0x158 uint32_t outputIOSurfaceID
         *   +0x15c uint32_t fileIOSID[32]
         *   +0x1dc uint32_t pad
         *   +0x1e0 uint64_t outputIOSurfaceSize
         *   +0x1e8 uint64_t fileSizes[32]
         *   +0x2e8 char     fileNames[32][0x28]
         *   +0x7e8 uint32_t numFiles
         *   +0x7ec uint32_t milTextIOSurfaceID
         *   +0x7f0 uint64_t milTextLength
         * Reply: writes binary plist (NSPropertyListBinaryFormat_v1_0) validation dictionary
         * into outputIOSurfaceID and returns byte length in outScalars[0]. */
        if (sel == 0x11U && inLen == 0x7f8U) {
            struct ValidateReq0x11 {
                uint64_t version;
                char     uuid[0x28];
                char     function[0x28];
                char     scratchPadPath[0x100];
                uint32_t outputIOSurfaceID;
                uint32_t fileIOSID[32];
                uint32_t pad_1dc;
                uint64_t outputIOSurfaceSize;
                uint64_t fileSizes[32];
                char     fileNames[32][0x28];
                uint32_t numFiles;
                uint32_t milTextIOSurfaceID;
                uint64_t milTextLength;
            } vreq = {};
            static_assert(sizeof(vreq) == 0x7f8U, "sel 0x11 request ABI");
            memcpy(&vreq, slot.input, sizeof(vreq));
            vreq.uuid[sizeof(vreq.uuid) - 1] = '\0';
            vreq.function[sizeof(vreq.function) - 1] = '\0';
            vreq.scratchPadPath[sizeof(vreq.scratchPadPath) - 1] = '\0';

            if (gVerbose) {
                fprintf(stderr, "baldur-aned: [client=%llu] sel=0x11 VALIDATE ver=%llu uuid=\"%s\" fn=\"%s\" outSid=%u(sz=%llu) files=%u milSid=%u(len=%llu)\n",
                        static_cast<unsigned long long>(clientID),
                        static_cast<unsigned long long>(vreq.version),
                        vreq.uuid, vreq.function,
                        vreq.outputIOSurfaceID,
                        static_cast<unsigned long long>(vreq.outputIOSurfaceSize),
                        vreq.numFiles, vreq.milTextIOSurfaceID,
                        static_cast<unsigned long long>(vreq.milTextLength));
                fflush(stderr);
            }

            std::string milText;
            baldur::B weightBytes;
            if (vreq.milTextIOSurfaceID != 0U && vreq.milTextLength > 0ULL &&
                vreq.milTextLength <= 16ULL * 1024ULL * 1024ULL) {
                std::vector<uint8_t> raw;
                if (readIOSurfaceBytes(vreq.milTextIOSurfaceID,
                                       static_cast<size_t>(vreq.milTextLength), raw) &&
                    !raw.empty()) {
                    milText.assign(reinterpret_cast<const char *>(raw.data()), raw.size());
                }
            }
            const uint32_t nf = vreq.numFiles <= 32U ? vreq.numFiles : 32U;
            for (uint32_t i = 0U; i < nf; ++i) {
                char fnBuf[0x29] = {};
                memcpy(fnBuf, vreq.fileNames[i], 0x28U);
                const uint32_t fsid = vreq.fileIOSID[i];
                const uint64_t fsz  = vreq.fileSizes[i];
                if (gVerbose) {
                    fprintf(stderr, "baldur-aned:   val file[%u] name=\"%s\" iosid=%u len=%llu\n",
                            i, fnBuf, fsid, static_cast<unsigned long long>(fsz));
                    fflush(stderr);
                }
                if (!fsid || fsz == 0ULL) continue;
                /* During VALIDATE(0x11) we only need MIL structure; skip reading multi-hundred-MB weight blobs! */
                const bool looksLikeWeight = (strstr(fnBuf, "weight") != nullptr || strstr(fnBuf, ".bin") != nullptr);
                if (looksLikeWeight && fsz > 4ULL * 1024ULL * 1024ULL) {
                    continue;
                }
                if (fsz > 64ULL * 1024ULL * 1024ULL) continue;
                std::vector<uint8_t> raw;
                if (!readIOSurfaceBytes(fsid, static_cast<size_t>(fsz), raw) || raw.empty()) continue;
                const bool isMilBody = raw.size() >= 8 && memcmp(raw.data(), "program(", 8) == 0;
                bool isWeightSentinel = false;
                if (raw.size() >= 68) {
                    uint32_t sent = 0;
                    memcpy(&sent, raw.data() + 64, 4);
                    isWeightSentinel = (sent == 0xDEADBEEFU || sent == 0xF00DFACEU);
                }
                if (milText.empty() && (isMilBody || strstr(fnBuf, "model.mil") != nullptr)) {
                    milText.assign(reinterpret_cast<const char *>(raw.data()), raw.size());
                } else if (weightBytes.empty() && (isWeightSentinel || looksLikeWeight)) {
                    weightBytes = std::move(raw);
                }
            }

            NSMutableDictionary *valDict = [NSMutableDictionary dictionary];
            valDict[@"resultsVersion"] = @(vreq.version);

            if (milText.empty()) {
                valDict[@"-1"] = @{
                    @"support": @NO,
                    @"errorMsg": @"Missing MIL text",
                };
            } else {
                baldur::Mil mil;
                std::string parseErr;
                const bool parsed = baldur::parseMil(milText, weightBytes, mil, parseErr,
                                                     weightBytes.empty(),
                                                     vreq.function[0] ? std::string_view(vreq.function) : std::string_view{});
                if (!parsed) {
                    if (gVerbose) {
                        fprintf(stderr, "baldur-aned:   VALIDATE parseMil failed: %s\n--- MIL (%zuB) ---\n%.*s\n--- END MIL ---\n",
                                parseErr.c_str(), milText.size(),
                                static_cast<int>(milText.size() < 2048 ? milText.size() : 2048),
                                milText.c_str());
                        fflush(stderr);
                    }
                    valDict[@"-1"] = @{
                        @"support": @NO,
                        @"errorMsg": [NSString stringWithUTF8String:parseErr.c_str()] ?: @"parseMil failed",
                    };
                } else {
                    const baldur::Caps caps = makeBaldurHtpCaps();
                    baldur::BaldurHtpGraph graph;
                    baldur::Report issues;
                    const bool lowered = baldur::baldur_mil_lower(mil, caps, graph, issues);
                    std::unordered_map<uint32_t, std::string> badByNode;
                    std::string graphErr;
                    for (const auto &iss : issues) {
                        if (gVerbose && badByNode.size() < 20) {
                            fprintf(stderr, "baldur-aned:   VALIDATE issue src=%u op=%s reason=%s\n",
                                    iss.source, iss.op.c_str(), iss.reason.c_str());
                            fflush(stderr);
                        }
                        if (iss.source != baldur::Bad) {
                            badByNode[iss.source] = iss.reason;
                        } else if (graphErr.empty()) {
                            graphErr = iss.op + ": " + iss.reason;
                        }
                    }
                    bool hasExplicitMilIds = false;
                    for (const auto &nd : mil.nodes) {
                        if (nd.milId >= 0) {
                            hasExplicitMilIds = true;
                            break;
                        }
                    }
                    uint32_t okNodes = 0U, badNodes = 0U;
                    for (size_t i = 0; i < mil.nodes.size(); ++i) {
                        if (hasExplicitMilIds && mil.nodes[i].milId < 0) continue;
                        const int64_t keyId = hasExplicitMilIds ? mil.nodes[i].milId : static_cast<int64_t>(i);
                        NSString *idxKey = [NSString stringWithFormat:@"%lld", keyId];
                        auto it = badByNode.find(static_cast<uint32_t>(i));
                        bool isIntControlOp = false;
                        if (mil.nodes[i].op != "const" && !mil.nodes[i].y.empty()) {
                            for (baldur::U yid : mil.nodes[i].y) {
                                if (yid < mil.tensors.size()) {
                                    const auto yt = mil.tensors[yid].type;
                                    if (yt == baldur::I32 || yt == baldur::I64 || yt == baldur::B1) {
                                        isIntControlOp = true;
                                        break;
                                    }
                                }
                            }
                        }
                        if (it != badByNode.end()) {
                            badNodes++;
                            valDict[idxKey] = @{
                                @"support": @NO,
                                @"errorMsg": [NSString stringWithUTF8String:it->second.c_str()] ?: @"unsupported",
                            };
                        } else if (!mil.nodes[i].unsupported.empty()) {
                            badNodes++;
                            valDict[idxKey] = @{
                                @"support": @NO,
                                @"errorMsg": [NSString stringWithUTF8String:mil.nodes[i].unsupported.c_str()] ?: @"unsupported",
                            };
                        } else if (isIntControlOp) {
                            badNodes++;
                            valDict[idxKey] = @{
                                @"support": @NO,
                                @"errorMsg": @"integer/bool index op on CPU",
                            };
                        } else {
                            okNodes++;
                            valDict[idxKey] = @{
                                @"support": @YES,
                                @"errorMsg": @"",
                            };
                        }
                    }
                    if (!lowered && okNodes == 0U && badNodes == 0U && !graphErr.empty()) {
                        valDict[@"-1"] = @{
                            @"support": @NO,
                            @"errorMsg": [NSString stringWithUTF8String:graphErr.c_str()] ?: @"graph unsupported",
                        };
                    }
                    valDict[@"supportOptimizedIOBuffer"] = @YES;
                    fprintf(stderr, "baldur-aned: VALIDATE(0x11) DONE! nodes=%zu ok=%u bad=%u lowered=%d\n",
                            mil.nodes.size(), okNodes, badNodes, lowered ? 1 : 0);
                    fflush(stderr);
                }
            }

            NSError *plistErr = nil;
            NSData *bplist = [NSPropertyListSerialization dataWithPropertyList:valDict
                                                                        format:NSPropertyListBinaryFormat_v1_0
                                                                       options:0
                                                                         error:&plistErr];
            if (!bplist || bplist.length == 0 || vreq.outputIOSurfaceID == 0U ||
                (vreq.outputIOSurfaceSize > 0ULL && bplist.length > vreq.outputIOSurfaceSize)) {
                *outLen = 0;
                return kIOReturnNoSpace;
            }
            if (!writeIOSurfaceBytes(vreq.outputIOSurfaceID, bplist.bytes, bplist.length)) {
                *outLen = 0;
                return kIOReturnIOError;
            }
            slot.meta.outScalars[0] = static_cast<uint64_t>(bplist.length);
            slot.meta.outScalarCount = 1U;
            *outLen = 0;
            return KERN_SUCCESS;
        }

        /* Selector 0x13: doEvaluateWithModel:options:request:qos:completionEvent:error:
         * Kernel BaldurVirtAne inline-copies the 0x1ac0B evaluation struct into slot.input:
         *   +0x000 uint64_t programHandle
         *   +0x038 uint32_t qos
         *   +0x03c uint32_t inputArrayCount
         *   +0x044 uint32_t outputArrayCount
         *   +0x050 uint32_t procedureIndex
         *   +0x060 uint32_t inputArray[64]   (IOSurfaceIDs)
         *   +0x260 uint32_t outputArray[64]  (IOSurfaceIDs)
         * Reply is a 48-byte (0x30) struct:
         *   +0x00 uint64_t success (byte 0 == 1)
         *   +0x08 uint64_t errorCode
         *   +0x10 uint64_t errorLength
         *   +0x18 uint64_t hwExecutionTime
         *   +0x20 uint64_t perfStatsLength
         *   +0x28 uint64_t perfStatsMask */
        if (sel == 0x13U && inLen >= 0x360U) {
            uint64_t ph = 0ULL;
            uint32_t inCnt = 0U, outCnt = 0U;
            memcpy(&ph, slot.input + 0x000U, sizeof(ph));
            uint32_t procedureIndex = 0U;
            memcpy(&procedureIndex, slot.input + 0x050U, sizeof(procedureIndex));
            memcpy(&inCnt, slot.input + 0x03cU, sizeof(inCnt));
            memcpy(&outCnt, slot.input + 0x044U, sizeof(outCnt));
            if (inCnt > 64U) inCnt = 64U;
            if (outCnt > 64U) outCnt = 64U;

            auto extractMappedIds = [&](size_t idOff, size_t idxOff, uint32_t cnt,
                                        std::vector<uint32_t> &dst, const char *label) {
                std::vector<uint32_t> rawIds, rawIdxs;
                for (uint32_t i = 0U; i < cnt && idOff + i * 4U + 4U <= inLen; ++i) {
                    uint32_t sid = 0U, symIdx = i;
                    memcpy(&sid, slot.input + idOff + i * 4U, sizeof(sid));
                    if (idxOff + i * 4U + 4U <= inLen) {
                        memcpy(&symIdx, slot.input + idxOff + i * 4U, sizeof(symIdx));
                    }
                    rawIds.push_back(sid);
                    rawIdxs.push_back(symIdx);
                }
                if (rawIds.empty()) {
                    for (uint32_t i = 0U; i < 64U && idOff + i * 4U + 4U <= inLen; ++i) {
                        uint32_t sid = 0U;
                        memcpy(&sid, slot.input + idOff + i * 4U, sizeof(sid));
                        if (!sid) break;
                        rawIds.push_back(sid);
                        rawIdxs.push_back(i);
                    }
                }
                /* Reorder IOSurfaceIDs by Apple's inputIndexArray (+0x160) / outputIndexArray (+0x360) */
                uint32_t maxIdx = 0U;
                bool validIdx = !rawIds.empty();
                for (uint32_t idx : rawIdxs) {
                    if (idx >= 64U) { validIdx = false; break; }
                    if (idx > maxIdx) maxIdx = idx;
                }
                if (validIdx && maxIdx < 64U && maxIdx + 1U >= rawIds.size()) {
                    dst.assign(maxIdx + 1U, 0U);
                    for (size_t i = 0; i < rawIds.size(); ++i) dst[rawIdxs[i]] = rawIds[i];
                } else {
                    dst = std::move(rawIds);
                }
                if (gVerbose && dst.size() >= 2U) {
                    fprintf(stderr, "baldur-aned:   sel=0x13 %s mapped[%zu]=[", label, dst.size());
                    for (size_t i = 0; i < dst.size(); ++i) fprintf(stderr, "%s%u", i ? "," : "", dst[i]);
                    fprintf(stderr, "]\n");
                    fflush(stderr);
                }
            };

            std::vector<uint32_t> inIds, outIds;
            extractMappedIds(0x060U, 0x160U, inCnt, inIds, "in");
            extractMappedIds(0x260U, 0x360U, outCnt, outIds, "out");
            if (gVerbose) {
                fprintf(stderr, "baldur-aned: [client=%llu] sel=0x13 EVAL ph=0x%llx in=%zu(first=%u) out=%zu(first=%u)\n",
                        static_cast<unsigned long long>(clientID),
                        static_cast<unsigned long long>(ph),
                        inIds.size(), inIds.empty() ? 0U : inIds[0],
                        outIds.size(), outIds.empty() ? 0U : outIds[0]);
                fflush(stderr);
            }

            bool ok = false;
            bool ranOnHtp = false;
            BanSessionEval request;
            if (inLen==sizeof(request)) {
                memcpy(&request,slot.input,sizeof(request));
                if (request.tag==BAN_SESSION_TAG) gActiveReq.session=&request;
            }
            static const uint32_t generation=arc4random()|1U;
            const bool session=gActiveReq.session!=nullptr;
            {
                std::lock_guard<std::mutex> lk(gState.mu);
                auto it = gState.models.find(ph);
                if (it != gState.models.end() && (!session ||
                    (it->second.procedures.size()==1 && !procedureIndex &&
                     inIds.size()==1 && outIds.size()==1 &&
                     (!request.generation || request.generation==generation)))) {
                    ok = executeCompiledModel(it->second, procedureIndex, inIds, outIds, &ranOnHtp);
                }
                gActiveReq.session=nullptr;
                if (session && !ranOnHtp) ok=false;
                if (ok) gState.evalOk++;
                else gState.evalErr++;
            }

            if (ok) {
                if (gVerbose || !gState.htp.stream.joinable())
                    fprintf(stderr, "baldur-aned: EVALUATE(0x13) OK! handle=0x%llx in=%zu out=%zu htp_live=%d ran_on_htp=%d\n",
                        static_cast<unsigned long long>(ph), inIds.size(), outIds.size(),
                        gState.htp.live ? 1 : 0, ranOnHtp ? 1 : 0);
            } else {
                fprintf(stderr, "baldur-aned: EVALUATE(0x13) FAILED! handle=0x%llx in=%zu out=%zu\n",
                        static_cast<unsigned long long>(ph), inIds.size(), outIds.size());
            }
            fflush(stderr);

            struct EvalReply0x13 {
                uint64_t success;
                uint64_t errorCode;
                uint64_t errorLength;
                uint64_t hwExecutionTime;
                uint64_t perfStatsLength;
                uint64_t perfStatsMask;
            } rep = { ok ? 1ULL : 0ULL, ok ? 0ULL : 3ULL, 0ULL, 100ULL, 0ULL, 0ULL };
            static_assert(sizeof(rep) == 48U, "sel 0x13 reply ABI");
            if (session && ok) {
                rep.perfStatsLength=BAN_SESSION_TAG;
                rep.perfStatsMask=generation;
            }
            if (sizeof(rep) > *outLen) return kIOReturnNoSpace;
            memcpy(slot.output, &rep, sizeof(rep));
            *outLen = sizeof(rep);
            return KERN_SUCCESS;
        }

        /* Selector 0x10 (and any serialized-dict selector) */
        if (inLen > 0) {
            CFStringRef errStr = nullptr;
            CFTypeRef obj = IOCFUnserializeWithSize(
                reinterpret_cast<const char *>(slot.input), inLen, kCFAllocatorDefault, 0, &errStr);
            if (obj) {
                NSDictionary *reply = nil;
                if (CFGetTypeID(obj) == CFDictionaryGetTypeID()) {
                    reply = handleDictionaryCommand(clientID, (__bridge NSDictionary *)obj);
                } else {
                    reply = makeErrorDict(1);
                }
                CFRelease(obj);

                /* Apple _ANEVirtualClient::callIOUserClientWithDictionary expects:
                 *   [0..7]  uint64_t serializedLength
                 *   [8..]   IOCFSerialize(reply, kIOCFSerializeToBinary) bytes
                 *           (parsed via IOCFUnserializeBinary(buf+8, *(uint64_t*)buf, ...)) */
                CFDataRef ser = IOCFSerialize((__bridge CFTypeRef)reply, kIOCFSerializeToBinary);
                if (!ser) return kIOReturnNoMemory;
                const uint64_t n = static_cast<uint64_t>(CFDataGetLength(ser));
                if (n == 0 || n + sizeof(uint64_t) > *outLen) {
                    CFRelease(ser);
                    return kIOReturnNoSpace;
                }
                memcpy(slot.output, &n, sizeof(uint64_t));
                memcpy(slot.output + sizeof(uint64_t), CFDataGetBytePtr(ser), static_cast<size_t>(n));
                *outLen = static_cast<size_t>(n + sizeof(uint64_t));
                CFRelease(ser);
                return KERN_SUCCESS;
            }
            if (errStr) CFRelease(errStr);
            if (gVerbose) {
                fprintf(stderr, "baldur-aned: sel=0x%x non-OSSerialize binary struct (%zuB) hex=", sel, inLen);
                for (size_t i = 0; i < inLen && i < 64; ++i) fprintf(stderr, "%02x", slot.input[i]);
                fprintf(stderr, "\n");
                fflush(stderr);
            }
        }
        *outLen = 0;
        return kIOReturnUnsupported;
    }
}

} // namespace

int main(int argc, char **argv) {
    BanDaemonConfig cfg = {};
    bool enableServices = false;
    cfg.interfaceVersion  = 3U;
    cfg.boardType         = 0x110ULL;
    cfg.outputSurfaceSize = 0x10000ULL;
    cfg.capabilityMask    = 0x4ULL;
    strlcpy(cfg.architecture, "h16g", sizeof(cfg.architecture));
    strlcpy(cfg.variant, "h16c", sizeof(cfg.variant));

    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--quiet") == 0) gVerbose = false;
        else if (strcmp(argv[i], "--enable-services") == 0) enableServices = true;
        else if (strcmp(argv[i], "--iface-ver") == 0 && i + 1 < argc) cfg.interfaceVersion = static_cast<uint32_t>(strtoul(argv[++i], nullptr, 0));
        else if (strcmp(argv[i], "--cap") == 0 && i + 1 < argc) cfg.capabilityMask = strtoull(argv[++i], nullptr, 0);
        else if (strcmp(argv[i], "--board") == 0 && i + 1 < argc) cfg.boardType = strtoull(argv[++i], nullptr, 0);
        else if (strcmp(argv[i], "--arch") == 0 && i + 1 < argc) strlcpy(cfg.architecture, argv[++i], sizeof(cfg.architecture));
        else if (strcmp(argv[i], "--var") == 0 && i + 1 < argc) strlcpy(cfg.variant, argv[++i], sizeof(cfg.variant));
        else if (strcmp(argv[i], "--idle-release") == 0 && i + 1 < argc) gState.htp.idleReleaseSec = strtod(argv[++i], nullptr);
    }

    signal(SIGINT, onSignal);
    signal(SIGTERM, onSignal);

    /* The kernel keeps both services opt-in. A launchd install requests
     * them explicitly and waits for the asynchronous CDSP boot before
     * probing the skel. A manual daemon invocation keeps the old policy. */
    if (enableServices) {
        auto setIfNeeded = [](const char *name, int value) {
            int old = 0;
            size_t sz = sizeof(old);
            if (sysctlbyname(name, &old, &sz, nullptr, 0) ||
                (old != value && sysctlbyname(name, nullptr, nullptr, &value, sizeof(value)))) {
                perror(name);
                return false;
            }
            return true;
        };
        if (!setIfNeeded("hw.baldur_cdsp_probe", 1)) return 1;
        int ready = 0;
        for (unsigned i = 0; !gStop && i < 100; ++i) {
            size_t sz = sizeof(ready);
            if (sysctlbyname("hw.baldur_cdsp_probe", &ready, &sz, nullptr, 0)) return 1;
            if (ready) break;
            usleep(100000);
        }
        if (!ready || !setIfNeeded("hw.baldur_ane_timeout_ms", 60000) ||
            !setIfNeeded("hw.baldur_ane_enable", 1)) return 1;
    }
    (void)gState.htp.init();

    io_service_t dev = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching(BALDUR_ANE_SERVICE));
    if (!dev) {
        fprintf(stderr, "baldur-aned: %s not found (enable via sysctl -w hw.baldur_ane_enable=1)\n", BALDUR_ANE_SERVICE);
        gState.htp.shutdown();
        return 1;
    }

    io_connect_t conn = IO_OBJECT_NULL;
    kern_return_t kr = IOServiceOpen(dev, mach_task_self(), BAN_CLIENT_DAEMON, &conn);
    IOObjectRelease(dev);
    if (kr != KERN_SUCCESS || conn == IO_OBJECT_NULL) {
        fprintf(stderr, "baldur-aned: IOServiceOpen(type=DAEMON) failed kr=0x%x (need root)\n", kr);
        gState.htp.shutdown();
        return 2;
    }

    mach_vm_address_t addr = 0;
    mach_vm_size_t bytes = 0;
    kr = IOConnectMapMemory64(conn, BAN_MEMORY_QUEUE, mach_task_self(), &addr, &bytes, kIOMapAnywhere);
    if (kr != KERN_SUCCESS || bytes < BAN_QUEUE_BYTES) {
        fprintf(stderr, "baldur-aned: IOConnectMapMemory64 failed kr=0x%x bytes=%llu\n",
                kr, static_cast<unsigned long long>(bytes));
        IOServiceClose(conn);
        gState.htp.shutdown();
        return 3;
    }

    auto *slots = reinterpret_cast<BanSharedSlot *>(addr);
    BanPayload *packets = bytes >= BAN_MAPPING_BYTES
        ? reinterpret_cast<BanPayload *>(slots + BAN_SLOT_COUNT) : nullptr;
    BanMailbox *box=nullptr;
    if (packets) {
        cfg.reserved=BAN_PAYLOAD_FLAG;
        cfg.reserved2=BAN_POLL_ABI;
        box=reinterpret_cast<BanMailbox *>(packets+BAN_SLOT_COUNT);
    }
    kr = IOConnectCallStructMethod(conn, BAN_DAEMON_READY, &cfg, sizeof(cfg), nullptr, nullptr);
    if (kr != KERN_SUCCESS) {
        fprintf(stderr, "baldur-aned: BAN_DAEMON_READY failed kr=0x%x\n", kr);
        IOConnectUnmapMemory64(conn, BAN_MEMORY_QUEUE, mach_task_self(), addr);
        IOServiceClose(conn);
        gState.htp.shutdown();
        return 4;
    }

    fprintf(stderr, "baldur-aned: READY! service=%s ver=%u board=0x%llx arch=%s/%s htp_probed=%d idle_release=%.1fs\n",
            BALDUR_ANE_SERVICE, cfg.interfaceVersion,
            static_cast<unsigned long long>(cfg.boardType),
            cfg.architecture, cfg.variant, gState.htp.probedOk ? 1 : 0,
            gState.htp.idleReleaseSec);
    fflush(stderr);

    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
    bool hot=false;
    if (box && __atomic_load_n(&box->abi,__ATOMIC_ACQUIRE)!=BAN_POLL_ABI) box=nullptr;
    while (!gStop) {
        uint64_t req[4] = {};
        uint32_t cnt = 4U;
        bool posted=false;
        if (hot && box) {
            // After a real sparse reply, allow one slow-core CoreML
            // round trip. At idle CPU clocks the framework can spend
            // more than 300 us preparing the next set of surfaces.
            const uint64_t end=clock_gettime_nsec_np(CLOCK_UPTIME_RAW)+750000;
            __atomic_store_n(&box->port,BAN_PORT_LISTEN,__ATOMIC_RELEASE);
            while (__atomic_load_n(&box->port,__ATOMIC_ACQUIRE)==BAN_PORT_LISTEN &&
                   clock_gettime_nsec_np(CLOCK_UPTIME_RAW)<end) { }
            // The producer wins the race with timeout only if we must
            // consume its message. Never leave a pending receive behind.
            uint32_t state=__atomic_exchange_n(&box->port,BAN_PORT_CLOSED,__ATOMIC_ACQ_REL);
            if (state==BAN_PORT_POSTED) {
                memcpy(req,box->args,sizeof(req));
                posted=true;
            }
        }
        hot=false;
        kr = posted ? KERN_SUCCESS : IOConnectCallScalarMethod(conn, BAN_WAIT_REQ, nullptr, 0U, req, &cnt);
        if (kr == kIOReturnTimeout) {
            std::lock_guard<std::mutex> lk(gState.mu);
            gState.htp.maybeReleaseIdle();
            continue;
        }
        if (kr != KERN_SUCCESS || cnt != 4U) {
            if (!gStop) fprintf(stderr, "baldur-aned: WAIT_REQ ended kr=0x%x\n", kr);
            break;
        }
        const uint64_t id = req[0];
        const uint64_t idx = req[1];
        const uint64_t len = req[2];
        const uint64_t cid = req[3];
        if (idx >= BAN_SLOT_COUNT || len > BAN_INPUT_MAX) break;

        BanSharedSlot &slot = slots[idx];
        std::atomic_thread_fence(std::memory_order_acquire);

        gActiveReq = { conn, id, idx,
            packets && slot.meta.reserved==BAN_PAYLOAD_FLAG ? packets+idx : nullptr };
        size_t outLen = BAN_OUTPUT_MAX;
        uint64_t before=gState.htp.replies, begin=clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        kern_return_t res = dispatchSlot(cid, slot, &outLen);
        if (gState.htp.replies>before) {
            gState.htp.relayNs+=clock_gettime_nsec_np(CLOCK_UPTIME_RAW)-begin;
            hot=res==KERN_SUCCESS && gActiveReq.packet && gActiveReq.packet->outputCount==1;
        }
        gActiveReq = {};
        if (outLen > BAN_OUTPUT_MAX) {
            res = kIOReturnBadArgument;
            outLen = 0;
        }
        std::atomic_thread_fence(std::memory_order_release);

        uint64_t done[4] = { id, idx, static_cast<uint64_t>(outLen), static_cast<uint32_t>(res) };
        if (posted) {
            auto &ack=box->replies[idx];
            ack.size=static_cast<uint32_t>(outLen);
            ack.status=static_cast<uint32_t>(res);
            uint32_t state=BAN_REPLY_WAIT;
            if (__atomic_compare_exchange_n(&ack.state,&state,BAN_REPLY_READY,false,
                    __ATOMIC_RELEASE,__ATOMIC_RELAXED)) continue;
        }
        kr = IOConnectCallScalarMethod(conn, BAN_COMPLETE_REQ, done, 4U, nullptr, nullptr);
        if (kr == kIOReturnAborted) continue;
        if (kr != KERN_SUCCESS) {
            fprintf(stderr, "baldur-aned: COMPLETE_REQ failed kr=0x%x\n", kr);
            break;
        }
    }

    IOConnectUnmapMemory64(conn, BAN_MEMORY_QUEUE, mach_task_self(), addr);
    IOServiceClose(conn);
    gState.htp.shutdown();
    fprintf(stderr, "baldur-aned: exited cleanly (compiled=%llu fallback=%llu eval_ok=%llu eval_err=%llu)\n",
            static_cast<unsigned long long>(gState.compiledOk),
            static_cast<unsigned long long>(gState.compiledFallback),
            static_cast<unsigned long long>(gState.evalOk),
            static_cast<unsigned long long>(gState.evalErr));
    return 0;
}
