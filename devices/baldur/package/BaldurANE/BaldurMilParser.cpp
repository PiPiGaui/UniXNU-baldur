#include "BaldurMilParser.h"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstring>
#include <fstream>
#include <iterator>
#include <limits>
#include <map>
#include <numeric>
#include <stdexcept>
#include <unordered_map>
#include <utility>

namespace baldur {
namespace {

using S = std::string;
using SV = std::string_view;
using L = uint64_t;

[[noreturn]] void fail(const S& s) {
    throw std::runtime_error(s);
}

void require(bool ok, const S& s) {
    if (!ok) fail(s);
}

template<class T>
T integer(SV s) {
    T v{};
    auto r = std::from_chars(s.data(), s.data() + s.size(), v);
    require(r.ec == std::errc{} && r.ptr == s.data() + s.size(),
            "invalid integer: " + S(s));
    return v;
}

float number(const S& s) {
    char* end = nullptr;
    float v = std::strtof(s.c_str(), &end);
    require(end != s.c_str() && end == s.c_str() + s.size()
            && std::isfinite(v), "invalid float: " + s);
    return v;
}

// IEEE 754 binary32 -> binary16, round-to-nearest-even.
uint16_t half(float f) {
    U u;
    std::memcpy(&u, &f, 4);
    U sign = (u >> 16) & 0x8000;
    U m = u & 0x7fffff;
    int e = int((u >> 23) & 255) - 127 + 15;

    if (e >= 31) fail("fp16 overflow");
    if (e < -10) return uint16_t(sign);

    if (e <= 0) {
        m |= 0x800000;
        unsigned shift = unsigned(14 - e);
        U q = m >> shift;
        U rem = m & ((U(1) << shift) - 1);
        U mid = U(1) << (shift - 1);
        q += rem > mid || (rem == mid && (q & 1));
        return uint16_t(sign | q);
    }

    U q = (U(e) << 10) | (m >> 13);
    U rem = m & 8191;
    q += rem > 4096 || (rem == 4096 && (q & 1));
    require(q < 0x7c00, "fp16 overflow");
    return uint16_t(sign | q);
}

float unhalf(uint16_t h) {
    int exp = (h >> 10) & 31;
    int frac = h & 1023;
    require(exp != 31, "non-finite fp16 attribute");
    float x = exp ? std::ldexp(float(1024 + frac), exp - 25)
                  : std::ldexp(float(frac), -24);
    return h & 0x8000 ? -x : x;
}

void put(B& b, L v, unsigned width) {
    for (unsigned i = 0; i < width; ++i)
        b.push_back(uint8_t(v >> (8 * i)));
}

L get(const B& b, L off, unsigned width) {
    require(width <= 8 && off <= b.size() &&
            width <= b.size() - off, "truncated binary data");
    L v = 0;
    for (unsigned i = 0; i < width; ++i)
        v |= L(b[size_t(off) + i]) << (8 * i);
    return v;
}

unsigned width(Type t) {
    switch (t) {
    case F16: case BF16: return 2;
    case F32: case I32: return 4;
    case F64: case I64: return 8;
    default: return 1;
    }
}

U blobType(Type t) {
    switch (t) {
    case F16:  return 1;
    case F32:  return 2;
    case U8:   return 3;
    case I8:   return 4;
    case BF16: return 5;
    case U4:   return 11;
    case I4:   return 12;
    case I32:  return 14;
    default:   return 0;
    }
}

struct Spec {
    Type type = F16;
    D shape;
    D strides;
    S spelling;
    bool dynamic = false;
    bool string = false;
    bool unknown = false;
    bool state = false;
};

L count(const Spec& s) {
    L n = 1;
    for (int d : s.shape) {
        require(d > 0 && n <= UINT32_MAX / U(d),
                "constant shape overflow");
        n *= U(d);
    }
    if (s.type != U4 && s.type != I4) {
        require(n <= UINT32_MAX / width(s.type),
                "constant byte count overflow");
    }
    return n;
}

L byteSize(const Spec& s) {
    L n = count(s);
    if (s.type == U4 || s.type == I4) return (n + 1) / 2;
    return n * width(s.type);
}

struct Weights {
    const B& bytes;
    bool allowMissing = false;
    std::map<L, L> entries;
    bool indexed = false;

    void index() {
        if (indexed) return;
        require(bytes.size() >= 64 && get(bytes, 4, 4) == 2,
                "invalid weight.bin v2 header");

        L n = get(bytes, 0, 4);
        require(n <= (bytes.size() - 64) / 64,
                "invalid weight.bin blob count");

        L p = 64;
        for (L i = 0; i < n; ++i) {
            require(p <= bytes.size() && bytes.size() - p >= 64,
                    "truncated blob metadata");
            require(get(bytes, p, 4) == 0xDEADBEEF,
                    "invalid blob metadata sentinel");

            L size = get(bytes, p + 8, 8);
            L data = get(bytes, p + 16, 8);

            require(data % 64 == 0 && data >= p + 64 &&
                    data <= bytes.size() &&
                    size <= bytes.size() - data,
                    "invalid blob payload range");

            entries.emplace(p, data);
            L end = data + size;
            require(end <= UINT64_MAX - 63, "blob offset overflow");
            p = (end + 63) & ~L(63);
        }
        indexed = true;
    }

