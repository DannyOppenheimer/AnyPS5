if(TARGET agc_driver_unified_memory_copy_tests)
    set_property(TEST agc_driver_unified_memory_copy APPEND PROPERTY ENVIRONMENT "APS5_RECODE_ROUTE=1;APS5_PROTECT_TRACKING=1;APS5_NO_GUEST_VIEW=1")
    set_tests_properties(agc_driver_unified_memory_copy PROPERTIES TIMEOUT 90)
    add_test(NAME agc_driver_unified_memory_copy_on_cpu COMMAND agc_driver_unified_memory_copy_tests)
    set_tests_properties(agc_driver_unified_memory_copy_on_cpu PROPERTIES
        TIMEOUT 90 SKIP_RETURN_CODE 77 WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
        ENVIRONMENT "ANYPS5_NO_SHADER_CACHE=1;APS5_RECODE_ROUTE=1;APS5_PROTECT_TRACKING=1;APS5_NO_GUEST_VIEW=1;APS5_RECODE_NO_COPIES_IN_MIRROR=1")
    if(WIN32)
        set_tests_properties(agc_driver_unified_memory_copy_on_cpu PROPERTIES ENVIRONMENT_MODIFICATION
            "PATH=path_list_prepend:$<TARGET_FILE_DIR:libc>")
    endif()
endif()
