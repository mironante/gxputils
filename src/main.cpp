#include "listing.hpp"
#include "compile.hpp"
#include "inspect.hpp"
#include <algorithm>
#include <cstdint>
#include <iterator>
#include <string_view>
#include "commands.hpp"
#include <cstdio>
#include <iostream>
#include <iomanip>
#include <vector>

namespace {
constexpr auto usage = "Usage: gxputils info FILE.gxp [--json]\n"
                       "       gxputils validate|bindings|ir|ssa|values|pseudocode|disasm|cfg FILE.gxp\n"
                       "       gxputils decompile FILE.gxp --target cg|glsl [-o NEW]\n"
                       "       gxputils decompile FILE.gxp --target spirv -o NEW.spv\n"
                       "       gxputils compile FILE.cg|.vert|.frag|.glsl|.spv --stage vertex|fragment -o NEW.gxp [--sdk-header]\n"
                       "       gxputils compare A.gxp B.gxp [--match file|streams|bindings] [--json]\n"
                       "       gxputils batch compile DIR -o NEW_DIR [--from cg|glsl|spirv] [--stage vertex|fragment] [--recursive] [--sdk-header]\n"
                       "       gxputils batch decompile DIR --target cg|glsl|spirv -o NEW_DIR [--recursive]\n"
                       "       gxputils cfg FILE.gxp --deps\n"
                       "       gxputils disasm FILE.gxp --expand-repeats\n"
                       "       gxputils --help | --version\n";

void print_name(const char* name) {
    for (unsigned char c : std::string_view(name))
        std::cout << (c >= 32 && c < 127 ? static_cast<char>(c) : '?');
}

constexpr const char* categories[] = {"attribute", "uniform", "sampler", "unknown", "uniform_buffer"};

void info(const GxpProgram& program) {
    std::cout << "GXP 1." << unsigned(program.bytes.data[5]) << " "
              << (program.stage == GXP_STAGE_VERTEX ? "vertex" : "fragment")
              << "\nProgram bytes: " << program.bytes.size
              << "\nPrimary instructions: " << program.primary.size / 8
              << "\nSecondary instructions: " << program.secondary.size / 8
              << "\nParameters: " << program.parameter_count << '\n';
    constexpr const char* types[] = {"float", "half", "c10", "uint32", "int32", "uint16", "int16",
                                     "uint8", "int8", "aggregate"};
    for (std::size_t i = 0; i < program.parameter_count; ++i) {
        GxpParameter p{};
        if (gxp_get_parameter(&program, i, &p) != GXP_SUCCESS) return;
        const auto category = static_cast<unsigned>(p.category);
        std::cout << "  " << (category < std::size(categories) ? categories[category] : "unknown") << " ";
        if (p.category == GXP_CATEGORY_ATTRIBUTE || p.category == GXP_CATEGORY_UNIFORM) {
            std::cout << (p.type < std::size(types) ? types[p.type] : "unknown");
            if (p.components > 1) std::cout << static_cast<unsigned>(p.components);
            if (p.array_size > 1) std::cout << "[" << p.array_size << "]";
            std::cout << " ";
        }
        print_name(p.name);
        std::cout << " (resource " << p.resource_index << ")\n";
    }
}

struct References {
    struct Counts { unsigned reads{}, writes{}; };
    Counts banks[2][GXP_BANK_SECONDARY + 1][256]{};

