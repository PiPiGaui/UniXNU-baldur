#include "BaldurMilLowering.h"

#include <cassert>
#include <cmath>
#include <cstdio>
#include <cstring>

using namespace baldur;

static Tensor tensor(Type ty, D d)
{
    Tensor t;
    t.type = ty;
    t.shape = std::move(d);
    return t;
}

static Tensor scalar(float v, D d = {})
{
    Tensor t = tensor(F32, std::move(d));

    t.data.resize(4);
    std::memcpy(t.data.data(), &v, 4);

    return t;
}

static float first(const Tensor &t)
{
    assert(t.data.size() >= 4);

    float v;
    std::memcpy(&v, t.data.data(), 4);
    return v;
}

static Node node(
    const char *name,
    V x,
    V y,
    D a = {},
    F f = {})
{
    Node n;

    n.op = name;
    n.x = std::move(x);
    n.y = std::move(y);
    n.a = std::move(a);
    n.f = std::move(f);

    return n;
}

static Caps mockCaps()
{
    Caps c;

    c.abi = BHG_ABI;
    c.workspaceBytes = 16U << 20;
    c.maxArgBytes = 65536;

    c.ioTypes =
        (1U << F16) |
        (1U << F32) |
        (1U << I8) |
        (1U << U8) |
        (1U << B1);

    for (U &v : c.types)
        v = c.ioTypes;

    c.hmxFp16 = true;
    c.hmxInt8 = true;

    return c;
}

static void testFusion()
{
    Mil m;

    m.tensors = {
        tensor(F32, {1,1,2,2}),  // 0 input
        scalar(2, {1,1,1,1}),    // 1 weight
        scalar(1, {1}),          // 2 conv bias
        scalar(3, {1,1,1,1}),    // 3 add bias
        scalar(2, {1}),          // 4 mean
        scalar(3, {1}),          // 5 variance
        scalar(4, {1}),          // 6 gamma
        scalar(-1, {1}),         // 7 beta
        tensor(F32, {1,1,2,2}),  // 8 conv
        tensor(F32, {1,1,2,2}),  // 9 add
        tensor(F32, {1,1,2,2})   // 10 BN
    };

    m.inputs = {0};
    m.outputs = {10};

    for (U id = 1; id <= 7; ++id)
        m.nodes.push_back(node("const", {}, {id}));

    m.nodes.push_back(node(
        "conv", {0,1,2}, {8},
        {1,1,1,1,1,0,0,0,0,0}));

    m.nodes.push_back(node("add", {8,3}, {9}));

    m.nodes.push_back(node(
        "batch_norm", {9,4,5,6,7}, {10},
        {}, {1.0f}));

    BaldurHtpGraph g;

    auto r = baldur_mil_check_support(m, mockCaps(), &g);

    assert(r.empty());

    assert(g.steps.size() == 3);
    assert(g.steps[0].code == PackNHWC);
    assert(g.steps[1].code == Conv);
    assert(g.steps[2].code == UnpackNCHW);

    auto &c = g.steps[1];

    assert(first(g.tensors[c.x[1]]) == 4.0f);
    assert(first(g.tensors[c.x[2]]) == 3.0f);

    // Original weights are preserved.
    assert(first(m.tensors[1]) == 2.0f);

    assert(g.wire.size() % 128 == 0);

    assert(g.wire[0] == 'B');
    assert(g.wire[1] == 'H');
    assert(g.wire[2] == 'G');
    assert(g.wire[3] == '1');

    std::puts("PASS fusion + serialization");
}

static void testTranspose()
{
    Mil m;

    m.tensors = {
        tensor(F16, {1,3,4,5}),
        tensor(F16, {1,4,5,3}),
        tensor(F16, {1,3,4,5})
    };

    m.inputs = {0};
    m.outputs = {2};

    m.nodes = {
        node("transpose", {0}, {1}, {0,2,3,1}),
        node("transpose", {1}, {2}, {0,3,1,2})
    };

    BaldurHtpGraph g;

    auto r = baldur_mil_check_support(m, mockCaps(), &g);

    assert(r.empty());
    assert(g.steps.empty());
    assert(g.inputs[0] == g.outputs[0]);

    std::puts("PASS inverse transpose elimination");
}

static void testReject()
{
    Mil m;

    m.tensors = {
        tensor(BF16, {1,3}),
        tensor(BF16, {1,3}),
        tensor(BF16, {1,3})
    };

    m.inputs = {0};
    m.outputs = {2};

    m.nodes = {
        node("gather", {0}, {1}),
        node("unknown_custom_op", {1}, {2})
    };

    BaldurHtpGraph g;

    auto r = baldur_mil_check_support(m, mockCaps(), &g);

    bool gather = false;
    bool custom = false;
    bool bf16 = false;

    for (const auto &e : r) {
        gather |= e.op == "gather";
        custom |= e.op == "unknown_custom_op";
        bf16 |= e.reason.find("bf16") != std::string::npos;
    }

    assert(gather && custom && bf16);
    assert(g.wire.empty());

    std::puts("PASS unsupported op/dtype report");
}

static void testLayout()
{
    Tensor a = tensor(F16, {1,65,4,4});

    a.cpad = 128;

    assert(baldur_mil_tensor_bytes(a) == 4096);

    Tensor b = tensor(I8, {1,129,4,4});

    b.cpad = 256;

    assert(baldur_mil_tensor_bytes(b) == 4096);

    std::puts("PASS physical layout sizes");
}

static void testMissingKernel()
{
    Mil m;

    m.tensors = {
        tensor(F16, {1,64}),
        tensor(F16, {1,64})
    };

    m.inputs = {0};
    m.outputs = {1};

    m.nodes = {
        node("relu", {0}, {1})
    };

    Caps c = mockCaps();
    c.types[Relu] = 0;

    BaldurHtpGraph g;
    auto r = baldur_mil_check_support(m, c, &g);

    assert(!r.empty());
    assert(r[0].op == "relu");
    assert(g.wire.empty());

    std::puts("PASS missing SKEL kernel");
}

static void testSDPA()
{
    Mil m;

    m.tensors = {
        tensor(F16, {1,2,8,16}),
        tensor(F16, {1,2,12,16}),
        tensor(F16, {1,2,12,32}),
        tensor(B1, {8,12}),
        tensor(F16, {1,2,8,32})
    };

    m.inputs = {0,1,2,3};
    m.outputs = {4};

    m.nodes = {
        node("scaled_dot_product_attention",
             {0,1,2,3}, {4})
    };

    BaldurHtpGraph g;

    auto r = baldur_mil_check_support(m, mockCaps(), &g);

    assert(r.empty());
    assert(g.steps.size() == 1);
    assert(g.steps[0].code == SDPA);
    assert(g.steps[0].f[0] == 0.25f);

    m.tensors[3].shape = {8,11};

    r = baldur_mil_check_support(m, mockCaps(), &g);

    assert(!r.empty());

    std::puts("PASS SDPA mask and dimensions");
}

int main()
{
    testFusion();
    testTranspose();
    testReject();
    testLayout();
    testMissingKernel();
    testSDPA();

    std::puts("BaldurMilLowering tests passed");
    return 0;
}
