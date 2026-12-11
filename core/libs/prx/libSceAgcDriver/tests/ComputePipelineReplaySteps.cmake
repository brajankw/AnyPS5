foreach(required IN ITEMS REPLAY OUTPUT_ROOT)
    if(NOT DEFINED ${required})
        message(FATAL_ERROR "Missing ${required}")
    endif()
endforeach()
string(RANDOM LENGTH 16 ALPHABET 0123456789abcdef runId)
set(runDirectory "${OUTPUT_ROOT}/replay-steps-${runId}")
file(MAKE_DIRECTORY "${runDirectory}")
set(logFile "${runDirectory}/helper.log")
execute_process(
        COMMAND "${CMAKE_COMMAND}" -E env "VK_ICD_FILENAMES=${runDirectory}/none.json" "VK_DRIVER_FILES=${runDirectory}/none.json" "ANYPS5_LOG_FILE=${logFile}" "APS5_PIPELINE_STATS=" "${REPLAY}" --fixture --no-validate --cache-out "${runDirectory}/out.vkcache"
        WORKING_DIRECTORY "${runDirectory}"
        RESULT_VARIABLE result OUTPUT_VARIABLE output ERROR_VARIABLE error TIMEOUT 60
)
set(memory "free physical [0-9]+ MiB, commit available ([0-9]+ MiB|not enforced), job room ([0-9]+ MiB|unlimited)")
if(result STREQUAL "0")
    message(FATAL_ERROR "the replay tool built a pipeline without a Vulkan driver:\n${output}\n${error}")
endif()
foreach(expected IN ITEMS
        "compute pipeline replay step: starting \\(${memory}\\)"
        "compute pipeline replay step: reading the capture \\(${memory}\\)"
        "compute pipeline replay step: creating the device \\(${memory}\\)"
        "compute pipeline replay step: creating the Vulkan instance \\(${memory}\\)"
        "compute pipeline replay: failed while creating the Vulkan instance: [^\n]+ \\(${memory}\\)"
        "compute pipeline replay: exits with code 1 while creating the Vulkan instance \\(${memory}\\)")
    if(NOT error MATCHES "${expected}")
        message(FATAL_ERROR "the replay tool's standard error lacks \"${expected}\":\n${error}")
    endif()
endforeach()
file(READ "${logFile}" logged)
foreach(expected IN ITEMS
        "compute pipeline replay step: creating the Vulkan instance \\(${memory}\\)"
        "compute pipeline replay: exits with code 1 while creating the Vulkan instance")
    if(NOT logged MATCHES "${expected}")
        message(FATAL_ERROR "the log file lacks \"${expected}\":\n${logged}")
    endif()
endforeach()
file(REMOVE_RECURSE "${runDirectory}")
message(STATUS "compute pipeline replay: every step and the exit are reported with the host's memory")
