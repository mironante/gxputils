function(check_failure input target status pattern)
    execute_process(COMMAND "${CLI}" decompile "${input}" --target "${target}"
                    RESULT_VARIABLE result OUTPUT_VARIABLE source ERROR_VARIABLE diagnostic)
    if(NOT result EQUAL status OR NOT source STREQUAL "" OR NOT diagnostic MATCHES "${pattern}")
        message(FATAL_ERROR "Unexpected decompile result ${result}: ${source} ${diagnostic}")
    endif()
endfunction()

check_failure(flow.gxp cg 1 "unresolved instruction at primary")
check_failure(synthetic.gxp cg 1 "missing fragment color")
check_failure(values.gxp invalid 2 "Usage")

check_failure(flow.gxp glsl 1 "unresolved instruction at primary")
check_failure(values.gxp spirv 2 "Usage")
