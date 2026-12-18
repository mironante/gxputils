// Quarantined 01.00 renderer. A physical Vita required a reboot after launch.
// Retained for investigation only. The VPK builds diagnostic.cpp instead.
#include <gxp.h>
#include <psp2/ctrl.h>
#include <psp2/display.h>
#include <psp2/gxm.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/sysmem.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace {
constexpr unsigned width = 960, height = 544, pitch = 1024;
using Pixel = std::uint32_t;
std::FILE* report;
unsigned step;
unsigned error;

template<class... Args>
void logLine(const char* format, Args... args) {
    if (!report) return;
    std::fprintf(report, format, args...);
    std::fputc('\n', report);
    std::fflush(report);
}

bool check(int rc, const char* operation) {
    if (rc >= 0) return true;
    error = static_cast<unsigned>(rc);
    logLine("FAIL %02u %s 0x%08X", step, operation, error);
    return false;
}
#define TRY(call) do { if (!check((call), #call)) return false; } while (false)

enum class Map { None, Data, Vertex, Fragment };

struct Block {
    SceUID id = -1;
    void* base = nullptr;
    Map mapping = Map::None;

    bool allocate(unsigned size, bool display = false) {
        const unsigned alignment = display ? 256 * 1024 : 4096;
        size = (size + alignment - 1) & ~(alignment - 1);
        const auto type = display ? SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW
                                  : SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE;
        id = sceKernelAllocMemBlock("gxputils", type, size, nullptr);
        TRY(id);
        TRY(sceKernelGetMemBlockBase(id, &base));
        return true;
    }

    bool map(unsigned size, Map kind = Map::Data, unsigned* offset = nullptr) {
        if (!base && !allocate(size)) return false;
        if (kind == Map::Vertex) {
            TRY(sceGxmMapVertexUsseMemory(base, size, offset));
        } else if (kind == Map::Fragment) {
            TRY(sceGxmMapFragmentUsseMemory(base, size, offset));
        } else {
            TRY(sceGxmMapMemory(base, size, SCE_GXM_MEMORY_ATTRIB_RW));
        }
        mapping = kind;
        return true;
    }

    void unmap() {
        if (mapping == Map::Data) sceGxmUnmapMemory(base);
        if (mapping == Map::Vertex) sceGxmUnmapVertexUsseMemory(base);
        if (mapping == Map::Fragment) sceGxmUnmapFragmentUsseMemory(base);
        mapping = Map::None;
    }

    ~Block() {
        unmap();
        if (id >= 0) sceKernelFreeMemBlock(id);
    }
};

struct Shader {
    alignas(64) unsigned char bytes[16384];
    const SceGxmProgram* program = nullptr;
    SceGxmShaderPatcherId id = nullptr;

    bool load(const char* path, GxpStage stage, SceGxmShaderPatcher* patcher) {
        logLine("Loading %s", path);
        auto* file = std::fopen(path, "rb");
        if (!file) return check(-1, path);
        const auto n = std::fread(bytes, 1, sizeof bytes, file);
        const bool ok = std::fgetc(file) == EOF && !std::ferror(file);
        std::fclose(file);
        if (!ok) return check(-1, "GXP read or size");
        GxpProgram parsed{};
        const auto rc = gxp_parse(&parsed, bytes, n);
        if (rc != GXP_SUCCESS) return check(-1, gxp_result_string(rc));
        if (parsed.stage != stage) return check(-1, "wrong stage");
        logLine("libgxp OK, %u bytes, %u instructions", unsigned(n), unsigned(parsed.primary.size / 8));
        program = reinterpret_cast<const SceGxmProgram*>(bytes);
        TRY(sceGxmProgramCheck(program));
        TRY(sceGxmShaderPatcherRegisterProgram(patcher, program, &id));
        return true;
    }
};

// Statically allocated to keep aligned GXP bytes alive until unregistration.
Shader vertex, fragment;
alignas(64) unsigned char host[SCE_GXM_MINIMUM_CONTEXT_HOST_MEM_SIZE];

