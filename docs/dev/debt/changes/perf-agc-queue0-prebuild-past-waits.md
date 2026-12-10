# libSceAgcDriver

## add Functional

- The [queue 0 pipeline look-ahead](../../../core/libs/prx/libSceAgcDriver/Execution/src/Driver/Dispatch/DispatchAhead.cpp) (libSceAgcDriver) requests compute pipelines for dispatches behind rendering waits, COND_EXEC and predication, from the registers and guest memory it sees at that time, and skips packets that access memory. A dispatch that never runs, or whose user data, registers or descriptors change before it runs, can get a pipeline for a variant it does not use. With `APS5_PROFILE_DRAW` the `[groupcap]` line counts requests whose dispatch used another program or variant; requests for dispatches that never run are not counted.
