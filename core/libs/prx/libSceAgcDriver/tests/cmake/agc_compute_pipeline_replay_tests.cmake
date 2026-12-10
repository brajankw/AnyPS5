if(BUILD_TESTING AND ANYPS5_ENABLE_SPIRV_TOOLS)
    add_test_executable(agc_compute_pipeline_replay_tests tests/ComputePipelineReplay.cpp)
    target_include_directories(agc_compute_pipeline_replay_tests PRIVATE
            ${LIBS_INCLUDE_DIR}
            ${CMAKE_SOURCE_DIR}/core/shader/recompiler
            ${ANYPS5_VULKAN_HEADERS_INCLUDE_DIR}
            ${ANYPS5_SPIRV_HEADERS_INCLUDE_DIR}
    )
    target_link_libraries(agc_compute_pipeline_replay_tests PRIVATE libSceAgcDriver libc)
    set_target_properties(agc_compute_pipeline_replay_tests PROPERTIES CXX_EXTENSIONS OFF)
    configure_windows_unwind(agc_compute_pipeline_replay_tests)
    add_test(NAME agc_compute_pipeline_replay COMMAND agc_compute_pipeline_replay_tests)
    set_tests_properties(agc_compute_pipeline_replay PROPERTIES TIMEOUT 30 SKIP_RETURN_CODE 77)
    add_dependencies(agc_compute_pipeline_replay_tests agc_compute_pipeline_replay agc_driver_branch_past_endpgm_tests)
endif()

if(BUILD_TESTING)
    add_test(NAME agc_compute_pipeline_warm_failure COMMAND ${CMAKE_COMMAND}
            -DREPLAY=$<TARGET_FILE:agc_compute_pipeline_replay>
            -DOUTPUT_ROOT=${CMAKE_CURRENT_BINARY_DIR}/capture-tests
            -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/ComputePipelineWarmFailure.cmake)
    set_tests_properties(agc_compute_pipeline_warm_failure PROPERTIES TIMEOUT 300 SKIP_REGULAR_EXPRESSION "compute pipeline warm failure: skipped")
    add_test(NAME agc_compute_pipeline_replay_exit_report COMMAND agc_compute_pipeline_replay
            ${CMAKE_CURRENT_BINARY_DIR}/capture-tests/missing-capture.aps5cp --cache-out ${CMAKE_CURRENT_BINARY_DIR}/capture-tests/missing-capture.vkcache --no-validate --exact-specialization)
    set_tests_properties(agc_compute_pipeline_replay_exit_report PROPERTIES TIMEOUT 60
            PASS_REGULAR_EXPRESSION "compute pipeline replay: exits with code 1 while reading the capture")
    if(WIN32)
        set_tests_properties(agc_compute_pipeline_warm_failure agc_compute_pipeline_replay_exit_report PROPERTIES ENVIRONMENT_MODIFICATION "PATH=path_list_prepend:$<TARGET_FILE_DIR:libc>")
    endif()
endif()
