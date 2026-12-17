#include "listing.hpp"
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
} // namespace

bool print_pseudocode(const GxpProgram& program, std::vector<GxpValue>& nodes,
                      const std::vector<GxpBinding>& resources) {
    auto count = nodes.size();
    std::vector<uint32_t> scratch(count);
    if (gxp_simplify_values(nodes.data(), &count, scratch.data(), count) != GXP_SUCCESS)
        return false;
    nodes.resize(count);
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
        if (v.kind == GXP_VALUE_GAP) {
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
        } else if ((v.kind == GXP_VALUE_NEGATE || v.kind == GXP_VALUE_ABS) &&
                   v.arguments[0] && nodes[v.arguments[0] - 1].kind == GXP_VALUE_INPUT) {
            // Keep short source modifiers inline without expanding expression trees.
            ref.base = operation(nodes, i, refs, 1);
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
            auto name = "v" + std::to_string(++temp);
            std::cout << "    " << type(v.format, width) << " " << name << " = "
                      << operation(nodes, i, refs, width) << ";\n";
            for (unsigned k = 0; k < width; ++k) refs[i + k + 1] = {name, width, k};
        }
        i += width;
    }
    if (!outputs) std::cout << "    // No reflected outputs\n";
    if (partial) std::cout << "    // Partial reconstruction\n";
    std::cout << "}\n";
    return true;
}