    B read(L off, const Spec& s, bool* outPlaceholder = nullptr) {
        if (outPlaceholder) *outPlaceholder = false;
        L size = byteSize(s);
        if (allowMissing && bytes.empty()) {
            U dt = blobType(s.type);
            require(dt != 0, "unsupported blob dtype");
            if (outPlaceholder && size > 4096) {
                *outPlaceholder = true;
                return {};
            }
            return B(size_t(size), 0);
        }
        index();
        auto it = entries.find(off);
        require(it != entries.end(), "unknown blob metadata offset");

        U dt = blobType(s.type);
        require(dt && get(bytes, off + 4, 4) == dt,
                "blob dtype mismatch");

        require(get(bytes, off + 8, 8) == size,
                "blob byte size mismatch");

        size_t p = size_t(it->second);
        return B(bytes.begin() + p, bytes.begin() + p + size);
    }
};

struct Lexer {
    SV src;
    size_t pos = 0;
    S token;
    bool quoted = false;

    explicit Lexer(SV s) : src(s) { next(); }

    static bool punct(char c) {
        return SV("(){}[]<>,;=:").find(c) != SV::npos;
    }

    void next() {
        quoted = false;
        token.clear();

        while (pos < src.size()) {
            if (std::isspace(static_cast<unsigned char>(src[pos]))) {
                ++pos;
            } else if (src.substr(pos, 2) == "//" ||
                       src[pos] == '#') {
                while (pos < src.size() && src[pos] != '\n') ++pos;
            } else if (src.substr(pos, 2) == "/*") {
                auto end = src.find("*/", pos + 2);
                require(end != SV::npos, "unterminated comment");
                pos = end + 2;
            } else break;
        }

        if (pos == src.size()) return;

        if (src.substr(pos, 2) == "->") {
            token = "->";
            pos += 2;
            return;
        }

        char c = src[pos++];
        if (c == '"') {
            quoted = true;
            while (pos < src.size()) {
                c = src[pos++];
                if (c == '"') return;
                if (c == '\\') {
                    require(pos < src.size(), "truncated escape");
                    c = src[pos++];
                    if (c == 'n') c = '\n';
                    else if (c == 't') c = '\t';
                    else if (c == 'r') c = '\r';
                    else require(c == '"' || c == '\\',
                                 "unsupported string escape");
                }
                token += c;
            }
            fail("unterminated string");
        }

        token += c;
        if (punct(c)) return;

        while (pos < src.size()) {
            c = src[pos];
            if (std::isspace(static_cast<unsigned char>(c)) ||
                punct(c) || c == '"' ||
                src.substr(pos, 2) == "->" ||
                src.substr(pos, 2) == "//" ||
                src.substr(pos, 2) == "/*") break;
            token += c;
            ++pos;
        }
    }

    bool at(SV s) const {
        return !quoted && token == s;
    }

    bool eat(SV s) {
        if (!at(s)) return false;
        next();
        return true;
    }

    void expect(SV s) {
        if (!eat(s))
            fail("expected '" + S(s) + "', got '" + token + "'");
    }

    S take() {
        require(quoted || !token.empty(), "unexpected EOF");
        S s = token;
        next();
        return s;
    }

    S name() {
        require(!quoted && !token.empty() &&
                !punct(token.front()) && token != "->",
                "expected SSA identifier");
        return take();
    }
};

struct Value {
    enum Kind { Atom, String, List, Blob } kind = Atom;
    S text;
    std::vector<Value> items;
    L offset = 0;
    Spec spec;
    bool typed = false;
};

using Args = std::map<S, Value>;

struct Symbol {
    U id = Bad;
    Value value;
    bool literal = false;
    bool dynamic = false;
};

struct Unsupported {
    S reason;
};

[[noreturn]] void unsupported(const S& why) {
    throw Unsupported{why};
}

struct Parser {
    Lexer l;
    Weights w;
    Mil m;
    std::unordered_map<S, Symbol> symbols;
    bool dynamicInput = false;
    SV targetFunc;

    Parser(SV text, const B& b, bool allowMissingWeights = false,
           SV targetFn = {})
        : l(text), w{b, allowMissingWeights, {}, false}, targetFunc(targetFn) {}

    static void classifyScalarSpec(Spec& s) {
        static const std::map<S, Type> types = {
            {"fp16", F16}, {"fp32", F32}, {"float16", F16},
            {"float32", F32}, {"int8", I8}, {"uint8", U8},
            {"uint4", U4}, {"int4", I4},
            {"bool", B1}, {"int32", I32}, {"int64", I64},
            {"bf16", BF16}, {"fp64", F64}
        };
        auto it = types.find(s.spelling);
        if (it != types.end()) s.type = it->second;
        else if (s.spelling == "string" || s.spelling == "str")
            s.string = true;
        else s.unknown = true;
    }

    Spec spec() {
        if (l.eat("state")) {
            l.expect("<");
            Spec inner = spec();
            l.expect(">");
            inner.state = true;
            return inner;
        }
        Spec s;
        bool isBuf = l.eat("tensor_buffer");
        bool tensor = isBuf || l.eat("tensor");
        if (tensor) l.expect("<");
        s.spelling = l.name();
        classifyScalarSpec(s);

        auto parseDimList = [&](D& dst, bool trackDynamic) {
            l.expect("[");
            if (!l.eat("]")) {
                do {
                    S dim = l.name();
                    int d = 0;
                    auto r = std::from_chars(
                        dim.data(), dim.data() + dim.size(), d);
                    if (r.ec != std::errc{} ||
                        r.ptr != dim.data() + dim.size() || d <= 0) {
                        if (trackDynamic) s.dynamic = true;
                        d = -1;
                    }
                    dst.push_back(d);
                    require(dst.size() <= 64, "excessive rank");
                } while (l.eat(","));
                l.expect("]");
            }
        };

        if (isBuf) {
            while (l.eat(",")) {
                S k = l.name();
                l.expect("=");
                if (k == "shape") {
                    parseDimList(s.shape, true);
                } else if (k == "strides") {
                    parseDimList(s.strides, false);
                } else {
                    D ignored;
                    if (l.at("[")) parseDimList(ignored, false);
                    else (void)value(1);
                }
            }
            l.expect(">");
        } else if (tensor) {
            if (l.eat(",")) {
                parseDimList(s.shape, true);
            }
            l.expect(">");
        }
        return s;
    }

