#ifdef GXP_PRISM
#include "../prism/scene.hpp"
#else
#include "scene.hpp"
#endif
#include <gxp.h>
#include <psp2/io/fcntl.h>
#include <psp2/ctrl.h>
#include <psp2/display.h>
#include <psp2/gxm.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/sysmem.h>
#include <psp2/kernel/processmgr.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

extern "C" {
unsigned int sceUserMainThreadStackSize = 1024 * 1024;
int _newlib_heap_size_user = 32 * 1024 * 1024;
}

namespace {
#ifdef GXP_PRISM
using namespace prism;
constexpr auto logPath = "ux0:data/gxputils/prism.txt";
constexpr auto appName = "GXP PRISM";
constexpr auto capturePath = "ux0:data/gxputils/prism-%s-%s.rgba";
#else
using namespace cube;
constexpr unsigned uniformWords=4;
constexpr auto logPath = "ux0:data/gxputils/cube.txt";
constexpr auto appName = "GXP CUBE";
constexpr auto capturePath = "ux0:data/gxputils/cube-%s-%s.rgba";
#endif
bool logOk = true;

// Close and sync each checkpoint.
void checkpoint(const char* message) {
    const auto fd = sceIoOpen(logPath,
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

bool check(int rc, const char* operation) {
    if (rc >= 0) return true;
    char msg[256];
    std::snprintf(msg, sizeof msg, "FAIL 0x%08X %s", unsigned(rc), operation);
    checkpoint(msg);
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

// Keep borrowed parameter names and patched program data alive through teardown.
struct Shader {
    alignas(64) unsigned char bytes[16384];
    GxpProgram parsed{};
    SceGxmShaderPatcherId id = nullptr;

    const SceGxmProgram* program() const {
        return reinterpret_cast<const SceGxmProgram*>(bytes);
    }

    bool load(const char* path, GxpStage stage) {
        checkpoint(path);
        auto* file = std::fopen(path, "rb");
        if (!file) return check(-1, path);
        const auto n = std::fread(bytes, 1, sizeof bytes, file);
        const bool ok = std::fgetc(file) == EOF && !std::ferror(file);
        std::fclose(file);
        if (!ok) return check(-1, "GXP read or size");
        return validate(n, stage);
    }

    static constexpr unsigned sourceCapacity = 16384;
    SceUInt64 compileUs = 0;

    static int freeUserMemory() {
        SceKernelFreeMemorySizeInfo info{};
        info.size = sizeof info;
        return sceKernelGetFreeMemorySize(&info) < 0 ? -1 : info.size_user;
    }

    bool compile(const char* path, GxpStage stage, bool glsl) {
        checkpoint(path);
        char source[sourceCapacity];
        auto* file = std::fopen(path, "rb");
        if (!file) return check(-1, path);
        auto length = std::fread(source, 1, sizeof source, file);
        bool ok = std::fgetc(file) == EOF && !std::ferror(file);
        std::fclose(file);
        if (!ok) return check(-1, "source read or size");
        size_t size, offset;
        auto compileSource = glsl ? gxp_compile_glsl : gxp_compile_cg;
        const int before = freeUserMemory();
        const auto start = sceKernelGetProcessTimeWide();
        auto rc = compileSource(stage, source, length, bytes, sizeof bytes, &size, &offset);
        compileUs = sceKernelGetProcessTimeWide() - start;
        const int after = freeUserMemory();
        char profile[224];
        std::snprintf(profile, sizeof profile,
                      "profile %s %s compile_us=%llu source_bytes=%u gxp_bytes=%u "
                      "free_user_before=%d free_user_after=%d status=%d",
                      glsl ? "GLSL" : "Cg", stage == GXP_STAGE_VERTEX ? "vertex" : "fragment",
                      static_cast<unsigned long long>(compileUs), unsigned(length), unsigned(size),
                      before, after, int(rc));
        checkpoint(profile);
        if (rc != GXP_SUCCESS) {
            char msg[160];
            std::snprintf(msg, sizeof msg, "%s at byte %u", gxp_result_string(rc), unsigned(offset));
            checkpoint(msg);
            return false;
        }
        return validate(size, stage);
    }

    bool validate(size_t n, GxpStage stage) {
        auto rc = gxp_parse(&parsed, bytes, n);
        if (rc != GXP_SUCCESS) return check(-1, gxp_result_string(rc));
        if (parsed.stage != stage || !parsed.primary.size) return check(-1, "stage or stream");
        char msg[96];
        std::snprintf(msg, sizeof msg, "libgxp: %u bytes, %u instructions, %u parameters",
                      unsigned(n), unsigned(parsed.primary.size / 8), unsigned(parsed.parameter_count));
        checkpoint(msg);
        return true;
    }

    bool find(const char* name, GxpCategory category, GxpParameter& param) const {
        for (unsigned i = 0; i < parsed.parameter_count; ++i) {
            if (gxp_get_parameter(&parsed, i, &param) != GXP_SUCCESS) break;
            if (param.category == category && !std::strcmp(param.name, name)) return true;
        }
        return check(-1, name);
    }

    bool attach(SceGxmShaderPatcher* patcher) {
        TRY(sceGxmProgramCheck(program()));
        TRY(sceGxmShaderPatcherRegisterProgram(patcher, program(), &id));
        return true;
    }
};

alignas(64) unsigned char host[SCE_GXM_MINIMUM_CONTEXT_HOST_MEM_SIZE];

struct Programs {
    Shader vertex, fragment;
    GxpParameter position, uv, mvp, tint, sampler;

    bool inspect(bool glsl) {
        if (!vertex.load(glsl ? "app0:glsl_v.gxp" : "app0:cube_v.gxp", GXP_STAGE_VERTEX) ||
            !fragment.load(glsl ? "app0:glsl_f.gxp" : "app0:cube_f.gxp", GXP_STAGE_FRAGMENT)) return false;
        return reflect();
    }

    bool compile(bool glsl) {
        checkpoint(glsl ? "Compiling GLSL with libgxp" : "Compiling Cg with libgxp");
        bool ok = vertex.compile(glsl ? "app0:cube.vert" : "app0:cube_v.cg", GXP_STAGE_VERTEX, glsl) &&
                  fragment.compile(glsl ? "app0:cube.frag" : "app0:cube_f.cg", GXP_STAGE_FRAGMENT, glsl) && reflect();
        if (ok) {
            char summary[128];
            std::snprintf(summary, sizeof summary, "profile %s pair compile_us=%llu source_capacity=%u gxp_capacity=%u",
                          glsl ? "GLSL" : "Cg", static_cast<unsigned long long>(vertex.compileUs + fragment.compileUs),
                          Shader::sourceCapacity, unsigned(sizeof vertex.bytes + sizeof fragment.bytes));
            checkpoint(summary);
        }
        checkpoint(ok ? "Runtime shaders ready" : "Runtime compilation failed");
        return ok && logOk;
    }

    bool reflect() {
        if (!vertex.find("position", GXP_CATEGORY_ATTRIBUTE, position) ||
            !vertex.find("uv", GXP_CATEGORY_ATTRIBUTE, uv) ||
            !vertex.find("mvp", GXP_CATEGORY_UNIFORM, mvp) ||
            !fragment.find("tint", GXP_CATEGORY_UNIFORM, tint) ||
            !fragment.find("surface", GXP_CATEGORY_SAMPLER, sampler)) return false;
        if (position.components != 4 || uv.components < 2 || mvp.array_size != 4 ||
            mvp.components != 4 || tint.components != 4 || tint.array_size != uniformWords/4 || sampler.resource_index >= 16 ||
            position.resource_index > 124 || uv.resource_index > 126)
            return check(-1, "Unexpected shader interface");
        return true;
    }
};

Programs cgPair, glslPair, runtimePair, liveGlslPair;
std::atomic<int> displayError{};

int display(void* base) {
    SceDisplayFrameBuf frame{};
    frame.size = sizeof frame;
    frame.base = base;
    frame.pitch = pitch;
    frame.width = width;
    frame.height = height;
    frame.pixelformat = SCE_DISPLAY_PIXELFORMAT_A8B8G8R8;
    return sceDisplaySetFrameBuf(&frame, SCE_DISPLAY_SETBUF_NEXTFRAME);
}

struct Buffer {
    Block pixels;
    SceGxmColorSurface color{};
    SceGxmSyncObject* sync = nullptr;

    bool create() {
        constexpr unsigned bytes = pitch * height * sizeof(Pixel);
        if (!pixels.allocate(bytes, true) || !pixels.map(bytes)) return false;
        TRY(sceGxmColorSurfaceInit(&color, SCE_GXM_COLOR_FORMAT_A8B8G8R8, SCE_GXM_COLOR_SURFACE_LINEAR,
            SCE_GXM_COLOR_SURFACE_SCALE_NONE, SCE_GXM_OUTPUT_REGISTER_SIZE_32BIT,
            width, height, pitch, pixels.base));
        TRY(sceGxmSyncObjectCreate(&sync));
        return true;
    }

    ~Buffer() {
        if (sync) sceGxmSyncObjectDestroy(sync);
    }
};

struct Renderer {
    Programs& shaders;
    explicit Renderer(Programs& pair) : shaders(pair) {}

    Block vdm, vertexRing, fragmentRing, usseRing, pool, vertexCode, fragmentCode, geometry;
    SceGxmContext* context = nullptr;
    SceGxmRenderTarget* target = nullptr;
    SceGxmShaderPatcher* patcher = nullptr;
    SceGxmVertexProgram* vp = nullptr;
    SceGxmFragmentProgram* fp = nullptr;
    Block atlas;
    Buffer buffers[2];
    SceGxmTexture texture{};
    const SceGxmProgramParameter *transform = nullptr, *color = nullptr;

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
        auto& [vertex, fragment, position, uv, mvp, tint, sampler] = shaders;
        if (!vertex.attach(patcher) || !fragment.attach(patcher)) return false;
        transform = sceGxmProgramFindParameterByName(vertex.program(), mvp.name);
        color = sceGxmProgramFindParameterByName(fragment.program(), tint.name);
        if (!transform || !color) return check(-1, "GXM uniforms");
        SceGxmVertexAttribute attributes[2]{};
        for (unsigned i = 0; i < 2; ++i) {
            auto& attr = attributes[i];
            attr.offset = i ? offsetof(Vertex, uv) : 0;
            attr.format = SCE_GXM_ATTRIBUTE_FORMAT_F32;
            attr.componentCount = i ? 2 : 4;
            attr.regIndex = i ? uv.resource_index : position.resource_index;
        }
        SceGxmVertexStream stream{sizeof(Vertex), SCE_GXM_INDEX_SOURCE_INDEX_16BIT};
        TRY(sceGxmShaderPatcherCreateVertexProgram(patcher, vertex.id, attributes, 2, &stream, 1, &vp));
        const SceGxmBlendInfo* blend = nullptr;
#ifdef GXP_PRISM
        SceGxmBlendInfo alpha{};
        alpha.colorMask = SCE_GXM_COLOR_MASK_ALL;
        alpha.colorFunc = alpha.alphaFunc = SCE_GXM_BLEND_FUNC_ADD;
        alpha.colorSrc = SCE_GXM_BLEND_FACTOR_SRC_ALPHA;
        alpha.colorDst = alpha.alphaDst = SCE_GXM_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        alpha.alphaSrc = SCE_GXM_BLEND_FACTOR_ONE;
        blend = &alpha;
#endif
        TRY(sceGxmShaderPatcherCreateFragmentProgram(patcher, fragment.id,
            SCE_GXM_OUTPUT_REGISTER_FORMAT_UCHAR4, SCE_GXM_MULTISAMPLE_NONE, blend, vertex.program(), &fp));
        checkpoint("Patched both programs");
        if (!buffers[0].create() || !buffers[1].create() || !geometry.map(4096) ||
            !atlas.map(pitch*atlasHeight*sizeof(Pixel))) return false;
        static_assert(sizeof(Mesh) <= 4096);
        buildMesh(*static_cast<Mesh*>(geometry.base));
        paint(static_cast<Pixel*>(atlas.base));
        TRY(sceGxmTextureInitLinear(&texture, atlas.base, SCE_GXM_TEXTURE_FORMAT_A8B8G8R8,
                                    pitch, atlasHeight, 1));
        TRY(sceGxmTextureSetMinFilter(&texture, SCE_GXM_TEXTURE_FILTER_LINEAR));
        TRY(sceGxmTextureSetMagFilter(&texture, SCE_GXM_TEXTURE_FILTER_LINEAR));
        return true;
    }

    bool drawTile(unsigned index, const float* matrix, const float* rgba, unsigned count) {
        void* data = nullptr;
        TRY(sceGxmReserveVertexDefaultUniformBuffer(context, &data));
        TRY(sceGxmSetUniformDataF(data, transform, 0, 16, matrix));
        TRY(sceGxmReserveFragmentDefaultUniformBuffer(context, &data));
        TRY(sceGxmSetUniformDataF(data, color, 0, uniformWords, rgba));
        auto* mesh = static_cast<Mesh*>(geometry.base);
        TRY(sceGxmDraw(context, SCE_GXM_PRIMITIVE_TRIANGLES, SCE_GXM_INDEX_FORMAT_U16,
                       mesh->indices + 6*index, count));
        return true;
    }

#ifdef GXP_PRISM
    Effects effects;
#else
    bool quad(unsigned index, const float* matrix, float light) {
        const float rgba[] = {light, light, light, 1};
        return drawTile(index, matrix, rgba, 6);
    }
#endif

    bool draw(float angle) {
        sceGxmSetViewport(context, 480, 480, 272, -272, .5f, .5f);
        sceGxmSetCullMode(context, SCE_GXM_CULL_NONE);
        sceGxmSetFrontDepthFunc(context, SCE_GXM_DEPTH_FUNC_ALWAYS);
        sceGxmSetFrontDepthWriteEnable(context, SCE_GXM_DEPTH_WRITE_DISABLED);
        sceGxmSetVertexProgram(context, vp);
        sceGxmSetFragmentProgram(context, fp);
        TRY(sceGxmSetVertexStream(context, 0, geometry.base));
        TRY(sceGxmSetFragmentTexture(context, shaders.sampler.resource_index, &texture));
#ifdef GXP_PRISM
        return effects.draw(angle, [this](unsigned tile, const float* matrix, const float* rgba, unsigned count) {
            return drawTile(tile, matrix, rgba, count);
        });
#else
        constexpr float identity[] = {1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};
        if (!quad(0, identity, 1)) return false;
        View view(angle);
        for (unsigned i = 0; i < 6; ++i) {
            const float facing = view.facing(faces[i]);
            // Camera must lie outside the face plane, beyond the unit half extent.
            if (facing * View::distance > 1 &&
                !quad(i+1, view.matrix, .66f + .34f*facing)) return false;
        }
        return true;
#endif
    }

    bool run() {
        if (!initialize() || !link()) return false;
        checkpoint("Submitting first scene");
        unsigned back = 1;
        // A held menu choice must not also toggle a scene effect.
        unsigned previous = SCE_CTRL_CIRCLE | SCE_CTRL_CROSS | SCE_CTRL_SQUARE | SCE_CTRL_TRIANGLE;
        bool paused = false;
        float angle = .69f;
        for (unsigned frame = 0; ; ++frame) {
            TRY(displayError.load());
            SceCtrlData pad{};
            if (sceCtrlPeekBufferPositive(0, &pad, 1) > 0) {
                if (pad.buttons & SCE_CTRL_START) return true;
                if (pad.buttons & ~previous & SCE_CTRL_CROSS) paused = !paused;
#ifdef GXP_PRISM
                if (pad.buttons & ~previous & SCE_CTRL_SQUARE) effects.view = (effects.view+1)%6;
                if (pad.buttons & ~previous & SCE_CTRL_TRIANGLE) effects.metal = !effects.metal;
                if (pad.buttons & ~previous & SCE_CTRL_CIRCLE) effects.relief = effects.relief>0 ? 0 : 1;
                if (pad.buttons & SCE_CTRL_UP) effects.roughness = std::min(1.f,effects.roughness+.01f);
                if (pad.buttons & SCE_CTRL_DOWN) effects.roughness = std::max(0.f,effects.roughness-.01f);
                if (pad.buttons & SCE_CTRL_LTRIGGER) effects.relief = std::max(0.f,effects.relief-.02f);
                if (pad.buttons & SCE_CTRL_RTRIGGER) effects.relief = std::min(1.f,effects.relief+.02f);
                if (pad.buttons & SCE_CTRL_LEFT) angle -= .045f;
                if (pad.buttons & SCE_CTRL_RIGHT) angle += .045f;
#endif
                previous = pad.buttons;
            }
#if defined(GXP_PRISM) && defined(GXP_CUBE_CAPTURE)
            static constexpr const char* views[] = {
                "start", "height", "normal", "metallic", "roughness", "specular",
                "smooth", "rough", "steel", "end"
            };
            effects.view = frame <= 5 ? frame : 0;
            effects.relief = frame == 6 ? 0.f : 1.f;
            effects.roughness = frame == 7 ? .8f : 0.f;
            effects.metal = frame == 8;
            angle = .69f + (frame == 9 ? .012f * 89 : 0.f);
#endif
            auto& buffer = buffers[back];
            TRY(sceGxmBeginScene(context, 0, target, nullptr, nullptr, buffer.sync,
                                 &buffer.color, nullptr));
            const bool ok = draw(angle);
            TRY(sceGxmEndScene(context, nullptr, nullptr));
            if (!ok) return false;
            TRY(sceGxmPadHeartbeat(&buffer.color, buffer.sync));
            TRY(sceGxmDisplayQueueAddEntry(buffers[1-back].sync, buffer.sync, &buffer.pixels.base));
            if (!frame) checkpoint("First scene queued");
#ifdef GXP_CUBE_CAPTURE
#ifdef GXP_PRISM
            const char* snapshot = views[frame];
            constexpr unsigned last = 9;
#else
            const char* snapshot = frame == 0 ? "start" : frame == 89 ? "end" : nullptr;
            constexpr unsigned last = 89;
#endif
            if (snapshot) {
                sceGxmDisplayQueueFinish();
                sceGxmFinish(context);
                char path[80];
                std::snprintf(path, sizeof path, capturePath,
                              &shaders == &cgPair ? "cg" : &shaders == &runtimePair ? "runtime" :
                              &shaders == &liveGlslPair ? "live-glsl" : "glsl", snapshot);
                const int fd = sceIoOpen(path, SCE_O_CREAT | SCE_O_TRUNC | SCE_O_WRONLY, 0666);
                TRY(fd);
                Pixel row[width];
                auto* pixels = static_cast<const Pixel*>(buffer.pixels.base);
                for (unsigned y = 0; y < height; ++y) {
                    std::memcpy(row, pixels + y*pitch, sizeof row);
                    const auto n = sceIoWrite(fd, row, sizeof row);
                    if (n != sizeof row) {
                        sceIoClose(fd);
                        return check(n < 0 ? n : -1, "frame row");
                    }
                }
                sceIoClose(fd);
                if (frame == last) return true;
            }
#endif
            back = 1-back;
            if (!paused) {
                angle += .012f;
                if (angle >= 12.566371f) angle -= 12.566371f;
            }
        }
    }

    ~Renderer() {
        auto& vertex = shaders.vertex;
        auto& fragment = shaders.fragment;
        if (fp) sceGxmShaderPatcherReleaseFragmentProgram(patcher, fp);
        if (vp) sceGxmShaderPatcherReleaseVertexProgram(patcher, vp);
        if (fragment.id) sceGxmShaderPatcherUnregisterProgram(patcher, fragment.id);
        if (vertex.id) sceGxmShaderPatcherUnregisterProgram(patcher, vertex.id);
        if (patcher) sceGxmShaderPatcherDestroy(patcher);
        if (target) sceGxmDestroyRenderTarget(target);
        if (context) sceGxmDestroyContext(context);
    }
};

bool render(void* menu, Programs* selected) {
    checkpoint("Initializing GXM");
    SceGxmInitializeParams init{};
    init.displayQueueMaxPendingCount = 1;
    init.displayQueueCallback = [](const void* data) {
        void* base = nullptr;
        std::memcpy(&base, data, sizeof base);
        int rc = display(base);
        if (rc >= 0) rc = sceDisplayWaitVblankStart();
        if (rc < 0) displayError.store(rc);
    };
    init.displayQueueCallbackDataSize = sizeof(void*);
    init.parameterBufferSize = SCE_GXM_DEFAULT_PARAMETER_BUFFER_SIZE;
    TRY(sceGxmInitialize(&init));
    bool result = true;
    for (Programs* pair : {&cgPair, &glslPair, &runtimePair, &liveGlslPair}) {
        if (selected && selected != pair) continue;
        if (!result) break;
        checkpoint(pair == &cgPair ? "Rendering Cg" : pair == &runtimePair ? "Rendering runtime Cg" :
                   pair == &liveGlslPair ? "Rendering runtime GLSL" : "Rendering GLSL");
        Renderer renderer(*pair);
        result = renderer.run();
        sceGxmDisplayQueueFinish();
        if (renderer.context) sceGxmFinish(renderer.context);
        if (!check(displayError.load(), "display callback")) result = false;
        // Switch back to the CPU buffer before releasing either color surface.
        if (display(menu) < 0 || sceDisplayWaitVblankStart() < 0) {
            for (auto& buffer : renderer.buffers) buffer.pixels.id = -1;
            result = check(-1, "restore display");
        }
    }
    sceGxmTerminate();
    return result;
}

// Small CPU-drawn 3x5 font. The screen is independent of both cube shaders.
void text(Pixel* pixels, unsigned y, const char* message, Pixel color) {
    constexpr char alphabet[] = "01.ACEFGILOPSU VBXTRQMN";
    constexpr unsigned glyphs[] = {0x7b6f,0x2492,0x0002,0x2bed,0x7927,0x79e7,0x79e4,0x796f,
                                   0x7497,0x4927,0x7b6f,0x7be4,0x79cf,0x5b6f,0,0x5b6a,
                                   0x6bae,0x5aad,0x7492,0x6bad,0x7b7b,0x5fed,0x5bed};
    static_assert(sizeof glyphs / sizeof *glyphs == sizeof alphabet - 1);
    for (unsigned i = 0; message[i] && i < 22; ++i) {
        const auto* found = std::strchr(alphabet, message[i]);
        if (!found) continue;
        auto bits = glyphs[found - alphabet];
        for (unsigned row = 0; row < 50; ++row)
            for (unsigned x = 0; x < 30; ++x)
                if (bits & (1u << (14 - 3 * (row / 10) - x / 10)))
                    pixels[(y + row) * pitch + 64 + i * 40 + x] = color;
    }
}
} // namespace

int main() {
    sceIoMkdir("ux0:data/gxputils", 0777);
#ifdef GXP_PRISM
    checkpoint("GXP Prism CPU check");
#else
    checkpoint("GXP Cube CPU check");
#endif
    Block menu;
    if (!menu.allocate(pitch*height*sizeof(Pixel), true)) return 1;
    auto* pixels = static_cast<Pixel*>(menu.base);
    const bool ok = cgPair.inspect(false) && glslPair.inspect(true) && logOk;
    std::fill_n(pixels, pitch*height, 0xff301710u);
    text(pixels, 28, appName, 0xffcbe833);
    text(pixels, 108, ok ? "CPU PASS" : "CPU FAIL", ok ? 0xffffffff : 0xff6060ff);
    if (ok) {
        text(pixels, 174, "X   CG", 0xffffffff);
        text(pixels, 235, "O   GLSL", 0xffffffff);
        text(pixels, 296, "SQUARE   LIVE CG", 0xffffffff);
        text(pixels, 357, "TRIANGLE LIVE GLSL", 0xffffffff);
    }
    text(pixels, 462, "START   EXIT", 0xffffffff);
    if (!check(display(pixels), "menu")) return 1;
    menu.id = -1; // OS reclaims the active scanout buffer on process exit.
    Programs* selected = nullptr;
#ifndef GXP_CUBE_CAPTURE
    checkpoint(ok ? "CPU pass, waiting for X, O, Square, Triangle or START" : "CPU fail, waiting for START");
    bool released = false;
    for (;;) {
        sceDisplayWaitVblankStart();
        SceCtrlData pad{};
        if (sceCtrlPeekBufferPositive(0, &pad, 1) <= 0) continue;
        if (pad.buttons & SCE_CTRL_START) return ok ? 0 : 1;
        if (!(pad.buttons & (SCE_CTRL_CROSS | SCE_CTRL_CIRCLE | SCE_CTRL_SQUARE | SCE_CTRL_TRIANGLE))) released = true;
        else if (ok && logOk && released) {
            if (pad.buttons & (SCE_CTRL_SQUARE | SCE_CTRL_TRIANGLE)) {
                bool glsl = (pad.buttons & SCE_CTRL_TRIANGLE) != 0;
                selected = glsl ? &liveGlslPair : &runtimePair;
                if (!selected->compile(glsl)) {
                    unsigned y = glsl ? 357 : 296;
                    std::fill_n(pixels + y*pitch, 50*pitch, 0xff301710u);
                    text(pixels, y, glsl ? "LIVE GLSL FAIL" : "LIVE CG FAIL", 0xff6060ff);
                    checkpoint("No GXM submission. Use X, O or START");
                    released = false;
                    continue;
                }
            } else selected = (pad.buttons & SCE_CTRL_CIRCLE) ? &glslPair : &cgPair;
            break;
        }
    }
#else
    if (!ok || !runtimePair.compile(false) || !liveGlslPair.compile(true)) return 1;
#endif
    if (!ok || !render(pixels, selected)) {
        checkpoint("Render failed");
        return 1;
    }
#ifdef GXP_PRISM
    checkpoint("Prism complete");
#else
    checkpoint("Cube complete");
#endif
    return 0;
}
