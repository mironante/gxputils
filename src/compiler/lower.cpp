#include "lower.hpp"
#include "gxp/gxp_writer.hpp"
#include "usse/usse.hpp"
#include <spirv_cross/spirv_cross.hpp>
#include <spirv/unified1/GLSL.std.450.h>

#include <algorithm>
#include <array>
#include <deque>
#include <map>
#include <set>
#include <stdexcept>
#include <tuple>

namespace gxpu {
namespace {
using namespace vsc;
using namespace vsc::usse;
using namespace spv;
using Bank = RegisterBank;
using Id = uint32_t;
using Lanes = std::vector<Id>;

void require(bool ok, const char *why) {
    if (!ok) throw std::runtime_error(why);
}

// SPIR-V components remain in column order until mapped to individual USSE lanes.
struct Value {
    unsigned rows = 1;
    Lanes lanes;

    unsigned columns() const { return unsigned(lanes.size()) / rows; }
    Id at(unsigned c, unsigned r) const { return lanes.at(c * rows + r); }
    Value extract(unsigned i) const {
        unsigned n = columns() > 1 ? rows : 1;
        require(i < lanes.size() / n, "composite index out of range");
        auto start = lanes.begin() + i * n;
        return {n, Lanes(start, start + n)};
    }
};

struct Slot {
    Bank bank;
    unsigned word;
    RegisterRef pair() const { return {bank, uint8_t(word / 2)}; }
    uint8_t lane() const { return word % 2; }
    uint8_t mask() const { return 1u << lane(); }
};

enum class Math { Input, Literal, Transform, Add, Sub, Mul, Min, Max, Rcp, Rsqrt, Log, Exp };
struct Node {
    Math op;
    Id a, b;
    Slot slot{};
    unsigned uses = 0;
    Id fused = 0;
    bool uniform = false;
};

struct Graph {
    std::vector<Node> nodes{{Math::Input, 0, 0}}; // zero denotes no operand
    std::map<std::tuple<Math, Id, Id>, Id> cache;

    Id make(Math op, Id a, Id b = 0) {
        auto item = cache.emplace(std::make_tuple(op, a, b), Id(nodes.size()));
        if (item.second) {
            require(nodes.size() < 65536, "expression limit exceeded");
            nodes.push_back({op, a, b});
        }
        return item.first->second;
    }

    Value input(unsigned rows, unsigned cols = 1) {
        Value v{rows, {}};
        for (unsigned i = 0; i < rows * cols; ++i)
            v.lanes.push_back(make(Math::Input, Id(nodes.size())));
        return v;
    }

    Id mul(Id a, Id b) { return make(Math::Mul, a, b); }
    Id sum(const Lanes &a, const Lanes &b) {
        require(a.size() == b.size(), "dot dimensions");
        Id result = 0;
        for (unsigned i = 0; i < a.size(); ++i) {
            Id term;
            // Fast math permits dropping zero-weight columns, including
            // unused cofactors of an inverse times a basis vector.
            if (optimizeVertex && (nodes[a[i]].op == Math::Literal || nodes[b[i]].op == Math::Literal)) {
                Id weight = nodes[a[i]].op == Math::Literal ? a[i] : b[i];
                if (nodes[weight].a == 0) continue;
                term = nodes[weight].a == 0x3f800000 ? (weight == a[i] ? b[i] : a[i]) : mul(a[i], b[i]);
            } else term = mul(a[i], b[i]);
            result = result ? make(Math::Add, result, term) : term;
        }
        return result ? result : make(Math::Literal, 0);
    }

    Id determinant(const Value &m) {
        require(m.rows == m.columns(), "non-square determinant");
        if (m.rows == 1) return m.at(0, 0);
        Id result = 0;
        // Expanding a 4x4 down its last column shares the minors used
        // by the translation column of an inverse. Start at the positive
        // diagonal term, then alternate signs in reverse row order.
        unsigned column = optimizeVertex && m.rows == 4 ? 3 : 0;
        for (unsigned i = 0; i < m.rows; ++i) {
            unsigned row = column ? column - i : i;
            Value minor{m.rows - 1, {}};
            for (unsigned c = 0; c < m.rows; ++c) {
                if (c == column) continue;
                for (unsigned r = 0; r < m.rows; ++r)
                    if (r != row) minor.lanes.push_back(m.at(c, r));
            }
            Id term = mul(m.at(column, row), determinant(minor));
            result = i ? make(i % 2 ? Math::Sub : Math::Add, result, term) : term;
        }
        return result;
    }

    // Retain column-major group boundaries for USSE repeat addressing.
    struct Transform {
        Lanes vector, matrix;
        Id first;
        unsigned width;
        bool appendOne;
        bool live = false;
        unsigned transposed = 0;
    };
    std::vector<Transform> transforms;
    bool optimizeVertex = false;

    bool contiguous(const Lanes &v, unsigned count) const {
        const Node &first = nodes[v.front()];
        if (first.op == Math::Transform) {
            if (transforms[first.a].first != v.front()) return false;
            for (unsigned j = 0; j < count; ++j)
                if (v[j] != v.front() + j || nodes[v[j]].op != Math::Transform ||
                    nodes[v[j]].a != first.a) return false;
            return true;
        }
        if (first.op != Math::Input || first.slot.lane()) return false;
        for (unsigned j = 0; j < count; ++j) {
            const Node &n = nodes[v[j]];
            if (n.op != Math::Input || first.slot.bank != n.slot.bank ||
                n.slot.word != first.slot.word + j) return false;
        }
        return true;
    }

