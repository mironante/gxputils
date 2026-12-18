add_executable(gxp_compile main.cpp)
target_link_libraries(gxp_compile PRIVATE gxp::core SceShaccCg_stub SceKernelModulemgr_stub
    SceIofilemgr_stub)
target_link_options(gxp_compile PRIVATE "LINKER:--defsym=__sce_headroom=0x1000")
vita_create_self(compiler.self gxp_compile)
vita_create_vpk(gxp-compiler.vpk GXPC00001 compiler.self NAME "GXP Cg Compiler" VERSION "01.00"
    FILE "${CMAKE_CURRENT_SOURCE_DIR}/../triangle/triangle_v.cg" triangle_v.cg
    FILE "${CMAKE_CURRENT_SOURCE_DIR}/../triangle/triangle_f.cg" triangle_f.cg)
add_dependencies(gxp-compiler.vpk-vpk compiler.self-self)
