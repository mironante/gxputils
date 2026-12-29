cmake_minimum_required(VERSION 3.24)
find_package(Git REQUIRED)
get_filename_component(root "${CMAKE_CURRENT_LIST_DIR}/.." ABSOLUTE)
set(sources "${root}/build/upstream")
set(base "${root}/build/compiler-${CMAKE_HOST_SYSTEM_NAME}")
set(prefix "${base}/install")
if(NOT DEFINED jobs)
    set(jobs 4)
endif()

function(checkout repo revision)
    get_filename_component(name "${repo}" NAME)
    set(dir "${sources}/${name}")
    if(NOT EXISTS "${dir}")
        file(MAKE_DIRECTORY "${dir}")
        execute_process(COMMAND "${GIT_EXECUTABLE}" init -q "${dir}" COMMAND_ERROR_IS_FATAL ANY)
    endif()
    if(NOT EXISTS "${dir}/.git")
        message(FATAL_ERROR "Expected a Git checkout at ${dir}")
    endif()
    execute_process(COMMAND "${GIT_EXECUTABLE}" -C "${dir}" rev-parse --verify HEAD
                    OUTPUT_VARIABLE head OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
    if(NOT head)
        execute_process(COMMAND "${GIT_EXECUTABLE}" -C "${dir}" fetch --depth=1
                        "https://github.com/${repo}.git" "${revision}" COMMAND_ERROR_IS_FATAL ANY)
        execute_process(COMMAND "${GIT_EXECUTABLE}" -c core.autocrlf=false -C "${dir}"
                        checkout --detach "${revision}" COMMAND_ERROR_IS_FATAL ANY)
    elseif(NOT head STREQUAL revision)
        message(FATAL_ERROR "Expected ${name} ${revision} in ${dir}, found ${head}")
    endif()
endfunction()

function(install_dep name)
    set(dir "${base}/${name}")
    execute_process(COMMAND "${CMAKE_COMMAND}" -S "${sources}/${name}" -B "${dir}"
        "-DCMAKE_INSTALL_PREFIX=${prefix}" "-DCMAKE_PREFIX_PATH=${prefix}"
        -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_LIBDIR=lib ${ARGN}
        COMMAND_ERROR_IS_FATAL ANY)
    execute_process(COMMAND "${CMAKE_COMMAND}" --build "${dir}" --config Release
        --parallel "${jobs}" COMMAND_ERROR_IS_FATAL ANY)
    execute_process(COMMAND "${CMAKE_COMMAND}" --install "${dir}" --config Release
        COMMAND_ERROR_IS_FATAL ANY)
endfunction()

# Khronos Vulkan SDK 1.4.328.0. Tools and Headers match glslang's known_good.json.
checkout(KhronosGroup/SPIRV-Headers 01e0577914a75a2569c846778c2f93aa8e6feddd)
checkout(KhronosGroup/SPIRV-Tools 7f2d9ee926f98fc77a3ed1e1e0f113b8c9c49458)
checkout(KhronosGroup/glslang a57276bf558f5cf94d3a9854ebdf5a2236849a5a)
# The adapter needs Compiler::get_ir(), absent from the SDK's Cross revision.
checkout(KhronosGroup/SPIRV-Cross 41c2648c7d1d45b9c97922af2f6ad75e26802c29)
# The pinned HLSL parser dereferences a null node after `u++` on a uniform inside
# a call. Its prefix form already reports the same error and stops.
set(grammar "${sources}/glslang/glslang/HLSL/hlslGrammar.cpp")
set(postfix "node = parseContext.handleLvalue(loc, \"unary operator\", node);\n")
set(guard "            if (node == nullptr)\n                return false;\n")
file(READ "${grammar}" text)
string(FIND "${text}" "${postfix}${guard}" found)
if(found EQUAL -1)
    string(FIND "${text}" "${postfix}            break;" found)
    if(found EQUAL -1)
        message(FATAL_ERROR "Cannot patch ${grammar}")
    endif()
    string(REPLACE "${postfix}            break;" "${postfix}${guard}            break;" text "${text}")
    file(WRITE "${grammar}" "${text}")
endif()
install_dep(SPIRV-Tools "-DSPIRV-Headers_SOURCE_DIR=${sources}/SPIRV-Headers"
    -DSPIRV_SKIP_EXECUTABLES=ON -DSPIRV_WERROR=OFF)
install_dep(glslang -DALLOW_EXTERNAL_SPIRV_TOOLS=ON -DENABLE_OPT=ON -DENABLE_HLSL=ON
    -DENABLE_GLSLANG_BINARIES=OFF -DGLSLANG_TESTS=OFF
    # Unoptimized and sanitized builds of the CLI refer to glslang type information.
    -DENABLE_RTTI=ON)
install_dep(SPIRV-Cross -DSPIRV_CROSS_CLI=OFF -DSPIRV_CROSS_ENABLE_TESTS=OFF
    -DSPIRV_CROSS_ENABLE_GLSL=ON -DSPIRV_CROSS_ENABLE_HLSL=OFF -DSPIRV_CROSS_ENABLE_MSL=OFF
    -DSPIRV_CROSS_ENABLE_CPP=OFF -DSPIRV_CROSS_ENABLE_REFLECT=OFF -DSPIRV_CROSS_ENABLE_C_API=OFF
    -DSPIRV_CROSS_ENABLE_UTIL=OFF)