struct Vertex {
    float xy[2], shade[4], bias[4];
};
constexpr Vertex background(float x, float y) {
    return {{x, y}, {0, 0, 0, 1}, {0, 0, 0, 0}};
}
constexpr Vertex foreground(float x, float y) {
    return {{x, y}, {0, 1, 1, 1}, {0, 0.25f, 0, 0}};
}
struct Geometry {
    Vertex vertices[7];
    uint16_t indices[9];
};
constexpr Geometry data{
    {background(-1, -1), background(1, -1), background(1, 1), background(-1, 1),
     foreground(-0.75f, -0.75f), foreground(0.75f, -0.75f), foreground(0, 0.75f)},
    {0, 1, 2, 0, 2, 3, 4, 5, 6}
};

struct Renderer {
    Block vdm, vertexRing, fragmentRing, usseRing, pool, vertexCode, fragmentCode, geometry;
    SceGxmContext* context = nullptr;
    SceGxmRenderTarget* target = nullptr;
    SceGxmShaderPatcher* patcher = nullptr;
    SceGxmVertexProgram* vp = nullptr;
    SceGxmFragmentProgram* fp = nullptr;
    const SceGxmProgramParameter* tint = nullptr;

    bool initialize() {
        SceGxmContextParams c{};
        c.hostMem = host;
        c.hostMemSize = sizeof host;
        c.vdmRingBufferMemSize = SCE_GXM_DEFAULT_VDM_RING_BUFFER_SIZE;
        c.vertexRingBufferMemSize = SCE_GXM_DEFAULT_VERTEX_RING_BUFFER_SIZE;
        c.fragmentRingBufferMemSize = SCE_GXM_DEFAULT_FRAGMENT_RING_BUFFER_SIZE;
        c.fragmentUsseRingBufferMemSize = SCE_GXM_DEFAULT_FRAGMENT_USSE_RING_BUFFER_SIZE;
        if (!vdm.map(c.vdmRingBufferMemSize) || !vertexRing.map(c.vertexRingBufferMemSize) ||
            !fragmentRing.map(c.fragmentRingBufferMemSize) ||
            !usseRing.map(c.fragmentUsseRingBufferMemSize, Map::Fragment, &c.fragmentUsseRingBufferOffset))
            return false;
        c.vdmRingBufferMem = vdm.base;
        c.vertexRingBufferMem = vertexRing.base;
        c.fragmentRingBufferMem = fragmentRing.base;
        c.fragmentUsseRingBufferMem = usseRing.base;
        TRY(sceGxmCreateContext(&c, &context));
        SceGxmRenderTargetParams t{};
        t.width = width;
        t.height = height;
        t.scenesPerFrame = 1;
        t.multisampleMode = SCE_GXM_MULTISAMPLE_NONE;
        t.driverMemBlock = -1;
        TRY(sceGxmCreateRenderTarget(&t, &target));

        SceGxmShaderPatcherParams p{};
        p.hostAllocCallback = [](void*, SceSize n) { return std::malloc(n); };
        p.hostFreeCallback = [](void*, void* ptr) { std::free(ptr); };
        p.bufferMemSize = p.vertexUsseMemSize = p.fragmentUsseMemSize = 128 * 1024;
        if (!pool.map(p.bufferMemSize) ||
            !vertexCode.map(p.vertexUsseMemSize, Map::Vertex, &p.vertexUsseOffset) ||
            !fragmentCode.map(p.fragmentUsseMemSize, Map::Fragment, &p.fragmentUsseOffset))
            return false;
        p.bufferMem = pool.base;
        p.vertexUsseMem = vertexCode.base;
        p.fragmentUsseMem = fragmentCode.base;
        TRY(sceGxmShaderPatcherCreate(&p, &patcher));
        return true;
    }

