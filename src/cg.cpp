#include "cg.hpp"
#include "listing.hpp"
#include <algorithm>
#include <cmath>
#include <map>
#include <sstream>
#include <string_view>

namespace cg {
namespace {
std::string type(unsigned storage, unsigned n) {
    std::string name = storage == 1 ? "half" : storage == 4 ? "int" : storage == 7 ? "bool" : "float";
    return n == 1 ? name : name + std::to_string(n);
}

// GXM parameter semantic numbers follow SceGxmParameterSemantic in VitaSDK.
std::string attribute_semantic(const GxpParameter& p, unsigned fallback) {
    static constexpr const char* semantics[] = {
        "ATTR", "ATTR", "BCOL", "BINORMAL", "BLENDINDICES", "BLENDWEIGHT",
        "COLOR", "DIFFUSE", "FOGCOORD", "NORMAL", "PSIZE", "POSITION",
        "SPECULAR", "TANGENT", "TEXCOORD"
    };
    if (p.semantic >= std::size(semantics)) return {};
    auto index = p.semantic ? unsigned(p.semantic_index) : fallback;
    std::string name = semantics[p.semantic];
    if (index || name == "ATTR" || name == "TEXCOORD" || name == "COLOR")
        name += std::to_string(index);
    return name;
}

std::string safe_name(const char* raw, bool attribute, std::set<std::string>& used,
                      std::map<std::string, unsigned>& suffixes) {
    std::string stem;
    for (const char* p = raw; *p && stem.size() < 64; ++p) {
        if (attribute && *p == '.') { stem.clear(); continue; }
        bool valid = (*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') ||
                     (*p >= '0' && *p <= '9');
        stem += valid ? *p : '_';
    }
    // Reserve type names such as float4 or int2x2, but keep words like interval.
    auto reserved = [&](std::string_view word) {
        if (!stem.starts_with(word)) return false;
        char next = stem.size() == word.size() ? '0' : stem[word.size()];
        return (next >= '0' && next <= '9') || next == '_';
    };
    constexpr std::string_view types[] = {"float", "half", "int", "bool", "fixed", "uint", "double"};
    if (stem.empty() || (stem.front() >= '0' && stem.front() <= '9') ||
        stem.starts_with("gxpSSA") || stem.starts_with("__") || stem.starts_with("sampler") ||
        std::any_of(std::begin(types), std::end(types), reserved))
        stem = "param_" + stem;
    auto& suffix = suffixes[stem];
    std::string name = stem;
    while (!used.insert(name).second) name = stem + "_" + std::to_string(++suffix + 1);
    return name;
}

// Keep cofactors in row order until transpose so the SDK can share minors.
void inverse_helper(std::ostream& out, unsigned n) {
    auto type = [](unsigned size) {
        return "float" + std::to_string(size) + "x" + std::to_string(size);
    };
    out << type(n) << " gxpInverse" << n << "(" << type(n) << " m)\n{\n"
        << "    " << type(n) << " cofactors = " << type(n) << "(\n";
    for (unsigned r = 0; r < n; ++r) for (unsigned c = 0; c < n; ++c) {
        out << "        " << ((r + c) % 2 ? "-" : "") << "determinant(" << type(n-1) << "(";
        bool comma = false;
        for (unsigned i = 0; i < n; ++i) {
            if (i == r) continue;
            if (comma) out << ", ";
            comma = true;
            out << "m[" << i << "].";
            for (unsigned j = 0; j < n; ++j)
                if (j != c) out << "xyzw"[j];
        }
        out << "))" << (r+1 == n && c+1 == n ? "\n" : ",\n");
    }
    out << "    );\n    return transpose(cofactors) * (1.0 / determinant(m));\n}\n\n";
}
} // namespace

bool Interface::prepare(const GxpProgram& program, const std::vector<GxpValue>& nodes,
                        const std::vector<GxpBinding>& resources) {
    vertex = program.stage == GXP_STAGE_VERTEX;
    bindings = resources;
    names.resize(bindings.size());
    widths.resize(bindings.size());
    auto fail = [&](std::string message) { error = message; return false; };
    for (const auto& v : nodes) {
        if (v.kind == GXP_VALUE_GAP) {
            GxpInstruction inst{};
            auto code = v.stream == GXP_PRIMARY ? program.primary : program.secondary;
            std::string where = v.stream == GXP_PRIMARY ? "primary" : "secondary";
            where += "[" + std::to_string(v.instruction) + "]";
            if (gxp_decode(code, v.stream, v.instruction, &inst) == GXP_SUCCESS)
                where += std::string(" ") + inst.mnemonic;
            return fail("unresolved instruction at " + where);
        }
        if (v.kind == GXP_VALUE_CONSTANT && !std::isfinite(v.constant))
            return fail("non-finite literal");
        if (v.kind == GXP_VALUE_OPERATION && std::string_view(expression(v)) == "unknown")
            return fail("unsupported expression at instruction " + std::to_string(v.instruction));
        for (unsigned j = 0; j < v.argument_count; ++j) {
            if (v.arguments[j]) continue;
            if (v.kind == GXP_VALUE_OUTPUT)
                return fail("unresolved output " + varying_name(bindings[v.binding]) + "." + "xyzw"[v.component]);
            return fail("unresolved operand");
        }
        if (v.kind == GXP_VALUE_INPUT || v.kind == GXP_VALUE_OUTPUT) {
            auto& width = widths[v.binding];
            if (v.kind == GXP_VALUE_OUTPUT && width != v.component)
                return fail("non-contiguous output lanes");
            width = std::max(width, unsigned(v.component) + 1);
        }
    }

    std::set<std::string> used = {
        "main", "IN", "OUT", "Input", "Output", "gxpInverse3", "gxpInverse4",
        "in", "out", "inout", "void", "return", "if", "else", "while", "do", "for",
        "true", "false", "uniform", "static", "const", "struct", "typedef", "register",
        "discard", "break", "continue", "inline", "switch", "case", "default", "extern",
        "matrix", "vector", "texture", "mul", "determinant", "transpose", "dot", "normalize", "pow",
        "asm", "class", "enum", "interface", "namespace", "template", "typedef", "union",
        "unsigned", "signed", "long", "short", "char", "volatile", "varying", "packed",
        "row_major", "column_major", "technique", "pass", "compile", "shared", "string",
        "reflect", "tex2D", "tex2Dbias", "tex2Dlod", "abs", "min", "max", "frac", "rsqrt", "exp2", "log2", "floor", "ddx", "ddy", "tex2Dgrad"
    };
    std::map<std::string, unsigned> suffixes;
    std::map<unsigned, unsigned> samplers;
    std::set<unsigned> dependent;
    for (const auto& row : bindings)
        if (row.kind == GXP_BIND_SAMPLER_WORD) dependent.insert(row.resource);
    std::map<std::string, unsigned> varyingWidths;
    std::map<std::string, unsigned> varyingTypes;
    std::set<std::string> semantics;
    // Wrapping a standalone attribute in Input changes the name reflected
    // by open-shacccg. Keep flat parameter lists flat across a round trip.
    const bool flat = vertex && std::none_of(bindings.begin(), bindings.end(), [](const auto& b) {
        return b.kind == GXP_BIND_PARAMETER && b.parameter.category == GXP_CATEGORY_ATTRIBUTE &&
               std::string_view(b.parameter.name).find('.') != std::string_view::npos;
    });
    unsigned attr = 0;
    for (unsigned i = 0; i < bindings.size(); ++i) {
        auto& b = bindings[i];
        if (b.kind != GXP_BIND_PARAMETER) continue;
        auto& p = b.parameter;
        bool attribute = p.category == GXP_CATEGORY_ATTRIBUTE;
        names[i] = safe_name(p.name, attribute, used, suffixes);
        if (p.category == GXP_CATEGORY_SAMPLER) {
            if (!samplers.emplace(b.resource, i).second) return fail("ambiguous sampler unit");
            if (dependent.contains(b.resource)) widths[i] = 1;
        } else if (widths[i]) {
            const bool word = (b.type == 4 || b.type == 7) && b.components == 1 && p.array_size == 1 && p.category == GXP_CATEGORY_UNIFORM;
            if ((b.type > 1 && !word) || !p.array_size || p.array_size > 256 || widths[i] > b.components)
                return fail("unsupported parameter layout for " + names[i]);
            if (attribute) {
                if (!vertex || p.array_size != 1) return fail("unsupported attribute " + names[i]);
                b.components = static_cast<uint8_t>(widths[i]);
                auto field = type(b.type, widths[i]) + " " + names[i];
                // An unannotated flat Cg parameter and explicit ATTR0 have
                // different GXM reflection records, even at the same PA slot.
                if (!flat || p.semantic) {
                    auto semantic = attribute_semantic(p, attr++);
                    if (semantic.empty() || !semantics.insert(semantic).second)
                        return fail("unsupported or duplicate semantic for " + names[i]);
                    field += " : " + semantic;
                }
                if (flat) {
                    if (!parameters.empty()) parameters += ", ";
                    parameters += field;
                } else {
                    inputs += "    " + field + ";\n";
                    names[i] = "IN." + names[i];
                }
            } else if (p.category != GXP_CATEGORY_UNIFORM)
                return fail("unsupported parameter " + names[i]);
        }
        p.name = names[i].c_str();
    }
    for (unsigned i = 0; i < bindings.size(); ++i) {
        auto& b = bindings[i];
        if (!widths[i] || b.kind == GXP_BIND_PARAMETER) continue;
        auto semantic = varying_name(b);
        if (b.type > 1 || b.varying == GXP_VARYING_UNKNOWN || widths[i] > b.components)
            return fail("unsupported varying " + semantic);
        if (b.kind == GXP_BIND_OUTPUT) {
            b.components = static_cast<uint8_t>(widths[i]);
            if (vertex) {
                if (b.varying != GXP_VARYING_POSITION && b.varying != GXP_VARYING_COLOR &&
                    b.varying != GXP_VARYING_TEXCOORD && b.varying != GXP_VARYING_POINT_SIZE)
                    return fail("unsupported vertex output " + semantic);
                outputs += "    " + type(b.type, widths[i]) + " " + semantic + " : " + semantic + ";\n";
                if (b.varying == GXP_VARYING_POSITION) result = "Output";
            } else {
                if (b.varying != GXP_VARYING_COLOR || b.varying_index || !result.empty())
                    return fail("unsupported fragment output " + semantic);
                result = type(b.type, widths[i]);
            }
        } else if (b.kind == GXP_BIND_TEXTURE_QUERY) {
            if (vertex || b.varying != GXP_VARYING_TEXCOORD || !samplers.contains(b.resource))
                return fail("unsupported texture query on unit " + std::to_string(b.resource));
            auto s = samplers.at(b.resource);
            if (b.resource >= 16 || bindings[s].cube || bindings[s].parameter.array_size != 1)
                return fail("only individual 2D samplers are supported");
            widths[s] = 1;
            varyingWidths[semantic] = std::max(varyingWidths[semantic], 2u);
        } else if (b.kind == GXP_BIND_INPUT) {
            if (vertex || (b.varying != GXP_VARYING_COLOR && b.varying != GXP_VARYING_TEXCOORD))
                return fail("unsupported fragment input " + semantic);
            if (!varyingTypes.emplace(semantic, b.type).second && varyingTypes.at(semantic) != b.type)
                return fail("conflicting types for " + semantic);
            varyingWidths[semantic] = std::max(varyingWidths[semantic], widths[i]);
        } else return fail("unsupported shader input");
    }
    for (auto& b : bindings)
        if (b.kind == GXP_BIND_INPUT && varyingWidths.contains(varying_name(b)))
            b.components = static_cast<uint8_t>(varyingWidths.at(varying_name(b)));
    // The SDK can schedule flat interpolators differently from struct
    // members. Keep the struct for texture queries and name collisions.
    const bool flatInputs = samplers.empty() &&
        std::none_of(varyingWidths.begin(), varyingWidths.end(),
                     [&](const auto& entry) { return used.contains(entry.first); });
    for (const auto& [semantic, width] : varyingWidths) {
        auto field = type(varyingTypes[semantic], width) + " " + semantic + " : " + semantic;
        if (flatInputs) {
            if (!parameters.empty()) parameters += ", ";
            parameters += field;
        } else inputs += "    " + field + ";\n";
    }
    if (result.empty()) return fail(vertex ? "missing position output" : "missing fragment color");
    return true;
}

std::string Interface::source(const std::string& body) const {
    std::ostringstream out;
    out << "// Reconstructed " << (vertex ? "vertex" : "fragment") << " shader\n";
    for (unsigned i = 0; i < bindings.size(); ++i) {
        const auto& b = bindings[i];
        if (!widths[i] || b.kind != GXP_BIND_PARAMETER) continue;
        auto& p = b.parameter;
        if (p.category == GXP_CATEGORY_SAMPLER)
            out << "uniform sampler2D " << names[i] << " : TEXUNIT" << b.resource << ";\n";
        if (p.category != GXP_CATEGORY_UNIFORM) continue;
        out << "uniform ";
        if (matrices.contains(i))
            out << "float" << p.array_size << "x" << unsigned(b.components) << " " << names[i];
        else {
            out << type(b.type, b.components) << " " << names[i];
            if (p.array_size > 1) out << "[" << p.array_size << "]";
        }
        out << ";\n";
    }
    out << "\n";
    for (unsigned n : inverses) inverse_helper(out, n);
    if (!inputs.empty()) out << "struct Input\n{\n" << inputs << "};\n\n";
    if (vertex) out << "struct Output\n{\n" << outputs << "};\n\n";
    out << result << " main(" << (inputs.empty() ? parameters : "Input IN") << ")";
    if (!vertex) out << " : COLOR";
    out << "\n{\n";
    if (vertex) out << "    Output OUT;\n";
    out << body;
    if (vertex) out << "    return OUT;\n";
    out << "}\n";
    return out.str();
}
} // namespace cg
