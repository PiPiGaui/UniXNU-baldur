#include "BaldurAneArena.h"
#include "../BaldurCdsp/BaldurCdspAbi.h"
#include <algorithm>
#include <new>
#include <stdexcept>

extern "C" void* rpcmem_alloc(int, uint32_t, int);
extern "C" void rpcmem_free(void*);

namespace ba {
static constexpr U LIMIT = BALDUR_CDSP_MAX_DMA_BYTES;
static constexpr U HVX = 128;
static constexpr U VM = 16384;

static void valid(bool ok) {
    if (!ok) throw std::invalid_argument("Invalid HTP graph");
}

static U alignSize(Q n, U a) {
    if (n > LIMIT) throw std::length_error("DMA limit");
    return static_cast<U>((n + a - 1) & ~Q(a - 1));
}

static void coalesce(std::vector<Run>& holes) {
    std::sort(holes.begin(), holes.end(),
              [](Run a, Run b) { return a.offset < b.offset; });

    size_t out = 0;
    for (Run r : holes) {
        if (out && holes[out-1].offset + holes[out-1].bytes == r.offset)
            holes[out-1].bytes += r.bytes;
        else
            holes[out++] = r;
    }
    holes.resize(out);
}

Plan plan(const BaldurHtpGraph& g, bool split) {
    valid(g.steps.size() < UINT32_MAX && g.temp.size() < UINT32_MAX);
    U n = static_cast<U>(g.steps.size());

    Plan p;
    p.slots.resize(g.temp.size());

    // Pass 1: SSA producer + 最后一个真实消费者。
    for (U t = 0; t < n; ++t) {
        for (U id : g.steps[t].reads) {
            auto& s = p.slots.at(id);
            valid(s.first != UINT32_MAX && s.first < t);
            s.last = t;
        }

        for (U id : g.steps[t].writes) {
            auto& s = p.slots.at(id);
            valid(s.first == UINT32_MAX && g.temp.at(id).bytes);
            s.first = s.last = t;
            s.bytes = alignSize(g.temp[id].bytes, HVX);
        }
    }

    std::vector<std::vector<U>> die(size_t(n) + 1);

    for (U i = 0; i < p.slots.size(); ++i) {
        auto& s = p.slots[i];
        valid(s.first != UINT32_MAX);
        if (g.temp[i].exported) s.last = n;
        die[s.last].push_back(i);
    }

    // Pass 2: 精确计算对齐后的活跃集合峰值。
    Q live = 0;
    for (U t = 0; t < n; ++t) {
        for (U id : g.steps[t].writes) live += p.slots[id].bytes;
        p.peak = std::max(p.peak, live);
        for (U id : die[t]) live -= p.slots[id].bytes;
    }

    if (!p.peak) return p;
    if (p.peak > LIMIT) throw std::length_error("Partition graph");

    // split 模式严格限制在 live peak。
    // dense 模式保持每个张量一个连续范围。
    U capacity = split ? static_cast<U>(p.peak) : LIMIT;
    std::vector<Run> holes{{0, capacity}};

    // Pass 3: best-fit + 相邻空闲区间合并。
    for (U t = 0; t < n; ++t) {
        if (t) {
            for (U id : die[t-1]) {
                auto& r = p.slots[id].runs;
                holes.insert(holes.end(), r.begin(), r.end());
            }
            coalesce(holes);
        }

        for (U id : g.steps[t].writes) {
            auto& s = p.slots[id];
            U remain = s.bytes;

            while (remain) {
                auto score = [remain](Run r) -> Q {
                    return r.bytes >= remain ? Q(r.bytes)
                                             : (Q(1) << 32) - r.bytes;
                };

                auto it = std::min_element(
                    holes.begin(), holes.end(),
                    [&](Run a, Run b) { return score(a) < score(b); });

                if (it == holes.end() || (!split && it->bytes < remain))
                    throw std::length_error("No contiguous tensor slot");

                U take = std::min(remain, it->bytes);
                s.runs.push_back({it->offset, take});
                p.highWater = std::max(p.highWater, Q(it->offset) + take);

                remain -= take;
                it->offset += take;
                it->bytes -= take;
                if (!it->bytes) holes.erase(it);
            }
        }
    }

    p.dmaBytes = alignSize(p.highWater, VM);
    return p;
}

Dma allocate(const Plan& p) {
    if (!p.dmaBytes) return {nullptr, 0};
    valid(p.dmaBytes <= LIMIT && !(p.dmaBytes & (VM - 1)));

    void* ptr = rpcmem_alloc(25, 0, static_cast<int>(p.dmaBytes));
    if (!ptr) throw std::bad_alloc();

    std::shared_ptr<void> owner(ptr, rpcmem_free);
    valid((reinterpret_cast<uintptr_t>(ptr) & (HVX - 1)) == 0);
    return {std::move(owner), p.dmaBytes};
}

U tileK(U M, U N, U K, Q grant, U bw, Q scratch) {
    if (!M || !N || !K || (M % 32) || (N % 32) || (K % 32))
        return 0;
    if (M > 65536 || N > 65536 || (bw != 2 && bw != 3))
        return 0;

    Q budget = std::min<Q>(grant, 8ull << 20);
    if (scratch >= budget) return 0;
    budget -= scratch;

    // FP32 accumulator + 两份 FP16 output。
    Q fixed = 8ull * M * N;
    if (fixed >= budget) return 0;

    // 两份 A、W ping-pong buffer。
    Q perK = 2ull * (2ull * M + Q(bw) * N);
    Q k = std::min<Q>(K, (budget - fixed) / perK);
    return static_cast<U>(k & ~Q(31));
}
}
