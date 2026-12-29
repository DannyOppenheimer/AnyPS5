if(TARGET agc_driver_unified_block_checks_tests)
    set_property(TEST agc_driver_unified_block_checks APPEND PROPERTY ENVIRONMENT "APS5_RECODE_ROUTE=1;APS5_PROTECT_TRACKING=1")
    set_tests_properties(agc_driver_unified_block_checks PROPERTIES TIMEOUT 60)
    foreach(mode IN ITEMS APS5_RECODE_BLOCK_CHECKS=0 APS5_RECODE_DRAW_PACK=compare:3)
        string(REGEX REPLACE "[^A-Za-z0-9]+" "_" suffix "${mode}")
        string(TOLOWER "${suffix}" suffix)
        set(name agc_driver_unified_block_checks_${suffix})
        add_test(NAME ${name} COMMAND agc_driver_unified_block_checks_tests)
        set_tests_properties(${name} PROPERTIES
            TIMEOUT 60 SKIP_RETURN_CODE 77 WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
            ENVIRONMENT "ANYPS5_NO_SHADER_CACHE=1;APS5_RECODE_ROUTE=1;APS5_PROTECT_TRACKING=1;${mode}")
        if(WIN32)
            set_tests_properties(${name} PROPERTIES ENVIRONMENT_MODIFICATION
                "PATH=path_list_prepend:$<TARGET_FILE_DIR:libc>")
        endif()
    endforeach()
endif()
