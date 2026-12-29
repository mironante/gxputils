#include "compile.hpp"
#include "compiler/translate.hpp"
#include <openshacccg/compiler.h>
#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>
#include <iostream>
#include <memory>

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
bool write_new(const char* output, const void* bytes, size_t size) {
    auto* file = std::fopen(output, "wbx");
    if (!file) {
        if (errno == EEXIST) std::cerr << output << ": output file exists and is preserved\n";
        else std::cerr << output << ": cannot create output file: " << std::strerror(errno) << '\n';
        return false;
    }
    auto written = std::fwrite(bytes, 1, size, file);
    if (std::fclose(file) != 0 || written != size) {
        std::remove(output);
        std::cerr << output << ": write failed\n";
        return false;
    }
    return true;
}

void print_position(const char* input, std::string_view source, size_t offset) {
    std::cerr << input;
    if (offset <= source.size()) {
        auto before = source.substr(0, offset);
        auto start = before.rfind('\n');
        std::cerr << ':' << std::count(before.begin(), before.end(), '\n') + 1 << ':'
                  << (start == before.npos ? offset : offset - start - 1) + 1;
    }
    std::cerr << ": ";
}

GxpResult compile_like_sdk(GxpStage stage, std::string_view source, const char* name, std::vector<uint8_t>& bytes,
                           size_t& offset, const char*& message) {
    for (size_t room = size_t{1} << 24;; room *= 4) {
        auto memory = std::make_unique_for_overwrite<uint8_t[]>(room);
        auto compile = [&](size_t& size) {
            return gxp_compile_cg_sdk(stage, source.data(), source.size(), name, memory.get(), room,
                                      bytes.data(), bytes.size(), &size, &offset, &message);
        };
        size_t size = 0;
        bytes.resize(16384);
        auto status = compile(size);
        bytes.resize(size);
        if (status == GXP_INSUFFICIENT_STORAGE) status = compile(size);
        if (status != GXP_INSUFFICIENT_MEMORY || room >= size_t{1} << 30) return status;
    }
}
} // namespace

bool compile_shader(std::string_view source, const char* input, GxpStage stage, const char* output, bool sdk_header) try {
    std::string_view path = input;
    bool binary = path.ends_with(".spv");
    bool glsl = path.ends_with(".glsl") || path.ends_with(".vert") || path.ends_with(".frag");
    if ((path.ends_with(".vert") && stage != GXP_STAGE_VERTEX) ||
        (path.ends_with(".frag") && stage != GXP_STAGE_FRAGMENT)) {
        std::cerr << "GLSL file extension disagrees with --stage\n";
        return false;
    }
    if (!binary && (source.empty() || source.find('\0') != std::string_view::npos)) {
        std::cerr << "Expected nonempty shader text without embedded NUL bytes\n";
        return false;
    }
    if (sdk_header && !path.ends_with(".cg")) {
        std::cerr << "--sdk-header requires Cg input\n";
        return false;
    }
    size_t offset = SIZE_MAX;
    auto embedded = [&](std::vector<uint8_t>& bytes) {
        size_t size = 0;
        auto compile = [&](void* data, size_t capacity) {
            if (sdk_header)
                return gxp_compile_cg_named(stage, source.data(), source.size(), input, data, capacity, &size, &offset);
            auto* function = glsl ? gxp_compile_glsl : gxp_compile_cg;
            return function(stage, source.data(), source.size(), data, capacity, &size, &offset);
        };
        auto status = compile(nullptr, 0);
        if (status != GXP_INSUFFICIENT_STORAGE) return status;
        bytes.resize(size);
        return compile(bytes.data(), size);
    };
    std::vector<uint8_t> bytes;
    if (sdk_header) {
        const char* message = nullptr;
        size_t place = SIZE_MAX;
        // The smaller compiler knows some schedules that the general one lacks.
        if (compile_like_sdk(stage, source, input, bytes, place, message) != GXP_SUCCESS && embedded(bytes) != GXP_SUCCESS) {
            print_position(input, source, place);
            std::cerr << (message ? message : "--sdk-header does not support this source") << '\n';
            return false;
        }
        if (!write_new(output, bytes.data(), bytes.size())) return false;
        std::cout << "Wrote " << bytes.size() << " bytes via gxputils\n";
        return true;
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
    int rc;
    if (binary) {
        bool fragment = stage == GXP_STAGE_FRAGMENT;
        auto words = gxpu::read_module(source, fragment);
        VscSpirvRequest module{};
        module.words = words.data();
        module.word_count = words.size();
        module.entrypoint = request.entrypoint;
        module.stage = request.stage;
        module.optimization_level = 3;
        module.fast_math = module.fast_int = 1;
        rc = vsc_compile_spirv(&module, &result);
    } else {
        rc = glsl ? vsc_compile_glsl(&request, &result) : vsc_compile(&request, &result);
    }
    const bool valid = rc == 0 && check_binary(result, stage);
    // The compilers of the runtime library support some sources that the desktop backend rejects.
    auto general = [&] {
        const char* message = nullptr;
        size_t place = SIZE_MAX;
        // A fixed name keeps the output independent of the path.
        return compile_like_sdk(stage, source, "shader.cg", bytes, place, message);
    };
    if (!valid && !binary && (embedded(bytes) == GXP_SUCCESS || (!glsl && general() == GXP_SUCCESS))) {
        if (!write_new(output, bytes.data(), bytes.size())) return false;
        std::cout << "Wrote " << bytes.size() << " bytes via gxputils\n";
        return true;
    }
    for (size_t i = 0; i < result.diagnostic_count; ++i) {
        const auto& d = result.diagnostics[i];
        std::cerr << input;
        if (d.line) std::cerr << ":" << d.line << ":" << d.column;
        std::cerr << ": [open-shacccg 0x" << std::hex << d.code << std::dec << "] "
                  << (d.message ? d.message : "") << '\n';
    }
    if (rc != 0) {
        if (!result.diagnostic_count) std::cerr << "open-shacccg failed (" << rc << ")\n";
        return false;
    }
    if (!valid) {
        std::cerr << "Invalid compiler output\n";
        return false;
    }
    if (!write_new(output, result.gxp_data, result.gxp_size)) return false;
    std::cout << "Wrote " << result.gxp_size << " bytes via " << vsc_version_string() << "\n";
    return true;
} catch (const std::exception& e) {
    std::cerr << input << ": " << e.what() << '\n';
    return false;
}

bool export_shader(const std::string& cg, GxpStage stage, std::string_view target, const char* output) try {
    std::string source;
    if (target == "cg") source = cg;
    else {
        bool fragment = stage == GXP_STAGE_FRAGMENT;
        source = gxpu::export_glsl(cg, fragment);
        auto words = gxpu::glsl_module(source, fragment, target == "spirv");
        if (target == "spirv") {
            std::vector<uint8_t> bytes;
            bytes.reserve(4 * words.size());
            for (auto word : words)
                for (unsigned i = 0; i < 4; ++i) bytes.push_back(uint8_t(word >> (8*i)));
            return write_new(output, bytes.data(), bytes.size());
        }
    }
    if (output) return write_new(output, source.data(), source.size());
    std::cout << source;
    return std::cout.good();
} catch (const std::exception& e) {
    std::cerr << "Cannot export " << target << ": " << e.what() << '\n';
    return false;
}
