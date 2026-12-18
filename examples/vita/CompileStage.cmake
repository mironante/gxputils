set(GXP_HOST_CLI "${PROJECT_SOURCE_DIR}/build/${CMAKE_HOST_SYSTEM_NAME}/gxputils"
    CACHE FILEPATH "Native compiler-enabled gxputils executable")
if(NOT EXISTS "${GXP_HOST_CLI}")
    message(FATAL_ERROR "Build the desktop preset first or set GXP_HOST_CLI")
endif()

function(compile_stage stage stem)
    if(ARGC GREATER 2)
        set(source "${CMAKE_CURRENT_SOURCE_DIR}/${ARGV2}")
    else()
        set(source "${CMAKE_CURRENT_SOURCE_DIR}/${stem}.cg")
    endif()
    set(output "${CMAKE_CURRENT_BINARY_DIR}/${stem}.gxp")
    # The CLI refuses overwrites. Replace only validated build artifacts.
    add_custom_command(OUTPUT "${output}"
        COMMAND "${CMAKE_COMMAND}" -E rm -f "${output}.tmp"
        COMMAND "${GXP_HOST_CLI}" compile "${source}" --stage "${stage}" -o "${output}.tmp"
        COMMAND "${GXP_HOST_CLI}" validate "${output}.tmp"
        COMMAND "${CMAKE_COMMAND}" -E rename "${output}.tmp" "${output}"
        DEPENDS "${source}" "${GXP_HOST_CLI}" VERBATIM)
endfunction()
