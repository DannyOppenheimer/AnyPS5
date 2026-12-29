if(TARGET agc_driver_unified_table_storm_tests)
    set_property(TEST agc_driver_unified_table_storm APPEND PROPERTY ENVIRONMENT "APS5_RECODE_ROUTE=1;APS5_PROTECT_TRACKING=1")
    set_tests_properties(agc_driver_unified_table_storm PROPERTIES TIMEOUT 90)
endif()
