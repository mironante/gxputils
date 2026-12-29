#include "lower.hpp"
#include "dual.hpp"
#include "lighting.hpp"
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
                // Keep the vector in source slot one for either orientation,
                // matching the repeated VDP path after matrix layout conversion.
                result.push_back(op == OpMatrixTimesVector ? sum(right, left) : sum(left, right));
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

    Id positionBlock = 0, positionType = 0;

    Semantic semantic(Id id, bool input) {
        auto s = cross.get_decoration_string(id, DecorationUserSemantic);
        if (s.empty()) {
            require(cross.has_decoration(id, DecorationLocation), "missing interface location");
            unsigned location = cross.get_decoration(id, DecorationLocation);
            if (input && !fragment) {
                if (!location) return {11, 0};
                auto width = cross.get_type_from_variable(id).vecsize;
                if (width == 3 && location == 2) return {9, 0};
                if (width == 2 && location <= 10)
                    return {14, uint8_t(location-1)};
                require(location <= 2, "unsupported attribute location");
                return {6, uint8_t(location-1)};
            }
            if (location < 2) return {6, uint8_t(location)};
            require(location < 12, "unsupported varying location");
            return {14, uint8_t(location-2)};
        }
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
        // GLSL variables can appear in first-use order after optimization.
        // Bind attributes by location so register order stays deterministic.
        if (!fragment && !res.stage_inputs.empty())
            std::stable_sort(res.stage_inputs.begin(), res.stage_inputs.end(), [&](const auto& a, const auto& b) {
                return cross.get_decoration(a.id, DecorationLocation) < cross.get_decoration(b.id, DecorationLocation);
            });
        for (const auto &r : res.stage_inputs) {
            auto s = semantic(r.id, true);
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
            require(shape(r.type_id).columns == 1 && outputs.emplace(semantic(r.id, false), r.id).second,
                    "invalid stage output");
        }
        for (const auto &b : res.builtin_outputs) {
            if (b.builtin != BuiltInPosition || fragment) continue;
            positionBlock = b.resource.id;
            positionType = b.resource.base_type_id;
            if (cross.has_decoration(positionBlock, DecorationBuiltIn))
                outputs.emplace(Semantic{11, 0}, positionBlock);
        }
        for (const auto &r : res.uniform_buffers) {
            require(!block, "expected a single default uniform block");
            block = r.id;
            const auto &members = cross.get_type(r.base_type_id).member_types;
            unsigned base = 0;
            for (unsigned i = 0; i < members.size(); ++i) {
                const auto &t = shape(members[i]);
                require(t.columns == 1 || t.vecsize == 4, "unsupported uniform matrix stride");
                if (base % 4 + t.vecsize > 4) base = (base + 3) & ~3u;
                auto v = input(t.vecsize, t.columns);
                assign(v, Bank::SecondaryAttribute, base);
                // Keep SPIR-V values in logical column order while binding
                // row-major GLSL blocks to consecutive GXM uniform rows.
                if (cross.get_name(r.base_type_id) != "$Global" && t.columns > 1 &&
                    cross.has_member_decoration(r.base_type_id, i, DecorationRowMajor)) {
                    require(t.columns == t.vecsize, "non-square row-major uniform");
                    for (unsigned c = 0; c < t.columns; ++c)
                        for (unsigned j = 0; j < c; ++j)
                            std::swap(v.lanes[c*t.vecsize+j], v.lanes[j*t.vecsize+c]);
                }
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

    struct Normalization { Lanes input, output; };
    std::vector<Normalization> normalizations;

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
            if (optimizeVertex && a.lanes.size() == 3) normalizations.push_back({a.lanes, result});
            return result;
        }
        if (op == OpExtInst)
            require(ext == GLSLstd450Reflect || ext == GLSLstd450FMax || ext == GLSLstd450FMin ||
                    ext == GLSLstd450Pow, "unsupported GLSL extended operation");
        const auto &b = values.at(w[4]);
        if (op == OpDot) return {sum(a.lanes, b.lanes)};
        if (op == OpMatrixTimesVector && optimizeVertex && a.rows == 4 && a.columns() == 4) {
            Value rows{4, {}};
            for (unsigned r = 0; r < 4; ++r)
                for (unsigned c = 0; c < 4; ++c) rows.lanes.push_back(a.at(c, r));
            auto result = transform(OpVectorTimesMatrix, b, rows);
            if (!result.empty()) return result;
        }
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

    // Prepared SPIR-V is in SSA form. Keep the incoming value IDs until all
    // blocks are parsed, since a loop phi refers to a later definition.
    struct Condition { Id left, right; CompareOp op; };
    struct Flow {
        Id label, first;
        Id limit = 0, test = 0, yes = 0, no = 0;
        bool returns = false;
    };
    struct Transfer { Id dest, source; };
    std::vector<Flow> flow;
    std::map<Id, Condition> conditions;
    std::map<std::pair<Id,Id>, std::vector<Transfer>> transfers;
    std::set<Id> positionPointers;
    std::map<Id, std::map<Id, Id>> stores;

    // GLSL can store the output separately on each arm of a selection.
    // Reuse the phi edge-copy machinery when all paths into the final
    // block supply a value. Never guess an output on a missing edge.
    void resolveStores() {
        require(!flow.empty(), "missing output block");
        Id last = flow.back().label;
        std::set<Id> incoming;
        for (const auto& f : flow)
            if (f.yes == last || f.no == last) incoming.insert(f.label);
        for (auto& [dest, writes] : stores) {
            if (writes.size() == 1 && writes.count(last)) {
                stored.emplace(dest, values.at(writes.at(last)));
                continue;
            }
            require(!incoming.empty() && incoming.size() == writes.size(),
                    "output stores must cover all incoming edges");
            auto width = values.at(writes.begin()->second).rows;
            require(values.emplace(dest, input(width)).second, "output aliases a value");
            for (auto from : incoming) {
                require(writes.count(from), "missing branch output");
                transfers[{from,last}].push_back({dest,writes.at(from)});
            }
            stored.emplace(dest, values.at(dest));
        }
    }

    void moveWord(Slot dst, Slot src) {
        VmovSemantic move;
        move.dst = dst.pair();
        move.dest_mask = dst.mask();
        move.src = src.pair();
        move.swizzle = src.lane();
        emit(move);
    }

    void flowCode() {
        require(inputs.empty() || !fragment, "fragment iterators in control flow");
        require(samples.empty() && !flow.empty() && flow.back().returns, "expected a final return block");
        // r0..3 hold the final color, r4 and r6 stage independent comparison
        // lanes. All other definitions retain their own word across edges.
        unsigned next = 8;
        auto reserve = [&](unsigned count) {
            require(count <= 120-next, "control-flow temporary bank exhausted");
            unsigned base = next;
            next += count;
            return base;
        };
        for (Id i = 1; i < nodes.size(); ++i) {
            auto& node = nodes[i];
            if (node.op == Math::Literal) {
                require(image.secondary_register_count < 120, "literal bank exhausted");
                node.slot = {Bank::SecondaryAttribute, image.secondary_register_count++};
                literals.push_back({unsigned(literals.size()), node.a});
            } else if (node.op != Math::Input) {
                require(node.op != Math::Transform, "scheduled transform in control flow");
                node.slot = {Bank::Temp, reserve(1)};
            }
        }
        std::set<Id> assigned;
        for (const auto& [edge, copies] : transfers)
            for (auto [dest, source] : copies) {
                auto& v = values.at(dest);
                require(v.lanes.size() == values.at(source).lanes.size(), "phi width mismatch");
                if (assigned.insert(dest).second) assign(v, Bank::Temp, reserve(unsigned(v.lanes.size())));
            }

        unsigned high = next;
        auto copyEdge = [&](Id from, Id to) {
            auto it = transfers.find({from,to});
            if (it == transfers.end()) return;
            // Parallel copies keep all incoming values intact until the
            // entire edge has been read, including loop-carried swaps.
            unsigned tmp = next;
            for (auto [dst,src] : it->second)
                for (auto id : values.at(src).lanes) {
                    require(tmp < 120, "phi scratch exhausted");
                    moveWord({Bank::Temp,tmp++},nodes.at(id).slot);
                }
            high = std::max(high,tmp);
            tmp = next;
            for (auto [dst,src] : it->second)
                for (auto id : values.at(dst).lanes)
                    moveWord(nodes.at(id).slot,{Bank::Temp,tmp++});
        };

        std::map<Id,size_t> labels;
        struct Patch { size_t pc; Id dest; Predicate pred; };
        std::vector<Patch> patches;
        auto jump = [&](Id target, Predicate pred = Predicate::Always) {
            patches.push_back({code.size(),target,pred});
            code.push_back(0);
        };
        for (size_t i = 0; i < flow.size(); ++i) {
            const auto& f = flow[i];
            labels[f.label] = code.size();
            for (Id id = f.first; id < f.limit; ++id) {
                const auto& n = nodes[id];
                if (n.op != Math::Input && n.op != Math::Literal)
                    arithmetic(n,nodes.at(n.a).slot,nodes.at(n.b).slot);
            }
            if (f.returns) {
                require(i+1 == flow.size(), "early return in structured lowering");
                outputMoves();
                break;
            }
            Id fallthrough = i+1 < flow.size() ? flow[i+1].label : 0;
            if (!f.test) {
                copyEdge(f.label,f.yes);
                if (f.yes != fallthrough) jump(f.yes);
                continue;
            }
            auto cmp = conditions.at(f.test);
            moveWord({Bank::Temp,4},nodes.at(cmp.left).slot);
            moveWord({Bank::Temp,6},nodes.at(cmp.right).slot);
            VtstF32Semantic test;
            test.lhs = {Bank::Temp,2};
            test.rhs = {Bank::Temp,3};
            test.op = cmp.op;
            emit(test);
            bool positive = f.yes != fallthrough;
            Id taken = positive ? f.yes : f.no;
            Id other = positive ? f.no : f.yes;
            Predicate guard = positive ? Predicate::P0 : Predicate::NotP0;
            if (!transfers.count({f.label,taken})) {
                jump(taken,guard);
                copyEdge(f.label,other);
                if (other != fallthrough) jump(other);
            } else {
                // A conditional edge with phi copies needs its own block.
                size_t pc = code.size();
                code.push_back(0);
                copyEdge(f.label,other);
                jump(other);
                require(encode_branch_semantic({guard,int32_t(code.size()-pc)},&code[pc]), "invalid edge branch");
                copyEdge(f.label,taken);
                jump(taken);
            }
        }
        for (auto p : patches) {
            int64_t offset = int64_t(labels.at(p.dest)) - int64_t(p.pc);
            require(offset >= -(1<<19) && offset < (1<<19) &&
                    encode_branch_semantic({p.pred,int32_t(offset)},&code[p.pc]), "branch out of range");
        }
        image.temp_register_count = uint16_t(high);
    }

    // Only called after SPIRV-Tools validation. OpCompositeExtract indices are
    // literals, whereas OpAccessChain indices are IDs of integer constants.
    void instruction(Op op, const Id *w, unsigned n) {
        Lanes result;
        switch (op) {
        case OpUndef:
        case OpConstantNull: {
            if (cross.get_type(w[1]).basetype != spirv_cross::SPIRType::Float) {
                integers[w[2]] = 0;
                return;
            }
            const auto& t = shape(w[1]);
            result.assign(t.vecsize * t.columns, make(Math::Literal, 0));
            break;
        }
        case OpConstant:
            if (cross.get_type(w[1]).basetype != spirv_cross::SPIRType::Float) {
                require(n == 4, "unsupported index type");
                integers[w[2]] = w[3];
                return;
            }
            result = {make(Math::Literal, w[3])};
            break;
        case OpAccessChain: {
            if (positionBlock && w[3] == positionBlock) {
                require(n == 5, "expected whole gl_Position");
                unsigned member = integers.at(w[4]);
                require(member < cross.get_type(positionType).member_types.size() &&
                        cross.has_member_decoration(positionType, member, DecorationBuiltIn) &&
                        cross.get_member_decoration(positionType, member, DecorationBuiltIn) == BuiltInPosition,
                        "unsupported built-in output");
                outputs.emplace(Semantic{11, 0}, positionBlock);
                positionPointers.insert(w[2]);
                return;
            }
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
        case OpCompositeInsert:
            require(n == 6 && values.at(w[3]).lanes.size() == 1, "expected scalar vector insert");
            result = values.at(w[4]).lanes;
            result.at(w[5]) = values.at(w[3]).lanes.front();
            break;
        case OpLabel:
            if (!flow.empty()) {
                flow.back().limit = Id(nodes.size());
                // Expressions created in one branch may not dominate another.
                cache.clear();
                require(!optimizeVertex, "retry with block-local allocation");
            }
            flow.push_back({w[1],Id(nodes.size())});
            return;
        case OpLoopMerge: case OpSelectionMerge: return;
        case OpSwitch:
            require(n == 3, "only a default switch edge is supported");
            flow.back().yes = w[2];
            return;
        case OpBranch:
            flow.back().yes = w[1];
            return;
        case OpBranchConditional:
            flow.back().test = w[1];
            flow.back().yes = w[2];
            flow.back().no = w[3];
            return;
        case OpFOrdGreaterThan: case OpFOrdLessThan: {
            const auto& a = values.at(w[3]).lanes;
            const auto& b = values.at(w[4]).lanes;
            require(a.size() == 1 && b.size() == 1, "expected scalar comparison");
            conditions[w[2]] = {a.front(),b.front(),op == OpFOrdGreaterThan ? CompareOp::Greater : CompareOp::Less};
            return;
        }
        case OpPhi: {
            const auto& t = shape(w[1]);
            require(t.columns == 1, "unsupported matrix phi");
            values.emplace(w[2],input(t.vecsize));
            for (unsigned i = 3; i+1 < n; i += 2)
                transfers[{w[i+1],flow.back().label}].push_back({w[2],w[i]});
            return;
        }
        case OpReturn:
            flow.back().limit = Id(nodes.size());
            flow.back().returns = true;
            return;
        case OpStore: {
            Id dest = positionPointers.count(w[1]) ? positionBlock : w[1];
            require(!flow.empty() && stores[dest].emplace(flow.back().label,w[2]).second,
                    "repeated output store");
            return;
        }
        case OpExtInst: case OpFNegate: case OpFAdd: case OpFSub: case OpFMul: case OpFDiv:
        case OpMatrixTimesVector: case OpVectorTimesMatrix: case OpMatrixTimesMatrix:
        case OpDot: case OpMatrixTimesScalar: case OpVectorTimesScalar:
            result = math(op, w);
            break;
        case OpFunctionEnd: return;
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
            } else if (function || op == OpConstant || op == OpConstantComposite || op == OpConstantNull ||
                       op == OpUndef) {
                instruction(op, w, n);
            }
            i += n;
        }
        resolveStores();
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
        if (!iface[12]) {
            require(inputs.empty() && samples.empty(), "unresolved fragment inputs");
            return; // Uniform-only fragment programs have no iterator records.
        }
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
            // VCOMP uses a seven-bit paired address for i0, unlike VMUL.
            if (a.bank == Bank::Temp && a.word == 120) i.src.num = 124;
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
        if (roots.size() < 4 || roots.size() > 12 || roots.size() % 2) return false;
        Slot xy = nodes[roots[0]].slot, varying = roots.size() > 4 ? nodes[roots[4]].slot : xy;
        if (xy.bank != Bank::PrimaryAttribute || varying.bank != Bank::PrimaryAttribute ||
            xy.lane() || varying.lane()) return false;
        for (unsigned j = 0; j < roots.size(); ++j) {
            if (j == 2 || j == 3) continue;
            if (!consecutive(roots[j], j < 2 ? xy : varying, j < 2 ? j : j - 4)) return false;
        }
        if (roots.size() > 4 && consecutive(roots[2], xy, 2) && consecutive(roots[3], xy, 3) &&
            consecutive(roots[4], xy, 4)) {
            VmovSemantic move;
            move.dst = {Bank::Output, 0};
            move.src = xy.pair();
            move.repeat_count = uint8_t(roots.size()/2 - 1);
            move.dest_mask = 3;
            emit(move);
            return true;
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
        if (roots.size() > 4) {
            VmovSemantic move;
            move.dst = {Bank::Output, 2};
            move.src = varying.pair();
            move.repeat_count = uint8_t((roots.size() - 4) / 2 - 1);
            move.dest_mask = 3;
            emit(move);
        }
        auto position = copyVector({Bank::Output, 0}, xy.pair());
        position.dest_mask = zw.dest_mask = 3;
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
        // With a single texture query and two uniforms, schedule the
        // query result last to hide texture latency.
        std::array<unsigned, 3> order{0, 1, 2};
        if (samples.size() == 1 && inputs.size() == 1 &&
            base[0].bank == Bank::PrimaryAttribute &&
            base[1].bank == Bank::SecondaryAttribute &&
            base[2].bank == Bank::SecondaryAttribute)
            order = {1, 2, 0};
        for (bool expand : {true, false}) {
            for (unsigned k : order) {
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
        if (flow.size() > 1) flowCode();
        else {
            vectorPath = fragment ? fragmentMad() : vertexCopies();
            if (!vectorPath && optimizeVertex) {
                if (!schedule()) outputMoves();
            } else if (!vectorPath) scalarCode();
        }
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
        for (Id consumer = 1; consumer < nodes.size(); ++consumer) {
            auto &node = nodes[consumer];
            if (!node.uses || (node.op != Math::Add && node.op != Math::Sub)) continue;
            for (Id id : {node.b, node.a}) {
                auto &product = nodes[id];
                if (id < pairPlan.start && consumer >= pairPlan.start) continue;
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
        if (node.uniform) a.bank = result; // The PA code addresses SA in the secondary stream.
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
    Bank result = Bank::Temp; // Bank of computed values in the stream being issued.

    void dotRows(Slot dst, Slot matrix, Slot vector, const Transform &t, unsigned rows, uint8_t internal = 0) {
        VpckSemantic pack;
        pack.dst = {Bank::Temp, uint8_t(124 + internal)};
        pack.src1 = pack.src2 = vector.pair();
        ++pack.src2.num;
        pack.dest_mask = t.vector.size() == 3 ? 7 : 15;
        pack.no_schedule = internal != 0;
        emit(pack);
        dot(dst, matrix, t.width, t.appendOne, rows, internal);
    }

    void dot(Slot dst, Slot matrix, unsigned width, bool appendOne, unsigned rows, uint8_t internal) {
        // The dot form shares VMAD's encoding. Bits 6..17 form one
        // 12-bit source swizzle, and mode 0 advances the matrix by four.
        VmadFields dot{};
        dot.control_bit_53 = false;
        dot.skip_invalid = true;
        dot.opcode2 = width == 4;
        dot.gpi0_num = internal;
        dot.no_schedule = internal != 0;
        dot.repeat_mode = rows == 1 ? 3 : 0;
        dot.write_mask = dst.mask();
        dot.dest_bank = dst.bank == Bank::Output ? 1 : dst.bank == Bank::PrimaryAttribute ? 2 : 0;
        dot.repeat_count = uint8_t(rows - 1);
        dot.dest_num = dst.pair().num;
        dot.src1_bank = matrix.bank == Bank::SecondaryAttribute ? 3 :
                        matrix.bank == Bank::PrimaryAttribute ? 2 : 0;
        dot.src1_num = matrix.pair().num;
        dot.gpi0_swizzle = appendOne ? 15 : 4;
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
                dotRows({result, base + j}, {Bank::SecondaryAttribute, t.transposed},
                        {matrix.bank, matrix.word + j}, t, 4);
        } else {
            dotRows({result, base}, matrix, vector, t, count);
        }
        for (unsigned j = 0; j < count; ++j) {
            auto &n = nodes[t.first + j];
            n.slot = {result, base + j};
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
                pack.dst = {Bank::PrimaryAttribute, uint8_t(t.transposed + j)};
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

    struct PairPlan {
        Id start = 0;
        unsigned normal = 0, point = 0;
        Slot light{}, scratch{}, unitNormal{}, unitDirection{};
        Lanes normalLanes, directionLanes;
    } pairPlan;

    // Match normalize(M * n) and normalize(L - T * p). The two transforms
    // must be independently ready, and none of the intermediate results
    // may escape the region. Keep all other expressions on the scalar path.
    void planDual() {
        const Normalization *normal = nullptr, *direction = nullptr;
        for (const auto &norm : normalizations) {
            const auto &v = norm.input;
            if (std::any_of(norm.output.begin(), norm.output.end(),
                            [&](Id id) { return !nodes[id].uses; })) continue;
            if (nodes[v[0]].op == Math::Transform && contiguous(v, 3)) {
                if (transforms[nodes[v[0]].a].width == 3) normal = &norm;
            } else if (nodes[v[0]].op == Math::Sub) {
                Slot light = nodes[nodes[v[0]].a].slot;
                if (light.bank != Bank::SecondaryAttribute || light.lane()) continue;
                Lanes position;
                for (unsigned j = 0; j < 3; ++j) {
                    const auto &n = nodes[v[j]];
                    if (n.op != Math::Sub || !consecutive(n.a, light, j)) break;
                    position.push_back(n.b);
                }
                if (position.size() == 3 && nodes[position[0]].op == Math::Transform &&
                    contiguous(position, 3)) direction = &norm;
            }
        }
        if (!normal || !direction) return;
        unsigned a = nodes[normal->input[0]].a;
        unsigned b = nodes[nodes[direction->input[0]].b].a;
        if (a == b) return;
        const auto &left = transforms[a], &right = transforms[b];
        Id start = std::min(left.first, right.first);
        for (auto t : {&left, &right}) {
            if (t->vector.size() > 4 || nodes[t->first].uniform ||
                nodes[t->matrix.front()].op != Math::Input ||
                nodes[t->matrix.front()].slot.bank != Bank::SecondaryAttribute ||
                t->vector.back() >= start || (t->matrix.size() == 16 && nodes[t->first + 3].uses))
                return;
        }
        std::map<Id, unsigned> local;
        Lanes work;
        for (auto norm : {normal, direction})
            work.insert(work.end(), norm->output.begin(), norm->output.end());
        while (!work.empty()) {
            Id id = work.back();
            work.pop_back();
            const auto &n = nodes[id];
            if (n.op == Math::Transform) continue;
            for (Id x : {n.a, n.b}) {
                if (!x || nodes[x].op == Math::Input) continue;
                if (!local[x]++) work.push_back(x);
            }
        }
        for (auto [id, count] : local)
            if (nodes[id].uses != count) return;

        // A primary attribute becomes available once all its readers have
        // issued. Copied varyings and the two packs below read before writes.
        Pool pa;
        std::fill(pa.busy.begin() + image.primary_register_count, pa.busy.end(), true);
        auto protect = [&](Id id) {
            auto &n = nodes[id];
            if (n.op == Math::Input && n.slot.bank == Bank::PrimaryAttribute)
                pa.busy[n.slot.word] = true;
        };
        for (unsigned j = 0; j < roots.size(); ++j)
            if (!copied.count(j & ~1u)) protect(roots[j]);
        for (Id id = start; id < nodes.size(); ++id) {
            const auto &n = nodes[id];
            if (!n.uses || n.op == Math::Input || n.op == Math::Literal) continue;
            if (n.op == Math::Transform) {
                if (n.a == a || n.a == b) continue;
                const auto &t = transforms[n.a];
                for (Id x : t.vector) protect(x);
                for (Id x : t.matrix) protect(x);
            } else {
                protect(n.a);
                protect(n.b);
            }
        }
        auto claim = [&](unsigned size) -> Slot {
            for (unsigned i = 0; i + size <= image.primary_register_count; i += 2) {
                auto first = pa.busy.begin() + i;
                if (std::any_of(first, first + size, [](bool used) { return used; })) continue;
                std::fill_n(first, size, true);
                return {Bank::PrimaryAttribute, i};
            }
            return {Bank::Invalid, 0};
        };
        Slot scratch = claim(1), unitNormal = claim(3), unitDirection = claim(3);
        if (scratch.bank == Bank::Invalid || unitNormal.bank == Bank::Invalid ||
            unitDirection.bank == Bank::Invalid) return;
        pairPlan = {start, a, b, nodes[nodes[direction->input.front()].a].slot,
                    scratch, unitNormal, unitDirection, normal->output, direction->output};
        for (auto [id, count] : local) nodes[id].uses = 0;
        transforms[a].live = transforms[b].live = false;
        for (unsigned j = 0; j < 3; ++j) {
            nodes[normal->output[j]].slot = {Bank::PrimaryAttribute, unitNormal.word + j};
            nodes[direction->output[j]].slot = {Bank::PrimaryAttribute, unitDirection.word + j};
            nodes[normal->output[j]].op = nodes[direction->output[j]].op = Math::Input;
        }
    }

    // A terminal (A * B) * position has no need for a persistent 16-word
    // matrix. Reserve three rows below the live position and keep the fourth
    // in i2 through its final dot. This also opens two independent loads.
    struct Projection {
        Transform *product = nullptr;
        Transform *result = nullptr;
    } projection;

    void planProjection() {
        if (!pairPlan.start) return;
        const auto &position = transforms[pairPlan.point].vector;
        if (position.size() != 4 || nodes[position.front()].op != Math::Transform) return;
        for (auto &t : transforms) {
            if (!t.live || t.vector != position || t.matrix.size() != 16 ||
                nodes[t.matrix.front()].op != Math::Transform) continue;
            auto &product = transforms[nodes[t.matrix.front()].a];
            if (product.vector.size() != 16 || product.first != t.matrix.front() ||
                nodes[product.matrix.front()].op != Math::Input ||
                nodes[product.matrix.front()].slot.bank != Bank::SecondaryAttribute ||
                std::any_of(t.matrix.begin(), t.matrix.end(),
                            [&](Id id) { return nodes[id].uses != 1; })) continue;
            bool terminal = true;
            for (unsigned j = 0; j < 4; ++j)
                terminal &= roots[j] == t.first + j && nodes[t.first + j].uses == 1;
            if (!terminal) continue;
            projection = {&product, &t};
            return;
        }
    }

    void emitProjection() {
        const auto &product = *projection.product;
        const Slot axes{Bank::SecondaryAttribute, product.transposed};
        const Slot rows = nodes[product.matrix.front()].slot;
        const Slot position = nodes[projection.result->vector.front()].slot;
        // The banked VMOVs overlap the inverse length and vector scaling.
        // Each reads the internal source before replacing it with a row.
        code.push_back(dual::rsqrtAndLoad(rows.word));
        code.push_back(dual::multiplyAndLoad(rows.word + 4));
        VmovSemantic save;
        save.dst = pairPlan.unitDirection.pair();
        save.src = {Bank::Temp, 62};
        save.dest_mask = 3;
        save.no_schedule = true;
        emit(save);
        ++save.dst.num;
        save.swizzle = 2;
        save.dest_mask = 1;
        emit(save);

        dot({Bank::Temp, 0}, axes, 4, false, 4, 0);
        dot({Bank::Temp, 4}, axes, 4, false, 4, 1);
        dotRows({Bank::Temp, 8}, axes, {rows.bank, rows.word + 8}, product, 4);
        dotRows({Bank::Temp, 124}, axes, {rows.bank, rows.word + 12}, product, 4);
        dotRows({Bank::Output, 0}, {Bank::Temp, 0}, position, *projection.result, 3);
        dot({Bank::Output, 3}, position, 4, false, 1, 2);
    }

    void emitDual() {
        const auto &p = pairPlan;
        // i2 stages each packed input. The two dot products leave i1
        // holding the normal and i0 holding the point.
        for (unsigned index : {p.normal, p.point}) {
            const auto &t = transforms[index];
            dotRows({Bank::Temp, index == p.normal ? 122u : 120u},
                    nodes[t.matrix.front()].slot, nodes[t.vector.front()].slot, t, 3, 2);
        }
        using namespace dual;
        code.push_back(loadAndSquare(p.light.word, p.scratch.word));
        VcompF32Semantic rsq;
        rsq.op = ComplexOp::Rsqrt;
        rsq.dst = rsq.src = p.scratch.pair();
        rsq.no_schedule = true;
        emit(rsq);
        code.push_back(scaleAndSubtract(p.scratch.word, p.unitNormal.word));
        auto scaleZ = [&](Slot dst, RegisterRef v, RegisterRef factor) {
            V32NmadSemantic mul;
            mul.dst = Slot{dst.bank, dst.word + 2}.pair();
            mul.dest_mask = 1;
            mul.src1 = v;
            mul.src2 = factor;
            mul.src1_swizzle = {{SwizzleChannel::Z, SwizzleChannel::W,
                                 SwizzleChannel::X, SwizzleChannel::X}};
            for (auto &c : mul.src2_swizzle.c) c = SwizzleChannel::X;
            mul.no_schedule = true;
            emit(mul);
        };
        scaleZ(p.unitNormal, {Bank::Temp, 61}, p.scratch.pair());

        // i2 now contains L - T*p. i0 can be reused for its squared
        // length and inverse length. No internal value crosses this block.
        dot({Bank::Temp, 120}, {Bank::Temp, 124}, 3, false, 1, 2);
        if (projection.product) {
            emitProjection();
            return;
        }
        rsq.dst = rsq.src = {Bank::Temp, 124};
        emit(rsq);
        V32NmadSemantic mul;
        mul.dst = p.unitDirection.pair();
        mul.dest_mask = 3;
        mul.src1 = {Bank::Temp, 62};
        mul.src2 = {Bank::Temp, 60};
        for (auto &c : mul.src2_swizzle.c) c = SwizzleChannel::X;
        emit(mul);
        scaleZ(p.unitDirection, mul.src1, mul.src2);
    }

    Id dualExp = 0;

    void planExpDot() {
        if (!pairPlan.start) return;
        // Look up the three products and two reductions without introducing
        // new graph nodes. All private intermediates must be single-use.
        auto lookup = [&](Math op, Id a, Id b) -> Id {
            auto it = cache.find({op, a, b});
            return it == cache.end() ? 0 : it->second;
        };
        Id terms[3]{};
        for (unsigned j = 0; j < 3; ++j) {
            Id x = pairPlan.normalLanes[j], y = pairPlan.directionLanes[j];
            terms[j] = lookup(Math::Mul, x, y);
            if (!terms[j]) terms[j] = lookup(Math::Mul, y, x);
            if (!terms[j] || nodes[terms[j]].uses != 1) return;
        }
        Id partial = lookup(Math::Add, terms[0], terms[1]);
        Id total = lookup(Math::Add, partial, terms[2]);
        if (!partial || nodes[partial].uses != 1 || !total || !nodes[total].uses ||
            nodes[total].slot.bank == Bank::Output) return;
        // Only scalar operations may follow. No later transform can clobber
        // the internal result before the power expression consumes it.
        Id barrier = pairPlan.start;
        for (const auto &t : transforms)
            if (t.live && &t != projection.product && &t != projection.result)
                barrier = std::max(barrier, t.first);
        for (Id id = barrier + 2; id < std::min({terms[0], terms[1], terms[2]}); ++id) {
            auto &n = nodes[id];
            if (n.op != Math::Exp || !n.uses || n.uniform || n.slot.bank == Bank::Output ||
                n.a != id - 1 || nodes[n.a].uses != 1 || nodes[n.a].op != Math::Mul) continue;
            dualExp = id;
            for (Id term : terms) nodes[term].uses = 0;
            nodes[partial].uses = 0;
            nodes[total].op = Math::Input;
            nodes[total].slot = pairPlan.scratch;
            return;
        }
    }

    void emitExpDot() {
        VpckSemantic pack;
        pack.dst = {Bank::Temp, 126};
        pack.src1 = pack.src2 = pairPlan.unitDirection.pair();
        ++pack.src2.num;
        pack.dest_mask = 7;
        emit(pack);
        code.push_back(dual::expAndDot(pairPlan.scratch.word, pairPlan.unitNormal.word));
    }

    // After the final matrix issue, order scalar work by its consumers,
    // independent of declaration order. Finish the exponent path before
    // consuming its paired dot, then drain higher color outputs first.
    Lanes issueOrder(bool setup) const {
        Lanes order;
        for (Id i = 1; i < nodes.size(); ++i) order.push_back(i);
        if (setup || !dualExp) return order;
        for (const auto &t : transforms)
            if (t.live && t.first >= pairPlan.start && &t != projection.product &&
                &t != projection.result) return order;
        order.resize(pairPlan.start); // includes the pair itself
        std::vector<bool> issued(nodes.size());
        auto visit = [&](Id root) {
            Lanes pending{root};
            while (!pending.empty()) {
                Id id = pending.back();
                pending.pop_back();
                if (id <= pairPlan.start) continue;
                const auto &n = nodes[id];
                if (n.uniform || n.op == Math::Input || n.op == Math::Transform) continue;
                if (issued[id]) continue;
                auto ready = [&](Id x) {
                    return x <= pairPlan.start || issued[x] || nodes[x].uniform ||
                           nodes[x].op == Math::Input || nodes[x].op == Math::Transform;
                };
                if (!ready(n.a) || !ready(n.b)) {
                    pending.push_back(id);
                    if (!ready(n.b)) pending.push_back(n.b);
                    if (!ready(n.a)) pending.push_back(n.a);
                    continue;
                }
                issued[id] = true;
                if (n.uses) order.push_back(id);
            }
        };
        visit(dualExp);
        for (auto it = outputs.rbegin(); it != outputs.rend(); ++it)
            for (Id id : stored.at(it->second).lanes) visit(id);
        return order;
    }

    // Specialize only a proven data-flow pattern. Rebuild the required
    // expressions against a private copy of the intern table: an expression
    // missing from the shader gets a new ID and cannot match an output.
    bool inverseLighting() {
        if (!projection.product || !dualExp || roots.size() < 12 ||
            image.primary_register_count < 12 || image.default_uniform_buffer_count > 101) return false;
        for (unsigned j = 12; j < roots.size(); ++j)
            if (!copied.count(j & ~1u)) return false;
        for (uint8_t index : {0, 1}) {
            auto it = outputs.find({6, index});
            if (it == outputs.end() || stored.at(it->second).rows != 3) return false;
        }

        const auto &p = pairPlan;
        const auto &normal = transforms[p.normal];
        const auto &point = transforms[p.point];
        const auto &world = transforms[nodes[point.vector.front()].a];
        const auto &product = *projection.product;
        if (!world.appendOne || world.matrix != point.matrix ||
            nodes[world.vector.front()].op != Math::Input ||
            nodes[normal.vector.front()].op != Math::Input ||
            nodes[world.vector.front()].slot.bank != Bank::PrimaryAttribute ||
            nodes[normal.vector.front()].slot.bank != Bank::PrimaryAttribute ||
            world.matrix.size() != 16 || nodes[world.matrix.front()].op != Math::Input ||
            normal.vector.size() != 3 || point.width != 4) return false;
        for (unsigned i = 0; i < 3; ++i)
            for (unsigned j = 0; j < 3; ++j)
                if (normal.matrix[i * (normal.matrix.size() == 9 ? 3 : 4) + j] !=
                    world.matrix[i * 4 + j]) return false;

        const Node &specular = nodes[roots[8]];
        if (specular.op != Math::Mul) return false;
        const Node &factor = nodes[specular.b];
        const Node &power = nodes[nodes[dualExp].a];
        if (factor.op != Math::Mul || factor.a != dualExp || power.op != Math::Mul) return false;
        Slot color = nodes[specular.a].slot;
        if (color.bank != Bank::SecondaryAttribute || color.lane()) return false;
        for (Id id : {power.b, factor.b})
            if (nodes[id].op != Math::Input || nodes[id].slot.bank != Bank::SecondaryAttribute)
                return false;
        unsigned literalBase = (image.default_uniform_buffer_count + 2) & ~1u;
        lighting::Layout l{nodes[world.matrix.front()].slot.word,
                           nodes[product.vector.front()].slot.word,
                           nodes[product.matrix.front()].slot.word,
                           p.light.word, color.word, nodes[power.b].slot.word,
                           nodes[factor.b].slot.word, literalBase,
                           nodes[normal.vector.front()].slot.word, nodes[world.vector.front()].slot.word};
        // Transposing in place must not overwrite a later uniform read.
        if (l.view == l.model || l.view == l.projection || l.light % 4 ||
            l.reciprocal() == l.minorZ()) return false;
        for (unsigned slot : {l.color, l.color + 1, l.color + 2, l.exponent, l.gain})
            if (slot >= l.view && slot < l.view + 16) return false;
        for (const auto &entry : uniforms) {
            const auto &uniform = entry.second;
            unsigned start = nodes[uniform.lanes.front()].slot.word;
            unsigned end = start + unsigned(uniform.lanes.size());
            if (start <= l.reciprocal() && end > l.reciprocal()) return false;
            if (start < l.view + 16 && end > l.view && uniform.lanes != product.vector) return false;
        }

        Graph g = *this;
        Id one = g.make(Math::Literal, 0x3f800000);
        Id neg = g.make(Math::Literal, 0xbf800000);
        Id zero = g.make(Math::Literal, 0);
        if (roots[7] != one || roots[11] != one) return false;
        Value view{4, product.vector};
        Id scale = g.mul(one, g.make(Math::Rcp, g.determinant(view)));
        Lanes eye, incident, reflected;
        for (unsigned i = 0; i < 3; ++i) {
            Value minor{3, {}};
            for (unsigned col = 0; col < 3; ++col)
                for (unsigned row = 0; row < 4; ++row)
                    if (row != i) minor.lanes.push_back(view.at(col, row));
            Id cofactor = g.determinant(minor);
            if (i != 1) cofactor = g.mul(cofactor, neg);
            eye.push_back(g.make(Math::Sub, g.mul(cofactor, scale), point.vector[i]));
            incident.push_back(g.mul(p.directionLanes[i], neg));
        }
        Id length = g.make(Math::Rsqrt, g.sum(eye, eye));
        for (Id &x : eye) x = g.mul(x, length);
        Id cosine = g.sum(incident, p.normalLanes);
        Id twice = g.make(Math::Add, cosine, cosine);
        for (unsigned i = 0; i < 3; ++i)
            reflected.push_back(g.make(Math::Sub, incident[i], g.mul(twice, p.normalLanes[i])));
        Id highlight = g.make(Math::Max, g.sum(reflected, eye), zero);
        if (g.make(Math::Log, highlight) != power.a) return false;
        Id diffuse = g.make(Math::Max, g.sum(p.normalLanes, p.directionLanes), zero);
        for (unsigned i = 0; i < 3; ++i) {
            if (nodes[roots[8 + i]].op != Math::Mul) return false;
            Id channel = nodes[roots[8 + i]].a;
            if (!consecutive(channel, color, i) || g.mul(channel, diffuse) != roots[4 + i] ||
                g.mul(channel, specular.b) != roots[8 + i]) return false;
        }

        // Pad to a pair boundary with room for minorZ. Indices in
        // container 19 are relative to the first literal, not SA zero.
        image.default_uniform_buffer_count = literalBase;
        containers.front().size_in_f32 = uint16_t(literalBase);
        literals = {{0, 0x3f800000}, {1, 0xbf800000}, {2, 0x40000000}};
        image.data_buffer_count = uint32_t(literals.size());
        image.temp_register_count = 16;
        image.secondary_register_count = uint16_t(l.minorX() + 1);
        lighting::Secondary setup{{secondary}};
        setup.translationMinors(l);
        setup.determinant(l);
        setup.transpose(l);
        lighting::Primary vertex{{code}};
        vertex.eye(l);
        vertex.directions(l);
        vertex.projectRows(l);
        vertex.shade(l);
        vertex.clip(l);
        return true;
    }

    // Return true when the selected profile also emits the final outputs.
    bool schedule() {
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
        planDual();
        planProjection();
        planExpDot();
        if (inverseLighting()) return true;
        fuseProducts();
        for (bool setup : {true, false}) {
            Pool pool;
            result = setup ? Bank::PrimaryAttribute : Bank::Temp;
            if (setup) {
                if (image.secondary_register_count) pool.take(image.secondary_register_count);
                code.swap(secondary);
            }
            if (!setup && projection.product) pool.take(12);
            auto release = [&](Id id) {
                if (id && !--nodes[id].uses && nodes[id].slot.bank == result &&
                    nodes[id].slot.word < pool.busy.size())
                    pool.busy[nodes[id].slot.word] = false;
            };
            Slot last{};
            auto order = issueOrder(setup);
            for (size_t pos = 0; pos < order.size(); ++pos) {
                Id id = order[pos];
                auto &n = nodes[id];
                if (!setup && id == pairPlan.start) {
                    emitDual();
                    if (projection.product) {
                        std::fill_n(pool.busy.begin(), 12, false);
                        for (Id x : projection.result->vector) release(x);
                    }
                    for (unsigned index : {pairPlan.normal, pairPlan.point}) {
                        for (Id x : transforms[index].vector) release(x);
                        for (Id x : transforms[index].matrix) release(x);
                    }
                }
                if (n.uniform != setup || n.op == Math::Literal || n.op == Math::Input) continue;
                if (n.op == Math::Transform) {
                    auto &t = transforms[n.a];
                    if (id != t.first || !t.live || &t == projection.product ||
                        &t == projection.result) continue;
                    emitTransform(t, pool);
                    for (Id x : t.vector) release(x);
                    for (Id x : t.matrix) release(x);
                } else {
                    if (!n.uses) continue;
                    if (!setup && pos + 1 < order.size() && order[pos + 1] == id + 1 && outputProductPair(id)) {
                        release(n.a);
                        release(n.b);
                        id = order[++pos];
                        release(nodes[id].a);
                        release(nodes[id].b);
                        continue;
                    }
                    if (id == dualExp || id + 1 == dualExp) n.slot = {Bank::Temp, 120}; // i0
                    else if (n.slot.bank != Bank::Output) n.slot = {result, pool.take()};
                    if (id == dualExp) {
                        emitExpDot();
                        release(n.a);
                        continue;
                    }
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
                    if (n.uniform && n.slot.bank == result) n.slot.bank = Bank::SecondaryAttribute;
            } else image.temp_register_count = pool.high;
        }
        return false;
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
