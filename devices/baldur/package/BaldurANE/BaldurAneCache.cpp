#include "BaldurAneCache.h"
#include <CommonCrypto/CommonDigest.h>
#include <algorithm>
#include <bit>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <limits>
#include <stdexcept>
#include <string>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>
#include <utility>

namespace ba {
namespace fs = std::filesystem;

static_assert(std::endian::native == std::endian::little);
static_assert(sizeof(__fp16) == 2);

static void require(bool v) {
    if (!v) throw std::runtime_error("BaldurANE invalid data or IO");
}

static Q mul(Q a, Q b) {
    require(!a || b <= UINT64_MAX / a);
    return a * b;
}

static Q up(Q x, Q a) {
    require(x <= UINT64_MAX - (a - 1));
    return (x + a - 1) & ~(a - 1);
}

template<class T>
static T readAt(Bytes b, Q offset) {
    require(offset <= b.size() && sizeof(T) <= b.size() - offset);
    T value;
    std::memcpy(&value, b.data() + offset, sizeof(T));
    return value;
}

struct FD {
    int f;
    explicit FD(int n) : f(n) { require(n >= 0); }
    ~FD() { ::close(f); }
    FD(const FD&) = delete;
    FD& operator=(const FD&) = delete;
};

Mapping mapFile(const Path& path, bool touch) {
    FD fd(::open(path.c_str(), O_RDONLY | O_CLOEXEC));
    struct stat st{};
    require(::fstat(fd.f, &st) == 0);
    require(S_ISREG(st.st_mode) && st.st_size >= 0);
    size_t n = static_cast<size_t>(st.st_size);
    if (!n) return {};

    void* p = ::mmap(nullptr, n, PROT_READ, MAP_PRIVATE, fd.f, 0);
    require(p != MAP_FAILED);
    if (touch) (void)::futimes(fd.f, nullptr);

    return {
        std::shared_ptr<void>(p, [n](void* q) { ::munmap(q, n); }),
        Bytes(static_cast<const uint8_t*>(p), n)
    };
}

BlobFile::BlobFile(Mapping m, bool compat) : file(std::move(m)) {
    auto b = file.bytes;
    const auto h = readAt<StorageHeader>(b, 0);
    require(h.version == 2);
    require(h.count <= (b.size() - 64) / 64);

    Q pos = 64;
    for (U i = 0; i < h.count; ++i) {
        const auto a = readAt<BlobMetadata>(b, pos);
        require(a.sentinel == 0xDEADBEEFu ||
                (compat && a.sentinel == 0xF00DFACEu));
        require((a.offset & 63) == 0);
        require(a.offset >= pos + 64);
        require(a.offset <= b.size());
        require(a.bytes <= b.size() - a.offset);

        entries.emplace(pos, Blob{
            a.dtype, a.paddingBits, b.subspan(a.offset, a.bytes)
        });
        if (i + 1 < h.count) pos = up(a.offset + a.bytes, 64);
    }
}

void Blob::check(U expected, Q count) const {
    static constexpr uint8_t bits[] = {
        0,16,32,8,8,16,16,16,4,1,2,4,3,6,32,32,8,8
    };
    require(dtype == expected && dtype > 0 && dtype < sizeof(bits));
    Q nbits = mul(count, bits[dtype]);
    require(nbits <= UINT64_MAX - 7);
    require((nbits + 7) / 8 == bytes.size());
    if (bits[dtype] < 8)
        require(paddingBits == ((8 - nbits % 8) % 8));
}

Packed repack(const Blob& b, Shape s, Layout fmt,
              std::span<const float> fixed) {
    require(s.O && s.I && s.H && s.W);
    require(b.dtype == 1 || b.dtype == 2);
    require(fmt == Layout::OHWI_F16 ||
            fmt == Layout::HMX_F16_K2 ||
            fmt == Layout::HVX_I8_K4);

    const Q O = s.O, I = s.I;
    const Q HW = mul(s.H, s.W);
    const Q K = mul(HW, I);
    b.check(b.dtype, mul(O, K));

    const bool quant = fmt == Layout::HVX_I8_K4;
    const bool tiled = fmt != Layout::OHWI_F16;
    require(fixed.empty() || (quant && fixed.size() == O));

    Q OP = tiled ? up(O, 32) : O;
    Q KP = tiled ? up(K, 32) : K;
    Q total = mul(mul(OP, KP), quant ? 1 : 2);

    Packed p{fmt, s, OP, KP, {}, {}};
    p.data.resize(total);             // 普通 WB 用户态内存
    if (quant) p.scales.assign(OP, 1.0f);

    auto value = [&](Q o, Q k) -> float {
        Q src = (o * I + k % I) * HW + k / I;
        if (b.dtype == 2)
            return readAt<float>(b.bytes, src * 4);
        __fp16 h;
        std::memcpy(&h, b.bytes.data() + src * 2, 2);
        return static_cast<float>(h);
    };

    for (Q o = 0; o < O; ++o) {
        float scale = 1;
        if (quant) {
            if (!fixed.empty()) {
                scale = fixed[o];
            } else {
                float peak = 0;
                for (Q k = 0; k < K; ++k) {
                    float x = value(o, k);
                    require(std::isfinite(x));
                    peak = std::max(peak, std::abs(x));
                }
                if (peak > 0)
                    scale = std::max(peak / 127.0f,
                                     std::numeric_limits<float>::min());
            }
            require(std::isfinite(scale) && scale > 0);
            p.scales[o] = scale;
        }

        for (Q k = 0; k < K; ++k) {
            float x = value(o, k);
            require(std::isfinite(x));

            Q dst = o * K + k;
            if (tiled) {
                Q group = quant ? 4 : 2;
                Q tile = (o / 32) * (KP / 32) + k / 32;
                dst = tile * 1024
                    + ((k % 32) / group * 32 + o % 32) * group
                    + k % group;
            }

            if (quant) {
                double q = std::clamp(double(x) / scale, -127., 127.);
                int8_t v = static_cast<int8_t>(std::round(q));
                std::memcpy(p.data.data() + dst, &v, 1);
            } else {
                require(std::abs(x) <= 65504.0f);
                __fp16 v = static_cast<__fp16>(x);
                std::memcpy(p.data.data() + dst * 2, &v, 2);
            }
        }
    }
    return p;
}

// SHA-256 支持超过 4 GiB 的输入。
static Key digest(std::initializer_list<Bytes> inputs, bool framed = false) {
    CC_SHA256_CTX c;
    CC_SHA256_Init(&c);
    for (auto b : inputs) {
        Q n = b.size();
        if (framed) CC_SHA256_Update(&c, &n, sizeof(n));
        while (!b.empty()) {
            size_t len = std::min<size_t>(b.size(), 1u << 26);
            CC_SHA256_Update(&c, b.data(), static_cast<CC_LONG>(len));
            b = b.subspan(len);
        }
    }
    Key out{};
    CC_SHA256_Final(out.data(), &c);
    return out;
}

Key cacheKey(Bytes mil, Bytes weights, std::string_view ver) {
    Bytes version(reinterpret_cast<const uint8_t*>(ver.data()), ver.size());
    return digest({mil, weights, version}, true);
}

static std::string filename(const Key& key) {
    constexpr char hex[] = "0123456789abcdef";
    std::string s;
    s.reserve(68);
    for (uint8_t v : key) {
        s.push_back(hex[v >> 4]);
        s.push_back(hex[v & 15]);
    }
    return s + ".bac";
}

struct Header {
    U magic, version;
    Q graphBytes, weightBytes;
    Key key, graphHash, weightHash;
    Q reserved;
};
static_assert(sizeof(Header) == 128);

static constexpr U MAGIC = 0x31434142u; // BAC1

Bytes CacheHit::verifiedWeights() const {
    require(digest({packed}) == weightDigest);
    return packed;
}

std::optional<CacheHit> lookup(const Path& dir, const Key& key) {
    try {
        auto f = mapFile(dir / filename(key), true);
        auto b = f.bytes;
        auto h = readAt<Header>(b, 0);
        require(h.magic == MAGIC && h.version == 1 && h.key == key);
        require(h.graphBytes && h.graphBytes <= b.size() - sizeof(h));

        Q off = up(sizeof(h) + h.graphBytes, 128);
        require(off <= b.size() && h.weightBytes == b.size() - off);

        auto g = b.subspan(sizeof(h), h.graphBytes);
        require(digest({g}) == h.graphHash);

        return CacheHit{std::move(f), g, b.subspan(off), h.weightHash};
    } catch (const std::exception&) {
        return std::nullopt;
    }
}

static void writeAll(int fd, Bytes b) {
    while (!b.empty()) {
        size_t n = std::min<size_t>(b.size(), 1u << 24);
        ssize_t r = ::write(fd, b.data(), n);
        if (r < 0 && errno == EINTR) continue;
        require(r > 0);
        b = b.subspan(static_cast<size_t>(r));
    }
}

void publish(const Path& dir, const Key& key, Bytes g, Bytes w, Q cap) {
    require(!g.empty() && g.size() <= UINT64_MAX - sizeof(Header));
    Q off = up(sizeof(Header) + g.size(), 128);
    if (off > cap || w.size() > cap - off) return;

    fs::create_directories(dir);
    FD lock(::open((dir / ".writer").c_str(),
                   O_CREAT | O_RDWR | O_CLOEXEC, 0600));
    require(::flock(lock.f, LOCK_EX) == 0);

    Path dst = dir / filename(key);
    Path tmp = dir / ".pending";
    Header h{MAGIC, 1, g.size(), w.size(),
             key, digest({g}), digest({w}), 0};

    try {
        FD fd(::open(tmp.c_str(), O_CREAT | O_TRUNC |
                     O_WRONLY | O_CLOEXEC | O_NOFOLLOW, 0600));

        writeAll(fd.f, Bytes(reinterpret_cast<const uint8_t*>(&h),
                             sizeof(h)));
        writeAll(fd.f, g);

        std::array<uint8_t, 128> pad{};
        writeAll(fd.f, Bytes(pad).first(off - sizeof(h) - g.size()));
        writeAll(fd.f, w);

        require(::fsync(fd.f) == 0);
        require(::rename(tmp.c_str(), dst.c_str()) == 0);
    } catch (...) {
        (void)::unlink(tmp.c_str());
        throw;
    }

    // 仅写入时扫描。读命中通过 futimes 更新 LRU。
    std::vector<std::pair<fs::file_time_type, Path>> old;
    Q used = 0;

    for (const auto& e : fs::directory_iterator(dir)) {
        if (e.path().extension() != ".bac" || !e.is_regular_file())
            continue;
        used += e.file_size();
        if (e.path() != dst)
            old.emplace_back(e.last_write_time(), e.path());
    }

    std::sort(old.begin(), old.end());
    for (const auto& e : old) {
        if (used <= cap) break;
        auto size = fs::file_size(e.second);
        if (fs::remove(e.second)) used -= size;
    }
}
}
