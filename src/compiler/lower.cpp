#include "lower.hpp"
#include "gxp/gxp_writer.hpp"
#include "usse/usse.hpp"
#include <spirv_cross/spirv_cross.hpp>
#include <spirv/unified1/GLSL.std.450.h>

#include <algorithm>
#include <array>
#include <deque>
#include <map>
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

enum class Math { Input, Literal, Add, Sub, Mul, Min, Max, Rcp, Rsqrt, Log, Exp };
struct Node {
    Math op;
    Id a, b;
    Slot slot{};
    unsigned uses = 0;
    Id fused = 0;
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
            Id term = mul(a[i], b[i]);
            result = result ? make(Math::Add, result, term) : term;
        }
        return result;
    }

    Id determinant(const Value &m) {
        require(m.rows == m.columns(), "non-square determinant");
        if (m.rows == 1) return m.at(0, 0);
        Id result = 0;
        for (unsigned i = 0; i < m.rows; ++i) {
            Value minor{m.rows - 1, {}};
            for (unsigned c = 1; c < m.rows; ++c)
                for (unsigned r = 0; r < m.rows; ++r)
                    if (r != i) minor.lanes.push_back(m.at(c, r));
            Id term = mul(m.at(0, i), determinant(minor));
            result = i ? make(i % 2 ? Math::Sub : Math::Add, result, term) : term;
        }
        return result;
    }

    Lanes product(Op op, const Value &a, const Value &b) {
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
        if (!vectorPath) scalarCode();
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
                if (!eligible(product.a) && !eligible(product.b)) continue;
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
        for (unsigned j = 0; j < roots.size(); ++j) {
            Slot dst{fragment ? Bank::Temp : Bank::Output, j};
            Slot src = nodes.at(roots[j]).slot;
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
    try {
        Lowering shader(fragment, words);
        shader.parse(words);
        shader.outputLayout();
        if (fragment) shader.fragmentLayout();
        shader.generate();
        binary = shader.serialize();
        return true;
    } catch (const std::exception &e) {
        reason += std::string("; extended lowering: ") + e.what();
        return false;
    }
}
} // namespace gxpu
