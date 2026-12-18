// CPU-only diagnostic. Never register or submit the packaged programs.
#include <gxp.h>
#include <psp2/ctrl.h>
#include <psp2/display.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/sysmem.h>
#include <psp2/kernel/threadmgr.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>

namespace {
constexpr unsigned width = 960, height = 544;
using Pixel = std::uint32_t;
unsigned char bytes[16384];
bool logOk = true;

// Close and sync each checkpoint. Keep the original triangle.txt intact.
void checkpoint(const char* message) {
    const auto fd = sceIoOpen("ux0:data/gxputils/triangle-cpu.txt",
                              SCE_O_WRONLY | SCE_O_CREAT | SCE_O_APPEND, 0666);
    if (fd < 0) {
        logOk = false;
        return;
    }
    const auto size = std::strlen(message);
    if (sceIoWrite(fd, message, size) != static_cast<SceSSize>(size) ||
        sceIoWrite(fd, "\n", 1) != 1) logOk = false;
    if (sceIoSyncByFd(fd, 0) < 0) logOk = false;
    if (sceIoClose(fd) < 0) logOk = false;
}

bool fail(const char* reason) {
    checkpoint(reason);
    return false;
}

struct Interface {
    GxpBindingKind direction;
    unsigned colors = 0;
};

void binding(const GxpBinding* b, void* context) {
    auto& io = *static_cast<Interface*>(context);
    if (b->kind == io.direction && b->varying == GXP_VARYING_COLOR &&
        b->varying_index < 2 && b->components == 4)
        io.colors |= 1u << b->varying_index;
}

bool inspect(const char* path, GxpStage stage) {
    checkpoint(path);
    auto* file = std::fopen(path, "rb");
    if (!file) return fail("Open failed");
    const auto n = std::fread(bytes, 1, sizeof bytes, file);
    const bool ok = std::fgetc(file) == EOF && !std::ferror(file);
    std::fclose(file);
    if (!ok) return fail("Read failed or program exceeds 16 KiB");

    GxpProgram program{};
    auto rc = gxp_parse(&program, bytes, n);
    if (rc != GXP_SUCCESS) return fail(gxp_result_string(rc));
    if (program.stage != stage) return fail("Unexpected stage");
    Interface io{stage == GXP_STAGE_VERTEX ? GXP_BIND_OUTPUT : GXP_BIND_INPUT};
    if (gxp_visit_bindings(&program, binding, &io) != GXP_SUCCESS || io.colors != 3)
        return fail("Missing float4 COLOR0 or COLOR1");
    for (size_t i = 0; i < program.primary.size / 8; ++i) {
        GxpInstruction inst{};
        if (gxp_disasm(program.primary, GXP_PRIMARY, i, &inst) != GXP_SUCCESS ||
            inst.status != GXP_USSE_DECODED) return fail("Incomplete instruction decode");
    }
    char summary[96];
    std::snprintf(summary, sizeof summary, "OK %u bytes, %u primary instructions, COLOR0 and COLOR1",
                  unsigned(n), unsigned(program.primary.size / 8));
    checkpoint(summary);
    return true;
}

// Small CPU-drawn 3x5 font. The screen is independent of both test shaders.
void text(Pixel* pixels, unsigned y, const char* message, Pixel color) {
    constexpr char alphabet[] = "01.ACEFGILOPSU V";
    constexpr unsigned glyphs[] = {0x7b6f,0x2492,0x0002,0x2bed,0x7927,0x79e7,0x79e4,0x796f,
                                   0x7497,0x4927,0x7b6f,0x7be4,0x79cf,0x5b6f,0,0x5b6a};
    static_assert(sizeof glyphs / sizeof *glyphs == sizeof alphabet - 1);
    for (unsigned i = 0; message[i] && i < 22; ++i) {
        const auto* found = std::strchr(alphabet, message[i]);
        if (!found) continue;
        auto bits = glyphs[found - alphabet];
        for (unsigned row = 0; row < 50; ++row)
            for (unsigned x = 0; x < 30; ++x)
                if (bits & (1u << (14 - 3 * (row / 10) - x / 10)))
                    pixels[(y + row) * width + 64 + i * 40 + x] = color;
    }
}
} // namespace

int main() {
    sceIoMkdir("ux0:data/gxputils", 0777);
    checkpoint("GXP CPU Check 01.01 start");
    const auto id = sceKernelAllocMemBlock("cpu-check", SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW,
                                           2 * 1024 * 1024, nullptr);
    static_assert(width * height * sizeof(Pixel) <= 2 * 1024 * 1024);
    void* buffer = nullptr;
    if (id < 0 || sceKernelGetMemBlockBase(id, &buffer) < 0) {
        checkpoint("Display allocation failed");
        return 1;
    }
    auto* pixels = static_cast<Pixel*>(buffer);
    std::fill_n(pixels, width * height, 0xff543019u);
    text(pixels, 60, "CPU 01.01", 0xffffffff);
    SceDisplayFrameBuf frame{};
    frame.size = sizeof frame;
    frame.base = pixels;
    frame.pitch = frame.width = width;
    frame.height = height;
    frame.pixelformat = SCE_DISPLAY_PIXELFORMAT_A8B8G8R8;
    if (sceDisplaySetFrameBuf(&frame, SCE_DISPLAY_SETBUF_NEXTFRAME) < 0) {
        checkpoint("Display setup failed");
        return 1;
    }
    checkpoint("Display submitted");
    const bool vertex = inspect("app0:triangle_v.gxp", GXP_STAGE_VERTEX);
    const bool fragment = inspect("app0:triangle_f.gxp", GXP_STAGE_FRAGMENT);
    checkpoint(vertex && fragment ? "CPU checks passed" : "CPU checks failed");
    auto status = [&](unsigned y, const char* name, bool ok) {
        text(pixels, y, name, 0xffffffff);
        text(pixels + 320, y, ok ? "PASS" : "FAIL", ok ? 0xff78ee60 : 0xff6070ff);
    };
    status(170, "VS", vertex);
    status(270, "FS", fragment);
    status(370, "LOG", logOk);

    // No GPU waits or unbounded controller loop. Let the OS reclaim the active
    // framebuffer at process exit instead of freeing it during scanout.
    for (int i = 0; i < 150; ++i) {
        SceCtrlData pad{};
        if (sceCtrlPeekBufferPositive(0, &pad, 1) > 0 && (pad.buttons & SCE_CTRL_START)) break;
        sceKernelDelayThread(100000);
    }
    return vertex && fragment && logOk ? 0 : 1;
}
