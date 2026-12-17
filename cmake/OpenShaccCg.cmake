if(CMAKE_CROSSCOMPILING)
    message(FATAL_ERROR "The open-shacccg integration currently targets desktop builds")
endif()
set(upstream "${CMAKE_CURRENT_LIST_DIR}/../build/upstream")
set(prefix "${CMAKE_CURRENT_LIST_DIR}/../build/compiler-${CMAKE_HOST_SYSTEM_NAME}/install")
if(NOT EXISTS "${upstream}/open-shacccg/CMakeLists.txt" OR NOT EXISTS "${prefix}/include/glslang")
    message(FATAL_ERROR "Run cmake -P cmake/BuildShaderDeps.cmake before configuring the compiler")
endif()
list(PREPEND CMAKE_PREFIX_PATH "${prefix}")
set(OPENSHACCG_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(OPENSHACCG_ENABLE_GLSLANG ON CACHE BOOL "" FORCE)
set(OPENSHACCG_ENABLE_SPIRV_TOOLS ON CACHE BOOL "" FORCE)
set(OPENSHACCG_ENABLE_SPIRV_CROSS ON CACHE BOOL "" FORCE)
add_subdirectory("${upstream}/open-shacccg" open-shacccg EXCLUDE_FROM_ALL)
target_compile_features(openshacccg_core PRIVATE cxx_std_20)
target_include_directories(openshacccg_core PRIVATE "${upstream}/SPIRV-Headers/include"
    "${upstream}/glslang" "${CMAKE_CURRENT_SOURCE_DIR}/src/compiler")

# Insert two private hooks into build-tree copies of the pinned sources.
function(gxp_compiler_hook path header anchor hook)
    set(source "${upstream}/open-shacccg/src/${path}.cpp")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${source}")
    file(READ "${source}" code)
    string(FIND "${code}" "${anchor}" offset)
    if(offset EQUAL -1)
        message(FATAL_ERROR "Unexpected open-shacccg revision in ${path}")
    endif()
    string(REPLACE "${anchor}" "${hook}\n    ${anchor}" code "${code}")
    set_source_files_properties("${source}" TARGET_DIRECTORY openshacccg_core PROPERTIES HEADER_FILE_ONLY TRUE)
    set(copy "${CMAKE_CURRENT_BINARY_DIR}/hooks/${path}.cpp")
    file(CONFIGURE OUTPUT "${copy}" CONTENT "#include \"${header}\"\n${code}" @ONLY)
    target_sources(openshacccg_core PRIVATE "${copy}")
endfunction()
gxp_compiler_hook(frontend/cg_compat swizzles.hpp "glslang::GlslangToSpv(" [=[
    gxpu::CgSelectors selectors;
    intermediate->getTreeRoot()->traverse(&selectors);
    if (selectors.error) {
        out.diagnostics.push_back({VSC_DIAG_ERROR,0x1014,0,0,selectors.error});
        return false;
    }
]=])
gxp_compiler_hook(backend/backend lower.hpp "backend::TypedShader portable(" [=[
    if (gxpu::lower(stage == VSC_STAGE_FRAGMENT, prepared.words, out.gxp, typed_why))
        return true;
]=])
# The location-based profile emits TEXCOORD1 for a second color input.
# Route these shaders through the semantic-aware lowering pass.
gxp_compiler_hook(spirv/spirv_cross_adapter lower.hpp "for (const auto &resource : reflected.stage_inputs)" [=[
    if (stage == backend::TypedStage::Fragment) {
        for (const auto &input : reflected.stage_inputs) {
            if (compiler.get_decoration_string(input.id, spv::DecorationUserSemantic) == "COLOR1") {
                error = "COLOR1 needs semantic-aware lowering";
                return false;
            }
        }
    }
]=])
target_sources(openshacccg_core PRIVATE src/compiler/lower.cpp)
# This upstream revision uses std::array in shader_profiles.cpp without its header.
if(MSVC)
    target_compile_options(openshacccg_core PRIVATE /FIarray)
else()
    target_compile_options(openshacccg_core PRIVATE -include array)
endif()
target_sources(gxputils PRIVATE src/compile.cpp)
target_link_libraries(gxputils PRIVATE openshacccg_core)
target_compile_definitions(gxputils PRIVATE GXP_ENABLE_OPENSHACCCG=1)
