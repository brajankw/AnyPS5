if(BUILD_TESTING)
    set_tests_properties(agc_driver_handover_pipeline_prebuild PROPERTIES
            ENVIRONMENT "ANYPS5_NO_SHADER_CACHE=1;APS5_PREBUILD_THREADS=2;APS5_PIPELINE_REQUEST_THREADS=1" TIMEOUT 30)
    add_test(NAME agc_driver_handover_pipeline_prebuild_off COMMAND agc_driver_handover_pipeline_prebuild_tests --off)
    set_tests_properties(agc_driver_handover_pipeline_prebuild_off PROPERTIES
            ENVIRONMENT "ANYPS5_NO_SHADER_CACHE=1;APS5_PREBUILD_THREADS=2;APS5_PIPELINE_REQUEST_THREADS=1;APS5_NO_HANDOVER_PIPELINES=1" TIMEOUT 30 SKIP_RETURN_CODE 77 WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}")
    add_test(NAME agc_driver_handover_pipeline_prebuild_stalled COMMAND agc_driver_handover_pipeline_prebuild_tests --stalled)
    add_test(NAME agc_driver_handover_pipeline_prebuild_race COMMAND agc_driver_handover_pipeline_prebuild_tests --race)
    add_test(NAME agc_driver_handover_pipeline_prebuild_linear_targets COMMAND agc_driver_handover_pipeline_prebuild_tests --linear-targets)
    add_test(NAME agc_driver_handover_pipeline_prebuild_behind_compute COMMAND agc_driver_handover_pipeline_prebuild_tests --behind-compute)
    add_test(NAME agc_driver_handover_pipeline_prebuild_stalled_shared_pool COMMAND agc_driver_handover_pipeline_prebuild_tests --stalled)
    set_tests_properties(agc_driver_handover_pipeline_prebuild_stalled_shared_pool PROPERTIES
            ENVIRONMENT "ANYPS5_NO_SHADER_CACHE=1;APS5_PREBUILD_THREADS=2;APS5_NO_PIPELINE_REQUEST_POOL=1" TIMEOUT 30 SKIP_RETURN_CODE 77 WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}")
    set_tests_properties(agc_driver_handover_pipeline_prebuild_stalled agc_driver_handover_pipeline_prebuild_race agc_driver_handover_pipeline_prebuild_linear_targets agc_driver_handover_pipeline_prebuild_behind_compute PROPERTIES
            ENVIRONMENT "ANYPS5_NO_SHADER_CACHE=1;APS5_PREBUILD_THREADS=2;APS5_PIPELINE_REQUEST_THREADS=1" TIMEOUT 30 SKIP_RETURN_CODE 77 WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}")
    if(WIN32)
        set_tests_properties(agc_driver_handover_pipeline_prebuild_off agc_driver_handover_pipeline_prebuild_stalled agc_driver_handover_pipeline_prebuild_race agc_driver_handover_pipeline_prebuild_linear_targets agc_driver_handover_pipeline_prebuild_behind_compute agc_driver_handover_pipeline_prebuild_stalled_shared_pool PROPERTIES ENVIRONMENT_MODIFICATION
                "PATH=path_list_prepend:$<TARGET_FILE_DIR:libc>")
    endif()
endif()
