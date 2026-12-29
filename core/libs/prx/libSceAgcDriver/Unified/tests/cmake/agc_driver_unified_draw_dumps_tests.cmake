if(TARGET agc_driver_unified_draw_dumps_tests)
    set_property(TEST agc_driver_unified_draw_dumps APPEND PROPERTY ENVIRONMENT "APS5_RECODE_ROUTE=1;APS5_PROTECT_TRACKING=1")
    set_tests_properties(agc_driver_unified_draw_dumps PROPERTIES TIMEOUT 60)
    add_test(NAME agc_driver_unified_draw_dumps_compared COMMAND agc_driver_unified_draw_dumps_tests)
    set_tests_properties(agc_driver_unified_draw_dumps_compared PROPERTIES
        TIMEOUT 60 SKIP_RETURN_CODE 77 WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
        ENVIRONMENT "ANYPS5_NO_SHADER_CACHE=1;APS5_RECODE_ROUTE=1;APS5_PROTECT_TRACKING=1;APS5_RECODE_DRAW_CHAIN=compare:3")
    if(WIN32)
        set_tests_properties(agc_driver_unified_draw_dumps_compared PROPERTIES ENVIRONMENT_MODIFICATION
            "PATH=path_list_prepend:$<TARGET_FILE_DIR:libc>")
    endif()
endif()