    Lanes transform(Op op, const Value &a, const Value &b) {
        // A float3x3 extracted from a float4x4 retains the four-word stride.
        if (op == OpVectorTimesMatrix && a.rows == 3 && b.rows == 3 && b.columns() == 3 &&
            contiguous(a.lanes, 3)) {
            Slot first = nodes[b.lanes.front()].slot;
            if (first.bank != Bank::SecondaryAttribute || first.lane()) return {};
            for (unsigned j = 0; j < 9; ++j) {
                const Node &n = nodes[b.lanes[j]];
                if (n.op != Math::Input || n.slot.bank != first.bank ||
                    n.slot.word != first.word + j + j / 3) return {};
            }
            Id index = Id(transforms.size());
            transforms.push_back({a.lanes, b.lanes, Id(nodes.size()), 3, false});
            return {make(Math::Transform, index, 0), make(Math::Transform, index, 1),
                    make(Math::Transform, index, 2)};
        }
        if (b.rows != 4 || b.columns() != 4 || !contiguous(b.lanes, 16)) return {};
        bool matrix = op == OpMatrixTimesMatrix;
        if (!matrix && op != OpVectorTimesMatrix) return {};
        if (a.rows != 4 || a.columns() != (matrix ? 4u : 1u)) return {};
        if (matrix && (nodes[a.lanes[0]].op != Math::Input ||
                       nodes[a.lanes[0]].slot.bank != Bank::SecondaryAttribute)) return {};
        const Node &w = nodes[a.lanes[3]];
        bool expand = !matrix && w.op == Math::Literal && (w.a == 0 || w.a == 0x3f800000);
        unsigned count = matrix ? 16 : 4;
        if (!contiguous(a.lanes, expand ? 3 : count)) return {};
        Id index = Id(transforms.size());
        Transform t{a.lanes, b.lanes, Id(nodes.size()), expand && !w.a ? 3u : 4u, expand && w.a != 0};
        if (expand) t.vector.pop_back();
        transforms.push_back(std::move(t));
        Lanes result;
        for (unsigned j = 0; j < count; ++j)
            result.push_back(make(Math::Transform, index, j));
        return result;
    }

    Lanes product(Op op, const Value &a, const Value &b) {
        if (optimizeVertex) {
            auto result = transform(op, a, b);
            if (!result.empty()) return result;
        }
        Lanes result;
        bool row = op == OpVectorTimesMatrix;
        unsigned inner = row ? a.rows : a.columns();
        require(inner == b.rows, "matrix dimensions");
        for (unsigned c = 0; c < b.columns(); ++c) {
            for (unsigned r = 0; r < (row ? 1 : a.rows); ++r) {
                Lanes left, right;
                for (unsigned k = 0; k < inner; ++k) {
                    left.push_back(row ? a.at(0, k) : a.at(k, r));
                    right.push_back(b.at(c, k));
                }
                result.push_back(sum(left, right));
            }
        }
        return result;
    }
};

struct Semantic {
    uint8_t kind, index;
    bool operator<(Semantic s) const {
        // Position precedes colors and texture coordinates in the output bank.
        return std::make_pair(kind == 11 ? 0 : kind, index) <
               std::make_pair(s.kind == 11 ? 0 : s.kind, s.index);
    }
};

struct Lowering : Graph {
    bool fragment;
    spirv_cross::Compiler cross;
    gxp::ProgramImage image;
    std::array<uint8_t, 40 + 8 * 16> iface{};
    std::array<uint16_t, 16> queries{};
    std::vector<gxp::ParameterDesc> params;
    std::deque<std::string> names;
    std::vector<gxp::LiteralDesc> literals;
    std::vector<gxp::ParameterContainerDesc> containers;
    std::vector<uint64_t> code;
    std::map<Id, Value> values, stored;
    std::map<Id, unsigned> integers, samplers, coords;
    std::map<unsigned, Value> uniforms;
    std::map<std::pair<unsigned, unsigned>, Value> samples;
    std::map<Semantic, Id> inputs, outputs;
    Id block = 0, glsl = 0;
    Lanes roots;

    Lowering(bool frag, const std::vector<Id> &words) : fragment(frag), cross(words) {}

    Semantic semantic(Id id) {
        auto s = cross.get_decoration_string(id, DecorationUserSemantic);
        uint8_t i = 0;
        if (!s.empty() && s.back() >= '0' && s.back() <= '9') {
            i = s.back() - '0';
            s.pop_back();
        }
        if (s == "POSITION" && !i) return {11, 0};
        if (s == "NORMAL") return {9, i};
        if (s == "COLOR" && i < 2) return {6, i};
        if (s == "TEXCOORD") return {14, i};
        throw std::runtime_error("unsupported semantic " + s);
    }

    const spirv_cross::SPIRType &shape(Id id) {
        const auto &t = cross.get_type(id);
        require(t.basetype == spirv_cross::SPIRType::Float && t.width == 32 && t.array.empty()
                && t.vecsize <= 4 && t.columns <= 4, "expected F32 scalar, vector or matrix");
        return t;
    }

    void assign(const Value &v, Bank bank, unsigned base) {
        require(base + v.lanes.size() <= 120, "register bank exhausted");
        for (Id id : v.lanes) nodes.at(id).slot = {bank, base++};
    }

    const char *name(std::string text) {
        require(!text.empty(), "missing parameter name");
        names.push_back(std::move(text));
        return names.back().c_str();
    }

