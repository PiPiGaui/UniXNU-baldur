// SPDX-License-Identifier: MIT
// Build with ARC, -I <UniXNU>/drivers/GopFramebuffer and Foundation, Metal, IOKit.
// Run as root for the GOP hand-off. Both test directions use anonymous pages.
// --test-device stops after Metal discovery and device name lookup.
// BALDUR_ROTATE_STARTUP=fd3 sends startup markers to an inherited writable
// regular file on descriptor 3. Driver diagnostics still use stderr.
// BALDUR_ROTATE_STARTUP=1 marks Metal startup and summarizes the six test
// warmups or up to 120 completed handoffs. Exit markers bracket local ARC
// ownership and unmapping, not physical GPU retirement or process exit.
// --test-reverse --compare [--depth=3] benchmarks the original three kernels.
// BALDUR_ROTATE=compare --test-reverse compares tile and tile4 offscreen.
// BALDUR_TEST_SOURCE=managed|always|shared --test-reverse compares known
// CPU modifications with per-submit marking and the original shared import.
// BALDUR_TEST_WRITERS=managed|shared --test-reverse checks CPU/GPU changes.
// BALDUR_ROTATE=tile4 opts in to vectorized tiling. Explicit CLI choices win.
// Live scanout always serializes completion against its one physical buffer.
// The tested A840 NativeMetal V2 device uses adaptive QoS. All other devices
// inherit launch policy. BALDUR_ROTATE_QOS=default, auto or interactive
// explicitly selects inherited, motion-sensitive or continuous interactive QoS.
// BALDUR_ROTATE_TRACE=1 samples the receiving CPU and reports timing after
// COMPLETE_SWAP and cumulative device counters every 120 offers if available.
// BALDUR_ROTATE_CARD=1 plus BALDUR_ROTATE_TRACE=1 samples the default
// panel-window test card on the rotated output. Not a panel latch test.
// BALDUR_ROTATE_TRACE=summary adds statistics for every 600 intervals.
// --test-mirror verifies both DP layouts on anonymous memory. --mirror opts
// into the board's per-swap slot grant when the DP mapping is available.
#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <Metal/Metal.h>
#include <signal.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <pthread.h>
#include <pthread/qos.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/sysctl.h>
#include <time.h>
#include <unistd.h>
#include "NativeGOPWire.h"
#include "BaldurRotationStats.h"
#ifdef BALDUR_NATIVE_STANDALONE
#import "BaldurNativeDevice.h"
#endif

@protocol BaldurRotationCounters <MTLDevice>
- (NSDictionary<NSString *, NSNumber *> *)nmTelemetrySnapshot;
@end

namespace {
constexpr uint32_t W = 3040, H = 1904;
constexpr unsigned interval = 120;
constexpr uint32_t dpMemory = 2, waitMirror = 4;
constexpr size_t slotBytes = 10u << 20, mirrorBytes = 2 * slotBytes;
struct MirrorSwap {
    NGPSwap swap;
    uint32_t layout, slot;
};
static_assert(sizeof(MirrorSwap) == sizeof(NGPSwap) + 8);
static_assert(1920 * 1080 * 4 <= slotBytes && 2304 * 1440 * 3 <= slotBytes);
enum class Kernel { Scalar, Tile, Quad, Tile4, Quad128 };
constexpr Kernel defaultKernel = Kernel::Tile4;
const char *kernelName(Kernel k) {
    if (k == Kernel::Quad128) return "quad128";
    if (k == Kernel::Tile4) return "tile4";
    return k == Kernel::Tile ? "tile" : k == Kernel::Quad ? "quad" : "scalar";
}
bool vectorPitch(Kernel k) { return k == Kernel::Quad || k == Kernel::Quad128 || k == Kernel::Tile4; }
volatile sig_atomic_t stopping;
void stop(int) { stopping = 1; }
uint64_t now() { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }
size_t wholePages(size_t n) {
    const size_t mask = size_t(getpagesize()) - 1;
    return (n + mask) & ~mask;
}

bool hasReverse(const char *args) {
    constexpr char key[] = "tb-land=3", spaces[] = " \t\r\n\v\f";
    while (*args) {
        args += strspn(args, spaces);
        const size_t length = strcspn(args, spaces);
        if (length == sizeof key - 1 && !memcmp(args, key, length)) return true;
        args += length;
    }
    return false;
}

bool reverseBoot() {
    char args[4096] = {};
    size_t length = sizeof args - 1;
    if (sysctlbyname("kern.bootargs", args, &length, nullptr, 0)) {
        perror("rotate: kern.bootargs unavailable, using original direction");
        return false;
    }
    return hasReverse(args);
}

// One thread per physical pixel. The grid is exactly 1904 x 3040.
// A uint load/store preserves all four bytes, including the compositor's alpha.
NSString *const scalarShader = @R"metal(
#include <metal_stdlib>
using namespace metal;
kernel void baldur_rotate(device const uint *src [[buffer(0)]],
                          device uint *dst [[buffer(1)]],
                          constant uint2 &pitch [[buffer(2)]],
                          uint2 p [[thread_position_in_grid]]) {
#ifdef TB_REVERSE
    dst[p.y * pitch.y + p.x] = src[(1903u - p.x) * pitch.x + p.y];
#else
    dst[p.y * pitch.y + p.x] = src[p.x * pitch.x + (3039u - p.y)];
#endif
}
)metal";

// The input group covers 32 columns by 16 rows. Each lane reads four
// pixels in four adjacent 32-wide spans, then writes one pixel in each
// of four 16-wide output spans. A spare column skews shared-memory banks.
NSString *const tileShader = @R"metal(
#include <metal_stdlib>
using namespace metal;
kernel void baldur_rotate(device const uint *src [[buffer(0)]],
                          device uint *dst [[buffer(1)]],
                          constant uint2 &pitch [[buffer(2)]],
                          uint2 p [[thread_position_in_grid]]) {
    threadgroup uint tile[16 * 33];
    const uint x = p.x & 31u, y = p.y & 3u;
    const uint bx = p.x - x, by = (p.y - y) * 4u;
    for (uint j = 0; j < 16; j += 4)
        tile[(y + j) * 33u + x] = src[(by + y + j) * pitch.x + p.x];
    threadgroup_barrier(mem_flags::mem_threadgroup);
    const uint ox = x & 15u, oy = y * 2u + (x >> 4);
    for (uint j = 0; j < 32; j += 8) {
#ifdef TB_REVERSE
        dst[(bx + oy + j) * pitch.y + 1888u - by + ox] =
            tile[(15u - ox) * 33u + oy + j];
#else
        dst[(3008u - bx + oy + j) * pitch.y + by + ox] =
            tile[ox * 33u + 31u - oy - j];
#endif
    }
}
)metal";

// Same 32x16 pixels and 128 threads as tile. A lane reads one group of four
// adjacent BGRA pixels, then stores four adjacent pixels in the rotated image.
// No scratch surface, format conversion or per-frame import is introduced.
// This changes access granularity, not the 8 bytes/pixel of logical traffic.
NSString *const tile4Shader = @R"metal(
#include <metal_stdlib>
using namespace metal;
// For rows 4n..4n+3 the starts are 136n + {0,34,69,103} words. With 32
// interleaved banks, both the 8x4 scatter and the 4x8 gather touch all 32
// banks for each component. Correctness does not depend on the bank count.
inline uint rowStart(uint r) { return r * 34u + ((r >> 1) & 1u); }
kernel void baldur_rotate(device const uint4 *src [[buffer(0)]],
                          device uint4 *dst [[buffer(1)]],
                          constant uint2 &pitch [[buffer(2)]],
                          uint2 p [[thread_position_in_grid]]) {
    threadgroup uint tile[16 * 34];
    const uint x = p.x & 31u, y = p.y & 3u;
    const uint bx = p.x - x, by = (p.y - y) * 4u;
    const uint ix = x & 7u, iy = y * 4u + (x >> 3);
    const uint4 v = src[(by + iy) * (pitch.x >> 2) + (bx >> 2) + ix];
    const uint base = rowStart(iy) + 4u * ix;
    tile[base] = v.x; tile[base+1u] = v.y;
    tile[base+2u] = v.z; tile[base+3u] = v.w;
    threadgroup_barrier(mem_flags::mem_threadgroup);

    const uint ox = x & 3u, oy = y * 8u + (x >> 2);
#ifdef TB_REVERSE
    const uint first = rowStart((3u - ox) * 4u) + oy;
    const uint outIndex = (bx + oy) * (pitch.y >> 2) + ((1888u - by) >> 2) + ox;
    dst[outIndex] = uint4(tile[first+103u], tile[first+69u], tile[first+34u], tile[first]);
#else
    const uint first = rowStart(ox * 4u) + 31u - oy;
    const uint outIndex = (3008u - bx + oy) * (pitch.y >> 2) + (by >> 2) + ox;
    dst[outIndex] = uint4(tile[first], tile[first+34u], tile[first+69u], tile[first+103u]);
#endif
}
)metal";

