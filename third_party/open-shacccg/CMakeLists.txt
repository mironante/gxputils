cmake_minimum_required(VERSION 3.16)
project(open_shacccg LANGUAGES C CXX)

option(OPENSHACCG_ENABLE_GLSLANG "Enable experimental glslang HLSL/Cg frontend adapter" OFF)
option(OPENSHACCG_ENABLE_SPIRV_TOOLS "Optimize SPIR-V with SPIRV-Tools before Vita lowering" OFF)
option(OPENSHACCG_ENABLE_SPIRV_CROSS "Validate/reflect SPIR-V with SPIRV-Cross before Vita lowering" OFF)

set(CMAKE_CXX_EXTENSIONS OFF)

set(OPENSHACCG_CORE_SOURCES
    src/core/allocator.cpp
    src/core/compiler.cpp
    src/frontend/cg_compat.cpp
    src/spirv/spirv_cross_adapter.cpp
    src/spirv/spirv_pipeline.cpp
    src/spirv/spirv_reader.cpp
    src/backend/backend.cpp
    src/backend/machine_ir.cpp
    src/backend/program_builder.cpp
    src/backend/typed_ir.cpp
    src/backend/shader_profiles.cpp
    src/gxp/gxp_writer.cpp
    src/gxp/gxp_reader.cpp
    src/usse/usse.cpp
)

if(OPENSHACCG_ENABLE_SPIRV_TOOLS)
    find_package(SPIRV-Tools-opt CONFIG REQUIRED)
endif()

if(OPENSHACCG_ENABLE_GLSLANG)
    find_package(glslang CONFIG REQUIRED)
endif()

if(OPENSHACCG_ENABLE_SPIRV_CROSS)
    find_path(OPENSHACCG_SPIRV_CROSS_INCLUDE_DIR spirv_cross/spirv_cross.hpp REQUIRED)
    find_library(OPENSHACCG_SPIRV_CROSS_CORE_LIBRARY NAMES spirv-cross-core REQUIRED)
endif()

function(openshacccg_configure_target target)
    target_include_directories(${target} PUBLIC include PRIVATE src)
    target_compile_definitions(${target} PRIVATE
        $<$<BOOL:${OPENSHACCG_ENABLE_GLSLANG}>:OPENSHACCG_ENABLE_GLSLANG=1;ENABLE_HLSL=1>
        $<$<BOOL:${OPENSHACCG_ENABLE_SPIRV_TOOLS}>:OPENSHACCG_ENABLE_SPIRV_TOOLS=1>
        $<$<BOOL:${OPENSHACCG_ENABLE_SPIRV_CROSS}>:OPENSHACCG_ENABLE_SPIRV_CROSS=1>
    )
    if(OPENSHACCG_ENABLE_SPIRV_TOOLS)
        target_link_libraries(${target} PRIVATE SPIRV-Tools-opt)
    endif()
    if(OPENSHACCG_ENABLE_GLSLANG)
        target_link_libraries(${target} PRIVATE
            glslang::glslang
            glslang::SPIRV
            glslang::glslang-default-resource-limits
        )
    endif()
    if(OPENSHACCG_ENABLE_SPIRV_CROSS)
        target_include_directories(${target} PRIVATE ${OPENSHACCG_SPIRV_CROSS_INCLUDE_DIR})
        target_link_libraries(${target} PRIVATE ${OPENSHACCG_SPIRV_CROSS_CORE_LIBRARY})
    endif()
endfunction()

add_library(openshacccg_core STATIC ${OPENSHACCG_CORE_SOURCES})
openshacccg_configure_target(openshacccg_core)
