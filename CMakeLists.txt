cmake_minimum_required(VERSION 3.24)
project(gxputils VERSION 0.1.0 LANGUAGES C)

set(host_defaults ${PROJECT_IS_TOP_LEVEL})
if(CMAKE_CROSSCOMPILING)
    set(host_defaults OFF)
endif()
option(GXP_BUILD_CLI "Build gxputils" ${host_defaults})
option(GXP_BUILD_TESTS "Build host tests" ${host_defaults})

option(GXP_BUILD_VITA_SAMPLE "Build the C++ Vita inspector VPK" OFF)
option(GXP_BUILD_VITA_TRIANGLE "Build the triangle diagnostic VPK with desktop-compiled shaders" OFF)
option(GXP_BUILD_VITA_COMPILER "Build the runtime Cg compiler VPK" OFF)
option(GXP_BUILD_VITA_CUBE "Build the textured GXM cube VPK" OFF)
if(GXP_BUILD_VITA_CUBE OR GXP_BUILD_VITA_SAMPLE OR GXP_BUILD_VITA_TRIANGLE OR GXP_BUILD_VITA_COMPILER)
    set(vita_apps ON)
endif()
if(GXP_BUILD_CLI OR GXP_BUILD_TESTS OR vita_apps)
    enable_language(CXX)
    set(CMAKE_CXX_STANDARD 20)
    set(CMAKE_CXX_STANDARD_REQUIRED ON)
endif()

add_library(gxp STATIC src/program.c src/usse.c src/flow.c src/regions.c src/dependencies.c src/ir.c src/ssa.c src/values.c)
add_library(gxp::core ALIAS gxp)
include(GNUInstallDirs)
target_include_directories(gxp PUBLIC
    "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>"
    "$<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>")
set_target_properties(gxp PROPERTIES EXPORT_NAME core)
install(TARGETS gxp EXPORT gxpTargets ARCHIVE DESTINATION "${CMAKE_INSTALL_LIBDIR}")
install(FILES include/gxp.h DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}")
install(EXPORT gxpTargets NAMESPACE gxp:: FILE gxpConfig.cmake
        DESTINATION "${CMAKE_INSTALL_LIBDIR}/cmake/gxp")
target_compile_features(gxp PUBLIC c_std_99)
set_target_properties(gxp PROPERTIES C_STANDARD 99 C_EXTENSIONS OFF)

if(vita_apps)
    include("$ENV{VITASDK}/share/vita.cmake" REQUIRED)
endif()
if(GXP_BUILD_VITA_COMPILER)
    add_subdirectory(examples/vita/compiler)
endif()
if(GXP_BUILD_VITA_CUBE)
    add_subdirectory(examples/vita/cube)
endif()
if(GXP_BUILD_VITA_TRIANGLE)
    add_subdirectory(examples/vita/triangle)
endif()
if(GXP_BUILD_VITA_SAMPLE)
    add_executable(gxp_inspect examples/vita/inspect/main.cpp)
    target_link_libraries(gxp_inspect PRIVATE gxp::core)
    vita_create_self(eboot.bin gxp_inspect)
    vita_create_vpk(gxp-inspect.vpk GXPI00001 eboot.bin NAME "GXP Inspector" VERSION "01.00")
endif()

set(listing_sources src/pseudocode.cpp src/math_patterns.cpp src/vector_patterns.cpp src/cg.cpp)
if(GXP_BUILD_CLI)
    add_executable(gxputils src/main.cpp src/inspect.cpp src/structured.cpp ${listing_sources})
    install(TARGETS gxputils RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}")
    target_link_libraries(gxputils PRIVATE gxp::core)
    target_compile_definitions(gxputils PRIVATE GXP_VERSION="${PROJECT_VERSION}")
    include(cmake/OpenShaccCg.cmake)
endif()

