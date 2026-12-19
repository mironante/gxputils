include(../CompileStage.cmake)
compile_stage(vertex cube_v)
compile_stage(fragment cube_f)
compile_stage(vertex glsl_v cube.vert)
compile_stage(fragment glsl_f cube.frag)
add_executable(gxp_cube main.cpp)
target_link_options(gxp_cube PRIVATE "LINKER:-T,${CMAKE_CURRENT_SOURCE_DIR}/../gxm-gap.ld")
target_link_libraries(gxp_cube PRIVATE gxp::core SceDisplay_stub SceCtrl_stub
    SceProcessmgr_stub SceSysmem_stub SceIofilemgr_stub SceGxm_stub m)
option(GXP_CUBE_CAPTURE "Vita3K only: automatically render and compare two frames per language" OFF)
option(GXP_CUBE_INDEXED "Test the extended live fragment shaders in Vita3K capture mode" OFF)
set(live_cg "${CMAKE_CURRENT_SOURCE_DIR}/cube_f.cg")
set(live_glsl "${CMAKE_CURRENT_SOURCE_DIR}/cube.frag")
if(GXP_CUBE_INDEXED)
    if(NOT GXP_CUBE_CAPTURE)
        message(FATAL_ERROR "GXP_CUBE_INDEXED requires GXP_CUBE_CAPTURE")
    endif()
    set(live_cg "${CMAKE_CURRENT_SOURCE_DIR}/../../../tests/extended/indexed_f.cg")
    set(live_glsl "${CMAKE_CURRENT_SOURCE_DIR}/../../../tests/extended/indexed.frag")
endif()
if(GXP_CUBE_CAPTURE)
    target_compile_definitions(gxp_cube PRIVATE GXP_CUBE_CAPTURE)
    set(cube_id GXPC00003)
    set(cube_name "GXP Cube Capture")
else()
    set(cube_id GXPC00002)
    set(cube_name "GXP Cube")
endif()
vita_create_self(cube.self gxp_cube)
vita_create_vpk(gxp-cube.vpk ${cube_id} cube.self NAME "${cube_name}" VERSION "01.05"
    FILE "${CMAKE_CURRENT_SOURCE_DIR}/cube.vert" cube.vert
    FILE "${live_glsl}" cube.frag
    FILE "${CMAKE_CURRENT_SOURCE_DIR}/cube_v.cg" cube_v.cg
    FILE "${live_cg}" cube_f.cg
    FILE "${CMAKE_CURRENT_BINARY_DIR}/glsl_v.gxp" glsl_v.gxp
    FILE "${CMAKE_CURRENT_BINARY_DIR}/glsl_f.gxp" glsl_f.gxp
    FILE "${CMAKE_CURRENT_BINARY_DIR}/cube_v.gxp" cube_v.gxp
    FILE "${CMAKE_CURRENT_BINARY_DIR}/cube_f.gxp" cube_f.gxp)
add_dependencies(gxp-cube.vpk-vpk cube.self-self)
