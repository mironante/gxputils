include(../CompileStage.cmake)
compile_stage(vertex triangle_v)
compile_stage(fragment triangle_f)

# 01.00 caused a device-wide black screen. Do not link the renderer or GXM.
add_executable(gxp_triangle diagnostic.cpp)
target_link_libraries(gxp_triangle PRIVATE gxp::core SceDisplay_stub
    SceCtrl_stub SceSysmem_stub SceIofilemgr_stub)
target_link_options(gxp_triangle PRIVATE "LINKER:--defsym=__sce_headroom=0x1000")
vita_create_self(triangle.self gxp_triangle)
vita_create_vpk(gxp-triangle.vpk GXPT00001 triangle.self NAME "GXP CPU Check" VERSION "01.01"
    FILE "${CMAKE_CURRENT_BINARY_DIR}/triangle_v.gxp" triangle_v.gxp
    FILE "${CMAKE_CURRENT_BINARY_DIR}/triangle_f.gxp" triangle_f.gxp)
add_dependencies(gxp-triangle.vpk-vpk triangle.self-self)
