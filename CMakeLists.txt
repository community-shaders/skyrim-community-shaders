cmake_minimum_required(VERSION 4.2)

set(VCPKG_BUILD_TYPE release CACHE STRING "")

# devbench bridge — declared before project() so the vcpkg toolchain (loaded at project())
# sees the manifest-feature selection. The devbench-api dependency lives behind the
# `devbench-bridge` vcpkg feature, so -DDEVBENCH_BRIDGE=OFF actually drops it (not just the
# find_package/link/define below).
option(
    DEVBENCH_BRIDGE
    "Register the plugin's tools into the devbench test bench (requires the devbench-api port; runtime no-op when no devbench host is present)"
    ON
)
if(DEVBENCH_BRIDGE)
    list(APPEND VCPKG_MANIFEST_FEATURES "devbench-bridge")
endif()

project(
    # gersemi: ignore
    CommunityShaders
    VERSION 2.0.0
    LANGUAGES CXX
)

if(NOT CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
    message(
        FATAL_ERROR
        "Community Shaders builds with Clang, but this build folder uses ${CMAKE_CXX_COMPILER}. Configure it with one of the "
        "presets. A folder made before the move to Clang needs `cmake --fresh --preset <name>`."
    )
endif()

# default install path
if(CMAKE_INSTALL_PREFIX_INITIALIZED_TO_DEFAULT)
    set_property(
        CACHE CMAKE_INSTALL_PREFIX
        PROPERTY VALUE "${CMAKE_CURRENT_BINARY_DIR}/aio"
    )
endif()

list(APPEND CMAKE_MODULE_PATH "${PROJECT_SOURCE_DIR}/cmake")

# ########################################################################################################################
# ## Build options
# ########################################################################################################################
message("Options:")
option(
    CS_RELEASE_PROFILE
    "Shipping defaults: no SPIR-V debug info. The Release preset sets this, turns off Aftermath, DevBench and NvPerf, and keeps Tracy's on-demand zones."
    OFF
)
option(
    CS_SHADER_CHECK
    "Check every SPIR-V module for code that is risky for a GPU driver's compiler, and stop the game on an error (tools/shader-check). The Dev-Fast preset turns it on, also for the optimized lab builds made from it. Debug builds always have it. Never for users' builds."
    OFF
)
option(
    CS_DCLF_DIAGNOSTICS
    "Build DCLF's compatibility monitor and the diagnostic capture's motion record. OFF compiles both out. The Release preset turns it off."
    ON
)
option(
    AFTERMATH
    "Integrate the NVIDIA Nsight Aftermath SDK so a GPU fault writes a decodable crash dump instead of a bare device-lost. Without the SDK, configuring warns and the build goes without it."
    ON
)
option(
    CS_ORG_MEMCHECK
    "Build the render graph's memory write validation (BasicRHI::MemCheck, ORG_MEMCHECK at run time). It does nothing until ORG_MEMCHECK turns it on. The Release and PR presets turn it off."
    ON
)
option(
    CS_GPU_LEDGER
    "Build ORG's GPU memory ledger and BasicRHI's memory tap (ORG_GPU_LEDGER at run time), which find memory reused or freed while the GPU still uses it. OFF compiles both out. Lab, Dev-Fast and debug builds turn it on; every build that ships leaves it off."
    OFF
)
option(
    AUTO_PLUGIN_DEPLOYMENT
    "Copy the build output and addons to env:CommunityShadersOutputDir."
    OFF
)
# The deploy targets, cached from env:CommunityShadersOutputDir when it is set, so that a reconfigure from a shell
# without the variable keeps deploying to them instead of dropping the deploy rules without a word.
if(DEFINED ENV{CommunityShadersOutputDir})
    set(CS_DEPLOY_DIRS "$ENV{CommunityShadersOutputDir}" CACHE STRING "Deploy targets (from env:CommunityShadersOutputDir)" FORCE)
else()
    set(CS_DEPLOY_DIRS "" CACHE STRING "Deploy targets (from env:CommunityShadersOutputDir)")
endif()
option(
    ZIP_TO_DIST
    "Zip the base mod and addons to their own zip file in dist."
    ON
)
option(
    AIO_ZIP_TO_DIST
    "Package the base mod and addons as an AIO archive in dist."
    ON
)
option(TRACY_SUPPORT "Enable support for tracy profiler" OFF)
option(
    CS_NO_TRACY
    "Compile out every Tracy zone, the render graph's too, so the plugin links no Tracy client and opens no socket. Needs TRACY_SUPPORT=OFF."
    OFF
)
# Nsight Perf (Developer Tools' GPU counters; both NvPerf backends). On by default with the SDK BasicRenderer ships, when
# this checkout sits in SARP; otherwise opt in with NVPERF_SDK_ROOT.
set(_NVPERF_DEFAULT_ROOT "${CMAKE_SOURCE_DIR}/../../BasicRenderer/ThirdParty/NVPerf")
if(EXISTS "${_NVPERF_DEFAULT_ROOT}/include/nvperf_host.h")
    set(_NVPERF_DEFAULT ON)
else()
    set(_NVPERF_DEFAULT OFF)
    set(_NVPERF_DEFAULT_ROOT "")
endif()
option(
    NVPERF_SUPPORT
    "Enable the Nsight Perf range profiler in Developer Tools (requires NVPERF_SDK_ROOT)"
    ${_NVPERF_DEFAULT}
)
set(NVPERF_SDK_ROOT
    "${_NVPERF_DEFAULT_ROOT}"
    CACHE PATH
    "Nsight Perf SDK directory (the one holding include/nvperf_host.h)"
)
option(
    ENABLE_ENB_EXTENDER
    "Enable ENBExtender reimplementation (weather blending, time-of-day, technique bindings)"
    ON
)
message("\tAuto plugin deployment: ${AUTO_PLUGIN_DEPLOYMENT}")
message("\tZip to dist: ${ZIP_TO_DIST}")
message("\tAIO archive to dist: ${AIO_ZIP_TO_DIST}")
message("\tTracy profiler: ${TRACY_SUPPORT}")
message("\tTracy compiled out: ${CS_NO_TRACY}")
message("\tNsight Perf: ${NVPERF_SUPPORT}")

# #######################################################################################################################
# # Build version info from git
# #######################################################################################################################
find_package(Git QUIET)
if(GIT_FOUND)
    execute_process(
        COMMAND ${GIT_EXECUTABLE} describe --tags --dirty --always
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
        OUTPUT_VARIABLE GIT_DESCRIBE
        OUTPUT_STRIP_TRAILING_WHITESPACE
        ERROR_QUIET
    )
    execute_process(
        COMMAND ${GIT_EXECUTABLE} branch --show-current
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
        OUTPUT_VARIABLE GIT_BRANCH
        OUTPUT_STRIP_TRAILING_WHITESPACE
        ERROR_QUIET
    )
    execute_process(
        COMMAND ${GIT_EXECUTABLE} rev-parse --short=9 HEAD
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
        OUTPUT_VARIABLE GIT_HASH
        OUTPUT_STRIP_TRAILING_WHITESPACE
        ERROR_QUIET
    )
    execute_process(
        COMMAND ${GIT_EXECUTABLE} status --porcelain --untracked-files=no
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
        OUTPUT_VARIABLE _git_status
        OUTPUT_STRIP_TRAILING_WHITESPACE
        ERROR_QUIET
    )
    if(_git_status STREQUAL "")
        set(GIT_DIRTY "false")
    else()
        set(GIT_DIRTY "true")
    endif()
    # CI PR checkouts are detached, so use the PR's source branch
    if(GIT_BRANCH STREQUAL "" AND NOT "$ENV{GITHUB_HEAD_REF}" STREQUAL "")
        set(GIT_BRANCH "$ENV{GITHUB_HEAD_REF}")
    endif()
    # Untrusted (PR authors pick it) and lands in a C++ string literal
    string(REGEX REPLACE "[^A-Za-z0-9._/-]" "_" GIT_BRANCH "${GIT_BRANCH}")
    # Only CI artifacts are official builds
    if(NOT GIT_BRANCH STREQUAL "" AND NOT "$ENV{CI}" STREQUAL "true")
        string(APPEND GIT_BRANCH "*")
    endif()
else()
    set(GIT_DESCRIBE "unknown")
    set(GIT_HASH "")
    set(GIT_DIRTY "false")
endif()
message("\tBuild version: ${GIT_DESCRIBE}")
message("\tBuild branch: ${GIT_BRANCH}")

# #######################################################################################################################
# # Add CMake features
# #######################################################################################################################
include(XSEPlugin)

# The crash dump helper (tools/crash-dump-helper): the plugin starts it at load and it writes CommunityShaders.dmp from
# outside the game (XSEPlugin.cpp, StartCrashDumpHelper). Shipped beside the DLL in SKSE/Plugins.
add_executable(CommunityShadersCrashDump ${CMAKE_SOURCE_DIR}/tools/crash-dump-helper/main.cpp)
target_compile_features(CommunityShadersCrashDump PRIVATE cxx_std_23)
target_link_libraries(CommunityShadersCrashDump PRIVATE dbghelp)
add_dependencies(${PROJECT_NAME} CommunityShadersCrashDump)

# #######################################################################################################################
# # Find dependencies
# #######################################################################################################################
find_package(magic_enum CONFIG REQUIRED)
find_package(xbyak CONFIG REQUIRED)
find_package(nlohmann_json CONFIG REQUIRED)
find_package(imgui CONFIG REQUIRED)
find_package(EASTL CONFIG REQUIRED)
find_package(directxtk CONFIG REQUIRED)
find_package(directxtex CONFIG REQUIRED)
find_package(libavif 1.4.1 EXACT CONFIG REQUIRED)
find_path(CLIB_UTIL_INCLUDE_DIRS "ClibUtil/utils.hpp")
find_package(pystring CONFIG REQUIRED)
find_package(cppwinrt CONFIG REQUIRED)
find_package(unordered_dense CONFIG REQUIRED)
find_package(efsw CONFIG REQUIRED)
find_package(xxHash CONFIG REQUIRED)
find_package(Tracy CONFIG REQUIRED)
# The render graph and BasicTelemetry always link Tracy, and the Tracy target hands TRACY_ENABLE to everything that
# links it. Without that define Tracy's macros do nothing, so no code calls the client and the linker drops it.
if(CS_NO_TRACY)
    if(TRACY_SUPPORT)
        message(FATAL_ERROR "CS_NO_TRACY needs TRACY_SUPPORT=OFF")
    endif()
    get_target_property(_cs_tracy_defs Tracy::TracyClient INTERFACE_COMPILE_DEFINITIONS)
    list(REMOVE_ITEM _cs_tracy_defs TRACY_ENABLE)
    set_target_properties(Tracy::TracyClient PROPERTIES INTERFACE_COMPILE_DEFINITIONS "${_cs_tracy_defs}")
endif()
find_package(effects11 CONFIG REQUIRED)

if(DEVBENCH_BRIDGE)
    find_package(devbench-api CONFIG REQUIRED)
endif()
find_path(DETOURS_INCLUDE_DIRS "detours/detours.h")
find_library(DETOURS_LIBRARY detours REQUIRED)

# Vulkan headers must match across the DXVK and upscaler interop boundary.
find_package(Vulkan REQUIRED)

# NVIDIA Nsight Aftermath. A GPU fault otherwise surfaces only as VK_ERROR_DEVICE_LOST with
# nothing to attribute it to; Aftermath turns that into a dump naming the faulting shader and
# the last markers the GPU reached. Searched in order: -DAFTERMATH_SDK_DIR, the
# NSIGHT_AFTERMATH_SDK environment variable, a vendored extern/aftermath, then the default
# install location.
if(AFTERMATH)
    set(AFTERMATH_SDK_DIR "" CACHE PATH "Root of the Nsight Aftermath SDK (the directory holding include/ and lib/).")
    set(_AFTERMATH_CANDIDATES
        "${AFTERMATH_SDK_DIR}"
        "$ENV{NSIGHT_AFTERMATH_SDK}"
        "${CMAKE_SOURCE_DIR}/extern/aftermath"
        "D:/dev/aftermath"
    )
    set(_AFTERMATH_ROOT "")
    foreach(_candidate IN LISTS _AFTERMATH_CANDIDATES)
        if(_candidate AND EXISTS "${_candidate}/include/GFSDK_Aftermath.h")
            set(_AFTERMATH_ROOT "${_candidate}")
            break()
        endif()
    endforeach()

    if(NOT _AFTERMATH_ROOT)
        message(
            WARNING
            "The Nsight Aftermath SDK was not found, so this build writes no NVIDIA GPU crash dumps. Searched: ${_AFTERMATH_CANDIDATES}. "
            "To have them, install it or point -DAFTERMATH_SDK_DIR or NSIGHT_AFTERMATH_SDK at it."
        )
        # For this configure only: the cached option stays ON, so the next configure looks for the SDK again.
        set(AFTERMATH OFF)
    endif()
endif()
if(AFTERMATH)
    set(_AFTERMATH_LIB "${_AFTERMATH_ROOT}/lib/x64/GFSDK_Aftermath_Lib.x64.lib")
    set(AFTERMATH_RUNTIME_DLL "${_AFTERMATH_ROOT}/lib/x64/GFSDK_Aftermath_Lib.x64.dll")
    foreach(_required IN ITEMS "${_AFTERMATH_LIB}" "${AFTERMATH_RUNTIME_DLL}")
        if(NOT EXISTS "${_required}")
            message(FATAL_ERROR "Nsight Aftermath SDK at ${_AFTERMATH_ROOT} is missing ${_required}")
        endif()
    endforeach()

    message(STATUS "Nsight Aftermath: ${_AFTERMATH_ROOT}")
    target_include_directories(${PROJECT_NAME} PRIVATE "${_AFTERMATH_ROOT}/include")
    target_link_libraries(${PROJECT_NAME} PRIVATE "${_AFTERMATH_LIB}" delayimp)
    target_compile_definitions(${PROJECT_NAME} PRIVATE CS_ENABLE_AFTERMATH)

    # Delay-load it. The SDK runtime ships in CommunityShaders/bin, which is not on the DLL search
    # path, so an ordinary import would stop CommunityShaders.dll loading at all whenever the file
    # is missing -- a diagnostic aid must never be able to do that. Aftermath::Enable() loads it by
    # full path first and touches no imported symbol if that fails.
    target_link_options(${PROJECT_NAME} PRIVATE "/DELAYLOAD:GFSDK_Aftermath_Lib.x64.dll")
endif()

# Streamline is linked as headers and loaded through its Vulkan interposer at runtime.
add_subdirectory(${CMAKE_SOURCE_DIR}/cmake/Streamline)

# FSR on the system D3D11 runtime (CS_NATIVE_D3D11=1): the FidelityFX SDK's D3D11 backend, built from source. DXVK and native
# modes run FSR through Streamline's sl.fsr instead.
include(FidelityFX-SDK)

target_compile_definitions(
    ${PROJECT_NAME}
    PRIVATE "$<$<BOOL:${TRACY_SUPPORT}>:TRACY_SUPPORT>"
    PRIVATE "$<$<BOOL:${CS_RELEASE_PROFILE}>:CS_RELEASE_PROFILE>"
    PRIVATE "$<$<NOT:$<BOOL:${CS_DCLF_DIAGNOSTICS}>>:CS_NO_DCLF_DIAGNOSTICS>"
    # Dev-Fast and Debug builds may compile shader stages with debug info (RenderGraph::ShaderDebugInfo). Release builds never do.
    PRIVATE "$<$<OR:$<BOOL:${SC_DEVFAST_OPTS}>,$<CONFIG:Debug>>:CS_SHADER_DEBUG_BUILD>"
    PRIVATE "$<$<OR:$<BOOL:${CS_SHADER_CHECK}>,$<CONFIG:Debug>>:CS_SHADER_CHECK>"
    PRIVATE "$<$<BOOL:${ENABLE_ENB_EXTENDER}>:ENABLE_ENB_EXTENDER>"
)

file(
    GLOB FEATURE_SHADER_DIRS
    RELATIVE "${CMAKE_SOURCE_DIR}"
    "${CMAKE_SOURCE_DIR}/features/*/Shaders"
)

foreach(_dir IN LISTS FEATURE_SHADER_DIRS)
    target_include_directories(
        ${PROJECT_NAME}
        PRIVATE "${CMAKE_SOURCE_DIR}/${_dir}"
    )
endforeach()

target_include_directories(
    ${PROJECT_NAME}
    PRIVATE
        ${CLIB_UTIL_INCLUDE_DIRS}
        "${CMAKE_SOURCE_DIR}/package/Shaders"
        "${CMAKE_SOURCE_DIR}/extern/sk_hdr_png/include"
        ${DETOURS_INCLUDE_DIRS}
)

target_compile_definitions(${PROJECT_NAME} PRIVATE SK_HDR_PNG_COMMUNITY_SHADERS)

target_link_libraries(
    ${PROJECT_NAME}
    PRIVATE
        Microsoft::CppWinRT
        magic_enum::magic_enum
        xbyak::xbyak
        nlohmann_json::nlohmann_json
        imgui::imgui
        EASTL
        Microsoft::DirectXTK
        Microsoft::DirectXTex
        avif
        pystring::pystring
        unordered_dense::unordered_dense
        efsw::efsw
        xxHash::xxhash
        Tracy::TracyClient
        ${DETOURS_LIBRARY}
        Microsoft::Effects11
        windowsapp
        windowscodecs
        dbghelp
        Vulkan::Vulkan
        Streamline
        comdlg32
)

# devbench bridge: opt-out via -DDEVBENCH_BRIDGE=OFF. When off, the port isn't required
# and DevBenchBridge.cpp compiles to an empty Install().
if(DEVBENCH_BRIDGE)
    target_link_libraries(${PROJECT_NAME} PRIVATE DevBench::API)
    target_compile_definitions(${PROJECT_NAME} PRIVATE DEVBENCH_BRIDGE_ENABLED)
endif()

# Nsight Perf: NVPERF_SUPPORT with NVPERF_SDK_ROOT (by default the SDK BasicRenderer ships, when present). The SDK is a
# login-gated NVIDIA download, so it is never fetched. One SDK drives both NvPerf backends: the D3D11 one builds with
# NVPERF_ENABLED; the Vulkan one also needs the render graph (cmake/RenderGraph.cmake), whose OpenRenderGraph
# Telemetry/NvPerfCapture links the same SDK (NVPerf::Host, ORG_ENABLE_NVPERF). nvperf_grfx_host.dll is delay-loaded
# and installed once, in CommunityShaders/bin beside the DXVK DLLs; NvPerf loads it by path before the first call, so
# the plugin still loads where the file is absent.
set(CS_NVPERF_DLL)
if(NVPERF_SUPPORT)
    find_path(
        NVPERF_INCLUDE_DIR
        nvperf_d3d11_target.h
        PATHS "${NVPERF_SDK_ROOT}/include"
        NO_DEFAULT_PATH
    )
    find_library(
        NVPERF_LIBRARY
        nvperf_grfx_host
        PATHS "${NVPERF_SDK_ROOT}/lib/x64" "${NVPERF_SDK_ROOT}/bin/x64"
        NO_DEFAULT_PATH
    )
    find_file(
        NVPERF_DLL
        nvperf_grfx_host.dll
        PATHS "${NVPERF_SDK_ROOT}/bin/x64"
        NO_DEFAULT_PATH
    )
    if(NOT NVPERF_INCLUDE_DIR OR NOT NVPERF_LIBRARY OR NOT NVPERF_DLL)
        message(
            FATAL_ERROR
            "NVPERF_SUPPORT is ON but NVPERF_SDK_ROOT ('${NVPERF_SDK_ROOT}') lacks the Nsight Perf SDK: "
            "need include/nvperf_d3d11_target.h (${NVPERF_INCLUDE_DIR}), "
            "nvperf_grfx_host.lib (${NVPERF_LIBRARY}) and bin/x64/nvperf_grfx_host.dll (${NVPERF_DLL})"
        )
    endif()
    # The SDK as a target: the plugin links it, and OpenRenderGraph picks it up by name.
    if(NOT TARGET NVPerf::Host)
        add_library(NVPerf::Host UNKNOWN IMPORTED GLOBAL)
        set_target_properties(
            NVPerf::Host
            PROPERTIES
                IMPORTED_LOCATION "${NVPERF_LIBRARY}"
                INTERFACE_INCLUDE_DIRECTORIES "${NVPERF_INCLUDE_DIR}"
        )
    endif()
    target_link_libraries(${PROJECT_NAME} PRIVATE NVPerf::Host delayimp)
    target_link_options(
        ${PROJECT_NAME}
        PRIVATE
            "/DELAYLOAD:nvperf_grfx_host.dll"
            # The SDK's import library exports a DllMain, which lld-link skips with a warning that /WX would make an error.
            "/IGNORE:importeddllmain"
    )
    target_compile_definitions(${PROJECT_NAME} PRIVATE NVPERF_ENABLED)
    set(CS_NVPERF_DLL "${NVPERF_DLL}")
    install(
        FILES "${NVPERF_DLL}"
        DESTINATION SKSE/Plugins/CommunityShaders/bin
        COMPONENT DXVK
    )
    set(ORG_ENABLE_NVPERF ON CACHE BOOL "" FORCE)
    set(ORG_NVPERF_ROOT "${NVPERF_SDK_ROOT}" CACHE PATH "" FORCE)
else()
    set(ORG_ENABLE_NVPERF OFF CACHE BOOL "" FORCE)
endif()

# GPUPerfAPI (AMD's counters: the GPU counter profiler's GPA backends, src/Features/RemoteControl/Gpa*.cpp). Its MIT
# headers are vendored in extern/GPUPerfAPI, so the backends always build; its DLLs load at run time from
# CommunityShaders/bin (or CS_GPA_DIR), and a missing DLL only leaves AMD counters unavailable. GPA_RUNTIME_DIR: a release's
# bin folder (https://github.com/GPUOpen-Tools/gpu_performance_api/releases, 4.4.x) whose DLLs are staged and installed there.
target_include_directories(${PROJECT_NAME} PRIVATE "${CMAKE_SOURCE_DIR}/extern/GPUPerfAPI/include")
set(GPA_RUNTIME_DIR "" CACHE PATH "GPUPerfAPI release bin folder whose DLLs are installed beside DXVK's (optional)")
set(CS_GPA_DLLS)
if(GPA_RUNTIME_DIR)
    foreach(_gpa_dll IN ITEMS GPUPerfAPIDX11-x64.dll GPUPerfAPIVK-x64.dll)
        if(NOT EXISTS "${GPA_RUNTIME_DIR}/${_gpa_dll}")
            message(FATAL_ERROR "GPA_RUNTIME_DIR ('${GPA_RUNTIME_DIR}') lacks ${_gpa_dll}")
        endif()
        list(APPEND CS_GPA_DLLS "${GPA_RUNTIME_DIR}/${_gpa_dll}")
    endforeach()
    install(
        FILES ${CS_GPA_DLLS}
        DESTINATION SKSE/Plugins/CommunityShaders/bin
        COMPONENT DXVK
    )
endif()

# OpenRenderGraph on DXVK's Vulkan device. Every build has it.
include(cmake/RenderGraph.cmake)
# The persistent shader cache.
include("${CS_ORG_ROOT}/ORGModuleServices/cmake/ShaderStore.cmake")
target_link_libraries(${PROJECT_NAME} PRIVATE ORGModuleServices::ShaderStore)

# #######################################################################################################################
# # Feature version detection
# #######################################################################################################################
file(
    GLOB_RECURSE FEATURE_CONFIG_FILES
    LIST_DIRECTORIES false
    CONFIGURE_DEPENDS
    "features/*/Shaders/Features/*.ini"
)

foreach(FEATURE_PATH ${FEATURE_CONFIG_FILES})
    get_filename_component(FEATURE ${FEATURE_PATH} NAME_WE)
    file(READ "${FEATURE_PATH}" CONFIG_VALUE)
    string(STRIP "${CONFIG_VALUE}" CONFIG_VALUE)
    if(CONFIG_VALUE)
        string(
            REGEX MATCH "[Vv]ersion[ \t]*=[ \t]*([0-9]+)-([0-9]+)-([0-9]+)"
            _VERSION_MATCH
            "${CONFIG_VALUE}"
        )
        if(_VERSION_MATCH)
            set(ver_major ${CMAKE_MATCH_1})
            set(ver_minor ${CMAKE_MATCH_2})
            set(ver_patch ${CMAKE_MATCH_3})
            list(
                APPEND FEATURE_VERSIONS
                "\t\t{\"${FEATURE}\"sv, {${ver_major},${ver_minor},${ver_patch}}}"
            )
        else()
            message(
                WARNING
                "Feature config file '${FEATURE_PATH}' does not contain a valid version string. Skipping."
            )
        endif()
    else()
        message(
            WARNING
            "Feature config file '${FEATURE_PATH}' is empty or contains only whitespace. Skipping version detection for this feature."
        )
    endif()

    # Detect release stage from Alpha/Beta flags. Alpha takes precedence when
    # both are set. A truthy value is required; absent or non-truthy means the
    # feature is a full Release.
    # Anchor to a line start ((^|[\r\n]); CMake regex has no multiline mode) so a
    # settings key ending in "alpha"/"beta" (e.g. WaterAlpha = 1) is not mistaken
    # for a stage flag. Keep in sync with the line-anchored match in
    # tools/feature_version_audit.py.
    # NOTE: guard on the match-result variable because CMAKE_MATCH_2 (the value)
    # retains its prior value (the version major, above) when a REGEX MATCH misses.
    set(_STAGE_ALPHA "")
    set(_STAGE_BETA "")
    string(
        REGEX MATCH "(^|[\r\n])[ \t]*[Aa]lpha[ \t]*=[ \t]*([A-Za-z0-9]+)"
        _STAGE_ALPHA_MATCH
        "${CONFIG_VALUE}"
    )
    if(_STAGE_ALPHA_MATCH)
        string(TOLOWER "${CMAKE_MATCH_2}" _STAGE_ALPHA)
    endif()
    string(
        REGEX MATCH "(^|[\r\n])[ \t]*[Bb]eta[ \t]*=[ \t]*([A-Za-z0-9]+)"
        _STAGE_BETA_MATCH
        "${CONFIG_VALUE}"
    )
    if(_STAGE_BETA_MATCH)
        string(TOLOWER "${CMAKE_MATCH_2}" _STAGE_BETA)
    endif()
    if(_STAGE_ALPHA MATCHES "^(true|1|yes|on)$")
        list(APPEND FEATURE_ALPHA_NAMES "\t\t\"${FEATURE}\"sv")
    elseif(_STAGE_BETA MATCHES "^(true|1|yes|on)$")
        list(APPEND FEATURE_BETA_NAMES "\t\t\"${FEATURE}\"sv")
    endif()

    # Detect the Unreleased flag, which gates UI visibility independently of the
    # release stage above. Same line anchoring and CMAKE_MATCH_2 guard.
    set(_STAGE_UNRELEASED "")
    string(
        REGEX MATCH "(^|[\r\n])[ \t]*[Uu]nreleased[ \t]*=[ \t]*([A-Za-z0-9]+)"
        _STAGE_UNRELEASED_MATCH
        "${CONFIG_VALUE}"
    )
    if(_STAGE_UNRELEASED_MATCH)
        string(TOLOWER "${CMAKE_MATCH_2}" _STAGE_UNRELEASED)
    endif()
    if(_STAGE_UNRELEASED MATCHES "^(true|1|yes|on)$")
        list(APPEND FEATURE_UNRELEASED_NAMES "\t\t\"${FEATURE}\"sv")
    endif()

    # Detect core features by checking for the CORE marker file in the
    # feature root (features/<Folder>/CORE). FEATURE_PATH is
    # features/<Folder>/Shaders/Features/<ShortName>.ini, so the feature
    # root is three directories up.
    get_filename_component(_FEATURE_DIR "${FEATURE_PATH}" DIRECTORY)
    get_filename_component(_FEATURE_DIR "${_FEATURE_DIR}" DIRECTORY)
    get_filename_component(_FEATURE_DIR "${_FEATURE_DIR}" DIRECTORY)
    if(EXISTS "${_FEATURE_DIR}/CORE")
        list(APPEND FEATURE_CORE_NAMES "\t\t\"${FEATURE}\"sv")
    endif()
endforeach()

set_property(
    DIRECTORY
    APPEND
    PROPERTY CMAKE_CONFIGURE_DEPENDS "${FEATURE_CONFIG_FILES}"
)

string(REPLACE ";" ",\n" FEATURE_VERSIONS "${FEATURE_VERSIONS}")
string(REPLACE ";" ",\n" FEATURE_CORE_NAMES "${FEATURE_CORE_NAMES}")
string(REPLACE ";" ",\n" FEATURE_ALPHA_NAMES "${FEATURE_ALPHA_NAMES}")
string(REPLACE ";" ",\n" FEATURE_BETA_NAMES "${FEATURE_BETA_NAMES}")
string(REPLACE ";" ",\n" FEATURE_UNRELEASED_NAMES "${FEATURE_UNRELEASED_NAMES}")

configure_file(
    ${CMAKE_CURRENT_SOURCE_DIR}/cmake/FeatureVersions.h.in
    ${CMAKE_CURRENT_BINARY_DIR}/cmake/FeatureVersions.h
    @ONLY
)

target_sources(
    "${PROJECT_NAME}"
    PRIVATE ${CMAKE_CURRENT_BINARY_DIR}/cmake/FeatureVersions.h
)

# Shipped shader hashes, compiled in and checked at startup (src/Integrity.cpp)
file(
    GLOB_RECURSE CS_MANIFEST_SHADERS
    LIST_DIRECTORIES false
    CONFIGURE_DEPENDS
    "${CMAKE_SOURCE_DIR}/package/Shaders/*.hlsl"
    "${CMAKE_SOURCE_DIR}/package/Shaders/*.hlsli"
    "${CMAKE_SOURCE_DIR}/features/*.hlsl"
    "${CMAKE_SOURCE_DIR}/features/*.hlsli"
)
set(CS_SHADER_MANIFEST "${CMAKE_CURRENT_BINARY_DIR}/cmake/ShaderManifest.cpp")
add_custom_command(
    OUTPUT "${CS_SHADER_MANIFEST}"
    COMMAND
        ${CMAKE_COMMAND} -DSOURCE_DIR=${CMAKE_SOURCE_DIR}
        -DOUTPUT=${CS_SHADER_MANIFEST} -P
        "${CMAKE_SOURCE_DIR}/cmake/GenerateShaderManifest.cmake"
    DEPENDS
        ${CS_MANIFEST_SHADERS}
        ${FEATURE_CONFIG_FILES}
        "${CMAKE_SOURCE_DIR}/cmake/GenerateShaderManifest.cmake"
    COMMENT "Hashing shipped shaders"
    VERBATIM
)
target_sources(${PROJECT_NAME} PRIVATE "${CS_SHADER_MANIFEST}")

# #######################################################################################################################
# # Theme presets
# #######################################################################################################################
set(THEMES_DIR
    "${CMAKE_CURRENT_SOURCE_DIR}/package/SKSE/Plugins/CommunityShaders/Themes"
)
file(GLOB THEME_JSON_FILES CONFIGURE_DEPENDS "${THEMES_DIR}/*.json")
set(THEME_PRESET_NAMES_LIST "")
foreach(f IN LISTS THEME_JSON_FILES)
    get_filename_component(name "${f}" NAME_WE)
    list(APPEND THEME_PRESET_NAMES_LIST "${name}")
endforeach()
list(SORT THEME_PRESET_NAMES_LIST)
list(LENGTH THEME_PRESET_NAMES_LIST THEME_PRESET_COUNT)
set(THEME_PRESET_NAMES "")
foreach(p IN LISTS THEME_PRESET_NAMES_LIST)
    set(THEME_PRESET_NAMES "${THEME_PRESET_NAMES}\t\t\"${p}\",\n")
endforeach()
string(REGEX REPLACE ",\n$" "" THEME_PRESET_NAMES "${THEME_PRESET_NAMES}")

configure_file(
    ${CMAKE_CURRENT_SOURCE_DIR}/cmake/ThemePresets.h.in
    ${CMAKE_CURRENT_BINARY_DIR}/cmake/ThemePresets.h
    @ONLY
)

target_sources(
    "${PROJECT_NAME}"
    PRIVATE ${CMAKE_CURRENT_BINARY_DIR}/cmake/ThemePresets.h
)

# #######################################################################################################################
# # Scene settings catalog
# #######################################################################################################################

# The generator's annotations (`str | None`) need 3.10.
find_package(Python3 3.10 COMPONENTS Interpreter REQUIRED)
set(SCENE_SETTINGS_PYTHON_EXECUTABLE "${Python3_EXECUTABLE}")

set(SCENE_SETTINGS_CATALOG_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated")
set(SCENE_SETTINGS_CATALOG_HEADER
    "${SCENE_SETTINGS_CATALOG_DIR}/SceneSettingsCatalog.generated.h"
)
set(SCENE_SETTINGS_CATALOG_SOURCE
    "${SCENE_SETTINGS_CATALOG_DIR}/SceneSettingsCatalog.generated.cpp"
)
set(SCENE_SETTINGS_ADAPTERS_SOURCE
    "${SCENE_SETTINGS_CATALOG_DIR}/FeatureSceneSettingsAdapters.generated.cpp"
)
set(SCENE_SETTINGS_CATALOG_STAMP
    "${SCENE_SETTINGS_CATALOG_DIR}/SceneSettingsCatalog.stamp"
)
set(SCENE_SETTINGS_CATALOG_FLOORS
    "${CMAKE_CURRENT_SOURCE_DIR}/cmake/scene_settings_catalog_floors.json"
)

file(
    GLOB_RECURSE SCENE_SETTINGS_CATALOG_INPUTS
    LIST_DIRECTORIES false
    CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/src/*.h"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/*.hpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/*.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/*.cxx"
)
# The generator skips the scene renderer's and Drawcall Limit Fix's trees (build_entries), so their files are not inputs.
# Without this, every edit there reruns the generator before any object can compile.
list(FILTER SCENE_SETTINGS_CATALOG_INPUTS EXCLUDE REGEX "/src/(Features/DrawcallLimitFix|SceneRenderer)/")

# The generator rewrites only outputs whose text changed, so their objects survive an unrelated edit. The
# stamp is the output instead, or MSBuild would see them older than the sources and rerun every build.
add_custom_command(
    OUTPUT "${SCENE_SETTINGS_CATALOG_STAMP}"
    BYPRODUCTS
        "${SCENE_SETTINGS_CATALOG_HEADER}"
        "${SCENE_SETTINGS_CATALOG_SOURCE}"
        "${SCENE_SETTINGS_ADAPTERS_SOURCE}"
    COMMAND
        ${SCENE_SETTINGS_PYTHON_EXECUTABLE}
        "${CMAKE_CURRENT_SOURCE_DIR}/cmake/generate_scene_settings_catalog.py"
        --source-dir "${CMAKE_CURRENT_SOURCE_DIR}" --out-dir
        "${SCENE_SETTINGS_CATALOG_DIR}" --min-entries 645 --min-controllable 538
        --min-controllable-features 34 --feature-floors
        "${SCENE_SETTINGS_CATALOG_FLOORS}" --stamp
        "${SCENE_SETTINGS_CATALOG_STAMP}"
    DEPENDS
        "${CMAKE_CURRENT_SOURCE_DIR}/cmake/generate_scene_settings_catalog.py"
        "${SCENE_SETTINGS_CATALOG_FLOORS}"
        ${SCENE_SETTINGS_CATALOG_INPUTS}
    COMMENT "Generating scene settings catalog"
    VERBATIM
)

target_include_directories(
    "${PROJECT_NAME}"
    PRIVATE "${SCENE_SETTINGS_CATALOG_DIR}"
)

target_sources(
    "${PROJECT_NAME}"
    PRIVATE
        "${SCENE_SETTINGS_CATALOG_STAMP}"
        "${SCENE_SETTINGS_CATALOG_HEADER}"
        "${SCENE_SETTINGS_CATALOG_SOURCE}"
        "${SCENE_SETTINGS_ADAPTERS_SOURCE}"
)

# Compile-time settings (module scanning off, unity builds for dev presets).
include(cmake/BuildSpeed.cmake)

# #######################################################################################################################
# # clang-format
# #######################################################################################################################

find_program(CLANG_FORMAT_PATH clang-format)
if(CLANG_FORMAT_PATH)
    add_custom_target(
        FORMAT_CODE
        COMMAND ${CLANG_FORMAT_PATH} -i -style=file ${CPP_SOURCES};${HLSL_FILES}
        COMMENT "Running clang format for cpp and hlsl files"
    )
endif()

# #######################################################################################################################
# # HLSL additional include directories for VS intellisense
# #######################################################################################################################

set(HLSL_INCLUDE_DIRS ${FEATURE_SHADER_DIRS} "package/Shaders")

set(HLSL_INCLUDE_JSON "")
foreach(dir IN LISTS HLSL_INCLUDE_DIRS)
    if(HLSL_INCLUDE_JSON STREQUAL "")
        set(HLSL_INCLUDE_JSON "    \"${dir}\"")
    else()
        set(HLSL_INCLUDE_JSON "${HLSL_INCLUDE_JSON},\n    \"${dir}\"")
    endif()
endforeach()

configure_file(
    "${CMAKE_CURRENT_SOURCE_DIR}/cmake/shadertoolsconfig.json.in"
    "${CMAKE_CURRENT_SOURCE_DIR}/shadertoolsconfig.json"
    @ONLY
)

# #######################################################################################################################
# # Shader validation config generation
# #######################################################################################################################

# Add target to generate shader validation configuration files
# This requires hlslkit and valid Skyrim installations with recent log files
find_program(POWERSHELL_PATH pwsh powershell)
if(POWERSHELL_PATH)
    add_custom_target(
        generate_shader_configs
        COMMAND
            ${POWERSHELL_PATH} -ExecutionPolicy Bypass -File
            "${CMAKE_SOURCE_DIR}/.github/configs/generate-shader-configs.ps1"
            -OutputDir "${CMAKE_SOURCE_DIR}/.github/configs"
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
        COMMENT
            "Generating shader validation configuration files from Skyrim log files"
    )
endif()

# #######################################################################################################################
# # Automatic deployment
# #######################################################################################################################
file(GLOB FEATURE_PATHS LIST_DIRECTORIES true ${CMAKE_SOURCE_DIR}/features/*)
# Drop empty leftover feature dirs (e.g. after a rename) so they do not create
# Package-* targets or get copied into AIO / install trees as empty folders.
set(_valid_feature_paths "")
foreach(_fpath IN LISTS FEATURE_PATHS)
    if(IS_DIRECTORY "${_fpath}")
        file(GLOB_RECURSE _feat_files LIST_DIRECTORIES FALSE "${_fpath}/*")
        if(_feat_files)
            list(APPEND _valid_feature_paths "${_fpath}")
        else()
            get_filename_component(_feat_name "${_fpath}" NAME)
            message(STATUS "Skipping empty feature directory: ${_feat_name}")
        endif()
    endif()
endforeach()
set(FEATURE_PATHS ${_valid_feature_paths})
unset(_valid_feature_paths)
unset(_feat_files)
string(TIMESTAMP UTC_NOW "%Y-%m-%dT%H-%MZ" UTC)

# Set AIO directory path used by multiple targets below
set(AIO_DIR "${CMAKE_CURRENT_BINARY_DIR}/aio")

# Robocopy wrapper for Windows incremental file copy (used by deployment targets).
# We invoke through `cmd /c "<absolute-path>"` rather than the bare wrapper path because
# modern Windows refuses to execute scripts from the current directory without an explicit
# `.\` prefix, and CMake strips the absolute path on COMMAND args that live inside
# CMAKE_BINARY_DIR (the custom-build CWD). Treating the wrapper as an argument to cmd
# keeps the absolute path intact in the generated MSBuild command.
if(WIN32)
    set(ROBOCOPY_WRAPPER_PATH "${CMAKE_BINARY_DIR}/robocopy_wrapper.cmd")
    file(
        WRITE ${ROBOCOPY_WRAPPER_PATH}
        "@echo off\r\nrem Robocopy wrapper: forwards all args to robocopy and normalizes exit codes\r\nrobocopy %*\r\nset rc=%ERRORLEVEL%\r\nif %rc% GEQ 8 exit /b %rc%\r\nexit /b 0\r\n"
    )
    set(ROBOCOPY_WRAPPER cmd /c "${ROBOCOPY_WRAPPER_PATH}")
endif()

# #######################################################################################################################
# # CMake install() infrastructure for manual packaging
# #######################################################################################################################

# Append a '/' to the end of each feature path for installation all its contents but not itself
set(FEATURE_PATHS_SLASH ${FEATURE_PATHS})
list(TRANSFORM FEATURE_PATHS_SLASH APPEND /)

# Install logic for AIO package
# To copy AIO package at a folder do `${CMAKE_COMMAND} --install ${CMAKE_BINARY_DIR} --prefix ${AIO_DIR}`
# The AIO staging folder is wiped before a fresh install so removed files don't linger. Any other
# --prefix (e.g. a live Skyrim Data folder) is installed over in place and never deleted: a
# recursive delete there would take every other mod with it.
install(CODE "set(_cs_aio_dir \"${AIO_DIR}\")")
install(
    CODE
        [[
    cmake_path(ABSOLUTE_PATH CMAKE_INSTALL_PREFIX NORMALIZE OUTPUT_VARIABLE _cs_prefix)
    cmake_path(ABSOLUTE_PATH _cs_aio_dir NORMALIZE OUTPUT_VARIABLE _cs_aio)
    string(REGEX REPLACE "/$" "" _cs_prefix "${_cs_prefix}")
    string(REGEX REPLACE "/$" "" _cs_aio "${_cs_aio}")
    if(CMAKE_HOST_WIN32)
        string(TOLOWER "${_cs_prefix}" _cs_prefix)
        string(TOLOWER "${_cs_aio}" _cs_aio)
    endif()
    if(_cs_prefix STREQUAL _cs_aio)
        file(REMOVE_RECURSE "${_cs_aio_dir}")
    else()
        message(STATUS "Installing over ${CMAKE_INSTALL_PREFIX} without cleaning it (only ${_cs_aio_dir} is cleaned first)")
    endif()
]]
)
install(TARGETS ${PROJECT_NAME} RUNTIME DESTINATION SKSE/Plugins COMPONENT SKSE)
install(TARGETS CommunityShadersCrashDump RUNTIME DESTINATION SKSE/Plugins COMPONENT SKSE)
install(
    FILES $<TARGET_PDB_FILE:${PROJECT_NAME}>
    DESTINATION SKSE/Plugins
    COMPONENT SKSE
)
install(
    DIRECTORY ${CMAKE_SOURCE_DIR}/package/ ${FEATURE_PATHS_SLASH}
    DESTINATION .
    COMPONENT Shaders
    PATTERN "Tests" EXCLUDE
)
# Icon fonts + licenses live under src/Menu/Icons/glyphs; deploy under Icons/glyphs (not Fonts).
# CONFIGURE_DEPENDS picks up new TTFs / LICENSE files without editing this list.
set(CS_ICON_FONT_SRC_DIR "${CMAKE_SOURCE_DIR}/src/Menu/Icons/glyphs")
set(CS_ICON_FONT_DST_REL "Interface/CommunityShaders/Icons/glyphs")
file(
    GLOB CS_ICON_FONT_FILES
    CONFIGURE_DEPENDS
    LIST_DIRECTORIES FALSE
    "${CS_ICON_FONT_SRC_DIR}/*.ttf"
    "${CS_ICON_FONT_SRC_DIR}/*LICENSE*.txt"
)
install(
    FILES ${CS_ICON_FONT_FILES}
    DESTINATION ${CS_ICON_FONT_DST_REL}
    COMPONENT Shaders
)
install(CODE "file(REMOVE \${CMAKE_INSTALL_PREFIX}/Core)" COMPONENT Shaders)

# The rest of the Licenses folder lives in package/; these two sit at the repo root for GitHub.
set(LICENSES_DESTINATION SKSE/Plugins/CommunityShaders/Licenses)
set(ROOT_LICENSE_FILES
    "${CMAKE_SOURCE_DIR}/COPYING.txt"
    "${CMAKE_SOURCE_DIR}/EXCEPTIONS.md"
)
install(
    FILES ${ROOT_LICENSE_FILES}
    DESTINATION ${LICENSES_DESTINATION}
    COMPONENT SKSE
)

# Remove runtime directories superseded by the unified bin layout.
install(CODE
    "file(REMOVE_RECURSE
        \"\${CMAKE_INSTALL_PREFIX}/SKSE/Plugins/CommunityShaders/dxvk\"
        \"\${CMAKE_INSTALL_PREFIX}/SKSE/Plugins/CommunityShaders/Streamline\"
        \"\${CMAKE_INSTALL_PREFIX}/SKSE/Plugins/CommunityShaders/NvPerf\"
    )"
    COMPONENT Shaders
)

# Stage prefixed DXVK DLLs without colliding with the system D3D modules.
set(DXVK_BUILD_DIR "${CMAKE_SOURCE_DIR}/extern/dxvk/build/src")
set(_DXVK_RUNTIME_DLLS
    "${DXVK_BUILD_DIR}/d3d11/dxvk_d3d11.dll"
    "${DXVK_BUILD_DIR}/dxgi/dxvk_dxgi.dll"
)
install(
    CODE
    "
    execute_process(
        COMMAND powershell -NoProfile -ExecutionPolicy Bypass
            -File \"${CMAKE_SOURCE_DIR}/tools/stage-dxvk-dlls.ps1\"
            -Src \"${DXVK_BUILD_DIR}\"
            -Dst \"\${CMAKE_INSTALL_PREFIX}/SKSE/Plugins/CommunityShaders/bin\"
        RESULT_VARIABLE _dxvk_stage_rc
    )
    if(NOT _dxvk_stage_rc EQUAL 0)
        message(FATAL_ERROR \"stage-dxvk-dlls.ps1 failed with code \${_dxvk_stage_rc}\")
    endif()
    "
    COMPONENT DXVK
)

# DXC for the render graph's runtime SPIR-V compilation, beside the DXVK DLLs (RenderGraphRuntime loads it from there).
if(CS_DXC_RUNTIME_DLLS)
    install(FILES ${CS_DXC_RUNTIME_DLLS} DESTINATION SKSE/Plugins/CommunityShaders/bin COMPONENT DXVK)
endif()

# The D3D12 Agility SDK's runtime for native DirectX 12 (cmake/RenderGraph.cmake), in a folder of its own: D3D12 loads it by
# path, and it must not sit where the loader finds it for d3d12.dll's own D3D12Core.dll.
if(CS_D3D12_AGILITY_DLL)
    install(FILES "${CS_D3D12_AGILITY_DLL}" "${CS_D3D12_AGILITY_LICENSE}" DESTINATION SKSE/Plugins/CommunityShaders/D3D12 COMPONENT SKSE)
endif()

# Prebuilt runtimes ship from package/; locally built fork plugins are staged below.
# FSR requires the pinned Vulkan runtime to be present and unmodified.
set(_FFX_VK_RUNTIME "${CMAKE_SOURCE_DIR}/package/SKSE/Plugins/CommunityShaders/bin/amd_fidelityfx_vk.dll")
if(NOT EXISTS "${_FFX_VK_RUNTIME}")
    message(FATAL_ERROR "Missing Vulkan FSR runtime: ${_FFX_VK_RUNTIME}")
endif()
set(_FFX_VK_PINNED "${CMAKE_SOURCE_DIR}/extern/Streamline/external/fidelityfx-bin/amd_fidelityfx_vk.dll")
if(NOT EXISTS "${_FFX_VK_PINNED}")
    message(FATAL_ERROR "Missing pinned Vulkan FSR runtime: ${_FFX_VK_PINNED}; run git lfs pull in extern/Streamline")
endif()
file(SHA256 "${_FFX_VK_RUNTIME}" _FFX_VK_RUNTIME_SHA256)
file(SHA256 "${_FFX_VK_PINNED}" _FFX_VK_PINNED_SHA256)
if(NOT _FFX_VK_RUNTIME_SHA256 STREQUAL _FFX_VK_PINNED_SHA256)
    message(FATAL_ERROR "Packaged Vulkan FSR runtime does not match the pinned Streamline fork")
endif()

# Native D3D12's FSR runtime (sl.fsr on a D3D12 device): AMD's signed amd_fidelityfx_dx12.dll, pinned to the FidelityFX SDK the fork
# carries when that submodule is checked out.
set(_FFX_DX12_RUNTIME "${CMAKE_SOURCE_DIR}/package/SKSE/Plugins/CommunityShaders/bin/amd_fidelityfx_dx12.dll")
if(NOT EXISTS "${_FFX_DX12_RUNTIME}")
    message(FATAL_ERROR "Missing D3D12 FSR runtime: ${_FFX_DX12_RUNTIME}")
endif()
set(_FFX_DX12_PINNED "${CMAKE_SOURCE_DIR}/extern/Streamline/external/fidelityfx-sdk/PrebuiltSignedDLL/amd_fidelityfx_dx12.dll")
if(EXISTS "${_FFX_DX12_PINNED}")
    file(SHA256 "${_FFX_DX12_RUNTIME}" _FFX_DX12_RUNTIME_SHA256)
    file(SHA256 "${_FFX_DX12_PINNED}" _FFX_DX12_PINNED_SHA256)
    if(NOT _FFX_DX12_RUNTIME_SHA256 STREQUAL _FFX_DX12_PINNED_SHA256)
        message(FATAL_ERROR "Packaged D3D12 FSR runtime does not match the FidelityFX SDK the Streamline fork pins")
    endif()
endif()

# Reject legacy backend binaries in package inputs: any D3D12 runtime but the pinned FidelityFX one above.
file(GLOB_RECURSE _LEGACY_UPSCALING_RUNTIMES
    "${CMAKE_SOURCE_DIR}/package/*dx12*.dll"
    "${CMAKE_SOURCE_DIR}/package/*d3d12*.dll"
    "${CMAKE_SOURCE_DIR}/features/Upscaling/*dx12*.dll"
    "${CMAKE_SOURCE_DIR}/features/Upscaling/*d3d12*.dll"
)
list(FILTER _LEGACY_UPSCALING_RUNTIMES EXCLUDE REGEX "/package/SKSE/Plugins/CommunityShaders/bin/amd_fidelityfx_dx12[.]dll$")
if(_LEGACY_UPSCALING_RUNTIMES)
    message(FATAL_ERROR "Legacy upscaling runtimes found in Vulkan package inputs: ${_LEGACY_UPSCALING_RUNTIMES}")
endif()

# Only stage plugins requested by Streamline initialization. Explicit paths make
# a missing build output fail package installation instead of silently omitting it.
set(_SL_FORK_DLLS)
foreach(_plugin IN ITEMS sl.interposer sl.fsr sl.fsr_g sl.xess)
    list(APPEND _SL_FORK_DLLS "${CMAKE_SOURCE_DIR}/extern/Streamline/_artifacts/${_plugin}/Develop_x64/${_plugin}.dll")
endforeach()
install(
    FILES ${_SL_FORK_DLLS}
    DESTINATION SKSE/Plugins/CommunityShaders/bin
    COMPONENT Streamline
)

if(AFTERMATH)
    install(
        FILES "${AFTERMATH_RUNTIME_DLL}"
        DESTINATION SKSE/Plugins/CommunityShaders/bin
        COMPONENT Aftermath
    )

    # Ship the SDK's terms alongside its runtime, as we do for every other bundled binary.
    if(EXISTS "${_AFTERMATH_ROOT}/LICENSE")
        install(
            FILES "${_AFTERMATH_ROOT}/LICENSE"
            DESTINATION SKSE/Plugins/CommunityShaders/bin
            RENAME aftermath.license.txt
            COMPONENT Aftermath
        )
    endif()
endif()

set(_DXVK_LICENSE "${CMAKE_SOURCE_DIR}/extern/dxvk/LICENSE")
set(_FFX_LICENSE "${CMAKE_SOURCE_DIR}/extern/Streamline/external/fidelityfx-sdk/LICENSE.txt")
set(_XESS_LICENSE "${CMAKE_SOURCE_DIR}/extern/Streamline/external/xess/LICENSE.txt")
set(_XESS_THIRD_PARTY_NOTICES "${CMAKE_SOURCE_DIR}/extern/Streamline/external/xess/third-party-programs.txt")
# Linked into the plugin (cmake/TreeSitter.cmake; the grammar through ORGModuleServices::Fx), both MIT.
set(_TREE_SITTER_LICENSE "${CMAKE_SOURCE_DIR}/extern/tree-sitter/LICENSE")
set(_TREE_SITTER_HLSL_LICENSE "${CMAKE_SOURCE_DIR}/extern/tree-sitter-hlsl/LICENSE")
install(
    FILES "${_TREE_SITTER_LICENSE}"
    DESTINATION SKSE/Plugins/CommunityShaders/bin
    RENAME tree-sitter.license.txt
    COMPONENT SKSE
)
install(
    FILES "${_TREE_SITTER_HLSL_LICENSE}"
    DESTINATION SKSE/Plugins/CommunityShaders/bin
    RENAME tree-sitter-hlsl.license.txt
    COMPONENT SKSE
)
install(
    FILES "${_DXVK_LICENSE}"
    DESTINATION SKSE/Plugins/CommunityShaders/bin
    RENAME dxvk.license.txt
    COMPONENT DXVK
)
install(
    FILES "${_FFX_LICENSE}"
    DESTINATION SKSE/Plugins/CommunityShaders/bin
    RENAME fidelityfx.license.txt
    COMPONENT Streamline
)
install(
    FILES "${_XESS_LICENSE}"
    DESTINATION SKSE/Plugins/CommunityShaders/bin
    RENAME xess.license.txt
    COMPONENT Streamline
)
install(
    FILES "${_XESS_THIRD_PARTY_NOTICES}"
    DESTINATION SKSE/Plugins/CommunityShaders/bin
    RENAME xess.third-party-programs.txt
    COMPONENT Streamline
)
set(
    _AIO_RUNTIME_INPUTS
    ${_DXVK_RUNTIME_DLLS}
    ${_SL_FORK_DLLS}
    "${_DXVK_LICENSE}"
    "${_FFX_LICENSE}"
    "${_XESS_LICENSE}"
    "${_XESS_THIRD_PARTY_NOTICES}"
    ${CS_D3D12_AGILITY_DLL}
    ${CS_D3D12_AGILITY_LICENSE}
)

# #######################################################################################################################
# # Automatic AIO preparation (incremental copy system)
# #######################################################################################################################

if(AUTO_PLUGIN_DEPLOYMENT OR AIO_ZIP_TO_DIST)
    message("Preparing AIO package in ${AIO_DIR}")

    function(append_copy_if_different _cmds _srcs _src_base _dst_base)
        foreach(_src IN LISTS ${_srcs})
            file(RELATIVE_PATH _rel "${_src_base}" "${_src}")
            set(_dst "${_dst_base}/${_rel}")
            get_filename_component(_dst_dir "${_dst}" DIRECTORY)
            list(
                APPEND ${_cmds}
                COMMAND
                ${CMAKE_COMMAND}
                -E
                make_directory
                "${_dst_dir}"
                COMMAND
                ${CMAKE_COMMAND}
                -E
                copy_if_different
                "${_src}"
                "${_dst}"
            )
        endforeach()
        set(${_cmds} ${${_cmds}} PARENT_SCOPE)
    endfunction()

    # Prepare AIO only when sources change. Gather package + feature files as
    # inputs so the prepare step runs only when something actually changed.
    # Shader files are intentionally excluded - copy_shaders.stamp owns those,
    # and including them here causes a race where two parallel custom-build
    # rules call cmake -E copy_if_different on the same destination file
    # (Permission denied on Windows when one process has it open for write).
    file(
        GLOB_RECURSE _AIO_PACKAGE_FILES
        LIST_DIRECTORIES FALSE
        "${CMAKE_SOURCE_DIR}/package/*"
    )
    list(FILTER _AIO_PACKAGE_FILES EXCLUDE REGEX "/Tests/")
    list(FILTER _AIO_PACKAGE_FILES EXCLUDE REGEX "/Shaders/")
    foreach(_fpath IN LISTS FEATURE_PATHS)
        file(GLOB_RECURSE _tmp LIST_DIRECTORIES FALSE "${_fpath}/*")
        list(FILTER _tmp EXCLUDE REGEX "/Shaders/")
        list(APPEND _AIO_PACKAGE_FILES ${_tmp})
    endforeach()
    list(
        APPEND _AIO_PACKAGE_FILES
        ${_AIO_RUNTIME_INPUTS}
    )
    list(APPEND _AIO_PACKAGE_FILES ${CS_ICON_FONT_FILES})
    list(APPEND _AIO_PACKAGE_FILES ${ROOT_LICENSE_FILES})

    # Prepare AIO by copying files only when different. This avoids updating
    # timestamps for unchanged files and prevents downstream incremental
    # deploys from copying everything every build.
    set(_prepare_aio_cmds)

    # Write feature paths to a file so the cleanup script can read them.
    # Passing paths with spaces via -D on the command line breaks quoting
    # in the Visual Studio generator.
    set(_feature_paths_file "${CMAKE_CURRENT_BINARY_DIR}/feature_paths.txt")
    file(WRITE "${_feature_paths_file}" "")
    foreach(_fpath IN LISTS FEATURE_PATHS)
        file(APPEND "${_feature_paths_file}" "${_fpath}\n")
    endforeach()

    set(_runtime_paths_file "${CMAKE_CURRENT_BINARY_DIR}/runtime_paths.txt")
    file(WRITE "${_runtime_paths_file}" "")
    # Every runtime PREPARE_AIO stages into bin (DXC and NvPerf too): the cleanup removes what is not listed, and the staging
    # then copies it again with a fresh timestamp each build, which changes the render graph's compiler fingerprint (the
    # DLL's write time) and so every ORG shader cache key.
    foreach(_runtime_file IN LISTS _DXVK_RUNTIME_DLLS _SL_FORK_DLLS CS_DXC_RUNTIME_DLLS CS_NVPERF_DLL CS_GPA_DLLS AFTERMATH_RUNTIME_DLL)
        get_filename_component(_runtime_name "${_runtime_file}" NAME)
        file(APPEND "${_runtime_paths_file}" "SKSE/Plugins/CommunityShaders/bin/${_runtime_name}\n")
    endforeach()
    foreach(
        _runtime_name
        IN ITEMS
            dxvk.license.txt
            fidelityfx.license.txt
            xess.license.txt
            xess.third-party-programs.txt
            tree-sitter.license.txt
            tree-sitter-hlsl.license.txt
    )
        file(APPEND "${_runtime_paths_file}" "SKSE/Plugins/CommunityShaders/bin/${_runtime_name}\n")
    endforeach()
    foreach(_agility_file IN LISTS CS_D3D12_AGILITY_DLL CS_D3D12_AGILITY_LICENSE)
        get_filename_component(_agility_name "${_agility_file}" NAME)
        file(APPEND "${_runtime_paths_file}" "SKSE/Plugins/CommunityShaders/D3D12/${_agility_name}\n")
    endforeach()

    # Ensure SKSE/Plugins dir exists
    # Note: DLL and PDB are copied via POST_BUILD command to avoid race conditions
    list(
        APPEND _prepare_aio_cmds
        COMMAND
        ${CMAKE_COMMAND}
        -E
        make_directory
        "${AIO_DIR}/SKSE/Plugins"
    )
    list(
        APPEND _prepare_aio_cmds
        COMMAND
        ${CMAKE_COMMAND}
        -DMODE=AIO
        -DAIO_DIR="${AIO_DIR}"
        -DSOURCE_DIR="${CMAKE_SOURCE_DIR}"
        -DFEATURE_PATHS_FILE="${_feature_paths_file}"
        -DRUNTIME_PATHS_FILE="${_runtime_paths_file}"
        -P
        "${CMAKE_SOURCE_DIR}/cmake/CleanupStaleEntries.cmake"
    )

    # Copy package files (exclude test files from production packages, and
    # exclude shaders since copy_shaders.stamp owns those - see input-tracking
    # comment above for the race-condition rationale).
    file(
        GLOB_RECURSE _AIO_PACKAGE_SOURCE_FILES
        LIST_DIRECTORIES FALSE
        "${CMAKE_SOURCE_DIR}/package/*"
    )
    list(FILTER _AIO_PACKAGE_SOURCE_FILES EXCLUDE REGEX "/Tests/")
    list(FILTER _AIO_PACKAGE_SOURCE_FILES EXCLUDE REGEX "/Shaders/")
    append_copy_if_different(_prepare_aio_cmds _AIO_PACKAGE_SOURCE_FILES "${CMAKE_SOURCE_DIR}/package" "${AIO_DIR}")
    append_copy_if_different(_prepare_aio_cmds ROOT_LICENSE_FILES "${CMAKE_SOURCE_DIR}" "${AIO_DIR}/${LICENSES_DESTINATION}")

    # Icon fonts are sourced from src/Menu/Icons/glyphs (CS_ICON_FONT_FILES glob).
    list(
        APPEND _prepare_aio_cmds
        COMMAND
        ${CMAKE_COMMAND}
        -E
        make_directory
        "${AIO_DIR}/${CS_ICON_FONT_DST_REL}"
    )
    foreach(_icon_font_src IN LISTS CS_ICON_FONT_FILES)
        get_filename_component(_icon_font_name "${_icon_font_src}" NAME)
        list(
            APPEND _prepare_aio_cmds
            COMMAND
            ${CMAKE_COMMAND}
            -E
            copy_if_different
            "${_icon_font_src}"
            "${AIO_DIR}/${CS_ICON_FONT_DST_REL}/${_icon_font_name}"
        )
    endforeach()

    # Copy feature folders (only files, preserve existing files in AIO).
    # Shader files are excluded - copy_shaders.stamp owns the Shaders/ subdir
    # so the two custom-build rules don't race on the same destinations.
    foreach(_fpath IN LISTS FEATURE_PATHS)
        if(EXISTS "${_fpath}")
            file(
                GLOB_RECURSE _feature_files
                LIST_DIRECTORIES FALSE
                "${_fpath}/*"
            )
            list(FILTER _feature_files EXCLUDE REGEX "/Shaders/")
            append_copy_if_different(_prepare_aio_cmds _feature_files "${_fpath}" "${AIO_DIR}")
        endif()
    endforeach()

    # Mirror runtime install rules into the glob-based AIO staging path.
    set(_aio_runtime_dir "${AIO_DIR}/SKSE/Plugins/CommunityShaders/bin")

    # Remove the old split layout without clearing other incremental AIO files.
    list(
        APPEND _prepare_aio_cmds
        COMMAND ${CMAKE_COMMAND} -E remove_directory "${AIO_DIR}/SKSE/Plugins/CommunityShaders/dxvk"
        COMMAND ${CMAKE_COMMAND} -E remove_directory "${AIO_DIR}/SKSE/Plugins/CommunityShaders/Streamline"
        COMMAND ${CMAKE_COMMAND} -E remove_directory "${AIO_DIR}/SKSE/Plugins/CommunityShaders/NvPerf"
        COMMAND ${CMAKE_COMMAND} -E make_directory "${_aio_runtime_dir}"
    )

    list(
        APPEND _prepare_aio_cmds
        COMMAND powershell -NoProfile -ExecutionPolicy Bypass
            -File "${CMAKE_SOURCE_DIR}/tools/stage-dxvk-dlls.ps1"
            -Src "${DXVK_BUILD_DIR}"
            -Dst "${_aio_runtime_dir}"
    )
    foreach(_dxc IN LISTS CS_DXC_RUNTIME_DLLS CS_NVPERF_DLL CS_GPA_DLLS AFTERMATH_RUNTIME_DLL)
        list(APPEND _prepare_aio_cmds COMMAND ${CMAKE_COMMAND} -E copy_if_different "${_dxc}" "${_aio_runtime_dir}/")
    endforeach()

    # Stage locally built Streamline fork plugins.
    foreach(_sl IN LISTS _SL_FORK_DLLS)
        list(APPEND _prepare_aio_cmds COMMAND ${CMAKE_COMMAND} -E copy_if_different "${_sl}" "${_aio_runtime_dir}/")
    endforeach()

    list(
        APPEND _prepare_aio_cmds
        COMMAND ${CMAKE_COMMAND} -E copy_if_different "${_DXVK_LICENSE}" "${_aio_runtime_dir}/dxvk.license.txt"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different "${_FFX_LICENSE}" "${_aio_runtime_dir}/fidelityfx.license.txt"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different "${_XESS_LICENSE}" "${_aio_runtime_dir}/xess.license.txt"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different "${_XESS_THIRD_PARTY_NOTICES}" "${_aio_runtime_dir}/xess.third-party-programs.txt"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different "${_TREE_SITTER_LICENSE}" "${_aio_runtime_dir}/tree-sitter.license.txt"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different "${_TREE_SITTER_HLSL_LICENSE}" "${_aio_runtime_dir}/tree-sitter-hlsl.license.txt"
    )

    foreach(_agility_file IN LISTS CS_D3D12_AGILITY_DLL CS_D3D12_AGILITY_LICENSE)
        list(
            APPEND _prepare_aio_cmds
            COMMAND ${CMAKE_COMMAND} -E make_directory "${AIO_DIR}/SKSE/Plugins/CommunityShaders/D3D12"
            COMMAND ${CMAKE_COMMAND} -E copy_if_different "${_agility_file}" "${AIO_DIR}/SKSE/Plugins/CommunityShaders/D3D12/"
        )
    endforeach()

    # Remove CORE from AIO if it exists (keep rest intact)
    list(
        APPEND _prepare_aio_cmds
        COMMAND
        ${CMAKE_COMMAND}
        -E
        remove
        "${AIO_DIR}/CORE"
    )
    list(
        APPEND _prepare_aio_cmds
        COMMAND
        ${CMAKE_COMMAND}
        -E
        touch
        ${CMAKE_CURRENT_BINARY_DIR}/prepare_aio.stamp
    )

    add_custom_command(
        OUTPUT
            ${CMAKE_CURRENT_BINARY_DIR}/prepare_aio.stamp
            ${_prepare_aio_cmds}
        DEPENDS
            ${_AIO_PACKAGE_FILES}
            ${CS_DXC_RUNTIME_DLLS}
            ${CS_NVPERF_DLL}
            ${CS_GPA_DLLS}
            ${CMAKE_SOURCE_DIR}/cmake/CleanupStaleEntries.cmake
    )

    # If AIO was manually (or programmatically) deleted, the stamp is stale â€”
    # clear it so cmake --build re-runs PREPARE_AIO to recreate the directory.
    if(NOT EXISTS "${AIO_DIR}")
        file(
            REMOVE
            "${CMAKE_CURRENT_BINARY_DIR}/prepare_aio.stamp"
            "${CMAKE_CURRENT_BINARY_DIR}/copy_shaders.stamp"
        )
    endif()

    add_custom_target(
        PREPARE_AIO
        ALL
        DEPENDS ${CMAKE_CURRENT_BINARY_DIR}/prepare_aio.stamp
    )
    # Ordered after the plugin, but not rerun by its link: the staging copies none of its outputs (its POST_BUILD below
    # copies the DLL and PDB), so a file dependency on it reran the staging, the AIO shader copy and the deploys every link.
    add_dependencies(PREPARE_AIO ${PROJECT_NAME})

    # Copy DLL and PDB using POST_BUILD to avoid race conditions with file locking
    # This ensures the linker has fully released the files before we attempt to copy them
    add_custom_command(
        TARGET ${PROJECT_NAME}
        POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E make_directory "${AIO_DIR}/SKSE/Plugins"
        COMMAND
            ${CMAKE_COMMAND} -E copy_if_different
            "$<TARGET_FILE:${PROJECT_NAME}>"
            "${AIO_DIR}/SKSE/Plugins/$<TARGET_FILE_NAME:${PROJECT_NAME}>"
        COMMAND
            ${CMAKE_COMMAND} -E copy_if_different
            "$<TARGET_PDB_FILE:${PROJECT_NAME}>"
            "${AIO_DIR}/SKSE/Plugins/$<TARGET_PDB_FILE_NAME:${PROJECT_NAME}>"
        COMMAND
            ${CMAKE_COMMAND} -E copy_if_different
            "$<TARGET_FILE:CommunityShadersCrashDump>"
            "${AIO_DIR}/SKSE/Plugins/$<TARGET_FILE_NAME:CommunityShadersCrashDump>"
        COMMENT "Copying built DLL, PDB and crash dump helper to AIO package"
        VERBATIM
    )
    # Only copy shaders when HLSL files change; copy individually so unchanged
    # files do not get their timestamps updated.
    file(
        GLOB_RECURSE _package_shaders
        LIST_DIRECTORIES FALSE
        CONFIGURE_DEPENDS
        "${CMAKE_SOURCE_DIR}/package/Shaders/*"
    )
    # Exclude test files from production packages
    list(FILTER _package_shaders EXCLUDE REGEX "/Tests/")
    set(_shader_copy_cmds)
    set(_shader_copy_inputs ${_package_shaders})

    set(_feature_shader_paths_file
        "${CMAKE_CURRENT_BINARY_DIR}/feature_shader_paths.txt"
    )
    file(WRITE "${_feature_shader_paths_file}" "")
    foreach(_fpath IN LISTS FEATURE_PATHS)
        if(EXISTS "${_fpath}/Shaders")
            file(APPEND "${_feature_shader_paths_file}" "${_fpath}/Shaders\n")
        endif()
    endforeach()

    list(
        APPEND _shader_copy_cmds
        COMMAND
        ${CMAKE_COMMAND}
        -DMODE=SHADERS
        -DAIO_DIR="${AIO_DIR}"
        -DSOURCE_DIR="${CMAKE_SOURCE_DIR}"
        -DFEATURE_SHADER_PATHS_FILE="${_feature_shader_paths_file}"
        -P
        "${CMAKE_SOURCE_DIR}/cmake/CleanupStaleEntries.cmake"
    )

    append_copy_if_different(_shader_copy_cmds _package_shaders "${CMAKE_SOURCE_DIR}/package/Shaders" "${AIO_DIR}/Shaders")

    # feature shader folders
    foreach(_fpath IN LISTS FEATURE_PATHS)
        if(EXISTS "${_fpath}/Shaders")
            file(
                GLOB_RECURSE _feat_shaders
                LIST_DIRECTORIES FALSE
                CONFIGURE_DEPENDS
                "${_fpath}/Shaders/*"
            )
            list(FILTER _feat_shaders EXCLUDE REGEX "/Tests/")
            list(APPEND _shader_copy_inputs ${_feat_shaders})
            append_copy_if_different(_shader_copy_cmds _feat_shaders "${_fpath}/Shaders" "${AIO_DIR}/Shaders")
        endif()
    endforeach()

    add_custom_command(
        OUTPUT copy_shaders.stamp
        COMMAND
            ${CMAKE_COMMAND} -E make_directory "${AIO_DIR}/Shaders"
            ${_shader_copy_cmds}
        COMMAND ${CMAKE_COMMAND} -E touch copy_shaders.stamp
        DEPENDS
            ${_shader_copy_inputs}
            ${CMAKE_SOURCE_DIR}/cmake/CleanupStaleEntries.cmake
            ${CMAKE_CURRENT_BINARY_DIR}/prepare_aio.stamp
        COMMENT "Copying changed shaders into AIO/Shaders"
    )

    # Standalone target for preparing shaders for CI validation
    # This allows shader validation to run without waiting for the full build
    add_custom_target(
        prepare_shaders
        DEPENDS copy_shaders.stamp
        COMMENT "Preparing shaders for validation"
    )
endif()

# Automatic deployment to CommunityShaders output directory.
if(AUTO_PLUGIN_DEPLOYMENT)
    # Detect git HEAD changes (branch switch or new commit) and invalidate stale
    # deploy state. Shipping builds always reconfigure (dev wrappers may skip),
    # so this runs on every shipping build invocation. When HEAD changes we:
    #   1. Clear the AIO directory so PREPARE_AIO re-copies everything with
    #      fresh timestamps (catches content-identical files cmake's
    #      copy_if_different would otherwise skip).
    #   2. Delete deploy stamps so CMake re-runs the robocopy commands.
    # Per-build incremental relies on robocopy's default name+size+timestamp
    # detection to copy any file whose size or mtime differs from dest.
    execute_process(
        COMMAND git rev-parse --short HEAD
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
        OUTPUT_VARIABLE _git_head
        ERROR_QUIET
        OUTPUT_STRIP_TRAILING_WHITESPACE
    )
    if(_git_head)
        set(_git_head_stamp "${CMAKE_BINARY_DIR}/git-head.stamp")
        set(_prev_git_head "")
        if(EXISTS "${_git_head_stamp}")
            file(READ "${_git_head_stamp}" _prev_git_head)
            string(STRIP "${_prev_git_head}" _prev_git_head)
        endif()
        if(NOT "${_git_head}" STREQUAL "${_prev_git_head}")
            message(
                STATUS
                "Git HEAD changed (${_prev_git_head} -> ${_git_head}): clearing AIO shaders and deploy stamps for full redeploy"
            )
            # Delete the entire AIO directory so PREPARE_AIO re-copies everything
            # with fresh timestamps (the deployed shaders come from their sources
            # with theirs, so this recompiles nothing: see _direct_shader_cmds). Without this, copy_if_different skips
            # content-identical files (shaders, textures, configs, etc.) and
            # leaves them with old timestamps that previously-deployed files
            # (e.g. from a manual package install) can beat on timestamp delta.
            # The DLL is always rebuilt fresh by the C++ compile step so it
            # doesn't need special handling.
            file(REMOVE_RECURSE "${AIO_DIR}")
            # Also clear the PREPARE_AIO / COPY_SHADERS stamps so cmake --build
            # actually re-runs those targets.
            file(
                GLOB _build_stamps
                "${CMAKE_BINARY_DIR}/*_deploy.stamp"
                "${CMAKE_BINARY_DIR}/*_shaders_full.stamp"
                "${CMAKE_BINARY_DIR}/*_shaders_only.stamp"
                "${CMAKE_BINARY_DIR}/prepare_aio.stamp"
                "${CMAKE_BINARY_DIR}/copy_shaders.stamp"
            )
            foreach(_stamp IN LISTS _build_stamps)
                file(REMOVE "${_stamp}")
            endforeach()
        endif()
        file(WRITE "${_git_head_stamp}" "${_git_head}")
    endif()

    set(DEPLOY_TARGET_HASHES)
    if(WIN32)
        foreach(DEPLOY_TARGET ${CS_DEPLOY_DIRS})
            message("Deploying AIO to ${DEPLOY_TARGET} (incremental)")

            # Ensure destination root exists
            add_custom_command(
                TARGET ${PROJECT_NAME}
                POST_BUILD
                COMMAND ${CMAKE_COMMAND} -E make_directory "${DEPLOY_TARGET}"
            )

            string(MD5 DEPLOY_TARGET_HASH ${DEPLOY_TARGET})

            # Incremental copy (non-shaders) - produce a stamp so the COPY_SHADERS
            # target can depend on both shader and non-shader deploy steps.
            add_custom_command(
                OUTPUT ${DEPLOY_TARGET_HASH}_deploy.stamp
                COMMAND ${CMAKE_COMMAND} -E make_directory "${DEPLOY_TARGET}"
                # No /XO: a previous manual or external deploy can leave dest
                # files with mtime > source. /XO then skips them even when the
                # source file changed (different size and/or content), so build
                # output silently diverges from what runs in-game. Without /XO,
                # robocopy's default name+size+timestamp delta catches both
                # newer-source and size-mismatch cases. The git-HEAD-change
                # block above handles bulk-redeploy when checking out a new
                # branch; this command handles the per-build incremental.
                COMMAND
                    ${ROBOCOPY_WRAPPER} "${AIO_DIR}" "${DEPLOY_TARGET}" "/E"
                    "/XD" "${AIO_DIR}/Shaders" "/COPY:DAT" "/R:1" "/W:1" "/NFL"
                    "/NDL" "/NJH" "/NJS"
                COMMAND
                    ${CMAKE_COMMAND} -E touch ${DEPLOY_TARGET_HASH}_deploy.stamp
                DEPENDS ${CMAKE_CURRENT_BINARY_DIR}/prepare_aio.stamp
                COMMENT
                    "Incremental deploy (excluding Shaders) to ${DEPLOY_TARGET} (robocopy-wrapper)"
            )

            # The plugin DLL/PDB go to the target on every link, as a POST_BUILD step of the plugin itself:
            # a stamp rule in DEPLOY_ALL left the deployed DLL stale whenever the plugin was built on its own
            # (--target CommunityShaders) or DEPLOY_ALL's copy of the rule judged itself up to date. The copy
            # fails the build if the game holds the DLL, instead of leaving an old one in place silently.
            add_custom_command(
                TARGET ${PROJECT_NAME}
                POST_BUILD
                COMMAND
                    ${CMAKE_COMMAND} -E make_directory
                    "${DEPLOY_TARGET}/SKSE/Plugins"
                COMMAND
                    ${CMAKE_COMMAND} -E copy_if_different
                    $<TARGET_FILE:${PROJECT_NAME}>
                    "${DEPLOY_TARGET}/SKSE/Plugins/$<TARGET_FILE_NAME:${PROJECT_NAME}>"
                COMMAND
                    ${CMAKE_COMMAND} -E copy_if_different
                    $<TARGET_PDB_FILE:${PROJECT_NAME}>
                    "${DEPLOY_TARGET}/SKSE/Plugins/$<TARGET_PDB_FILE_NAME:${PROJECT_NAME}>"
                COMMAND
                    ${CMAKE_COMMAND} -E copy_if_different
                    $<TARGET_FILE:CommunityShadersCrashDump>
                    "${DEPLOY_TARGET}/SKSE/Plugins/$<TARGET_FILE_NAME:CommunityShadersCrashDump>"
                COMMENT "Copy plugin DLL/PDB and the crash dump helper to ${DEPLOY_TARGET}/SKSE/Plugins"
                VERBATIM
            )

            # The shaders straight from their sources, for every shader deploy (DEPLOY_SHADERS, the shader-only and full ones
            # below): the same tree as AIO/Shaders (package/Shaders, then every feature's Shaders, less Tests), with the
            # sources' timestamps. The AIO staging restamps its copies (a git HEAD change recreates it), and the shader cache
            # takes a source newer than its entry as changed: a deploy from it would recompile every shader.
            set(_direct_shader_cmds)
            foreach(_shader_source IN ITEMS "${CMAKE_SOURCE_DIR}/package/Shaders" ${FEATURE_PATHS})
                if(NOT _shader_source MATCHES "/Shaders$")
                    set(_shader_source "${_shader_source}/Shaders")
                endif()
                if(EXISTS "${_shader_source}")
                    list(
                        APPEND _direct_shader_cmds
                        COMMAND
                            ${ROBOCOPY_WRAPPER} "${_shader_source}"
                            "${DEPLOY_TARGET}/Shaders" "/E" "/XD" "Tests"
                            "/COPY:DAT" "/R:1" "/W:1" "/NFL" "/NDL" "/NJH" "/NJS"
                    )
                endif()
            endforeach()

            # Incremental shader-only copy for fast dev iteration
            # Depends ONLY on copy_shaders.stamp (no DLL, no PREPARE_AIO)
            add_custom_command(
                OUTPUT ${DEPLOY_TARGET_HASH}_shaders_only.stamp
                COMMAND
                    ${CMAKE_COMMAND} -E make_directory
                    "${DEPLOY_TARGET}/Shaders"
                # See /XO rationale above on the main deploy block.
                ${_direct_shader_cmds}
                COMMAND
                    ${CMAKE_COMMAND} -E touch
                    ${DEPLOY_TARGET_HASH}_shaders_only.stamp
                DEPENDS copy_shaders.stamp
                COMMENT "Fast shader-only deploy to ${DEPLOY_TARGET}/Shaders"
            )

            list(
                APPEND SHADER_ONLY_HASHES
                ${DEPLOY_TARGET_HASH}_shaders_only.stamp
            )

            # Full shader copy for packaging (includes PREPARE_AIO dependency)
            # This ensures DLL is built and all AIO files are ready
            add_custom_command(
                OUTPUT ${DEPLOY_TARGET_HASH}_shaders_full.stamp
                COMMAND
                    ${CMAKE_COMMAND} -E make_directory
                    "${DEPLOY_TARGET}/Shaders"
                # See /XO rationale above on the main deploy block.
                ${_direct_shader_cmds}
                COMMAND
                    ${CMAKE_COMMAND} -E touch
                    ${DEPLOY_TARGET_HASH}_shaders_full.stamp
                DEPENDS
                    copy_shaders.stamp
                    ${CMAKE_CURRENT_BINARY_DIR}/prepare_aio.stamp
                COMMENT
                    "Full shader deploy to ${DEPLOY_TARGET}/Shaders (with PREPARE_AIO)"
            )

            add_custom_command(
                OUTPUT ${DEPLOY_TARGET_HASH}_shaders_direct.stamp
                COMMAND
                    ${CMAKE_COMMAND} -E make_directory
                    "${DEPLOY_TARGET}/Shaders"
                ${_direct_shader_cmds}
                COMMAND
                    ${CMAKE_COMMAND} -E touch
                    ${DEPLOY_TARGET_HASH}_shaders_direct.stamp
                DEPENDS ${HLSL_FILES}
                COMMENT "Shader deploy from the sources to ${DEPLOY_TARGET}/Shaders"
            )
            list(
                APPEND SHADER_DIRECT_HASHES
                ${DEPLOY_TARGET_HASH}_shaders_direct.stamp
            )

            list(APPEND DEPLOY_TARGET_HASHES ${DEPLOY_TARGET_HASH}_deploy.stamp)
            list(
                APPEND DEPLOY_TARGET_HASHES
                ${DEPLOY_TARGET_HASH}_shaders_full.stamp
            )
        endforeach()

        # The plugin's build deploys the changed shaders too, so building the plugin alone (--target CommunityShaders) leaves
        # the deploy targets' DLL and shaders matching. Every other writer of the deployed Shaders runs after the plugin (their
        # rules reach prepare_aio.stamp, whose PREPARE_AIO is ordered after it), so none copies beside this one.
        add_custom_target(
            DEPLOY_SHADERS
            DEPENDS ${SHADER_DIRECT_HASHES}
            COMMENT "Shader deploy from the sources (part of the plugin's build)"
        )
        add_dependencies(${PROJECT_NAME} DEPLOY_SHADERS)
    else()
        # AUTO_PLUGIN_DEPLOYMENT is enabled but the host is not Windows. Do
        # not attempt to deploy to local Skyrim directories on non-Windows
        # systems; instead provide a minimal COPY_SHADERS target so CI jobs
        # that only prepare shaders still work.
        message(
            WARNING
            "AUTO_PLUGIN_DEPLOYMENT is enabled but not supported on this platform; skipping deployment to CommunityShadersOutputDir"
        )
    endif()

    # Lightweight target for fast shader dev iteration
    # Deploys ONLY shaders to game directory (no DLL build)
    add_custom_target(
        COPY_SHADERS
        DEPENDS ${SHADER_ONLY_HASHES}
        COMMENT "Fast shader-only deploy to game directory (no DLL)"
    )

    # Full deployment target for packaging/CI
    # Builds DLL, prepares AIO, deploys everything
    add_custom_target(
        DEPLOY_ALL
        ALL
        DEPENDS copy_shaders.stamp ${DEPLOY_TARGET_HASHES}
        COMMENT "Full deployment: DLL + shaders + all files to game directory"
    )
    # The Visual Studio generator gives every target whose rules depend on prepare_aio.stamp its own copy of the
    # PREPARE_AIO rule; built in parallel, the two copies wrote the same AIO files at once ("Permission denied").
    # Ordering DEPLOY_ALL after PREPARE_AIO leaves its copy of the rule up to date.
    add_dependencies(DEPLOY_ALL PREPARE_AIO)
endif()

if(AUTO_PLUGIN_DEPLOYMENT AND NOT CS_DEPLOY_DIRS)
    message(
        WARNING
        "When using AUTO_PLUGIN_DEPLOYMENT option, you need to set environment variable 'CommunityShadersOutputDir'"
    )
endif()

find_program(
    SEVENZ_EXECUTABLE
    NAMES 7z 7za
    PATHS "C:/Program Files/7-Zip" "C:/Program Files (x86)/7-Zip"
    DOC "7-Zip archiver for compressed packages"
)
# The Vulkan AIO carries DXVK and Streamline: maximum compression keeps it within the upload limits.
set(SEVENZ_AIO_ARGS a -t7z -mx=9 -m0=lzma2 -md=128m -mfb=273 -ms=on -mmt=on -bd -y)

# Zip base CommunityShaders and all addons as their own zip in dist folder
if(ZIP_TO_DIST)
    set(ZIP_DIR "${CMAKE_CURRENT_BINARY_DIR}/zip")
    message("Copying base CommunityShader into ${ZIP_DIR}.")
    add_custom_command(
        TARGET ${PROJECT_NAME}
        POST_BUILD
        COMMAND
            ${CMAKE_COMMAND} -E remove_directory "${ZIP_DIR}"
            ${CMAKE_SOURCE_DIR}/dist
        COMMAND
            ${CMAKE_COMMAND} -E make_directory "${ZIP_DIR}/SKSE/Plugins"
            ${CMAKE_SOURCE_DIR}/dist
        COMMAND
            ${CMAKE_COMMAND} -E copy_directory ${CMAKE_SOURCE_DIR}/package
            "${ZIP_DIR}"
        COMMAND
            ${CMAKE_COMMAND} -E copy ${ROOT_LICENSE_FILES}
            "${ZIP_DIR}/${LICENSES_DESTINATION}/"
        COMMAND
            ${CMAKE_COMMAND} -E make_directory
            "${ZIP_DIR}/${CS_ICON_FONT_DST_REL}"
        COMMAND
            ${CMAKE_COMMAND} -E copy ${CS_ICON_FONT_FILES}
            "${ZIP_DIR}/${CS_ICON_FONT_DST_REL}/"
        COMMAND
            ${CMAKE_COMMAND} -E copy $<TARGET_FILE:${PROJECT_NAME}>
            "${ZIP_DIR}/SKSE/Plugins/"
        COMMAND
            ${CMAKE_COMMAND} -E copy $<TARGET_PDB_FILE:${PROJECT_NAME}>
            "${ZIP_DIR}/SKSE/Plugins/"
    )
    foreach(FEATURE_PATH ${FEATURE_PATHS})
        if(EXISTS "${FEATURE_PATH}/CORE")
            add_custom_command(
                TARGET ${PROJECT_NAME}
                POST_BUILD
                COMMAND
                    ${CMAKE_COMMAND} -E copy_directory ${FEATURE_PATH}
                    "${ZIP_DIR}"
            )
        endif()
    endforeach()
    add_custom_command(
        TARGET ${PROJECT_NAME}
        POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E remove "${ZIP_DIR}/CORE"
        COMMAND ${CMAKE_COMMAND} -E remove_directory "${ZIP_DIR}/Shaders/Tests"
    )

    set(TARGET_ZIP "${PROJECT_NAME}-${UTC_NOW}.zip")
    message("Zipping ${ZIP_DIR} to ${CMAKE_SOURCE_DIR}/dist/${TARGET_ZIP}")
    add_custom_command(
        TARGET ${PROJECT_NAME}
        POST_BUILD
        COMMAND
            ${CMAKE_COMMAND} -E tar cf ${CMAKE_SOURCE_DIR}/dist/${TARGET_ZIP}
            --format=zip -- .
        WORKING_DIRECTORY ${ZIP_DIR}
    )

    foreach(FEATURE_PATH ${FEATURE_PATHS})
        if(EXISTS "${FEATURE_PATH}/CORE")
            continue()
        endif()
        get_filename_component(FEATURE ${FEATURE_PATH} NAME)
        message(
            "Zipping ${FEATURE_PATH} to ${CMAKE_SOURCE_DIR}/dist/${FEATURE}-${UTC_NOW}.zip"
        )
        add_custom_command(
            TARGET ${PROJECT_NAME}
            POST_BUILD
            COMMAND
                ${CMAKE_COMMAND} -E tar cf
                ${CMAKE_SOURCE_DIR}/dist/${FEATURE}-${UTC_NOW}.zip --format=zip
                -- .
            WORKING_DIRECTORY ${FEATURE_PATH}
        )
    endforeach()
endif()

# Create an AIO archive for easier testing
if(AIO_ZIP_TO_DIST)
    if(NOT SEVENZ_EXECUTABLE)
        message(FATAL_ERROR "7-Zip is required for the maximum-compression AIO package")
    endif()

    if(NOT ZIP_TO_DIST)
        add_custom_command(
            TARGET ${PROJECT_NAME}
            POST_BUILD
            COMMAND
                ${CMAKE_COMMAND} -E remove_directory ${CMAKE_SOURCE_DIR}/dist
            COMMAND ${CMAKE_COMMAND} -E make_directory ${CMAKE_SOURCE_DIR}/dist
        )
    endif()

    # Use a stamp-producing custom command so the archive is rebuilt only when
    # its inputs change. The timestamped archive name itself is not a stable
    # output that CMake can track across configure runs.
    # Solid LZMA2 keeps the Vulkan AIO below the distribution size limit.
    set(TARGET_AIO_ZIP "${PROJECT_NAME}_AIO-${UTC_NOW}.7z")
    set(AIO_ARCHIVE "${CMAKE_SOURCE_DIR}/dist/${TARGET_AIO_ZIP}")
    set(AIO_ZIP_STAMP "${CMAKE_CURRENT_BINARY_DIR}/aio_package_7z.stamp")

    message("Compressing ${AIO_DIR} to ${AIO_ARCHIVE}")

    if(SEVENZ_EXECUTABLE)
        add_custom_command(
            OUTPUT ${AIO_ZIP_STAMP}
            COMMAND
                ${CMAKE_COMMAND} -E make_directory "${CMAKE_SOURCE_DIR}/dist"
            COMMAND ${CMAKE_COMMAND} -E rm -f "${AIO_ARCHIVE}"
            COMMAND "${SEVENZ_EXECUTABLE}" ${SEVENZ_AIO_ARGS} "${AIO_ARCHIVE}" *
            COMMAND ${CMAKE_COMMAND} -E touch ${AIO_ZIP_STAMP}
            WORKING_DIRECTORY ${AIO_DIR}
            DEPENDS PREPARE_AIO ${CMAKE_CURRENT_BINARY_DIR}/copy_shaders.stamp
            COMMENT "Creating AIO archive ${AIO_ARCHIVE}"
        )
    else()
        message(WARNING "7z not found; AIO archive will use uncompressed zip")
        add_custom_command(
            OUTPUT ${AIO_ZIP_STAMP}
            COMMAND
                ${CMAKE_COMMAND} -E make_directory "${CMAKE_SOURCE_DIR}/dist"
            COMMAND ${CMAKE_COMMAND} -E tar cf ${AIO_ARCHIVE} --format=zip -- .
            COMMAND ${CMAKE_COMMAND} -E touch ${AIO_ZIP_STAMP}
            WORKING_DIRECTORY ${AIO_DIR}
            DEPENDS PREPARE_AIO ${CMAKE_CURRENT_BINARY_DIR}/copy_shaders.stamp
            COMMENT "Creating AIO archive ${AIO_ARCHIVE}"
        )
    endif()

    add_custom_target(AIO_ZIP_PACKAGE ALL DEPENDS ${AIO_ZIP_STAMP})
endif()

# #######################################################################################################################
# # Manual packaging targets (Package-XXX)
# #######################################################################################################################

set(DIST_PATH "${CMAKE_SOURCE_DIR}/dist")
file(MAKE_DIRECTORY "${CMAKE_SOURCE_DIR}/dist")

set(CORE_PACKAGE "${DIST_PATH}/${PROJECT_NAME}-${UTC_NOW}.zip")

# CORE_SOURCES = all content copied to the AIO directory + the SKSE plugin dll.
# No CONFIGURE_DEPENDS: packaging runs from a fresh CI configure, and omitting
# it keeps these globs out of the VS generator's per-build VerifyGlobs walk.
file(GLOB_RECURSE CORE_SOURCES "${CMAKE_SOURCE_DIR}/package/*")
# Add SKSE plugin dll as dependency (use target-file generator expression so CMake
# knows the actual output path of the target at build time)
list(APPEND CORE_SOURCES "$<TARGET_FILE:${PROJECT_NAME}>" ${CS_ICON_FONT_FILES})

set(CORE_FEATURE_PATHS "${CMAKE_SOURCE_DIR}/package/")

foreach(FEATURE_PATH ${FEATURE_PATHS})
    if(EXISTS "${FEATURE_PATH}/CORE")
        list(APPEND CORE_FEATURE_PATHS "${FEATURE_PATH}/")
        file(GLOB_RECURSE FEATURE_SOURCES "${FEATURE_PATH}/*")
        list(APPEND CORE_SOURCES ${FEATURE_SOURCES})
    endif()
endforeach()

# Core package
set(FEATURE_PATH "${CMAKE_BINARY_DIR}/Core")
file(MAKE_DIRECTORY ${FEATURE_PATH})
add_custom_command(
    OUTPUT ${CORE_PACKAGE}
    DEPENDS ${PROJECT_NAME} ${CORE_SOURCES}
    COMMAND
        ${CMAKE_COMMAND} --install ${CMAKE_BINARY_DIR} --config $<CONFIG>
        --prefix ${FEATURE_PATH} --component SKSE
    COMMAND
        ${CMAKE_COMMAND} -E copy_directory ${CORE_FEATURE_PATHS} ${FEATURE_PATH}
    COMMAND
        ${CMAKE_COMMAND} -E make_directory
        "${FEATURE_PATH}/${CS_ICON_FONT_DST_REL}"
    COMMAND
        ${CMAKE_COMMAND} -E copy ${CS_ICON_FONT_FILES}
        "${FEATURE_PATH}/${CS_ICON_FONT_DST_REL}/"
    COMMAND ${CMAKE_COMMAND} -E rm -f -- ${FEATURE_PATH}/Core
    COMMAND ${CMAKE_COMMAND} -E remove_directory "${FEATURE_PATH}/Shaders/Tests"
    COMMAND ${CMAKE_COMMAND} -E tar cfv ${CORE_PACKAGE} --format=zip -- .
    WORKING_DIRECTORY ${FEATURE_PATH}
    COMMENT "Creating Core zip package"
)
add_custom_target("Package-Core" DEPENDS ${CORE_PACKAGE})

# Feature packages
foreach(FEATURE_PATH ${FEATURE_PATHS})
    if(EXISTS "${FEATURE_PATH}/CORE")
        continue()
    endif()

    list(APPEND CORE_FEATURE_PATHS "${FEATURE_PATH}/")
    file(GLOB_RECURSE FEATURE_SOURCES "${FEATURE_PATH}/*")
    list(APPEND CORE_SOURCES ${FEATURE_SOURCES})

    get_filename_component(FEATURE ${FEATURE_PATH} NAME)
    set(FEATURE_PACKAGE "${DIST_PATH}/${FEATURE}-${UTC_NOW}.zip")

    add_custom_command(
        OUTPUT ${FEATURE_PACKAGE}
        COMMAND ${CMAKE_COMMAND} -E tar cfv ${FEATURE_PACKAGE} --format=zip -- .
        WORKING_DIRECTORY "${FEATURE_PATH}"
        DEPENDS ${FEATURE_SOURCES}
        COMMENT "Creating ${FEATURE} zip package"
    )

    string(REPLACE " " "" FEATURE ${FEATURE})
    string(REPLACE "-" "" FEATURE ${FEATURE})
    add_custom_target("Package-${FEATURE}" DEPENDS ${FEATURE_PACKAGE})
endforeach()

# AIO Folder target
# When the incremental AIO system (PREPARE_AIO) is active, reuse it instead
# of running a full cmake --install (which does REMOVE_RECURSE + full copy).
if(TARGET PREPARE_AIO)
    add_custom_target(
        "AIO"
        DEPENDS ${CMAKE_CURRENT_BINARY_DIR}/prepare_aio.stamp copy_shaders.stamp
    )
    add_dependencies("AIO" PREPARE_AIO)
else()
    add_custom_command(
        OUTPUT ${AIO_DIR}/SKSE/Plugins/${PROJECT_NAME}.dll
        DEPENDS ${PROJECT_NAME} ${CORE_SOURCES} ${_AIO_RUNTIME_INPUTS}
        COMMAND
            ${CMAKE_COMMAND} --install ${CMAKE_BINARY_DIR} --config $<CONFIG>
            --prefix ${AIO_DIR}
        COMMENT "Installing to AIO folder"
    )
    add_custom_target("AIO" DEPENDS ${AIO_DIR}/SKSE/Plugins/${PROJECT_NAME}.dll)
endif()

# Manual AIO package target
if(SEVENZ_EXECUTABLE)
    set(AIO_PACKAGE "${DIST_PATH}/${PROJECT_NAME}_AIO-${UTC_NOW}.7z")
else()
    set(AIO_PACKAGE "${DIST_PATH}/${PROJECT_NAME}_AIO-${UTC_NOW}.zip")
endif()
if(TARGET PREPARE_AIO)
    if(SEVENZ_EXECUTABLE)
        add_custom_command(
            OUTPUT ${AIO_PACKAGE}
            COMMAND ${CMAKE_COMMAND} -E make_directory "${DIST_PATH}"
            COMMAND ${CMAKE_COMMAND} -E rm -f "${AIO_PACKAGE}"
            COMMAND "${SEVENZ_EXECUTABLE}" ${SEVENZ_AIO_ARGS} "${AIO_PACKAGE}" *
            WORKING_DIRECTORY ${AIO_DIR}
            DEPENDS
                ${CMAKE_CURRENT_BINARY_DIR}/prepare_aio.stamp
                copy_shaders.stamp
                ${PROJECT_NAME}
            COMMENT "Creating maximum-compression AIO package (from prepared AIO dir)"
        )
    else()
        add_custom_command(
            OUTPUT ${AIO_PACKAGE}
            COMMAND ${CMAKE_COMMAND} -E make_directory "${DIST_PATH}"
            COMMAND ${CMAKE_COMMAND} -E tar cfv ${AIO_PACKAGE} --format=zip -- .
            WORKING_DIRECTORY ${AIO_DIR}
            DEPENDS
                ${CMAKE_CURRENT_BINARY_DIR}/prepare_aio.stamp
                copy_shaders.stamp
                ${PROJECT_NAME}
            COMMENT "Creating fallback AIO zip package (from prepared AIO dir)"
        )
    endif()
else()
    # AIO_PACKAGE is named .7z whenever 7-Zip exists, so this branch must honour
    # SEVENZ_EXECUTABLE too or it emits a deflate zip wearing a .7z extension.
    if(SEVENZ_EXECUTABLE)
        set(AIO_ARCHIVE_COMMAND
            "${SEVENZ_EXECUTABLE}"
            ${SEVENZ_AIO_ARGS}
            "${AIO_PACKAGE}"
            *
        )
    else()
        set(AIO_ARCHIVE_COMMAND
            ${CMAKE_COMMAND}
            -E
            tar
            cfv
            ${AIO_PACKAGE}
            --format=zip
            --
            .
        )
    endif()
    add_custom_command(
        OUTPUT ${AIO_PACKAGE}
        DEPENDS ${PROJECT_NAME} ${CORE_SOURCES} ${_AIO_RUNTIME_INPUTS}
        COMMAND ${CMAKE_COMMAND} -E make_directory ${AIO_DIR}
        COMMAND
            ${CMAKE_COMMAND} --install ${CMAKE_BINARY_DIR} --config $<CONFIG>
            --prefix ${AIO_DIR}
        COMMAND ${CMAKE_COMMAND} -E make_directory "${DIST_PATH}"
        COMMAND ${CMAKE_COMMAND} -E rm -f "${AIO_PACKAGE}"
        COMMAND ${CMAKE_COMMAND} -E chdir ${AIO_DIR} ${AIO_ARCHIVE_COMMAND}
        COMMENT "Creating AIO archive (full install)"
        VERBATIM
    )
endif()
add_custom_target("Package-AIO-Manual" DEPENDS ${AIO_PACKAGE})

message("*************************************************************")
message("Community Shaders configuration complete")
message(
    "To prepare a package of AIO (.7z when 7-Zip is found), Core, or Features"
)
message("  Build cmake targets:")
message("    - Package-Core: Core package")
message("    - Package-AIO-Manual: AIO package (manual)")
message("    - Package-<Feature>: Individual feature packages")
message("  Or use cmake --install for custom deployment:")
message("    cmake --install ./build/ALL --prefix <TARGET_DIR>")
message("Try switching to build preset 'Dev' for faster iteration time")
message("*************************************************************")
