#include "listing.hpp"
#include "cg.hpp"
#include <sstream>
#include "math_patterns.hpp"
#include <set>
#include <algorithm>
#include <array>
#include <optional>
#include <tuple>
#include <charconv>
#include <iostream>
#include <map>
#include <string_view>

constexpr const char* varying_names[] = {"unknown", "POSITION", "COLOR", "FOG", "TEXCOORD",
                                     "PSIZE", "POINTCOORD", "CLIP"};

std::string varying_name(const GxpBinding& b) {
    std::string name = varying_names[b.varying];
    if (b.varying == GXP_VARYING_COLOR || b.varying == GXP_VARYING_TEXCOORD ||
        b.varying == GXP_VARYING_CLIP) name += std::to_string(b.varying_index);
    return name;
}

const char* expression(const GxpValue& v) {
    if (v.kind == GXP_VALUE_ABS) return "abs";
    if (v.kind == GXP_VALUE_NEGATE) return "neg";
    switch (v.opcode) {
    case GXP_OP_VMOV: case GXP_OP_VPCK: return v.format == GXP_FMT_F16 ? "half" : "float";
    case GXP_OP_VMUL: case GXP_OP_FMUL: return "mul";
    case GXP_OP_VADD: case GXP_OP_FADD: return "add";
    case GXP_OP_VMAD: case GXP_OP_FMAD: case GXP_OP_VMAD2:
    case GXP_OP_VMAD3: case GXP_OP_VMAD4: return "mad";
    case GXP_OP_VDP: case GXP_OP_VDP3: case GXP_OP_VDP4: case GXP_OP_VSSQ:
        return v.argument_count == 6 ? "dot3" : "dot4";
    case GXP_OP_VMIN: return "min";
    case GXP_OP_VMAX: return "max";
    case GXP_OP_VFRC: case GXP_OP_FSUBFLR: return "fract";
    case GXP_OP_VRCP: case GXP_OP_FRCP: return "rcp";
    case GXP_OP_VRSQ: case GXP_OP_FRSQ: return "rsqrt";
    case GXP_OP_VLOG: case GXP_OP_FLOG: return "log2";
    case GXP_OP_VEXP: case GXP_OP_FEXP: return "exp2";
    default: return "unknown";
    }
}

