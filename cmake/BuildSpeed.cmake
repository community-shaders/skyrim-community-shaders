# Compile-time settings for the plugin target. They change how the DLL is built, not what it does.
# Most of a compile is parsing headers, so keep often edited headers (RenderGraph/Frame/FrameDescription.h) out of widely
# included ones, and everything that changes with each commit out of the precompiled header.

# The plugin has no C++20 modules, and CMake would run the preprocessor over every source to look for them.
set_property(TARGET ${PROJECT_NAME} PROPERTY CXX_SCAN_FOR_MODULES OFF)

# The render graph's heavy submodule headers join the precompiled header (include/PCHRenderGraph.h).
# Turn it off in a build directory used to change those headers: an edit to one then rebuilds only its users.
option(SC_PCH_RENDER_GRAPH "Precompile the render graph's submodule headers" ON)
if(SC_PCH_RENDER_GRAPH)
    target_precompile_headers(${PROJECT_NAME} PRIVATE include/PCHRenderGraph.h)
endif()

option(
    SC_UNITY_BUILD
    "Compile the plugin's sources in batches (unity build), for dev builds"
    OFF
)
set(SC_UNITY_BATCH_SIZE
    8
    CACHE STRING
    "Sources per unity batch with SC_UNITY_BUILD"
)

# The trees batched, under src/: those where header parsing dominates.
set(SC_UNITY_DIRS
    "Features/DrawcallLimitFix;SceneRenderer;EnginePorts;RenderGraph"
)

if(SC_UNITY_BUILD)
    get_target_property(_sc_unity_sources ${PROJECT_NAME} SOURCES)
    set(_sc_unity_regex "")
    foreach(_d IN LISTS SC_UNITY_DIRS)
        list(
            APPEND _sc_unity_regex
            "^${CMAKE_SOURCE_DIR}/src/${_d}/.*\\.(cpp|cxx)$"
        )
    endforeach()
    list(JOIN _sc_unity_regex "|" _sc_unity_regex)
    list(FILTER _sc_unity_sources INCLUDE REGEX "${_sc_unity_regex}")
    list(SORT _sc_unity_sources)

    # Batches follow the sorted path order, and each directory two levels under src/ has its own. A hash of a file's
    # path says whether it starts a batch, which is named after it, so a new file changes at most two batches.
    math(
        EXPR _sc_unity_max
        "${SC_UNITY_BATCH_SIZE} + ${SC_UNITY_BATCH_SIZE} / 2"
    )
    set(_sc_unity_dir "")
    set(_sc_unity_count 0)
    set(_sc_unity_batch "")
    set(_sc_unity_batches 0)
    foreach(_src IN LISTS _sc_unity_sources)
        # Files with their own flags (the CPU cull's AVX kernels) or without the PCH stay alone.
        get_source_file_property(_skip "${_src}" SKIP_UNITY_BUILD_INCLUSION)
        get_source_file_property(_nopch "${_src}" SKIP_PRECOMPILE_HEADERS)
        get_source_file_property(_opts "${_src}" COMPILE_OPTIONS)
        if(_skip OR _nopch OR _opts)
            continue()
        endif()
        file(RELATIVE_PATH _rel "${CMAKE_SOURCE_DIR}" "${_src}")
        get_filename_component(_dir "${_rel}" DIRECTORY)
        string(REPLACE "/" ";" _parts "${_dir}")
        list(LENGTH _parts _depth)
        if(_depth GREATER 3)
            list(SUBLIST _parts 0 3 _parts)
        endif()
        list(JOIN _parts "_" _key)
        string(MAKE_C_IDENTIFIER "${_key}" _key)
        string(MD5 _hash "${_rel}")
        string(SUBSTRING "${_hash}" 0 7 _hash)
        math(EXPR _starts "0x${_hash} % ${SC_UNITY_BATCH_SIZE}")
        if(
            NOT _key STREQUAL _sc_unity_dir
            OR _starts EQUAL 0
            OR _sc_unity_count EQUAL _sc_unity_max
        )
            set(_sc_unity_dir "${_key}")
            set(_sc_unity_count 0)
            set(_sc_unity_batch "${_hash}")
            math(EXPR _sc_unity_batches "${_sc_unity_batches} + 1")
        endif()
        math(EXPR _sc_unity_count "${_sc_unity_count} + 1")
        set_source_files_properties(
            "${_src}"
            PROPERTIES UNITY_GROUP "${_key}_${_sc_unity_batch}"
        )
    endforeach()

    set_target_properties(
        ${PROJECT_NAME}
        PROPERTIES UNITY_BUILD ON UNITY_BUILD_MODE GROUP
    )

    # volk must come before any other Vulkan header in a translation unit, and an earlier file of a batch may have included
    # vulkan.h. It defines VK_NO_PROTOTYPES, so a file that calls Vulkan's exported functions must stay out of the batches.
    set_property(
        TARGET ${PROJECT_NAME}
        PROPERTY UNITY_BUILD_CODE_BEFORE_INCLUDE "#include <volk.h>"
    )

    message(
        STATUS
        "Unity build: on, ${_sc_unity_batches} batches of about ${SC_UNITY_BATCH_SIZE} sources"
    )
endif()
