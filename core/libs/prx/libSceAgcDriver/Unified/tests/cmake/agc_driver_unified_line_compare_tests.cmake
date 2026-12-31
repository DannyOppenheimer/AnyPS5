if(TARGET agc_driver_unified_line_compare_tests)
    set_property(TEST agc_driver_unified_line_compare APPEND PROPERTY ENVIRONMENT "APS5_RECODE_ROUTE=1;APS5_PROTECT_TRACKING=1")
    set_tests_properties(agc_driver_unified_line_compare PROPERTIES TIMEOUT 60)
endif()
