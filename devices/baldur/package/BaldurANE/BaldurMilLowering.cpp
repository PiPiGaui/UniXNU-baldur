#include "BaldurMilLowering.h"

#include <algorithm>
#include <cfenv>
#include <cmath>
#include <cstring>
#include <limits>
#include <utility>

namespace baldur {

using L = uint64_t;

static constexpr const char *names[] = {
    "conv",
    "conv_transpose",
    "linear",
    "matmul",
    "scaled_dot_product_attention",

    "batch_norm",
    "layer_norm",
    "rms_norm",

    "avg_pool",
    "max_pool",
    "reduce_mean",
    "reduce_sum",
    "reduce_max",

    "add",
    "sub",
    "mul",
    "real_div",

    "relu",
    "relu6",
    "leaky_relu",
    "clip",
    "sigmoid",
    "tanh",
    "silu",
    "gelu",
    "softmax",
    "rsqrt",
    "exp",
    "pow",

    "reshape",
    "transpose",
    "concat",
    "split",
    "slice_by_index",
    "slice_by_size",
    "pad",
    "upsample_nearest_neighbor",
    "upsample_bilinear",
    "cast",
    "const",
    "quantize",
    "dequantize",
    "tile",

    "$pack_nhwcp",
    "$unpack_nchw",
    "$qmatmul"
};

static_assert(sizeof(names) / sizeof(names[0]) == Dead);
static_assert(Tile == 42);
static_assert(sizeof(float) == 4);
static_assert(std::numeric_limits<float>::is_iec559);

const char *baldur_mil_op_name(Code k)
{
    return k < Dead ? names[k] : "unknown";
}

const char *baldur_mil_type_name(Type t)
{
    switch (t) {
    case F16: return "fp16";
    case F32: return "fp32";
    case I8: return "int8";
    case U8: return "uint8";
    case B1: return "bool";
    case I32: return "int32";
    case BF16: return "bf16";
    case I64: return "int64";
    case F64: return "fp64";
    case U4: return "uint4";
    case I4: return "int4";
    default: return "unknown_dtype";
    }
}

static Code lookup(const std::string &s)
{
    if (s == "tensor_buffer_to_tensor" || s == "tensor_to_tensor_buffer" ||
        s == "expand_dims" || s == "squeeze" || s == "identity")
        return Reshape;

    for (U i = 0; i <= Tile; ++i)
        if (s == names[i])
            return Code(i);

    return Dead;
}

static void need(bool ok, const char *why)
{
    if (!ok)
        throw why;
}

static bool fp(Type t)
{
    return t == F16 || t == F32;
}

static bool quant(Type t)
{
    return t == I8 || t == U8;
}

static U bit(Type t)
{
    return U(t) < 32 ? U(1) << U(t) : 0;
}

U baldur_mil_element_bytes(Type t)
{
    switch (t) {
    case F16: return 2;
    case F32:
    case I32: return 4;
    case I64: return 8;
    case I8:
    case U8:
    case B1: return 1;
    default: return 0;
    }
}

static L align128(L x)
{
    return (x + 127) & ~L(127);
}

static L elements(const D &d)
{
    need(d.size() <= 6, "rank > 6");

    L n = 1;

    for (int s : d) {
        need(s > 0 && s <= (1 << 20),
             "dynamic, empty or oversized dimension");

        need(n <= 0xffffffffULL / U(s),
             "element count overflow");

        n *= U(s);
    }

    return n;
}

U baldur_mil_tensor_bytes(const Tensor &t)
{
    U e = baldur_mil_element_bytes(t.type);
    need(e != 0, "unsupported dtype");

    L n = elements(t.shape);

    if (t.cpad) {
        need(t.shape.size() == 4, "invalid padded rank");
        need(t.cpad >= U(t.shape[1]), "invalid cpad");
        need((L(t.cpad) * e) % 128 == 0,
             "unaligned cpad");

        n = n / U(t.shape[1]) * t.cpad;
    }

    need(n <= 0xffffffffULL / e,
         "tensor byte size overflow");

    return U(n * e);
}

static U paddedChannels(const Tensor &t)
{
    U e = baldur_mil_element_bytes(t.type);

    need(e && t.shape.size() == 4,
         "NHWCp needs rank-4 tensor");

    return U(align128(L(t.shape[1]) * e) / e);
}

static int axis(int a, int rank)
{
    if (a < 0)
        a += rank;

    need(a >= 0 && a < rank, "axis out of range");
    return a;
}

static D broadcast(const D &x, const D &y)
{
    D z(std::max(x.size(), y.size()), 1);

    for (size_t i = 0; i < z.size(); ++i) {
        int a = i < x.size() ? x[x.size()-1-i] : 1;
        int b = i < y.size() ? y[y.size()-1-i] : 1;

        need(a == b || a == 1 || b == 1,
             "incompatible broadcast");

        z[z.size()-1-i] = std::max(a, b);
    }

    return z;
}

static bool binary(Code k)
{
    return (k >= Add && k <= RealDiv) || k == Pow;
}

static bool unary(Code k)
{
    return k >= Relu && k <= Exp;
}

static bool imageOp(Code k)
{
    return k == Conv || k == Deconv ||
           k == AvgPool || k == MaxPool ||
           k == Nearest || k == Bilinear ||
           k == BatchNorm;
}

static float readFloat(const Tensor &t, size_t i)
{
    need(fp(t.type), "expected floating constant");

    U b = baldur_mil_element_bytes(t.type);

    need(i < t.data.size() / b,
         "constant read out of range");

    if (t.type == F32) {
        float v;
        std::memcpy(&v, t.data.data() + i * 4, 4);
        return v;
    }

    uint16_t h;
    std::memcpy(&h, t.data.data() + i * 2, 2);

    int e = (h >> 10) & 31;
    int m = h & 1023;

    if (e == 31) {
        if (m)
            return std::numeric_limits<float>::quiet_NaN();

        float inf = std::numeric_limits<float>::infinity();
        return h & 0x8000 ? -inf : inf;
    }

    float v = std::ldexp(
        float(e ? 1024 + m : m),
        e ? e - 25 : -24);

    return h & 0x8000 ? -v : v;
}

static bool writeFloat(Tensor &t, size_t i, float v)
{
    if (!std::isfinite(v))
        return false;

    U b = baldur_mil_element_bytes(t.type);

    if (!fp(t.type) || i >= t.data.size() / b)
        return false;

    if (t.type == F32) {
        std::memcpy(t.data.data() + i * 4, &v, 4);
        return true;
    }

    float a = std::fabs(v);

    if (a > 65504.0f)
        return false;

    int e = a == 0.0f
        ? 0
        : std::max(0, std::ilogb(a) + 14);

    int q = int(std::nearbyint(std::ldexp(a, 24 - e)));

    uint16_t h = uint16_t((e << 10) + q);

    if (std::signbit(v))
        h |= 0x8000;

    std::memcpy(t.data.data() + i * 2, &h, 2);
    return true;
}

static void spatial(Step &s,
                    const Tensor &x,
                    const Tensor &y,
                    const Tensor *w)
{
    auto &a = s.a;
    bool pool = s.code == AvgPool || s.code == MaxPool;
    bool trans = s.code == Deconv;

    need(x.shape.size() == 4 && y.shape.size() == 4,
         "only 2D NCHW spatial operations");

    need(a.size() == (trans ? 12U : 10U) && s.f.empty(),
         "invalid spatial attributes");

    const D &X = x.shape;
    const D &Y = y.shape;

    need(X[0] == Y[0], "batch dimension mismatch");

    int mode = pool ? a[4] : a[5];
    int pbase = pool ? 5 : 6;

    need(mode >= 0 && mode <= 3, "unknown padding mode");

    if (pool) {
        need(X[1] == Y[1], "pool channel mismatch");

        need(a[9] == 0 ||
             (s.code == AvgPool && a[9] == 1),
             "invalid exclude-padding mode");
    } else {
        need(w && w->shape.size() == 4,
             "invalid convolution weights");

        int g = a[0];

        need(g > 0 && X[1] % g == 0 && Y[1] % g == 0,
             "invalid convolution groups");

        if (trans) {
            need(w->shape[0] == X[1] &&
                 w->shape[1] == Y[1] / g,
                 "deconv requires IOHW weights");
        } else {
            need(w->shape[0] == Y[1] &&
                 w->shape[1] == X[1] / g,
                 "conv requires OIHW weights");
        }
    }

    for (int r = 0; r < 2; ++r) {
        int64_t in = X[2+r];
        int64_t out = Y[2+r];

        int64_t k = pool ? a[r] : w->shape[2+r];
        int64_t stride = pool ? a[2+r] : a[1+r];
        int64_t dilation = pool ? 1 : a[3+r];

        need(k > 0 && stride > 0 && dilation > 0,
             "invalid kernel, stride or dilation");

        int64_t eff = (k-1) * dilation + 1;

        int j = pbase + r * 2;
        int64_t before = a[j];
        int64_t after = a[j+1];

        int64_t opad = trans ? a[10+r] : 0;

        need(opad >= 0 && opad < stride,
             "invalid output padding");

        if (mode == 0) {
            need(before == 0 && after == 0,
                 "VALID with explicit padding");
        } else if (mode == 1 || mode == 3) {
            int64_t total;

            if (trans) {
                total = std::max<int64_t>(0, eff - stride);
                opad = std::max<int64_t>(0, stride - eff);
                a[10+r] = int32_t(opad);
            } else {
                int64_t target = (in + stride - 1) / stride;

                total = std::max<int64_t>(
                    0, (target - 1) * stride + eff - in);
            }

            before = mode == 1 ? total / 2 : (total + 1) / 2;
            after = total - before;
        }

        need(before >= 0 && after >= 0 &&
             before <= INT32_MAX && after <= INT32_MAX,
             "padding out of range");

        a[j] = int32_t(before);
        a[j+1] = int32_t(after);

        if (trans) {
            int64_t expected =
                (in-1)*stride + eff - before - after + opad;

            need(out == expected, "deconv output shape mismatch");
        } else {
            int64_t extent = in + before + after - eff;

            need(extent >= 0, "kernel exceeds padded input");

            need(out == extent / stride + 1,
                 "conv/pool output shape mismatch");
        }
    }

    // Wire always contains explicit padding.
    a[pool ? 4 : 5] = 2;
}

static void validate(Step &s, const std::vector<Tensor> &t)
{
    auto &a = s.a;
    auto &f = s.f;

    const Code k = s.code;
    const size_t n = s.x.size();

    auto args = [&](size_t lo, size_t hi) {
        need(n >= lo && n <= hi, "wrong input count");
    };

    auto attrs = [&](size_t ni, size_t nf) {
        need(a.size() == ni && f.size() == nf,
             "wrong attribute count");
    };

    auto input = [&](size_t i) -> const Tensor & {
        return t.at(s.x.at(i));
    };

    auto literal = [&](size_t i) {
        need(input(i).isConstant(),
             "requires constant input");
    };

    need(!s.y.empty(), "missing output");

    if (k != Split)
        need(s.y.size() == 1, "wrong output count");

    for (int v : a)
        need(v >= -(1 << 20) && v <= (1 << 20),
             "attribute outside BHG1 range");

    for (float v : f)
        need(std::isfinite(v), "non-finite attribute");

    const Tensor &y = t[s.y[0]];
    const D &Y = y.shape;

    if (k == Constant) {
        args(0, 0);
        attrs(0, 0);
        need(y.isConstant(), "missing constant data");
        return;
    }

    need(n != 0, "missing input");

    const Tensor &x = input(0);
    const D &X = x.shape;
    const int r = int(X.size());

    for (U id : s.y)
        need(!t[id].isConstant(),
             "runtime output contains constant payload");

    if (k != Cast && k != Quantize && k != Dequantize) {
        for (U id : s.y)
            need(t[id].type == x.type, "output dtype mismatch");

        for (size_t i = 1; i < n; ++i) {
            if (k == SDPA && i == 3)
                continue;

            need(input(i).type == x.type,
                 "mixed input dtypes");
        }
    }

    if (k <= Pow)
        need(fp(x.type), "compute requires fp16/fp32");

    if (binary(k)) {
        args(2, 2);
        attrs(0, 0);

        need(broadcast(X, input(1).shape) == Y,
             "binary output shape mismatch");
        return;
    }

    if (unary(k)) {
        args(1, 1);
        need(X == Y, "unary shape mismatch");

        switch (k) {
        case LeakyRelu:
            attrs(0, 1);
            break;

        case Clip:
            attrs(0, 2);
            need(f[0] <= f[1], "invalid clip bounds");
            break;

        case Gelu:
            attrs(1, 0);
            need(a[0] >= 0 && a[0] <= 2,
                 "unknown GELU approximation");
            break;

        case Softmax:
            attrs(1, 0);
            a[0] = axis(a[0], r);
            break;

        case Rsqrt:
            attrs(0, 1);
            need(f[0] >= 0, "invalid rsqrt epsilon");
            break;

        default:
            attrs(0, 0);
            break;
        }
        return;
    }

    switch (k) {
    case Conv:
    case Deconv: {
        args(2, 3);
        literal(1);

        spatial(s, x, y, &input(1));

        if (n == 3) {
            literal(2);
            need(input(2).shape == D{Y[1]},
                 "convolution bias shape");
        }
        break;
    }

    case Linear: {
        args(2, 3);
        attrs(0, 0);
        literal(1);

        const D &w = input(1).shape;

        need(!X.empty() && w.size() == 2 &&
             X.back() == w[1],
             "linear K mismatch");

        D z = X;
        z.back() = w[0];

        need(z == Y, "linear output shape");

        if (n == 3) {
            literal(2);
            need(input(2).shape == D{w[0]},
                 "linear bias shape");
        }
        break;
    }

    case Matmul: {
        args(2, 2);
        attrs(2, 0);

        need((a[0] == 0 || a[0] == 1) &&
             (a[1] == 0 || a[1] == 1),
             "invalid matmul transpose");

        D A = X;
        D C = input(1).shape;

        need(A.size() >= 2 && C.size() >= 2,
             "matmul rank-1 unsupported");

        if (a[0])
            std::swap(A[A.size()-2], A.back());

        if (a[1])
            std::swap(C[C.size()-2], C.back());

        int M = A[A.size()-2];
        int K = A.back();
        int N = C.back();

        need(K == C[C.size()-2], "matmul K mismatch");

        A.resize(A.size()-2);
        C.resize(C.size()-2);

        D z = broadcast(A, C);
        z.push_back(M);
        z.push_back(N);

        need(z == Y, "matmul output shape");
        break;
    }

    case SDPA: {
        args(3, 4);
        attrs(0, 0);

        const D &K = input(1).shape;
        const D &W = input(2).shape;

        need(r >= 3 &&
             K.size() == X.size() &&
             W.size() == X.size(),
             "SDPA rank mismatch");

        for (int i = 0; i < r-2; ++i)
            need(X[i] == K[i] && X[i] == W[i],
                 "SDPA batch/head mismatch");

        need(X.back() == K.back() &&
             K[r-2] == W[r-2],
             "SDPA E or S mismatch");

        D z = X;
        z.back() = W.back();

        need(z == Y, "SDPA output shape");

        if (n == 4) {
            const Tensor &m = input(3);

            need(m.type == B1 || m.type == x.type,
                 "SDPA mask dtype");

            D scores = X;
            scores.back() = K[r-2];

            need(!m.shape.empty() &&
                 m.shape.back() == K[r-2] &&
                 broadcast(m.shape, scores) == scores,
                 "SDPA mask shape");
        }

        s.f = {1.0f / std::sqrt(float(X.back()))};
        break;
    }

    case BatchNorm: {
        args(5, 5);
        attrs(0, 1);

        need(r == 4 && X == Y && f[0] > 0,
             "invalid batch_norm");

        for (size_t i = 1; i < 5; ++i)
            need(input(i).shape == D{X[1]},
                 "batch_norm parameter shape");
        break;
    }

    case LayerNorm:
    case RMSNorm: {
        args(1, k == RMSNorm ? 2 : 3);

        need(X == Y && f.size() == 1 && f[0] > 0,
             "invalid norm epsilon/shape");

        need(!a.empty() && a.size() <= X.size(),
             "norm axes must be resolved");

        D normalized;

        for (size_t i = 0; i < a.size(); ++i) {
            a[i] = axis(a[i], r);

            need(a[i] == r - int(a.size()) + int(i),
                 "only trailing norm axes supported");

            normalized.push_back(X[a[i]]);
        }

        for (size_t i = 1; i < n; ++i)
            need(input(i).shape == normalized,
                 "norm affine parameter shape");
        break;
    }

    case AvgPool:
    case MaxPool:
        args(1, 1);
        spatial(s, x, y, nullptr);
        break;

    case ReduceMean:
    case ReduceSum:
    case ReduceMax: {
        args(1, 1);

        need(f.empty() && a.size() >= 2 &&
             (a[0] == 0 || a[0] == 1),
             "invalid reduction attributes");

        std::vector<bool> reduced(X.size(), false);

        for (size_t i = 1; i < a.size(); ++i) {
            a[i] = axis(a[i], r);

            need(!reduced[a[i]], "duplicate reduction axis");

            reduced[a[i]] = true;
        }

        D z;
        for (int i = 0; i < r; ++i) {
            if (!reduced[i])
                z.push_back(X[i]);
            else if (a[0])
                z.push_back(1);
        }

        need(z == Y, "reduction output shape");
        break;
    }

    case Reshape:
        args(1, 1);

        need(f.empty() && a == Y &&
             elements(X) == elements(Y),
             "invalid resolved reshape");
        break;

    case Transpose: {
        args(1, 1);
        attrs(X.size(), 0);

        std::vector<bool> used(X.size(), false);
        D z;

        for (int &p : a) {
            p = axis(p, r);
            need(!used[p], "duplicate transpose axis");
            used[p] = true;
            z.push_back(X[p]);
        }

        need(z == Y, "transpose output shape");
        break;
    }

    case Concat: {
        attrs(1, 0);
        a[0] = axis(a[0], r);
        int ax = a[0];

        D z = X;
        int64_t total = 0;

        for (U id : s.x) {
            const D &q = t[id].shape;

            need(q.size() == X.size(), "concat rank");

            for (int j = 0; j < r; ++j)
                if (j != ax)
                    need(q[j] == X[j], "concat dimension");

            total += q[ax];
        }

        need(total <= INT32_MAX, "concat overflow");

        z[ax] = int32_t(total);
        need(z == Y, "concat output shape");
        break;
    }

    case Split: {
        args(1, 1);
        attrs(s.y.size()+1, 0);

        int ax = a[0] = axis(a[0], r);
        int64_t total = 0;

        for (size_t i = 0; i < s.y.size(); ++i) {
            D z = X;

            need(a[i+1] > 0, "invalid split size");

            z[ax] = a[i+1];
            total += a[i+1];

            need(z == t[s.y[i]].shape, "split output shape");
        }

        need(total == X[ax], "split extent mismatch");
        break;
    }

    case SliceIndex:
    case SliceSize: {
        args(1, 1);
        const bool hasSqueezeMask = (k == SliceIndex && a.size() == X.size() * 4);
        if (!hasSqueezeMask)
            attrs(X.size() * (k == SliceIndex ? 3 : 2), 0);
        else
            need(f.empty(), "wrong attribute count");

        D z;

        for (int j = 0; j < r; ++j) {
            int b = a[j];

            if (b < 0)
                b += X[j];

            need(b >= 0 && b < X[j], "slice begin");

            a[j] = b;

            if (k == SliceIndex) {
                const bool sq = hasSqueezeMask && (a[3*r + j] != 0);
                int end = a[r+j];
                int stride = a[2*r+j];

                need(stride > 0, "negative/zero slice stride");

                if (end < 0)
                    end += X[j];

                end = std::min(end, X[j]);

                need(end > b, "empty slice");

                a[r+j] = end;
                if (!sq)
                    z.push_back((end-b+stride-1)/stride);
            } else {
                int len = a[r+j];

                if (len == -1)
                    len = X[j] - b;

                need(len > 0 && len <= X[j]-b,
                     "invalid slice size");

                a[r+j] = len;
                z.push_back(len);
            }
        }

        need(z == Y, "slice output shape");
        break;
    }

    case Tile: {
        args(1, 1);
        attrs(X.size(), 0);
        D z;
        for (int j = 0; j < r; ++j) {
            need(a[j] >= 1, "invalid tile repeat");
            z.push_back(X[j] * a[j]);
        }
        need(z == Y, "tile output shape");
        break;
    }

    case Pad: {
        args(1, 1);
        attrs(X.size()*2, 1);

        D z = X;

        for (int j = 0; j < r; ++j) {
            need(a[2*j] >= 0 && a[2*j+1] >= 0,
                 "negative padding unsupported");

            z[j] += a[2*j] + a[2*j+1];
        }

        need(z == Y && fp(x.type),
             "pad dtype or output shape");
        break;
    }

    case Nearest:
    case Bilinear: {
        args(1, 1);
        attrs(k == Nearest ? 0 : 2, 2);

        need(fp(x.type) && r == 4 && Y.size() == 4 &&
             X[0] == Y[0] && X[1] == Y[1],
             "invalid resize tensor");

        if (k == Bilinear) {
            need((a[0] == 0 || a[0] == 1) &&
                 (a[1] == 0 || a[1] == 1) &&
                 !(a[0] && a[1]),
                 "invalid bilinear sampling mode");
        }

        for (int j = 0; j < 2; ++j)
            need(f[j] > 0 &&
                 std::floor(double(X[j+2])*f[j]) == Y[j+2],
                 "resize output shape");
        break;
    }

    case Cast:
        args(1, 1);
        attrs(0, 0);

        need(X == Y && fp(x.type) && fp(y.type),
             "only fp16/fp32 casts enabled");
        break;

    case Quantize:
    case Dequantize: {
        args(2, 3);
        literal(1);

        const Tensor &scale = input(1);

        Type ft = k == Quantize ? x.type : y.type;
        Type qt = k == Quantize ? y.type : x.type;

        need(fp(ft) && quant(qt) &&
             scale.type == ft && X == Y && f.empty(),
             "quantize/dequantize dtype or shape");

        if (scale.shape.empty()) {
            need(a.empty(), "scalar scale must omit axis");
        } else {
            need(scale.shape.size() == 1 && a.size() == 1,
                 "per-axis scale requires axis");

            a[0] = axis(a[0], r);

            need(scale.shape[0] == X[a[0]],
                 "per-axis scale length");
        }

        if (n == 3) {
            literal(2);

            need(input(2).type == qt &&
                 input(2).shape == scale.shape,
                 "zero_point dtype or shape");
        }

        for (L i = 0; i < elements(scale.shape); ++i) {
            float v = readFloat(scale, size_t(i));

            need(std::isfinite(v) && v > 0,
                 "invalid quantization scale");
        }
        break;
    }

    default:
        need(false, "unimplemented MIL operator");
    }
}

static void dependencies(
    const std::vector<Step> &p,
    size_t count,
    const V &outputs,
    V &producer,
    V &uses)
{
    producer.assign(count, Bad);
    uses.assign(count, 0);

    for (U i = 0; i < p.size(); ++i) {
        if (p[i].code == Dead)
            continue;

        for (U x : p[i].x)
            ++uses[x];

        for (U y : p[i].y)
            producer[y] = i;
    }

    for (U y : outputs)
        ++uses[y];
}

static void eliminateTranspose(
    std::vector<Step> &p,
    size_t count,
    V &outputs)
{
    V producer, uses;

    dependencies(p, count, outputs, producer, uses);

    V alias(count);

    for (U i = 0; i < count; ++i)
        alias[i] = i;

    for (Step &s : p) {
        if (s.code != Transpose)
            continue;

        bool identity = true;

        for (size_t j = 0; j < s.a.size(); ++j)
            identity &= s.a[j] == int(j);

        U x = s.x[0];
        U y = s.y[0];

        if (identity) {
            alias[y] = alias[x];
            s.code = Dead;
            continue;
        }

        U prev = producer[x];

        if (prev == Bad || uses[x] != 1 ||
            p[prev].code != Transpose)
            continue;

        Step &a = p[prev];

        if (a.a.size() != s.a.size())
            continue;

        bool inverse = true;

        for (size_t j = 0; j < s.a.size(); ++j)
            inverse &= a.a[s.a[j]] == int(j);

        if (inverse) {
            alias[y] = alias[a.x[0]];
            a.code = Dead;
            s.code = Dead;
        }
    }

    for (Step &s : p)
        if (s.code != Dead)
            for (U &x : s.x)
                x = alias[x];

    for (U &y : outputs)
        y = alias[y];
}

static void foldBatchNorm(
    std::vector<Step> &p,
    std::vector<Tensor> &t,
    const V &outputs)
{
    if (std::fegetround() != FE_TONEAREST)
        return;

    V producer, uses;

    dependencies(p, t.size(), outputs, producer, uses);

    for (Step &bn : p) {
        if (bn.code != BatchNorm)
            continue;

        U mid = bn.x[0];

        if (uses[mid] != 1)
            continue;

        U ci = producer[mid];
        U ai = Bad;
        U extra = Bad;

        if (ci == Bad)
            continue;

        // Match optional add(conv, channel_bias).
        if (p[ci].code == Add) {
            Step &add = p[ci];

            U lhs = add.x[0];
            U rhs = add.x[1];

            if (!t[lhs].data.empty())
                std::swap(lhs, rhs);

            if (t[rhs].data.empty() || uses[lhs] != 1)
                continue;

            ai = ci;
            extra = rhs;
            ci = producer[lhs];
        }

        if (ci == Bad || p[ci].code != Conv)
            continue;

        Step &conv = p[ci];

        const Tensor &originalW = t[conv.x[1]];

        if (originalW.data.empty())
            continue;

        bool allConst = true;

        for (size_t j = 1; j < 5; ++j)
            allConst &= !t[bn.x[j]].data.empty();

        if (!allConst)
            continue;

        const int C = originalW.shape[0];

        if (extra != Bad) {
            const D &d = t[extra].shape;

            bool validBias =
                elements(d) == 1 ||
                d == D{C,1,1} ||
                d == D{1,C,1,1};

            if (!validBias)
                continue;
        }

        // Copy-on-write. Shared original constants stay unchanged.
        Tensor w = originalW;

        Tensor b;
        b.type = w.type;
        b.shape = {C};
        b.data.resize(size_t(C) *
                      baldur_mil_element_bytes(b.type));

        const Tensor &mean = t[bn.x[1]];
        const Tensor &var = t[bn.x[2]];
        const Tensor &gamma = t[bn.x[3]];
        const Tensor &beta = t[bn.x[4]];

        size_t perChannel =
            size_t(elements(w.shape) / U(C));

        bool ok = true;

        for (int c = 0; c < C && ok; ++c) {
            float v = readFloat(var, c);
            float m = readFloat(mean, c);
            float g = readFloat(gamma, c);
            float z = readFloat(beta, c);

            if (!std::isfinite(v) || v < 0.0f) {
                ok = false;
                break;
            }

            float alpha = g / std::sqrt(v + bn.f[0]);
            float bias = 0.0f;

            if (conv.x.size() == 3)
                bias = readFloat(t[conv.x[2]], c);

            if (extra != Bad) {
                const Tensor &q = t[extra];

                size_t j = elements(q.shape) == 1
                    ? 0
                    : size_t(c);

                bias += readFloat(q, j);
            }

            ok = writeFloat(b, size_t(c),
                            (bias - m) * alpha + z);

            for (size_t j = 0; j < perChannel && ok; ++j) {
                size_t i = size_t(c)*perChannel + j;

                ok = writeFloat(w, i,
                    readFloat(originalW, i) * alpha);
            }
        }

        if (!ok)
            continue;

        // Append fresh constants only after the entire fold succeeds.
        U wi = U(t.size());
        t.push_back(std::move(w));

        U bi = U(t.size());
        t.push_back(std::move(b));

        Step fused = conv;

        fused.x = {conv.x[0], wi, bi};
        fused.y = bn.y;

        conv.code = Dead;

        if (ai != Bad)
            p[ai].code = Dead;

        bn = std::move(fused);
    }
}

static void foldQMatmul(
    std::vector<Step> &p,
    const std::vector<Tensor> &t,
    const V &outputs,
    const Caps &caps)
{
    if (!caps.relaxedInt8 || !caps.hmxInt8 ||
        !caps.types[QMatmul])
        return;

    V producer, uses;
    dependencies(p, t.size(), outputs, producer, uses);

    for (Step &m : p) {
        if (m.code != Matmul)
            continue;

        U left = m.x[0];
        U right = m.x[1];

        U ai = producer[left];
        U bi = producer[right];

        if (ai == Bad || bi == Bad || ai == bi ||
            uses[left] != 1 || uses[right] != 1)
            continue;

        Step &a = p[ai];
        Step &b = p[bi];

        auto eligible = [&](const Step &q) {
            return q.code == Dequantize &&
                   q.x.size() == 2 &&
                   q.a.empty() &&
                   t[q.x[0]].type == I8 &&
                   t[q.x[1]].shape.empty() &&
                   !t[q.x[1]].data.empty();
        };

        if (!eligible(a) || !eligible(b))
            continue;

        const D &shape = t[left].shape;

        int K = m.a[0]
            ? shape[shape.size()-2]
            : shape.back();

        // Worst case: 128 * 128 * K fits int32.
        if (K > 131071)
            continue;

        U required =
            bit(I8) | bit(t[left].type) | bit(t[m.y[0]].type);

        if ((caps.types[QMatmul] & required) != required)
            continue;

        m.code = QMatmul;
        m.x = {a.x[0], b.x[0], a.x[1], b.x[1]};

        a.code = Dead;
        b.code = Dead;
    }
}

static BaldurHtpGraph planLayout(
    const std::vector<Step> &p,
    std::vector<Tensor> &src,
    const V &inputs,
    const V &outputs,
    const Caps &caps)
{
    BaldurHtpGraph g;

    // Cache both physical representations of one logical tensor.
    V plain(src.size(), Bad);
    V packed(src.size(), Bad);

    auto create = [&](U id, bool image, bool constant) {
        Tensor q;

        q.type = src[id].type;
        q.shape = src[id].shape;
        q.strides = src[id].strides;

        if (constant) {
            // A constant is created once in plain layout. The packed
            // representation, if needed, is derived from that graph entry.
            q.data = std::move(src[id].data);
            q.lut = std::move(src[id].lut);
            q.placeholderConst = src[id].placeholderConst;
        }

        if (image)
            q.cpad = paddedChannels(q);

        U result = U(g.tensors.size());

        g.tensors.push_back(std::move(q));

        (image ? packed : plain)[id] = result;
        return result;
    };

    for (U x : inputs)
        g.inputs.push_back(create(x, false, false));

    auto ensure = [&](U id, bool image, U source) {
        U &want = (image ? packed : plain)[id];
        U &other = (image ? plain : packed)[id];

        if (want != Bad)
            return want;

        if (other == Bad) {
            need(src[id].isConstant(),
                 "layout planner missing producer");

            create(id, false, true);

            if (!image)
                return plain[id];
        }

        U from = other;
        U dest = create(id, image, false);

        Step conversion;

        conversion.code = image ? PackNHWC : UnpackNCHW;
        conversion.source = source;
        conversion.x = {from};
        conversion.y = {dest};

        g.steps.push_back(std::move(conversion));

        return dest;
    };

    for (const Step &s : p) {
        if (s.code == Dead || s.code == Constant)
            continue;

        Step z = s;
        z.x.clear();
        z.y.clear();

        bool image = imageOp(s.code);

        // 1x1 unpadded unit-stride Conv maps directly to HTP MM without NHWCp padding.
        if (caps.skipWireSerialize && s.code == Conv && s.x.size() >= 2 && s.a.size() >= 10) {
            const D &ws = src[s.x[1]].shape;
            if (ws.size() == 4 && ws[2] == 1 && ws[3] == 1 &&
                s.a[0] == 1 && s.a[1] == 1 && s.a[2] == 1 &&
                s.a[6] == 0 && s.a[7] == 0 && s.a[8] == 0 && s.a[9] == 0) {
                image = false;
            }
        }

        // Shape-preserving pointwise kernels can retain NHWCp.
        if (unary(s.code) && s.code != Softmax)
            image = packed[s.x[0]] != Bad;

        if (binary(s.code)) {
            image =
                packed[s.x[0]] != Bad &&
                src[s.x[0]].shape == src[s.x[1]].shape &&
                src[s.x[0]].shape.size() == 4;
        }

        if (s.code == Quantize ||
            s.code == Dequantize ||
            s.code == Cast)
            image = packed[s.x[0]] != Bad;

        for (size_t j = 0; j < s.x.size(); ++j) {
            bool wantsImage =
                image && (j == 0 || binary(s.code));

            z.x.push_back(
                ensure(s.x[j], wantsImage, s.source));
        }

        for (U id : s.y)
            z.y.push_back(create(id, image, false));

        z.engine = HVX;

        if (s.code == QMatmul) {
            z.engine = HMX_INT8;
        } else if (caps.hmxFp16 &&
                   src[s.x[0]].type == F16) {
            if (s.code == Linear ||
                s.code == Matmul ||
                s.code == SDPA ||
                s.code == Deconv)
                z.engine = HMX_FP16;

            if (s.code == Conv) {
                int cin = src[s.x[0]].shape[1];

                bool depthwise =
                    s.a[0] == cin &&
                    src[s.x[1]].shape[1] == 1;

                if (!depthwise)
                    z.engine = HMX_FP16;
            }
        }

        g.steps.push_back(std::move(z));
    }

    for (U y : outputs)
        g.outputs.push_back(ensure(y, false, Bad));

    return g;
}

static void serialize(
    BaldurHtpGraph &g,
    const Caps &caps)
{
    const auto &t = g.tensors;

    U limit = std::min(
        caps.maxArgBytes,
        caps.dma ? 128U*1024U*1024U : 65536U);

    need(limit > 0, "invalid transport limit");

    L meta = 44 + 4ULL*(g.inputs.size()+g.outputs.size());

    for (const Tensor &q : t)
        meta += 24 + 4ULL*q.shape.size();

    for (const Step &s : g.steps)
        meta += 20 + 4ULL*(
            s.x.size()+s.y.size()+s.a.size()+s.f.size());

    need(meta <= limit, "graph metadata exceeds RPC limit");

    L constantBase = align128(meta);
    L blob = constantBase;
    L arena = 0;

    V offsets(t.size());
    V sizes(t.size());

    for (size_t i = 0; i < t.size(); ++i) {
        U b = baldur_mil_tensor_bytes(t[i]);

        sizes[i] = b;

        if (!t[i].data.empty()) {
            need(t[i].data.size() == b,
                 "constant byte count mismatch");

            need(blob + b <= limit,
                 "constant pool exceeds RPC limit");

            offsets[i] = U(blob);
            blob += align128(b);
        } else {
            need(arena + b <= caps.workspaceBytes,
                 "DSP workspace exhausted");

            offsets[i] = U(arena);
            arena += align128(b);
        }
    }

    need(arena <= caps.workspaceBytes,
         "aligned workspace exceeds budget");

    need(blob <= limit,
         "aligned graph exceeds RPC limit");

    auto poolSize = [&](const V &ids) {
        L bytes = 0;

        for (U id : ids) {
            need(id < t.size(), "invalid graph IO ID");
            bytes += align128(sizes[id]);

            need(bytes <= limit,
                 "input/output pool exceeds RPC limit");
        }

        // Keep each RPC argument nonempty.
        return U(std::max<L>(1, bytes));
    };

    g.inputBytes = poolSize(g.inputs);
    g.outputBytes = poolSize(g.outputs);
    g.workspaceBytes = U(arena);

    B &w = g.wire;

    w.clear();
    w.reserve(size_t(blob));

    auto put = [&](U v) {
        w.push_back(uint8_t(v));
        w.push_back(uint8_t(v >> 8));
        w.push_back(uint8_t(v >> 16));
        w.push_back(uint8_t(v >> 24));
    };

    auto putFloat = [&](float v) {
        U raw;
        std::memcpy(&raw, &v, 4);
        put(raw);
    };

    put(BHG_MAGIC);
    put(BHG_ABI);
    put(U(blob));

    put(U(t.size()));
    put(U(g.steps.size()));

    put(U(g.inputs.size()));
    put(U(g.outputs.size()));

    put(g.inputBytes);
    put(g.outputBytes);
    put(g.workspaceBytes);

    put(U(constantBase));

    for (U id : g.inputs)
        put(id);

    for (U id : g.outputs)
        put(id);

    for (size_t i = 0; i < t.size(); ++i) {
        const Tensor &q = t[i];

        put(U(q.type));
        put(U(q.shape.size()));
        put(q.cpad);
        put(q.data.empty() ? 0 : 1);
        put(offsets[i]);
        put(sizes[i]);

        for (int d : q.shape)
            put(U(d));
    }

    for (const Step &s : g.steps) {
        put(U(s.code) | (U(s.engine) << 16));

        put(U(s.x.size()));
        put(U(s.y.size()));
        put(U(s.a.size()));
        put(U(s.f.size()));

        for (U id : s.x)
            put(id);

        for (U id : s.y)
            put(id);

        for (int a : s.a)
            put(U(a));

        for (float f : s.f)
            putFloat(f);
    }

    need(w.size() == meta, "metadata size mismatch");

    // Ordinary CPU heap only. Never point this vector at WC memory.
    w.resize(size_t(blob), 0);

    for (size_t i = 0; i < t.size(); ++i) {
        if (t[i].data.empty())
            continue;

        std::copy(t[i].data.begin(),
                  t[i].data.end(),
                  w.begin() + offsets[i]);
    }
}

static std::string signature(
    const V &ids,
    const std::vector<Tensor> &t)
{
    std::string result;

    for (U id : ids) {
        if (!result.empty())
            result += ",";

        result += "%" + std::to_string(id) + "=";

        if (id < t.size())
            result += baldur_mil_type_name(t[id].type);
        else
            result += "invalid_id";
    }

    return result;
}

static void checkBackend(
    const BaldurHtpGraph &g,
    const Caps &caps,
    Report &r)
{
    auto issue = [&](const Step &s, std::string why) {
        r.push_back({
            s.source,
            baldur_mil_op_name(s.code),
            std::move(why)
        });
    };

    for (const Step &s : g.steps) {
        U allowed = caps.types[s.code];

        if (!allowed) {
            issue(s, "kernel absent from local SKEL manifest");
            continue;
        }

        auto checkTypes = [&](const V &ids) {
            for (U id : ids) {
                const Tensor &q = g.tensors[id];

                if (!(allowed & bit(q.type))) {
                    issue(s,
                        "tensor %" + std::to_string(id) +
                        " unsupported dtype " +
                        baldur_mil_type_name(q.type));
                }
            }
        };

        checkTypes(s.x);
        checkTypes(s.y);

        if (s.engine == HMX_FP16 && !caps.hmxFp16)
            issue(s, "HMX FP16 unavailable");

        if (s.engine == HMX_INT8 && !caps.hmxInt8)
            issue(s, "HMX INT8 unavailable");

        if (caps.reject) {
            std::string why = caps.reject(s, g.tensors);

            if (!why.empty())
                issue(s, std::move(why));
        }
    }

    auto checkIO = [&](const V &ids) {
        for (U id : ids) {
            Type ty = g.tensors[id].type;

            if (!(caps.ioTypes & bit(ty)))
                r.push_back({
                    Bad,
                    "$io",
                    "tensor %" + std::to_string(id) +
                    " unsupported dtype " +
                    baldur_mil_type_name(ty)
                });
        }
    };

    checkIO(g.inputs);
    checkIO(g.outputs);
}

static Report checkSupport(
    const Mil &m,
    const Caps &caps,
    BaldurHtpGraph *result,
    std::vector<Tensor> *consume)
{
    Report r;

    if (result)
        *result = {};

    auto graphError = [&](std::string msg) {
        r.push_back({Bad, "$graph", std::move(msg)});
    };

    if (caps.abi != BHG_ABI)
        graphError("BHG1 SKEL not deployed or ABI mismatch");

    if (m.outputs.empty())
        graphError("graph has no outputs");

    if (m.tensors.size() >= Bad || m.nodes.size() >= Bad) {
        graphError("graph ID range exhausted");
        return r;
    }

    std::vector<bool> defined(m.tensors.size(), false);
    std::vector<bool> valid(m.tensors.size(), true);

    for (U id = 0; id < m.tensors.size(); ++id) {
        const Tensor &t = m.tensors[id];

        try {
            need(!t.cpad, "MIL input must use logical layout");

            U b = baldur_mil_tensor_bytes(t);

            if (!t.data.empty())
                need(t.data.size() == b,
                     "constant byte size mismatch");
        } catch (const char *why) {
            valid[id] = false;

            r.push_back({
                Bad,
                "$tensor",
                "%" + std::to_string(id) +
                " " + baldur_mil_type_name(t.type) +
                " " + why
            });
        }
    }

    for (U id : m.inputs) {
        if (id >= m.tensors.size()) {
            graphError("invalid input ID");
            continue;
        }

        if (defined[id] || !m.tensors[id].data.empty())
            graphError("duplicate or constant graph input");

        defined[id] = true;
    }

    std::vector<Step> p;
    p.reserve(m.nodes.size());

    for (U i = 0; i < m.nodes.size(); ++i) {
        const Node &n = m.nodes[i];

        Code code = lookup(n.op);
        bool ok = true;

        auto issue = [&](std::string why) {
            r.push_back({i, n.op, std::move(why)});
            ok = false;
        };

        if (code == Dead)
            issue("unknown MIL operator");

        if (!n.unsupported.empty())
            issue(n.unsupported);

        for (U id : n.x) {
            if (id >= m.tensors.size()) {
                issue("input ID out of range");
                continue;
            }

            if (!defined[id])
                issue("undefined input %" + std::to_string(id));

            if (!valid[id])
                issue("unsupported input %" +
                      std::to_string(id) + " " +
                      baldur_mil_type_name(m.tensors[id].type));
        }

        for (U id : n.y) {
            if (id >= m.tensors.size()) {
                issue("output ID out of range");
                continue;
            }

            if (defined[id])
                issue("duplicate SSA definition %" +
                      std::to_string(id));

            if (!valid[id])
                issue("unsupported output %" +
                      std::to_string(id) + " " +
                      baldur_mil_type_name(m.tensors[id].type));

            defined[id] = true;
        }

        if (!ok)
            continue;

        Step s;

        s.code = code;
        s.source = i;
        s.x = n.x;
        s.y = n.y;
        s.a = n.a;
        s.f = n.f;

        try {
            validate(s, m.tensors);
            p.push_back(std::move(s));
        } catch (const char *why) {
            issue(
                std::string(why) +
                " [" + signature(n.x, m.tensors) +
                " -> " + signature(n.y, m.tensors) + "]");
        }
    }

    for (U id : m.outputs) {
        if (id >= m.tensors.size() || !defined[id])
            graphError("undefined graph output");
    }

    // All MIL-level diagnostics have been collected.
    // Backend planning requires a structurally valid graph.
    if (!r.empty())
        return r;

    try {
        V outputs = m.outputs;

        std::vector<Tensor> t;
        if (consume) t.swap(*consume);
        else t = m.tensors;

        eliminateTranspose(p, t.size(), outputs);

        if (caps.foldBN)
            foldBatchNorm(p, t, outputs);

        foldQMatmul(p, t, outputs, caps);

        BaldurHtpGraph g =
            planLayout(p, t, m.inputs, outputs, caps);

        checkBackend(g, caps, r);

        if (!r.empty())
            return r;

        if (!caps.skipWireSerialize)
            serialize(g, caps);

        if (result)
            *result = std::move(g);

    } catch (const char *why) {
        graphError(why);
    }

    return r;
}

Report baldur_mil_check_support(const Mil &m, const Caps &caps, BaldurHtpGraph *result)
{
    return checkSupport(m, caps, result, nullptr);
}

bool baldur_mil_lower(Mil &&m, const Caps &caps, BaldurHtpGraph &g, Report &report)
{
    report = checkSupport(m, caps, &g, &m.tensors);
    return report.empty();
}

bool baldur_mil_lower(
    const Mil &m,
    const Caps &caps,
    BaldurHtpGraph &g,
    Report &report)
{
    report = baldur_mil_check_support(m, caps, &g);
    return report.empty();
}

} // namespace baldur
