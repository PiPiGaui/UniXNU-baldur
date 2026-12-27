#include "BaldurMilParser.h"

#include <cassert>
#include <cmath>
#include <cstdio>
#include <string>

using namespace baldur;

static void put(B& b, size_t p, uint64_t v, unsigned n) {
    assert(p + n <= b.size());
    for (unsigned i = 0; i < n; ++i)
        b[p + i] = uint8_t(v >> (8 * i));
}

static B makeWeights() {
    B b(136, 0);

    put(b, 0, 1, 4);              // storage_header.count
    put(b, 4, 2, 4);              // version
    put(b, 64, 0xDEADBEEF, 4);    // blob_metadata.sentinel
    put(b, 68, 1, 4);             // Float16
    put(b, 72, 8, 8);             // sizeInBytes
    put(b, 80, 128, 8);           // payload offset

    put(b, 128, 0x3c00, 2);
    put(b, 130, 0x4000, 2);
    put(b, 132, 0x4200, 2);
    put(b, 134, 0x4400, 2);
    return b;
}

static const Node& findOp(const Mil& m, const char* name) {
    for (const auto& n : m.nodes)
        if (n.op == name) return n;
    std::fprintf(stderr, "missing op: %s\n", name);
    std::abort();
}

static Mil parse(const std::string& source, const B& weights = {}) {
    Mil m;
    std::string error;

    if (!parseMil(source, weights, m, error)) {
        std::fprintf(stderr, "parse error: %s\n", error.c_str());
        std::abort();
    }
    return m;
}

static void supported(const Mil& m) {
    for (const auto& n : m.nodes) {
        if (!n.unsupported.empty()) {
            std::fprintf(stderr, "%s: %s\n",
                         n.op.c_str(), n.unsupported.c_str());
            std::abort();
        }
    }
}

static const char* convModel = R"MIL(
program(1.3)
{
    func main<ios18>(
        tensor<fp16, [1,2,4,4]> x
    ) {
        tensor<fp16, [2,2,1,1]> w = const()[
            name=string("conv_weight"),
            val=tensor<fp16, [2,2,1,1]>(
                BLOBFILE(
                    path=string("@model_path/weights/weight.bin"),
                    offset=uint64(64)
                )
            )
        ];

        tensor<fp16, [2]> mean = const()[
            val=tensor<fp16, [2]>([0.0, 0.0])
        ];

        tensor<fp16, [2]> variance = const()[
            val=tensor<fp16, [2]>([1.0, 1.0])
        ];

        tensor<int32, [2]> stride = const()[
            val=tensor<int32, [2]>([1,1])
        ];

        string padding = const()[val=string("same")];

        tensor<fp16, [1,2,4,4]> c = conv(
            weight=w, x=x, strides=stride, pad_type=padding
        )[name=string("conv0")];

        tensor<fp16, [1,2,4,4]> b = batch_norm(
            variance=variance, mean=mean, x=c, epsilon=0.00001
        );

        tensor<fp16, [1,2,4,4]> y = relu(x=b);
    } -> (y);
}
)MIL";

static void testConv() {
    Mil m = parse(convModel, makeWeights());
    supported(m);

    assert(m.inputs.size() == 1);
    assert(m.outputs.size() == 1);

    const Node& c = findOp(m, "conv");
    const Node& b = findOp(m, "batch_norm");
    const Node& r = findOp(m, "relu");

    assert(c.x.size() == 2);
    assert(c.a == D({1,1,1,1,1,1,0,0,0,0}));

    const auto& w = m.tensors.at(c.x[1]);
    assert(w.shape == D({2,2,1,1}));
    assert(w.data == B({0,60,0,64,0,66,0,68}));

    assert(b.x.size() == 5);
    assert(b.x[0] == c.y[0]);
    assert(b.f.size() == 1);
    assert(std::fabs(b.f[0] - 1e-5f) < 1e-8f);

    assert(m.tensors.at(b.x[3]).data == B({0,60,0,60}));
    assert(m.tensors.at(b.x[4]).data == B({0,0,0,0}));

    assert(r.x[0] == b.y[0]);
    assert(m.outputs[0] == r.y[0]);

    std::puts("PASS Conv + BN + ReLU + BLOBFILE");
}

