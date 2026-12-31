#include "inspect.hpp"
#include <iostream>
#include <vector>

namespace {
// GXP names are byte strings. Keep each non-ASCII byte recoverable as U+00xx.
void quoted(const char* text) {
    constexpr auto hex = "0123456789abcdef";
    std::cout << '"';
    for (; *text; ++text) {
        unsigned char c = *text;
        if (c == '"' || c == '\\') std::cout << '\\' << c;
        else if (c < 32 || c >= 127) std::cout << "\\u00" << hex[c >> 4] << hex[c & 15];
        else std::cout << c;
    }
    std::cout << '"';
}

void binding(const GxpBinding* b, void* context) {
    auto& index = *static_cast<size_t*>(context);
    constexpr const char* kinds[] = {"parameter", "input", "output", "texture_query", "sampler_word", "literal"};
    if (index++) std::cout << ',';
    std::cout << "{\"kind\":\"" << kinds[b->kind] << "\",\"bank\":" << b->bank
              << ",\"first\":" << b->first << ",\"words\":" << b->words
              << ",\"resource\":" << b->resource << ",\"access\":" << unsigned(b->access)
              << ",\"type\":" << unsigned(b->type) << ",\"components\":" << unsigned(b->components);
    if (b->kind == GXP_BIND_PARAMETER) {
        const auto& p = b->parameter;
        std::cout << ",\"name\":";
        quoted(p.name);
        std::cout << ",\"category\":" << unsigned(p.category) << ",\"container\":" << unsigned(p.container)
                  << ",\"semantic\":" << unsigned(p.semantic) << ",\"semantic_index\":" << unsigned(p.semantic_index)
                  << ",\"array_size\":" << p.array_size << ",\"resource_index\":" << p.resource_index
                  << ",\"cube\":" << (b->cube ? "true" : "false");
    } else if (b->kind == GXP_BIND_LITERAL) std::cout << ",\"literal_bits\":" << b->literal_bits;
    else if (b->kind == GXP_BIND_SAMPLER_WORD) std::cout << ",\"layout_word\":" << unsigned(b->layout_word);
    else std::cout << ",\"varying\":" << b->varying << ",\"varying_index\":" << b->varying_index;
    std::cout << '}';
}
} // namespace

bool print_json(const GxpProgram& p) {
    std::cout << "{\"version\":\"1." << unsigned(p.bytes.data[5]) << "\",\"stage\":\""
              << (p.stage == GXP_STAGE_VERTEX ? "vertex" : "fragment") << "\",\"bytes\":" << p.bytes.size
              << ",\"primary_instructions\":" << p.primary.size / 8
              << ",\"secondary_instructions\":" << p.secondary.size / 8
              << ",\"parameter_count\":" << p.parameter_count << ",\"bindings\":[";
    size_t index = 0;
    if (gxp_visit_bindings(&p, binding, &index) != GXP_SUCCESS) return false;
    std::cout << "]}\n";
    return std::cout.good();
}

