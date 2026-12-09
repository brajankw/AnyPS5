# libSceAgcDriver

## add Functional

- [Background compile admission](../../../core/libs/prx/libSceAgcDriver/Execution/include/CompileBudget.hpp) (libSceAgcDriver) - the memory estimate is based on NVIDIA compute builds. A build ahead needs room above the reserve for itself and one like it at use (for itself only when `APS5_ASYNC_DRAW_COMPILE` skips its dispatches instead of building it at use), so a larger build at use can still go past the reserve. A compute build ahead that does not fit gives up its slot and is tried again every 500 ms; with `APS5_ASYNC_DRAW_COMPILE` its dispatches stay skipped until it fits, so one that never fits never runs. Platforms without a headroom reading defer builds to first use. Closes when: compile memory is measured per vendor and platform and the allowance tracks pending builds.
