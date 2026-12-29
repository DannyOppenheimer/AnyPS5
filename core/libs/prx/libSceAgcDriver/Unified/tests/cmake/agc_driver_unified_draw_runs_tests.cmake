if(TARGET agc_driver_unified_draw_runs_tests)
    set_property(TEST agc_driver_unified_draw_runs APPEND PROPERTY ENVIRONMENT "APS5_RECODE_ROUTE=1;APS5_PROTECT_TRACKING=1")
    set_tests_properties(agc_driver_unified_draw_runs PROPERTIES TIMEOUT 90)
endif()