    Value value(unsigned depth = 0) {
        require(depth <= 64, "literal nesting too deep");
        Value v;

        if (l.quoted) {
            v.kind = Value::String;
            v.text = l.take();
            return v;
        }

        if (l.at("[") || l.at("(")) {
            S close = l.take() == "[" ? "]" : ")";
            v.kind = Value::List;
            if (!l.eat(close)) {
                do {
                    v.items.push_back(value(depth + 1));
                } while (l.eat(",") && !l.at(close));
                l.expect(close);
            }
            return v;
        }

        if (l.eat("BLOBFILE")) {
            l.expect("(");
            Args a = args(")", depth + 1);
            require(a.size() == 2 && a.count("path") &&
                    a.count("offset"), "invalid BLOBFILE fields");

            const auto& path = a.at("path");
            const auto& off = a.at("offset");

            auto isWeightBlobPath = [](const S& p) {
                if (p.empty() || p.find("..") != S::npos) return false;
                if (p.size() < 4 || p.compare(p.size() - 4, 4, ".bin") != 0) return false;
                return p.rfind("@model_path/", 0) == 0 ||
                       p.rfind("weights/", 0) == 0 ||
                       p.find('/') == S::npos;
            };
            require(path.kind == Value::String && isWeightBlobPath(path.text),
                    "unresolved BLOBFILE path");
            require(off.kind == Value::Atom, "invalid blob offset");
            v.kind = Value::Blob;
            v.offset = integer<L>(off.text);
            return v;
        }

        if (l.at("tensor") || l.at("tensor_buffer")) {
            Spec s = spec();
            l.expect("(");
            v = value(depth + 1);
            l.expect(")");
            v.spec = std::move(s);
            v.typed = true;
            return v;
        }

        if (l.at("dict") || l.at("tuple") || l.at("list")) {
            v.kind = Value::String;
            v.text = l.take();
            if (l.at("<")) skipBalanced("<", ">");
            if (l.at("(")) skipBalanced("(", ")");
            return v;
        }

        S t = l.name();
        if (l.eat("(")) {
            static const std::vector<S> wrappers = {
                "string", "str", "uint64", "int64", "int32",
                "int8", "uint8", "uint4", "int4", "fp32", "fp16", "bool", "float32"
            };
            require(std::find(wrappers.begin(), wrappers.end(), t)
                    != wrappers.end(), "unknown literal wrapper: " + t);
            v = value(depth + 1);
            l.expect(")");
            if (!v.typed && v.kind == Value::Atom) {
                Spec sp;
                sp.spelling = t;
                classifyScalarSpec(sp);
                if (!sp.unknown && !sp.string) {
                    v.spec = std::move(sp);
                    v.typed = true;
                }
            }
            return v;
        }

        v.text = std::move(t);
        return v;
    }

    Args args(SV close, unsigned depth = 0) {
        Args a;
        if (!l.eat(close)) {
            do {
                S k = l.name();
                l.expect("=");
                Value v = value(depth + 1);
                require(a.emplace(k, std::move(v)).second,
                        "duplicate argument: " + k);
            } while (l.eat(",") && !l.at(close));
            l.expect(close);
        }
        return a;
    }

    U tensor(const Spec& s, B b = {}, bool placeholder = false, LutData lut = {}) {
        require(m.tensors.size() < Bad, "too many tensors");
        U id = U(m.tensors.size());
        Tensor t;
        t.type = s.type;
        t.shape = s.shape;
        t.data = std::move(b);
        t.cpad = 0;
        t.strides = s.strides;
        t.lut = std::move(lut);
        t.placeholderConst = placeholder;
        m.tensors.push_back(std::move(t));
        return id;
    }

    void define(const S& name, Symbol sym) {
        require(symbols.emplace(name, std::move(sym)).second,
                "duplicate SSA definition: " + name);
    }

    static void flatten(const Value& v, std::vector<S>& dst) {
        if (v.kind == Value::List) {
            for (const auto& item : v.items) flatten(item, dst);
        } else {
            require(v.kind == Value::Atom, "expected numeric literal");
            dst.push_back(v.text);
        }
    }

    B data(const Spec& s, const Value& v, bool* outPlaceholder = nullptr) {
        if (outPlaceholder) *outPlaceholder = false;
        if (v.typed)
            require(v.spec.type == s.type && v.spec.shape == s.shape &&
                    !v.spec.unknown && !v.spec.string,
                    "constant declaration/value type mismatch");

        if (v.kind == Value::Blob) return w.read(v.offset, s, outPlaceholder);

        std::vector<S> vals;
        flatten(v, vals);
        require(vals.size() == count(s), "constant element count mismatch");

        B bytes;
        for (const auto& z : vals) {
            switch (s.type) {
            case F16:
                put(bytes, half(number(z)), 2);
                break;
            case F32: {
                float f = number(z);
                U u;
                std::memcpy(&u, &f, 4);
                put(bytes, u, 4);
                break;
            }
            case I32:
                put(bytes, U(integer<int32_t>(z)), 4);
                break;
            case I64:
                put(bytes, L(integer<int64_t>(z)), 8);
                break;
            case I8: {
                int x = integer<int>(z);
                require(x >= -128 && x <= 127, "int8 overflow");
                bytes.push_back(uint8_t(x));
                break;
            }
            case U8: {
                int x = integer<int>(z);
                require(x >= 0 && x <= 255, "uint8 overflow");
                bytes.push_back(uint8_t(x));
                break;
            }
            case B1:
                require(z == "true" || z == "false" ||
                        z == "0" || z == "1", "invalid bool");
                bytes.push_back(z == "true" || z == "1");
                break;
            default:
                unsupported("unsupported inline constant dtype");
            }
        }
        return bytes;
    }

