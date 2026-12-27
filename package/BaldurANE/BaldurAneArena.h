#pragma once
#include "BaldurAneCache.h"

namespace ba {

struct Storage {
    Q bytes;                 // 已包含实际 stride 和 padding
    bool exported = false;
};

struct Step {
    std::vector<U> reads;
    std::vector<U> writes;
};

// lowering 后的物理 storage 视图。
// constants、外部 IOSurface、持久 KV cache 不放入 temp。
struct BaldurHtpGraph {
    std::vector<Storage> temp;
    std::vector<Step> steps;
};

struct Run {
    U offset;
    U bytes;
};

struct Slot {
    U first = UINT32_MAX;
    U last = 0;
    U bytes = 0;
    std::vector<Run> runs;
};

struct Plan {
    std::vector<Slot> slots;
    Q peak = 0;
    Q highWater = 0;
    U dmaBytes = 0;
};

struct Dma {
    std::shared_ptr<void> base;
    U bytes;
};

Plan plan(const BaldurHtpGraph&, bool allowSplit = false);
Dma allocate(const Plan&);

// 返回能放入实际 VTCM grant 的 K，32 的倍数。
// bWeight=2 为 FP16，3 为 INT8 + FP16 展开。
U tileK(U M, U N, U paddedK, Q grant,
        U bWeight = 2, Q scratch = 256ull << 10);

}