    void resources() {
        auto res = cross.get_shader_resources();
        unsigned attr = 0;
        for (const auto &r : res.stage_inputs) {
            auto s = semantic(r.id);
            const auto &t = shape(r.type_id);
            require(t.columns == 1 && inputs.emplace(s, r.id).second, "invalid stage input");
            Value v = input(t.vecsize);
            values.emplace(r.id, v);
            if (fragment) {
                require(s.kind == 6 || s.kind == 14, "unsupported iterator");
                if (s.kind == 14 && t.vecsize == 2) coords[r.id] = s.index;
            } else {
                require(attr < 16, "too many attributes");
                unsigned base = 4 * attr;
                iface[attr / 2] |= ((1u << t.vecsize) - 1) << (base % 8);
                params.push_back({name(r.name), 0, 0, 4, 0, s.kind, s.index, 1, base});
                assign(v, Bank::PrimaryAttribute, base);
                image.primary_register_count += 4;
                ++attr;
            }
        }
        for (const auto &r : res.stage_outputs) {
            require(shape(r.type_id).columns == 1 && outputs.emplace(semantic(r.id), r.id).second,
                    "invalid stage output");
        }
        for (const auto &r : res.uniform_buffers) {
            require(!block && cross.get_name(r.base_type_id) == "$Global", "expected default uniforms");
            block = r.id;
            const auto &members = cross.get_type(r.base_type_id).member_types;
            unsigned base = 0;
            for (unsigned i = 0; i < members.size(); ++i) {
                const auto &t = shape(members[i]);
                require(t.columns == 1 || t.vecsize == 4, "unsupported uniform matrix stride");
                if (base % 4 + t.vecsize > 4) base = (base + 3) & ~3u;
                auto v = input(t.vecsize, t.columns);
                assign(v, Bank::SecondaryAttribute, base);
                uniforms.emplace(i, v);
                params.push_back({name(cross.get_member_name(r.base_type_id, i)), 1, 0,
                                  uint8_t(t.vecsize), 14, 0, 0, t.columns, base});
                base += unsigned(v.lanes.size());
            }
            image.default_uniform_buffer_count = base;
            image.secondary_register_count = uint16_t(base);
            image.buffer_flags = 0x10000000;
            containers.push_back({14, 0, 0, uint16_t(base)});
        }
        for (const auto &r : res.sampled_images) {
            const auto &t = cross.get_type(r.type_id);
            unsigned unit = cross.get_decoration(r.id, DecorationBinding);
            require(fragment && t.image.dim == Dim2D && !t.image.arrayed && !t.image.depth &&
                    !t.image.ms && t.array.empty() && unit < 16 && !queries[unit], "invalid sampler2D");
            queries[unit] = 0x0301;
            image.texunit_flags[unit / 8] |= 1u << (4 * (unit % 8));
            samplers[r.id] = unit;
            params.push_back({name(r.name), 2, 0, 4, 0, 1, 0, 1, unit});
        }
    }

    Lanes math(Op op, const Id *w) {
        unsigned ext = 0;
        if (op == OpExtInst) {
            require(w[3] == glsl && glsl, "unknown instruction set");
            ext = w[4];
            w += 2;
        }
        const auto &a = values.at(w[3]);
        Lanes result;
        if (op == OpFNegate) {
            for (Id x : a.lanes) result.push_back(mul(x, make(Math::Literal, 0xbf800000)));
            return result;
        }
        if (ext == GLSLstd450Determinant) return {determinant(a)};
        if (ext == GLSLstd450Normalize) {
            Id inverse = make(Math::Rsqrt, sum(a.lanes, a.lanes));
            for (Id x : a.lanes) result.push_back(mul(x, inverse));
            return result;
        }
        if (op == OpExtInst)
            require(ext == GLSLstd450Reflect || ext == GLSLstd450FMax || ext == GLSLstd450FMin ||
                    ext == GLSLstd450Pow, "unsupported GLSL extended operation");
        const auto &b = values.at(w[4]);
        if (op == OpDot) return {sum(a.lanes, b.lanes)};
        if (op == OpMatrixTimesMatrix || op == OpMatrixTimesVector || op == OpVectorTimesMatrix)
            return product(op, a, b);
        Id twice = 0;
        if (ext == GLSLstd450Reflect) {
            Id dot = sum(a.lanes, b.lanes);
            twice = make(Math::Add, dot, dot);
        }
        for (unsigned i = 0; i < a.lanes.size(); ++i) {
            Id x = a.lanes[i], y = b.lanes.at(b.lanes.size() == 1 ? 0 : i);
            if (ext == GLSLstd450Reflect) result.push_back(make(Math::Sub, x, mul(twice, y)));
            else if (ext == GLSLstd450Pow) result.push_back(make(Math::Exp, mul(make(Math::Log, x), y)));
            else if (ext == GLSLstd450FMax) result.push_back(make(Math::Max, x, y));
            else if (ext == GLSLstd450FMin) result.push_back(make(Math::Min, x, y));
            else if (op == OpFDiv) result.push_back(mul(x, make(Math::Rcp, y)));
            else if (op == OpFAdd) result.push_back(make(Math::Add, x, y));
            else if (op == OpFSub) result.push_back(make(Math::Sub, x, y));
            else result.push_back(mul(x, y));
        }
        return result;
    }

    // Only called after SPIRV-Tools validation. OpCompositeExtract indices are
    // literals, whereas OpAccessChain indices are IDs of integer constants.
    void instruction(Op op, const Id *w, unsigned n) {
        Lanes result;
        switch (op) {
        case OpConstant:
            if (cross.get_type(w[1]).basetype != spirv_cross::SPIRType::Float) {
                require(n == 4, "unsupported index type");
                integers[w[2]] = w[3];
                return;
            }
            result = {make(Math::Literal, w[3])};
            break;
        case OpAccessChain: {
            unsigned i = 4;
            auto v = w[3] == block ? uniforms.at(integers.at(w[i++])) : values.at(w[3]);
            for (; i < n; ++i) v = v.extract(integers.at(w[i]));
            values.emplace(w[2], v);
            return;
        }
        case OpLoad:
            if (samplers.count(w[3])) {
                samplers[w[2]] = samplers.at(w[3]);
                return;
            }
            if (coords.count(w[3])) coords[w[2]] = coords.at(w[3]);
            result = values.at(w[3]).lanes;
            break;
        case OpImageSampleImplicitLod: {
            require(n == 5 && coords.count(w[4]), "expected direct float2 texture coordinates");
            auto &v = samples[{samplers.at(w[3]), coords.at(w[4])}];
            if (v.lanes.empty()) v = input(4);
            result = v.lanes;
            break;
        }
        case OpCompositeExtract: {
            auto v = values.at(w[3]);
            for (unsigned i = 4; i < n; ++i) v = v.extract(w[i]);
            result = v.lanes;
            break;
        }
        case OpConstantComposite:
        case OpCompositeConstruct:
            for (unsigned i = 3; i < n; ++i) {
                const auto &part = values.at(w[i]).lanes;
                result.insert(result.end(), part.begin(), part.end());
            }
            break;
        case OpVectorShuffle: {
            const auto &a = values.at(w[3]).lanes;
            const auto &b = values.at(w[4]).lanes;
            for (unsigned i = 5; i < n; ++i)
                result.push_back(w[i] < a.size() ? a[w[i]] : b.at(w[i] - a.size()));
            break;
        }
        case OpTranspose: {
            const auto &v = values.at(w[3]);
            for (unsigned r = 0; r < v.rows; ++r)
                for (unsigned c = 0; c < v.columns(); ++c) result.push_back(v.at(c, r));
            break;
        }
        case OpStore:
            require(stored.emplace(w[1], values.at(w[2])).second, "repeated output store");
            return;
        case OpExtInst: case OpFNegate: case OpFAdd: case OpFSub: case OpFMul: case OpFDiv:
        case OpMatrixTimesVector: case OpVectorTimesMatrix: case OpMatrixTimesMatrix:
        case OpDot: case OpMatrixTimesScalar: case OpVectorTimesScalar:
            result = math(op, w);
            break;
        case OpLabel: case OpReturn: case OpFunctionEnd: return;
        default: throw std::runtime_error("unsupported SPIR-V opcode " + std::to_string(op));
        }
        const auto &type = shape(w[1]);
        require(result.size() == type.columns * type.vecsize, "result shape mismatch");
        values.emplace(w[2], Value{type.vecsize, std::move(result)});
    }