namespace {
struct Reference {
    std::string base;
    unsigned width = 1, lane = 0;
};

std::string identifier(const GxpBinding& b, std::size_t index) {
    std::string name;
    for (const char* p = b.parameter.name; *p; ++p) {
        if (name.size() == 128) return "param_" + std::to_string(index);
        const bool valid = (*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') ||
                           (*p >= '0' && *p <= '9') || *p == '_' || *p == '.';
        if (!valid) return "param_" + std::to_string(index);
        name += *p;
    }
    return name.empty() ? "param_" + std::to_string(index) : name;
}

std::string literal(float value) {
    char buf[64];
    auto result = std::to_chars(buf, buf + sizeof buf, value);
    std::string s(buf, result.ptr);
    if (s.find_first_not_of("-0123456789") == std::string::npos) s += ".0";
    return s;
}

std::string type(GxpFormat format, unsigned width) {
    std::string t = format == GXP_FMT_F16 ? "half" : "float";
    if (width > 1) t += std::to_string(width);
    return t;
}

// Decrement operators do not exist here, but two minus signs would read as one.
std::string negated(const std::string& value) {
    return value.starts_with('-') ? value.substr(1) : "-" + value;
}

// Combine consecutive lanes from one vector into a single swizzle.
std::string pack(const std::vector<Reference>& refs, const uint32_t* ids,
                 unsigned width, GxpFormat format) {
    std::string args;
    unsigned parts = 0;
    for (unsigned i = 0; i < width;) {
        const auto& r = refs[ids[i++]];
        if (parts++) args += ", ";
        args += r.base;
        if (r.width == 1) continue;
        std::string mask(1, "xyzw"[r.lane]);
        while (i < width && refs[ids[i]].base == r.base && refs[ids[i]].width == r.width)
            mask += "xyzw"[refs[ids[i++]].lane];
        if (mask != std::string_view("xyzw", r.width)) args += "." + mask;
    }
    return parts == 1 ? args : type(format, width) + "(" + args + ")";
}

unsigned group_width(const std::vector<GxpValue>& nodes, std::size_t start) {
    const auto& first = nodes[start];
    if (first.argument_count > 3) return 1; // reductions
    unsigned n = 1;
    for (; n < 4 && start + n < nodes.size(); ++n) {
        const auto& v = nodes[start + n];
        if (v.kind != first.kind || v.opcode != first.opcode || v.format != first.format ||
            v.stream != first.stream || v.instruction != first.instruction ||
            v.binding != first.binding || v.component != first.component + n ||
            v.argument_count != first.argument_count) break;
        for (unsigned j = 0; j < v.argument_count; ++j)
            if (v.arguments[j] > start) return n;
    }
    return n;
}

std::string operation(const std::vector<GxpValue>& nodes, std::size_t start,
                      const std::vector<Reference>& refs, unsigned width,
                      bool cg, const listing::VectorOp* vector = nullptr) {
    const auto& v = nodes[start];
    if (v.argument_count > 3) {
        unsigned n = v.argument_count / 2;
        return "dot(" + pack(refs, v.arguments, n, v.format) + ", " +
               pack(refs, v.arguments + n, n, v.format) + ")";
    }
    std::string op = expression(v);
    std::string args[3];
    bool has_vector = false;
    for (unsigned j = 0; j < v.argument_count; ++j) {
        uint32_t ids[4];
        for (unsigned k = 0; k < width; ++k)
            ids[k] = vector ? vector->operands[j][k] : nodes[start + k].arguments[j];
        auto format = ids[0] ? nodes[ids[0] - 1].format : v.format;
        // A single scalar broadcasts through a vector arithmetic operator.
        // Keep an explicit vector if every operand is a broadcast.
        bool scalar = (op == "mul" || op == "add") && (has_vector || j == 0) &&
                      std::all_of(ids, ids + width, [&](auto id) { return id == ids[0]; });
        args[j] = pack(refs, ids, scalar ? 1 : width, format);
        if (!scalar) has_vector = true;
    }
    if (op == "mul") return args[0] + " * " + args[1];
    if (op == "add") return args[0] + " + " + args[1];
    if (op == "neg") return negated(args[0]);
    if (op == "fract" && v.argument_count == 2) {
        // The hardware subtracts the floor of the second operand.
        if (args[0] == args[1]) return (cg ? "frac(" : "fract(") + args[0] + ")";
        return "(" + args[0] + " - floor(" + args[1] + "))";
    }
    if (cg && op == "rcp") return "(1.0 / " + args[0] + ")";
    if (cg && op == "mad") return "(" + args[0] + " * " + args[1] + " + " + args[2] + ")";
    if (op == "half" || op == "float") op = type(v.format, width);
    for (unsigned j = 1; j < v.argument_count; ++j) args[0] += ", " + args[j];
    return op + "(" + args[0] + ")";
}
// A reflected array alone does not establish matrix use. Require ordered
// components of a row (or the same component of consecutive rows).
struct Slice {
    uint32_t binding;
    unsigned index;
};

using Values = std::vector<GxpValue>;
using Bindings = std::vector<GxpBinding>;
using Lanes = std::array<uint32_t, 4>;

std::optional<Slice> slice(const Values& nodes, const Bindings& resources,
                           const uint32_t* ids, unsigned n, bool column) {
    if (!ids[0]) return {};
    const auto& first = nodes[ids[0] - 1];
    if (first.kind != GXP_VALUE_INPUT) return {};
    const auto& b = resources[first.binding];
    if (b.kind != GXP_BIND_PARAMETER || b.parameter.category != GXP_CATEGORY_UNIFORM ||
        b.components < n || b.components > 4 || b.parameter.array_size < 3 ||
        b.parameter.array_size > 4) return {};
    unsigned index = column ? first.component : first.element;
    if (index >= 4) return {};
    for (unsigned k = 0; k < n; ++k) {
        if (!ids[k]) return {};
        const auto& v = nodes[ids[k] - 1];
        if (v.kind != GXP_VALUE_INPUT || v.format != GXP_FMT_F32 || v.binding != first.binding ||
            v.element != (column ? k : index) || v.component != (column ? index : k)) return {};
    }
    return Slice{first.binding, index};
}

struct Product {
    std::string left, right;
    Lanes vector{};
    unsigned rows, columns;
    std::array<uint32_t, 16> results{};
    std::string name{};
    bool truncate = false;
};

bool dot(const GxpValue& v) {
    return v.kind == GXP_VALUE_OPERATION && v.format == GXP_FMT_F32 &&
           (v.argument_count == 6 || v.argument_count == 8) &&
           (v.opcode == GXP_OP_VDP || v.opcode == GXP_OP_VDP3 || v.opcode == GXP_OP_VDP4);
}

struct Names {
    std::set<std::string> used;
    std::map<std::string, unsigned> counters;

    std::string make(std::string stem) {
        auto& serial = counters[stem];
        for (;;) {
            ++serial;
            auto name = serial == 1 ? stem : stem + std::to_string(serial);
            if (used.insert(name).second) return name;
        }
    }
};

// Derive a readable suffix only from a consistent sequence of input lanes.
std::string input_label(const Values& nodes, const Bindings& resources, const Lanes& ids) {
    if (!ids[0]) return {};
    const auto& first = nodes[ids[0] - 1];
    if (first.kind != GXP_VALUE_INPUT) return {};
    const auto& b = resources[first.binding];
    if (b.kind != GXP_BIND_PARAMETER || b.parameter.array_size != 1) return {};
    for (unsigned k = 0; k < 3; ++k) {
        if (!ids[k]) return {};
        const auto& v = nodes[ids[k] - 1];
        if (v.kind != GXP_VALUE_INPUT || v.binding != first.binding || v.component != k) return {};
    }
    auto name = identifier(b, first.binding);
    name = name.substr(name.find_last_of('.') + 1);
    if (name.empty() || name.size() > 32) return {};
    if (name[0] >= 'a' && name[0] <= 'z') name[0] -= 'a' - 'A';
    return name;
}

std::string operation_name(const GxpValue& v) {
    std::string op = expression(v);
    if (op == "mul") return "product";
    if (op == "mad") return "weightedSum";
    if (op == "add") return "sum";
    if (op == "neg") return "negated";
    if (op == "dot3" || op == "dot4") return "dotProduct";
    return op + "Result";
}

// Index complete products by the earliest result. Shared vector inputs
// necessarily precede that result, even for interleaved instruction streams.
std::map<uint32_t, Product> products(const Values& nodes, const Bindings& resources,
                                     const std::vector<bool>& live, Names& names, cg::Interface* target) {
    std::map<uint32_t, Product> plan;
    using Pair = std::pair<uint32_t, uint32_t>;
    std::map<Pair, std::array<uint32_t, 16>> grids;
    for (uint32_t id = 1; id <= nodes.size(); ++id) {
        const auto& v = nodes[id - 1];
        if (!live[id] || !dot(v)) continue;
        unsigned n = v.argument_count / 2;
        auto row = slice(nodes, resources, v.arguments, n, false);
        auto col = slice(nodes, resources, v.arguments + n, n, true);
        if (!row || !col) continue;
        const auto& a = resources[row->binding];
        const auto& b = resources[col->binding];
        if (a.components != n || a.parameter.array_size != n ||
            b.components != n || b.parameter.array_size != n) continue;
        grids[{row->binding, col->binding}][row->index * n + col->index] = id;
    }
    // Record the provenance of each computed row so a following vector
    // multiply can consume the product without expanding it back into dots.
    std::map<Lanes, Slice> computed;
    for (const auto& [pair, grid] : grids) {
        auto [a, b] = pair;
        unsigned n = resources[a].components;
        auto first = *std::min_element(grid.begin(), grid.begin() + n * n);
        if (!first) continue;
        plan[first] = {identifier(resources[a], a), identifier(resources[b], b), {}, n, n, grid};
        if (target) {
            target->matrices.insert(a);
            target->matrices.insert(b);
        }
        plan[first].name = names.make("matrixProduct");
        for (unsigned r = 0; r < n; ++r) {
            Lanes row{};
            std::copy_n(grid.begin() + r * n, n, row.begin());
            computed[row] = {first, r};
        }
    }

    using Key = std::tuple<bool, uint32_t, unsigned, Lanes>;
    std::map<Key, Lanes> vectors;
    for (uint32_t id = 1; id <= nodes.size(); ++id) {
        const auto& v = nodes[id - 1];
        if (!live[id] || !dot(v)) continue;
        unsigned n = v.argument_count / 2;
        for (unsigned side : {0u, n}) {
            auto matrix = v.arguments + side;
            auto other = v.arguments + (n - side);
            auto row = slice(nodes, resources, matrix, n, false);
            bool derived = !row;
            if (derived) {
                Lanes key{};
                std::copy_n(matrix, n, key.begin());
                auto it = computed.find(key);
                if (it == computed.end()) continue;
                row = it->second;
            }
            if (slice(nodes, resources, other, n, true)) break;
            Lanes args{};
            std::copy_n(other, n, args.begin());
            vectors[{derived, row->binding, n, args}][row->index] = id;
            break;
        }
    }
    for (const auto& [key, ids] : vectors) {
        const auto& [derived, binding, n, args] = key;
        unsigned rows = ids[3] ? 4 : 3;
        auto first = *std::min_element(ids.begin(), ids.begin() + rows);
        if (!first) continue;
        auto name = derived ? plan.at(binding).name : identifier(resources[binding], binding);
        if (target && !derived) target->matrices.insert(binding);
        // Three full dot4 rows are the xyz prefix of a float4 transform.
        bool truncate = target && rows == 3 && n == 4 &&
                        (derived || resources[binding].parameter.array_size == 4);
        bool full = derived ? rows == n : rows == resources[binding].parameter.array_size &&
                                           n == resources[binding].components;
        if (!truncate && !full) {
            auto args = name;
            if (target) {
                args.clear();
                for (unsigned r = 0; r < rows; ++r) {
                    if (r) args += ", ";
                    args += name + "[" + std::to_string(r) + "]." + std::string("xyzw", n);
                }
            }
            name = "float" + std::to_string(rows) + "x" + std::to_string(n) + "(" + args + ")";
        }
        Product p{name, {}, args, rows, n};
        p.truncate = truncate;
        std::copy_n(ids.begin(), rows, p.results.begin());
        plan[first] = p;
    }
    return plan;
}

// Recover a translated origin only from the first three entries of one
// inverse matrix's last column. Other rows and swizzles stay explicit.
std::optional<uint32_t> translated_origin(const listing::Call& call,
        const std::map<uint32_t, listing::Call>& calls, const Bindings& resources) {
    if (call.function != listing::Function::Normalize || call.width != 3 ||
        !call.right[0] || call.negateLeft) return {};
    uint32_t binding = 0;
    for (unsigned k = 0; k < 3; ++k) {
        auto it = calls.find(call.left[k]);
        if (it == calls.end()) return {};
        const auto& cell = it->second;
        if (cell.function != listing::Function::InverseElement || cell.row != k ||
            cell.column != 3 || (k && cell.binding != binding)) return {};
        binding = cell.binding;
    }
    if (resources[binding].components != 4 || resources[binding].parameter.array_size != 4)
        return {};
    return binding;
}

struct ScaledPower {
    uint32_t power, scale;
    Lanes color;
};

// In fast-math vertex code the compiler can fold the uniform scale into
// the vector before the final power is available. Only regroup an unshared
// F32 product with a scalar uniform and a complete uniform vector.
std::optional<ScaledPower> scaled_power(const listing::VectorOp& inner,
        const listing::VectorOp& outer, const Values& nodes, const Bindings& bindings,
        const std::map<uint32_t, listing::Call>& calls) {
    if (inner.width != outer.width || inner.width < 2 ||
        std::string_view(expression(nodes[inner.results[0] - 1])) != "mul" ||
        std::string_view(expression(nodes[outer.results[0] - 1])) != "mul") return {};
    auto broadcast = [&](const Lanes& lanes) {
        return std::all_of(lanes.begin(), lanes.begin() + inner.width,
                           [&](auto id) { return id == lanes[0]; });
    };
    auto uniform = [&](uint32_t id, unsigned width) {
        const auto& v = nodes[id - 1];
        if (v.kind != GXP_VALUE_INPUT || v.component != 0) return false;
        const auto& b = bindings[v.binding];
        return b.kind == GXP_BIND_PARAMETER && b.parameter.category == GXP_CATEGORY_UNIFORM &&
               b.parameter.array_size == 1 && b.components == width;
    };
    unsigned side = outer.operands[0] == inner.results ? 1 : 0;
    const auto& factor = outer.operands[side];
    auto call = calls.find(factor[0]);
    if (outer.operands[1-side] != inner.results || !broadcast(factor) ||
        call == calls.end() || call->second.function != listing::Function::Power) return {};
    unsigned scalar = broadcast(inner.operands[0]) ? 0 : 1;
    const auto& scale = inner.operands[scalar];
    const auto& color = inner.operands[1-scalar];
    if (!broadcast(scale) || !uniform(scale[0], 1) || !uniform(color[0], inner.width)) return {};
    for (unsigned i = 1; i < inner.width; ++i) {
        const auto& lane = nodes[color[i] - 1];
        if (lane.kind != GXP_VALUE_INPUT || lane.component != i ||
            lane.binding != nodes[color[0] - 1].binding) return {};
    }
    return ScaledPower{factor[0], scale[0], color};
}
} // namespace

static bool render(const GxpProgram& program, std::vector<GxpValue>& nodes,
                      const Bindings& original, std::ostream& stream, cg::Interface* target) {
    std::ostringstream out;
    auto count = nodes.size();
    std::vector<uint32_t> scratch(count);
    if (gxp_simplify_values(nodes.data(), &count, scratch.data(), count) != GXP_SUCCESS)
        return false;
    nodes.resize(count);
    if (target && !target->prepare(program, nodes, original)) return false;
    const auto& resources = target ? target->bindings : original;
    const auto calls = listing::recognize(nodes, resources);
    std::vector<uint32_t> owner(count + 1);
    for (const auto& [first, call] : calls)
        for (auto result : call.results)
            if (result) owner[result] = first;
    std::vector<bool> live(count + 1);
    // Keep the sole consumer ID, or a sentinel for shared values.
    auto& consumer = scratch;
    consumer.assign(count + 1, 0);
    for (auto id = static_cast<uint32_t>(count); id; --id) {
        const auto& node = nodes[id - 1];
        if (node.kind == GXP_VALUE_OUTPUT || node.kind == GXP_VALUE_GAP) live[id] = true;
        if (!live[id]) continue;
        auto mark = [&](uint32_t arg) {
            if (!arg) return;
            live[arg] = true;
            auto& use = consumer[arg];
            use = use ? UINT32_MAX : id;
        };
        if (owner[id]) {
            live[owner[id]] = true;
            if (id != owner[id]) continue;
            const auto& call = calls.at(id);
            for (auto arg : call.left) mark(arg);
            for (auto arg : call.right) mark(arg);
        } else {
            for (unsigned j = 0; j < node.argument_count; ++j) mark(node.arguments[j]);
        }
    }
    const auto vectors = listing::vector_operations(nodes, calls, live, consumer, owner);
    auto feeds_output = [&](const uint32_t* ids, unsigned width) {
        auto first = consumer[ids[0]];
        if (!first || first > count || nodes[first - 1].kind != GXP_VALUE_OUTPUT ||
            group_width(nodes, first - 1) != width) return false;
        for (unsigned k = 1; k < width; ++k)
            if (consumer[ids[k]] != first + k) return false;
        return true;
    };
    std::map<uint32_t, std::string> samplers;
    Names names;
    for (std::size_t i = 0; i < resources.size(); ++i) {
        const auto& b = resources[i];
        if (b.kind == GXP_BIND_PARAMETER) {
            auto name = identifier(b, i);
            names.used.insert(name.substr(0, name.find('.')));
        }
        if (b.kind == GXP_BIND_PARAMETER && b.parameter.category == GXP_CATEGORY_SAMPLER)
            samplers.emplace(b.resource, identifier(b, i));
    }

    std::vector<Reference> refs(count + 1);
    refs[0].base = "?";
    const auto matrix = products(nodes, resources, live, names, target);
    std::map<uint32_t, std::string> inverses;
    std::map<Lanes, std::string> transformed;
    std::multimap<uint32_t, std::string> stores;
    std::map<uint32_t, ScaledPower> scales;
    std::map<std::string, GxpFormat> queries;
    bool outputs = false, partial = false;
    for (std::size_t i = 0; i < count;) {
        const auto& v = nodes[i];
        auto& ref = refs[i + 1];
        unsigned width = 1;
        if (!live[i + 1] || !ref.base.empty() || (owner[i + 1] && owner[i + 1] != i + 1)) {
            ++i;
            continue;
        }
        if (auto vec = vectors.find(i + 1); vec != vectors.end()) {
            const auto& op = vec->second;
            std::string rhs;
            if (auto scale = scales.find(i + 1); scale != scales.end()) {
                const auto& s = scale->second;
                rhs = refs[s.power].base + " * " + refs[s.scale].base + " * " +
                      pack(refs, s.color.data(), op.width, GXP_FMT_F32);
            } else if (target && program.stage == GXP_STAGE_VERTEX) {
                // vector_operations excludes shared lanes and records the
                // owning operation for each of the consumer's components.
                auto next = vectors.find(owner[consumer[op.results[0]]]);
                if (next != vectors.end() && feeds_output(next->second.results.data(), next->second.width)) {
                    if (auto scale = scaled_power(op, next->second, nodes, resources, calls)) {
                        scales.emplace(next->first, *scale);
                        ++i;
                        continue;
                    }
                }
            }
            if (rhs.empty()) rhs = operation(nodes, i, refs, op.width, target != nullptr, &op);
            if (!feeds_output(op.results.data(), op.width)) {
                auto name = names.make(operation_name(v));
                out << "    " << type(v.format, op.width) << " " << name << " = " << rhs << ";\n";
                rhs = name;
            }
            for (unsigned k = 0; k < op.width; ++k) refs[op.results[k]] = {rhs, op.width, k};
        } else if (auto match = calls.find(i + 1); match != calls.end()) {
            const auto& call = match->second;
            using listing::Function;
            if (call.function == Function::InverseElement) {
                const auto& b = resources[call.binding];
                auto& name = inverses[call.binding];
                if (name.empty()) {
                    name = names.make("inverseMatrix");
                    auto n = unsigned(b.components);
                    if (target) {
                        target->matrices.insert(call.binding);
                        target->inverses.insert(n);
                    }
                    auto fn = target ? "gxpInverse" + std::to_string(n) : "inverse";
                    out << "    float" << n << "x" << n << " " << name << " = " << fn << "("
                              << identifier(b, call.binding) << ");\n";
                }
                ref = {name + "[" + std::to_string(call.row) + "]", b.components, call.column};
            } else {
                bool normalize = call.function == Function::Normalize;
                bool reflect = call.function == Function::Reflect;
                auto fn = normalize ? "normalize" : reflect ? "reflect" : "pow";
                auto args = pack(refs, call.left.data(), call.width, GXP_FMT_F32);
                if (target) {
                    if (auto binding = translated_origin(call, calls, resources))
                        args = "float3(mul(" + inverses.at(*binding) + ", float4(0.0, 0.0, 0.0, 1.0)))";
                }
                auto label = input_label(nodes, resources, call.left);
                std::string stem = reflect ? "reflectedDirection" : "power";
                if (normalize) {
                    stem = "unitVector";
                    if (call.right[0] && !label.empty()) stem = "directionTo" + label;
                    else if (!call.right[0] && !label.empty()) stem = "unit" + label;
                    else if (!call.right[0] && transformed.contains(call.left))
                        stem = "unit" + transformed.at(call.left);
                }
                auto name = names.make(stem);
                if (call.negateLeft) args = negated(args);
                if (call.right[0])
                    args += std::string(normalize ? " - " : ", ") +
                            pack(refs, call.right.data(), call.width, GXP_FMT_F32);
                out << "    " << type(GXP_FMT_F32, call.width) << " " << name << " = "
                          << fn << "(" << args << ");\n";
                for (unsigned k = 0; k < call.width; ++k)
                    refs[call.results[k]] = {name, call.width, k};
            }
        } else if (auto it = matrix.find(i + 1); it != matrix.end()) {
            const auto& p = it->second;
            bool grid = !p.right.empty();
            auto rhs = grid ? p.right : pack(refs, p.vector.data(), p.columns, GXP_FMT_F32);
            auto name = "mul(" + p.left + ", " + rhs + ")";
            if (p.truncate) name = "float3(" + name + ")";
            if (grid || !feeds_output(p.results.data(), p.rows)) {
                auto label = input_label(nodes, resources, p.vector);
                if (!grid && !label.empty()) {
                    Lanes lanes{};
                    std::copy_n(p.results.begin(), p.rows, lanes.begin());
                    transformed[lanes] = label;
                }
                auto variable = grid ? p.name : names.make("transformed" + (label.empty() ? "Vector" : label));
                out << "    float" << p.rows;
                if (grid) out << "x" << p.columns;
                out << " " << variable << " = " << name << ";\n";
                name = variable;
            }
            for (unsigned r = 0; r < p.rows; ++r) {
                if (grid) {
                    auto row = name + "[" + std::to_string(r) + "]";
                    for (unsigned c = 0; c < p.columns; ++c)
                        refs[p.results[r * p.columns + c]] = {row, p.columns, c};
                } else refs[p.results[r]] = {name, p.rows, r};
            }
        } else if (v.kind == GXP_VALUE_GAP) {
            GxpInstruction inst{};
            auto code = v.stream == GXP_PRIMARY ? program.primary : program.secondary;
            if (gxp_disasm(code, v.stream, v.instruction, &inst) != GXP_SUCCESS) return false;
            out << "    // Unresolved " << (v.stream == GXP_PRIMARY ? "primary" : "secondary")
                      << "[" << v.instruction << "] " << inst.mnemonic << "\n";
            partial = true;
        } else if (v.kind == GXP_VALUE_INPUT) {
            const auto& b = resources[v.binding];
            ref = {target ? target->input_name(varying_name(b)) : "in." + varying_name(b),
                   b.components, v.component};
            if (b.kind == GXP_BIND_PARAMETER) {
                ref.base = identifier(b, v.binding);
                if (b.parameter.array_size > 1) ref.base += "[" + std::to_string(v.element) + "]";
            } else if (b.kind == GXP_BIND_TEXTURE_QUERY) {
                auto it = samplers.find(b.resource);
                auto name = it == samplers.end() ? "unit" + std::to_string(b.resource) : it->second;
                ref.base = target ? "tex2D(" + name + ", " + ref.base + ".xy)" :
                                    "sample(" + name + ", " + ref.base + ")";
                queries.emplace(ref.base, v.format);
                if (target && b.type == 1) ref.base = "half4(" + ref.base + ")";
            }
        } else if (v.kind == GXP_VALUE_CONSTANT) {
            ref.base = literal(v.constant);
        } else if (v.kind == GXP_VALUE_OUTPUT) {
            outputs = true;
            width = group_width(nodes, i);
            uint32_t ids[4];
            for (unsigned k = 0; k < width; ++k) {
                ids[k] = nodes[i + k].arguments[0];
                if (!ids[k]) partial = true;
            }
            const auto& b = resources[v.binding];
            auto rhs = pack(refs, ids, width, v.format);
            if (target && program.stage == GXP_STAGE_FRAGMENT) out << "    return " << rhs << ";\n";
            else {
                auto dest = (target ? "    OUT." : "    out.") + varying_name(b);
                if (width != b.components) dest += "." + std::string("xyzw").substr(v.component, width);
                auto store = dest + " = " + rhs + ";\n";
                if (target) {
                    // Position first, then independent varyings in producer order.
                    auto order = b.varying == GXP_VARYING_POSITION ? 0 : *std::max_element(ids, ids + width);
                    stores.emplace(order, store);
                } else out << store;
            }
        } else {
            width = group_width(nodes, i);
            for (unsigned k = 1; k < width; ++k)
                if (!live[i + 1 + k] || owner[i + 1 + k]) width = k;
            auto rhs = operation(nodes, i, refs, width, target != nullptr);
            // Limit expansion and retain typed boundaries for half arithmetic.
            uint32_t ids[4];
            for (unsigned k = 0; k < width; ++k) ids[k] = static_cast<uint32_t>(i + 1 + k);
            if ((v.opcode == GXP_OP_VPCK || v.opcode == GXP_OP_VMOV) && feeds_output(ids, width)) {
                for (unsigned k = 0; k < width; ++k) refs[ids[k]] = {rhs, width, k};
            } else if (width == 1 && consumer[i + 1] != UINT32_MAX && rhs.size() <= 48 &&
                v.format == GXP_FMT_F32) {
                std::string_view op = expression(v);
                ref.base = op == "mul" || op == "add" || op == "neg" ? "(" + rhs + ")" : rhs;
            } else {
                auto name = names.make(operation_name(v));
                out << "    " << type(v.format, width) << " " << name << " = " << rhs << ";\n";
                for (unsigned k = 0; k < width; ++k) refs[i + k + 1] = {name, width, k};
            }
        }
        i += width;
    }
    for (const auto& store : stores) out << store.second;
    // The hardware samples once per query. Name a result that is read again
    // instead of repeating the call at every use.
    auto text = out.str();
    std::string declarations;
    for (const auto& [query, format] : queries) {
        auto first = text.find(query);
        if (first == std::string::npos || text.find(query, first + query.size()) == std::string::npos) continue;
        auto wrapped = target && format == GXP_FMT_F16 ? "half4(" + query + ")" : query;
        auto name = names.make("texel");
        for (auto at = text.find(wrapped); at != std::string::npos; at = text.find(wrapped, at + name.size()))
            text.replace(at, wrapped.size(), name);
        declarations += "    " + type(format, 4) + " " + name + " = " + query + ";\n";
    }
    if (!target) stream << (program.stage == GXP_STAGE_VERTEX ? "vertex" : "fragment") << " {\n";
    stream << declarations << text;
    if (target) return outputs && !partial;
    if (!outputs) stream << "    // No reflected outputs\n";
    if (partial) stream << "    // Partial reconstruction\n";
    stream << "}\n";
    return true;
}

bool print_pseudocode(const GxpProgram& program, std::vector<GxpValue>& nodes,
                      const Bindings& resources) {
    return render(program, nodes, resources, std::cout, nullptr);
}

bool decompile_cg(const GxpProgram& program, std::vector<GxpValue>& nodes,
                  const Bindings& resources, std::string& source, std::string& error) {
    cg::Interface target;
    std::ostringstream body;
    source.clear();
    error.clear();
    if (!render(program, nodes, resources, body, &target)) {
        error = target.error.empty() ? "incomplete expression graph" : target.error;
        return false;
    }
    source = target.source(body.str());
    return true;
}
