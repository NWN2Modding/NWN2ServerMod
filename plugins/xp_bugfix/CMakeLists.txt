add_library(xp_bugfix SHARED
    XpBugfix.cpp
    AIUpdateThrottle.cpp
    ClientLookup.cpp
    CodePatch.cpp
    CrashFixes.cpp
    FacingPrecision.cpp
    LazyItemAI.cpp
    MemoryConstants.cpp
    ModuleDescription.cpp
    ObjectCache.cpp
    ScriptsRun.cpp
    ShutdownReport.cpp
    ${NWN2_PLUGIN_SUPPORT})

# No Detours: these fixes patch the middle of functions, which Detours does not do, and build their
# own trampolines instead - see CodePatch.h.
target_link_libraries(xp_bugfix PRIVATE nwn2_plugin_sdk yaml-cpp)

set_target_properties(xp_bugfix PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")

configure_file(xp_bugfix.yml "${CMAKE_BINARY_DIR}/bin/xp_bugfix.yml.sample" COPYONLY)