    const Symbol& lookup(const S& name) const {
        auto it = symbols.find(name);
        require(it != symbols.end(), "undefined SSA: " + name);
        return it->second;
    }

    // Resolve scalar/vector constants, including binary-backed attributes.
    Value resolve(const Value& v) const {
        if (v.kind != Value::Atom) return v;

        auto it = symbols.find(v.text);
        if (it == symbols.end()) return v;
        const auto& s = it->second;

        if (!s.literal || s.dynamic)
            unsupported("dynamic attribute: " + v.text);
        if (s.id == Bad) return s.value;

        const auto& t = m.tensors.at(s.id);
        Value out;
        out.kind = Value::List;
        unsigned n = width(t.type);

        for (size_t i = 0; i < t.data.size(); i += n) {
            L u = get(t.data, i, n);
            Value item;
            switch (t.type) {
            case I32: item.text = std::to_string(int32_t(u)); break;
            case I64: item.text = std::to_string(int64_t(u)); break;
            case I8: item.text = std::to_string(int8_t(u)); break;
            case U8: case B1: item.text = std::to_string(u); break;
            case F16: case F32: {
                float f;
                if (t.type == F16) f = unhalf(uint16_t(u));
                else {
                    U bits = U(u);
                    std::memcpy(&f, &bits, 4);
                }
                require(std::isfinite(f), "non-finite attribute");
                char buf[64];
                std::snprintf(buf, sizeof(buf), "%.9g", double(f));
                item.text = buf;
                break;
            }
            default: unsupported("unsupported attribute dtype");
            }
            out.items.push_back(std::move(item));
        }
        if (t.shape.empty() && out.items.size() == 1)
            return out.items.front();
        return out;
    }