// Register-only 4x4 transpose. Four vector loads and stores per invocation.
// This variant does not require shared memory or a threadgroup barrier.
NSString *const quadShader = @R"metal(
#include <metal_stdlib>
using namespace metal;
kernel void baldur_rotate(device const uint4 *src [[buffer(0)]],
                          device uint4 *dst [[buffer(1)]],
                          constant uint2 &pitch [[buffer(2)]],
                          uint2 p [[thread_position_in_grid]]) {
#ifdef TB_QUAD128
    // The last 8x16 group has twelve live rows. No barrier in this kernel.
    if (p.y >= 476u) return;
#endif
    const uint sp = pitch.x >> 2, dp = pitch.y >> 2;
    const uint base = p.y * 4u * sp + p.x;
    const uint4 a = src[base], b = src[base + sp];
    const uint4 c = src[base + 2u * sp], d = src[base + 3u * sp];
#ifdef TB_REVERSE
    const uint outBase = p.x * 4u * dp + 475u - p.y;
    dst[outBase]           = uint4(d.x, c.x, b.x, a.x);
    dst[outBase + dp]      = uint4(d.y, c.y, b.y, a.y);
    dst[outBase + 2u * dp] = uint4(d.z, c.z, b.z, a.z);
    dst[outBase + 3u * dp] = uint4(d.w, c.w, b.w, a.w);
#else
    const uint outBase = (3036u - p.x * 4u) * dp + p.y;
    dst[outBase]           = uint4(a.w, b.w, c.w, d.w);
    dst[outBase + dp]      = uint4(a.z, b.z, c.z, d.z);
    dst[outBase + 2u * dp] = uint4(a.y, b.y, c.y, d.y);
    dst[outBase + 3u * dp] = uint4(a.x, b.x, c.x, d.x);
#endif
}
)metal";

// Both kernels read the same unrotated desktop as baldur_rotate. The output
// offset is in words from the start of the two-slot mapping. Sample pixel
// centres using the integer mapping used by BaldurDpMirror.inc.
NSString *const mirrorShader = @R"metal(
#include <metal_stdlib>
using namespace metal;
kernel void dp_1080(device const uint *src [[buffer(0)]],
                    device uint *dst [[buffer(1)]],
                    constant uint2 &args [[buffer(2)]],
                    uint2 p [[thread_position_in_grid]]) {
    uint pixel = 0xff000000u;
    if (p.x >= 98u && p.x < 1822u) {
        const uint x = ((p.x - 98u) * 2u + 1u) * 3040u / 3448u;
        const uint y = (p.y * 2u + 1u) * 1904u / 2160u;
        pixel = src[y * args.x + x];
    }
    dst[args.y + p.y * 1920u + p.x] = pixel;
}
inline uint dp_sample(device const uint *src, uint row, uint x) {
    if (x < 2u || x >= 2302u) return 0u;
    return src[row + ((x - 2u) * 2u + 1u) * 3040u / 4600u];
}
kernel void dp_1440(device const uint *src [[buffer(0)]],
                    device uint *dst [[buffer(1)]],
                    constant uint2 &args [[buffer(2)]],
                    uint2 p [[thread_position_in_grid]]) {
    const uint x = p.x * 4u;
    const uint row = ((p.y * 2u + 1u) * 1904u / 2880u) * args.x;
    const uint a = dp_sample(src, row, x);
    const uint b = dp_sample(src, row, x + 1u);
    const uint c = dp_sample(src, row, x + 2u);
    const uint d = dp_sample(src, row, x + 3u);
    const uint base = args.y + (p.y * 576u + p.x) * 3u;
    dst[base] = (a & 0xffffffu) | (b << 24u);
    dst[base + 1u] = ((b >> 8u) & 0xffffu) | (c << 16u);
    dst[base + 2u] = ((c >> 16u) & 255u) | (d << 8u);
}
)metal";

bool validPlane(uint64_t address, uint64_t bytes, uint64_t pitch, uint32_t w, uint32_t h) {
    return address && !(address % getpagesize()) && pitch >= uint64_t(w) * 4 && !(pitch & 3) &&
           bytes <= UINT32_MAX && pitch <= bytes / h;
}

// Report intervals between receiving rotation requests, not hardware scanout.
// Keep idle and failed periods visible so callers can isolate steady runs.
// No extra waits or per-command profiling when only "summary" is selected.
struct OfferIntervals {
    static constexpr unsigned count = 600;
    struct Sample { uint64_t time, sequence; size_t core; bool ok, audit, dp; } prev{};
    uint64_t gaps[count], start = 0;
    unsigned n = 0, jumps = 0, idle = 0, over16 = 0, over48 = 0;
    unsigned prime = 0, unknown = 0, failed = 0, audited = 0, dp = 0;

    void reset(uint64_t t) {
        start = t;
        n = jumps = idle = over16 = over48 = 0;
        prime = unknown = failed = audited = dp = 0;
    }

    void add(uint64_t t, const MirrorSwap &frame, size_t core, bool ok, bool audit) {
        // Each interval [from,to) starts with the request that did the work.
        const Sample a = prev;
        prev = {t, frame.swap.sequence, core, ok, audit, frame.layout != 0};
        if (!a.time || t <= a.time) { reset(t); return; }
        const uint64_t gap = t - a.time;
        gaps[n++] = gap;
        jumps += prev.sequence != a.sequence + 1;
        idle += gap > 100000000;
        over16 += gap > 16700000;
        over48 += gap >= 48000000;
        prime += a.core == 6 || a.core == 7;
        unknown += a.core >= 8;
        failed += !a.ok;
        audited += a.audit;
        dp += a.dp;
        if (n != count) return;
        qsort(gaps, count, sizeof(gaps[0]), [](const void *a, const void *b) {
            const uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
            return (x > y) - (x < y);
        });
        uint64_t slow = 0;
        for (unsigned i = count - count/100; i < count; ++i) slow += gaps[i];
        fprintf(stderr, "rotate: intervals n=%u from=%llu to=%llu seq=%llu rate=%.2f low1=%.2f "
                "p50_us=%llu p95_us=%llu p99_us=%llu max_us=%llu over16_7ms=%u over48ms=%u "
                "idle100=%u jumps=%u failed=%u audited=%u dp=%u prime=%u unknown=%u\n",
                n, start, t, prev.sequence, 1.e9*n/(t-start), 1.e9*(count/100)/slow,
                gaps[count/2-1]/1000, gaps[count*95/100-1]/1000,
                gaps[count*99/100-1]/1000, gaps[count-1]/1000,
                over16, over48, idle, jumps, failed, audited, dp, prime, unknown);
        reset(t);
    }
};

// Diagnostic for baldur-metal-check panel-window at 2x in the default
// 1520x828 pt work area. Return the left and bottom edges in landscape
// pixels from the top left. Read only while we own the current output.
struct CardEdges {
    int left = -1, bottom = -1;
};

template<class Blue>
CardEdges locateCard(Blue blue) {
    // The test window moves in whole points. At y=920 the background
    // spans all vertical positions, but a white label can interrupt it.
    // Split at 256 pt first, so hits are in the left 486 px of the card.
    int lo = 14, hi = 670;
    for (int m = 256; lo < hi; m = (lo + hi) / 2) {
        if (blue(2*m+1, 920)) hi = m;
        else lo = m+1;
    }
    const int x = 2*lo;
    // The bottom falls between 512 and 873 pt. Stay clear of the
    // rounded corners and the central label.
    lo = 512;
    hi = 873;
    while (lo < hi) {
        const int m = (lo + hi) / 2;
        if (blue(x+96, 2*m)) lo = m+1;
        else hi = m;
    }
    const int b = 2*lo;
    // Check both sides of each edge before accepting a position. The
    // solid content is 1670 x 910 px inside a one-pixel border.
    if (blue(x-5,1000) || !blue(x+5,1000) || !blue(x+1667,1000) || blue(x+1677,1000) ||
        !blue(x+1576,b-5) || blue(x+1576,b+5) || !blue(x+96,b-906) || blue(x+96,b-916))
        return {};
    return {x,b};
}

CardEdges readCard(const volatile uint32_t *out, size_t pitch, bool reverse) {
    return locateCard([&](unsigned x, unsigned y) {
        const uint32_t c = out[reverse ? x*pitch + H-1-y : (W-1-x)*pitch + y];
        // Approximate sRGB (.07, .17, .24). Never record the sampled colors.
        return abs(int((c>>16)&255)-18) <= 8 && abs(int((c>>8)&255)-43) <= 8 &&
               abs(int(c&255)-61) <= 8;
    });
}

