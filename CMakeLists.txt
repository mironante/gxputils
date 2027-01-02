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
option(GXP_BUILD_VITA_PRISM "Build the GXM prism effects showcase" OFF)
option(GXP_BUILD_VITA_CUBE "Build the textured GXM cube VPK" OFF)
if(GXP_BUILD_VITA_PRISM OR GXP_BUILD_VITA_CUBE OR GXP_BUILD_VITA_SAMPLE OR GXP_BUILD_VITA_TRIANGLE OR GXP_BUILD_VITA_COMPILER)
    set(vita_apps ON)
endif()
if(GXP_BUILD_CLI OR GXP_BUILD_TESTS OR vita_apps)
    enable_language(CXX)
    set(CMAKE_CXX_STANDARD 20)
    set(CMAKE_CXX_STANDARD_REQUIRED ON)
endif()

add_library(gxp STATIC src/compile.c src/program.c src/usse.c src/flow.c src/regions.c src/dependencies.c src/ir.c src/ssa.c src/values.c
    src/cg/compile.c src/cg/lexer.c src/cg/parser.c src/cg/lower.c src/cg/intrinsics.c src/cg/terms.c src/cg/rewrite.c
    src/cg/select.c src/cg/layout.c src/cg/assign.c src/cg/form.c src/cg/encode.c src/cg/container.c)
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
include(CMakePackageConfigHelpers)
write_basic_package_version_file(gxpConfigVersion.cmake COMPATIBILITY SameMinorVersion)
install(FILES "${CMAKE_CURRENT_BINARY_DIR}/gxpConfigVersion.cmake"
        DESTINATION "${CMAKE_INSTALL_LIBDIR}/cmake/gxp")
if(NOT MSVC)
    target_link_libraries(gxp PRIVATE m) # sin, log2 and others of the C library
endif()
target_compile_features(gxp PUBLIC c_std_99)
set_target_properties(gxp PROPERTIES C_STANDARD 99 C_EXTENSIONS OFF)

if(vita_apps)
    include("$ENV{VITASDK}/share/vita.cmake" REQUIRED)
endif()
if(GXP_BUILD_VITA_COMPILER)
    add_subdirectory(examples/vita/compiler)
endif()
if(GXP_BUILD_VITA_PRISM)
    add_subdirectory(examples/vita/prism)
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
    # vita-elf-create appends metadata to the code segment. Reserve a page for it.
    target_link_options(gxp_inspect PRIVATE "LINKER:--defsym=__sce_headroom=0x1000")
    vita_create_self(eboot.bin gxp_inspect)
    vita_create_vpk(gxp-inspect.vpk GXPI00001 eboot.bin NAME "GXP Inspector" VERSION "01.00")
endif()

set(listing_sources src/pseudocode.cpp src/math_patterns.cpp src/vector_patterns.cpp src/cg.cpp)
if(GXP_BUILD_CLI)
    add_executable(gxputils src/main.cpp src/commands.cpp src/inspect.cpp src/structured.cpp ${listing_sources})
    install(TARGETS gxputils RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}")
    target_link_libraries(gxputils PRIVATE gxp::core)
    target_compile_definitions(gxputils PRIVATE GXP_VERSION="${PROJECT_VERSION}")
    if(WIN32)
        # File names outside the ANSI code page need the UTF-8 one.
        target_sources(gxputils PRIVATE src/utf8.manifest)
    endif()
    include(cmake/OpenShaccCg.cmake)
endif()

