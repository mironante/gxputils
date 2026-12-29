#include "commands.hpp"
#include "compile.hpp"
#include <algorithm>
#include <cerrno>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <optional>
#include <string>
#include <tuple>
#include <vector>

namespace fs = std::filesystem;
using std::string_view;

bool ShaderFile::read(const char* path) {
    std::error_code error;
    if (fs::is_directory(path, error)) {
        std::cerr << path << ": is a directory\n";
        return false;
    }
    errno = 0;
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    const std::streamoff length = file.tellg();
    if (length < 0) {
        std::cerr << path << ": cannot open file" << (errno ? std::string(": ") + std::strerror(errno) : "") << '\n';
        return false;
    }
    if (length > 64 * 1024 * 1024) {
        std::cerr << path << ": larger than 64 MiB\n";
        return false;
    }
    data.resize(static_cast<size_t>(length));
    if (!file.seekg(0).read(data.data(), length)) {
        std::cerr << path << ": read failed\n";
        return false;
    }
    return true;
}

bool ShaderFile::parse(const char* path) {
    auto status = gxp_parse(&program, data.data(), data.size());
    if (status == GXP_SUCCESS) return true;
    std::cerr << path << ": " << gxp_result_string(status) << '\n';
    return false;
}

namespace {
// Compare fields, never struct padding or addresses of borrowed strings.
auto key(const GxpBinding& b) {
    const auto& p = b.parameter;
    return std::tuple{b.kind,b.bank,b.first,b.words,b.varying,b.varying_index,b.resource,
                      b.layout_word,b.cube,b.components,b.access,b.type,b.literal_bits,
                      string_view(p.name ? p.name : ""),p.category,p.type,p.components,
                      p.container,p.semantic,p.semantic_index,p.array_size,p.resource_index};
}

struct ComparisonInput : ShaderFile {
    std::vector<GxpBinding> rows;
    bool load(const char* path) {
        if (!read(path) || !parse(path)) return false;
        auto status = gxp_visit_bindings(&program, [](const GxpBinding* b, void* context) {
            static_cast<ComparisonInput*>(context)->rows.push_back(*b);
        }, this);
        if (status == GXP_SUCCESS) return true;
        std::cerr << path << ": " << gxp_result_string(status) << '\n';
        return false;
    }
};

struct Difference {
    size_t left, right, first;
    bool same() const { return left == right && first == left; }

    void print(string_view name, bool json) const {
        if (json) {
            std::cout << ",\"" << name << "\":{\"equal\":" << same() << ",\"left\":" << left
                      << ",\"right\":" << right << ",\"first_difference\":";
            if (same()) std::cout << "null";
            else std::cout << first;
            std::cout << '}';
        } else {
            std::cout << name << ": " << (same() ? "equal" : "different")
                      << " (" << left << " vs " << right << ")";
            if (!same()) std::cout << ", first difference at " << first;
            std::cout << '\n';
        }
    }
};

Difference compare_stream(GxpBytes a, GxpBytes b) {
    size_t i = 0;
    while (i < std::min(a.size,b.size) && !std::memcmp(a.data+i,b.data+i,8)) i += 8;
    return {a.size/8,b.size/8,i/8};
}

template<class T, class Equal>
Difference compare_rows(const T& a, const T& b, Equal eq) {
    auto mismatch = std::mismatch(a.begin(),a.end(),b.begin(),b.end(),eq);
    return {a.size(),b.size(),size_t(mismatch.first-a.begin())};
}

string_view language(const fs::path& file) {
    auto ext = file.extension();
    if (ext == ".cg") return "cg";
    if (ext == ".vert" || ext == ".frag" || ext == ".glsl") return "glsl";
    if (ext == ".spv") return "spirv";
    return {};
}

bool format(string_view name) {
    return name == "cg" || name == "glsl" || name == "spirv";
}

struct Batch {
    bool compile;
    fs::path input, output;
    bool recursive = false, sdk_header = false;
    string_view target, from;
    std::optional<GxpStage> fallback;

    // Consecutive files share a folder, because the paths are sorted.
    mutable fs::path made;
    void create_parent(const fs::path& file) const {
        auto parent = file.parent_path();
        if (parent == made) return;
        fs::create_directories(parent);
        made = std::move(parent);
    }

    bool convert(const fs::path& relative) const {
        auto src = (input / relative).string();
        auto dst = output / relative;
        ShaderFile file;
        if (!file.read(src.c_str())) return false;
        if (compile) {
            auto stage = fallback;
            auto stem = relative.stem().string();
            auto ext = relative.extension();
            if (ext == ".vert") stage = GXP_STAGE_VERTEX;
            else if (ext == ".frag") stage = GXP_STAGE_FRAGMENT;
            else if (stem.ends_with("_v") || stem.ends_with(".vert")) stage = GXP_STAGE_VERTEX;
            else if (stem.ends_with("_f") || stem.ends_with(".frag")) stage = GXP_STAGE_FRAGMENT;
            if (!stage) {
                std::cerr << src << ": cannot infer stage, supply --stage vertex or fragment\n";
                return false;
            }
            dst += ".gxp";
            create_parent(dst);
            // SDK headers hash the source name, so keep it independent of the input folder.
            auto name = sdk_header ? relative.string() : src;
            return compile_shader(file.data,name.c_str(),*stage,dst.string().c_str(),sdk_header);
        }
        if (!file.parse(src.c_str())) return false;
        dst += file.program.stage == GXP_STAGE_VERTEX ? ".vert" : ".frag";
        if (target == "cg") dst += ".cg";
        if (target == "spirv") dst += ".spv";
        create_parent(dst);
        return decompile_file(file.program,target,dst.string().c_str());
    }