    void normalize(Node& n, Args a) {
        const S& op = n.op;

        auto has = [&](const S& k) { return a.count(k) != 0; };

        auto pop = [&](const S& k) {
            auto it = a.find(k);
            if (it == a.end()) unsupported("missing argument: " + k);
            Value v = std::move(it->second);
            a.erase(it);
            return v;
        };

        auto ref = [&](const Value& v) {
            if (v.typed && !v.spec.string && !v.spec.unknown && !v.spec.dynamic) {
                if (v.kind == Value::Blob && !blobType(v.spec.type))
                    unsupported("unsupported blob dtype");
                bool placeholder = false;
                B bytes = data(v.spec, v, &placeholder);
                U id = tensor(v.spec, std::move(bytes), placeholder);
                m.nodes.push_back({"const", {}, {id}, {}, {}, {}, -1});
                n.x.push_back(id);
                return;
            }
            if (v.kind != Value::Atom)
                unsupported("expected tensor SSA reference");
            const auto& s = lookup(v.text);
            if (s.id == Bad || s.dynamic)
                unsupported("dynamic or non-tensor input: " + v.text);
            n.x.push_back(s.id);
        };

        auto input = [&](const S& k) { ref(pop(k)); };
        auto optional = [&](const S& k) {
            if (has(k)) input(k);
        };

        auto scalar = [&](const S& k, const S& def) -> S {
            if (!has(k)) return def;
            Value v = resolve(pop(k));
            if (v.kind == Value::List && v.items.size() == 1) {
                Value item = v.items.front();
                v = std::move(item);
            }
            if (v.kind != Value::Atom && v.kind != Value::String)
                unsupported("non-scalar attribute: " + k);
            return v.text;
        };

        auto i = [&](const S& k, int def) {
            S z = scalar(k, std::to_string(def));
            if (z == "true") return 1;
            if (z == "false") return 0;
            try { return integer<int>(z); }
            catch (const std::runtime_error&) {
                unsupported("non-integer attribute: " + k);
            }
        };

        auto flag = [&](const S& k, int def) {
            int x = i(k, def);
            if (x != 0 && x != 1) unsupported("invalid flag: " + k);
            return x;
        };

        auto f = [&](const S& k, float def) {
            if (!has(k)) return def;
            try { return number(scalar(k, "")); }
            catch (const std::runtime_error&) {
                unsupported("non-float attribute: " + k);
            }
        };

        auto ints = [&](const S& k, D def) -> D {
            if (!has(k)) return def;
            Value v = resolve(pop(k));
            D result;
            auto add = [&](const Value& item) {
                Value x = resolve(item);
                if (x.kind != Value::Atom)
                    unsupported("non-integer vector: " + k);
                if (x.text == "true") result.push_back(1);
                else if (x.text == "false") result.push_back(0);
                else {
                    try { result.push_back(integer<int>(x.text)); }
                    catch (const std::runtime_error&) {
                        unsupported("dynamic vector: " + k);
                    }
                }
            };
            if (v.kind == Value::List)
                for (const auto& item : v.items) add(item);
            else add(v);
            return result;
        };

        auto append = [&](const D& d, size_t expected) {
            if (d.size() != expected)
                unsupported("attribute vector length mismatch");
            n.a.insert(n.a.end(), d.begin(), d.end());
        };

        auto ones = [&](int channels, bool one) {
            const Type type = m.tensors.at(n.x.front()).type;
            if (channels <= 0 || channels > (1 << 20) ||
                (type != F16 && type != F32))
                unsupported("invalid batch_norm defaults");

            Spec s;
            s.type = type;
            s.shape = {channels};
            B b;
            for (int j = 0; j < channels; ++j)
                put(b, one ? (type == F16 ? 0x3c00u : 0x3f800000u)
                           : 0u, width(type));

            U id = tensor(s, std::move(b));
            m.nodes.push_back({"const", {}, {id}, {}, {}, {}, -1});
            n.x.push_back(id);
        };

        if (op == "tensor_buffer_to_tensor" || op == "tensor_to_tensor_buffer") {
            input(has("input") ? "input" : "x");
            if (has("interleave_factors")) (void)pop("interleave_factors");
            if (has("strides")) (void)pop("strides");
            n.a = m.tensors.at(n.y.front()).shape;
        } else if (op == "expand_dims" || op == "squeeze" || op == "identity") {
            input("x");
            if (op != "identity" && has("axes")) (void)ints("axes", {});
            n.a = m.tensors.at(n.y.front()).shape;
        } else if (op == "scaled_dot_product_attention") {
            input("query");
            input("key");
            input("value");
            optional("attn_mask");
        } else if (op == "concat") {
            auto v = pop("values");
            if (v.kind != Value::List || v.items.empty())
                unsupported("concat requires tensor list");
            for (const auto& item : v.items) ref(item);
            if (!has("axis")) unsupported("missing concat axis");
            n.a = {i("axis", 0)};
            if (flag("interleave", 0))
                unsupported("interleaved concat");
        } else {
            static const std::vector<S> supported = {
                "conv", "conv_transpose", "linear", "matmul",
                "batch_norm", "layer_norm", "rms_norm",
                "avg_pool", "max_pool", "reduce_mean", "reduce_sum", "reduce_max",
                "add", "sub", "mul", "real_div", "pow",
                "relu", "relu6", "leaky_relu", "clip",
                "sigmoid", "tanh", "silu", "gelu", "softmax",
                "rsqrt", "exp", "reshape", "transpose", "split",
                "slice_by_index", "slice_by_size", "pad", "tile",
                "upsample_nearest_neighbor", "upsample_bilinear",
                "cast", "quantize", "dequantize"
            };

            if (std::find(supported.begin(), supported.end(), op)
                    == supported.end())
                unsupported("unknown MIL operator: " + op);

            input((op == "quantize" || op == "dequantize")
                  && has("input") ? "input" : "x");

            D shape = m.tensors.at(n.x.front()).shape;
            size_t rank = shape.size();

            if (op == "conv" || op == "conv_transpose" ||
                op == "avg_pool" || op == "max_pool") {

                bool pool = op == "avg_pool" || op == "max_pool";
                if (rank != 4) unsupported("expected rank-4 spatial op");

                if (pool) {
                    append(ints("kernel_sizes", {}), 2);
                } else {
                    input("weight");
                    optional("bias");
                    n.a.push_back(i("groups", 1));
                }

                append(ints("strides", {1, 1}), 2);
                if (!pool) append(ints("dilations", {1, 1}), 2);

                S mode = scalar("pad_type", "valid");
                int p = mode == "valid" ? 0 :
                        mode == "same" || mode == "same_upper" ? 1 :
                        mode == "custom" ? 2 :
                        mode == "same_lower" ? 3 : -1;

                if (p < 0) unsupported("unknown pad_type");
                n.a.push_back(p);

                D pad = ints("pad", {0, 0, 0, 0});
                if (p != 2 && std::any_of(pad.begin(), pad.end(),
                                         [](int x) { return x != 0; }))
                    unsupported("explicit pad conflicts with mode");
                append(pad, 4);

                if (pool) {
                    if (flag("ceil_mode", 0))
                        unsupported("ceil-mode pooling");
                    n.a.push_back(op == "avg_pool"
                        ? flag("exclude_padding_from_average", 0) : 0);
                } else if (op == "conv_transpose") {
                    append(ints("output_padding", {0, 0}), 2);
                }
            } else if (op == "linear") {
                input("weight");
                optional("bias");
            } else if (op == "matmul") {
                input("y");
                n.a = {flag("transpose_x", 0), flag("transpose_y", 0)};
            } else if (op == "add" || op == "sub" || op == "mul" ||
                       op == "real_div" || op == "pow") {
                input("y");
            } else if (op == "batch_norm") {
                if (rank != 4) unsupported("batch_norm rank");
                input("mean");
                input("variance");
                if (has("gamma")) input("gamma");
                else ones(shape[1], true);
                if (has("beta")) input("beta");
                else ones(shape[1], false);
                n.f = {f("epsilon", 1e-5f)};
            } else if (op == "layer_norm" || op == "rms_norm") {
                if (has("beta") && !has("gamma"))
                    unsupported("beta without gamma");
                optional("gamma");
                if (op == "layer_norm") optional("beta");
                D axes(rank);
                std::iota(axes.begin(), axes.end(), 0);
                n.a = ints("axes", axes);
                n.f = {f("epsilon", 1e-5f)};
            } else if (op == "reduce_mean" || op == "reduce_sum" || op == "reduce_max") {
                D axes(rank);
                std::iota(axes.begin(), axes.end(), 0);
                axes = ints("axes", axes);
                n.a = {flag("keep_dims", 0)};
                n.a.insert(n.a.end(), axes.begin(), axes.end());
            } else if (op == "softmax") {
                n.a = {i("axis", -1)};
            } else if (op == "gelu") {
                S mode = scalar("mode", "EXACT");
                if (mode == "EXACT" || mode == "exact") n.a = {0};
                else if (mode == "TANH_APPROXIMATION" ||
                         mode == "tanh") n.a = {1};
                else if (mode == "SIGMOID_APPROXIMATION" ||
                         mode == "sigmoid") n.a = {2};
                else unsupported("unknown GELU mode");
            } else if (op == "leaky_relu") {
                if (!has("alpha")) unsupported("missing alpha");
                n.f = {f("alpha", 0)};
            } else if (op == "clip") {
                if (!has("alpha") || !has("beta"))
                    unsupported("missing clip bounds");
                n.f = {f("alpha", 0), f("beta", 0)};
            } else if (op == "rsqrt") {
                n.f = {f("epsilon", 1e-12f)};
            } else if (op == "reshape") {
                D target = ints("shape", {});
                if (!rank || target.empty())
                    unsupported("unresolved reshape");

                D result = m.tensors.at(n.y.front()).shape;
                if (target.size() != result.size())
                    unsupported("reshape rank mismatch");

                int inferred = 0;
                for (size_t j = 0; j < target.size(); ++j) {
                    int d = target[j];
                    if (d == -1) {
                        if (++inferred > 1)
                            unsupported("multiple inferred dimensions");
                    } else {
                        if (d == 0 && j < shape.size()) d = shape[j];
                        if (d != result[j])
                            unsupported("reshape dimension mismatch");
                    }
                }
                n.a = std::move(result);
            } else if (op == "transpose") {
                append(ints("perm", {}), rank);
            } else if (op == "split") {
                if (!has("axis")) unsupported("missing split axis");
                int axis = i("axis", 0);
                int ax = axis < 0 ? axis + int(rank) : axis;
                if (ax < 0 || size_t(ax) >= rank)
                    unsupported("bad split axis");
                n.a = {axis};

                if (has("split_sizes")) {
                    append(ints("split_sizes", {}), n.y.size());
                } else {
                    int parts = i("num_splits", 0);
                    if (parts <= 0 || size_t(parts) != n.y.size() ||
                        shape[ax] % parts)
                        unsupported("unequal or dynamic split");
                    n.a.insert(n.a.end(), size_t(parts), shape[ax]/parts);
                }
            } else if (op == "slice_by_index" ||
                       op == "slice_by_size") {
                D begin = ints("begin", {});
                if (begin.size() != rank)
                    unsupported("attribute vector length mismatch");
                if (op == "slice_by_size") {
                    append(begin, rank);
                    append(ints("size", {}), rank);
                } else {
                    D end = ints("end", {});
                    if (end.size() != rank)
                        unsupported("attribute vector length mismatch");
                    D stride = ints("stride", D(rank, 1));
                    if (stride.size() != rank)
                        unsupported("attribute vector length mismatch");
                    for (int x : stride)
                        if (x <= 0) unsupported("nonpositive slice stride");

                    D bmask = ints("begin_mask", D(rank, 0));
                    D emask = ints("end_mask", D(rank, 0));
                    D smask = ints("squeeze_mask", D(rank, 0));
                    if (bmask.size() != rank || emask.size() != rank || smask.size() != rank)
                        unsupported("attribute vector length mismatch");

                    bool anySqueeze = false;
                    for (size_t j = 0; j < rank; ++j) {
                        if (smask[j]) {
                            anySqueeze = true;
                            if (bmask[j]) begin[j] = 0;
                            end[j] = begin[j] + 1;
                            stride[j] = 1;
                        } else {
                            if (bmask[j]) begin[j] = 0;
                            if (emask[j]) end[j] = shape[j];
                        }
                    }
                    append(begin, rank);
                    append(end, rank);
                    append(stride, rank);
                    if (anySqueeze) append(smask, rank);
                }
            } else if (op == "tile") {
                append(ints("reps", {}), rank);
            } else if (op == "pad") {
                if (scalar("mode", "constant") != "constant")
                    unsupported("nonconstant pad");

                D pad = ints("pad", {});
                if (pad.empty() || pad.size() > rank * 2 ||
                    pad.size() % 2)
                    unsupported("invalid padding rank");
                n.a.assign(rank * 2 - pad.size(), 0);
                n.a.insert(n.a.end(), pad.begin(), pad.end());
                n.f = {f("constant_val", 0)};
            } else if (op == "upsample_nearest_neighbor" ||
                       op == "upsample_bilinear") {
                n.f = {f("scale_factor_height", 1),
                       f("scale_factor_width", 1)};
                if (op == "upsample_bilinear") {
                    int align = flag("align_corners", 1);
                    n.a = {align, flag("half_pixel_centers", !align)};
                }
            } else if (op == "quantize" || op == "dequantize") {
                input("scale");
                optional("zero_point");
                if (has("axis")) n.a = {i("axis", 0)};
            }

            if (op == "cast" || op == "quantize" ||
                op == "dequantize") {
                S key = op == "cast" ? "dtype" : "output_dtype";
                if (has(key)) {
                    S dt = scalar(key, "");
                    Type out = m.tensors.at(n.y.front()).type;
                    bool ok = (dt == "fp16" && out == F16) ||
                              (dt == "fp32" && out == F32) ||
                              (dt == "int8" && out == I8) ||
                              (dt == "uint8" && out == U8);
                    if (!ok) unsupported("output dtype mismatch");
                }
            }
        }

        if (!a.empty())
            unsupported("unrepresented attribute: " + a.begin()->first);
    }