    void parse(const std::vector<Id> &words) {
        resources();
        bool function = false;
        for (size_t i = 5; i < words.size();) {
            auto w = words.data() + i;
            unsigned n = w[0] >> 16;
            require(n && n <= words.size() - i, "invalid instruction length");
            auto op = Op(w[0] & 0xffff);
            if (op == OpFunction) {
                require(!function, "expected one inlined function");
                function = true;
            } else if (op == OpExtInstImport) {
                if (std::string(reinterpret_cast<const char *>(w + 2)) == "GLSL.std.450") glsl = w[1];
            } else if (function || op == OpConstant || op == OpConstantComposite) {
                instruction(op, w, n);
            }
            i += n;
        }
    }

    void put(unsigned offset, unsigned x) {
        for (unsigned i = 0; i < 4; ++i) iface.at(offset + i) = uint8_t(x >> (8 * i));
    }

    void outputLayout() {
        require(stored.size() == outputs.size() && !outputs.empty(), "missing or indirect outputs");
        unsigned flags = 0x1000, tex = 0;
        for (auto [s, id] : outputs) {
            auto &v = stored.at(id);
            if (fragment) {
                require(outputs.size() == 1 && s.kind == 6 && !s.index && v.rows == 4, "expected float4 COLOR0");
            } else if (s.kind == 11) {
                require(v.rows == 4, "expected float4 POSITION");
            } else if (s.kind == 6) {
                flags |= 0x800 >> s.index;
                for (unsigned i = v.rows; i < 4; ++i)
                    v.lanes.push_back(make(Math::Literal, i == 3 ? 0x3f800000 : 0));
            } else {
                require(s.kind == 14 && v.rows >= 2, "unsupported vertex varying");
                tex |= ((1u << (v.rows - 1)) - 1) << (3 * s.index);
            }
            roots.insert(roots.end(), v.lanes.begin(), v.lanes.end());
        }
        if (!fragment) {
            require(outputs.count({11, 0}), "missing POSITION");
            put(16, flags | (unsigned(roots.size()) << 24));
            put(20, tex);
        }
        // Count live edges once per emitted operation, including repeated operands.
        for (Id id : roots) ++nodes.at(id).uses;
        for (size_t i = nodes.size() - 1; i; --i) {
            auto &node = nodes[i];
            if (!node.uses || node.op == Math::Input || node.op == Math::Literal) continue;
            if (node.op == Math::Transform) {
                auto &t = transforms[node.a];
                if (!t.live) {
                    t.live = true;
                    for (Id x : t.vector) ++nodes[x].uses;
                    for (Id x : t.matrix) ++nodes[x].uses;
                }
                continue;
            }
            ++nodes[node.a].uses;
            if (node.b) ++nodes[node.b].uses;
        }
    }

    void fragmentLayout() {
        iface[10] = 1;
        iface[11] = iface[16] = 4;
        auto record = [&](const Value &v, unsigned info, unsigned unit, unsigned size, unsigned fmt) {
            require(iface[12] < 9, "too many fragment descriptors");
            unsigned pos = 20 + 16 * iface[12]++;
            put(pos, info);
            put(pos + 4, unit);
            put(pos + 8, size);
            put(pos + 12, fmt);
            assign(v, Bank::PrimaryAttribute, image.primary_register_count);
            image.primary_register_count += 4;
        };
        // A query can share the first color iterator descriptor. Its four
        // result words follow the iterator in the primary attribute bank.
        Id combined = 0;
        if (samples.size() == 1 && inputs.count({6, 0}) && inputs.count({6, 1})) {
            Id id = inputs.at({6, 0});
            auto activeColor = [&](Id input) {
                const auto &v = values.at(input);
                return v.rows >= 3 && std::any_of(v.lanes.begin(), v.lanes.end(),
                                                  [&](Id i) { return nodes[i].uses; });
            };
            if (activeColor(id) && activeColor(inputs.at({6, 1})))
                combined = id;
        }
        for (auto &[key, v] : samples) {
            if (combined) {
                record(values.at(combined), 0x0cd0a900 | key.second, key.first, 0xf0, 0x30);
                assign(v, Bank::PrimaryAttribute, image.primary_register_count);
                image.primary_register_count += 4;
                ++iface[14];
                continue;
            }
            record(v, 0xf900 | key.second, key.first, 0xc0, 0x30);
            ++iface[14];
        }
        for (auto [s, id] : inputs) {
            if (id == combined) continue;
            const auto &v = values.at(id);
            if (std::none_of(v.lanes.begin(), v.lanes.end(), [&](Id i) { return nodes[i].uses; }))
                continue;
            unsigned iter = s.kind == 6 ? 10 + s.index : s.index;
            record(v, 0x0c00000f | (iter << 12) | (((combined && s.kind == 6 ? 4 : v.rows) - 1) << 22) |
                      (s.kind == 6 ? 0x100000 : 0), 0, 0x30, 0);
        }
        require(iface[12], "no fragment inputs");
        unsigned count = iface[12] - 1;
        // Bit 25 marks only the final iterator. Texture queries precede the
        // iterator records and a query-only shader has no iterator to mark.
        if (iface[12] > iface[14]) iface[23 + count * 16] |= 0x02;
        image.fragment_additional_inputs = uint8_t(count);
        image.fragment_additional_input_records = iface.data() + 32;
        image.fragment_additional_input_records_size = count * 16;
        image.fragment_interface_extension = iface.data() + 32 + count * 16;
        image.fragment_interface_extension_size = 8;
        if (!samples.empty()) {
            image.sampler_query_info = queries.data();
            image.sampler_query_info_count = queries.size();
        }
    }

