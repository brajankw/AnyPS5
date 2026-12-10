# libSceAgcDriver

## add Functional

- [Empty indirect dispatch skip](../../../core/libs/prx/libSceAgcDriver/Execution/src/Driver/Dispatch/IndirectDispatch.cpp) (libSceAgcDriver) - a GPU-side DISPATCH_INDIRECT whose program its queue worker has not dispatched before, or whose last indirect dispatch took the driver 4 ms or more, has its arguments read on the CPU first (one wait for earlier GPU work) and is skipped when a count is zero. A program that stays expensive and empty waits at every dispatch. Such a dispatch is not resolved ahead at a gate. A program first dispatched directly is not checked until an indirect dispatch of it is expensive. Indirect dispatches that already read their arguments on the CPU are not skipped. `APS5_NO_EMPTY_INDIRECT_DISPATCH_SKIP=1` turns it off. Closes when: the counts come from the GPU without a CPU wait, or the waits are measured and cost nothing that shows.
