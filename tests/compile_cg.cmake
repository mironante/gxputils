# All inputs are synthetic. Use new output names because compile never overwrites.
string(RANDOM LENGTH 16 token)
set(dir "${CMAKE_CURRENT_BINARY_DIR}/compile-${token}")
file(MAKE_DIRECTORY "${dir}")
function(check_shader fixture stage)
    set(source "${dir}/${stage}.cg")
    set(binary "${dir}/${stage}.gxp")
    execute_process(COMMAND "${CLI}" decompile "${fixture}.gxp" --target cg
                    OUTPUT_FILE "${source}" COMMAND_ERROR_IS_FATAL ANY)
    execute_process(COMMAND "${CLI}" compile "${source}" --stage "${stage}" -o "${binary}"
                    COMMAND_ERROR_IS_FATAL ANY)
    execute_process(COMMAND "${CLI}" validate "${binary}" COMMAND_ERROR_IS_FATAL ANY)
    execute_process(COMMAND "${CLI}" info "${binary}" OUTPUT_VARIABLE info COMMAND_ERROR_IS_FATAL ANY)
    if(NOT info MATCHES "GXP 1[.][45] ${stage}" OR NOT info MATCHES "float4 testTint ")
        message(FATAL_ERROR "Unexpected compiled interface: ${info}")
    endif()
    file(SHA256 "${binary}" before)
    execute_process(COMMAND "${CLI}" compile "${source}" --stage "${stage}" -o "${binary}"
                    RESULT_VARIABLE rc ERROR_VARIABLE diagnostic)
    file(SHA256 "${binary}" after)
    if(NOT rc EQUAL 1 OR NOT before STREQUAL after OR NOT diagnostic MATCHES "output file exists")
        message(FATAL_ERROR "Existing binary was not protected")
    endif()
    file(REMOVE "${source}" "${binary}")
endfunction()

check_shader(values fragment)
check_shader(passthrough vertex)
file(WRITE "${dir}/bad.cg" "float4 main( {")
execute_process(COMMAND "${CLI}" compile "${dir}/bad.cg" --stage vertex -o "${dir}/bad.gxp"
                RESULT_VARIABLE rc ERROR_VARIABLE diagnostic)
if(NOT rc EQUAL 1 OR EXISTS "${dir}/bad.gxp" OR NOT diagnostic MATCHES "open-shacccg")
    message(FATAL_ERROR "Invalid Cg was not rejected: ${diagnostic}")
endif()
# A failed run stops earlier and keeps its folder for inspection.
file(REMOVE_RECURSE "${dir}")
