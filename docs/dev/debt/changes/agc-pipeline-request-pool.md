# libSceAgcDriver

## add Functional

- [Hand-over pipeline requests](../../../core/libs/prx/libSceAgcDriver/Execution/src/Driver/Draw/Draw.cpp) (libSceAgcDriver) - a draw handed to the queue-0 committer requests its graphics pipeline only when it is a direct draw without a draw-cache hit or recipe, or the last record of an indirect draw resolved on the CPU. An indirect draw the committer resolves itself, and a hit or recipe draw whose pipeline is no longer in the store, still have their pipeline built by the committer before it takes the GPU mutex, one after another. A request predicted with another key than the committer's only wastes its build. Closes when: every queued draw whose pipeline key is known on the worker requests it, and the store counts unused builds.