    bool link() {
        step = 3;
        if (!vertex.load("app0:triangle_v.gxp", GXP_STAGE_VERTEX, patcher)) return false;
        step = 4;
        if (!fragment.load("app0:triangle_f.gxp", GXP_STAGE_FRAGMENT, patcher)) return false;
        step = 5;
        const char* names[] = {"position", "shade", "offsetColor"};
        SceGxmVertexAttribute attributes[3]{};
        for (unsigned i = 0; i < 3; ++i) {
            auto* param = sceGxmProgramFindParameterByName(vertex.program, names[i]);
            if (!param || sceGxmProgramParameterGetCategory(param) != SCE_GXM_PARAMETER_CATEGORY_ATTRIBUTE)
                return check(-1, names[i]);
            auto& a = attributes[i];
            a.offset = i == 0 ? 0 : i == 1 ? offsetof(Vertex, shade) : offsetof(Vertex, bias);
            a.format = SCE_GXM_ATTRIBUTE_FORMAT_F32;
            a.componentCount = i == 0 ? 2 : 4;
            a.regIndex = sceGxmProgramParameterGetResourceIndex(param);
            logLine("%s -> pa%u", names[i], unsigned(a.regIndex));
        }
        tint = sceGxmProgramFindParameterByName(fragment.program, "tint");
        if (!tint || sceGxmProgramParameterGetCategory(tint) != SCE_GXM_PARAMETER_CATEGORY_UNIFORM)
            return check(-1, "tint");
        SceGxmVertexStream stream{sizeof(Vertex), SCE_GXM_INDEX_SOURCE_INDEX_16BIT};
        TRY(sceGxmShaderPatcherCreateVertexProgram(patcher, vertex.id, attributes, 3, &stream, 1, &vp));
        step = 6;
        TRY(sceGxmShaderPatcherCreateFragmentProgram(patcher, fragment.id,
            SCE_GXM_OUTPUT_REGISTER_FORMAT_UCHAR4, SCE_GXM_MULTISAMPLE_NONE, nullptr, vertex.program, &fp));
        logLine("Both programs patched");
        return true;
    }

    bool draw() {
        sceGxmSetViewport(context, 480, 480, 272, -272, 0.5f, 0.5f);
        sceGxmSetCullMode(context, SCE_GXM_CULL_NONE);
        sceGxmSetFrontDepthFunc(context, SCE_GXM_DEPTH_FUNC_ALWAYS);
        sceGxmSetFrontDepthWriteEnable(context, SCE_GXM_DEPTH_WRITE_DISABLED);
        sceGxmSetVertexProgram(context, vp);
        sceGxmSetFragmentProgram(context, fp);
        auto* mesh = static_cast<Geometry*>(geometry.base);
        TRY(sceGxmSetVertexStream(context, 0, mesh->vertices));
        void* uniforms = nullptr;
        constexpr float color[] = {1, 0.5f, 1, 1};
        TRY(sceGxmReserveFragmentDefaultUniformBuffer(context, &uniforms));
        TRY(sceGxmSetUniformDataF(uniforms, tint, 0, 4, color));
        TRY(sceGxmDraw(context, SCE_GXM_PRIMITIVE_TRIANGLES, SCE_GXM_INDEX_FORMAT_U16, mesh->indices, 9));
        return true;
    }

    bool run(void* pixels) {
        step = 2;
        if (!initialize() || !link()) return false;
        step = 7;
        if (!geometry.map(4096)) return false;
        std::memcpy(geometry.base, &data, sizeof data);
        SceGxmColorSurface surface{};
        TRY(sceGxmColorSurfaceInit(&surface, SCE_GXM_COLOR_FORMAT_A8B8G8R8, SCE_GXM_COLOR_SURFACE_LINEAR,
            SCE_GXM_COLOR_SURFACE_SCALE_NONE, SCE_GXM_OUTPUT_REGISTER_SIZE_32BIT,
            width, height, pitch, pixels));
        logLine("Submitting scene");
        TRY(sceGxmBeginScene(context, 0, target, nullptr, nullptr, nullptr, &surface, nullptr));
        const bool drawn = draw();
        TRY(sceGxmEndScene(context, nullptr, nullptr));
        logLine("Waiting for GPU");
        sceGxmFinish(context);
        return drawn;
    }

    ~Renderer() {
        if (fp) sceGxmShaderPatcherReleaseFragmentProgram(patcher, fp);
        if (vp) sceGxmShaderPatcherReleaseVertexProgram(patcher, vp);
        if (fragment.id) sceGxmShaderPatcherUnregisterProgram(patcher, fragment.id);
        if (vertex.id) sceGxmShaderPatcherUnregisterProgram(patcher, vertex.id);
        if (patcher) sceGxmShaderPatcherDestroy(patcher);
        if (target) sceGxmDestroyRenderTarget(target);
        if (context) sceGxmDestroyContext(context);
    }
};

