if(TARGET agc_driver_unified_draw_runs_tests)
    set_property(TEST agc_driver_unified_draw_runs APPEND PROPERTY ENVIRONMENT "APS5_RECODE_ROUTE=1;APS5_PROTECT_TRACKING=1")
    set_tests_properties(agc_driver_unified_draw_runs PROPERTIES TIMEOUT 90)
    foreach(mode IN ITEMS compare 0)
        set(name agc_driver_unified_draw_runs_encoded_${mode})
        add_test(NAME ${name} COMMAND agc_driver_unified_draw_runs_tests)
        set_tests_properties(${name} PROPERTIES
            TIMEOUT 90 SKIP_RETURN_CODE 77 WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
            ENVIRONMENT "ANYPS5_NO_SHADER_CACHE=1;APS5_RECODE_ROUTE=1;APS5_PROTECT_TRACKING=1;APS5_RECODE_ENCODED_DRAWS=${mode}")
        if(WIN32)
            set_tests_properties(${name} PROPERTIES ENVIRONMENT_MODIFICATION
                "PATH=path_list_prepend:$<TARGET_FILE_DIR:libc>")
        endif()
    endforeach()
endif()
