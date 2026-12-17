#include <gxp.h>
#include <array>
#include <cstdio>

namespace {
// Keep the input off the main thread's stack and alive throughout inspection.
std::array<unsigned char, 1024 * 1024> buffer;

int inspect(std::FILE* report) {
    auto* file = std::fopen("ux0:data/gxputils/shader.gxp", "rb");
    if (!file) {
        std::fputs("Cannot open ux0:data/gxputils/shader.gxp\n", report);
        return 1;
    }
    const auto size = std::fread(buffer.data(), 1, buffer.size(), file);
    const bool too_large = std::fgetc(file) != EOF;
    const bool failed = std::ferror(file);
    std::fclose(file);
    if (failed || too_large) {
        std::fputs(failed ? "Read failed\n" : "File exceeds 1 MiB\n", report);
        return 1;
    }

    GxpProgram program{};
    auto result = gxp_parse(&program, buffer.data(), size);
    if (result != GXP_SUCCESS) {
        std::fprintf(report, "Parse failed: %s\n", gxp_result_string(result));
        return 1;
    }
    std::fprintf(report, "%s shader\nPrimary: %zu\nSecondary: %zu\nParameters: %u\n",
                 program.stage == GXP_STAGE_VERTEX ? "Vertex" : "Fragment",
                 program.primary.size / 8, program.secondary.size / 8,
                 static_cast<unsigned>(program.parameter_count));
    for (size_t i = 0; i < program.parameter_count; ++i) {
        GxpParameter param{};
        if (gxp_get_parameter(&program, i, &param) != GXP_SUCCESS) return 1;
        std::fprintf(report, "%zu: %.128s\n", i, param.name);
    }
    return 0;
}
} // namespace

int main() {
    auto* report = std::fopen("ux0:data/gxputils/report.txt", "w");
    if (!report) return 1;
    const int status = inspect(report);
    return std::fclose(report) == 0 ? status : 1;
}
