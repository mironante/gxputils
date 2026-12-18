#include <gxp.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/modulemgr.h>
#include <psp2/shacccg.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>

extern "C" {
unsigned int sceUserMainThreadStackSize = 1024 * 1024;
int _newlib_heap_size_user = 32 * 1024 * 1024;
}

namespace {
constexpr char directory[] = "ux0:data/gxputils/shacccg";
constexpr char batch[] = "ux0:data/gxputils/shacccg/batch";
constexpr unsigned maxJobs = 64;
std::FILE* report;

// Compilation is synchronous. The callbacks borrow one source buffer until
// after the compiler output has been inspected, saved and destroyed.
char text[1024 * 1024 + 1];
SceShaccCgSourceFile source{};

SceShaccCgSourceFile* openSource(const char* name, const SceShaccCgSourceLocation* from,
                                const SceShaccCgCompileOptions*, const char** error) {
    if (!from && name && std::strcmp(name, source.fileName) == 0) return &source;
    if (error) *error = "Only a single Cg file is supported";
    return nullptr;
}

bool save(const char* path, const SceShaccCgCompileOutput& out, GxpStage stage) {
    GxpProgram program{};
    auto rc = gxp_parse(&program, out.programData, out.programSize);
    if (rc != GXP_SUCCESS || program.stage != stage) {
        std::fprintf(report, "Invalid GXP or stage mismatch (%s)\n", gxp_result_string(rc));
        return false;
    }
    auto* file = std::fopen(path, "wb");
    if (!file) return false;
    auto n = std::fwrite(out.programData, 1, out.programSize, file);
    if (std::fclose(file) != 0 || n != out.programSize) return false;
    std::fprintf(report, "%s %u bytes, primary %u, secondary %u\n", path, unsigned(n),
                 unsigned(program.primary.size / 8), unsigned(program.secondary.size / 8));
    return true;
}

bool compile(const char* input, const char* output, GxpStage stage) {
    std::fprintf(report, "Compiling %s\n", input);
    std::fflush(report);
    auto* file = std::fopen(input, "rb");
    if (!file) return false;
    auto n = std::fread(text, 1, sizeof text, file);
    bool ok = !std::ferror(file) && n && n < sizeof text && !std::memchr(text, 0, n);
    std::fclose(file);
    if (!ok) return false;
    text[n] = 0;
    source = {input, text, static_cast<SceUInt32>(n)};

    SceShaccCgCompileOptions options{};
    if (sceShaccCgInitializeCompileOptions(&options) < 0) return false;
    options.mainSourceFile = input;
    options.entryFunctionName = "main";
    options.targetProfile = stage == GXP_STAGE_VERTEX ? SCE_SHACCCG_PROFILE_VP : SCE_SHACCCG_PROFILE_FP;
    options.optimizationLevel = 3;
    SceShaccCgCallbackList callbacks{};
    sceShaccCgInitializeCallbackList(&callbacks, SCE_SHACCCG_TRIVIAL);
    callbacks.openFile = openSource;
    callbacks.releaseFile = [](const SceShaccCgSourceFile*, const SceShaccCgCompileOptions*) {};
    const auto* out = sceShaccCgCompileProgram(&options, &callbacks, 0);
    if (!out) return false;
    for (int i = 0; i < out->diagnosticCount; ++i) {
        const auto& d = out->diagnostics[i];
        std::fprintf(report, "line %u code %u %s\n", d.location ? d.location->lineNumber : 0,
                     d.code, d.message ? d.message : "");
        if (d.level == SCE_SHACCCG_DIAGNOSTIC_LEVEL_ERROR) ok = false;
    }
    ok = ok && out->programData && out->programSize && save(output, *out, stage);
    sceShaccCgDestroyCompileOutput(out);
    return ok;
}

bool run() {
    const char* path = "ur0:/data/libshacccg.suprx";
    auto module = sceKernelLoadStartModule(path, 0, nullptr, 0, nullptr, nullptr);
    if (module < 0) {
        std::fprintf(report, "Cannot load %s (0x%08X)\n", path, unsigned(module));
        return false;
    }
    const char* version = sceShaccCgGetVersionString();
    std::fprintf(report, "libshacccg %s\n", version ? version : "unknown");
    if (sceShaccCgSetDefaultAllocator([](unsigned n) { return std::malloc(n); }, std::free) < 0)
        return false;

    // A batch is a sequence of v/f bytes. Paths are generated locally so a
    // job cannot supply arbitrary file names or redirect compiler output.
    char stages[maxJobs + 1] = "vf";
    unsigned count = 2;
    auto* jobs = std::fopen("ux0:data/gxputils/shacccg/batch/stages", "rb");
    const bool custom = jobs != nullptr;
    if (jobs) {
        count = std::fread(stages, 1, sizeof stages, jobs);
        if (std::ferror(jobs)) count = 0;
        std::fclose(jobs);
    }
    bool ok = count > 0 && count <= maxJobs;
    if (!ok) std::fprintf(report, "Invalid batch size\n");
    for (unsigned i = 0; i < count && count <= maxJobs; ++i) {
        char input[96], output[96];
        if (stages[i] != 'v' && stages[i] != 'f') {
            std::fprintf(report, "Invalid profile at %u\n", i);
            ok = false;
            break;
        }
        if (custom) {
            std::snprintf(input, sizeof input, "%s/%02u.cg", batch, i);
            std::snprintf(output, sizeof output, "%s/%02u.gxp", batch, i);
        } else {
            std::snprintf(input, sizeof input, "app0:triangle_%c.cg", stages[i]);
            std::snprintf(output, sizeof output, "%s/triangle_%c.gxp", directory, stages[i]);
        }
        if (!compile(input, output, stages[i] == 'v' ? GXP_STAGE_VERTEX : GXP_STAGE_FRAGMENT)) {
            std::fprintf(report, "Failed job %u\n", i);
            ok = false;
        }
    }
    sceShaccCgReleaseCompiler();
    return ok;
}
} // namespace

int main() {
    sceIoMkdir("ux0:data/gxputils", 0777);
    sceIoMkdir(directory, 0777);
    report = std::fopen("ux0:data/gxputils/shacccg/report.txt", "w");
    if (!report) return 1;
    std::setvbuf(report, nullptr, _IONBF, 0);
    std::fprintf(report, "Loading Cg compiler\n");
    const bool ok = run();
    std::fprintf(report, "%s\n", ok ? "PASS" : "FAIL");
    return std::fclose(report) == 0 && ok ? 0 : 1;
}
