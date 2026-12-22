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
constexpr auto appName = "PRISM GPU 03.20";
constexpr auto capturePath = "ux0:data/gxputils/prism-%s-%s.rgba";
#else
using namespace cube;
constexpr unsigned uniformWords=4;
constexpr auto logPath = "ux0:data/gxputils/cube.txt";
constexpr auto appName = "GXP CUBE";
constexpr auto capturePath = "ux0:data/gxputils/cube-%s-%s.rgba";
#endif
bool logOk = true;
int firstError = 0;
char failedOperation[46]{};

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
    if (!firstError) {
        firstError = rc;
        if (!std::strncmp(operation, "sce", 3)) operation += 3;
        for (unsigned i=0; i+1<sizeof failedOperation && operation[i] && operation[i]!='('; ++i) {
            char c = operation[i];
            failedOperation[i] = c >= 'a' && c <= 'z' ? c-'a'+'A' : c;
        }
    }
    char msg[256];
    std::snprintf(msg, sizeof msg, "FAIL 0x%08X %s", unsigned(rc), operation);
    checkpoint(msg);
    return false;
}
#define TRY(call) do { if (!check((call), #call)) return false; } while (false)

enum class Map { None, Data, Vertex, Fragment };

struct Block {
    SceUID id = -1;
    unsigned capacity = 0;
    void* base = nullptr;
    Map mapping = Map::None;

    bool allocate(unsigned size, bool display = false) {
        const unsigned alignment = display ? 256 * 1024 : 4096;
        if (!size || size > UINT32_MAX - (alignment - 1)) return check(-1,"allocation size");
        capacity = (size + alignment - 1) & ~(alignment - 1);
        const auto type = display ? SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW
                                  : SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE;
        id = sceKernelAllocMemBlock("gxputils", type, capacity, nullptr);
        TRY(id);
        TRY(sceKernelGetMemBlockBase(id, &base));
        return true;
    }

