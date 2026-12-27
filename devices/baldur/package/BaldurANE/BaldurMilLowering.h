#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace baldur {

using U = uint32_t;
using V = std::vector<U>;
using D = std::vector<int32_t>;
using F = std::vector<float>;
using B = std::vector<uint8_t>;

constexpr U Bad = ~U(0);
constexpr U BHG_MAGIC = 0x31474842U; // "BHG1"
constexpr U BHG_ABI = 1;
constexpr U HVX_BYTES = 128;

enum Type : U {
    F16 = 1,
    F32 = 2,
    I8  = 3,
    U8  = 4,
    B1  = 5,
    I32 = 6,
    BF16 = 7,
    I64 = 8,
    F64 = 9,
    U4  = 10,
    I4  = 11
};

enum Code : U {
    Conv = 0,
    Deconv,
    Linear,
    Matmul,
    SDPA,

    BatchNorm,
    LayerNorm,
    RMSNorm,

    AvgPool,
    MaxPool,
    ReduceMean,
    ReduceSum,
    ReduceMax,

    Add,
    Sub,
    Mul,
    RealDiv,

    Relu,
    Relu6,
    LeakyRelu,
    Clip,
    Sigmoid,
    Tanh,
    Silu,
    Gelu,
    Softmax,
    Rsqrt,
    Exp,
    Pow,

    Reshape,
    Transpose,
    Concat,
    Split,
    SliceIndex,
    SliceSize,
    Pad,
    Nearest,
    Bilinear,
    Cast,
    Constant,
    Quantize,
    Dequantize,
    Tile,

    // Internal BHG1 operations.
    PackNHWC,
    UnpackNCHW,
    QMatmul,

    Dead
};

enum Engine : U {
    HVX = 0,
    HMX_FP16 = 1,
    HMX_INT8 = 2
};

struct LutData {
    Type indexType = U8;   // U4 or U8
    B    indices;          // packed indices (ceil(elems/2) for U4, elems for U8)
    D    lutShape;         // e.g. [384, 1, 1, 1, 16, 1] or [384, 1, 16, 1]
    B    lut;              // FP16/FP32 table bytes matching Tensor::type
    // The daemon may group several decoded matrices into a single immutable
    // DMA allocation. The graph keeps the bytes alive across idle unmaps.
    struct Slab {
        std::shared_ptr<uint8_t> base;
        size_t bytes = 0, matrices = 0;
    };
    std::shared_ptr<const Slab> slab;
    size_t offset = 0, length = 0;
    const uint8_t *indexData() const {
        return slab ? slab->base.get()+offset : indices.data();
    }
    size_t indexSize() const { return slab ? length : indices.size(); }
    bool valid() const { return indexSize() && !lut.empty(); }
};

struct Tensor {
    Type type = F16;

    // Always logical MIL dimensions.
    D shape;

    // Little-endian, densely packed constant data.
    // Empty for runtime tensors (or compact LUT / validation-placeholder constants).
    B data;

    // Zero means plain logical layout.
    // Nonzero means physical NHWCp, logical NCHW.
    U cpad = 0;

    // Optional physical element strides for E5RT tensor_buffer<..., strides=[...]>.
    D strides;

    // Optional compact palettized constant (constexpr_lut_to_dense).
    LutData lut;

    // True only during allowMissingWeights validation passes for large BLOBFILE constants.
    bool placeholderConst = false;

    bool isConstant() const { return !data.empty() || lut.valid() || placeholderConst; }
};

struct Node {
    std::string op;
    V x;
    V y;
    D a;
    F f;

    // Parser must set this for unrepresented attributes.
    std::string unsupported;

    // Optional CoreML E5RT [milId = uint64(N)] attribute (-1 if absent).
    int64_t milId = -1;
};

struct Mil {
    std::vector<Tensor> tensors;
    std::vector<Node> nodes;
    V inputs;
    V outputs;
    std::string funcName;
    std::vector<std::string> inputNames;
    std::vector<std::string> outputNames;
};

struct Step {
    Code code = Dead;
    U source = Bad;
    V x;
    V y;
    D a;
    F f;
    Engine engine = HVX;
};

struct Issue {
    U source;
    std::string op;
    std::string reason;
};

using Report = std::vector<Issue>;

struct Caps {
    // Zero means no compatible deployed graph SKEL.
    U abi = 0;

    // dtype bit = 1U << Type.
    // A nonzero entry advertises the entire validated
    // BHG1 contract for the corresponding operation.
    U types[Dead] = {};

    U ioTypes = 0;

    // Maximum per-RPC-argument size.
    U maxArgBytes = 65536;

    // Actual DSP-side graph workspace budget.
    U workspaceBytes = 0;

    bool dma = false;
    bool foldBN = true;

    // Permit signed symmetric INT8 matmul fusion.
    // Default off because rounding can differ from DQ+FP16.
    bool relaxedInt8 = false;

    bool hmxFp16 = false;
    bool hmxInt8 = false;

    // When true (e.g. baldur-aned executing per-step over HTP DMA with large LLM weights),
    // skip packing all graph constants into a single monolithic wire blob and skip
    // NHWCp channel-padding for 1x1 convolutions.
    bool skipWireSerialize = false;

    // Optional additional local-only kernel restrictions.
    // Must never perform FastRPC or IOKit operations.
    std::string (*reject)(
        const Step &,
        const std::vector<Tensor> &) = nullptr;
};

struct BaldurHtpGraph {
    std::vector<Tensor> tensors;
    std::vector<Step> steps;
    V inputs;
    V outputs;

    U inputBytes = 0;
    U outputBytes = 0;
    U workspaceBytes = 0;

    B wire;
};

const char *baldur_mil_type_name(Type);
const char *baldur_mil_op_name(Code);

U baldur_mil_element_bytes(Type);
U baldur_mil_tensor_bytes(const Tensor &);

Report baldur_mil_check_support(
    const Mil &,
    const Caps &,
    BaldurHtpGraph *result = nullptr);

bool baldur_mil_lower(
    const Mil &,
    const Caps &,
    BaldurHtpGraph &,
    Report &);

// Transfer tensor storage to the graph. Symbol and function names remain valid.
bool baldur_mil_lower(Mil &&, const Caps &, BaldurHtpGraph &, Report &);

} // namespace baldur
