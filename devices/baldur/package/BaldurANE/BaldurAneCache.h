#pragma once
#include <array>
#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

namespace ba {
using U = uint32_t;
using Q = uint64_t;
using Bytes = std::span<const uint8_t>;
using Key = std::array<uint8_t, 32>;
using Path = std::filesystem::path;

struct StorageHeader {
    U count, version;
    Q reserved[7];
};

struct BlobMetadata {
    U sentinel, dtype;
    Q bytes, offset, paddingBits;
    Q reserved[4];
};

static_assert(sizeof(StorageHeader) == 64);
static_assert(sizeof(BlobMetadata) == 64);
static_assert(offsetof(BlobMetadata, offset) == 16);

struct Mapping {
    std::shared_ptr<void> owner;
    Bytes bytes;
};

struct Blob {
    U dtype;
    Q paddingBits;
    Bytes bytes;

    void check(U expectedType, Q elements) const;
};

struct BlobFile {
    Mapping file;
    std::map<Q, Blob> entries;

    explicit BlobFile(Mapping m, bool allowFoodFace = false);
    const Blob& at(Q metadataOffset) const {
        return entries.at(metadataOffset);
    }
};

enum class Layout : U {
    OHWI_F16 = 1,
    HMX_F16_K2 = 2,
    HVX_I8_K4 = 3
};

struct Shape {
    U O, I, H, W;
};

struct Packed {
    Layout layout;
    Shape shape;
    Q paddedO, paddedK;
    std::vector<uint8_t> data;
    std::vector<float> scales;
};

Packed repack(const Blob&, Shape, Layout,
              std::span<const float> staticScales = {});

Mapping mapFile(const Path& path, bool touch = false);

Key cacheKey(Bytes mil, Bytes weights, std::string_view compilerVer);

struct CacheHit {
    Mapping file;
    Bytes graph;
    Bytes packed;
    Key weightDigest;

    // 在首次绑定持久 DMA 权重时调用一次。
    Bytes verifiedWeights() const;
};

std::optional<CacheHit> lookup(const Path&, const Key&);

void publish(const Path&, const Key&, Bytes graph, Bytes packed,
             Q cap = 512ull << 20);
}
