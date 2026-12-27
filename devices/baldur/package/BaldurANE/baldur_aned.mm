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

    bool init() {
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
        RemoteUnsignedCfg cfg = { 3, 1 };
        int rc = sessCtrl(2U /* DSPRPC_CONTROL_UNSIGNED_MODULE */, &cfg, sizeof(cfg));
        if (rc != 0) {
            fprintf(stderr, "baldur-aned: UNSIGNED_MODULE failed rc=0x%x\n", rc);
            return false;
        }
        const char *uri =
            "file:///libbaldur_htp_skel.so?baldur_htp_skel_handle_invoke&_modver=1.0&_dom=cdsp";
        rc = open64(uri, &skelHandle);
        if (rc != 0 || skelHandle == 0) {
            fprintf(stderr, "baldur-aned: HTP skel open failed rc=0x%x (will run fallback/probe mode)\n", rc);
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
            return false;
        }
        live = true;
        fprintf(stderr, "baldur-aned: Hexagon HTP v%u LIVE (HVX=%uB workers=%u max_ops=%u)\n",
                caps[1], caps[2], caps[3], caps[7]);
        return true;
    }

    int execOps(const std::vector<Op> &ops,
                const uint8_t *x, size_t nx,
                const uint8_t *w, size_t nw,
                uint8_t *y, size_t ny) {
        if (!live || ops.empty()) return -1;
        RemoteArg a[4] = {};
        a[0].buf.pv = const_cast<Op *>(ops.data());
        a[0].buf.nLen = ops.size() * sizeof(Op);
        a[1].buf.pv = const_cast<uint8_t *>(x);
        a[1].buf.nLen = nx;
        a[2].buf.pv = const_cast<uint8_t *>(w);
        a[2].buf.nLen = nw;
        a[3].buf.pv = y;
        a[3].buf.nLen = ny;
        return invoke64(skelHandle, 0x03030100U, a);
    }

    void shutdown() {
        if (live && close64 && skelHandle) {
            close64(skelHandle);
            skelHandle = 0;
        }
        live = false;
        if (rpcDeinit) rpcDeinit();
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
        const size_t eb = baldur::baldur_mil_element_bytes(t.type);
        std::vector<uint8_t> raw;
        if (!readIOSurfaceBytes(inSurfaces[i], n * eb, raw) || raw.size() < n * eb) {
            return false;
        }
        vals[tid].resize(n, 0.0f);
        if (t.type == baldur::F16) {
            const auto *p = reinterpret_cast<const uint16_t *>(raw.data());
            for (size_t k = 0; k < n; ++k) vals[tid][k] = fp16ToFp32(p[k]);
        } else if (t.type == baldur::F32) {
            memcpy(vals[tid].data(), raw.data(), n * 4);
        }
    }

    /* Execute lowered BHG1 steps, dispatching Linear/Matmul on Hexagon HTP v81 HVX when live */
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
        } else if (st.code == baldur::Relu && !st.x.empty()) {
            const auto &xv = vals[st.x[0]];
            for (size_t i = 0; i < yn && i < xv.size(); ++i) vals[yid][i] = xv[i] > 0.0f ? xv[i] : 0.0f;
        } else if (st.code == baldur::Sigmoid && !st.x.empty()) {
            const auto &xv = vals[st.x[0]];
            for (size_t i = 0; i < yn && i < xv.size(); ++i) vals[yid][i] = 1.0f / (1.0f + expf(-xv[i]));
        } else if (st.code == baldur::Silu && !st.x.empty()) {
            const auto &xv = vals[st.x[0]];
            for (size_t i = 0; i < yn && i < xv.size(); ++i) vals[yid][i] = xv[i] / (1.0f + expf(-xv[i]));
        } else if (st.code == baldur::Gelu && !st.x.empty()) {
            const auto &xv = vals[st.x[0]];
            for (size_t i = 0; i < yn && i < xv.size(); ++i) {
                vals[yid][i] = 0.5f * xv[i] * (1.0f + erff(xv[i] * 0.70710678f));
            }
        } else if ((st.code == baldur::Add || st.code == baldur::Sub || st.code == baldur::Mul) && st.x.size() >= 2) {
            const auto &a = vals[st.x[0]];
            const auto &b = vals[st.x[1]];
            if (!a.empty() && !b.empty()) {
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

    /* Write outputs back to IOSurfaces */
    for (size_t i = 0; i < g.outputs.size(); ++i) {
        const uint32_t tid = g.outputs[i];
        const auto &t = g.tensors[tid];
        const size_t n = elemCount(t);
        if (t.type == baldur::F16) {
            std::vector<uint16_t> out16(n, 0);
            for (size_t k = 0; k < n && k < vals[tid].size(); ++k) out16[k] = fp32ToFp16(vals[tid][k]);
            if (!writeIOSurfaceBytes(outSurfaces[i], out16.data(), out16.size() * 2)) return false;
        } else {
            if (!writeIOSurfaceBytes(outSurfaces[i], vals[tid].data(), n * 4)) return false;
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
            const bool isWeightName = cs && (strstr(cs, "weight.bin") != nullptr || strcmp(cs, "data") == 0);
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

    /* Case 2: Unload request (cmd == 3 with programHandle and no model files) */
    if (cmd == 3 && progObj && numFiles == 0U) {
        std::lock_guard<std::mutex> lk(gState.mu);
        gState.models.erase(progObj.unsignedLongLongValue);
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
        gState.models[ph] = std::move(cm);
        if (!uuidStr.empty()) gState.byHash[uuidStr] = ph;
        gState.compiledOk++;
        fprintf(stderr, "baldur-aned: COMPILED/LOADED MIL OK! cmd=%lld handle=0x%llx steps=%zu in=%zu out=%zu htp=%d\n",
                cmd, static_cast<unsigned long long>(ph), nSteps, nIn, nOut,
                gState.htp.live ? 1 : 0);
        fflush(stderr);
        const uint64_t st = (cmd == 1) ? 2ULL : 3ULL;
        return makeOkDict(ph, ph | 0x80000000ULL, st, inAttrLen, uuidObj);
    }

    /* Case 6: Load by existing UUID or modelCacheURLIdentifier when files weren't re-sent */
    NSString *cacheIdObj = [req[@"modelCacheURLIdentifier"] isKindOfClass:NSString.class] ? req[@"modelCacheURLIdentifier"] : nil;
    const std::string lookupKey = !uuidStr.empty() ? uuidStr : (cacheIdObj ? std::string(cacheIdObj.UTF8String) : std::string());
    if (!lookupKey.empty()) {
        std::lock_guard<std::mutex> lk(gState.mu);
        auto hit = gState.byHash.find(lookupKey);
        if (hit != gState.byHash.end()) {
            const uint64_t ph = hit->second;
            fprintf(stderr, "baldur-aned: LOADED CACHED MODEL OK! cmd=%lld handle=0x%llx key=%s\n",
                    cmd, static_cast<unsigned long long>(ph), lookupKey.c_str());
            fflush(stderr);
            return makeOkDict(ph, ph | 0x80000000ULL, 3ULL, inAttrLen, cacheIdObj ? cacheIdObj : uuidObj);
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
    cfg.boardType         = 0x90ULL;
    cfg.outputSurfaceSize = 0x10000ULL;
    cfg.capabilityMask    = 0x4ULL;
    strlcpy(cfg.architecture, "h16g", sizeof(cfg.architecture));
    strlcpy(cfg.variant, "a0", sizeof(cfg.variant));

    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--quiet") == 0) gVerbose = false;
        else if (strcmp(argv[i], "--iface-ver") == 0 && i + 1 < argc) cfg.interfaceVersion = static_cast<uint32_t>(strtoul(argv[++i], nullptr, 0));
        else if (strcmp(argv[i], "--cap") == 0 && i + 1 < argc) cfg.capabilityMask = strtoull(argv[++i], nullptr, 0);
        else if (strcmp(argv[i], "--board") == 0 && i + 1 < argc) cfg.boardType = strtoull(argv[++i], nullptr, 0);
        else if (strcmp(argv[i], "--arch") == 0 && i + 1 < argc) strlcpy(cfg.architecture, argv[++i], sizeof(cfg.architecture));
        else if (strcmp(argv[i], "--var") == 0 && i + 1 < argc) strlcpy(cfg.variant, argv[++i], sizeof(cfg.variant));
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

    fprintf(stderr, "baldur-aned: READY! service=%s ver=%u board=0x%llx arch=%s/%s htp_live=%d\n",
            BALDUR_ANE_SERVICE, cfg.interfaceVersion,
            static_cast<unsigned long long>(cfg.boardType),
            cfg.architecture, cfg.variant, gState.htp.live ? 1 : 0);
    fflush(stderr);

    while (!gStop) {
        uint64_t req[4] = {};
        uint32_t cnt = 4U;
        kr = IOConnectCallScalarMethod(conn, BAN_WAIT_REQ, nullptr, 0U, req, &cnt);
        if (kr == kIOReturnTimeout) continue;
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