static void testLinear() {
    Mil m = parse(R"MIL(
    program(1.3) {
        func main<ios18>(tensor<fp16,[1,2]> x) {
            tensor<fp16,[2,2]> w = const()[
                val=tensor<fp16,[2,2]>([[1.0,2.0],[3.0,4.0]])
            ];
            tensor<fp16,[2]> b = const()[
                val=tensor<fp16,[2]>([0.5,-0.5])
            ];
            tensor<fp16,[1,2]> z = linear(bias=b,weight=w,x=x);
            tensor<fp16,[1,2]> y = gelu(
                x=z,mode="TANH_APPROXIMATION"
            );
        } -> (y);
    }
    )MIL");

    supported(m);
    const auto& linear = findOp(m, "linear");
    const auto& gelu = findOp(m, "gelu");

    assert(linear.x.size() == 3);
    assert(linear.a.empty() && linear.f.empty());
    assert(gelu.a == D({1}));
    assert(gelu.x == linear.y);

    assert(m.tensors.at(linear.x[1]).data ==
           B({0,60,0,64,0,66,0,68}));

    std::puts("PASS Linear + GELU");
}

static void testAttention() {
    Mil m = parse(R"MIL(
    program(1.3) {
        func main<ios18>(
            tensor<fp16,[1,2,4,8]> q,
            tensor<fp16,[1,2,4,8]> k,
            tensor<fp16,[1,2,4,8]> v,
            tensor<bool,[4,4]> mask
        ) {
            tensor<fp16,[1,2,4,8]> y =
                scaled_dot_product_attention(
                    value=v,attn_mask=mask,key=k,query=q
                );
        } -> (y);
    }
    )MIL");

    supported(m);
    const auto& a = findOp(m, "scaled_dot_product_attention");
    assert(a.x == V({0,1,2,3}));
    assert(a.a.empty() && a.f.empty());
    assert(m.outputs == a.y);

    std::puts("PASS SDPA");
}

static void testTuple() {
    Mil m = parse(R"MIL(
    program(1.3) {
        func main<ios18>(tensor<fp16,[1,4]> x) {
            (
                tensor<fp16,[1,2]> a,
                tensor<fp16,[1,2]> b
            ) = split(x=x,axis=1,num_splits=2);
        } -> (a,b);
    }
    )MIL");

    supported(m);
    const auto& n = findOp(m, "split");
    assert(n.a == D({1,2,2}));
    assert(n.y.size() == 2);
    assert(n.y == m.outputs);

    std::puts("PASS tuple outputs");
}

static void testFallback() {
    Mil m = parse(R"MIL(
    program(1.3) {
        func main<ios18>(tensor<fp16,[1,4]> x) {
            tensor<fp16,[1,4]> a = custom_attention(x=x);
            tensor<fp16,[1,4]> b = relu(x=a,unknown_flag=true);
        } -> (b);
    }
    )MIL");

    assert(!m.nodes.at(0).unsupported.empty());
    assert(!m.nodes.at(1).unsupported.empty());

    Mil d = parse(R"MIL(
    program(1.3) {
        func main<ios18>(tensor<fp16,[1,?]> x) {
            tensor<fp16,[1,?]> y = relu(x=x);
        } -> (y);
    }
    )MIL");

    assert(!d.nodes.at(0).unsupported.empty());
    std::puts("PASS unknown op + attributes + dynamic shape");
}

