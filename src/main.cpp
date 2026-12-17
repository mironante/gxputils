#include <gxp/program.hpp>
#include <fstream>
#include <iostream>
#include <vector>

namespace {
constexpr auto usage = "Usage: gxputils info|validate FILE.gxp\n"
                       "       gxputils --help | --version\n";

void info(const gxp::Program& program) {
    std::cout << "GXP 1.5 " << (program.stage() == gxp::Stage::vertex ? "vertex" : "fragment")
              << "\nProgram bytes: " << program.bytes().size()
              << "\nPrimary instructions: " << program.primary().size() / 8
              << "\nSecondary instructions: " << program.secondary().size() / 8
              << "\nParameters: " << program.parameter_count() << '\n';
    constexpr const char* categories[] = {"attribute", "uniform", "sampler", "unknown", "uniform_buffer"};
    constexpr const char* types[] = {"float", "half", "c10", "uint32", "int32", "uint16", "int16",
                                     "uint8", "int8", "aggregate"};
    for (std::size_t i = 0; i < program.parameter_count(); ++i) {
        const auto p = *program.parameter(i);
        const auto category = static_cast<unsigned>(p.category);
        std::cout << "  " << (category < std::size(categories) ? categories[category] : "unknown") << " ";
        if (p.category == gxp::Category::attribute || p.category == gxp::Category::uniform) {
            std::cout << (p.type < std::size(types) ? types[p.type] : "unknown");
            if (p.components > 1) std::cout << p.components;
            if (p.array_size > 1) std::cout << "[" << p.array_size << "]";
            std::cout << " ";
        }
        for (unsigned char c : p.name)
            std::cout << (c >= 32 && c < 127 ? static_cast<char>(c) : '?');
        std::cout << " (resource " << p.resource_index << ")\n";
    }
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
    if (argc != 3 || (command != "info" && command != "validate")) {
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
    gxp::Program program;
    if (auto error = program.parse(data); !error.empty()) {
        std::cerr << argv[2] << ": " << error << '\n';
        return 1;
    }
    if (command == "info") info(program);
    else std::cout << "GXP structure OK\n";
}
