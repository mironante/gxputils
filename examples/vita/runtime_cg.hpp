#pragma once
#include <gxp.h>
#include <psp2/kernel/modulemgr.h>
#include <psp2/shacccg.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace runtime_cg {
using Log = void (*)(const char*);
// Compilation is synchronous. The callbacks borrow one source buffer until
// after the compiler output has been inspected, saved and destroyed.
inline char text[1024 * 1024 + 1];
inline SceShaccCgSourceFile source{};

inline SceShaccCgSourceFile* openSource(const char* name, const SceShaccCgSourceLocation* from,
                                const SceShaccCgCompileOptions*, const char** error) {
    if (!from && name && std::strcmp(name, source.fileName) == 0) return &source;
    if (error) *error = "Only a single Cg file is supported";
    return nullptr;
}

inline bool initialize(Log log) {
    char message[160];
    const char* path = "ur0:/data/libshacccg.suprx";
    auto module = sceKernelLoadStartModule(path, 0, nullptr, 0, nullptr, nullptr);
    if (module < 0) {
        std::snprintf(message, sizeof message, "Cannot load %s (0x%08X)", path, unsigned(module));
        log(message);
        return false;
    }
    const char* version = sceShaccCgGetVersionString();
    std::snprintf(message, sizeof message, "libshacccg %s", version ? version : "unknown");
    log(message);
    if (sceShaccCgSetDefaultAllocator([](unsigned n) { return std::malloc(n); }, std::free) < 0)
        return false;
    return true;
}

template<class Consume>
bool compile(const char* input, GxpStage stage, Log log, Consume consume) {
    log(input);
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
        char message[384];
        std::snprintf(message, sizeof message, "line %u code %u %s", d.location ? d.location->lineNumber : 0,
                     d.code, d.message ? d.message : "");
        log(message);
        if (d.level == SCE_SHACCCG_DIAGNOSTIC_LEVEL_ERROR) ok = false;
    }
    ok = ok && out->programData && out->programSize && consume(*out);
    sceShaccCgDestroyCompileOutput(out);
    return ok;
}

} // namespace runtime_cg