namespace {
void operand(const GxpOperand& reg, unsigned mask = 0) {
    constexpr const char* banks[] = {"?", "r", "o", "pa", "sa", "idx1:", "idx2:", "index",
                                     "i", "c", "global", "#", "p"};
    constexpr const char* types[] = {"raw", "f32", "f16", "c10", "u8", "s8", "o8", "u16", "s16", "u32", "s32"};
    if (reg.negate) std::cout << '-';
    if (reg.absolute) std::cout << "abs:";
    if (reg.invert) std::cout << '~';
    if (reg.rotate) std::cout << "rol" << unsigned(reg.rotate) << ':';
    std::cout << banks[reg.bank] << reg.value;
    if (mask) {
        std::cout << '.';
        for (unsigned j = 0; j < 4; ++j)
            if (mask & (1u << j)) std::cout << "xyzw"[j];
    } else if (*reg.swizzle) std::cout << '.' << reg.swizzle;
    std::cout << ':' << types[reg.format];
}

constexpr const char* kinds[] = {
    "opaque", "move", "convert", "add", "mul", "mad", "dot", "min", "max", "fract",
    "rcp", "rsq", "log", "exp", "select", "and", "or", "xor", "shl", "shr", "asr",
    "rol", "ddx", "ddy", "branch", "call", "return", "kill", "phase", "emit", "repeat_control", "nop",
    "test", "test_mask", "sample", "load", "store", "sample_spec"
};
static_assert(std::size(kinds) == GXP_IR_SAMPLE_SPEC + 1);
constexpr const char* predicates[] = {"", "p0", "p1", "p2", "p3", "!p0", "!p1", "pn", "!p2"};

void packet(uint32_t index, uint32_t pc, const GxpIrPacket* ir, void* context) {
    const auto& block = static_cast<const GxpBasicBlock*>(context)[index];
    if (pc == block.first && !ir->iteration) {
        std::cout << "B" << index;
        if (!block.reachable) std::cout << " unreachable";
        if (block.loop_header) std::cout << " loop-header";
        if (block.incomplete) std::cout << " incomplete";
        if (block.target != UINT32_MAX) std::cout << " target=B" << block.target;
        if (block.fallthrough) std::cout << " next=B" << index + 1;
        std::cout << '\n';
    }
    std::cout << "  " << pc << '.' << unsigned(ir->iteration) << "  ";
    if (ir->condition) std::cout << "if " << predicates[ir->condition] << ' ';
    for (unsigned k = 0; k < ir->operation_count; ++k) {
        const auto& op = ir->operations[k];
        if (k) std::cout << " || ";
        if (op.predicate_destination.bank != GXP_BANK_NONE) {
            operand(op.predicate_destination);
            std::cout << (op.destination.bank == GXP_BANK_NONE ? " = " : ", ");
        }
        if (op.destination.bank != GXP_BANK_NONE) {
            operand(op.destination, op.write_mask);
            std::cout << " = ";
        }
        std::cout << kinds[op.kind];
        if (op.kind == GXP_IR_PHASE)
            std::cout << " temps=" << unsigned(op.details.phase.temps) << " wait=" << unsigned(op.details.phase.wait);
        if (op.kind == GXP_IR_EMIT)
            std::cout << " target=" << unsigned(op.details.emit.target);
        if (op.kind == GXP_IR_TEST || op.kind == GXP_IR_TEST_MASK) {
            const auto& test = op.details.test;
            std::cout << " alu=" << unsigned(test.group) << ':' << unsigned(test.alu);
            // A scalar test reads one lane. A mask test covers all of them.
            if (op.kind == GXP_IR_TEST) std::cout << " channel=" << "xyzw"[test.channel & 3];
            else std::cout << " mask_type=" << unsigned(test.mask_type);
            std::cout << " sign=" << unsigned(op.details.test.sign) << " zero=" << unsigned(op.details.test.zero);
        }
        if (op.kind == GXP_IR_SAMPLE)
            std::cout << " dim=" << unsigned(op.details.sample.dimension) << " lod=" << unsigned(op.details.sample.lod);
        if (op.transfer_count)
            std::cout << ' ' << unsigned(op.transfer_count) << 'x' << unsigned(op.transfer_bits);
        if (op.reduction_width) std::cout << unsigned(op.reduction_width);
        if (op.scale) std::cout << ".scale";
        if (op.saturate) std::cout << ".sat";
        if (op.kind == GXP_IR_OPAQUE)
            std::cout << (ir->status == GXP_USSE_UNKNOWN ? " unknown" :
                          ir->status == GXP_USSE_PARTIAL ? " partial" : " unsupported")
                      << " 0x" << std::hex << ir->word << std::dec;
        if (op.kind == GXP_IR_SELECT) {
            constexpr const char* comparisons[] = {"", ".eq", ".ne", ".lt", ".le"};
            std::cout << comparisons[op.comparison];
        }
        for (unsigned j = 0; j < op.source_count; ++j) {
            std::cout << (j ? ", " : " ");
            operand(op.sources[j]);
        }
    }
    if (ir->end) std::cout << " end";
    std::cout << '\n';
}
} // namespace

