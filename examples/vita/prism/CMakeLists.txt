include(../CompileStage.cmake)
compile_stage(vertex prism_v ../cube/cube_v.cg)
compile_stage(vertex prism_glsl_v ../cube/cube.vert)
compile_stage(fragment prism_f)
compile_stage(fragment prism_glsl_f prism.frag)
add_executable(gxp_prism ../cube/main.cpp)
target_compile_definitions(gxp_prism PRIVATE GXP_PRISM)
target_link_options(gxp_prism PRIVATE "LINKER:-T,${CMAKE_CURRENT_SOURCE_DIR}/../gxm-gap.ld")
target_link_libraries(gxp_prism PRIVATE gxp::core SceDisplay_stub SceCtrl_stub
    SceProcessmgr_stub SceSysmem_stub SceIofilemgr_stub SceGxm_stub m)
option(GXP_PRISM_CAPTURE "Run the four prism paths automatically in Vita3K" OFF)
if(GXP_PRISM_CAPTURE)
    target_compile_definitions(gxp_prism PRIVATE GXP_CUBE_CAPTURE)
    set(prism_id GXPP00002)
    set(prism_name "Prism Capture")
else()
    set(prism_id GXPP00001)
    set(prism_name "GXP Prism")
endif()
vita_create_self(prism.self gxp_prism)
# Use the common renderer's asset slots so both programs share its reflection checks.
vita_create_vpk(gxp-prism.vpk ${prism_id} prism.self NAME "${prism_name}" VERSION "01.00"
    FILE "${CMAKE_CURRENT_SOURCE_DIR}/../cube/cube.vert" cube.vert
    FILE "${CMAKE_CURRENT_SOURCE_DIR}/../cube/cube_v.cg" cube_v.cg
    FILE "${CMAKE_CURRENT_SOURCE_DIR}/prism_f.cg" cube_f.cg
    FILE "${CMAKE_CURRENT_SOURCE_DIR}/prism.frag" cube.frag
    FILE "${CMAKE_CURRENT_BINARY_DIR}/prism_v.gxp" cube_v.gxp
    FILE "${CMAKE_CURRENT_BINARY_DIR}/prism_f.gxp" cube_f.gxp
    FILE "${CMAKE_CURRENT_BINARY_DIR}/prism_glsl_v.gxp" glsl_v.gxp
    FILE "${CMAKE_CURRENT_BINARY_DIR}/prism_glsl_f.gxp" glsl_f.gxp)
add_dependencies(gxp-prism.vpk-vpk prism.self-self)