    template<class T> void emit(const T &inst) {
        uint64_t word;
        require(encode_semantic(inst, &word), "USSE encoding failed");
        code.push_back(word);
    }

    void arithmetic(const Node &node, Slot a, Slot b) {
        if (!node.b) {
            VcompF32Semantic i;
            i.dst = node.slot.pair();
            i.dest_mask = node.slot.mask();
            i.src = a.pair();
            i.src_component = a.lane();
            i.exp2_base_dest_type = true;
            switch (node.op) {
            case Math::Rcp: i.op = ComplexOp::Reciprocal; break;
            case Math::Rsqrt: i.op = ComplexOp::Rsqrt; break;
            case Math::Log: i.op = ComplexOp::Log2; break;
            case Math::Exp: i.op = ComplexOp::Exp2; break;
            default: throw std::runtime_error("invalid unary operation");
            }
            emit(i);
            return;
        }
        V32NmadSemantic i;
        switch (node.op) {
        case Math::Sub: std::swap(a, b); i.src1_negative = true; [[fallthrough]];
        case Math::Add: i.op = VectorOp::Add; break;
        case Math::Mul: i.op = VectorOp::Mul; break;
        case Math::Min: i.op = VectorOp::Min; break;
        case Math::Max: i.op = VectorOp::Max; break;
        default: throw std::runtime_error("invalid binary operation");
        }
        i.dst = node.slot.pair();
        i.dest_mask = node.slot.mask();
        i.src1 = a.pair();
        i.src2 = b.pair();
        for (auto &c : i.src1_swizzle.c) c = SwizzleChannel(a.lane());
        for (auto &c : i.src2_swizzle.c) c = SwizzleChannel(b.lane());
        emit(i);
    }

    // Multiplication by the special constant 1 lets VMUL copy a swizzle
    // containing immediate components, including a synthesized alpha.
    static V32NmadSemantic copyVector(RegisterRef dst, RegisterRef src) {
        V32NmadSemantic i;
        i.dst = dst;
        i.src1 = src;
        i.src2 = {Bank::Special, 1};
        for (auto &c : i.src2_swizzle.c) c = SwizzleChannel::Y;
        return i;
    }

    bool consecutive(Id id, Slot base, unsigned lane) const {
        const auto &n = nodes[id];
        return n.op == Math::Input && n.slot.bank == base.bank && n.slot.word == base.word + lane;
    }

    bool vertexCopies() {
        if (roots.size() < 6 || roots.size() > 12 || roots.size() % 2) return false;
        Slot xy = nodes[roots[0]].slot, varying = nodes[roots[4]].slot;
        if (xy.bank != Bank::PrimaryAttribute || varying.bank != Bank::PrimaryAttribute ||
            xy.lane() || varying.lane()) return false;
        for (unsigned j = 0; j < roots.size(); ++j) {
            if (j == 2 || j == 3) continue;
            if (!consecutive(roots[j], j < 2 ? xy : varying, j < 2 ? j : j - 4)) return false;
        }
        using C = SwizzleChannel;
        auto zw = copyVector({Bank::Output, 1}, {Bank::Immediate, 0});
        zw.src1_swizzle = {{C::X, C::X, C::X, C::X}};
        for (unsigned j = 0; j < 2; ++j) {
            const auto &n = nodes[roots[j + 2]];
            if (n.op != Math::Literal) return false;
            switch (n.a) {
            case 0: zw.src1_swizzle.c[j] = C::Zero; break;
            case 0x3f000000: zw.src1_swizzle.c[j] = C::Half; break;
            case 0x3f800000: zw.src1_swizzle.c[j] = C::One; break;
            default: return false;
            }
        }
        VmovSemantic move;
        move.dst = {Bank::Output, 2};
        move.src = varying.pair();
        move.repeat_count = uint8_t((roots.size() - 4) / 2 - 1);
        auto position = copyVector({Bank::Output, 0}, xy.pair());
        move.dest_mask = position.dest_mask = zw.dest_mask = 3;
        emit(move);
        emit(position);
        emit(zw);
        return true;
    }

