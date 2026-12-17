#include "compile.hpp"
#include <openshacccg/compiler.h>
#include <cstdio>
#include <iostream>

namespace {
struct Compilation {
    VscCompileResult result{};
    ~Compilation() { vsc_destroy_result(nullptr, &result); }
};

bool check_binary(const VscCompileResult& result, GxpStage stage) {
    GxpProgram program{};
    auto status = gxp_parse(&program, result.gxp_data, result.gxp_size);
    if (status == GXP_SUCCESS && program.stage != stage) return false;
    if (status != GXP_SUCCESS) std::cerr << gxp_result_string(status) << '\n';
    return status == GXP_SUCCESS;
}
} // namespace

bool compile_cg(std::string_view source, const char* input, GxpStage stage, const char* output) {
    if (source.empty() || source.find('\0') != std::string_view::npos) {
        std::cerr << "Expected nonempty Cg text without embedded NUL bytes\n";
        return false;
    }
    VscCompileRequest request{};
    request.source_name = input;
    request.source = source.data();
    request.source_size = source.size();
    request.stage = stage == GXP_STAGE_VERTEX ? VSC_STAGE_VERTEX : VSC_STAGE_FRAGMENT;
    request.entrypoint = "main";
    request.optimization_level = 3;
    request.fast_math = 1;
    request.fast_int = 1;
    Compilation compilation;
    auto& result = compilation.result;
    int rc = vsc_compile(&request, &result);
    for (size_t i = 0; i < result.diagnostic_count; ++i) {
        const auto& d = result.diagnostics[i];
        std::cerr << input << ":" << d.line << ":" << d.column << " [open-shacccg 0x"
                  << std::hex << d.code << std::dec << "] " << (d.message ? d.message : "") << '\n';
    }
    if (rc != 0) {
        if (!result.diagnostic_count) std::cerr << "open-shacccg failed (" << rc << ")\n";
        return false;
    }
    if (!check_binary(result, stage)) {
        std::cerr << "Invalid compiler output\n";
        return false;
    }
    auto* file = std::fopen(output, "wbx");
    if (!file) {
        std::cerr << output << ": cannot create new output file (existing files are preserved)\n";
        return false;
    }
    auto written = std::fwrite(result.gxp_data, 1, result.gxp_size, file);
    if (std::fclose(file) != 0 || written != result.gxp_size) {
        std::remove(output);
        std::cerr << output << ": write failed\n";
        return false;
    }
    std::cout << "Wrote " << result.gxp_size << " bytes via " << vsc_version_string() << "\n";
    return true;
}