bool render(Block& screen) {
    step = 1;
    SceGxmInitializeParams init{};
    init.displayQueueMaxPendingCount = 1;
    init.displayQueueCallback = [](const void*) {};
    init.displayQueueCallbackDataSize = sizeof(void*);
    init.parameterBufferSize = SCE_GXM_DEFAULT_PARAMETER_BUFFER_SIZE;
    TRY(sceGxmInitialize(&init));
    // One synchronous frame. Destroy the renderer before unmapping the display.
    const bool drawn = screen.map(pitch * height * sizeof(Pixel)) && Renderer{}.run(screen.base);
    screen.unmap();
    sceGxmTerminate();
    return drawn;
}

bool verify(const Pixel* pixels) {
    step = 8;
    bool ok = true;
    struct Probe { unsigned x, y; bool inside; };
    constexpr Probe probes[] = {{480,272,true}, {480,120,true}, {240,440,true}, {720,440,true},
                                {32,32,false}, {928,512,false}, {240,120,false}, {480,512,false}};
    for (auto p : probes) {
        const Pixel abgr = pixels[p.y * pitch + p.x];
        const int r = abgr & 255, g = (abgr >> 8) & 255, b = (abgr >> 16) & 255;
        const bool match = r <= 3 && std::abs(g - (p.inside ? 191 : 0)) <= 3 &&
                           std::abs(b - (p.inside ? 255 : 0)) <= 3;
        logLine("%u,%u ABGR=%08X expected %s %s", p.x, p.y, unsigned(abgr),
                p.inside ? "cyan" : "black", match ? "OK" : "FAIL");
        ok &= match;
    }
    return ok;
}

// CPU-drawn labels remain visible even when program registration fails.
void label(Pixel* pixels, bool pass) {
    constexpr char alphabet[] = "0123456789ABCDEFILPS ";
    constexpr unsigned glyphs[] = {0x7b6f,0x2492,0x73e7,0x73cf,0x5bc9,0x79cf,0x79ef,0x7249,
        0x7bef,0x7bcf,0x2bed,0x6bae,0x7927,0x6b6e,0x79e7,0x79e4,0x7497,0x4927,0x7be4,0x79cf,0};
    char text[24] = "PASS";
    if (!pass) std::snprintf(text, sizeof text, "FAIL %u", step);
    if (!pass && error) std::snprintf(text, sizeof text, "FAIL %u %08X", step, error);
    const Pixel ink = pass ? 0xff70ee55 : 0xff4040ff;
    for (unsigned i = 0; text[i]; ++i) {
        auto bits = glyphs[std::strchr(alphabet, text[i]) - alphabet];
        for (unsigned y = 0; y < 30; ++y)
            for (unsigned x = 0; x < 24; ++x) {
                bool on = x < 18 && (bits & (1u << (14 - 3 * (y / 6) - x / 6)));
                pixels[(16 + y) * pitch + 16 + i * 24 + x] = on ? ink : 0xff000000;
            }
    }
}
} // namespace

int main() {
    sceIoMkdir("ux0:data/gxputils", 0777);
    report = std::fopen("ux0:data/gxputils/triangle.txt", "w");
    logLine("GXP Triangle 01.00");
    Block screen;
    if (!screen.allocate(pitch * height * sizeof(Pixel), true)) {
        if (report) std::fclose(report);
        return 1;
    }
    auto* pixels = static_cast<Pixel*>(screen.base);
    std::fill_n(pixels, pitch * height, 0xffff00ffu);
    const bool drawn = render(screen);
    const bool pass = drawn && verify(pixels);
    if (!drawn) std::fill_n(pixels, pitch * height, 0xff000000u);
    label(pixels, pass);
    logLine("%s step %u", pass ? "PASS" : "FAIL", step);
    SceDisplayFrameBuf frame{};
    frame.size = sizeof frame;
    frame.base = pixels;
    frame.pitch = pitch;
    frame.pixelformat = SCE_DISPLAY_PIXELFORMAT_A8B8G8R8;
    frame.width = width;
    frame.height = height;
    const bool visible = check(sceDisplaySetFrameBuf(&frame, SCE_DISPLAY_SETBUF_NEXTFRAME), "display");
    if (report) std::fclose(report);
    if (visible) {
        SceCtrlData pad{};
        do {
            sceDisplayWaitVblankStart();
            sceCtrlPeekBufferPositive(0, &pad, 1);
        } while (!(pad.buttons & SCE_CTRL_START));
    }
    return visible && pass ? 0 : 1;
}
