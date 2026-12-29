#include "translate.hpp"
#include "core/internal.hpp"
#include "spirv/spirv_pipeline.hpp"
#include <glslang/Public/ResourceLimits.h>
#include <glslang/Public/ShaderLang.h>
#include <glslang/SPIRV/GlslangToSpv.h>
#include <spirv-tools/libspirv.hpp>
#include <spirv_cross/spirv_glsl.hpp>
#include <stdexcept>

namespace gxpu {
namespace {
void validate(const Module& words, bool fragment) {
    spvtools::SpirvTools tools(SPV_ENV_VULKAN_1_0);
    std::string error;
    tools.SetMessageConsumer([&](auto, auto, const spv_position_t& pos, const char* message) {
        error = "SPIR-V word " + std::to_string(pos.index) + ": " + message;
    });
    if (!tools.Validate(words)) throw std::runtime_error(error.empty() ? "Invalid SPIR-V" : error);
    spirv_cross::Compiler cross(words);
    auto entries = cross.get_entry_points_and_stages();
    auto model = fragment ? spv::ExecutionModelFragment : spv::ExecutionModelVertex;
    if (entries.size() != 1 || entries.front().name != "main" || entries.front().execution_model != model)
        throw std::runtime_error("Expected one main entry point for the requested stage");
}

// Assign varyings by Vita semantic, independently of declaration order in either stage.
void varying(spirv_cross::Compiler& cross, unsigned id) {
    std::string semantic = cross.get_decoration_string(id, spv::DecorationUserSemantic);
    if (semantic == "POSITION" || semantic == "POSITION0") {
        cross.unset_decoration(id, spv::DecorationLocation);
        cross.set_decoration(id, spv::DecorationBuiltIn, spv::BuiltInPosition);
        return;
    }
    unsigned index = 0;
    if (!semantic.empty() && semantic.back() >= '0' && semantic.back() <= '9') {
        index = semantic.back() - '0';
        semantic.pop_back();
    }
    if (semantic == "TEXCOORD") index += 2;
    else if (semantic != "COLOR" || index >= 2)
        throw std::runtime_error("Unsupported stage varying " + semantic);
    cross.set_decoration(id, spv::DecorationLocation, index);
    cross.set_name(id, "gxp" + semantic + std::to_string(index < 2 ? index : index-2));
}
} // namespace

Module read_module(std::string_view bytes, bool fragment) {
    if (bytes.size() < 20 || bytes.size() % 4) throw std::runtime_error("Invalid SPIR-V byte count");
    Module words(bytes.size()/4);
    for (size_t i = 0; i < bytes.size(); ++i)
        words[i/4] |= uint32_t(static_cast<unsigned char>(bytes[i])) << (8*(i%4));
    validate(words, fragment);
    return words;
}

// Recover source only from validated binary instructions. Preserve Vulkan
// matrix semantics and reject resources outside the C99 block convention.
std::string extended_module_source(const Module& words, bool fragment) {
    validate(words, fragment);
    spirv_cross::CompilerGLSL cross(words);
    auto resources = cross.get_shader_resources();
    if (resources.uniform_buffers.size() > 1) return {};
    for (const auto& block : resources.uniform_buffers) {
        const auto& type = cross.get_type(block.base_type_id);
        unsigned offset = 0;
        for (unsigned i = 0; i < type.member_types.size(); ++i) {
            const auto& t = cross.get_type(type.member_types[i]);
            if (cross.type_struct_member_offset(type, i) != offset ||
                t.basetype != spirv_cross::SPIRType::Float || t.width != 32 || t.vecsize != 4 ||
                t.array.size() > 1 || (t.columns != 1 && t.columns != 4)) return {};
            if (t.columns == 4 && (!cross.has_member_decoration(type.self, i, spv::DecorationRowMajor) ||
                                   cross.type_struct_member_matrix_stride(type, i) != 16)) return {};
            if (!t.array.empty() && (t.columns != 1 || !t.array_size_literal[0] || t.array[0] > 30 ||
                                     cross.type_struct_member_array_stride(type, i) != 16)) return {};
            offset += 16 * (t.array.empty() ? t.columns : t.array[0]);
        }
        cross.set_name(block.id, "gxpuBlock");
    }
    spirv_cross::CompilerGLSL::Options options;
    options.version = 450;
    options.vulkan_semantics = true;
    cross.set_common_options(options);
    return cross.compile();
}

static Module build_module(std::string_view source, EShLanguage stage, int version) {
    glslang::TShader shader(stage);
    const char* data = source.data();
    int length = static_cast<int>(source.size());
    shader.setStringsWithLengths(&data, &length, 1);
    shader.setEnvInput(glslang::EShSourceGlsl, stage, glslang::EShClientVulkan, 100);
    shader.setEnvClient(glslang::EShClientVulkan, glslang::EShTargetVulkan_1_0);
    shader.setEnvTarget(glslang::EShTargetSpv, glslang::EShTargetSpv_1_0);
    if (version) shader.setOverrideVersion(version);
    auto flags = EShMessages(EShMsgSpvRules | EShMsgVulkanRules);
    if (!shader.parse(GetDefaultResources(), 450, false, flags))
        throw std::runtime_error(shader.getInfoLog());
    glslang::TProgram program;
    program.addShader(&shader);
    if (!program.link(flags)) throw std::runtime_error(program.getInfoLog());
    Module words;
    glslang::GlslangToSpv(*program.getIntermediate(stage), words);
    validate(words, stage == EShLangFragment);
    return words;
}

Module glsl_module(std::string_view source, bool fragment, bool exact) {
    static const bool initialized = glslang::InitializeProcess();
    if (!initialized) throw std::runtime_error("glslang initialization failed");
    const auto stage = fragment ? EShLangFragment : EShLangVertex;
    // Version 4.50 makes glslang build tables for 14 stages, including ray
    // tracing and meshes. 4.40 needs six and has all that the backend lowers.
    // Retry any rejected source with 4.50, which also words the diagnostics.
    if (!exact && source.starts_with("#version 450") && source.find("__VERSION__") == source.npos) {
        try { return build_module(source, stage, 440); }
        catch (const std::runtime_error&) {}
    }
    return build_module(source, stage, 0);
}

std::string export_glsl(const std::string& cg, bool fragment) {
    VscCompileRequest request{};
    request.stage = fragment ? VSC_STAGE_FRAGMENT : VSC_STAGE_VERTEX;
    request.entrypoint = "main";
    request.source = cg.data();
    request.source_size = cg.size();
    vsc::FrontendOutput front;
    if (!vsc::cg_to_spirv(request, front))
        throw std::runtime_error(front.diagnostics.empty() ? "Cg translation failed" : front.diagnostics.front().message);
    vsc::PreparedSpirv prepared;
    vsc::Diagnostic error;
    if (!vsc::prepare_spirv(request.stage, "main", front.spirv.data(), front.spirv.size(), prepared, error))
        throw std::runtime_error(error.message);
    spirv_cross::CompilerGLSL cross(std::move(prepared.words));
    auto resources = cross.get_shader_resources();
    for (const auto& r : fragment ? resources.stage_inputs : resources.stage_outputs)
        varying(cross, r.id);
    for (const auto& sampler : resources.sampled_images) {
        auto semantic = cross.get_decoration_string(sampler.id, spv::DecorationUserSemantic);
        if (semantic.starts_with("TEXUNIT")) {
            unsigned unit = std::stoul(semantic.substr(7));
            if (unit >= 16) throw std::runtime_error("Unsupported texture unit");
            cross.set_decoration(sampler.id, spv::DecorationBinding, unit);
        }
    }
    for (const auto& block : resources.uniform_buffers) {
        // The Cg frontend transposes matrices and emits vector * matrix.
        // Store each resulting column as one contiguous GXM uniform row.
        const auto& members = cross.get_type(block.base_type_id).member_types;
        for (unsigned i = 0; i < members.size(); ++i) {
            if (cross.has_member_decoration(block.base_type_id, i, spv::DecorationRowMajor)) {
                cross.unset_member_decoration(block.base_type_id, i, spv::DecorationRowMajor);
                cross.set_member_decoration(block.base_type_id, i, spv::DecorationColMajor);
            }
        }
        cross.set_name(block.base_type_id, fragment ? "FragmentUniforms" : "VertexUniforms");
        cross.set_name(block.id, "gxpUniforms");
        cross.set_decoration(block.id, spv::DecorationBinding, fragment ? 17 : 16);
    }
    spirv_cross::CompilerGLSL::Options options;
    options.version = 450;
    options.vulkan_semantics = true;
    cross.set_common_options(options);
    return cross.compile();
}
} // namespace gxpu