if(GXP_BUILD_TESTS)
    enable_testing()
    add_test(NAME installed_core COMMAND "${CMAKE_COMMAND}" "-Dconfig=$<CONFIG>"
        "-Dgenerator=${CMAKE_GENERATOR}" -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/install.cmake")
    add_executable(gxp_c_tests tests/api.c)
    target_link_libraries(gxp_c_tests PRIVATE gxp::core)
    add_test(NAME c_api COMMAND gxp_c_tests)
    add_executable(gxp_usse_tests tests/usse.c)
    target_link_libraries(gxp_usse_tests PRIVATE gxp::core)
    add_test(NAME usse COMMAND gxp_usse_tests)
    add_executable(gxp_listing_tests tests/listing.cpp ${listing_sources})
    target_include_directories(gxp_listing_tests PRIVATE src)
    target_link_libraries(gxp_listing_tests PRIVATE gxp::core)
    add_test(NAME listing COMMAND gxp_listing_tests)
    add_executable(gxp_region_tests tests/regions.c)
    target_link_libraries(gxp_region_tests PRIVATE gxp::core)
    add_test(NAME regions COMMAND gxp_region_tests)
    add_executable(gxp_ssa_tests tests/ssa.c)
    target_link_libraries(gxp_ssa_tests PRIVATE gxp::core)
    add_test(NAME ssa COMMAND gxp_ssa_tests)
    add_executable(gxp_flow_tests tests/flow.c)
    target_link_libraries(gxp_flow_tests PRIVATE gxp::core)
    add_test(NAME flow COMMAND gxp_flow_tests)
    add_executable(gxp_tests tests/program.cpp)
    target_link_libraries(gxp_tests PRIVATE gxp::core)
    add_test(NAME parser COMMAND gxp_tests)
    set_tests_properties(parser PROPERTIES FIXTURES_SETUP synthetic_gxp)
    set(samples_dir "${CMAKE_CURRENT_SOURCE_DIR}/samples")
    if(EXISTS "${samples_dir}/vertexShader.gxp" AND EXISTS "${samples_dir}/fragmentShader.gxp"
       AND EXISTS "${samples_dir}/clear_v.gxp" AND EXISTS "${samples_dir}/clear_f.gxp")
        add_test(NAME local_samples COMMAND gxp_tests --local
                 WORKING_DIRECTORY "${samples_dir}")
        if(GXP_BUILD_CLI)
            add_test(NAME local_math COMMAND gxputils pseudocode "${samples_dir}/vertexShader.gxp")
            set_tests_properties(local_math PROPERTIES PASS_REGULAR_EXPRESSION
                "inverse[(].*normalize[(].*reflect[(].*pow[(].*out.COLOR0.xyz = .*out.COLOR1.xyz = "
                FAIL_REGULAR_EXPRESSION "Partial|Unresolved")
            foreach(shader IN ITEMS clear_v clear_f vertexShader fragmentShader)
                add_test(NAME local_glsl_${shader} COMMAND gxputils decompile
                         "${samples_dir}/${shader}.gxp" --target glsl)
                set_tests_properties(local_glsl_${shader} PROPERTIES PASS_REGULAR_EXPRESSION "#version 450.*void main")
                add_test(NAME local_cg_${shader} COMMAND gxputils decompile
                         "${samples_dir}/${shader}.gxp" --target cg)
                set_tests_properties(local_cg_${shader} PROPERTIES
                    FAIL_REGULAR_EXPRESSION "[?]|Partial|Unresolved")
            endforeach()
            set_tests_properties(local_cg_vertexShader PROPERTIES PASS_REGULAR_EXPRESSION
                "float4x4 gxpInverse4.*float3 COLOR0 : COLOR0.*normalize[(].*reflect[(].*pow[(].*return OUT")
            set_tests_properties(local_cg_fragmentShader PROPERTIES PASS_REGULAR_EXPRESSION
                "uniform sampler2D .*TEXUNIT0.*float3 COLOR0 : COLOR0.*tex2D[(].*return ")
        endif()
    endif()
    if(GXP_BUILD_CLI)
        add_test(NAME info COMMAND gxputils info synthetic.gxp)
        add_test(NAME bindings COMMAND gxputils bindings bindings.gxp)
        add_test(NAME values COMMAND gxputils values values.gxp)
        add_test(NAME pseudocode COMMAND gxputils pseudocode values.gxp)
        set_tests_properties(pseudocode PROPERTIES FIXTURES_REQUIRED synthetic_gxp
                             PASS_REGULAR_EXPRESSION "out.COLOR0 = half4[(]testTint[)]"
                             FAIL_REGULAR_EXPRESSION "Partial|Unresolved")
        add_test(NAME pseudocode_gap COMMAND gxputils pseudocode flow.gxp)
        add_test(NAME cg_vertex COMMAND gxputils decompile passthrough.gxp --target cg)
        add_test(NAME cg_fragment COMMAND gxputils decompile values.gxp --target cg)
        add_test(NAME cg_errors COMMAND ${CMAKE_COMMAND} -DCLI=$<TARGET_FILE:gxputils>
                 -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/cg_errors.cmake")
        set_tests_properties(cg_vertex cg_fragment cg_errors PROPERTIES FIXTURES_REQUIRED synthetic_gxp)
        find_package(Python3 REQUIRED COMPONENTS Interpreter)
        set(GXP_PSP2SHADERPERF "" CACHE FILEPATH "Optional SDK disassembler for synthetic USSE probes")
        if(GXP_PSP2SHADERPERF)
            add_test(NAME sdk_disasm COMMAND Python3::Interpreter
                     "${CMAKE_CURRENT_SOURCE_DIR}/tests/sdk_disasm.py" $<TARGET_FILE:gxputils> "${GXP_PSP2SHADERPERF}")
            set_tests_properties(sdk_disasm PROPERTIES FIXTURES_REQUIRED synthetic_gxp)
        endif()
        set(GXP_PSP2CGC "" CACHE FILEPATH "Optional local reference compiler for SDK round trips")
        add_test(NAME structured COMMAND Python3::Interpreter
                 "${CMAKE_CURRENT_SOURCE_DIR}/tests/structured.py" $<TARGET_FILE:gxputils> ${GXP_PSP2CGC})
        set_tests_properties(structured PROPERTIES FIXTURES_REQUIRED synthetic_gxp)
        set(GXP_VITA3K "" CACHE FILEPATH "Optional Vita3K executable for runtime Cg tests")
        set(GXP_VITA3K_STORAGE "" CACHE PATH "Vita3K storage with GXPC00001 installed")
        if(GXP_VITA3K AND GXP_VITA3K_STORAGE)
            set(runtime_args --vita3k "${GXP_VITA3K}" --storage "${GXP_VITA3K_STORAGE}"
                             --require-layout --require-backend-streams --require-runtime-bytes)
            if(GXP_PSP2CGC)
                list(APPEND runtime_args --psp2cgc "${GXP_PSP2CGC}")
            endif()
            add_test(NAME compare_shacccg COMMAND Python3::Interpreter
                     "${CMAKE_CURRENT_SOURCE_DIR}/tools/check_shacccg.py" $<TARGET_FILE:gxputils>
                     ${runtime_args})
            set_tests_properties(compare_shacccg PROPERTIES RUN_SERIAL TRUE)
        endif()
        if(GXP_PSP2CGC)
            add_test(NAME compare_psp2cgc COMMAND Python3::Interpreter
                     "${CMAKE_CURRENT_SOURCE_DIR}/tools/compare_cg.py" $<TARGET_FILE:gxputils>
                     --psp2cgc "${GXP_PSP2CGC}" --require-layout --require-backend-streams --require-sdk-streams)
            foreach(shader IN ITEMS clear_v clear_f vertexShader fragmentShader)
                if(EXISTS "${samples_dir}/${shader}.gxp" AND EXISTS "${samples_dir}/${shader}.cg")
                    add_test(NAME local_psp2cgc_${shader} COMMAND Python3::Interpreter
                             "${CMAKE_CURRENT_SOURCE_DIR}/tools/check_cg.py" $<TARGET_FILE:gxputils>
                             --psp2cgc "${GXP_PSP2CGC}" --require-sdk-streams --require-backend-streams "${samples_dir}/${shader}.gxp")
                endif()
            endforeach()
        endif()
        if(EXISTS "${samples_dir}/vertexShader.gxp" AND EXISTS "${samples_dir}/vertexShader.cg")
            add_test(NAME local_vertex_pair COMMAND Python3::Interpreter
                     "${CMAKE_CURRENT_SOURCE_DIR}/tools/check_cg.py" $<TARGET_FILE:gxputils>
                     --require-pair-bytes --require-backend-streams "${samples_dir}/vertexShader.gxp")
        endif()
        add_test(NAME inspect COMMAND Python3::Interpreter -B
                 "${CMAKE_CURRENT_SOURCE_DIR}/tests/inspection_cli.py" $<TARGET_FILE:gxputils>)
        set_tests_properties(inspect PROPERTIES FIXTURES_REQUIRED synthetic_gxp)
        add_test(NAME shader_roundtrip COMMAND Python3::Interpreter -B
                 "${CMAKE_CURRENT_SOURCE_DIR}/tests/shader_roundtrip.py" $<TARGET_FILE:gxputils>)
        add_test(NAME compiler_math COMMAND Python3::Interpreter
                 "${CMAKE_CURRENT_SOURCE_DIR}/tests/compiler_math.py" $<TARGET_FILE:gxputils>)
        add_test(NAME compile_cg COMMAND ${CMAKE_COMMAND} -DCLI=$<TARGET_FILE:gxputils>
                 -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/compile_cg.cmake")
        set_tests_properties(compile_cg PROPERTIES FIXTURES_REQUIRED synthetic_gxp)
        set_tests_properties(cg_vertex PROPERTIES PASS_REGULAR_EXPRESSION
            "Output main[(]float4 testTint : POSITION[)].*OUT.POSITION = testTint.*return OUT")
        set_tests_properties(cg_fragment PROPERTIES PASS_REGULAR_EXPRESSION
            "uniform float4 testTint.*half4 main[(][)] : COLOR.*return half4[(]testTint[)]")
        set_tests_properties(pseudocode_gap PROPERTIES FIXTURES_REQUIRED synthetic_gxp
                             PASS_REGULAR_EXPRESSION "Unresolved primary")
        set_tests_properties(values PROPERTIES FIXTURES_REQUIRED synthetic_gxp
                             PASS_REGULAR_EXPRESSION "half[(]testTint.w[)].*out.COLOR0.w = %8"
                             FAIL_REGULAR_EXPRESSION "Partial|Unresolved")
        set_tests_properties(bindings PROPERTIES FIXTURES_REQUIRED synthetic_gxp
                             PASS_REGULAR_EXPRESSION "uniform testTint buffer=0 offset=0 -> sa8[.][.]sa11")
        set_tests_properties(info PROPERTIES PASS_REGULAR_EXPRESSION "uniform float4 testTint")
        add_test(NAME validate COMMAND gxputils validate synthetic.gxp)
        add_test(NAME disasm COMMAND gxputils disasm synthetic.gxp)
        set_tests_properties(disasm PROPERTIES PASS_REGULAR_EXPRESSION "000000a0  0000000000000000  VMAD2")
        add_test(NAME expand_repeats COMMAND gxputils disasm repeated.gxp --expand-repeats)
        set_tests_properties(expand_repeats PROPERTIES PASS_REGULAR_EXPRESSION "dst=r0[.]y src1=r4 src2=i0")
        add_test(NAME cfg COMMAND gxputils cfg flow.gxp --deps)
        set_tests_properties(cfg PROPERTIES PASS_REGULAR_EXPRESSION "loop-header.*BR -> B0.*0 -> 1 op0.src0")
        add_test(NAME dependencies COMMAND gxputils cfg dependencies.gxp --deps)
        set_tests_properties(dependencies PROPERTIES PASS_REGULAR_EXPRESSION "0 -> 3 op0.src0 [(]B0 -> B2[)] lanes=x"
                             FAIL_REGULAR_EXPRESSION "2 -> 3")
        set_tests_properties(info validate disasm expand_repeats cfg dependencies PROPERTIES FIXTURES_REQUIRED synthetic_gxp)
        add_test(NAME reject_source COMMAND gxputils validate "${CMAKE_CURRENT_SOURCE_DIR}/tests/program.cpp")
        set_tests_properties(reject_source PROPERTIES WILL_FAIL TRUE)
    endif()
endif()