    void statement() {
        std::vector<std::pair<Spec, S>> outs;
        Node n;
        bool voidStmt = false;

        if (!l.at("(") && !l.at("tensor") && !l.at("tensor_buffer") && !l.at("state")) {
            S first = l.name();
            if (l.at("(") || l.at("<")) {
                voidStmt = true;
                n.op = std::move(first);
            } else {
                Spec s;
                s.spelling = std::move(first);
                classifyScalarSpec(s);
                S name = l.name();
                outs.emplace_back(std::move(s), std::move(name));
            }
        } else {
            bool tuple = l.eat("(");
            do {
                Spec s = spec();
                S name = l.name();
                outs.emplace_back(std::move(s), std::move(name));
            } while (l.eat(","));
            if (tuple) l.expect(")");
        }

        if (!voidStmt) {
            l.expect("=");
            n.op = l.name();
        }
        if (l.eat("<")) {
            S opset = l.name();
            require(opset.rfind("ios", 0) == 0 ||
                    opset.rfind("macos", 0) == 0 ||
                    opset.rfind("coreml", 0) == 0,
                    "unknown op opset: " + opset);
            l.expect(">");
        }
        l.expect("(");
        Args a = args(")");

        if (l.eat("[")) {
            Args attrs = args("]");
            attrs.erase("name");
            attrs.erase("groupId");
            auto mid = attrs.find("milId");
            if (mid != attrs.end()) {
                if (mid->second.kind == Value::Atom) {
                    n.milId = integer<int64_t>(mid->second.text);
                }
                attrs.erase(mid);
            }
            for (auto& p : attrs)
                require(a.emplace(p.first, std::move(p.second)).second,
                        "duplicate operation attribute: " + p.first);
        }
        l.expect(";");

        if (voidStmt) {
            n.unsupported = "side-effect operator: " + n.op;
            m.nodes.push_back(std::move(n));
            return;
        }

        if (n.op == "const") {
            require(outs.size() == 1 && a.count("val"),
                    "invalid const statement");

            const auto& s = outs.front().first;
            const auto& name = outs.front().second;
            const auto& v = a.at("val");

            if (s.string) {
                require(v.kind == Value::String && a.size() == 1,
                        "invalid string constant");
                define(name, {Bad, v, true, false});
                return;
            }

            B bytes;
            bool placeholder = false;
            try {
                if (s.dynamic || s.unknown)
                    unsupported("dynamic or unsupported constant type");
                if (a.size() != 1)
                    unsupported("unrepresented const attribute");
                if (v.kind == Value::Blob && !blobType(s.type))
                    unsupported("unsupported blob dtype");
                bytes = data(s, v, &placeholder);
            } catch (const Unsupported& e) {
                n.unsupported = e.reason;
            }

            U id = tensor(s, std::move(bytes), placeholder);
            n.y = {id};
            define(name, {id, {}, true, !n.unsupported.empty()});
            m.nodes.push_back(std::move(n));
            return;
        }

        if (n.op == "constexpr_lut_to_dense") {
            require(outs.size() == 1, "invalid constexpr_lut_to_dense");
            const auto& outSpec = outs.front().first;
            const auto& outName = outs.front().second;
            LutData ld;
            bool placeholder = false;
            try {
                if (outSpec.dynamic || outSpec.unknown || outSpec.string ||
                    (outSpec.type != F16 && outSpec.type != F32))
                    unsupported("unsupported lut output type");
                if (!a.count("indices") || !a.count("lut"))
                    unsupported("missing constexpr_lut_to_dense arguments");

                auto extractBlob = [&](const Value& val, Spec& spOut, B& bytesOut, bool& phOut) {
                    if (val.typed) {
                        spOut = val.spec;
                        bytesOut = data(val.spec, val, &phOut);
                        return;
                    }
                    if (val.kind == Value::Atom) {
                        const auto& sym = lookup(val.text);
                        if (sym.id == Bad || sym.dynamic)
                            unsupported("dynamic constexpr_lut_to_dense input");
                        const auto& srcT = m.tensors.at(sym.id);
                        spOut.type = srcT.type;
                        spOut.shape = srcT.shape;
                        bytesOut = srcT.data;
                        phOut = srcT.placeholderConst;
                        return;
                    }
                    unsupported("expected typed constant for constexpr_lut_to_dense");
                };

                Spec idxSpec, lutSpec;
                bool idxPh = false, lutPh = false;
                extractBlob(a.at("indices"), idxSpec, ld.indices, idxPh);
                extractBlob(a.at("lut"), lutSpec, ld.lut, lutPh);

                if (idxSpec.type != U4 && idxSpec.type != U8)
                    unsupported("unsupported lut index dtype");
                if (idxSpec.shape != outSpec.shape)
                    unsupported("lut indices shape mismatch");
                if (lutSpec.type != outSpec.type)
                    unsupported("lut table dtype mismatch");
                if (lutSpec.shape.size() < 2)
                    unsupported("invalid lut table rank");

                ld.indexType = idxSpec.type;
                ld.lutShape = lutSpec.shape;
                placeholder = idxPh || lutPh;
                if (placeholder) {
                    ld = {};
                }
            } catch (const Unsupported& e) {
                n.unsupported = e.reason;
                ld = {};
                placeholder = false;
            }
            U id = tensor(outSpec, {}, placeholder, std::move(ld));
            n.op = "const";
            n.y = {id};
            define(outName, {id, {}, true, !n.unsupported.empty()});
            m.nodes.push_back(std::move(n));
            return;
        }

        for (const auto& p : outs) {
            n.y.push_back(tensor(p.first));
            if (p.first.dynamic || p.first.unknown || p.first.string)
                n.unsupported = "dynamic or unsupported output: " + p.second;
        }

        try {
            if (n.op != "split" && outs.size() != 1)
                unsupported("unsupported multi-output operation");
            normalize(n, std::move(a));
        } catch (const Unsupported& e) {
            if (n.unsupported.empty()) n.unsupported = e.reason;
        }

        for (size_t j = 0; j < outs.size(); ++j) {
            const auto& s = outs[j].first;
            define(outs[j].second,
                   {n.y[j], {}, false, s.dynamic || s.unknown || s.string});
        }

        m.nodes.push_back(std::move(n));
    }