if(GXP_BUILD_TESTS)
    enable_testing()
    add_test(NAME installed_core COMMAND "${CMAKE_COMMAND}" "-Dconfig=$<CONFIG>"
        "-Dgenerator=${CMAKE_GENERATOR}" -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/install.cmake")
    add_executable(gxp_prism_tests tests/prism.cpp)
    target_compile_features(gxp_prism_tests PRIVATE cxx_std_20)
    add_test(NAME prism_preview COMMAND gxp_prism_tests)
    add_executable(gxp_c_tests tests/api.c)
    target_link_libraries(gxp_c_tests PRIVATE gxp::core)
    add_test(NAME c_api COMMAND gxp_c_tests)
    add_executable(gxp_compile_tests tests/compile.c)
    target_link_libraries(gxp_compile_tests PRIVATE gxp::core)
    add_test(NAME embedded_cg COMMAND gxp_compile_tests)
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
    if(GXP_BUILD_CLI)
        # Check the exit code together with the output, which PASS_REGULAR_EXPRESSION alone would ignore.
        function(cli_test name pattern)
            cmake_parse_arguments(PARSE_ARGV 2 test "" "STATUS;ABSENT" "")
            string(REPLACE ";" "|" args "${test_UNPARSED_ARGUMENTS}")
            add_test(NAME ${name} COMMAND ${CMAKE_COMMAND} -DCLI=$<TARGET_FILE:gxputils> "-DARGS=${args}"
                     "-DPATTERN=${pattern}" "-DABSENT=${test_ABSENT}" "-DSTATUS=${test_STATUS}"
                     -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/cli_output.cmake")
            set_tests_properties(${name} PROPERTIES FIXTURES_REQUIRED synthetic_gxp)
        endfunction()
        cli_test(info "uniform float4 testTint" info synthetic.gxp)
        cli_test(bindings "uniform testTint buffer=0 offset=0 -> sa8[.][.]sa11" bindings bindings.gxp)
        cli_test(values "half[(]testTint.w[)].*out.COLOR0.w = %8" values values.gxp ABSENT "Partial|Unresolved")
        cli_test(pseudocode "out.COLOR0 = half4[(]testTint[)]" pseudocode values.gxp ABSENT "Partial|Unresolved")
        cli_test(pseudocode_gap "Unresolved primary" pseudocode flow.gxp)
        cli_test(cg_vertex "Output main[(]float4 testTint : POSITION[)].*OUT.POSITION = testTint.*return OUT"
                 decompile passthrough.gxp --target cg)
        cli_test(cg_fragment "uniform float4 testTint.*half4 main[(][)] : COLOR.*return half4[(]testTint[)]"
                 decompile values.gxp --target cg)
        cli_test(validate "GXP structure OK" validate synthetic.gxp)
        cli_test(disasm "000000a0  0000000000000000  VMAD2" disasm synthetic.gxp)
        cli_test(expand_repeats "dst=r0[.]y src1=r4 src2=i0" disasm repeated.gxp --expand-repeats)
        cli_test(cfg "loop-header.*BR -> B0.*0 -> 1 op0.src0" cfg flow.gxp --deps)
        cli_test(dependencies "0 -> 3 op0.src0 [(]B0 -> B2[)] lanes=x" cfg dependencies.gxp --deps ABSENT "2 -> 3")
        cli_test(reject_source "program.cpp: [^\n]*GXP" validate "${CMAKE_CURRENT_SOURCE_DIR}/tests/program.cpp" STATUS 1)
        add_test(NAME cg_errors COMMAND ${CMAKE_COMMAND} -DCLI=$<TARGET_FILE:gxputils>
                 -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/cg_errors.cmake")
        set_tests_properties(cg_errors PROPERTIES FIXTURES_REQUIRED synthetic_gxp)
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
        endif()
        add_executable(gxp_module_tests tests/module.cpp)
        target_include_directories(gxp_module_tests PRIVATE src/compiler)
        target_link_libraries(gxp_module_tests PRIVATE openshacccg_core)
        add_test(NAME module_ops COMMAND Python3::Interpreter
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/module.py" $<TARGET_FILE:gxp_module_tests> $<TARGET_FILE:gxputils>)
        add_test(NAME independent_sdk_parity COMMAND Python3::Interpreter
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/independent.py" $<TARGET_FILE:gxputils>)
        add_test(NAME semantics COMMAND Python3::Interpreter -B
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/semantics.py" $<TARGET_FILE:gxputils>)
        add_test(NAME pairs COMMAND Python3::Interpreter -B
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/pairs.py" $<TARGET_FILE:gxputils>)
        add_test(NAME expressions COMMAND Python3::Interpreter -B
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/expressions.py" $<TARGET_FILE:gxputils>)
        add_test(NAME sources COMMAND Python3::Interpreter -B
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/sources.py" $<TARGET_FILE:gxputils>)
        set_tests_properties(semantics pairs expressions sources PROPERTIES PROCESSORS 8)
        add_test(NAME embedded_compare COMMAND Python3::Interpreter
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/embedded.py" $<TARGET_FILE:gxp_compile_tests> $<TARGET_FILE:gxputils>)
        add_test(NAME cli_workflows COMMAND Python3::Interpreter
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/cli_workflows.py" $<TARGET_FILE:gxputils>)
        add_test(NAME shader_pairs COMMAND Python3::Interpreter
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/shader_pairs.py" $<TARGET_FILE:gxp_compile_tests> $<TARGET_FILE:gxputils>)
        add_test(NAME embedded_corpus COMMAND Python3::Interpreter
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/corpus.py" $<TARGET_FILE:gxputils> --embedded $<TARGET_FILE:gxp_compile_tests>)
        add_test(NAME shader_corpus COMMAND Python3::Interpreter
                 "${CMAKE_CURRENT_SOURCE_DIR}/tests/corpus.py" $<TARGET_FILE:gxputils> ${GXP_PSP2CGC})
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
    endif()
endif()

if(GXP_BUILD_CLI AND PROJECT_IS_TOP_LEVEL)
    include(cmake/DesktopPackage.cmake)
endif()
