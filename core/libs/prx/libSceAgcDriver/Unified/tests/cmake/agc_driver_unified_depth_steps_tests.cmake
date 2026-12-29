if(TARGET agc_driver_unified_depth_steps_tests)
    set_property(TEST agc_driver_unified_depth_steps APPEND PROPERTY ENVIRONMENT "APS5_RECODE_ROUTE=1;APS5_PROTECT_TRACKING=1")
    set_tests_properties(agc_driver_unified_depth_steps PROPERTIES TIMEOUT 60)
    add_test(NAME agc_driver_unified_depth_steps_layouts COMMAND agc_driver_unified_depth_steps_tests)
    set_tests_properties(agc_driver_unified_depth_steps_layouts PROPERTIES TIMEOUT 60 SKIP_RETURN_CODE 77
        ENVIRONMENT "ANYPS5_NO_SHADER_CACHE=1;APS5_RECODE_ROUTE=1;APS5_PROTECT_TRACKING=1;APS5_RECODE_ONE_LAYOUT=0" WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}")
    if(WIN32)
        set_tests_properties(agc_driver_unified_depth_steps_layouts PROPERTIES ENVIRONMENT_MODIFICATION
            "PATH=path_list_prepend:$<TARGET_FILE_DIR:libc>")
    endif()
endif()