    void skipBalanced(SV open, SV close) {
        l.expect(open);
        int depth = 1;
        while (depth) {
            if (l.eat(open)) ++depth;
            else if (l.eat(close)) --depth;
            else l.take();
            require(depth <= 128, "nesting too deep");
        }
    }

    void finishInputs() {
        if (!dynamicInput) return;
        if (m.nodes.empty())
            m.nodes.push_back({"$input", {}, {}, {}, {}, "dynamic graph input"});
        else if (m.nodes.front().unsupported.empty())
            m.nodes.front().unsupported = "dynamic graph input";
    }

    Mil run(std::vector<Mil> *program = nullptr) {
        l.expect("program");
        l.expect("(");
        S ver = l.take();
        require(ver == "1.0" || ver == "1.1" || ver == "1.2" ||
                ver == "1.3" || ver == "1.4",
                "unsupported MIL program version: " + ver);
        l.expect(")");

        // Program-level build metadata.
        if (l.at("[")) skipBalanced("[", "]");

        l.expect("{");
        bool parsedOne = false;
        while (l.eat("func")) {
            S fnName = l.name();
            if (l.eat("<")) {
                S target = l.name();
                require(target.rfind("ios", 0) == 0 ||
                        target.rfind("macos", 0) == 0,
                        "unknown function target");
                l.expect(">");
            }

            bool wantThis = program || (!parsedOne && (targetFunc.empty() || fnName == targetFunc));
            if (!wantThis) {
                skipBalanced("(", ")");
                if (l.at("[")) skipBalanced("[", "]");
                skipBalanced("{", "}");
                l.expect("->");
                skipBalanced("(", ")");
                l.expect(";");
                continue;
            }

            if (program) {
                for (const auto& prior : *program)
                    require(prior.funcName != fnName, "duplicate MIL function: " + fnName);
                symbols.clear();
                dynamicInput = false;
                m = {};
            }
            m.funcName = std::move(fnName);
            l.expect("(");
            if (!l.eat(")")) {
                do {
                    Spec s = spec();
                    S name = l.name();
                    bool dynamic = !s.state && (s.dynamic || s.unknown || s.string);
                    dynamicInput |= dynamic;
                    U id = tensor(s);
                    define(name, {id, {}, false, dynamic});
                    m.inputs.push_back(id);
                    m.inputNames.push_back(name);
                } while (l.eat(","));
                l.expect(")");
            }
            if (l.at("[")) skipBalanced("[", "]");

            l.expect("{");
            while (!l.eat("}")) statement();

            l.expect("->");
            l.expect("(");
            do {
                S outName = l.name();
                const auto& s = lookup(outName);
                require(s.id != Bad, "non-tensor graph output");
                m.outputs.push_back(s.id);
                m.outputNames.push_back(std::move(outName));
            } while (l.eat(","));

            l.expect(")");
            l.expect(";");
            finishInputs();
            if (program) program->push_back(std::move(m));
            parsedOne = true;
        }
        require(parsedOne, targetFunc.empty() ? "missing MIL function" : "target MIL function not found: " + S(targetFunc));
        l.expect("}");
        require(l.token.empty() && !l.quoted, "trailing MIL content");

        return std::move(m);
    }
};

} // namespace

bool parseMil(std::string_view text, const B& weights,
              Mil& out, std::string& error,
              bool allowMissingWeights,
              std::string_view targetFunc) {
    out = {};
    error.clear();
    try {
        Parser p(text, weights, allowMissingWeights, targetFunc);
        try {
            out = p.run();
            return true;
        } catch (const std::exception& e) {
            size_t lo = p.l.pos > 80 ? p.l.pos - 80 : 0;
            size_t hi = std::min(text.size(), p.l.pos + 80);
            error = std::string(e.what()) + " near: `" + std::string(text.substr(lo, hi - lo)) + "`";
            out = {};
            return false;
        }
    } catch (const Unsupported& e) {
        error = e.reason;
    } catch (const std::exception& e) {
        error = e.what();
    } catch (...) {
        error = "MIL parser failure";
    }

    out = {};
    return false;
}

bool parseMilProgram(std::string_view text, const B& weights,
                     std::vector<Mil>& functions, std::string& error,
                     bool allowMissingWeights) {
    functions.clear();
    error.clear();
    try {
        Parser p(text, weights, allowMissingWeights);
        p.run(&functions);
        return true;
    } catch (const Unsupported& e) {
        error = e.reason;
    } catch (const std::exception& e) {
        error = e.what();
    }
    functions.clear();
    return false;
}

bool parseMilFiles(const std::string& modelPath,
                   const std::string& weightPath,
                   Mil& out, std::string& error) {
    out = {};
    error.clear();

    try {
        std::ifstream model(modelPath, std::ios::binary);
        require(bool(model), "cannot open " + modelPath);

        S text((std::istreambuf_iterator<char>(model)),
               std::istreambuf_iterator<char>());
        require(!model.bad(), "cannot read model.mil");

        B weights;
        if (!weightPath.empty()) {
            std::ifstream file(weightPath, std::ios::binary);
            require(bool(file), "cannot open " + weightPath);
            weights.assign(std::istreambuf_iterator<char>(file),
                           std::istreambuf_iterator<char>());
            require(!file.bad(), "cannot read weight.bin");
        }

        return parseMil(text, weights, out, error);
    } catch (const std::exception& e) {
        error = e.what();
        return false;
    }
}

} // namespace baldur
