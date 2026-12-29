if(TARGET agc_driver_unified_flip_lead_tests)
    set_property(TEST agc_driver_unified_flip_lead APPEND PROPERTY ENVIRONMENT "APS5_RECODE_ROUTE=1;APS5_PROTECT_TRACKING=1")
    set_tests_properties(agc_driver_unified_flip_lead PROPERTIES TIMEOUT 120)
    add_test(NAME agc_driver_unified_flip_lead_usual COMMAND agc_driver_unified_flip_lead_tests)
    set_tests_properties(agc_driver_unified_flip_lead_usual PROPERTIES
        TIMEOUT 120 SKIP_RETURN_CODE 77 WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
        ENVIRONMENT "ANYPS5_NO_SHADER_CACHE=1;APS5_RECODE_ROUTE=1;APS5_PROTECT_TRACKING=1;APS5_RECODE_RELEASE_RECORDED_FLIPS=0")
    if(WIN32)
        set_tests_properties(agc_driver_unified_flip_lead_usual PROPERTIES ENVIRONMENT_MODIFICATION
            "PATH=path_list_prepend:$<TARGET_FILE_DIR:libc>")
    endif()
endif()