    bool fragmentMad() {
        // Match all four lanes before emitting anything. Only the last
        // operation can round to the half-precision color output.
        std::array<Slot, 3> base{};
        std::array<bool, 3> alphaOne{};
        for (unsigned j = 0; j < 4; ++j) {
            const Node &add = nodes[roots[j]];
            if (add.op != Math::Add) return false;
            Id product = add.a, bias = add.b;
            if (nodes[product].op != Math::Mul) std::swap(product, bias);
            const Node &mul = nodes[product];
            if (mul.op != Math::Mul) return false;
            Id operands[] = {mul.a, mul.b, bias};
            for (unsigned k = 0; k < 3; ++k) {
                const Node &n = nodes[operands[k]];
                if (!j) {
                    base[k] = n.slot;
                    if (base[k].lane() || (base[k].bank != Bank::PrimaryAttribute &&
                                          base[k].bank != Bank::SecondaryAttribute)) return false;
                }
                if (j == 3 && n.op == Math::Literal && n.a == 0x3f800000)
                    alphaOne[k] = true;
                else if (!consecutive(operands[k], base[k], j)) return false;
            }
        }
        emit(NopSemantic{});
        // Form xyz1 operands first, then load complete float4s. VPCK uses
        // word addresses for internal registers, VMUL and VMAD2 use pairs.
        uint8_t reg[3]{};
        unsigned next = 0;
        for (bool expand : {true, false}) {
            for (unsigned k = 0; k < 3; ++k) {
                if (alphaOne[k] != expand) continue;
                reg[k] = uint8_t(60 + next);
                if (expand) {
                    auto i = copyVector({Bank::Temp, reg[k]}, base[k].pair());
                    i.src1_swizzle.c[3] = SwizzleChannel::One;
                    i.no_schedule = next < 2;
                    emit(i);
                } else {
                    VpckSemantic i;
                    i.dst = {Bank::Temp, uint8_t(124 + next)};
                    i.src1 = i.src2 = base[k].pair();
                    ++i.src2.num;
                    i.no_schedule = next < 2;
                    emit(i);
                }
                ++next;
            }
        }
        Vmad2Fields mad{};
        mad.data_f16 = mad.skip_invalid = true;
        mad.src0_swizzle_bit2 = mad.src1_swizzle_bit2 = true;
        mad.src2_swizzle = 4; // identity on all three operands
        mad.dest_bank = 2; // pa0
        mad.dest_mask = 5; // two packed pairs
        mad.src0_num = reg[0];
        mad.src1_num = reg[1];
        mad.src2_num = reg[2];
        uint64_t word;
        require(encode_vmad2(mad, &word), "cannot encode color multiply-add");
        code.push_back(word);
        return true;
    }

    bool vectorPath = false;

    void generate() {
        emit(PhaseSemantic{});
        vectorPath = fragment ? fragmentMad() : vertexCopies();
        if (!vectorPath && optimizeVertex) {
            schedule();
            outputMoves();
        } else if (!vectorPath) scalarCode();
        if (!fragment) {
            uint64_t word;
            require(encode({Opcode::Emit}, &word), "cannot encode EMIT");
            code.push_back(word);
        }
    }

    // VMAD2 source 0 accepts a temporary or primary attribute. Delay a
    // single-use product until the add so its inputs stay live until then.
    void fuseProducts() {
        auto eligible = [&](Id id) {
            const auto &n = nodes[id];
            return n.op != Math::Literal &&
                   (n.op != Math::Input || n.slot.bank == Bank::PrimaryAttribute);
        };
        for (auto &node : nodes) {
            if (!node.uses || (node.op != Math::Add && node.op != Math::Sub)) continue;
            for (Id id : {node.b, node.a}) {
                auto &product = nodes[id];
                if (product.op != Math::Mul || product.uses != 1) continue;
                if (product.uniform != node.uniform) continue;
                if (!node.uniform && !((eligible(product.a) && !nodes[product.a].uniform) ||
                                       (eligible(product.b) && !nodes[product.b].uniform))) continue;
                node.fused = id;
                product.uses = 0;
                break;
            }
        }
    }

    std::array<Id, 3> emitArithmetic(const Node &node) {
        if (!node.fused) {
            arithmetic(node, nodes[node.a].slot, nodes[node.b].slot);
            return {node.a, node.b, 0};
        }
        const auto &product = nodes[node.fused];
        Id bias = node.fused == node.a ? node.b : node.a;
        Slot a = nodes[product.a].slot, b = nodes[product.b].slot, c = nodes[bias].slot;
        if (a.bank == Bank::SecondaryAttribute) std::swap(a, b);
        if (node.uniform) a.bank = Bank::Temp; // secondary register alias
        Vmad2F32Semantic mad;
        mad.dst = node.slot.pair();
        mad.dest_mask = node.slot.mask();
        mad.src0 = a.pair();
        mad.src1 = b.pair();
        mad.src2 = c.pair();
        for (auto &x : mad.src0_swizzle.c) x = SwizzleChannel(a.lane());
        for (auto &x : mad.src1_swizzle.c) x = SwizzleChannel(b.lane());
        for (auto &x : mad.src2_swizzle.c) x = SwizzleChannel(c.lane());
        mad.src1_negative = node.op == Math::Sub && node.fused == node.b;
        mad.src2_negative = node.op == Math::Sub && node.fused == node.a;
        emit(mad);
        return {product.a, product.b, bias};
    }

    // The secondary stream aliases temporary addresses to secondary
    // attributes. Keep uniform and literal slots reserved throughout.
    struct Pool {
        std::array<bool, 120> busy{};
        unsigned high = 0;
        unsigned take(unsigned count = 1, unsigned align = 1) {
            for (unsigned at = 0; at + count <= busy.size(); at += align) {
                auto start = busy.begin() + at;
                if (std::any_of(start, start + count, [](bool b) { return b; })) continue;
                std::fill_n(start, count, true);
                high = std::max(high, at + count);
                return at;
            }
            throw std::runtime_error("register bank exhausted");
        }
    };

    std::vector<uint64_t> secondary;
    std::set<unsigned> copied;

    void dotRows(Slot dst, Slot matrix, Slot vector, const Transform &t, unsigned rows) {
        VpckSemantic pack;
        pack.dst = {Bank::Temp, 124}; // i0
        pack.src1 = pack.src2 = vector.pair();
        ++pack.src2.num;
        pack.dest_mask = t.vector.size() == 3 ? 7 : 15;
        pack.no_schedule = false;
        emit(pack);

        // The dot form shares VMAD's encoding. Bits 6..17 form one
        // 12-bit source swizzle, and mode 0 advances the matrix by four.
        VmadFields dot{};
        dot.control_bit_53 = false;
        dot.skip_invalid = true;
        dot.opcode2 = t.width == 4;
        dot.write_mask = 1;
        dot.dest_bank = dst.bank == Bank::Output ? 1 : 0;
        dot.repeat_count = uint8_t(rows - 1);
        dot.dest_num = dst.pair().num;
        dot.src1_bank = matrix.bank == Bank::SecondaryAttribute ? 3 :
                        matrix.bank == Bank::PrimaryAttribute ? 2 : 0;
        dot.src1_num = matrix.pair().num;
        dot.gpi0_swizzle = t.appendOne ? 15 : 4;
        constexpr unsigned identity = (1 << 3) | (2 << 6) | (3 << 9);
        dot.src1_swizzle = identity & 15;
        dot.src1_swizzle_ext = (identity >> 4) & 1;
        dot.gpi0_neg = (identity >> 5) & 1;
        dot.gpi1_num = (identity >> 6) & 3;
        dot.gpi1_swizzle = identity >> 8;
        uint64_t word;
        require(encode_vmad(dot, &word), "cannot encode repeated dot");
        code.push_back(word);
    }