// Wall times in CLOCK_UPTIME_RAW ns, CPU deltas in thread ns.
// NativeMetal's timestamps describe host-side submit and completion events,
// including prior GPU work.
// Never add scheduled handlers or waits to collect them.
struct RotationTrace {
    size_t core;
    uint64_t poll, sourced, commit, returned, ready;
    uint64_t commitCPU, returnedCPU, readyCPU, notifyCPU, doneCPU;
    id<MTLCommandBuffer> command;

    static void counters(id<MTLDevice> device, uint64_t frames) {
        if (![device respondsToSelector:@selector(nmTelemetrySnapshot)]) return;
        @try {
            NSDictionary *s = [(id<BaldurRotationCounters>)device nmTelemetrySnapshot];
            if (!s[@"submit_count"]) return;
            fprintf(stderr, "rotate: counters frames=%llu submitted=%llu completed=%llu inline=%llu "
                    "queued=%llu cleanCalls=%llu cleanBytes=%llu invalidateCalls=%llu invalidateBytes=%llu\n",
                    frames, [s[@"submit_count"] unsignedLongLongValue], [s[@"completed_count"] unsignedLongLongValue],
                    [s[@"inline_submit_count"] unsignedLongLongValue], [s[@"queued_submit_count"] unsignedLongLongValue],
                    [s[@"cache_clean_calls"] unsignedLongLongValue], [s[@"cache_clean_bytes"] unsignedLongLongValue],
                    [s[@"cache_invalidate_calls"] unsignedLongLongValue], [s[@"cache_invalidate_bytes"] unsignedLongLongValue]);
        } @catch (NSException *) {
            // No device counters on some versions. Keep the ordinary swap path.
        }
    }

    void report(const MirrorSwap &frame, bool ok, bool audited, uint64_t start,
                uint64_t notify, uint64_t done) const {
        uint64_t worker = 0, queued = 0, finished = 0;
        @try {
            if (ok && [command respondsToSelector:@selector(kernelStartTime)] &&
                [command respondsToSelector:@selector(kernelEndTime)] &&
                [command respondsToSelector:@selector(GPUEndTime)]) {
                const double a = command.kernelStartTime * 1e9;
                const double b = command.kernelEndTime * 1e9;
                const double c = command.GPUEndTime * 1e9;
                if (commit && commit <= a && a <= b && b <= c && c <= ready) {
                    worker = uint64_t(a + .5);
                    queued = uint64_t(b + .5);
                    finished = uint64_t(c + .5);
                }
            }
        } @catch (NSException *) {
            // Optional selectors can be unavailable on the compatibility driver.
        }
        fprintf(stderr, "rotate: trace seq=%llu dp=%u ok=%d audit=%d poll=%llu start=%llu commit=%llu "
                "returned=%llu ready=%llu notify=%llu done=%llu worker=%llu queued=%llu finished=%llu "
                "cpuCommit=%llu cpuWait=%llu cpuNotify=%llu core=%zu\n",
                frame.swap.sequence, frame.layout, int(ok), int(audited), poll, start, commit,
                returned, ready, notify, done, worker, queued, finished,
                returnedCPU >= commitCPU ? returnedCPU - commitCPU : 0,
                readyCPU >= returnedCPU ? readyCPU - returnedCPU : 0,
                doneCPU >= notifyCPU ? doneCPU - notifyCPU : 0, core);
    }
};

// Keep the startup breadcrumb independent of Foundation and stdio locks.
// Diagnostic only. A missing line does not prove where the process stopped.
struct StartupTrace {
    static int descriptor() {
        static const int value = [] {
            const char *flag = getenv("BALDUR_ROTATE_STARTUP");
            if (flag && !strcmp(flag, "fd3")) {
                // Resolve once at entry. Never borrow a file opened later by Metal.
                struct stat st{};
                const int mode = fcntl(3, F_GETFL);
                if (mode < 0 || (mode & O_ACCMODE) == O_RDONLY ||
                    fstat(3, &st) || !S_ISREG(st.st_mode)) return -2;
                return 3;
            }
            return flag && !strcmp(flag, "1") ? STDERR_FILENO : -1;
        }();
        return value;
    }
    static bool requested() { return descriptor() >= 0; }
    bool enabled = requested();
    void mark(const char *stage) const {
        if (!enabled) return;
        char line[128];
        const int n = snprintf(line, sizeof line, "rotate: startup t=%llu stage=%s\n", now(), stage);
        if (n > 0 && size_t(n) < sizeof line) (void)write(descriptor(), line, size_t(n));
    }
};

// Keep only scalar totals and one complete slowest sample. The six disjoint
// wall intervals span receipt to handoff, excluding the wait for work. Source
// includes validation and lookup. Post includes any optional output sampling.
// Thread CPU time overlaps commit and is never added to the wall intervals.
struct StartupWindow {
    uint64_t sums[6] = {}, worst[6] = {};
    uint64_t total = 0, peak = 0, imports = 0, cpuCommit = 0, peakCPU = 0;
    unsigned count = 0, failed = 0, invalid = 0, slow16 = 0, slow48 = 0;
    unsigned slowImports = 0, peakFrame = 0, peakImport = 0;

    void add(const RotationTrace &t, bool ok, uint64_t imported, uint64_t begin,
             uint64_t notify, uint64_t done) {
        ++count;
        const bool newImport = imported != imports;
        imports = imported;
        if (!ok) { ++failed; return; }
        const uint64_t mark[] = {begin, t.sourced, t.commit, t.returned, t.ready, notify, done};
        for (unsigned i = 0; i < 6; ++i)
            if (mark[i + 1] < mark[i]) { ++invalid; return; }
        const uint64_t ns = done - begin;
        const uint64_t cpu = t.returnedCPU >= t.commitCPU ? t.returnedCPU - t.commitCPU : 0;
        total += ns;
        cpuCommit += cpu;
        if (ns >= 16000000) { ++slow16; slowImports += newImport; }
        if (ns >= 48000000) ++slow48;
        for (unsigned i = 0; i < 6; ++i) {
            sums[i] += mark[i + 1] - mark[i];
            if (ns > peak) worst[i] = mark[i + 1] - mark[i];
        }
        if (ns > peak) {
            peak = ns;
            peakCPU = cpu;
            peakFrame = count;
            peakImport = newImport;
        }
    }

    void report(const char *phase) const {
        fprintf(stderr, "rotate: startup-window phase=%s n=%u failed=%u invalid=%u imports=%llu "
                "ge16=%u ge48=%u ge16_import=%u total_ns=%llu source_encode_commit_wait_post_ack_ns="
                "%llu/%llu/%llu/%llu/%llu/%llu cpu_commit_ns=%llu "
                "peak_frame=%u peak_import=%u peak_ns=%llu peak_parts_ns=%llu/%llu/%llu/%llu/%llu/%llu "
                "peak_cpu_commit_ns=%llu\n",
                phase, count, failed, invalid, imports, slow16, slow48, slowImports, total,
                sums[0], sums[1], sums[2], sums[3], sums[4], sums[5], cpuCommit,
                peakFrame, peakImport, peak, worst[0], worst[1], worst[2], worst[3], worst[4], worst[5], peakCPU);
    }
};

// A separate lifetime from the 120-frame timing window. No Objective-C
// references here. Reverse destruction order brackets the original ARC
// fields without releasing resources early or adding any waits.
struct ExitTrace {
    const char *stage;
    const StartupWindow *partial = nullptr;
    ~ExitTrace() {
        if (!StartupTrace::requested()) return;
        StartupTrace{}.mark(stage);
        if (partial && partial->count < interval) partial->report("service-partial");
    }
};

struct Rotator {
    ExitTrace released{"rotator-fields-released"};
    StartupTrace startup;
    id<MTLDevice> device;
    id<MTLCommandQueue> queue;
    id<MTLComputePipelineState> pipeline;
    id<MTLBuffer> target;
    id<MTLComputePipelineState> dp[2] = {};
    id<MTLBuffer> slots;
    uint32_t dstPitch = 0;
    Kernel kernel = defaultKernel;
    // The presenter keeps six task mappings. Retain all six GPU imports so
    // triple-buffered WindowServer surfaces never thrash the import cache.
    struct Entry {
        uint32_t mapping;
        uint64_t address, bytes, used;
        id<MTLBuffer> buffer;
    } sources[6] = {};
    ExitTrace releasing{"rotator-fields-releasing"};
    uint64_t serial = 0, imports = 0;

    bool discover(NSString * __strong &label) {
#ifdef BALDUR_NATIVE_STANDALONE
        // Test one frontend in a fresh process, never replace the system driver.
        if (const char *path = getenv("BALDUR_NATIVE_BUNDLE")) {
            startup.mark("standalone-device");
            id<MTLDevice> native = nil;
            auto mark = [](const char *stage) { StartupTrace{}.mark(stage); };
            if (baldurOpenNative([NSString stringWithUTF8String:path], &native,
                                 startup.enabled ? +mark : nullptr)) return false;
            device = native;
        } else
#endif
        {
            startup.mark("system-device");
            device = MTLCreateSystemDefaultDevice();
        }
        startup.mark("device-return");
        if (!device) { fprintf(stderr, "rotate: no Metal device\n"); return false; }
        label = device.name;
        startup.mark("device-label-return");
        return true;
    }