    void record(GxpStream stream, const GxpOperation& op) {
        const auto& dst = op.destination;
        if (dst.bank <= GXP_BANK_SECONDARY && dst.value < 256)
            ++banks[stream][dst.bank][dst.value].writes;
        for (unsigned j = 0; j < op.source_count; ++j) {
            const auto& src = op.sources[j];
            if (src.bank <= GXP_BANK_SECONDARY && src.value < 256)
                ++banks[stream][src.bank][src.value].reads;
        }
    }
};

void print_binding(const GxpBinding* b, void* context) {
    if (b->kind == GXP_BIND_PARAMETER) {
        const auto& p = b->parameter;
        std::cout << (p.category < std::size(categories) ? categories[p.category] : "unknown") << " ";
        print_name(p.name);
        if (p.category == GXP_CATEGORY_ATTRIBUTE && p.semantic) {
            constexpr const char* semantics[] = {"NONE", "ATTR", "BCOL", "BINORMAL", "BLENDINDICES",
                "BLENDWEIGHT", "COLOR", "DIFFUSE", "FOGCOORD", "NORMAL", "POINTSIZE", "POSITION",
                "SPECULAR", "TANGENT", "TEXCOORD"};
            if (p.semantic < std::size(semantics))
                std::cout << " " << semantics[p.semantic] << unsigned(p.semantic_index);
            else std::cout << " semantic=" << unsigned(p.semantic);
        } else if (p.category == GXP_CATEGORY_UNIFORM)
            std::cout << " buffer=" << unsigned(p.container) << " offset=" << b->resource;
        else if (p.category == GXP_CATEGORY_UNIFORM_BUFFER)
            std::cout << " buffer=" << b->resource;
        else if (p.category == GXP_CATEGORY_SAMPLER) {
            std::cout << " unit=" << b->resource << (b->cube ? " cube" : " 2D");
            if (b->access & 1) std::cout << " non-dependent";
            if (b->access & 2) std::cout << " dependent";
            std::cout << '\n';
            return;
        }
        if (b->access & 2) std::cout << " memory";
    } else if (b->kind == GXP_BIND_LITERAL) {
        std::cout << "literal 0x" << std::hex << b->literal_bits << std::dec;
    } else if (b->kind == GXP_BIND_SAMPLER_WORD) {
        std::cout << "sampler unit=" << b->resource << " word=" << unsigned(b->layout_word);
    } else {
        if (b->kind == GXP_BIND_TEXTURE_QUERY) std::cout << "texture query unit=" << b->resource << " via ";
        else std::cout << (b->kind == GXP_BIND_INPUT ? "input " : "output ");
        std::cout << varying_name(*b);
    }
    if (b->bank == GXP_BANK_NONE) {
        std::cout << " -> unresolved\n";
        return;
    }
    const char* prefix = b->bank == GXP_BANK_OUTPUT ? "o" : b->bank == GXP_BANK_PRIMARY ? "pa" : "sa";
    std::cout << " -> " << prefix << b->first;
    const auto end = std::uint64_t(b->first) + b->words;
    if (!b->words) std::cout << " (unknown span)";
    else if (b->words > 1) std::cout << ".." << prefix << end - 1;
    const auto& refs = *static_cast<const References*>(context);
    for (auto stream : {GXP_PRIMARY, GXP_SECONDARY}) {
        References::Counts total{};
        for (auto i = b->first; i < std::min<std::uint64_t>(end, 256); ++i) {
            const auto& hits = refs.banks[stream][b->bank][i];
            total.reads += hits.reads;
            total.writes += hits.writes;
        }
        if (total.reads || total.writes)
            std::cout << (stream == GXP_PRIMARY ? " primary" : " secondary")
                      << "(r=" << total.reads << ",w=" << total.writes << ")";
    }
    std::cout << '\n';
}

bool bindings(const GxpProgram& program) {
    References refs{};
    for (auto stream : {GXP_PRIMARY, GXP_SECONDARY}) {
        auto code = stream == GXP_PRIMARY ? program.primary : program.secondary;
        for (std::size_t pc = 0; pc < code.size / 8; ++pc) {
            GxpInstruction inst{};
            if (gxp_disasm(code, stream, pc, &inst) != GXP_SUCCESS) return false;
            if (inst.status == GXP_USSE_DECODED)
                for (unsigned k = 0; k < inst.operation_count; ++k) refs.record(stream, inst.operations[k]);
        }
    }
    std::cout << (program.stage == GXP_STAGE_VERTEX ? "Vertex" : "Fragment")
              << " bindings (encoded register references)\n";
    return gxp_visit_bindings(&program, print_binding, &refs) == GXP_SUCCESS;
}

bool values(const GxpProgram& program, std::string_view command,
            std::string_view target, const char* output) {
    std::size_t count = 0;
    if (gxp_reconstruct(&program, nullptr, 0, &count) != GXP_SUCCESS ||
        count > 128 * 1024 * 1024 / sizeof(GxpValue)) {
        std::cerr << "Unable to size value graph or graph exceeds 128 MiB\n";
        return false;
    }
    std::vector<GxpValue> nodes(count);
    if (gxp_reconstruct(&program, nodes.data(), count, &count) != GXP_SUCCESS) return false;
    std::vector<GxpBinding> resources;
    if (gxp_visit_bindings(&program, [](const GxpBinding* row, void* context) {
        static_cast<std::vector<GxpBinding>*>(context)->push_back(*row);
    }, &resources) != GXP_SUCCESS) return false;
    if (command == "pseudocode" || command == "decompile") {
        std::string source, error;
        if (structured_cg(program, nodes, resources, source, error)) {
            if (command == "pseudocode") {
                std::cout << source;
                return std::cout.good();
            }
            return export_shader(source, program.stage, target, output);
        }
        if (!error.empty() && command == "decompile") {
            std::cerr << "Cannot decompile to " << target << ": " << error << '\n';
            return false;
        }
    }
    if (command == "pseudocode") return print_pseudocode(program, nodes, resources);
    if (command == "decompile") {
        std::string source, error;
        if (!decompile_cg(program, nodes, resources, source, error)) {
            std::cerr << "Cannot decompile to " << target << ": " << error << '\n';
            return false;
        }
        return export_shader(source, program.stage, target, output);
    }

    // Follow output roots backwards without recursively duplicating expressions.
    std::vector<bool> used(count + 1);
    unsigned outputs = 0, gaps = 0;
    for (auto i = count; i > 0; --i) {
        const auto& v = nodes[i - 1];
        if (v.kind == GXP_VALUE_OUTPUT) { used[i] = true; ++outputs; }
        if (v.kind == GXP_VALUE_GAP) {
            GxpInstruction inst{};
            auto code = v.stream == GXP_PRIMARY ? program.primary : program.secondary;
            if (gxp_disasm(code, v.stream, v.instruction, &inst) != GXP_SUCCESS) return false;
            std::cout << "Unresolved " << (v.stream == GXP_PRIMARY ? "primary" : "secondary")
                      << "[" << v.instruction << "] " << inst.mnemonic << '\n';
            ++gaps;
        }
        if (used[i])
            for (unsigned j = 0; j < v.argument_count; ++j) used[v.arguments[j]] = true;
    }
    const auto reference = [&](std::uint32_t id) {
        if (!id) { std::cout << "?"; return; }
        const auto& v = nodes[id - 1];
        if (v.kind == GXP_VALUE_CONSTANT) std::cout << std::setprecision(9) << v.constant;
        else if (v.kind == GXP_VALUE_INPUT) {
            const auto& b = resources[v.binding];
            if (b.kind == GXP_BIND_PARAMETER) {
                print_name(b.parameter.name);
                if (b.parameter.array_size > 1) std::cout << "[" << v.element << "]";
            } else {
                if (b.kind == GXP_BIND_TEXTURE_QUERY) std::cout << "sample(unit" << b.resource << ", ";
                else std::cout << "in.";
                std::cout << varying_name(b);
                if (b.kind == GXP_BIND_TEXTURE_QUERY) std::cout << ")";
            }
            if (b.components > 1) std::cout << "." << "xyzw"[v.component];
        } else std::cout << "%" << id;
    };
    for (std::size_t i = 1; i <= count; ++i) {
        const auto& v = nodes[i - 1];
        if (!used[i] || v.kind == GXP_VALUE_INPUT || v.kind == GXP_VALUE_CONSTANT) continue;
        if (v.kind == GXP_VALUE_OUTPUT) {
            std::cout << "out.";
            std::cout << varying_name(resources[v.binding]);
            std::cout << "." << "xyzw"[v.component] << " = ";
            reference(v.arguments[0]);
            std::cout << '\n';
            continue;
        }
        std::cout << "%" << i << " = " << expression(v) << "(";
        for (unsigned j = 0; j < v.argument_count; ++j) {
            if (j) std::cout << ", ";
            reference(v.arguments[j]);
        }
        std::cout << ")" << (v.format == GXP_FMT_F16 ? " : f16" : " : f32") << '\n';
    }
    if (!outputs) std::cout << "No reflected output components\n";
    if (gaps || used[0]) std::cout << "Partial reconstruction\n";
    return true;
}

void disasm(const GxpProgram& program, GxpStream stream, bool expand) {
    const bool primary = stream == GXP_PRIMARY;
    const auto code = primary ? program.primary : program.secondary;
    if (!code.size) return;
    const auto start = code.data - program.bytes.data;
    std::cout << (primary ? "Primary" : "Secondary") << " (" << code.size / 8 << ")\n";
    std::size_t partial = 0, unknown = 0;
    GxpRepeatState state{};
    for (std::size_t i = 0; i < code.size / 8; ++i) {
        GxpInstruction inst{};
        if (gxp_disasm(code, stream, i, &inst) != GXP_SUCCESS) return;
        std::cout << std::hex << std::setfill('0') << std::setw(8) << start + 8 * i
                  << "  " << std::setw(16) << inst.word << std::dec << "  ";
        if (*inst.predicate) std::cout << '(' << inst.predicate << ") ";
        std::cout << inst.mnemonic;
        if (*inst.operands) std::cout << ' ' << inst.operands;
        const auto iterations = gxp_update_repeats(&state, &inst);
        if (iterations) std::cout << " slots(dst,src0,src1,src2)=";
        for (unsigned j = 0; j < iterations; ++j) {
            const auto& row = state.offsets[j];
            std::cout << '[' << row[0] << ',' << row[1] << ',' << row[2] << ',' << row[3] << ']';
        }
        if (inst.status == GXP_USSE_PARTIAL) {
            ++partial;
            std::cout << " ; partial";
        } else if (inst.status == GXP_USSE_UNKNOWN) {
            ++unknown;
            std::cout << " ; unknown";
        }
        std::cout << '\n';
        if (expand) {
            GxpRepeatRow rows[16];
            const auto count = gxp_repeat_registers(&state, &inst, stream, rows);
            if (!count && iterations) std::cout << "    register expansion unavailable\n";
            for (unsigned j = 0; j < count; ++j) {
                const auto& row = rows[j];
                std::cout << "    [" << j << "] dst=" << row.dst;
                if (*row.mask) std::cout << '.' << row.mask;
                if (*row.src0) std::cout << " src0=" << row.src0;
                if (*row.src1) std::cout << " src1=" << row.src1;
                if (*row.src2) std::cout << " src2=" << row.src2;
                std::cout << '\n';
            }
        }
    }
    std::cout << "Decoded " << code.size / 8 - partial - unknown << ", partial " << partial
              << ", unknown " << unknown << '\n';
}
void print_dependency(const GxpDependency* edge, void*) {
    std::cout << "    " << edge->writer << " -> " << edge->reader << " ";
    if (edge->source == UINT8_MAX) std::cout << "p" << edge->number;
    else std::cout << "op" << unsigned(edge->operation) << ".src" << unsigned(edge->source);
    if (edge->writer_block != edge->reader_block)
        std::cout << " (B" << edge->writer_block << " -> B" << edge->reader_block << ")";
    else if (edge->writer > edge->reader ||
             (edge->writer == edge->reader && edge->writer_iteration >= edge->reader_iteration))
        std::cout << " loop-carried";
    if (edge->source != UINT8_MAX) {
        std::cout << " lanes=";
        for (unsigned i = 0; i < 4; ++i)
            if (edge->lanes & (1u << i)) std::cout << "xyzw"[i];
    }
    if (edge->writer_iteration || edge->reader_iteration)
        std::cout << " iterations=" << unsigned(edge->writer_iteration) << "->" << unsigned(edge->reader_iteration);
    std::cout << '\n';
}

bool cfg(GxpBytes code, GxpStream stream, bool deps) {
    if (!code.size) return true;
    std::vector<GxpBasicBlock> blocks(code.size / 8);
    std::size_t count = 0;
    if (auto result = gxp_control_flow(code, stream, blocks.data(), blocks.size(), &count);
        result != GXP_SUCCESS) {
        std::cerr << gxp_result_string(result) << '\n';
        return false;
    }
    std::vector<GxpRegion> regions(count);
    std::vector<GxpRegionScratch> work(count);
    if (gxp_regions(blocks.data(), count, regions.data(), work.data(), count) != GXP_SUCCESS) return false;
    std::cout << (stream == GXP_PRIMARY ? "Primary" : "Secondary") << " (" << count
              << (count == 1 ? " block)\n" : " blocks)\n");
    for (std::size_t i = 0; i < count; ++i) {
        const auto& b = blocks[i];
        GxpInstruction inst{};
        if (gxp_disasm(code, stream, b.last, &inst) != GXP_SUCCESS) return false;
        std::cout << "  B" << i << " [" << b.first << ".." << b.last << "]";
        if (!b.reachable) std::cout << " unreachable";
        const auto& r = regions[i];
        if (b.loop_header) std::cout << " loop-header";
        if (r.idom != UINT32_MAX) std::cout << " idom=B" << r.idom;
        if (r.ipdom != UINT32_MAX) std::cout << " ipdom=B" << r.ipdom;
        if (b.reachable && !r.can_exit) std::cout << " no-exit";
        if (r.loop != UINT32_MAX) std::cout << " loop=B" << r.loop;
        if (r.latch_count) std::cout << " size=" << r.loop_size << " latches=" << r.latch_count;
        if (r.loop_exit != UINT32_MAX) std::cout << " exit=B" << r.loop_exit;
        if (r.multiple_exits) std::cout << " multiple-exits";
        if (r.irreducible) std::cout << " irreducible";
        if (r.conditional && r.merge != UINT32_MAX)
            std::cout << (r.has_else ? " if/else" : " if") << " merge=B" << r.merge;
        if (b.incomplete) std::cout << " incomplete";
        if (b.exit_kind != GXP_FLOW_NEXT) {
            if (*inst.predicate) std::cout << " (" << inst.predicate << ")";
            std::cout << " " << inst.mnemonic;
        }
        if (b.exit_kind == GXP_FLOW_BRANCH || b.exit_kind == GXP_FLOW_CALL) {
            if (b.exit_kind == GXP_FLOW_CALL) std::cout << " call";
            if (b.target != UINT32_MAX) std::cout << " -> B" << b.target;
            else std::cout << " invalid-target (" << inst.operands << ")";
        } else if (b.exit_kind == GXP_FLOW_END) std::cout << " end";
        else if (b.exit_kind == GXP_FLOW_UNKNOWN) std::cout << " unresolved";
        else if (b.exit_kind == GXP_FLOW_NEXT && !b.fallthrough) std::cout << " stream-end";
        if (b.fallthrough)
            std::cout << (b.exit_kind == GXP_FLOW_CALL ? " continuation B" : " next B") << i + 1;
        std::cout << '\n';
    }
    if (deps) {
        std::vector<GxpDependencyScratch> scratch(code.size / 8);
        std::cout << "  Possible register dependencies\n";
        const auto result = gxp_dependencies(code, stream, blocks.data(), count,
                                              scratch.data(), scratch.size(), print_dependency, nullptr);
        if (result != GXP_SUCCESS) {
            std::cerr << gxp_result_string(result) << '\n';
            return false;
        }
    }
    return true;
}
} // namespace

