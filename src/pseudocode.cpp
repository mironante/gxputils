#include "listing.hpp"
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
    case GXP_OP_VFRC: return "fract";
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
                      const std::vector<Reference>& refs, unsigned width) {
    const auto& v = nodes[start];
    if (v.argument_count > 3) {
        unsigned n = v.argument_count / 2;
        return "dot(" + pack(refs, v.arguments, n, v.format) + ", " +
               pack(refs, v.arguments + n, n, v.format) + ")";
    }
    std::string args[3];
    for (unsigned j = 0; j < v.argument_count; ++j) {
        uint32_t ids[4];
        for (unsigned k = 0; k < width; ++k) ids[k] = nodes[start + k].arguments[j];
        auto format = ids[0] ? nodes[ids[0] - 1].format : v.format;
        args[j] = pack(refs, ids, width, format);
    }
    std::string op = expression(v);
    if (op == "mul") return args[0] + " * " + args[1];
    if (op == "add") return args[0] + " + " + args[1];
    if (op == "neg") return "-" + args[0];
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
};

bool dot(const GxpValue& v) {
    return v.kind == GXP_VALUE_OPERATION && v.format == GXP_FMT_F32 &&
           (v.argument_count == 6 || v.argument_count == 8) &&
           (v.opcode == GXP_OP_VDP || v.opcode == GXP_OP_VDP3 || v.opcode == GXP_OP_VDP4);
}

// Index complete products by the earliest result. Shared vector inputs
// necessarily precede that result, even for interleaved instruction streams.
std::map<uint32_t, Product> products(const Values& nodes, const Bindings& resources) {
    std::map<uint32_t, Product> plan;
    using Pair = std::pair<uint32_t, uint32_t>;
    std::map<Pair, std::array<uint32_t, 16>> grids;
    for (uint32_t id = 1; id <= nodes.size(); ++id) {
        const auto& v = nodes[id - 1];
        if (!dot(v)) continue;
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
    unsigned serial = 0;
    for (const auto& [pair, grid] : grids) {
        auto [a, b] = pair;
        unsigned n = resources[a].components;
        auto first = *std::min_element(grid.begin(), grid.begin() + n * n);
        if (!first) continue;
        plan[first] = {identifier(resources[a], a), identifier(resources[b], b), {}, n, n, grid};
        plan[first].name = "m" + std::to_string(++serial);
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
        if (!dot(v)) continue;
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
        if (derived ? rows != n : (rows != resources[binding].parameter.array_size ||
                                   n != resources[binding].components))
            name = "float" + std::to_string(rows) + "x" + std::to_string(n) + "(" + name + ")";
        Product p{name, {}, args, rows, n};
        std::copy_n(ids.begin(), rows, p.results.begin());
        plan[first] = p;
    }
    return plan;
}
} // namespace

bool print_pseudocode(const GxpProgram& program, std::vector<GxpValue>& nodes,
                      const std::vector<GxpBinding>& resources) {
    auto count = nodes.size();
    std::vector<uint32_t> scratch(count);
    if (gxp_simplify_values(nodes.data(), &count, scratch.data(), count) != GXP_SUCCESS)
        return false;
    nodes.resize(count);
    const auto matrix = products(nodes, resources);
    // Keep the sole consumer ID, or a sentinel for shared values.
    auto& consumer = scratch;
    consumer.assign(count + 1, 0);
    for (uint32_t id = 1; id <= count; ++id) {
        const auto& node = nodes[id - 1];
        for (unsigned j = 0; j < node.argument_count; ++j) {
            auto& use = consumer[node.arguments[j]];
            use = use ? UINT32_MAX : id;
        }
    }
    auto feeds_output = [&](const uint32_t* ids, unsigned width) {
        auto first = consumer[ids[0]];
        if (!first || first > count || nodes[first - 1].kind != GXP_VALUE_OUTPUT ||
            group_width(nodes, first - 1) != width) return false;
        for (unsigned k = 1; k < width; ++k)
            if (consumer[ids[k]] != first + k) return false;
        return true;
    };
    std::map<uint32_t, std::string> samplers;
    for (std::size_t i = 0; i < resources.size(); ++i) {
        const auto& b = resources[i];
        if (b.kind == GXP_BIND_PARAMETER && b.parameter.category == GXP_CATEGORY_SAMPLER)
            samplers.emplace(b.resource, identifier(b, i));
    }

    std::vector<Reference> refs(count + 1);
    refs[0].base = "?";
    unsigned temp = 0;
    bool outputs = false, partial = false;
    std::cout << (program.stage == GXP_STAGE_VERTEX ? "vertex" : "fragment") << " {\n";
    for (std::size_t i = 0; i < count;) {
        const auto& v = nodes[i];
        auto& ref = refs[i + 1];
        unsigned width = 1;
        if (!ref.base.empty()) { // Already defined by a matrix expression.
            ++i;
            continue;
        }
        if (auto it = matrix.find(i + 1); it != matrix.end()) {
            const auto& p = it->second;
            bool grid = !p.right.empty();
            auto rhs = grid ? p.right : pack(refs, p.vector.data(), p.columns, GXP_FMT_F32);
            auto name = "mul(" + p.left + ", " + rhs + ")";
            if (grid || !feeds_output(p.results.data(), p.rows)) {
                auto variable = grid ? p.name : "v" + std::to_string(++temp);
                std::cout << "    float" << p.rows;
                if (grid) std::cout << "x" << p.columns;
                std::cout << " " << variable << " = " << name << ";\n";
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
            std::cout << "    // Unresolved " << (v.stream == GXP_PRIMARY ? "primary" : "secondary")
                      << "[" << v.instruction << "] " << inst.mnemonic << "\n";
            partial = true;
        } else if (v.kind == GXP_VALUE_INPUT) {
            const auto& b = resources[v.binding];
            ref = {"in." + varying_name(b), b.components, v.component};
            if (b.kind == GXP_BIND_PARAMETER) {
                ref.base = identifier(b, v.binding);
                if (b.parameter.array_size > 1) ref.base += "[" + std::to_string(v.element) + "]";
            } else if (b.kind == GXP_BIND_TEXTURE_QUERY) {
                auto it = samplers.find(b.resource);
                auto name = it == samplers.end() ? "unit" + std::to_string(b.resource) : it->second;
                ref.base = "sample(" + name + ", " + ref.base + ")";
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
            std::cout << "    out." << varying_name(b);
            if (width != b.components) std::cout << "." << std::string_view("xyzw").substr(v.component, width);
            std::cout << " = " << pack(refs, ids, width, v.format) << ";\n";
        } else {
            width = group_width(nodes, i);
            auto rhs = operation(nodes, i, refs, width);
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
                auto name = "v" + std::to_string(++temp);
                std::cout << "    " << type(v.format, width) << " " << name << " = " << rhs << ";\n";
                for (unsigned k = 0; k < width; ++k) refs[i + k + 1] = {name, width, k};
            }
        }
        i += width;
    }
    if (!outputs) std::cout << "    // No reflected outputs\n";
    if (partial) std::cout << "    // Partial reconstruction\n";
    std::cout << "}\n";
    return true;
}