    bool start(uint64_t address, uint64_t bytes, uint64_t stride, bool reverse, Kernel chosen) {
        kernel = chosen;
        if (!validPlane(address, bytes, stride, H, W) || (vectorPitch(kernel) && (stride & 15))) return false;
        NSString *name = nil;
        if (!discover(name)) return false;
        const char *deviceName = name.UTF8String;
        startup.mark("device-name");
        fprintf(stderr, "rotate: %s kernel=%s page=%d panel=%ux%u stride=%llu direction=%s\n",
                deviceName ? deviceName : "unknown", kernelName(kernel), getpagesize(), H, W, stride,
                reverse ? "reverse (tb-land=3)" : "original (tb-land=1)");
        NSError *error = nil;
        NSString *shader = kernel == Kernel::Tile4 ? tile4Shader : kernel == Kernel::Tile ? tileShader :
                           (kernel == Kernel::Quad || kernel == Kernel::Quad128) ? quadShader : scalarShader;
        if (kernel == Kernel::Quad128)
            shader = [@"#define TB_QUAD128 1\n" stringByAppendingString:shader];
        NSString *program = reverse ? [@"#define TB_REVERSE 1\n" stringByAppendingString:shader] : shader;
        startup.mark("compile");
        id<MTLLibrary> library = [device newLibraryWithSource:program options:nil error:&error];
        startup.mark("function");
        id<MTLFunction> function = [library newFunctionWithName:@"baldur_rotate"];
        startup.mark("pipeline");
        if (function) pipeline = [device newComputePipelineStateWithFunction:function error:&error];
        startup.mark("queue");
        queue = [device newCommandQueue];
        if (!pipeline || pipeline.maxTotalThreadsPerThreadgroup < (kernel == Kernel::Quad ? 32u : 128u) || !queue) {
            fprintf(stderr, "rotate: compute unavailable: %s\n", error ? error.description.UTF8String : "pipeline/queue");
            return false;
        }
        startup.mark("import");
        target = [device newBufferWithBytesNoCopy:(void *)address length:wholePages(bytes)
                                         options:MTLResourceStorageModeShared deallocator:nil];
        if (!target) { fprintf(stderr, "rotate: scanout import failed (%llu bytes)\n", bytes); return false; }
        startup.mark("ready");
        dstPitch = uint32_t(stride / 4);
        return true;
    }

    bool startMirror(uint64_t address) {
        if (!address || address % getpagesize()) return false;
        NSError *error = nil;
        id<MTLLibrary> library = [device newLibraryWithSource:mirrorShader options:nil error:&error];
        for (unsigned i = 0; i < 2; ++i) {
            id<MTLFunction> fn = [library newFunctionWithName:(i ? @"dp_1440" : @"dp_1080")];
            if (fn) dp[i] = [device newComputePipelineStateWithFunction:fn error:&error];
            if (!dp[i] || dp[i].maxTotalThreadsPerThreadgroup < 128u) {
                fprintf(stderr, "rotate: DP pipeline %u failed: %s\n", i + 1,
                        error ? error.description.UTF8String : "compute unavailable");
                return false;
            }
        }
        slots = [device newBufferWithBytesNoCopy:(void *)address length:mirrorBytes
                                         options:MTLResourceStorageModeShared deallocator:nil];
        return slots != nil;
    }

    // Set only by offscreen tests with explicit producer ownership.
    bool managedTest = false;
    id<MTLBuffer> source(const NGPSwap &s) {
        Entry *victim = sources;
        for (auto &e : sources) {
            if (s.reserved && e.mapping == s.reserved && e.address == s.address && e.bytes == s.bytes) {
                e.used = ++serial;
                return e.buffer;
            }
            if (e.used < victim->used) victim = &e;
        }
        id<MTLBuffer> buffer = [device newBufferWithBytesNoCopy:(void *)s.address length:wholePages(s.bytes)
                                                       options:(managedTest ? MTLResourceStorageModeManaged :
                                                                MTLResourceStorageModeShared) deallocator:nil];
        if (managedTest && buffer) [buffer didModifyRange:NSMakeRange(0,s.bytes)];
        if (buffer) {
            ++imports;
            if (s.reserved) *victim = {s.reserved, s.address, s.bytes, ++serial, buffer};
        }
        return buffer;
    }

    id<MTLCommandBuffer> submit(const NGPSwap &s, id<MTLBuffer> output, uint32_t layout = 0,
                               uint32_t slot = 0, RotationTrace *trace = nullptr) {
        if (s.width != W || s.height != H || s.format != NGP_BGRX8888 ||
            !validPlane(s.address, s.bytes, s.stride, W, H) || !output ||
            (vectorPitch(kernel) && (s.stride & 15))) return nil;
        id<MTLBuffer> src = source(s);
        if (trace) trace->sourced = now();
        if (!src) return nil;
        id<MTLCommandBuffer> command = [queue commandBuffer];
        id<MTLComputeCommandEncoder> encoder = [command computeCommandEncoder];
        if (!encoder) return nil;
        const uint32_t pitch[] = {uint32_t(s.stride / 4), dstPitch};
        [encoder setComputePipelineState:pipeline];
        [encoder setBuffer:src offset:0 atIndex:0];
        [encoder setBuffer:output offset:0 atIndex:1];
        [encoder setBytes:pitch length:sizeof pitch atIndex:2];
        static_assert(H % 16 == 0 && W % 32 == 0);
        if (kernel == Kernel::Scalar) {
            [encoder dispatchThreadgroups:MTLSizeMake(H / 16, W / 8, 1) threadsPerThreadgroup:MTLSizeMake(16, 8, 1)];
        } else if (kernel == Kernel::Quad128) {
            static_assert(H / 4 == 476);
            [encoder dispatchThreadgroups:MTLSizeMake(W / 32, (H + 63) / 64, 1)
                    threadsPerThreadgroup:MTLSizeMake(8, 16, 1)];
        } else {
            [encoder dispatchThreadgroups:MTLSizeMake(W / 32, H / 16, 1)
                    threadsPerThreadgroup:MTLSizeMake(kernel == Kernel::Quad ? 8 : 32, 4, 1)];
        }
        [encoder endEncoding];
        if (layout) {
            if (!slots || layout > 2 || slot > 1 || !dp[layout - 1]) return nil;
            id<MTLComputeCommandEncoder> scale = [command computeCommandEncoder];
            if (!scale) return nil;
            const uint32_t args[] = {pitch[0], uint32_t(slot * slotBytes / 4)};
            [scale setComputePipelineState:dp[layout - 1]];
            [scale setBuffer:src offset:0 atIndex:0];
            [scale setBuffer:slots offset:0 atIndex:1];
            [scale setBytes:args length:sizeof args atIndex:2];
            const MTLSize groups = layout == 1 ? MTLSizeMake(1920 / 16, 1080 / 8, 1) :
                                                 MTLSizeMake(2304 / 4 / 16, 1440 / 8, 1);
            [scale dispatchThreadgroups:groups threadsPerThreadgroup:MTLSizeMake(16, 8, 1)];
            [scale endEncoding];
        }
        if (trace) {
            trace->commitCPU = clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID);
            trace->commit = now();
        }
        [command commit];
        if (trace) {
            trace->returned = now();
            trace->returnedCPU = clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID);
        }
        return command;
    }

    static bool complete(id<MTLCommandBuffer> command) {
        if (!command) return false;
        [command waitUntilCompleted];
        if (command.status == MTLCommandBufferStatusCompleted) return true;
        fprintf(stderr, "rotate: command failed: %s\n", command.error.description.UTF8String);
        return false;
    }

    bool run(const MirrorSwap &frame, RotationTrace *trace = nullptr) {
        auto command = submit(frame.swap, target, frame.layout, frame.slot, trace);
        const bool ok = complete(command);
        if (trace) {
            trace->ready = now();
            trace->readyCPU = clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID);
            trace->command = command;
        }
        return ok;
    }
};

// Each in-flight command owns a separate input, output, and import ID.
// Destroy Metal resources before unmapping even if a validation fails.
struct TestPages {
    uint32_t *src = nullptr, *dst = nullptr;
    uint32_t salt = 0;
    uint8_t *mirror = nullptr;
    size_t srcBytes = 0, dstBytes = 0;
    NGPSwap swap{};
    static constexpr size_t sp = W + 32;

