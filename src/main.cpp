#include <gxp.h>
#include <cstdint>
#include <iterator>
#include <string_view>
#include <fstream>
#include <iostream>
#include <iomanip>
#include <vector>

namespace {
constexpr auto usage = "Usage: gxputils info|validate|disasm FILE.gxp\n"
                       "       gxputils disasm FILE.gxp --expand-repeats\n"
                       "       gxputils --help | --version\n";

void info(const GxpProgram& program) {
    std::cout << "GXP 1.5 " << (program.stage == GXP_STAGE_VERTEX ? "vertex" : "fragment")
              << "\nProgram bytes: " << program.bytes.size
              << "\nPrimary instructions: " << program.primary.size / 8
              << "\nSecondary instructions: " << program.secondary.size / 8
              << "\nParameters: " << program.parameter_count << '\n';
    constexpr const char* categories[] = {"attribute", "uniform", "sampler", "unknown", "uniform_buffer"};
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
        for (unsigned char c : std::string_view(p.name))
            std::cout << (c >= 32 && c < 127 ? static_cast<char>(c) : '?');
        std::cout << " (resource " << p.resource_index << ")\n";
    }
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
} // namespace

int main(int argc, char** argv) {
    const std::string_view command = argc > 1 ? argv[1] : "";
    if (argc == 2 && command == "--help") {
        std::cout << usage;
        return 0;
    }
    if (argc == 2 && command == "--version") {
        std::cout << "gxputils " GXP_VERSION "\n";
        return 0;
    }
    const bool expand = argc == 4 && command == "disasm" && std::string_view(argv[3]) == "--expand-repeats";
    if ((argc != 3 && !expand) || (command != "info" && command != "validate" && command != "disasm")) {
        std::cerr << usage;
        return 2;
    }
    std::ifstream file(argv[2], std::ios::binary | std::ios::ate);
    const std::streamoff length = file.tellg();
    if (length < 0 || length > 64 * 1024 * 1024) {
        std::cerr << argv[2] << ": cannot open file or size exceeds 64 MiB\n";
        return 1;
    }
    std::vector<std::uint8_t> data(static_cast<std::size_t>(length));
    if (!file.seekg(0).read(reinterpret_cast<char*>(data.data()), length)) {
        std::cerr << argv[2] << ": read failed\n";
        return 1;
    }
    GxpProgram program;
    if (auto error = gxp_parse(&program, data.data(), data.size()); error != GXP_SUCCESS) {
        std::cerr << argv[2] << ": " << gxp_result_string(error) << '\n';
        return 1;
    }
    if (command == "info") info(program);
    else if (command == "disasm") {
        disasm(program, GXP_PRIMARY, expand);
        disasm(program, GXP_SECONDARY, expand);
    }
    else std::cout << "GXP structure OK\n";
}
