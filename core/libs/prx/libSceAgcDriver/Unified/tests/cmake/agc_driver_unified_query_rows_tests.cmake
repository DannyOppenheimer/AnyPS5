if(TARGET agc_driver_unified_query_rows_tests)
    set_property(TEST agc_driver_unified_query_rows APPEND PROPERTY ENVIRONMENT "APS5_RECODE_ROUTE=1;APS5_PROTECT_TRACKING=1")
    set_tests_properties(agc_driver_unified_query_rows PROPERTIES TIMEOUT 60)
    add_test(NAME agc_driver_unified_query_rows_compared COMMAND agc_driver_unified_query_rows_tests)
    set_tests_properties(agc_driver_unified_query_rows_compared PROPERTIES
        TIMEOUT 60 SKIP_RETURN_CODE 77 WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
        ENVIRONMENT "ANYPS5_NO_SHADER_CACHE=1;APS5_RECODE_ROUTE=1;APS5_PROTECT_TRACKING=1;APS5_RECODE_DRAW_CHAIN=compare:3")
    if(WIN32)
        set_tests_properties(agc_driver_unified_query_rows_compared PROPERTIES ENVIRONMENT_MODIFICATION
            "PATH=path_list_prepend:$<TARGET_FILE_DIR:libc>")
    endif()
endif()
