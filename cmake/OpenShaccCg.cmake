if(CMAKE_CROSSCOMPILING)
    message(FATAL_ERROR "The open-shacccg integration currently targets desktop builds")
endif()
set(upstream "${CMAKE_CURRENT_LIST_DIR}/../build/upstream")
set(prefix "${CMAKE_CURRENT_LIST_DIR}/../build/compiler-${CMAKE_HOST_SYSTEM_NAME}/install")
if(NOT EXISTS "${prefix}/include/glslang" OR NOT EXISTS "${prefix}/include/spirv_cross/spirv_cross.hpp"
   OR NOT EXISTS "${upstream}/glslang/glslang/MachineIndependent/localintermediate.h"
   OR NOT EXISTS "${upstream}/SPIRV-Headers/include/spirv/unified1/GLSL.std.450.h")
    message(STATUS "Preparing pinned shader dependencies for the desktop CLI")
    execute_process(COMMAND "${CMAKE_COMMAND}" -E env "CMAKE_GENERATOR=${CMAKE_GENERATOR}"
                    "${CMAKE_COMMAND}" -P "${CMAKE_CURRENT_LIST_DIR}/BuildShaderDeps.cmake"
                    COMMAND_ERROR_IS_FATAL ANY)
endif()
list(PREPEND CMAKE_PREFIX_PATH "${prefix}")
set(OPENSHACCG_ENABLE_GLSLANG ON CACHE BOOL "" FORCE)
set(OPENSHACCG_ENABLE_SPIRV_TOOLS ON CACHE BOOL "" FORCE)
set(OPENSHACCG_ENABLE_SPIRV_CROSS ON CACHE BOOL "" FORCE)
add_subdirectory("${CMAKE_CURRENT_LIST_DIR}/../third_party/open-shacccg" open-shacccg EXCLUDE_FROM_ALL)
target_compile_features(openshacccg_core PRIVATE cxx_std_20)
target_include_directories(openshacccg_core PRIVATE "${upstream}/SPIRV-Headers/include"
    "${upstream}/glslang" "${CMAKE_CURRENT_SOURCE_DIR}/src/compiler")

target_sources(openshacccg_core PRIVATE src/compiler/lower.cpp)
target_sources(gxputils PRIVATE src/compile.cpp)
target_link_libraries(gxputils PRIVATE openshacccg_core)
