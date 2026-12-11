# libSceAgcDriver

## add Functional

- [Dispatch relocation of table programs](../../../core/libs/prx/libSceAgcDriver/Execution/src/Driver/Dispatch/DispatchCache.cpp) (libSceAgcDriver) - a dispatch-cache entry of a program with image or bindless tables is reused through moved user-data pointers only when every table range lies outside the runs that move, each table base is found as a descriptor or pointer among the words the entry captured outside its tables or in user words that did not move, and every table read range lies in runs validated in place. A table reached through a pointer word inside a moved SRT, a table base the program computes from a moved word plus an offset, and a table whose base cannot be matched to a captured word miss as they did before, and are built again in full. Closes when: the capture records where each table base was read from.

# shader

## add Functional

- [Masked result memo and image tables](../../../core/shader/recompiler/Recompiler.cpp) (shader recompiler) - the masked result memo patches moved buffer and image addresses, user data and the flattened SRT into a donor result, but hashes each image table's base, records, words and read ranges exactly, so a dispatch or draw whose tables moved or changed materializes in full. Closes when: the table-derived parts of a result (the image table map, sampler table, table ranges, poison and bindless registrations) are rebuilt from the snapshot as a patch, with the table fields that shape the module kept in the masked hash.
