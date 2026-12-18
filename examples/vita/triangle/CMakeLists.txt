set(GXP_HOST_CLI "${PROJECT_SOURCE_DIR}/build/compiler-${CMAKE_HOST_SYSTEM_NAME}/gxputils/gxputils"
    CACHE FILEPATH "Native compiler-enabled gxputils executable")
if(NOT EXISTS "${GXP_HOST_CLI}")
    message(FATAL_ERROR "Build the native compiler preset first or set GXP_HOST_CLI")
endif()

function(compile_stage stage stem)
    set(source "${CMAKE_CURRENT_SOURCE_DIR}/${stem}.cg")
    set(output "${CMAKE_CURRENT_BINARY_DIR}/${stem}.gxp")
    # The CLI refuses overwrites. Replace only validated build artifacts.
    add_custom_command(OUTPUT "${output}"
        COMMAND "${CMAKE_COMMAND}" -E rm -f "${output}.tmp"
        COMMAND "${GXP_HOST_CLI}" compile "${source}" --stage "${stage}" -o "${output}.tmp"
        COMMAND "${GXP_HOST_CLI}" validate "${output}.tmp"
        COMMAND "${CMAKE_COMMAND}" -E rename "${output}.tmp" "${output}"
        DEPENDS "${source}" "${GXP_HOST_CLI}" VERBATIM)
endfunction()
compile_stage(vertex triangle_v)
compile_stage(fragment triangle_f)

# 01.00 caused a device-wide black screen. Do not link the renderer or GXM.
add_executable(gxp_triangle diagnostic.cpp)
target_link_libraries(gxp_triangle PRIVATE gxp::core SceDisplay_stub
    SceCtrl_stub SceSysmem_stub SceIofilemgr_stub)
vita_create_self(triangle.self gxp_triangle)
vita_create_vpk(gxp-triangle.vpk GXPT00001 triangle.self NAME "GXP CPU Check" VERSION "01.01"
    FILE "${CMAKE_CURRENT_BINARY_DIR}/triangle_v.gxp" triangle_v.gxp
    FILE "${CMAKE_CURRENT_BINARY_DIR}/triangle_f.gxp" triangle_f.gxp)
add_dependencies(gxp-triangle.vpk-vpk triangle.self-self)
