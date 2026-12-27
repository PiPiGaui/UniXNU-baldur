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

#include <atomic>
#include <cmath>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <mutex>
#include <string>
#include <time.h>
#include <unordered_map>
#include <vector>

#include "BaldurMilLowering.h"
#include "BaldurMilParser.h"
#include "BaldurVirtAne.h"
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
    bool        live = false;
    bool        probedOk = false;
    double      lastUseSec = 0.0;
    double      idleReleaseSec = 5.0;
    struct DmaBuf {
        void  *ptr = nullptr;
        size_t cap = 0;
    };
    DmaBuf      dmaX, dmaW, dmaY;

    static double nowSec() {
        struct timespec ts = {};
        clock_gettime(CLOCK_MONOTONIC, &ts);
        return static_cast<double>(ts.tv_sec) + static_cast<double>(ts.tv_nsec) * 1e-9;
    }

    void *ensureDma(DmaBuf &b, size_t need) {
        if (!rpcAlloc || !rpcFree || need == 0 || need > 64U * 1024U * 1024U) return nullptr;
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

    void freeDma() {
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
            if (needDmaY) memcpy(y, py, ny);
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

struct CompiledModel {
    uint64_t               programHandle = 0;
    uint64_t               intermediateHandle = 0;
    std::string            cacheKey;
    baldur::Mil            mil;
    baldur::BaldurHtpGraph graph;
    bool                   htpSupported = false;
    std::vector<uint32_t>  mappedInputs;
    std::vector<uint32_t>  mappedOutputs;
};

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
};

thread_local ActiveReqCtx gActiveReq;

bool readIOSurfaceBytes(uint32_t iosid, size_t maxLen, std::vector<uint8_t> &out) {
    out.clear();
    if (!iosid) return false;

    /* Fast path: global IOSurface */
    IOSurfaceRef surf = IOSurfaceLookup(iosid);
    if (surf) {
        kern_return_t kr = IOSurfaceLock(surf, kIOSurfaceLockReadOnly, nullptr);
        if (kr == KERN_SUCCESS) {
            const size_t allocSz = IOSurfaceGetAllocSize(surf);
            const size_t n = (maxLen > 0 && maxLen <= allocSz) ? maxLen : allocSz;
            const void *base = IOSurfaceGetBaseAddress(surf);
            if (base && n > 0) {
                out.resize(n);
                memcpy(out.data(), base, n);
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
    const size_t want = (maxLen > 0 && maxLen <= totalSz) ? maxLen : static_cast<size_t>(totalSz);
    if (want == 0 || want > 256U * 1024U * 1024U) return false;
    out.resize(want);
    constexpr size_t kSurfChunk = 4096U; /* stays inband <=4 KiB for zero OOL overhead */
    size_t done = 0;
    while (done < want) {
        const size_t chunk = (want - done > kSurfChunk) ? kSurfChunk : (want - done);
        uint64_t rIn[6] = { gActiveReq.reqId, gActiveReq.slotIdx, iosid, BAN_SURF_READ, done, chunk };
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
    constexpr size_t kSurfChunk = 4096U; /* stays inband <=4 KiB for zero OOL overhead */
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
    const U all_num = f16_f32 | (1U << baldur::I8) | (1U << baldur::U8) | (1U << baldur::I32);
    c.types[Conv]       = f16;
    c.types[Linear]     = f16;
    c.types[Matmul]     = f16;
    c.types[LayerNorm]  = f16;
    c.types[RMSNorm]    = f16;
    c.types[BatchNorm]  = f16;
    c.types[AvgPool]    = f16;
    c.types[MaxPool]    = f16;
    c.types[Add]        = f16;
    c.types[Sub]        = f16;
    c.types[Mul]        = f16;
    c.types[Relu]       = f16;
    c.types[Relu6]      = f16;
    c.types[Clip]       = f16;
    c.types[Sigmoid]    = f16;
    c.types[Silu]       = f16;
    c.types[Gelu]       = f16;
    c.types[Softmax]    = f16;
    c.types[Reshape]    = all_num;
    c.types[Transpose]  = all_num;
    c.types[Concat]     = all_num;
    c.types[Cast]       = all_num;
    c.types[Constant]   = all_num;
    c.types[PackNHWC]   = f16;
    c.types[UnpackNCHW] = f16;
    c.ioTypes           = f16_f32;
    c.maxArgBytes       = 64U * 1024U * 1024U;
    c.workspaceBytes    = 32U * 1024U * 1024U;
    c.dma               = true;
    c.foldBN            = true;
    c.hmxFp16           = true;
    c.hmxInt8           = true;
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
    uint32_t u = 0;
    memcpy(&u, &f, sizeof(u));
    uint16_t s = static_cast<uint16_t>((u >> 16) & 0x8000U);
    int e = static_cast<int>((u >> 23) & 0xFFU) - 127;
    uint32_t m = u & 0x007FFFFFU;
    if (e == 128) return static_cast<uint16_t>(s | 0x7C00U | (m ? 0x0200U : 0U));
    if (e > 15) return static_cast<uint16_t>(s | 0x7BFFU);
    if (e < -24) return s;
    if (e < -14) {
        m |= 0x00800000U;
        return static_cast<uint16_t>(s | (m >> (-14 - e + 13)));
    }
    uint32_t h = ((uint32_t)(e + 15) << 10) | ((m + 0x00001000U) >> 13);
    if (h >= 0x7C00U) h = 0x7BFFU;
    return static_cast<uint16_t>(s | h);
}

/* ---- Execute lowered BaldurHtpGraph on Hexagon HTP v81 (or exact fallback) ---- */

bool executeCompiledModel(const CompiledModel &model,
                          const std::vector<uint32_t> &inSurfaces,
                          const std::vector<uint32_t> &outSurfaces,
                          bool *outRanOnHtp = nullptr) {
    if (outRanOnHtp) *outRanOnHtp = false;
    const auto &g = model.graph;
    if (inSurfaces.size() < g.inputs.size() || outSurfaces.size() < g.outputs.size()) {
        return false;
    }

    /* Decode inputs from IOSurfaces into FP32 tensor table for clean execution / HTP marshaling */
    std::vector<std::vector<float>> vals(g.tensors.size());
    auto elemCount = [](const baldur::Tensor &t) -> size_t {
        size_t n = 1;
        for (int32_t d : t.shape) n *= (d > 0 ? static_cast<size_t>(d) : 1U);
        return n;
    };
    auto stridedSpan = [&](const baldur::Tensor &t) -> size_t {
        const size_t n = elemCount(t);
        if (t.strides.size() != t.shape.size() || t.shape.empty()) return n;
        size_t maxIdx = 0;
        for (size_t d = 0; d < t.shape.size(); ++d) {
            if (t.shape[d] > 1 && t.strides[d] > 0) {
                maxIdx += static_cast<size_t>(t.shape[d] - 1) * static_cast<size_t>(t.strides[d]);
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

    for (size_t tid = 0; tid < g.tensors.size(); ++tid) {
        const auto &t = g.tensors[tid];
        if (!t.data.empty()) {
            const size_t n = elemCount(t);
            vals[tid].resize(n, 0.0f);
            if (t.type == baldur::F16 && t.data.size() >= n * 2) {
                const auto *p = reinterpret_cast<const uint16_t *>(t.data.data());
                for (size_t i = 0; i < n; ++i) vals[tid][i] = fp16ToFp32(p[i]);
            } else if (t.type == baldur::F32 && t.data.size() >= n * 4) {
                memcpy(vals[tid].data(), t.data.data(), n * 4);
            }
        }
    }

    for (size_t i = 0; i < g.inputs.size(); ++i) {
        const uint32_t tid = g.inputs[i];
        const auto &t = g.tensors[tid];
        const size_t n = elemCount(t);
        const size_t span = stridedSpan(t);
        const size_t eb = baldur::baldur_mil_element_bytes(t.type);
        std::vector<uint8_t> raw;
        if (!readIOSurfaceBytes(inSurfaces[i], span * eb, raw) || raw.size() < span * eb) {
            return false;
        }
        vals[tid].resize(n, 0.0f);
        if (t.type == baldur::F16) {
            const auto *p = reinterpret_cast<const uint16_t *>(raw.data());
            for (size_t k = 0; k < n; ++k) {
                vals[tid][k] = fp16ToFp32(p[stridedOffset(k, t.shape, t.strides)]);
            }
        } else if (t.type == baldur::F32) {
            const auto *p = reinterpret_cast<const float *>(raw.data());
            for (size_t k = 0; k < n; ++k) {
                vals[tid][k] = p[stridedOffset(k, t.shape, t.strides)];
            }
        }
    }

    /* Execute lowered BHG1 steps, dispatching Linear/Matmul/Activations/Eltwise on Hexagon HTP v81 */
    (void)gState.htp.ensureLive();
    bool ranOnHtp = false;
    for (const auto &st : g.steps) {
        if (st.y.empty()) continue;
        const uint32_t yid = st.y[0];
        const size_t yn = elemCount(g.tensors[yid]);
        vals[yid].assign(yn, 0.0f);

        if ((st.code == baldur::Linear || st.code == baldur::Matmul) && st.x.size() >= 2) {
            const auto &tx = g.tensors[st.x[0]];
            const auto &tw = g.tensors[st.x[1]];
            const size_t K = tx.shape.empty() ? 1 : static_cast<size_t>(tx.shape.back());
            const size_t M = elemCount(tx) / K;
            const size_t N = elemCount(tw) / K;
            const auto &xv = vals[st.x[0]];
            const auto &wv = vals[st.x[1]];
            const bool transB = (st.code == baldur::Linear);
            bool stepOnHtp = false;
            if (gState.htp.live && M >= 1 && N >= 1 && K >= 1 && K <= 8192 && M <= 65536 && N <= 65536) {
                std::vector<uint8_t> xb(((M * K * 2 + 127) & ~127U), 0);
                std::vector<uint8_t> wb(((N * K * 2 + 127) & ~127U), 0);
                std::vector<uint8_t> yb(((M * N * 2 + 127) & ~127U), 0);
                auto *xp = reinterpret_cast<uint16_t *>(xb.data());
                auto *wp = reinterpret_cast<uint16_t *>(wb.data());
                for (size_t i = 0; i < M * K && i < xv.size(); ++i) xp[i] = fp32ToFp16(xv[i]);
                if (transB) {
                    for (size_t i = 0; i < N * K && i < wv.size(); ++i) wp[i] = fp32ToFp16(wv[i]);
                } else {
                    for (size_t n = 0; n < N; ++n)
                        for (size_t k = 0; k < K; ++k)
                            wp[n * K + k] = fp32ToFp16(wv[k * N + n]);
                }
                Op op = {};
                op.op = ::MM;
                op.m = static_cast<uint32_t>(M);
                op.n = static_cast<uint32_t>(N);
                op.k = static_cast<uint32_t>(K);
                const int hrc = gState.htp.execOps({ op }, xb.data(), xb.size(), wb.data(), wb.size(),
                                                   yb.data(), yb.size());
                if (hrc == 0) {
                    const auto *yp = reinterpret_cast<const uint16_t *>(yb.data());
                    for (size_t i = 0; i < M * N && i < yn; ++i) vals[yid][i] = fp16ToFp32(yp[i]);
                    if (st.x.size() >= 3 && !vals[st.x[2]].empty()) {
                        for (size_t m = 0; m < M; ++m)
                            for (size_t n = 0; n < N; ++n)
                                if (m * N + n < yn)
                                    vals[yid][m * N + n] += vals[st.x[2]][n % vals[st.x[2]].size()];
                    }
                    stepOnHtp = true;
                    ranOnHtp = true;
                } else if (gVerbose) {
                    fprintf(stderr, "baldur-aned: HTP MM(%zu,%zu,%zu) rc=0x%x, using CPU fallback\n",
                            M, N, K, static_cast<unsigned>(hrc));
                    fflush(stderr);
                }
            }
            if (!stepOnHtp) {
                for (size_t m = 0; m < M; ++m) {
                    for (size_t n = 0; n < N; ++n) {
                        float acc = 0.0f;
                        for (size_t k = 0; k < K; ++k) {
                            const float w = transB ? wv[n * K + k] : wv[k * N + n];
                            acc += xv[m * K + k] * w;
                        }
                        if (st.x.size() >= 3 && !vals[st.x[2]].empty()) {
                            acc += vals[st.x[2]][n % vals[st.x[2]].size()];
                        }
                        if (m * N + n < yn) vals[yid][m * N + n] = acc;
                    }
                }
            }
        } else if ((st.code == baldur::Relu || st.code == baldur::Silu || st.code == baldur::Gelu) && !st.x.empty()) {
            const auto &xv = vals[st.x[0]];
            bool stepOnHtp = false;
            if (gState.htp.live && yn >= 64 && xv.size() >= yn) {
                const size_t k = (yn <= 8192) ? yn : 256U;
                if (yn % k == 0 && yn / k <= 65536) {
                    const size_t m = yn / k;
                    std::vector<uint8_t> xb(((yn * 2 + 127) & ~127U), 0);
                    std::vector<uint8_t> yb(((yn * 2 + 127) & ~127U), 0);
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
            const auto &xv = vals[st.x[0]];
            for (size_t i = 0; i < yn && i < xv.size(); ++i) vals[yid][i] = 1.0f / (1.0f + expf(-xv[i]));
        } else if ((st.code == baldur::Add || st.code == baldur::Sub || st.code == baldur::Mul) && st.x.size() >= 2) {
            const auto &a = vals[st.x[0]];
            const auto &b = vals[st.x[1]];
            bool stepOnHtp = false;
            if (gState.htp.live && (st.code == baldur::Add || st.code == baldur::Mul) &&
                yn >= 64 && a.size() == yn && b.size() == yn) {
                const size_t k = (yn <= 8192) ? yn : 256U;
                if (yn % k == 0 && yn / k <= 65536) {
                    const size_t m = yn / k;
                    std::vector<uint8_t> xb(((yn * 2 + 127) & ~127U), 0);
                    std::vector<uint8_t> wb(((yn * 2 + 127) & ~127U), 0);
                    std::vector<uint8_t> yb(((yn * 2 + 127) & ~127U), 0);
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
                for (size_t i = 0; i < yn; ++i) {
                    const float av = a[i % a.size()];
                    const float bv = b[i % b.size()];
                    vals[yid][i] = (st.code == baldur::Add) ? (av + bv)
                                 : (st.code == baldur::Sub) ? (av - bv)
                                                            : (av * bv);
                }
            }
        } else if ((st.code == baldur::Reshape || st.code == baldur::PackNHWC ||
                    st.code == baldur::UnpackNCHW || st.code == baldur::Cast) && !st.x.empty()) {
            const auto &xv = vals[st.x[0]];
            for (size_t i = 0; i < yn && i < xv.size(); ++i) vals[yid][i] = xv[i];
        }
    }
    if (outRanOnHtp) *outRanOnHtp = ranOnHtp;

    /* Write outputs back to IOSurfaces (respecting E5RT tensor_buffer strides when set) */
    for (size_t i = 0; i < g.outputs.size(); ++i) {
        const uint32_t tid = g.outputs[i];
        const auto &t = g.tensors[tid];
        const size_t n = elemCount(t);
        const size_t span = stridedSpan(t);
        if (t.type == baldur::F16) {
            std::vector<uint16_t> out16(span, 0);
            for (size_t k = 0; k < n && k < vals[tid].size(); ++k) {
                out16[stridedOffset(k, t.shape, t.strides)] = fp32ToFp16(vals[tid][k]);
            }
            if (!writeIOSurfaceBytes(outSurfaces[i], out16.data(), out16.size() * 2)) return false;
        } else {
            std::vector<float> out32(span, 0.0f);
            for (size_t k = 0; k < n && k < vals[tid].size(); ++k) {
                out32[stridedOffset(k, t.shape, t.strides)] = vals[tid][k];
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
    if (t.strides.size() == r && r >= 2 && t.strides[r - 2] > 0) {
        rowStride = static_cast<uint64_t>(t.strides[r - 2]) * eb;
    }
    const uint64_t planeStride = height * rowStride;
    const uint64_t depthStride = planeStride;
    const uint64_t batchStride = channels * depth * planeStride;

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

uint64_t writeCompiledModelAttributes(const CompiledModel &cm, uint32_t attrSid, uint64_t fallbackLen) {
    if (!attrSid) return fallbackLen;

    NSString *procName = cm.mil.funcName.empty()
        ? @"main"
        : ([NSString stringWithUTF8String:cm.mil.funcName.c_str()] ?: @"main");

    NSMutableArray *inSyms = [NSMutableArray array];
    NSMutableArray *inIdx  = [NSMutableArray array];
    NSMutableArray *inAlign = [NSMutableArray array];
    NSMutableArray *liveIn = [NSMutableArray array];
    for (size_t i = 0; i < cm.graph.inputs.size(); ++i) {
        NSString *sym = (i < cm.mil.inputNames.size() && !cm.mil.inputNames[i].empty())
            ? ([NSString stringWithUTF8String:cm.mil.inputNames[i].c_str()] ?: [NSString stringWithFormat:@"in%zu", i])
            : [NSString stringWithFormat:@"in%zu", i];
        [inSyms addObject:sym];
        [inIdx addObject:@(i)];
        [inAlign addObject:@(0)];
        [liveIn addObject:makeLiveTensorDesc(cm.graph.tensors[cm.graph.inputs[i]], sym)];
    }

    NSMutableArray *outSyms = [NSMutableArray array];
    NSMutableArray *outIdx  = [NSMutableArray array];
    NSMutableArray *outAlign = [NSMutableArray array];
    NSMutableArray *liveOut = [NSMutableArray array];
    for (size_t i = 0; i < cm.graph.outputs.size(); ++i) {
        NSString *raw = (i < cm.mil.outputNames.size() && !cm.mil.outputNames[i].empty())
            ? ([NSString stringWithUTF8String:cm.mil.outputNames[i].c_str()] ?: [NSString stringWithFormat:@"out%zu", i])
            : [NSString stringWithFormat:@"out%zu", i];
        NSString *sym = [raw hasSuffix:@"@output"] ? raw : [raw stringByAppendingString:@"@output"];
        [outSyms addObject:sym];
        [outIdx addObject:@(i)];
        [outAlign addObject:@(0)];
        [liveOut addObject:makeLiveTensorDesc(cm.graph.tensors[cm.graph.outputs[i]], sym)];
    }

    NSDictionary *attrs = @{
        @"ANEFModelDescription": @{
            @"ANEFModelInput16KAlignmentArray": inAlign,
            @"ANEFModelOutput16KAlignmentArray": outAlign,
            @"ANEFModelProcedures": @[
                @{
                    @"ANEFModelInputSymbolIndexArray": inIdx,
                    @"ANEFModelOutputSymbolIndexArray": outIdx,
                    @"ANEFModelProcedureID": @(0),
                }
            ],
            @"kANEFModelInputSymbolsArrayKey": inSyms,
            @"kANEFModelOutputSymbolsArrayKey": outSyms,
            @"kANEFModelProcedureNameToIDMapKey": @{
                procName: @(0),
            },
        },
        @"NetworkStatusList": @[
            @{
                @"LiveInputList": liveIn,
                @"LiveOutputList": liveOut,
                @"Name": procName,
            }
        ],
    };

    NSError *jerr = nil;
    NSData *json = [NSJSONSerialization dataWithJSONObject:attrs options:0 error:&jerr];
    if (!json || json.length == 0) return fallbackLen;
    if (writeIOSurfaceBytes(attrSid, json.bytes, json.length)) {
        if (gVerbose) {
            fprintf(stderr, "baldur-aned:   wrote modelAttributes JSON (%lu B) to ioSID=%u (proc=%s)\n",
                    static_cast<unsigned long>(json.length), attrSid, procName.UTF8String);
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
            std::vector<uint8_t> raw;
            const bool got = readIOSurfaceBytes(iosid.unsignedIntValue,
                                                flen ? flen.unsignedLongValue : 0, raw);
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
        if (executeCompiledModel(it->second, inIds, outIds, &ranOnHtp)) {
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
        CompiledModel cm;
        std::string parseErr;
        if (!baldur::parseMil(milText, weightBytes, cm.mil, parseErr)) {
            fprintf(stderr, "baldur-aned: parseMil failed: %s\n", parseErr.c_str());
            fflush(stderr);
            std::lock_guard<std::mutex> lk(gState.mu);
            gState.compiledFallback++;
            return makeErrorDict(4);
        }
        const baldur::Caps caps = makeBaldurHtpCaps();
        baldur::Report issues;
        if (!baldur::baldur_mil_lower(cm.mil, caps, cm.graph, issues)) {
            fprintf(stderr, "baldur-aned: MIL lowering fallback (%zu issues, first: %s %s)\n",
                    issues.size(),
                    issues.empty() ? "" : issues[0].op.c_str(),
                    issues.empty() ? "" : issues[0].reason.c_str());
            fflush(stderr);
            std::lock_guard<std::mutex> lk(gState.mu);
            gState.compiledFallback++;
            return makeErrorDict(5);
        }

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
        cm.htpSupported = true;
        const size_t nSteps = cm.graph.steps.size();
        const size_t nIn    = cm.graph.inputs.size();
        const size_t nOut   = cm.graph.outputs.size();
        const uint64_t outAttrLen = writeCompiledModelAttributes(cm, attrSid, inAttrLen);
        if (gState.models.size() >= 64U && gState.models.find(ph) == gState.models.end()) {
            uint64_t oldestPh = UINT64_MAX;
            for (const auto &kv : gState.models) {
                if (kv.first < oldestPh) oldestPh = kv.first;
            }
            if (oldestPh != UINT64_MAX) {
                gState.models.erase(oldestPh);
                for (auto bit = gState.byHash.begin(); bit != gState.byHash.end();) {
                    if (bit->second == oldestPh) bit = gState.byHash.erase(bit);
                    else ++bit;
                }
            }
        }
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
                if (!fsid || fsz == 0ULL || fsz > 64ULL * 1024ULL * 1024ULL) continue;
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
                } else if (weightBytes.empty() && (isWeightSentinel || strstr(fnBuf, "weight") != nullptr || strstr(fnBuf, ".bin") != nullptr)) {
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
                                                     weightBytes.empty());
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
                        if (gVerbose) {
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
                        } else {
                            okNodes++;
                            valDict[idxKey] = @{
                                @"support": @YES,
                                @"errorMsg": @"",
                            };
                        }
                    }
                    if (!lowered && badNodes == 0U && !graphErr.empty()) {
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
            memcpy(&inCnt, slot.input + 0x03cU, sizeof(inCnt));
            memcpy(&outCnt, slot.input + 0x044U, sizeof(outCnt));
            if (inCnt > 64U) inCnt = 64U;
            if (outCnt > 64U) outCnt = 64U;

            std::vector<uint32_t> inIds, outIds;
            for (uint32_t i = 0U; i < inCnt; ++i) {
                uint32_t sid = 0U;
                memcpy(&sid, slot.input + 0x060U + i * 4U, sizeof(sid));
                inIds.push_back(sid);
            }
            for (uint32_t i = 0U; i < outCnt; ++i) {
                uint32_t sid = 0U;
                memcpy(&sid, slot.input + 0x260U + i * 4U, sizeof(sid));
                outIds.push_back(sid);
            }
            /* Fallback scan if count scalar was 0 */
            if (inIds.empty()) {
                for (uint32_t i = 0U; i < 64U; ++i) {
                    uint32_t sid = 0U;
                    memcpy(&sid, slot.input + 0x060U + i * 4U, sizeof(sid));
                    if (!sid) break;
                    inIds.push_back(sid);
                }
            }
            if (outIds.empty()) {
                for (uint32_t i = 0U; i < 64U; ++i) {
                    uint32_t sid = 0U;
                    memcpy(&sid, slot.input + 0x260U + i * 4U, sizeof(sid));
                    if (!sid) break;
                    outIds.push_back(sid);
                }
            }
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
            {
                std::lock_guard<std::mutex> lk(gState.mu);
                auto it = gState.models.find(ph);
                if (it != gState.models.end()) {
                    ok = executeCompiledModel(it->second, inIds, outIds, &ranOnHtp);
                }
                if (ok) gState.evalOk++;
                else gState.evalErr++;
            }

            if (ok) {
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
    cfg.interfaceVersion  = 3U;
    cfg.boardType         = 0x110ULL;
    cfg.outputSurfaceSize = 0x10000ULL;
    cfg.capabilityMask    = 0x4ULL;
    strlcpy(cfg.architecture, "h16g", sizeof(cfg.architecture));
    strlcpy(cfg.variant, "h16c", sizeof(cfg.variant));

    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--quiet") == 0) gVerbose = false;
        else if (strcmp(argv[i], "--iface-ver") == 0 && i + 1 < argc) cfg.interfaceVersion = static_cast<uint32_t>(strtoul(argv[++i], nullptr, 0));
        else if (strcmp(argv[i], "--cap") == 0 && i + 1 < argc) cfg.capabilityMask = strtoull(argv[++i], nullptr, 0);
        else if (strcmp(argv[i], "--board") == 0 && i + 1 < argc) cfg.boardType = strtoull(argv[++i], nullptr, 0);
        else if (strcmp(argv[i], "--arch") == 0 && i + 1 < argc) strlcpy(cfg.architecture, argv[++i], sizeof(cfg.architecture));
        else if (strcmp(argv[i], "--var") == 0 && i + 1 < argc) strlcpy(cfg.variant, argv[++i], sizeof(cfg.variant));
        else if (strcmp(argv[i], "--idle-release") == 0 && i + 1 < argc) gState.htp.idleReleaseSec = strtod(argv[++i], nullptr);
    }

    signal(SIGINT, onSignal);
    signal(SIGTERM, onSignal);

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

    while (!gStop) {
        uint64_t req[4] = {};
        uint32_t cnt = 4U;
        kr = IOConnectCallScalarMethod(conn, BAN_WAIT_REQ, nullptr, 0U, req, &cnt);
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

        gActiveReq = { conn, id, idx };
        size_t outLen = BAN_OUTPUT_MAX;
        kern_return_t res = dispatchSlot(cid, slot, &outLen);
        gActiveReq = {};
        if (outLen > BAN_OUTPUT_MAX) {
            res = kIOReturnBadArgument;
            outLen = 0;
        }
        std::atomic_thread_fence(std::memory_order_release);

        uint64_t done[4] = { id, idx, static_cast<uint64_t>(outLen), static_cast<uint32_t>(res) };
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