static void testMalformed() {
    auto reject = [](const std::string& text, const B& w) {
        Mil m;
        std::string error;
        bool ok = parseMil(text, w, m, error);
        assert(!ok);
        assert(!error.empty());
        assert(m.tensors.empty() && m.nodes.empty());
    };

    reject("", {});
    reject("program(1.3){", {});
    reject("program(1.3){func main<ios18>(", {});
    reject("program(1.3){/*", {});
    reject("program(1.3){func main<ios18>(){string a=const()["
           "val=string(\"broken", {});

    reject(R"MIL(
        program(1.3) {
            func main<ios18>() {
                tensor<fp16,[4]> a = const()[
                    val=tensor<fp16,[4]>([1.0,2.0])
                ];
            } -> (a);
        }
    )MIL", {});

    reject(R"MIL(
        program(1.3) {
            func main<ios18>(tensor<fp16,[1]> x) {
                tensor<fp16,[1]> y = relu(x=missing);
            } -> (y);
        }
    )MIL", {});

    B w = makeWeights();
    for (size_t n = 0; n < w.size(); ++n)
        reject(convModel, B(w.begin(), w.begin() + n));

    for (size_t p : {size_t(4),size_t(64),size_t(68),
                     size_t(72),size_t(80)}) {
        B bad = w;
        bad[p] ^= 0xff;
        reject(convModel, bad);
    }

    B overflow = w;
    put(overflow, 80, UINT64_MAX, 8);
    reject(convModel, overflow);

    const std::string text = convModel;
    for (size_t n = 0; n < text.size(); ++n) {
        Mil m;
        std::string error;
        parseMil(std::string_view(text.data(), n), w, m, error);
    }

    std::puts("PASS malformed MIL and weight truncation");
}

static void testCoreMLv10() {
    const char* coreml10 = R"MIL(
program(1.0)
[buildInfo = dict<tensor<string, []>, tensor<string, []>>({{"coremlc-version", "3520.5.1"}})]
{
    func main<ios16>(tensor<fp16, [1, 4]> x) {
        tensor<fp16, [4, 4]> W = const()[name = tensor<string, []>("W"), val = tensor<fp16, [4, 4]>(BLOBFILE(path = tensor<string, []>("@model_path/weights/weight.bin"), offset = tensor<uint64, []>(64)))];
        tensor<fp16, [1, 4]> y = linear(weight = W, x = x)[name = tensor<string, []>("lin0")];
    } -> (y);
}
)MIL";
    Mil m;
    std::string err;
    assert(!parseMil(coreml10, {}, m, err, false));
    assert(parseMil(coreml10, {}, m, err, true));
    supported(m);
    assert(m.nodes.size() == 2);
    assert(m.nodes[0].op == "const");
    assert(m.nodes[1].op == "linear");

    const char* e5rtMil = R"MIL(