    ~TestPages() {
        if (!src && !dst && !mirror) return;
        StartupTrace trace;
        trace.mark("test-unmap");
        if (src && src != MAP_FAILED) munmap(src, wholePages(srcBytes));
        if (dst && dst != MAP_FAILED) munmap(dst, wholePages(dstBytes));
        if (mirror && mirror != MAP_FAILED) munmap(mirror, mirrorBytes);
        trace.mark("test-unmap-return");
    }
    uint32_t pattern(size_t i) const {
        return uint32_t(i) * 0x9e3779b1u + salt + 0x107f0081u + 0x10007u * (swap.reserved - 1u);
    }
    bool init(size_t dp, unsigned slot) {
        auto pages = [](size_t bytes) {
            return (uint32_t *)mmap(nullptr, wholePages(bytes), PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
        };
        srcBytes = sp * H * 4;
        dstBytes = dp * W * 4;
        src = pages(srcBytes);
        dst = pages(dstBytes);
        if (src == MAP_FAILED || dst == MAP_FAILED) { perror("rotate: mmap"); return false; }
        swap = {slot + 1u, uintptr_t(src), srcBytes, sp * 4, W, H, NGP_BGRX8888, slot + 1u};
        for (size_t i = 0; i < wholePages(srcBytes) / 4; ++i) src[i] = pattern(i);
        memset(dst, 0x5a, wholePages(dstBytes));
        return true;
    }
    size_t check(bool reverse, size_t dp) const {
        size_t errors = 0;
        for (size_t y = 0; y < H; ++y) for (size_t x = 0; x < W; ++x) {
            const size_t index = reverse ? x * dp + H - 1 - y : (W - 1 - x) * dp + y;
            const uint32_t actual = dst[index], expected = pattern(y * sp + x);
            if (actual != expected && ++errors == 1)
                fprintf(stderr, "rotate: src %zu,%zu expected=%08x actual=%08x\n", x, y, expected, actual);
        }
        for (size_t r = 0; r < W; ++r) for (size_t x = H; x < dp; ++x)
            if (dst[r * dp + x] != 0x5a5a5a5au) ++errors;
        for (size_t i = dp * W; i < wholePages(dstBytes) / 4; ++i)
            if (dst[i] != 0x5a5a5a5au) ++errors;
        for (size_t i = 0; i < wholePages(srcBytes) / 4; ++i)
            if (src[i] != pattern(i)) ++errors;
        return errors;
    }
};

// Alternate known writers on an anonymous input. Full overwritten rows
// include padding. Check every destination pixel after *each* completion,
// not just the last one. Never import a live WindowServer surface here.
int testWriters(bool reverse, Kernel kernel, bool managed) {
    TestPages page;
    if (!page.init(H,0)) return 1;
    ExitTrace pool{"test-pool-return"};
    @autoreleasepool {
        Rotator gpu{};
        gpu.managedTest = managed;
        if (!gpu.start(uintptr_t(page.dst),page.dstBytes,H*4,reverse,kernel)) return 1;
        id<MTLBuffer> input = gpu.source(page.swap);
        if (!input) return 1;
        NSError *err = nil;
        NSString *code = @R"metal(
#include <metal_stdlib>
using namespace metal;
kernel void pattern(device uint *p [[buffer(0)]],
                    constant uint &seed [[buffer(1)]],
                    uint i [[thread_position_in_grid]]) {
    p[i] = i * 0x9e3779b1u + seed;
}
)metal";
        id<MTLLibrary> lib = [gpu.device newLibraryWithSource:code options:nil error:&err];
        id<MTLFunction> fn = [lib newFunctionWithName:@"pattern"];
        id<MTLComputePipelineState> fill = fn ?
            [gpu.device newComputePipelineStateWithFunction:fn error:&err] : nil;
        if (!fill || fill.maxTotalThreadsPerThreadgroup < 128) {
            fprintf(stderr,"rotate: producer unavailable: %s\n",err ? err.description.UTF8String : "pipeline");
            return 1;
        }
        static_assert((TestPages::sp*H)%128==0);
        constexpr uint32_t frames = 12;
        uint64_t errors = 0;
        for (uint32_t f=0;f<frames;++f) @autoreleasepool {
            const uint32_t seed = 0x31008712u + f * 0xe6ac57d3u;
            const bool cpu = f%3==0;
            if (cpu) {
                for (uint32_t i=0;i<TestPages::sp*H;++i) page.src[i]=i*0x9e3779b1u+seed;
                if (managed) [input didModifyRange:NSMakeRange(0,page.srcBytes)];
            } else {
                id<MTLCommandBuffer> cb = [gpu.queue commandBuffer];
                id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
                if (!enc) return 1;
                [enc setComputePipelineState:fill];
                [enc setBuffer:input offset:0 atIndex:0];
                [enc setBytes:&seed length:sizeof(seed) atIndex:1];
                [enc dispatchThreadgroups:MTLSizeMake(TestPages::sp*H/128,1,1)
                    threadsPerThreadgroup:MTLSizeMake(128,1,1)];
                [enc endEncoding];
                [cb commit];
                if (!Rotator::complete(cb)) return 1;
            }
            if (!Rotator::complete(gpu.submit(page.swap,gpu.target))) return 1;
            uint64_t bad = 0;
            for (uint32_t x=0;x<W;++x) for (uint32_t y=0;y<H;++y) {
                const uint32_t idx = reverse ? x*H+H-1-y : (W-1-x)*H+y;
                const uint32_t expected = uint32_t(y*TestPages::sp+x)*0x9e3779b1u+seed;
                if (page.dst[idx]!=expected) ++bad;
            }
            if (bad) fprintf(stderr,"rotate: writer frame=%u cpu=%d bad=%llu\n",f,int(cpu),bad);
            errors+=bad;
        }
        fprintf(stderr,"rotate: writers managed=%d reverse=%d frames=%u pixels=%u errors=%llu imports=%llu\n",
                int(managed),int(reverse),frames,frames*W*H,errors,gpu.imports);
        return errors || gpu.imports!=1 ? 1 : 0;
    }
}

int testPlane(bool reverse, Kernel kernel, size_t dp, unsigned frames, unsigned depth) {
    StartupTrace{}.mark(dp == H ? "test-panel" : "test-padded");
    TestPages plane[3];
    for (unsigned i = 0; i < depth; ++i) if (!plane[i].init(dp, i)) return 1;
    ExitTrace pool{"test-pool-return"};
    @autoreleasepool {
        Rotator gpu{};
        if (!gpu.start(uintptr_t(plane[0].dst), plane[0].dstBytes, dp * 4, reverse, kernel)) return 1;
        // Only these anonymous test pages have a known CPU writer. A live
        // compositor surface can change outside this process.
        const char *testMode = getenv("BALDUR_TEST_SOURCE");
        if (testMode && strcmp(testMode,"shared") && strcmp(testMode,"always") && strcmp(testMode,"managed")) return 2;
        const bool always = testMode && !strcmp(testMode, "always");
        gpu.managedTest = always || (testMode && !strcmp(testMode, "managed"));
        fprintf(stderr, "test-source %s\n",gpu.managedTest ? (always?"always":"managed") : "shared");
        id<MTLBuffer> targets[3] = {gpu.target, nil, nil};
        for (unsigned i = 1; i < depth; ++i) {
            targets[i] = [gpu.device newBufferWithBytesNoCopy:plane[i].dst length:wholePages(plane[i].dstBytes)
                                                       options:MTLResourceStorageModeShared deallocator:nil];
            if (!targets[i]) return 1;
        }
        // Compile, import all mappings, and warm the queue before starting the clock.
        StartupWindow warmup;
        gpu.startup.mark("warmup");
        for (unsigned i = 0; i < 6; ++i) @autoreleasepool {
            const unsigned s = i % depth;
            RotationTrace timing{};
            const uint64_t start = gpu.startup.enabled ? now() : 0;
            const bool ok = Rotator::complete(gpu.submit(plane[s].swap, targets[s], 0, 0,
                                                         gpu.startup.enabled ? &timing : nullptr));
            if (gpu.startup.enabled) {
                timing.ready = now();
                // Anonymous pages have no postprocessing or kernel handoff.
                warmup.add(timing, ok, gpu.imports, start, timing.ready, timing.ready);
                if (!i && ok) gpu.startup.mark("first-complete");
            }
            if (!ok) {
                if (gpu.startup.enabled) warmup.report("warmup");
                fprintf(stderr, "rotate: warmup failed kernel=%s slot=%u\n", kernelName(kernel), s);
                return 1;
            }
        }
        if (gpu.startup.enabled) warmup.report("warmup");
        // Reuse the same imports with different CPU pixels. Stale reads and
        // no-op dispatches must both fail even after a successful warmup.
        for (unsigned i = 0; i < depth; ++i) {
            TestPages &p = plane[i];
            p.salt = 0x5d1e3ab7u;
            for (size_t j = 0; j < wholePages(p.srcBytes) / 4; ++j) p.src[j] = p.pattern(j);
            if (gpu.managedTest) [gpu.source(p.swap) didModifyRange:NSMakeRange(0,p.srcBytes)];
            memset(p.dst, 0x5a, wholePages(p.dstBytes));
        }
        id<MTLCommandBuffer> pending[3] = {};
        uint64_t begin[3] = {}, latency[interval] = {};
        bool ok = true;
        uint64_t elapsed = 0;
        @try {
            const uint64_t start = now();
            for (unsigned i = 0; i < frames + depth; ++i) @autoreleasepool {
                const unsigned s = i % depth;
                if (i >= depth) {
                    ok = Rotator::complete(pending[s]);
                    latency[i - depth] = now() - begin[s];
                    pending[s] = nil;
                    if (!ok) break;
                }
                if (i < frames) {
                    begin[s] = now();
                    if (always) [gpu.source(plane[s].swap) didModifyRange:NSMakeRange(0,plane[s].srcBytes)];
                    pending[s] = gpu.submit(plane[s].swap, targets[s]);
                    if (!pending[s]) { ok = false; break; }
                }
            }
            elapsed = now() - start;
        } @finally {
            gpu.startup.mark("test-drain");
            for (unsigned i = 0; i < depth; ++i) if (pending[i]) [pending[i] waitUntilCompleted];
            gpu.startup.mark("test-drain-return");
        }
        if (!ok || !elapsed) { fprintf(stderr, "rotate: test submission or wait failed\n"); return 1; }
        size_t mismatches = 0;
        for (unsigned i = 0; i < depth; ++i) mismatches += plane[i].check(reverse, dp);
        qsort(latency, frames, sizeof(latency[0]), [](const void *a, const void *b) {
            const uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
            return (x > y) - (x < y);
        });
        // avg_us is inverse throughput. Reap percentiles include queueing
        // and host wait overhead, and are not pure GPU execution time. Payload
        // counts one full read and write, not measured DRAM/cache transactions.
        fprintf(stderr, "rotate: test kernel=%s direction=%s stride=%zu depth=%u pixels=%u mismatches=%zu "
                "frames=%u imports=%llu avg_us=%.1f fps=%.1f reap_p50_us=%.1f reap_p95_us=%.1f payload_GBs=%.2f\n",
                kernelName(kernel), reverse ? "reverse" : "original", dp * 4, depth, W * H * depth,
                mismatches, frames, gpu.imports, elapsed / (1000.0 * frames), frames * 1e9 / elapsed,
                latency[(frames - 1) / 2] / 1000.0, latency[(frames * 95 + 99) / 100 - 1] / 1000.0,
                (8.0 * W * H * frames) / elapsed);
        return mismatches || gpu.imports != depth;
    }
}