int usage_error() {
    std::cerr << usage;
    return 2;
}

bool decompile_file(const GxpProgram& program, std::string_view target, const char* output) {
    return values(program,"decompile",target,output);
}

namespace {
struct Options {
    const char* input = nullptr;
    const char* output = nullptr;
    std::string_view target, stage;
    bool json = false, expand = false, deps = false, sdk_header = false;

    // Options may precede or follow the file.
    bool parse(std::string_view command, int argc, char** argv) {
        for (int i = 2; i < argc; ++i) {
            std::string_view arg = argv[i];
            bool* flag = arg == "--json" && command == "info" ? &json :
                         arg == "--expand-repeats" && command == "disasm" ? &expand :
                         arg == "--deps" && command == "cfg" ? &deps :
                         arg == "--sdk-header" && command == "compile" ? &sdk_header : nullptr;
            const bool compile = command == "compile", decompile = command == "decompile";
            if (flag) *flag = true;
            else if ((arg == "-o" && (compile || decompile)) || (arg == "--stage" && compile) ||
                     (arg == "--target" && decompile)) {
                if (i + 1 == argc || argv[i+1][0] == '-') return fail("missing value for ", arg);
                const char* value = argv[++i];
                if (arg == "-o") output = value;
                else (compile ? stage : target) = value;
            } else if (arg.starts_with('-')) return fail("unknown option ", arg);
            else if (input) return fail("unexpected argument ", arg);
            else input = argv[i];
        }
        if (!input) return fail("missing input file", "");
        if (command == "compile") {
            if (stage != "vertex" && stage != "fragment") return fail("expected --stage vertex or fragment", "");
            if (!output) return fail("missing -o NEW.gxp", "");
        }
        if (command == "decompile") {
            if (target != "cg" && target != "glsl" && target != "spirv")
                return fail("expected --target cg, glsl or spirv", "");
            if (target == "spirv" && !output) return fail("--target spirv needs -o NEW.spv", "");
        }
        return true;
    }

private:
    static bool fail(const char* text, std::string_view arg) {
        std::cerr << "gxputils: " << text << arg << "\n";
        return false;
    }
};

int run(int argc, char** argv) try {
    const std::string_view command = argc > 1 ? argv[1] : "";
    if (command == "--help" || command == "-h" || (argc == 3 && std::string_view(argv[2]) == "--help")) {
        std::cout << usage;
        return 0;
    }
    if (argc == 2 && command == "--version") {
        std::cout << "gxputils " GXP_VERSION "\n";
        return 0;
    }
    if (command == "compare") return compare_command(argc,argv);
    if (command == "batch") return batch_command(argc,argv);
    constexpr std::string_view commands[] = {"info", "validate", "bindings", "ir", "ssa", "values", "pseudocode",
                                             "disasm", "cfg", "compile", "decompile"};
    Options options;
    if (std::find(std::begin(commands), std::end(commands), command) == std::end(commands) ||
        !options.parse(command, argc, argv)) return usage_error();
    ShaderFile file;
    if (!file.read(options.input)) return 1;
    if (command == "compile") {
        auto stage = options.stage == "vertex" ? GXP_STAGE_VERTEX : GXP_STAGE_FRAGMENT;
        return compile_shader(file.data, options.input, stage, options.output, options.sdk_header) ? 0 : 1;
    }
    if (!file.parse(options.input)) return 1;
    const auto& program = file.program;
    if (command == "info") {
        if (options.json) return print_json(program) ? 0 : 1;
        info(program);
    } else if (command == "ssa")
        return print_ssa(program.secondary, GXP_SECONDARY) &&
               print_ssa(program.primary, GXP_PRIMARY) ? 0 : 1;
    else if (command == "ir")
        return bindings(program) && print_ir(program.secondary, GXP_SECONDARY) &&
               print_ir(program.primary, GXP_PRIMARY) ? 0 : 1;
    else if (command == "bindings") return bindings(program) ? 0 : 1;
    else if (command == "values" || command == "pseudocode" || command == "decompile")
        return values(program, command, options.target, options.output) ? 0 : 1;
    else if (command == "cfg") {
        if (!cfg(program.primary, GXP_PRIMARY, options.deps) ||
            !cfg(program.secondary, GXP_SECONDARY, options.deps)) return 1;
    }
    else if (command == "disasm") {
        disasm(program, GXP_PRIMARY, options.expand);
        disasm(program, GXP_SECONDARY, options.expand);
    }
    else std::cout << "GXP structure OK\n";
    return 0;
} catch (const std::exception& error) {
    std::cerr << "gxputils: " << error.what() << '\n';
    return 1;
}
} // namespace

int main(int argc, char** argv) {
    // The Windows runtime does not buffer a console, so every number would be
    // written one character at a time.
    std::setvbuf(stdout, nullptr, _IOFBF, 1 << 16);
    const int code = run(argc, argv);
    if (std::cout.flush()) return code;
    std::cerr << "gxputils: cannot write standard output\n";
    return argc > 1 && std::string_view(argv[1]) == "compare" ? 2 : 1;
}