program(1.3)
[buildInfo = dict<string, string>({{"coremlc-version", "3520.5.1"}})]
{
    func main_ane<ios16>(tensor_buffer<fp16, shape=[1, 4], strides=[32, 1], interleave_factors=[1, 1]> x) {
        tensor<fp16, [1, 4]> x0 = tensor_buffer_to_tensor<ios17>(input = x)[milId = uint64(0)];
        tensor<fp16, [1, 4]> y0 = linear(bias = tensor<fp16, [4]>([0x1p+0, 0x1p+0, 0x1p+0, 0x1p+0]), weight = tensor<fp16, [4, 4]>(BLOBFILE(path = string("@model_path/weights1.bin"), offset = uint64(64))), x = x0)[milId = uint64(1), name = string("lin0")];
        tensor_buffer<fp16, shape=[1, 4], strides=[32, 1], interleave_factors=[1, 1]> y = tensor_to_tensor_buffer<ios17>(input = y0, interleave_factors = tensor<uint8, [2]>([1, 1]), strides = tensor<int64, [2]>([32, 1]))[milId = uint64(2)];
    } -> (y);
}
)MIL";
    assert(parseMil(e5rtMil, {}, m, err, true));
    supported(m);
    std::vector<int64_t> milIds;
    for (const auto& nd : m.nodes) {
        if (nd.milId >= 0) milIds.push_back(nd.milId);
    }
    assert(milIds == (std::vector<int64_t>{0, 1, 2}));
    assert(m.tensors[m.inputs[0]].strides == D({32, 1}));
    assert(m.tensors[m.outputs[0]].strides == D({32, 1}));

    Caps caps;
    caps.abi = BHG_ABI;
    caps.types[Linear] = 1U << F16;
    caps.types[Reshape] = 1U << F16;
    caps.types[Constant] = 1U << F16;
    caps.ioTypes = 1U << F16;
    caps.maxArgBytes = 1024U * 1024U;
    caps.workspaceBytes = 1024U * 1024U;
    caps.dma = true;
    caps.hmxFp16 = true;
    BaldurHtpGraph graph;
    Report issues;
    assert(baldur_mil_lower(m, caps, graph, issues));
    assert(issues.empty());
    assert(graph.tensors[graph.inputs[0]].strides == D({32, 1}));
    assert(graph.tensors[graph.outputs[0]].strides == D({32, 1}));
    // The read-only overload above preserves the MIL program. The daemon
    // consumes it and keeps the original allocation for each constant.
    const auto *weight = m.tensors[findOp(m, "linear").x[1]].data.data();
    assert(graph.steps.size() == 3 && graph.steps[1].code == Linear);
    assert(weight && graph.tensors[graph.steps[1].x[1]].data.data() != weight);
    caps.skipWireSerialize = true;
    assert(baldur_mil_lower(std::move(m), caps, graph, issues));
    assert(m.tensors.empty() && m.funcName == "main_ane");
    assert(graph.steps.size() == 3 && graph.steps[1].code == Linear);
    assert(graph.tensors[graph.steps[1].x[1]].data.data() == weight);
    std::puts("PASS CoreML program(1.0) + E5RT tensor_buffer/milId + allowMissingWeights + lowering");
}