int test(bool reverse, Kernel kernel, unsigned depth) {
    // Check padding separately, then time the panel's actual 7616-byte stride.
    if (testPlane(reverse, kernel, H + 16, 1, 1)) return 1;
    return testPlane(reverse, kernel, H, interval, depth);
}

int testMirror(Kernel kernel) {
    TestPages plane;
    static_assert(TestPages::sp * 4 == 12288);
    if (!plane.init(H, 0)) return 1;
    plane.mirror = (uint8_t *)mmap(nullptr, mirrorBytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (plane.mirror == MAP_FAILED) { perror("rotate: DP mmap"); return 1; }
    ExitTrace pool{"test-pool-return"};
    @autoreleasepool {
        Rotator gpu{};
        if (!gpu.start(uintptr_t(plane.dst), plane.dstBytes, H * 4, true, kernel) ||
            !gpu.startMirror(uintptr_t(plane.mirror))) return 1;
        // Include a swap with no grant. Check the complete inactive slot and
        // all unused bytes after the active image on every iteration.
        for (unsigned i = 0; i < 5; ++i) @autoreleasepool {
            const uint32_t layout = (i + 1) / 2, slot = i % 2;
            const unsigned width = layout == 2 ? 2304 : 1920;
            const unsigned fitted = layout == 2 ? 2300 : 1724;
            const unsigned height = layout == 2 ? 1440 : layout == 1 ? 1080 : 0;
            const unsigned bpp = layout == 2 ? 3 : 4, side = (width - fitted) / 2;
            const size_t offset = slotBytes * slot, used = width * height * bpp;
            memset(plane.dst, 0x5a, wholePages(plane.dstBytes));
            memset(plane.mirror, 0x5a, mirrorBytes);
            const uint64_t begin = now();
            if (!gpu.run({plane.swap, layout, slot})) return 1;
            const uint64_t ns = now() - begin;
            const size_t panel = plane.check(true, H);
            size_t pixels = 0, guards = 0;
            for (unsigned y = 0; y < height; ++y) {
                const size_t sy = ((2 * y + 1) * H) / (2 * height);
                for (unsigned x = 0; x < width; ++x) {
                    uint32_t expected = 0xff000000u;
                    if (x >= side && x < side + fitted) {
                        const size_t sx = ((2 * (x - side) + 1) * W) / (2 * fitted);
                        expected = plane.pattern(sy * TestPages::sp + sx);
                    }
                    const uint8_t *actual = plane.mirror + offset + (y * width + x) * bpp;
                    if (memcmp(actual, &expected, bpp) && ++pixels == 1)
                        fprintf(stderr, "rotate: DP first mismatch at %u,%u\n", x, y);
                }
            }
            for (size_t j = 0; j < offset; ++j) guards += plane.mirror[j] != 0x5a;
            for (size_t j = offset + used; j < mirrorBytes; ++j) guards += plane.mirror[j] != 0x5a;
            fprintf(stderr, "rotate: DP test layout=%u slot=%u stride=%llu pixels=%u panel_errors=%zu "
                    "dp_errors=%zu guard_errors=%zu submit_wait_us=%llu\n", layout, slot, plane.swap.stride,
                    width * height, panel, pixels, guards, ns / 1000);
            if (pixels || guards || panel) return 1;
        }
        return gpu.imports != 1;
    }
}

int failed(const char *operation, kern_return_t kr) {
    fprintf(stderr, "rotate: %s failed 0x%08x\n", operation, unsigned(kr));
    return 1;
}

// The presenter wakes for both desktop motion and occasional idle updates.
// Promote only after a short burst. Never bind a core or raise a clock floor.
// Count intervals between accepted requests and restore the caller's own QoS
// on a pause, sustained slow cadence or a failed rotation.
struct RotationQoS {
    qos_class_t inherited = QOS_CLASS_UNSPECIFIED;
    int relative = 0;
    bool enabled = false, active = false, trace = false;
    uint64_t previous = 0, retryAfter = 0;
    unsigned streak = 0, boosts = 0;

    void start(bool requested, bool verbose) {
        trace = verbose;
        if (!requested) return;
        int rc = pthread_get_qos_class_np(pthread_self(), &inherited, &relative);
        enabled = !rc && inherited != QOS_CLASS_UNSPECIFIED &&
                  inherited != QOS_CLASS_USER_INTERACTIVE;
        if (trace || !enabled)
            fprintf(stderr, "rotate: adaptive enabled=%d inherited=%u rel=%d rc=%d\n",
                    int(enabled), unsigned(inherited), relative, rc);
    }
    void set(bool high) {
        if (active == high) return;
        qos_class_t target = high ? QOS_CLASS_USER_INTERACTIVE : inherited;
        int rc = pthread_set_qos_class_self_np(target, high ? 0 : relative);
        if (rc) {
            // Stop promoting on error. A failed demotion still needs a
            // retry, even when there are no more frames after the failure.
            if (enabled) fprintf(stderr, "rotate: cannot change QoS to %u (%d)\n",
                                 unsigned(target), rc);
            enabled = false;
            retryAfter = now() + 1000000000ULL;
            return;
        }
        active = high;
        boosts += high;
        if (trace)
            fprintf(stderr, "rotate: adaptive high=%u qos=%u boosts=%u\n",
                    unsigned(active), unsigned(qos_class_self()), boosts);
    }
    void idle() {
        previous = streak = 0;
        if (active && (enabled || now() >= retryAfter)) set(false);
    }
    void accepted(uint64_t start) {
        if (!enabled) {
            if (active && start >= retryAfter) set(false);
            return;
        }
        const uint64_t gap = start - previous;
        if (!previous || gap >= 100000000) {
            idle();
        } else {
            const bool candidate = active ? gap > 33000000 : gap <= 20000000;
            streak = candidate ? streak + 1 : 0;
            if (streak >= (active ? 3u : 5u)) {
                streak = 0;
                set(!active);
            }
        }
        previous = start;
    }
};

int serve(io_connect_t connection, const NGPMode &mode, mach_vm_address_t address, Kernel kernel,
          mach_vm_address_t dpAddress) {
    const char *qos = getenv("BALDUR_ROTATE_QOS");
    if (qos && !strcmp(qos, "interactive")) {
        const int rc = pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
        if (rc) fprintf(stderr, "rotate: cannot set interactive QoS (%d)\n", rc);
    }
    Rotator gpu{};
    const bool reverse = reverseBoot();
    if (!gpu.start(address, mode.bytes, mode.stride, reverse, kernel)) return 1;
    // Opt-in readback before returning ownership. Log only counts, never
    // pixels. CPU-visible source data can itself be stale on a noncoherent
    // import. This is a rotation check, not verification of panel scanout.
    const char *audit = getenv("BALDUR_ROTATE_AUDIT");
    const bool sample = audit && !strcmp(audit, "1");
    const char *trace = getenv("BALDUR_ROTATE_TRACE");
    const bool profile = trace && !strcmp(trace, "1");
    // BALDUR_ROTATE_TRACE=stages reuses the six-way breakdown without per-frame logging.
    const bool stages = trace && !strcmp(trace, "stages");
    StartupWindow stageWindow{};
    const char *card = getenv("BALDUR_ROTATE_CARD");
    const bool tracking = profile && !sample && card && !strcmp(card, "1") && !(mode.stride & 3);
    const bool summarize = profile || (trace && !strcmp(trace, "summary"));
    RotationQoS policy;
    const bool adaptive = qos ? !strcmp(qos, "auto") :
        [gpu.device.name isEqualToString:@"Qualcomm Adreno 840 (NativeMetal V2)"];
    policy.start(adaptive, summarize);
    OfferIntervals intervals;
    if (summarize) fprintf(stderr, "rotate: thread qos=%u\n", unsigned(qos_class_self()));
    uint64_t checked = 0, different = 0, badFrames = 0;
    bool mirror = false;
    if (dpAddress) {
        @try {
            mirror = gpu.startMirror(dpAddress);
        } @catch (NSException *e) {
            fprintf(stderr, "rotate: DP setup exception: %s\n", e.reason.UTF8String);
        }
        fprintf(stderr, "rotate: DP GPU scaling %s\n", mirror ? "available" : "unavailable, using ordinary swaps");
    }
    uint64_t frames = 0, errors = 0, total = 0, peak = 0, timeouts = 0;
    uint64_t mirrored = 0;
    uint64_t latency[interval] = {};
    static_assert(interval == 120, "update the rotation HUD protocol for a new sample size");
    BaldurRotationStats stats(true);
    StartupWindow startup;
    ExitTrace stopped{"service-loop-exit", &startup};
    uint64_t windowStart = 0, previousErrors = 0;
    NGPWait wait = {500};
    uint32_t consecTimeouts = 0;
    fprintf(stderr, "rotate: waiting for %ux%u BGRX frames\n", W, H);
    while (!stopping) @autoreleasepool {
        MirrorSwap frame = {};
        const NGPSwap &swap = frame.swap;
        const size_t expected = mirror ? sizeof frame : sizeof swap;
        size_t size = expected;
        const uint32_t selector = mirror ? waitMirror : uint32_t(NGP_METHOD_WAIT_SWAP);
        RotationTrace timing{};
        if (profile) timing.poll = now();
        kern_return_t kr = IOConnectCallStructMethod(connection, selector, &wait, sizeof wait, &frame, &size);
        if (kr == kIOReturnTimeout) {
            ++timeouts;
            if (++consecTimeouts >= 2u) wait.timeout_ms = 5000u;
            policy.idle();
            continue;
        }
        consecTimeouts = 0;
        wait.timeout_ms = 500u;
        if (mirror && (kr == kIOReturnUnsupported || kr == kIOReturnBadArgument)) {
            fprintf(stderr, "rotate: DP wait unavailable (0x%08x), using ordinary swaps\n", unsigned(kr));
            mirror = false;
            continue;
        }
        if (kr) return failed("wait", kr);
        if (size != expected) return failed("swap size", kIOReturnBadArgument);
        const uint64_t begin = now();
        const bool timed = profile || stages || gpu.startup.enabled;
        if (summarize && pthread_cpu_number_np(&timing.core)) timing.core = SIZE_MAX;
        bool ok = false;
        @try {
            ok = gpu.run(frame, timed ? &timing : nullptr);
        } @catch (NSException *exception) {
            fprintf(stderr, "rotate: Metal exception: %s\n", exception.reason.UTF8String);
        }
        const bool audited = sample && ok && frames % 12 == 0 && swap.width == W && swap.height == H &&
            validPlane(swap.address, swap.bytes, swap.stride, W, H);
        if (audited) {
            const auto *in = reinterpret_cast<const volatile uint32_t *>(swap.address);
            const auto *out = reinterpret_cast<const volatile uint32_t *>(address);
            unsigned bad = 0;
            for (uint32_t i = 0; i < 256; ++i) {
                const uint32_t x = i == 255 ? H-1 : (i * 607 + frames / 12) % H;
                const uint32_t y = i == 255 ? W-1 : (i * 997 + frames / 12) % W;
                const uint32_t sx = reverse ? y : W-1-y, sy = reverse ? H-1-x : x;
                bad += in[sy*(swap.stride/4)+sx] != out[y*(mode.stride/4)+x];
            }
            checked += 256;
            different += bad;
            badFrames += bad != 0;
            if (!frames || frames % interval == 0 || (bad && badFrames <= 3))
                fprintf(stderr, "rotate: audit samples=%llu different=%llu bad_frames=%llu last=%u\n",
                        checked, different, badFrames, bad);
        }
        CardEdges edges;
        uint64_t sampled = 0;
        if (tracking && ok && !frame.layout) {
            edges = readCard(reinterpret_cast<const volatile uint32_t *>(address), mode.stride / 4, reverse);
            sampled = now();
        }
        // Even rejected frames must be completed. Nonzero status requests the
        // display driver's CPU fallback, with no software copy by this client.
        // The grant is valid for this sequence only. Never resubmit to a slot
        // after reporting completion, including on a failed command.
        const bool wroteDP = ok && frame.layout != 0;
        const NGPComplete done = {swap.sequence, ok ? 0u : uint32_t(kIOReturnError), wroteDP ? 1u : 0u};
        if (profile) timing.notifyCPU = clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID);
        const uint64_t notify = timed ? now() : 0;
        kr = IOConnectCallStructMethod(connection, NGP_METHOD_COMPLETE_SWAP, &done, sizeof done, nullptr, nullptr);
        if (kr) return failed("complete", kr);
        const uint64_t returned = now();
        if (profile) {
            timing.doneCPU = clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID);
            timing.report(frame, ok, audited, begin, notify, returned);
            if (tracking)
                fprintf(stderr, "rotate: card seq=%llu sampled=%llu x=%d bottom=%d\n",
                        swap.sequence, sampled, edges.left, edges.bottom);
        }
        const bool lastHigh = (frames + 1) % interval == 0 &&
                              qos_class_self() == QOS_CLASS_USER_INTERACTIVE;
        if (ok) policy.accepted(begin);
        else policy.idle();
        if (summarize) intervals.add(begin, frame, timing.core, ok, audited);
        if (wroteDP) {
            if (++mirrored == 1 || mirrored % interval == 0)
                fprintf(stderr, "rotate: DP writes=%llu seq=%llu layout=%u slot=%u\n",
                        mirrored, swap.sequence, frame.layout, frame.slot);
        } else if (frame.layout) {
            mirror = false;
            fprintf(stderr, "rotate: DP submission failed, using ordinary swaps\n");
        }
        const uint64_t ns = returned - begin;
        if (stages) {
            stageWindow.add(timing, ok, gpu.imports, begin, notify, returned);
            if (stageWindow.count == interval) {
                stageWindow.report("drag");
                stageWindow = {};
                stageWindow.imports = gpu.imports;
            }
        }
        if (gpu.startup.enabled) {
            startup.add(timing, ok, gpu.imports, begin, notify, returned);
            if (startup.count == interval) {
                startup.report("service");
                gpu.startup.enabled = false;
            }
        }
        if (frames % interval == 0)
            windowStart = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
        latency[frames % interval] = ns;
        total += ns;
        if (ns > peak) peak = ns;
        ++frames;
        if (!ok) ++errors;
        if (frames == 1 || (!ok && errors <= 3))
            fprintf(stderr, "rotate: seq=%llu %ux%u stride=%llu fmt=%u map=%u %s %lluus\n",
                    swap.sequence, swap.width, swap.height, swap.stride, swap.format, swap.reserved,
                    ok ? "ok" : "fallback", ns / 1000);
        if (frames % interval == 0) {
            if (profile) RotationTrace::counters(gpu.device, frames);
            qsort(latency, interval, sizeof(latency[0]), [](const void *a, const void *b) {
                const uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
                return (x > y) - (x < y);
            });
            fprintf(stderr, "rotate: frames=%llu failed=%llu imports=%llu idle=%llu avg_us=%llu max_us=%llu p50_us=%llu p95_us=%llu\n",
                    frames, errors, gpu.imports, timeouts, total / interval / 1000, peak / 1000,
                    latency[(interval-1)/2] / 1000, latency[(interval*95-1)/100] / 1000);
            // Publish only after returning ownership. A window spanning a
            // long pause or a failed handoff is not current latency data.
            stats.update(total / interval / 1000, latency[(interval*95-1)/100] / 1000,
                         lastHigh, errors == previousErrors &&
                         clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) - windowStart <= 5000000000ULL);
            previousErrors = errors;
            total = peak = 0;
        }
    }
    return 0;
}