bool print_ir(GxpBytes code, GxpStream stream) {
    if (!code.size) return true;
    const auto words = code.size / 8;
    if (words > (128u << 20) / (sizeof(GxpBasicBlock) + sizeof(GxpDependencyScratch))) {
        std::cerr << "IR scratch exceeds 128 MiB\n";
        return false;
    }
    std::vector<GxpBasicBlock> blocks(words);
    std::vector<GxpDependencyScratch> scratch(words);
    size_t count = 0;
    auto status = gxp_control_flow(code, stream, blocks.data(), words, &count);
    if (status == GXP_SUCCESS) {
        std::cout << (stream == GXP_PRIMARY ? "Primary" : "Secondary") << " IR\n";
        status = gxp_visit_ir(code, stream, blocks.data(), count, scratch.data(), words, packet, blocks.data());
    }
    if (status != GXP_SUCCESS) std::cerr << gxp_result_string(status) << '\n';
    return status == GXP_SUCCESS && std::cout.good();
}

bool print_ssa(GxpBytes code, GxpStream stream) {
    if (!code.size) return true;
    constexpr size_t budget = 128u << 20;
    constexpr size_t work = sizeof(GxpBasicBlock) + sizeof(GxpDependencyScratch);
    const auto words = code.size / 8;
    if (words > budget / work) {
        std::cerr << "SSA scratch exceeds 128 MiB\n";
        return false;
    }
    std::vector<GxpBasicBlock> blocks(words);
    std::vector<GxpDependencyScratch> scratch(words);
    size_t count = 0;
    auto status = gxp_control_flow(code, stream, blocks.data(), words, &count);
    if (status != GXP_SUCCESS) {
        std::cerr << gxp_result_string(status) << '\n';
        return false;
    }
    const auto limit = (budget - words * work) / (sizeof(GxpSsaNode) + 3 * sizeof(GxpSsaEdge));
    for (size_t size = words * 4 + 16; ; size *= 2) {
        if (size > limit) size = limit;
        std::vector<GxpSsaNode> nodes(size);
        std::vector<GxpSsaEdge> edges(size * 3);
        GxpSsaGraph graph{nodes.data(), edges.data(), size, edges.size(), 0, 0};
        status = gxp_ssa(code, stream, blocks.data(), count, scratch.data(), words, &graph);
        if (status == GXP_INSUFFICIENT_STORAGE && size < limit) continue;
        if (status != GXP_SUCCESS) {
            std::cerr << gxp_result_string(status) << " (SSA budget 128 MiB)\n";
            return false;
        }
        std::cout << (stream == GXP_PRIMARY ? "Primary" : "Secondary") << " SSA\n";
        for (size_t i = 0; i < graph.node_count; ++i) {
            const auto& n = nodes[i];
            if (n.alias) continue;
            std::cout << "B" << n.block << ' ';
            if (n.pc != UINT32_MAX) std::cout << n.pc << '.' << unsigned(n.iteration) << ' ';
            std::cout << '%' << i + 1 << ' ';
            if (n.bank != GXP_BANK_NONE) {
                GxpOperand reg{};
                reg.bank = n.bank;
                reg.value = n.number;
                reg.format = n.format;
                unsigned mask = n.bank == GXP_BANK_INTERNAL ? 1u << n.component :
                                !n.component ? 0 : 1u << (n.component - (n.component >= 3 ? 3 : 1));
                operand(reg, mask);
                std::cout << " = ";
            }
            if (n.condition) std::cout << "if " << predicates[n.condition] << ' ';
            switch (n.kind) {
            case GXP_SSA_INPUT: std::cout << "input"; break;
            case GXP_SSA_UNKNOWN: std::cout << "unknown"; break;
            case GXP_SSA_PHI: std::cout << "phi"; break;
            case GXP_SSA_SELECT: std::cout << "select"; break;
            default: std::cout << kinds[n.operation]; break;
            }
            for (uint32_t j = 0; j < n.count; ++j) {
                const auto& e = edges[n.first + j];
                std::cout << (j ? ", " : " ");
                if (n.kind == GXP_SSA_PHI) {
                    if (e.predecessor == UINT32_MAX) std::cout << "entry:";
                    else std::cout << "B" << e.predecessor << ':';
                }
                std::cout << '%' << e.value;
            }
            std::cout << '\n';
        }
        return std::cout.good();
    }
}