    void emitTransform(const Transform &t, Pool &pool) {
        Slot vector = nodes[t.vector.front()].slot, matrix = nodes[t.matrix.front()].slot;
        bool product = t.vector.size() == 16;
        unsigned count = product ? 16 : t.matrix.size() == 9 ? 3 : 4;
        if (!product)
            while (count > 1 && !nodes[t.first + count - 1].uses) --count;
        // Only terminal, ordered runs can be written straight to output.
        bool direct = !product && nodes[t.first].slot.bank == Bank::Output &&
                      !nodes[t.first].slot.lane();
        for (unsigned j = 1; direct && j < count; ++j) {
            Slot dst = nodes[t.first + j].slot;
            direct = dst.bank == Bank::Output && dst.word == nodes[t.first].slot.word + j;
        }
        if (direct) {
            dotRows(nodes[t.first].slot, matrix, vector, t, count);
            return;
        }
        unsigned base = pool.take(count, 2);
        if (product) {
            for (unsigned j = 0; j < 16; j += 4)
                dotRows({Bank::Temp, base + j}, {Bank::SecondaryAttribute, t.transposed},
                        {matrix.bank, matrix.word + j}, t, 4);
        } else {
            dotRows({Bank::Temp, base}, matrix, vector, t, count);
        }
        for (unsigned j = 0; j < count; ++j) {
            auto &n = nodes[t.first + j];
            n.slot = {Bank::Temp, base + j};
            if (!n.uses) pool.busy[base + j] = false;
        }
    }

    bool transposeMatrices(Pool &pool) {
        // Share a transposed uniform across all products using it. Each
        // VPCK gathers a pair from rows four words apart.
        std::map<unsigned, unsigned> layouts;
        VpckSemantic pack;
        pack.dest_mask = 3;
        pack.no_schedule = false;
        for (auto &t : transforms) {
            if (!t.live || t.vector.size() != 16) continue;
            unsigned src = nodes[t.vector.front()].slot.word;
            auto [it, fresh] = layouts.emplace(src, 0);
            if (fresh) it->second = pool.take(16, 2);
            t.transposed = it->second;
            if (!fresh) continue;
            for (unsigned j = 0; j < 16; j += 2) {
                unsigned column = j / 4;
                unsigned word = src + column + (j % 4) * 4;
                pack.dst = {Bank::Temp, uint8_t(t.transposed + j)};
                pack.src1 = {Bank::SecondaryAttribute, uint8_t(word / 2)};
                pack.src2 = {Bank::SecondaryAttribute, uint8_t(word / 2 + 2)};
                pack.components[0] = column % 2;
                pack.components[1] = 2 + column % 2;
                emit(pack);
            }
        }
        if (layouts.empty()) return false;
        pack.end = true;
        require(encode_semantic(pack, &code.back()), "cannot end transpose program");
        return true;
    }

    bool outputProductPair(Id id) {
        const auto &x = nodes[id];
        if (x.op != Math::Mul || x.slot.bank != Bank::Output || x.slot.lane() ||
            id + 1 >= nodes.size()) return false;
        const auto &y = nodes[id + 1];
        if (y.op != Math::Mul || y.slot.bank != Bank::Output || y.slot.word != x.slot.word + 1)
            return false;
        for (bool swap : {false, true}) {
            Slot first = nodes[swap ? x.b : x.a].slot;
            Id second = swap ? y.b : y.a, scale = swap ? x.a : x.b;
            if ((swap ? y.a : y.b) != scale || first.lane() ||
                !consecutive(second, first, 1)) continue;
            V32NmadSemantic op;
            op.dst = x.slot.pair();
            op.dest_mask = 3;
            op.src1 = first.pair();
            op.src2 = nodes[scale].slot.pair();
            for (auto &c : op.src2_swizzle.c) c = SwizzleChannel(nodes[scale].slot.lane());
            emit(op);
            return true;
        }
        return false;
    }