    int run() const {
        std::vector<fs::path> paths;
        for (fs::recursive_directory_iterator it(input), end; it != end; ++it) {
            if (!recursive) it.disable_recursion_pending();
            if (!fs::is_regular_file(it->symlink_status())) continue;
            const auto& path = it->path();
            auto lang = language(path);
            if (compile ? !lang.empty() && (from.empty() || from == lang) : path.extension() == ".gxp")
                paths.push_back(path.lexically_relative(input));
        }
        if (paths.empty()) {
            std::cerr << input << ": no matching shaders\n";
            return 1;
        }
        std::sort(paths.begin(),paths.end());
        // Snapshot inputs before creating any output. A fresh root also
        // prevents following pre-existing symlinks in the destination tree.
        if (!fs::create_directories(output)) {
            std::cerr << output << ": output directory must be new\n";
            return 1;
        }
        size_t failed = 0;
        for (const auto& path : paths) {
            try {
                if (convert(path)) {
                    std::cout << "OK " << path << '\n';
                    continue;
                }
            } catch (const std::exception& e) {
                std::cerr << e.what() << '\n';
            }
            ++failed;
            std::cerr << "FAILED " << path << '\n';
        }
        std::cout << paths.size()-failed << " converted, " << failed << " failed\n";
        return failed ? 1 : 0;
    }
};
} // namespace

int compare_command(int argc, char** argv) {
    if (argc < 4) return usage_error();
    bool json = false, selected = false;
    string_view match = "file";
    for (int i = 4; i < argc; ++i) {
        string_view option = argv[i];
        if (option == "--json" && !json) json = true;
        else if (option == "--match" && !selected && i+1 < argc) {
            selected = true;
            match = argv[++i];
            if (match != "file" && match != "streams" && match != "bindings") return usage_error();
        } else return usage_error();
    }
    ComparisonInput a,b;
    if (!a.load(argv[2]) || !b.load(argv[3])) return 2;
    auto file = compare_rows(a.data,b.data,std::equal_to<>{});
    auto bindings = compare_rows(a.rows,b.rows,[](const auto& x,const auto& y){ return key(x) == key(y); });
    auto primary = compare_stream(a.program.primary,b.program.primary);
    auto secondary = compare_stream(a.program.secondary,b.program.secondary);
    auto stage = [](const auto& x) { return x.program.stage == GXP_STAGE_VERTEX ? "vertex" : "fragment"; };
    bool same_stage = a.program.stage == b.program.stage;
    bool equal = same_stage && (match == "file" ? file.same() : match == "bindings" ? bindings.same() :
                                primary.same() && secondary.same());
    if (json) {
        std::cout << std::boolalpha << "{\"match\":\"" << match << "\",\"equal\":" << equal
                  << ",\"stage\":{\"equal\":" << same_stage << ",\"left\":\"" << stage(a)
                  << "\",\"right\":\"" << stage(b) << "\"}";
    } else std::cout << "stage: " << stage(a) << " vs " << stage(b) << '\n';
    file.print("file",json);
    primary.print("primary",json);
    secondary.print("secondary",json);
    bindings.print("bindings",json);
    if (json) std::cout << "}\n";
    else std::cout << "Match (" << match << "): " << (equal ? "yes" : "no")
                   << "\nRendering equivalence was not tested.\n";
    return equal ? 0 : 1;
}

int batch_command(int argc, char** argv) {
    if (argc < 6) return usage_error();
    string_view action = argv[2];
    if (action != "compile" && action != "decompile") return usage_error();
    Batch job{};
    job.compile = action == "compile";
    job.input = argv[3];
    for (int i = 4; i < argc; ++i) {
        string_view arg = argv[i];
        if (arg == "--recursive" && !job.recursive) job.recursive = true;
        else if (arg == "--sdk-header" && job.compile && !job.sdk_header) job.sdk_header = true;
        else if (i+1 == argc) return usage_error();
        else if (arg == "-o" && job.output.empty()) job.output = argv[++i];
        else if (arg == "--target" && !job.compile && job.target.empty()) {
            job.target = argv[++i];
            if (!format(job.target)) return usage_error();
        } else if (arg == "--from" && job.compile && job.from.empty()) {
            job.from = argv[++i];
            if (!format(job.from)) return usage_error();
        } else if (arg == "--stage" && job.compile && !job.fallback) {
            string_view stage = argv[++i];
            if (stage == "vertex") job.fallback = GXP_STAGE_VERTEX;
            else if (stage == "fragment") job.fallback = GXP_STAGE_FRAGMENT;
            else return usage_error();
        } else return usage_error();
    }
    if (job.output.empty() || (!job.compile && job.target.empty())) return usage_error();
    return job.run();
}
