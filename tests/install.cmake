set(root "${CMAKE_CURRENT_BINARY_DIR}/consumer-test")
execute_process(COMMAND "${CMAKE_COMMAND}" --install . --config "${config}"
    --prefix "${root}/install" COMMAND_ERROR_IS_FATAL ANY)
execute_process(COMMAND "${CMAKE_COMMAND}" -S "${CMAKE_CURRENT_LIST_DIR}/consumer"
    -B "${root}/build" -G "${generator}" "-DCMAKE_PREFIX_PATH=${root}/install"
    COMMAND_ERROR_IS_FATAL ANY)
execute_process(COMMAND "${CMAKE_COMMAND}" --build "${root}/build" --config "${config}"
    COMMAND_ERROR_IS_FATAL ANY)
execute_process(COMMAND "${CMAKE_CTEST_COMMAND}" --test-dir "${root}/build" -C "${config}"
    --no-tests=error --output-on-failure COMMAND_ERROR_IS_FATAL ANY)