int run(Kernel kernel, bool mirror) {
    StartupTrace trace;
    io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("NativeGOPPresenter"));
    if (!service) return failed("find NativeGOPPresenter", kIOReturnNotFound);
    io_connect_t connection = IO_OBJECT_NULL;
    kern_return_t kr = IOServiceOpen(service, mach_task_self(), 0, &connection);
    IOObjectRelease(service);
    if (kr) return failed("open (requires root)", kr);
    int result = 1;
    NGPMode mode = {};
    size_t size = sizeof mode;
    kr = IOConnectCallStructMethod(connection, NGP_METHOD_MODE, nullptr, 0, &mode, &size);
    if (kr) failed("mode", kr);
    else if (size != sizeof mode || mode.version != NGP_VERSION || mode.format != NGP_BGRX8888 ||
             mode.width != H || mode.height != W || mode.stride < H * 4 || mode.stride > mode.bytes / W) {
        fprintf(stderr, "rotate: invalid scanout %llux%llu stride=%llu fmt=%u\n",
                mode.width, mode.height, mode.stride, mode.format);
    } else {
        mach_vm_address_t address = 0;
        mach_vm_size_t length = 0;
        kr = IOConnectMapMemory64(connection, NGP_MEMORY_SCANOUT_RW, mach_task_self(), &address, &length, kIOMapAnywhere);
        if (kr) failed("map scanout", kr);
        else {
            if (length < mode.bytes) failed("short scanout", kIOReturnBadArgument);
            else {
                mach_vm_address_t dpAddress = 0;
                mach_vm_size_t dpLength = 0;
                bool mapped = false;
                if (mirror) {
                    kr = IOConnectMapMemory64(connection, dpMemory, mach_task_self(), &dpAddress, &dpLength, kIOMapAnywhere);
                    mapped = kr == KERN_SUCCESS;
                    if (!mapped || dpLength != mirrorBytes)
                        fprintf(stderr, "rotate: DP mapping unavailable (0x%08x, %llu bytes), using ordinary swaps\n",
                                unsigned(kr), (unsigned long long)dpLength);
                }
                @autoreleasepool {
                    result = serve(connection, mode, address, kernel, mapped && dpLength == mirrorBytes ? dpAddress : 0);
                }
                trace.mark("service-pool-return");
                if (mapped) {
                    trace.mark("dp-unmap");
                    IOConnectUnmapMemory64(connection, dpMemory, mach_task_self(), dpAddress);
                    trace.mark("dp-unmap-return");
                }
            }
            trace.mark("scanout-unmap");
            IOConnectUnmapMemory64(connection, NGP_MEMORY_SCANOUT_RW, mach_task_self(), address);
            trace.mark("scanout-unmap-return");
        }
    }
    trace.mark("presenter-close");
    IOServiceClose(connection);
    trace.mark("presenter-close-return");
    return result;
}