    void schedule() {
        // Keep matrix products in the primary stream and prepare only
        // the transposed operand in secondary attributes.
        for (Id id = 1; id < nodes.size(); ++id) {
            auto &n = nodes[id];
            if (n.op == Math::Input) n.uniform = n.slot.bank == Bank::SecondaryAttribute;
            else if (n.op == Math::Literal) n.uniform = true;
            else if (n.op == Math::Transform) {
                const auto &t = transforms[n.a];
                n.uniform = t.vector.size() != 16 && nodes[t.vector.front()].uniform &&
                            nodes[t.matrix.front()].uniform;
            } else n.uniform = nodes[n.a].uniform && (!n.b || nodes[n.b].uniform);
        }
        for (auto &n : nodes) {
            if (!n.uses || n.op != Math::Literal) continue;
            require(image.secondary_register_count < 120, "literal bank exhausted");
            n.slot = {Bank::SecondaryAttribute, image.secondary_register_count++};
            literals.push_back({unsigned(literals.size()), n.a});
        }
        for (unsigned j = 0; j < roots.size(); ++j) {
            auto &n = nodes[roots[j]];
            if (!n.uniform && n.op != Math::Input && n.uses == 1)
                n.slot = {Bank::Output, j};
        }
        // Issue aligned varying copies before the first matrix load.
        for (unsigned j = 0; j + 1 < roots.size(); j += 2) {
            Slot src = nodes[roots[j]].slot;
            if (src.bank != Bank::PrimaryAttribute || src.lane() ||
                !consecutive(roots[j + 1], src, 1)) continue;
            VmovSemantic pair;
            pair.dst = Slot{Bank::Output, j}.pair();
            pair.src = src.pair();
            pair.dest_mask = 3;
            pair.no_schedule = true;
            emit(pair);
            copied.insert(j);
        }
        fuseProducts();
        for (bool setup : {true, false}) {
            Pool pool;
            if (setup) {
                if (image.secondary_register_count) pool.take(image.secondary_register_count);
                code.swap(secondary);
            }
            auto release = [&](Id id) {
                if (id && !--nodes[id].uses && nodes[id].slot.bank == Bank::Temp)
                    pool.busy[nodes[id].slot.word] = false;
            };
            Slot last{};
            for (Id id = 1; id < nodes.size(); ++id) {
                auto &n = nodes[id];
                if (n.uniform != setup || n.op == Math::Literal || n.op == Math::Input) continue;
                if (n.op == Math::Transform) {
                    auto &t = transforms[n.a];
                    if (id != t.first || !t.live) continue;
                    emitTransform(t, pool);
                    for (Id x : t.vector) release(x);
                    for (Id x : t.matrix) release(x);
                } else {
                    if (!n.uses) continue;
                    if (!setup && outputProductPair(id)) {
                        release(n.a);
                        release(n.b);
                        ++id;
                        release(nodes[id].a);
                        release(nodes[id].b);
                        continue;
                    }
                    if (n.slot.bank != Bank::Output) n.slot = {Bank::Temp, pool.take()};
                    for (Id x : emitArithmetic(n)) release(x);
                }
                last = n.slot;
            }
            if (setup) {
                if (!transposeMatrices(pool) && !code.empty()) {
                    VmovSemantic end;
                    end.src = end.dst = last.pair();
                    end.swizzle = last.lane();
                    end.dest_mask = last.mask();
                    end.end = true;
                    emit(end);
                }
                code.swap(secondary);
                image.secondary_register_count = uint16_t(pool.high);
                for (auto &n : nodes)
                    if (n.uniform && n.slot.bank == Bank::Temp) n.slot.bank = Bank::SecondaryAttribute;
            } else image.temp_register_count = pool.high;
        }
    }

    void scalarCode() {
        fuseProducts();
        if (!samples.empty()) emit(NopSemantic{});
        // Fragment packing consumes the first two register pairs. Allocate
        // remaining scalar lanes in definition order and recycle at last use.
        image.temp_register_count = fragment ? 4 : 0;
        std::vector<unsigned> free;
        for (auto &node : nodes) {
            if (!node.uses || node.op == Math::Input) continue;
            if (node.op == Math::Literal) {
                require(image.secondary_register_count < 120, "literal bank exhausted");
                node.slot = {Bank::SecondaryAttribute, image.secondary_register_count++};
                literals.push_back({unsigned(literals.size()), node.a});
                continue;
            }
            unsigned dst;
            if (free.empty()) {
                require(image.temp_register_count < 120, "temporary bank exhausted");
                dst = image.temp_register_count++;
            } else {
                dst = free.back();
                free.pop_back();
            }
            node.slot = {Bank::Temp, dst};
            for (Id id : emitArithmetic(node)) {
                if (id && !--nodes[id].uses && nodes[id].slot.bank == Bank::Temp)
                    free.push_back(nodes[id].slot.word);
            }
        }
        outputMoves();
    }

    void outputMoves() {
        for (unsigned j = 0; j < roots.size(); ++j) {
            Slot dst{fragment ? Bank::Temp : Bank::Output, j};
            Slot src = nodes.at(roots[j]).slot;
            if (src.bank == Bank::Output && src.word == j) continue;
            if (copied.count(j & ~1u)) continue;
            VmovSemantic move;
            move.dst = dst.pair();
            move.dest_mask = dst.mask();
            move.src = src.pair();
            move.swizzle = src.lane();
            emit(move);
        }
        if (fragment) {
            VpckSemantic pack;
            pack.dst = {Bank::PrimaryAttribute, 0};
            pack.src1 = {Bank::Temp, 0};
            pack.src2 = {Bank::Temp, 1};
            pack.dst_format = PackFormat::F16;
            pack.end = true;
            emit(pack);
        }
    }

    std::vector<uint8_t> serialize() {
        image.type = fragment ? gxp::ProgramType::Fragment : gxp::ProgramType::Vertex;
        image.minor_version = 5;
        image.sdk_version = 0x0300;
        image.compiler_version_raw = 0x00033a90;
        image.program_flags = fragment ? (samples.empty() ? 0x00181000 : 0x00180804) : 0x00190000;
        if (vectorPath) image.program_flags |= fragment ? 0x1004 : 4;
        if (!literals.empty())
            containers.push_back({19, 0, uint16_t(image.default_uniform_buffer_count), uint16_t(literals.size())});
        image.interface_block = iface.data();
        image.interface_block_size = 32;
        image.parameters = params.data();
        image.parameter_count = params.size();
        image.containers = containers.data();
        image.container_count = containers.size();
        image.literals = literals.data();
        image.literal_count = literals.size();
        image.secondary_instructions = secondary.data();
        image.secondary_instruction_count = secondary.size();
        image.vertex_primary_padding_word = !secondary.empty();
        image.primary_instructions = code.data();
        image.primary_instruction_count = code.size();
        std::vector<uint8_t> binary(gxp::required_size(image));
        require(!binary.empty() && gxp::write_program(image, binary.data(), binary.size()),
                "unsupported GXP layout");
        return binary;
    }
};
} // namespace

bool lower(bool fragment, const std::vector<uint32_t> &words,
           std::vector<uint8_t> &binary, std::string &reason) {
    for (bool optimize : {true, false}) try {
        if (fragment && optimize) continue;
        Lowering shader(fragment, words);
        shader.optimizeVertex = optimize;
        shader.parse(words);
        shader.outputLayout();
        if (fragment) shader.fragmentLayout();
        shader.generate();
        binary = shader.serialize();
        return true;
    } catch (const std::exception &e) {
        if (optimize) continue; // Retry scalar lowering if vector allocation fails.
        reason += std::string("; extended lowering: ") + e.what();
        return false;
    }
    return false;
}
} // namespace gxpu