static void testLut4AndMultiFunc() {
    // Build a valid weight.bin v2 with 2 blobs:
    // blob0 @ 64: uint4 [2, 4, 1, 1] -> 8 elements -> 4 bytes @ 128
    // blob1 @ 192: fp16 [1, 1, 1, 1, 16, 1] -> 16 fp16 -> 32 bytes @ 256
    B wb(320, 0);
    put(wb, 0, 2, 4);               // count=2
    put(wb, 4, 2, 4);               // ver=2
    put(wb, 64, 0xDEADBEEF, 4);
    put(wb, 68, 11, 4);             // uint4
    put(wb, 72, 4, 8);              // 4 bytes
    put(wb, 80, 128, 8);            // payload @ 128
    wb[128] = 0x10; wb[129] = 0x32; wb[130] = 0x54; wb[131] = 0x76;
    put(wb, 192, 0xDEADBEEF, 4);
    put(wb, 196, 1, 4);             // fp16
    put(wb, 200, 32, 8);            // 32 bytes
    put(wb, 208, 256, 8);           // payload @ 256
    for (size_t i = 0; i < 16; ++i) put(wb, 256 + i * 2, 0x3c00, 2);

    const char* llmMil = R"MIL(
program(1.3)
{
    func infer<ios18>(
        tensor<fp16, [1, 1, 4]> hidden_states,
        state<tensor<fp16, [2, 1, 4, 4]>> kv_cache
    ) {
        tensor<fp16, [2, 4, 1, 1]> wq = constexpr_lut_to_dense(
            indices = tensor<uint4, [2, 4, 1, 1]>(BLOBFILE(path = string("@model_path/weights/weight.bin"), offset = uint64(64))),
            lut = tensor<fp16, [1, 1, 1, 1, 16, 1]>(BLOBFILE(path = string("@model_path/weights/weight.bin"), offset = uint64(192)))
        )[milId = uint64(0)];
        tensor<fp16, [2, 1, 4, 4]> st = read_state(input = kv_cache)[milId = uint64(1)];
        write_state(data = st, input = kv_cache)[milId = uint64(2)];
        tensor<fp16, [1, 4, 1]> t0 = transpose(perm = tensor<int32, [3]>([0, 2, 1]), x = hidden_states)[milId = uint64(3)];
        tensor<fp16, [1, 4, 1, 1]> e0 = expand_dims(axes = tensor<int32, [1]>([2]), x = t0)[milId = uint64(4)];
        tensor<fp16, [1, 2, 1, 1]> c0 = conv(dilations = tensor<int32, [2]>([1, 1]), groups = int32(1), pad = tensor<int32, [4]>([0, 0, 0, 0]), pad_type = string("valid"), strides = tensor<int32, [2]>([1, 1]), weight = wq, x = e0)[milId = uint64(5)];
        tensor<fp16, [1, 2, 1]> s0 = squeeze(axes = tensor<int32, [1]>([2]), x = c0)[milId = uint64(6)];
        tensor<fp16, [1, 2, 2]> ti = tile(reps = tensor<int32, [3]>([1, 1, 2]), x = s0)[milId = uint64(7)];
        tensor<fp16, [1, 2, 1]> sl = slice_by_index(begin = tensor<int32, [3]>([0, 0, 0]), end = tensor<int32, [3]>([1, 2, 1]), end_mask = tensor<bool, [3]>([true, true, false]), x = ti)[milId = uint64(8)];
        tensor<fp16, [1, 1, 1]> mx = reduce_max(axes = tensor<int32, [1]>([1]), keep_dims = bool(true), x = sl)[milId = uint64(9)];
    } -> (mx);
    func prefill<ios18>(tensor<fp16, [1, 4]> x) {
        tensor<fp16, [1, 4]> y = relu(x = x);
    } -> (y);
}
)MIL";
    Mil m;
    std::string err;
    assert(parseMil(llmMil, wb, m, err, false, "infer"));
    assert(m.funcName == "infer");
    const Node& wnode = findOp(m, "const");
    assert(m.tensors[wnode.y[0]].lut.valid());
    assert(m.tensors[wnode.y[0]].lut.indexType == U4);
    assert(m.tensors[wnode.y[0]].lut.indices.size() == 4);

    // Confirm stateful ops are marked unsupported while pure compute ops are supported.
    const Node& rs = findOp(m, "read_state");
    const Node& ws = findOp(m, "write_state");
    const Node& cv = findOp(m, "conv");
    const Node& tl = findOp(m, "tile");
    const Node& rm = findOp(m, "reduce_max");
    assert(!rs.unsupported.empty());
    assert(!ws.unsupported.empty());
    assert(cv.unsupported.empty());
    assert(tl.unsupported.empty());
    assert(rm.unsupported.empty());

    // Confirm targetFunc="prefill" selects the second function cleanly.
    Mil mp;
    assert(parseMil(llmMil, wb, mp, err, false, "prefill"));
    assert(mp.funcName == "prefill");
    supported(mp);

    // Confirm allowMissingWeights validation pass on multi-func + LUT4.
    Mil mv;
    assert(parseMil(llmMil, {}, mv, err, true, "infer"));
    assert(mv.funcName == "infer");

    std::vector<Mil> program;
    assert(parseMilProgram(llmMil, wb, program, err));
    assert(program.size() == 2 && program[0].funcName == "infer" && program[1].funcName == "prefill");
    assert(program[0].inputNames == m.inputNames && program[1].outputNames == mp.outputNames);
    supported(program[1]);
    assert(!parseMilProgram(std::string(llmMil) + "!", wb, program, err));
    assert(program.empty() && !err.empty());

    std::puts("PASS LUT4 + multi-func + state + expand/squeeze/tile/slice_mask/reduce_max");
}

int main() {
    testConv();
    testLinear();
    testAttention();
    testTuple();
    testFallback();
    testMalformed();
    testCoreMLv10();
    testLut4AndMultiFunc();

    std::puts("PASS BaldurMilParser");
    return 0;
}