    bool map(const char* label, unsigned size, Map kind = Map::Data, unsigned* offset = nullptr) {
        if (!base && !allocate(size)) return false;
        if (!size || size > capacity) return check(-1,"map size");
        // Pass the page-rounded allocation to GXM, keeping the logical
        // texture dimensions separate from the mapped extent.
        int rc;
        if (kind == Map::Vertex)
            rc = sceGxmMapVertexUsseMemory(base, capacity, offset);
        else if (kind == Map::Fragment)
            rc = sceGxmMapFragmentUsseMemory(base, capacity, offset);
        else
            rc = sceGxmMapMemory(base, capacity, SCE_GXM_MEMORY_ATTRIB_RW);
        if (rc < 0) {
            char message[128];
            std::snprintf(message,sizeof message,"map %s requested=%u mapped=%u",label,size,capacity);
            return check(rc,message);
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

    bool compile(const char* path, GxpStage stage, bool glsl, const char* label=nullptr) {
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
                      glsl ? "GLSL" : "Cg", label ? label : stage == GXP_STAGE_VERTEX ? "vertex" : "fragment",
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

#ifdef GXP_REFERENCE_GLASS
bool sdkGlass=false;
#endif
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

    bool create(unsigned stride=pitch) {
        const unsigned bytes = stride * height * sizeof(Pixel);
        if (!pixels.allocate(bytes, true) || !pixels.map("pixels", bytes)) return false;
        TRY(sceGxmColorSurfaceInit(&color, SCE_GXM_COLOR_FORMAT_A8B8G8R8, SCE_GXM_COLOR_SURFACE_LINEAR,
            SCE_GXM_COLOR_SURFACE_SCALE_NONE, SCE_GXM_OUTPUT_REGISTER_SIZE_32BIT,
            width, height, stride, pixels.base));
        TRY(sceGxmSyncObjectCreate(&sync));
        return true;
    }

    ~Buffer() {
        if (sync) sceGxmSyncObjectDestroy(sync);
    }
};

#ifdef GXP_PRISM
void adjust(Effects& effects, float& angle, unsigned buttons, unsigned previous) {
    if (buttons & ~previous & SCE_CTRL_SQUARE) effects.view = (effects.view+1)%6;
    if ((buttons & SCE_CTRL_LTRIGGER) && (buttons & ~previous & SCE_CTRL_SELECT)) {
        effects.transmission=!effects.transmission;
        checkpoint(effects.transmission ? "Refraction enabled" : "Single pass glass");
    } else if (buttons & ~previous & SCE_CTRL_SELECT) {
        effects.focusGlass(!effects.focus);
        if (effects.focus) angle=.32f;
    }
    if (buttons & ~previous & SCE_CTRL_TRIANGLE) {
        if (effects.focus) effects.bend=!effects.bend;
        else effects.metal=!effects.metal;
    }
    if (buttons & ~previous & SCE_CTRL_CIRCLE) effects.relief = effects.relief>0 ? 0 : 1;
    if (buttons & SCE_CTRL_UP) effects.roughness = std::min(1.f,effects.roughness+.01f);
    if (buttons & SCE_CTRL_DOWN) effects.roughness = std::max(0.f,effects.roughness-.01f);
    if (buttons & SCE_CTRL_LTRIGGER) effects.relief = std::max(0.f,effects.relief-.02f);
    if (buttons & SCE_CTRL_RTRIGGER) effects.relief = std::min(1.f,effects.relief+.02f);
    if (buttons & SCE_CTRL_LEFT) angle -= .045f;
    if (buttons & SCE_CTRL_RIGHT) angle += .045f;
}
#endif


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
#ifdef GXP_PRISM
    Block depth;
    Buffer opaque;
    Shader glass, copyShader;
    SceGxmFragmentProgram* copyFP=nullptr;
    const SceGxmProgramParameter* copyTint=nullptr;
    SceGxmFragmentProgram *glassFP=nullptr, *maskFP=nullptr;
    const SceGxmProgramParameter* optics=nullptr;
    SceGxmTexture sceneTexture{};
    float glassMatrix[16]{};
    SceGxmDepthStencilSurface depthSurface{};
#endif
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
        if (!vdm.map("vdm", c.vdmRingBufferMemSize) || !vertexRing.map("vertexRing", c.vertexRingBufferMemSize) ||
            !fragmentRing.map("fragmentRing", c.fragmentRingBufferMemSize) ||
            !usseRing.map("usseRing", c.fragmentUsseRingBufferMemSize, Map::Fragment, &c.fragmentUsseRingBufferOffset))
            return false;
        c.vdmRingBufferMem = vdm.base;
        c.vertexRingBufferMem = vertexRing.base;
        c.fragmentRingBufferMem = fragmentRing.base;
        c.fragmentUsseRingBufferMem = usseRing.base;
        TRY(sceGxmCreateContext(&c, &context));
        SceGxmRenderTargetParams t{};
        t.width = width;
        t.height = height;
#ifdef GXP_PRISM
        t.scenesPerFrame = 2;
#else
        t.scenesPerFrame = 1;
#endif
        t.multisampleMode = SCE_GXM_MULTISAMPLE_NONE;
        t.driverMemBlock = -1;
        TRY(sceGxmCreateRenderTarget(&t, &target));

        SceGxmShaderPatcherParams p{};
        p.hostAllocCallback = [](void*, SceSize n) { return std::malloc(n); };
        p.hostFreeCallback = [](void*, void* ptr) { std::free(ptr); };
        p.bufferMemSize = p.vertexUsseMemSize = p.fragmentUsseMemSize = 128 * 1024;
        if (!pool.map("pool", p.bufferMemSize) ||
            !vertexCode.map("vertexCode", p.vertexUsseMemSize, Map::Vertex, &p.vertexUsseOffset) ||
            !fragmentCode.map("fragmentCode", p.fragmentUsseMemSize, Map::Fragment, &p.fragmentUsseOffset))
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
#ifdef GXP_PRISM
        constexpr unsigned tw=atlasWidth, th=atlasHeight;
        bool glsl=&shaders==&glslPair || &shaders==&liveGlslPair;
        bool live=&shaders==&runtimePair || &shaders==&liveGlslPair;
        if (!copyShader.load("app0:copy_f.gxp",GXP_STAGE_FRAGMENT) || !copyShader.attach(patcher)) return false;
        copyTint=sceGxmProgramFindParameterByName(copyShader.program(),"tint");
        if (!copyTint) return check(-1,"copy uniforms");
        TRY(sceGxmShaderPatcherCreateFragmentProgram(patcher,copyShader.id,SCE_GXM_OUTPUT_REGISTER_FORMAT_UCHAR4,
            SCE_GXM_MULTISAMPLE_NONE,nullptr,vertex.program(),&copyFP));
        bool loaded=
#ifdef GXP_REFERENCE_GLASS
            sdkGlass ? glass.load("app0:reference_glass.gxp",GXP_STAGE_FRAGMENT) :
#endif
            live ? glass.compile(glsl?"app0:glass.frag":"app0:glass_f.cg",GXP_STAGE_FRAGMENT,glsl,"glass")
                         : glass.load(glsl?"app0:glass_glsl_f.gxp":"app0:glass_f.gxp",GXP_STAGE_FRAGMENT);
        if (!loaded || !glass.attach(patcher)) return false;
        optics=sceGxmProgramFindParameterByName(glass.program(),"tint");
        if (!optics) return check(-1,"glass uniforms");
        TRY(sceGxmShaderPatcherCreateFragmentProgram(patcher,glass.id,SCE_GXM_OUTPUT_REGISTER_FORMAT_UCHAR4,
            SCE_GXM_MULTISAMPLE_NONE,nullptr,vertex.program(),&glassFP));
        // Keep RGB intact. Zero alpha marks glass fragments that pass opaque depth.
        SceGxmBlendInfo mask{};
        mask.colorMask=SCE_GXM_COLOR_MASK_A;
        mask.alphaFunc=mask.colorFunc=SCE_GXM_BLEND_FUNC_NONE;
        TRY(sceGxmShaderPatcherCreateFragmentProgram(patcher,fragment.id,SCE_GXM_OUTPUT_REGISTER_FORMAT_UCHAR4,
            SCE_GXM_MULTISAMPLE_NONE,&mask,vertex.program(),&maskFP));
        if (!opaque.create(width)) return false;
        TRY(sceGxmTextureInitLinear(&sceneTexture,opaque.pixels.base,SCE_GXM_TEXTURE_FORMAT_A8B8G8R8,width,height,1));
        TRY(sceGxmTextureSetMinFilter(&sceneTexture,SCE_GXM_TEXTURE_FILTER_LINEAR));
        TRY(sceGxmTextureSetMagFilter(&sceneTexture,SCE_GXM_TEXTURE_FILTER_LINEAR));
        if (!depth.map("depth",width*height*4)) return false;
        TRY(sceGxmDepthStencilSurfaceInit(&depthSurface,SCE_GXM_DEPTH_STENCIL_FORMAT_S8D24,
            SCE_GXM_DEPTH_STENCIL_SURFACE_TILED,width,depth.base,nullptr));
        sceGxmDepthStencilSurfaceSetBackgroundDepth(&depthSurface,1.f);
        sceGxmDepthStencilSurfaceSetBackgroundStencil(&depthSurface,0);
#else
        constexpr unsigned tw=pitch, th=atlasHeight;
#endif
        if (!buffers[0].create() || !buffers[1].create() || !geometry.map("geometry", sizeof(Mesh)) ||
            !atlas.map("atlas", tw*th*sizeof(Pixel))) return false;

        buildMesh(*static_cast<Mesh*>(geometry.base));
#ifdef GXP_PRISM
        // Avoid random reads from uncached GPU memory during atlas generation.
        auto* staging = static_cast<Pixel*>(std::calloc(tw*th,sizeof(Pixel)));
        if (!staging) return check(-1,"atlas allocation");
        paint(staging);
        std::memcpy(atlas.base,staging,tw*th*sizeof(Pixel));
        std::free(staging);
#else
        paint(static_cast<Pixel*>(atlas.base));
#endif
        TRY(sceGxmTextureInitLinear(&texture, atlas.base, SCE_GXM_TEXTURE_FORMAT_A8B8G8R8,
                                    tw, th, 1));
        TRY(sceGxmTextureSetMinFilter(&texture, SCE_GXM_TEXTURE_FILTER_LINEAR));
        TRY(sceGxmTextureSetMagFilter(&texture, SCE_GXM_TEXTURE_FILTER_LINEAR));
        return true;
    }

    bool drawTile(unsigned index, const float* matrix, const float* rgba, unsigned count,
                  const SceGxmProgramParameter* settings=nullptr, unsigned words=16) {
        void* data = nullptr;
        TRY(sceGxmReserveVertexDefaultUniformBuffer(context, &data));
        TRY(sceGxmSetUniformDataF(data, transform, 0, 16, matrix));
        TRY(sceGxmReserveFragmentDefaultUniformBuffer(context, &data));
        TRY(sceGxmSetUniformDataF(data, settings ? settings : color, 0, settings ? words : uniformWords, rgba));
        auto* mesh = static_cast<Mesh*>(geometry.base);
        TRY(sceGxmDraw(context, SCE_GXM_PRIMITIVE_TRIANGLES, SCE_GXM_INDEX_FORMAT_U16,
                       mesh->indices + index, count));
        return true;
    }

#ifdef GXP_PRISM
    Effects effects;
    bool loggedGlass=false;
    // A frozen camera distinguishes changes in identical submissions from
    // animated highlights. Only read completed display buffers in this mode.
    Pixel* baseline=nullptr;
    unsigned frozen=0, peakChanges=0;
    // Measure submission through GXM completion, excluding presentation.
    // These are serialized wall times, not GPU timestamp queries.
    struct PassTiming {
        static constexpr unsigned samples=32;
        unsigned left=0;
        unsigned long long start=0, split=0, first=0, second=0, peak=0;

        void begin() {
            *this={};
            left=samples+4;
            checkpoint("Render timing started");
        }
        void record(bool glassPass) {
            const auto end=sceKernelGetProcessTimeWide();
            if (left<=samples) {
                first+=(glassPass ? split : end)-start;
                if (glassPass) second+=end-split;
                peak=std::max<unsigned long long>(peak,end-start);
            }
            if (--left) return;
            char msg[192];
            std::snprintf(msg,sizeof msg,
                "timing frames=%u glass=%u first_us=%llu composite_us=%llu mean_us=%llu peak_us=%llu",
                samples,unsigned(glassPass),first/samples,second/samples,(first+second)/samples,peak);
            checkpoint(msg);
        }
    } timing;

    bool stabilityFrame(const Buffer& buffer) {
        sceGxmDisplayQueueFinish();
        sceGxmFinish(context);
        const auto* data=static_cast<const Pixel*>(buffer.pixels.base);
        if (!baseline) {
            baseline=static_cast<Pixel*>(std::malloc(width*height*sizeof(Pixel)));
            if (!baseline) return check(-1,"stability buffer");
            peakChanges=0;
        }
        unsigned changed=0;
        for (unsigned y=0;y<height;++y) {
            auto* row=baseline+y*width;
            if (frozen==16) std::memcpy(row,data+y*pitch,width*sizeof(Pixel));
            else for (unsigned x=0;x<width;++x)
                changed+=((row[x]^data[y*pitch+x])&0xffffffu)!=0;
        }
        peakChanges=std::max(peakChanges,changed);
        if (!--frozen) {
            char msg[128];
            std::snprintf(msg,sizeof msg,"stability frames=16 max_changed_rgb_pixels=%u glass=%u",
                          peakChanges,unsigned(effects.transmission));
            checkpoint(msg);
            std::free(baseline);
            baseline=nullptr;
        }
        return true;
    }

    bool drawGlass() {
        const auto& mesh=*static_cast<const Mesh*>(geometry.base);
        sceGxmSetViewport(context,480,480,272,-272,.5f,.5f);
        sceGxmSetCullMode(context,SCE_GXM_CULL_NONE);
        sceGxmSetFrontDepthFunc(context,SCE_GXM_DEPTH_FUNC_ALWAYS);
        sceGxmSetFrontDepthWriteEnable(context,SCE_GXM_DEPTH_WRITE_DISABLED);
        sceGxmSetFrontStencilFunc(context,SCE_GXM_STENCIL_FUNC_ALWAYS,SCE_GXM_STENCIL_OP_KEEP,
            SCE_GXM_STENCIL_OP_KEEP,SCE_GXM_STENCIL_OP_KEEP,0xff,0xff);
        sceGxmSetVertexProgram(context,vp);
        sceGxmSetFragmentProgram(context,copyFP);
        TRY(sceGxmSetVertexStream(context,0,geometry.base));
        TRY(sceGxmSetFragmentTexture(context,0,&sceneTexture));
        constexpr float identity[]={1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};
        constexpr float whiteTint[]={1,1,1,1};
        if (!drawTile(mesh.screen.first,identity,whiteTint,mesh.screen.count,copyTint,4)) return false;
        sceGxmSetFragmentProgram(context,glassFP);
        const float* m=glassMatrix;
        auto view=[&](V p) {
            auto row=[&](int i){return m[i]*p.x+m[i+1]*p.y+m[i+2]*p.z+m[i+3];};
            return V{row(0)*width/(2.144507f*height),row(4)/2.144507f,row(12)};
        };
        auto point=[&](unsigned j) {
            const float* v=mesh.vertices[mesh.indices[j]].position;
            return view({v[0],v[1],v[2]});
        };
        for (unsigned i=0;i<mesh.lens.count;i+=3) {
            unsigned j=mesh.lens.first+i;
            V a=point(j),u=point(j+1)-a,v=point(j+2)-a;
            V n=unit(cross(u,v));
            if (dot(n,a-view({}))<0) n=n*(-1);
            if (dot(n,a)>=0) continue;
            float face[]={a.x,a.y,a.z,effects.bend?1.f/1.5f:1.f,
                          u.x,u.y,u.z,1.7f, v.x,v.y,v.z,0, n.x,n.y,n.z,0};
            if (!drawTile(j,m,face,3,optics)) return false;
        }
        return true;
    }
#else
    bool quad(unsigned index, const float* matrix, float light) {
        const float rgba[] = {light, light, light, 1};
        return drawTile(6*index, matrix, rgba, 6);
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
        return effects.draw(angle, [this](Shape shape, const float* matrix, const float* rgba) {
            if (shape==Glass && !effects.view && effects.transmission) {
                std::memcpy(glassMatrix,matrix,sizeof glassMatrix);
                auto range=static_cast<const Mesh*>(geometry.base)->ranges[Glass];
                float mask[uniformWords]={0,0,0,-2};
                sceGxmSetFrontDepthFunc(context,SCE_GXM_DEPTH_FUNC_LESS_EQUAL);
                sceGxmSetFrontDepthWriteEnable(context,SCE_GXM_DEPTH_WRITE_DISABLED);
                sceGxmSetFragmentProgram(context,maskFP);
                return drawTile(range.first,matrix,mask,range.count);
            }
            auto range=static_cast<const Mesh*>(geometry.base)->ranges[shape];
            const bool cast=rgba[3]<-1.5f;
            const bool overlay=cast || shape==Shadow || shape==Glow || shape==Glass;
            sceGxmSetFrontStencilRef(context,0);
            sceGxmSetFrontStencilFunc(context,cast?SCE_GXM_STENCIL_FUNC_EQUAL:SCE_GXM_STENCIL_FUNC_ALWAYS,
                SCE_GXM_STENCIL_OP_KEEP,SCE_GXM_STENCIL_OP_KEEP,
                cast?SCE_GXM_STENCIL_OP_INCR:SCE_GXM_STENCIL_OP_KEEP,0xff,0xff);
            sceGxmSetFrontDepthFunc(context,shape==Sky?SCE_GXM_DEPTH_FUNC_ALWAYS:SCE_GXM_DEPTH_FUNC_LESS_EQUAL);
            sceGxmSetFrontDepthWriteEnable(context,overlay?SCE_GXM_DEPTH_WRITE_DISABLED:SCE_GXM_DEPTH_WRITE_ENABLED);
            return drawTile(range.first, matrix, rgba, range.count);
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
#ifdef GXP_PRISM
        auto started = sceKernelGetProcessTimeWide();
#ifndef GXP_CUBE_CAPTURE
        TRY(sceCtrlSetSamplingMode(SCE_CTRL_MODE_ANALOG));
        auto previousTick=started;
        float delta=0;
#endif
#endif
        float angle = .69f;
        for (unsigned frame = 0; ; ++frame) {
            TRY(displayError.load());
            SceCtrlData pad{};
            if (sceCtrlPeekBufferPositive(0, &pad, 1) > 0) {
                if (pad.buttons & SCE_CTRL_START) return true;
#ifdef GXP_PRISM
#ifndef GXP_CUBE_CAPTURE
                const bool select=!frozen && !timing.left && (pad.buttons & ~previous & SCE_CTRL_SELECT);
                if (select && (pad.buttons & SCE_CTRL_CROSS)) {
                    paused=true;
                    timing.begin();
                } else if (select && (pad.buttons & SCE_CTRL_RTRIGGER)) {
                    frozen=16;
                    paused=true;
                    checkpoint("Stability check started");
                }
#endif
                if (!frozen && !timing.left) {
#endif
                if (pad.buttons & ~previous & SCE_CTRL_CROSS) paused = !paused;
#ifdef GXP_PRISM
                adjust(effects, angle, pad.buttons, previous);
#ifndef GXP_CUBE_CAPTURE
                const auto now=sceKernelGetProcessTimeWide();
                delta=std::min(.1f,float(now-previousTick)*1e-6f);
                effects.camera.orbit(pad.lx,pad.ly,delta,pad.ry);
                previousTick=now;
#endif
                }
#endif
                previous = pad.buttons;
            }
#if defined(GXP_PRISM) && defined(GXP_CUBE_CAPTURE)
            static constexpr const char* views[] = {
                "start", "height", "normal", "metallic", "roughness", "specular",
                "smooth", "rough", "steel", "end", "orbit", "reverse", "glass", "straight", "single"
            };
            constexpr unsigned captureCount=sizeof views/sizeof *views;
            if (frame==captureCount) frozen=16;
            effects.view = frame <= 5 ? frame : 0;
            effects.relief = frame == 6 ? 0.f : 1.f;
            effects.roughness = frame == 7 ? .8f : 0.f;
            effects.metal = frame == 8;
            effects.camera={};
            if (frame==10) effects.camera.orbit(255,72,.47f);
            if (frame==11) effects.camera.yaw+=pi;
            if (frame>=12) {
                effects.focusGlass(true);
                effects.bend=frame!=13;
                effects.transmission=frame!=14;
            }
            angle = frame>=12 ? .32f : .69f + (frame == 9 ? .012f * 89 : 0.f);
#endif
            auto& buffer = buffers[back];
#ifdef GXP_PRISM
            auto* depthTarget=&depthSurface;
            bool refract=effects.needsGlass(angle);
            if (refract && !loggedGlass) {
                checkpoint("First glass pass");
                loggedGlass=true;
            }
            auto& first=refract ? opaque : buffer;
            if (timing.left) {
                sceGxmDisplayQueueFinish();
                sceGxmFinish(context);
                timing.start=sceKernelGetProcessTimeWide();
            }
#else
            auto& first=buffer;
            SceGxmDepthStencilSurface* depthTarget=nullptr;
#endif
            TRY(sceGxmBeginScene(context, 0, target, nullptr, nullptr, first.sync,
                                 &first.color, depthTarget));
            const bool ok = draw(angle);
            TRY(sceGxmEndScene(context, nullptr, nullptr));
            if (!ok) return false;
#ifdef GXP_PRISM
            if (refract) {
                // The same allocation switches from render target to sampled texture.
                // Complete the scene before binding it as input on physical SGX.
                sceGxmFinish(context);
                if (timing.left) timing.split=sceKernelGetProcessTimeWide();
                TRY(sceGxmBeginScene(context,0,target,nullptr,nullptr,buffer.sync,&buffer.color,nullptr));
                bool composed=drawGlass();
                TRY(sceGxmEndScene(context,nullptr,nullptr));
                if (!composed) return false;
            }
            if (timing.left) {
                sceGxmFinish(context);
                timing.record(refract);
            }
#endif
            TRY(sceGxmPadHeartbeat(&buffer.color, buffer.sync));
            TRY(sceGxmDisplayQueueAddEntry(buffers[1-back].sync, buffer.sync, &buffer.pixels.base));
            if (!frame) checkpoint("First scene queued");
#ifdef GXP_PRISM
            if (frozen) {
                if (!stabilityFrame(buffer)) return false;
#ifdef GXP_CUBE_CAPTURE
                if (!frozen) timing.begin();
                back=1-back;
                continue;
#endif
            }
#ifdef GXP_CUBE_CAPTURE
            if (frame>=captureCount) {
                if (!timing.left) return true;
                back=1-back;
                continue;
            }
#endif
            if (frame==0 || frame==59 || frame==299) {
                sceGxmDisplayQueueFinish();
                sceGxmFinish(context);
                auto elapsed = sceKernelGetProcessTimeWide()-started;
                auto* fb = static_cast<const Pixel*>(buffer.pixels.base);
                char msg[160];
                std::snprintf(msg,sizeof msg,"display frames=%u elapsed_us=%llu fps_x10=%u bg=%08X center=%08X",
                    frame+1, static_cast<unsigned long long>(elapsed),
                    unsigned((frame+1)*10000000ULL/(elapsed+1)),unsigned(fb[80*pitch+80]),unsigned(fb[216*pitch+480]));
                checkpoint(msg);
            }
#endif
#ifdef GXP_CUBE_CAPTURE
#ifdef GXP_PRISM
            const char* snapshot = views[frame];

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
#ifndef GXP_PRISM
                if (frame == last) return true;
#endif
            }
#endif
            back = 1-back;
            if (!paused) {
                angle += .012f;
                #ifndef GXP_PRISM
                if (angle >= 12.566371f) angle -= 12.566371f;
#endif
            }
        }
    }

    ~Renderer() {
        auto& vertex = shaders.vertex;
        auto& fragment = shaders.fragment;
#ifdef GXP_PRISM
        std::free(baseline);
        if (copyFP) sceGxmShaderPatcherReleaseFragmentProgram(patcher,copyFP);
        if (copyShader.id) sceGxmShaderPatcherUnregisterProgram(patcher,copyShader.id);
        if (maskFP) sceGxmShaderPatcherReleaseFragmentProgram(patcher,maskFP);
        if (glassFP) sceGxmShaderPatcherReleaseFragmentProgram(patcher,glassFP);
        if (glass.id) sceGxmShaderPatcherUnregisterProgram(patcher,glass.id);
#endif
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
    constexpr char alphabet[] = "01.ACEFGILOPSU VBXTRQMN23456789DHKJWYZ";
    constexpr unsigned glyphs[] = {0x7b6f,0x2492,0x0002,0x2bed,0x7927,0x79e7,0x79e4,0x796f,
                                   0x7497,0x4927,0x7b6f,0x7be4,0x79cf,0x5b6f,0,0x5b6a,
                                   0x6bae,0x5aad,0x7492,0x6bad,0x7b7b,0x5fed,0x5bed,
                                   0x73e7,0x73cf,0x5bc9,0x79cf,0x79ef,0x7249,0x7bef,0x7bcf,
                                   0x6b6e,0x5bed,0x5bad,0x124e,0x5b7d,0x5a92,0x72a7};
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
#ifdef GXP_PRISM_REFERENCE
    text(pixels, 412, "R   SDK GGX", 0xffcbe833);
#endif
    text(pixels, 472, "START   EXIT", 0xffffffff);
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
#ifdef GXP_PRISM_REFERENCE
        if (released && ok && (pad.buttons & SCE_CTRL_RTRIGGER)) {
            // Keep the same vertex program, textures and render state.
            if (!cgPair.fragment.load("app0:reference.gxp", GXP_STAGE_FRAGMENT) ||
                !cgPair.reflect()) {
                text(pixels, 412, "REFERENCE FAIL", 0xff6060ff);
                return 1;
            }
#ifdef GXP_REFERENCE_GLASS
            sdkGlass=true;
            checkpoint("SDK reference glass selected");
#endif
            checkpoint("SDK reference fragment selected");
            selected=&cgPair;
            break;
        }
#endif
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
    firstError = 0;
    std::memset(failedOperation,0,sizeof failedOperation);
#ifdef GXP_PRISM
    std::fill_n(pixels, pitch*height, 0xff301710u);
    text(pixels, 225, "PREPARING GPU SCENE", 0xffffffff);
#endif
    if (!ok || !render(pixels, selected)) {
        checkpoint("Render failed");
#if defined(GXP_PRISM) && !defined(GXP_CUBE_CAPTURE)
        char code[24];
        std::snprintf(code,sizeof code,"FAIL 0X%08X",unsigned(firstError));
        std::fill_n(pixels,pitch*height,0xff301710u);
        text(pixels,65,code,0xff6060ff);
        text(pixels,160,failedOperation,0xffffffff);
        text(pixels,225,failedOperation+22,0xffffffff);
        text(pixels,415,"START   EXIT",0xffffffff);
        if (display(pixels)>=0) {
            while (sceDisplayWaitVblankStart()>=0) {
                SceCtrlData pad{};
                if (sceCtrlPeekBufferPositive(0,&pad,1)>0 && (pad.buttons&SCE_CTRL_START)) break;
            }
        }
#endif
        return 1;
    }
#ifdef GXP_PRISM
    checkpoint("Prism complete");
#else
    checkpoint("Cube complete");
#endif
    return 0;
}