int testDevice() {
#ifndef BALDUR_NATIVE_STANDALONE
    if (getenv("BALDUR_NATIVE_BUNDLE")) {
        fprintf(stderr, "rotate: --test-device requires the standalone build for a bundle\n");
        return 2;
    }
#endif
    @autoreleasepool {
        Rotator gpu;
        NSString *label = nil;
        if (!gpu.discover(label)) return 1;
        const char *name = label.UTF8String;
        gpu.startup.mark("device-name");
        if (!name || !*name) return 1;
        fprintf(stderr, "rotate: device-only name=%s\n", name);
        gpu.startup.mark("device-log-return");
    }
    StartupTrace{}.mark("device-pool-return");
    return 0;
}

int usage() {
    fprintf(stderr, "usage: baldur-rotate [--mirror|--test-mirror] [--scalar|--tile|--quad|--quad128]\n"
                    "       baldur-rotate --test-device\n"
                    "       baldur-rotate (--test|--test-reverse) [--scalar|--tile|--quad|--quad128|--compare] [--depth=1|--depth=3]\n"
                    "       BALDUR_ROTATE=tile4 selects the vector tile; compare pairs it with tile in tests only.\n");
    return 2;
}
} // namespace

int main(int argc, char **argv) {
    if (StartupTrace::descriptor() == -2) {
        fprintf(stderr, "rotate: fd3 requires a writable regular file on descriptor 3\n");
        return 2;
    }
    ExitTrace end{"main-return"};
    StartupTrace{}.mark("main-entry");
    @autoreleasepool {
        if (argc == 2 && !strcmp(argv[1], "--test-device")) {
            @try {
                return testDevice();
            } @catch (NSException *e) {
                fprintf(stderr, "rotate: device exception: %s\n", e.reason.UTF8String);
                return 1;
            }
        }
        bool testing = false, reverse = false, compare = false, selected = false;
        bool mirror = false, testingMirror = false;
        unsigned depth = 0;
        Kernel kernel = defaultKernel;
        for (int i = 1; i < argc; ++i) {
            const char *arg = argv[i];
            if (!strcmp(arg, "--mirror") || !strcmp(arg, "--test-mirror")) {
                if (mirror || testingMirror) return usage();
                mirror = !strcmp(arg, "--mirror");
                testingMirror = !mirror;
            } else if (!strcmp(arg, "--test") || !strcmp(arg, "--test-reverse")) {
                if (testing) return usage();
                testing = true;
                reverse = !strcmp(arg, "--test-reverse");
            } else if (!strcmp(arg, "--depth=1") || !strcmp(arg, "--depth=3")) {
                if (depth) return usage();
                depth = !strcmp(arg, "--depth=3") ? 3 : 1;
            } else {
                if (selected) return usage();
                selected = true;
                if (!strcmp(arg, "--scalar")) kernel = Kernel::Scalar;
                else if (!strcmp(arg, "--tile")) kernel = Kernel::Tile;
                else if (!strcmp(arg, "--quad")) kernel = Kernel::Quad;
                else if (!strcmp(arg, "--quad128")) kernel = Kernel::Quad128;
                else if (!strcmp(arg, "--compare")) compare = true;
                else return usage();
            }
        }
        bool paired = false;
        const char *choice = selected ? nullptr : getenv("BALDUR_ROTATE");
        if (choice && *choice) {
            if (!strcmp(choice, "tile4")) kernel = Kernel::Tile4;
            else if (!strcmp(choice, "compare")) paired = testing;
            else if (strcmp(choice, "tile")) return usage();
        }
        if ((mirror || testingMirror) && (testing || compare || depth)) return usage();
        if (testingMirror) {
            @try {
                return testMirror(kernel);
            } @catch (NSException *e) {
                fprintf(stderr, "rotate: DP test exception: %s\n", e.reason.UTF8String);
                return 1;
            }
        }
        if (testing) {
            if (const char *writers=getenv("BALDUR_TEST_WRITERS")) {
                if (compare || paired || depth || getenv("BALDUR_TEST_SOURCE") ||
                    (strcmp(writers,"managed") && strcmp(writers,"shared"))) return usage();
                @try {
                    return testWriters(reverse,kernel,!strcmp(writers,"managed"));
                } @catch (NSException *e) {
                    fprintf(stderr,"rotate: writers exception: %s\n",e.reason.UTF8String);
                    return 1;
                }
            }
            // --compare retains its original suite. --quad128 is an explicit opt-in.
            const Kernel variants[] = {Kernel::Scalar, Kernel::Tile,
                kernel == Kernel::Quad128 ? Kernel::Quad128 : Kernel::Quad, Kernel::Tile4};
            int result = 0;
            for (Kernel k : variants) if (k == kernel || (k == Kernel::Tile4 ? paired : compare)) @autoreleasepool {
                @try {
                    result |= test(reverse, k, depth ? depth : 1);
                } @catch (NSException *e) {
                    fprintf(stderr, "rotate: test kernel=%s exception: %s\n", kernelName(k), e.reason.UTF8String);
                    result = 1;
                }
            }
            return result;
        }
#ifdef BALDUR_NATIVE_STANDALONE
        if (getenv("BALDUR_NATIVE_BUNDLE")) return usage();
#endif
        if (compare || depth) return usage();
        signal(SIGINT, stop);
        signal(SIGTERM, stop);
        return run(kernel, mirror);
    }
}
