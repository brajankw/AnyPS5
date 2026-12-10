cmake_minimum_required(VERSION 3.20)
if(NOT DEFINED REPLAY OR NOT DEFINED OUTPUT_ROOT)
    message(FATAL_ERROR "Missing replay tool or output root")
endif()
string(RANDOM LENGTH 12 ALPHABET 0123456789abcdef runId)
set(runDirectory "${OUTPUT_ROOT}/compute-warm-failure-${runId}")
file(MAKE_DIRECTORY "${runDirectory}")
if(NOT DEFINED ENV{ANYPS5_REQUIRE_VULKAN})
    execute_process(
            COMMAND "${REPLAY}" --fixture
            WORKING_DIRECTORY "${runDirectory}"
            RESULT_VARIABLE probeResult OUTPUT_VARIABLE probeOutput ERROR_VARIABLE probeError TIMEOUT 60
    )
    if(NOT probeResult STREQUAL "0" AND probeError MATCHES "vkCreateInstance|vkEnumeratePhysicalDevices|no usable Vulkan|physical device")
        file(REMOVE_RECURSE "${runDirectory}")
        message(STATUS "compute pipeline warm failure: skipped, no usable Vulkan device")
        return()
    endif()
endif()
set(captures "${runDirectory}/captures")
execute_process(
        COMMAND "${REPLAY}" --write-fixture "${captures}"
        WORKING_DIRECTORY "${runDirectory}"
        RESULT_VARIABLE fixtureResult OUTPUT_VARIABLE fixtureOutput ERROR_VARIABLE fixtureError TIMEOUT 20
)
if(NOT fixtureResult STREQUAL "0")
    message(FATAL_ERROR "Writing the fixture capture failed: ${fixtureResult}\n${fixtureOutput}\n${fixtureError}")
endif()
file(MAKE_DIRECTORY "${captures}/compute-broken")
file(WRITE "${captures}/compute-broken/capture.aps5cp" "not a compute pipeline capture")
set(cache "${runDirectory}/warm.vkcache")
execute_process(
        COMMAND "${REPLAY}" --warm-captures "${captures}" --cache-out "${cache}" --jobs 2
        WORKING_DIRECTORY "${runDirectory}"
        RESULT_VARIABLE result OUTPUT_VARIABLE output ERROR_VARIABLE error TIMEOUT 120
)
file(WRITE "${runDirectory}/warm-failed.log" "${output}\n${error}")
if(result STREQUAL "0")
    message(FATAL_ERROR "A warm run with a capture that failed to compile exited with 0:\n${output}\n${error}")
endif()
if(EXISTS "${cache}")
    message(FATAL_ERROR "A warm run with a capture that failed to compile wrote ${cache}:\n${output}\n${error}")
endif()
if(NOT output MATCHES "\"failed\":1,")
    message(FATAL_ERROR "A warm run did not report its failed capture:\n${output}\n${error}")
endif()
if(NOT error MATCHES "capture\\.aps5cp \\(ok\\)")
    message(FATAL_ERROR "The fixture capture did not compile in the warm run:\n${output}\n${error}")
endif()
file(REMOVE_RECURSE "${captures}/compute-broken")
execute_process(
        COMMAND "${REPLAY}" --warm-captures "${captures}" --cache-out "${cache}" --jobs 2
        WORKING_DIRECTORY "${runDirectory}"
        RESULT_VARIABLE result OUTPUT_VARIABLE output ERROR_VARIABLE error TIMEOUT 120
)
file(WRITE "${runDirectory}/warm.log" "${output}\n${error}")
if(NOT result STREQUAL "0" OR NOT EXISTS "${cache}" OR NOT output MATCHES "\"warmed\":1,\"skipped\":0,\"failed\":0,")
    message(FATAL_ERROR "A warm run of the fixture capture failed: ${result}\n${output}\n${error}")
endif()
file(REMOVE_RECURSE "${runDirectory}")
message(STATUS "compute pipeline warm failure: passed")
