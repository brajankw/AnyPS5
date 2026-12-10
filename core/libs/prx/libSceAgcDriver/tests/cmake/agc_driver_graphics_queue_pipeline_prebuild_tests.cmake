if(BUILD_TESTING)
    add_test(NAME agc_driver_graphics_queue_pipeline_prebuild_off COMMAND agc_driver_graphics_queue_pipeline_prebuild_tests)
    set_tests_properties(agc_driver_graphics_queue_pipeline_prebuild_off PROPERTIES ENVIRONMENT "ANYPS5_NO_SHADER_CACHE=1;APS5_NO_GRAPHICS_QUEUE_PIPELINE_PREBUILD=1" SKIP_RETURN_CODE 77)
    add_test(NAME agc_driver_graphics_queue_pipeline_prebuild_rendering_wait COMMAND agc_driver_graphics_queue_pipeline_prebuild_tests rendering-wait)
    set_tests_properties(agc_driver_graphics_queue_pipeline_prebuild_rendering_wait PROPERTIES ENVIRONMENT "ANYPS5_NO_SHADER_CACHE=1" SKIP_RETURN_CODE 77)
    add_test(NAME agc_driver_graphics_queue_pipeline_prebuild_rendering_wait_off COMMAND agc_driver_graphics_queue_pipeline_prebuild_tests rendering-wait)
    set_tests_properties(agc_driver_graphics_queue_pipeline_prebuild_rendering_wait_off PROPERTIES ENVIRONMENT "ANYPS5_NO_SHADER_CACHE=1;APS5_NO_GRAPHICS_QUEUE_PIPELINE_PREBUILD=1" SKIP_RETURN_CODE 77)
    add_test(NAME agc_driver_graphics_queue_pipeline_prebuild_eop_flip COMMAND agc_driver_graphics_queue_pipeline_prebuild_tests eop-flip)
    set_tests_properties(agc_driver_graphics_queue_pipeline_prebuild_eop_flip PROPERTIES ENVIRONMENT "ANYPS5_NO_SHADER_CACHE=1" SKIP_RETURN_CODE 77)
    add_test(NAME agc_driver_graphics_queue_pipeline_prebuild_eop_flip_off COMMAND agc_driver_graphics_queue_pipeline_prebuild_tests eop-flip)
    set_tests_properties(agc_driver_graphics_queue_pipeline_prebuild_eop_flip_off PROPERTIES ENVIRONMENT "ANYPS5_NO_SHADER_CACHE=1;APS5_NO_GRAPHICS_QUEUE_PIPELINE_PREBUILD=1" SKIP_RETURN_CODE 77)
    add_test(NAME agc_driver_graphics_queue_pipeline_prebuild_register_list COMMAND agc_driver_graphics_queue_pipeline_prebuild_tests register-list)
    set_tests_properties(agc_driver_graphics_queue_pipeline_prebuild_register_list PROPERTIES ENVIRONMENT "ANYPS5_NO_SHADER_CACHE=1" SKIP_RETURN_CODE 77)
    add_test(NAME agc_driver_graphics_queue_pipeline_prebuild_refused COMMAND agc_driver_graphics_queue_pipeline_prebuild_tests refused)
    set_tests_properties(agc_driver_graphics_queue_pipeline_prebuild_refused PROPERTIES ENVIRONMENT "ANYPS5_NO_SHADER_CACHE=1;APS5_SKIP_REFUSED_DISPATCHES=1" SKIP_RETURN_CODE 77)
    add_test(NAME agc_driver_graphics_queue_pipeline_prebuild_reused_address COMMAND agc_driver_graphics_queue_pipeline_prebuild_tests reused-address)
    set_tests_properties(agc_driver_graphics_queue_pipeline_prebuild_reused_address PROPERTIES ENVIRONMENT "ANYPS5_NO_SHADER_CACHE=1" SKIP_RETURN_CODE 77)
    add_test(NAME agc_driver_graphics_queue_pipeline_prebuild_reused_address_off COMMAND agc_driver_graphics_queue_pipeline_prebuild_tests reused-address)
    set_tests_properties(agc_driver_graphics_queue_pipeline_prebuild_reused_address_off PROPERTIES ENVIRONMENT "ANYPS5_NO_SHADER_CACHE=1;APS5_NO_GRAPHICS_QUEUE_PIPELINE_PREBUILD=1" SKIP_RETURN_CODE 77)
    add_test(NAME agc_driver_graphics_queue_pipeline_prebuild_prepared COMMAND agc_driver_graphics_queue_pipeline_prebuild_tests prepared)
    set_tests_properties(agc_driver_graphics_queue_pipeline_prebuild_prepared PROPERTIES ENVIRONMENT "ANYPS5_NO_SHADER_CACHE=1" SKIP_RETURN_CODE 77)
    add_test(NAME agc_driver_graphics_queue_pipeline_prebuild_prepared_off COMMAND agc_driver_graphics_queue_pipeline_prebuild_tests prepared)
    set_tests_properties(agc_driver_graphics_queue_pipeline_prebuild_prepared_off PROPERTIES ENVIRONMENT "ANYPS5_NO_SHADER_CACHE=1;APS5_NO_GRAPHICS_QUEUE_PIPELINE_PREBUILD=1" SKIP_RETURN_CODE 77)
    add_test(NAME agc_driver_graphics_queue_pipeline_prebuild_warmed_root COMMAND agc_driver_graphics_queue_pipeline_prebuild_tests warmed-root)
    set_tests_properties(agc_driver_graphics_queue_pipeline_prebuild_warmed_root PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 30)
    add_test(NAME agc_driver_graphics_queue_pipeline_prebuild_cond_exec COMMAND agc_driver_graphics_queue_pipeline_prebuild_tests cond-exec)
    set_tests_properties(agc_driver_graphics_queue_pipeline_prebuild_cond_exec PROPERTIES ENVIRONMENT "ANYPS5_NO_SHADER_CACHE=1" SKIP_RETURN_CODE 77)
    add_test(NAME agc_driver_graphics_queue_pipeline_prebuild_cond_exec_off COMMAND agc_driver_graphics_queue_pipeline_prebuild_tests cond-exec)
    set_tests_properties(agc_driver_graphics_queue_pipeline_prebuild_cond_exec_off PROPERTIES ENVIRONMENT "ANYPS5_NO_SHADER_CACHE=1;APS5_NO_GRAPHICS_QUEUE_PIPELINE_PREBUILD=1" SKIP_RETURN_CODE 77)
    add_test(NAME agc_driver_graphics_queue_pipeline_prebuild_indirect COMMAND agc_driver_graphics_queue_pipeline_prebuild_tests indirect)
    set_tests_properties(agc_driver_graphics_queue_pipeline_prebuild_indirect PROPERTIES ENVIRONMENT "ANYPS5_NO_SHADER_CACHE=1" SKIP_RETURN_CODE 77)
    add_test(NAME agc_driver_graphics_queue_pipeline_prebuild_indirect_off COMMAND agc_driver_graphics_queue_pipeline_prebuild_tests indirect)
    set_tests_properties(agc_driver_graphics_queue_pipeline_prebuild_indirect_off PROPERTIES ENVIRONMENT "ANYPS5_NO_SHADER_CACHE=1;APS5_NO_GRAPHICS_QUEUE_PIPELINE_PREBUILD=1" SKIP_RETURN_CODE 77)
    add_test(NAME agc_driver_graphics_queue_pipeline_prebuild_indirect_checked_off COMMAND agc_driver_graphics_queue_pipeline_prebuild_tests indirect)
    set_tests_properties(agc_driver_graphics_queue_pipeline_prebuild_indirect_checked_off PROPERTIES ENVIRONMENT "ANYPS5_NO_SHADER_CACHE=1;APS5_NO_CHECKED_INDIRECT_PREBUILD=1" SKIP_RETURN_CODE 77)
    add_test(NAME agc_driver_graphics_queue_pipeline_prebuild_module_hook COMMAND agc_driver_graphics_queue_pipeline_prebuild_tests module-hook)
    set_tests_properties(agc_driver_graphics_queue_pipeline_prebuild_module_hook PROPERTIES ENVIRONMENT "ANYPS5_NO_SHADER_CACHE=1" SKIP_RETURN_CODE 77)
    add_test(NAME agc_driver_graphics_queue_pipeline_prebuild_memory_refused COMMAND agc_driver_graphics_queue_pipeline_prebuild_tests memory-refused)
    set_tests_properties(agc_driver_graphics_queue_pipeline_prebuild_memory_refused PROPERTIES ENVIRONMENT "ANYPS5_NO_SHADER_CACHE=1;APS5_COMPILE_RESERVE_MB=17592186044415" SKIP_RETURN_CODE 77)
    add_test(NAME agc_driver_graphics_queue_pipeline_prebuild_memory_refused_no_waiting COMMAND agc_driver_graphics_queue_pipeline_prebuild_tests memory-refused)
    set_tests_properties(agc_driver_graphics_queue_pipeline_prebuild_memory_refused_no_waiting PROPERTIES ENVIRONMENT "ANYPS5_NO_SHADER_CACHE=1;APS5_COMPILE_RESERVE_MB=17592186044415;APS5_MAX_WAITING_COMPUTE_BUILDS=0" SKIP_RETURN_CODE 77
            FAIL_REGULAR_EXPRESSION "waits for host memory")
    add_test(NAME agc_driver_graphics_queue_pipeline_prebuild_empty_known COMMAND agc_driver_graphics_queue_pipeline_prebuild_tests empty-known)
    set_tests_properties(agc_driver_graphics_queue_pipeline_prebuild_empty_known PROPERTIES ENVIRONMENT "ANYPS5_NO_SHADER_CACHE=1" SKIP_RETURN_CODE 77)
    if(WIN32)
        set_tests_properties(
            agc_driver_graphics_queue_pipeline_prebuild_empty_known
            agc_driver_graphics_queue_pipeline_prebuild_memory_refused_no_waiting
            agc_driver_graphics_queue_pipeline_prebuild_memory_refused
            agc_driver_graphics_queue_pipeline_prebuild_module_hook
            agc_driver_graphics_queue_pipeline_prebuild_indirect
            agc_driver_graphics_queue_pipeline_prebuild_indirect_off
            agc_driver_graphics_queue_pipeline_prebuild_indirect_checked_off
            agc_driver_graphics_queue_pipeline_prebuild_off
            agc_driver_graphics_queue_pipeline_prebuild_rendering_wait
            agc_driver_graphics_queue_pipeline_prebuild_rendering_wait_off
            agc_driver_graphics_queue_pipeline_prebuild_eop_flip
            agc_driver_graphics_queue_pipeline_prebuild_eop_flip_off
            agc_driver_graphics_queue_pipeline_prebuild_register_list
            agc_driver_graphics_queue_pipeline_prebuild_refused
            agc_driver_graphics_queue_pipeline_prebuild_reused_address
            agc_driver_graphics_queue_pipeline_prebuild_reused_address_off
            agc_driver_graphics_queue_pipeline_prebuild_prepared
            agc_driver_graphics_queue_pipeline_prebuild_prepared_off
            agc_driver_graphics_queue_pipeline_prebuild_warmed_root
            agc_driver_graphics_queue_pipeline_prebuild_cond_exec
            agc_driver_graphics_queue_pipeline_prebuild_cond_exec_off
            PROPERTIES ENVIRONMENT_MODIFICATION "PATH=path_list_prepend:$<TARGET_FILE_DIR:libc>")
    endif()
endif()
