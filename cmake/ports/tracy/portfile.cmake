vcpkg_from_github(
    OUT_SOURCE_PATH SOURCE_PATH
    REPO wolfpld/tracy
    REF v0.15.0
    SHA512 a274fbb62ec25ab9b6025eeeb6e0458ba282fe61509dcd0daf824bdbcf3215c25eb992271d33cc88544068f83e00d791833e980eed7c8f4a1cd3ef71841cf38e
    HEAD_REF master
    PATCHES
        build-tools.patch
)

# Tracy's CMake has no TRACY_DELAYED_INIT option. Add one beside TRACY_MANUAL_LIFETIME, so the define reaches TracyClient's
# users too (it is part of the mangled names of the client's entry points).
vcpkg_replace_string("${SOURCE_PATH}/CMakeLists.txt"
    [[set_option(TRACY_MANUAL_LIFETIME "Enable the manual lifetime management of the profile" OFF TracyClient)]]
    [[set_option(TRACY_MANUAL_LIFETIME "Enable the manual lifetime management of the profile" OFF TracyClient)
set_option(TRACY_DELAYED_INIT "Initialize the profiler, and each thread's queue producer, on first use" OFF TracyClient)]]
)

# On demand, the symbol worker loads every module's symbols (SymInitialize, then each module's PDB) only once a profiler
# first connects: unconnected, nothing resolves a symbol, and the symbol tables are hundreds of MB of the game's memory.
# The wait clears the queue and m_symbolsBusy as the loop after it does: a connection can end between two of its checks, and
# the next one waits for m_symbolsBusy.
vcpkg_replace_string("${SOURCE_PATH}/public/client/TracyProfiler.cpp"
    [[    InitAllocator();
    InitCallstack();
    while( m_timeBegin.load( std::memory_order_relaxed ) == 0 )]]
    [[    InitAllocator();
#ifdef TRACY_ON_DEMAND
    while( !IsConnected() )
    {
        if( ShouldExit() )
        {
            s_symbolThreadGone.store( true, std::memory_order_release );
            return;
        }
        while( m_symbolQueue.front() ) m_symbolQueue.pop();
        std::this_thread::sleep_for( std::chrono::milliseconds( 20 ) );
        m_symbolsBusy.store( false, std::memory_order_release );
    }
#endif
    InitCallstack();
    while( m_timeBegin.load( std::memory_order_relaxed ) == 0 )]]
)

vcpkg_check_features(OUT_FEATURE_OPTIONS FEATURE_OPTIONS
    FEATURES
        on-demand TRACY_ON_DEMAND
        delayed-init TRACY_DELAYED_INIT
        fibers	  TRACY_FIBERS
        verbose   TRACY_VERBOSE
    INVERTED_FEATURES
        crash-handler TRACY_NO_CRASH_HANDLER
)

vcpkg_check_features(OUT_FEATURE_OPTIONS TOOLS_OPTIONS
    FEATURES
        cli-tools VCPKG_CLI_TOOLS
        gui-tools VCPKG_GUI_TOOLS
)

if("cli-tools" IN_LIST FEATURES OR "gui-tools" IN_LIST FEATURES)
    vcpkg_find_acquire_program(PKGCONFIG)
    list(APPEND TOOLS_OPTIONS "-DPKG_CONFIG_EXECUTABLE=${PKGCONFIG}")
endif()

if("gui-tools" IN_LIST FEATURES)
    vcpkg_find_acquire_program(PYTHON3)
    list(APPEND TOOLS_OPTIONS "-DPython3_EXECUTABLE=${PYTHON3}")
endif()

vcpkg_cmake_configure(
    SOURCE_PATH ${SOURCE_PATH}
    OPTIONS
        -DDOWNLOAD_CAPSTONE=OFF
        -DLEGACY=ON
        -DTRACY_ENABLE=ON
        # Listen on localhost only: listening on every interface makes Windows Firewall ask for network access at
        # every game launch. A local Tracy GUI still connects; profiling from another machine needs this off.
        -DTRACY_ONLY_LOCALHOST=ON
        ${FEATURE_OPTIONS}
    OPTIONS_RELEASE
        ${TOOLS_OPTIONS}
    MAYBE_UNUSED_VARIABLES
        DOWNLOAD_CAPSTONE
        LEGACY
)
vcpkg_cmake_install()
vcpkg_copy_pdbs()
vcpkg_cmake_config_fixup(PACKAGE_NAME Tracy CONFIG_PATH lib/cmake/Tracy)

function(tracy_copy_tool tool_name tool_dir)
    vcpkg_copy_tools(
        TOOL_NAMES "${tool_name}"
        SEARCH_DIR "${CURRENT_BUILDTREES_DIR}/${TARGET_TRIPLET}-rel/${tool_dir}"
    )
endfunction()

if("cli-tools" IN_LIST FEATURES)
    tracy_copy_tool(tracy-capture capture)
    tracy_copy_tool(tracy-csvexport csvexport)
    tracy_copy_tool(tracy-import-chrome import)
    tracy_copy_tool(tracy-import-fuchsia import)
    tracy_copy_tool(tracy-update update)
endif()
if("gui-tools" IN_LIST FEATURES)
    tracy_copy_tool(tracy-profiler profiler)
endif()

vcpkg_install_copyright(FILE_LIST "${SOURCE_PATH}/LICENSE")
file(REMOVE_RECURSE "${CURRENT_PACKAGES_DIR}/debug/include")
