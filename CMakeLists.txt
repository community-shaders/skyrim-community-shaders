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
    VERSION 2.2.0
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
    "Shipping defaults: no SPIR-V debug info. The Release preset sets this, turns off DevBench and NvPerf."
    OFF
)
option(
    CS_STOP_ON_MISMATCH
    "Stop the game when a frame does not match its declaration (a tap error, a sealed write, a wrong recipe), so a developer sees it at once. Without it the frame's work is left out, logged, and named in the menu. The Dev-Fast preset turns it on, also for optimized builds made from it. Debug builds always have it. Never for users' builds: ALL, PR and Release ship."
    OFF
)
option(
    CS_DCLF_DIAGNOSTICS
    "Build DCLF's compatibility monitor. OFF compiles it out. The Release preset turns it off."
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
    "Build ORG's GPU memory ledger and BasicRHI's memory tap (ORG_GPU_LEDGER at run time), which find memory reused or freed while the GPU still uses it. OFF compiles both out. Dev-Fast and debug builds turn it on; every build that ships leaves it off."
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
    set(CS_DEPLOY_DIRS
        "$ENV{CommunityShadersOutputDir}"
        CACHE STRING
        "Deploy targets (from env:CommunityShadersOutputDir)"
        FORCE
    )
else()
    set(CS_DEPLOY_DIRS
        ""
        CACHE STRING
        "Deploy targets (from env:CommunityShadersOutputDir)"
    )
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
option(
    TRACY_SUPPORT
    "Build the Tracy profiler in, on demand. OFF compiles it out of the plugin and its libraries."
    OFF
)
option(
    NVPERF_SUPPORT
    "Enable the Nsight Perf range profiler in Developer Tools (requires NVPERF_SDK_ROOT)"
    OFF
)
set(NVPERF_SDK_ROOT
    ""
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
# outside the game (src/CrashDump.cpp). Shipped beside the DLL in SKSE/Plugins.
add_executable(
    CommunityShadersCrashDump
    ${CMAKE_SOURCE_DIR}/tools/crash-dump-helper/main.cpp
)
target_compile_features(CommunityShadersCrashDump PRIVATE cxx_std_23)
target_link_libraries(CommunityShadersCrashDump PRIVATE dbghelp)
# A new helper links the plugin again: the steps after that link copy both to the AIO folder and the deploy targets, and
# the archive depends on the plugin.
set_property(
    TARGET ${PROJECT_NAME}
    APPEND
    PROPERTY LINK_DEPENDS "$<TARGET_FILE:CommunityShadersCrashDump>"
)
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
# The render graph and BasicTelemetry always link Tracy, and its target gives TRACY_ENABLE to everything that links it.
# Without that define Tracy's macros do nothing, so no code calls the client and the linker drops it.
if(NOT TRACY_SUPPORT)
    get_target_property(
        _tracy_defines
        Tracy::TracyClient
        INTERFACE_COMPILE_DEFINITIONS
    )
    list(REMOVE_ITEM _tracy_defines TRACY_ENABLE)
    if(_tracy_defines MATCHES "TRACY_ENABLE")
        message(
            FATAL_ERROR
            "TRACY_SUPPORT is OFF, but TRACY_ENABLE can't be taken out of Tracy's defines: ${_tracy_defines}"
        )
    endif()
    set_target_properties(
        Tracy::TracyClient
        PROPERTIES INTERFACE_COMPILE_DEFINITIONS "${_tracy_defines}"
    )
endif()

if(DEVBENCH_BRIDGE)
    find_package(devbench-api CONFIG REQUIRED)
endif()
find_path(DETOURS_INCLUDE_DIRS "detours/detours.h")
find_library(DETOURS_LIBRARY detours REQUIRED)

# Vulkan headers must match across the upscaler and plugin overlay (DXVK) interop boundary.
find_package(Vulkan REQUIRED)

# The Nsight Aftermath SDK. Searched in order: -DAFTERMATH_SDK_DIR, the
# NSIGHT_AFTERMATH_SDK environment variable, then a vendored extern/aftermath.
if(AFTERMATH)
    set(AFTERMATH_SDK_DIR
        ""
        CACHE PATH
        "Root of the Nsight Aftermath SDK (the directory holding include/ and lib/)."
    )
    set(_AFTERMATH_CANDIDATES
        "${AFTERMATH_SDK_DIR}"
        "$ENV{NSIGHT_AFTERMATH_SDK}"
        "${CMAKE_SOURCE_DIR}/extern/aftermath"
    )
    set(_AFTERMATH_ROOT "")
    foreach(_candidate IN LISTS _AFTERMATH_CANDIDATES)
        if(_candidate AND EXISTS "${_candidate}/include/GFSDK_Aftermath.h")
            file(TO_CMAKE_PATH "${_candidate}" _AFTERMATH_ROOT)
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
    set(AFTERMATH_RUNTIME_DLL
        "${_AFTERMATH_ROOT}/lib/x64/GFSDK_Aftermath_Lib.x64.dll"
    )
    foreach(_required IN ITEMS "${_AFTERMATH_LIB}" "${AFTERMATH_RUNTIME_DLL}")
        if(NOT EXISTS "${_required}")
            message(
                FATAL_ERROR
                "Nsight Aftermath SDK at ${_AFTERMATH_ROOT} is missing ${_required}"
            )
        endif()
    endforeach()

    message(STATUS "Nsight Aftermath: ${_AFTERMATH_ROOT}")
    target_include_directories(
        ${PROJECT_NAME}
        PRIVATE "${_AFTERMATH_ROOT}/include"
    )
    target_link_libraries(${PROJECT_NAME} PRIVATE "${_AFTERMATH_LIB}" delayimp)
    target_compile_definitions(${PROJECT_NAME} PRIVATE CS_ENABLE_AFTERMATH)

    # The runtime ships in CommunityShaders/bin, which is not on the DLL search path. Aftermath::Enable() loads it by full
    # path first and touches no imported symbol if that fails.
    target_link_options(
        ${PROJECT_NAME}
        PRIVATE "/DELAYLOAD:GFSDK_Aftermath_Lib.x64.dll"
    )
endif()

# Streamline is linked as headers and loaded through its interposer at runtime.
add_subdirectory(${CMAKE_SOURCE_DIR}/cmake/Streamline)

target_compile_definitions(
    ${PROJECT_NAME}
    PRIVATE "$<$<BOOL:${CS_RELEASE_PROFILE}>:CS_RELEASE_PROFILE>"
    PRIVATE "$<$<NOT:$<BOOL:${CS_DCLF_DIAGNOSTICS}>>:CS_NO_DCLF_DIAGNOSTICS>"
    # Dev-Fast and Debug builds may compile shader stages with debug info (RenderGraph::ShaderDebugInfo). Release builds never do.
    PRIVATE
        "$<$<OR:$<BOOL:${SC_DEVFAST_OPTS}>,$<CONFIG:Debug>>:CS_SHADER_DEBUG_BUILD>"
    PRIVATE
        "$<$<OR:$<BOOL:${CS_STOP_ON_MISMATCH}>,$<CONFIG:Debug>>:CS_STOP_ON_MISMATCH>"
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

# Nsight Perf. The SDK is a login-gated NVIDIA download, so it is never fetched. nvperf_grfx_host.dll is delay-loaded and
# installed in CommunityShaders/bin; NvPerf loads it by path before the first call, so the plugin still loads without it.
set(CS_NVPERF_DLL)
if(NVPERF_SUPPORT)
    find_path(
        NVPERF_INCLUDE_DIR
        nvperf_host.h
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
            "need include/nvperf_host.h (${NVPERF_INCLUDE_DIR}), "
            "nvperf_grfx_host.lib (${NVPERF_LIBRARY}) and bin/x64/nvperf_grfx_host.dll (${NVPERF_DLL})"
        )
    endif()
    # The SDK as a target: the plugin links it, and OpenRenderGraph picks it up by name.
    add_library(NVPerf::Host UNKNOWN IMPORTED GLOBAL)
    set_target_properties(
        NVPerf::Host
        PROPERTIES
            IMPORTED_LOCATION "${NVPERF_LIBRARY}"
            INTERFACE_INCLUDE_DIRECTORIES "${NVPERF_INCLUDE_DIR}"
    )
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
    set(ORG_ENABLE_NVPERF ON CACHE BOOL "" FORCE)
    set(ORG_NVPERF_ROOT "${NVPERF_SDK_ROOT}" CACHE PATH "" FORCE)
else()
    set(ORG_ENABLE_NVPERF OFF CACHE BOOL "" FORCE)
endif()

# OpenRenderGraph on CS's own Vulkan or D3D12 device. Every build has it.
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
    # Brackets in comments and values affect CMake list splitting. Read
    # each physical line once for both the version and the release flags.
    set(_STAGE_ALPHA "")
    set(_STAGE_BETA "")
    set(_STAGE_UNRELEASED "")
    set(_IN_INFO FALSE)
    set(_VERSION_MATCH FALSE)
    if(CONFIG_VALUE)
        string(ASCII 239 187 191 _UTF8_BOM)
        string(REGEX REPLACE "^${_UTF8_BOM}" "" _INI_TEXT "${CONFIG_VALUE}\n")
        while(NOT _INI_TEXT STREQUAL "")
            string(FIND "${_INI_TEXT}" "\n" _LINE_END)
            string(SUBSTRING "${_INI_TEXT}" 0 ${_LINE_END} _LINE)
            math(EXPR _NEXT_LINE "${_LINE_END} + 1")
            string(SUBSTRING "${_INI_TEXT}" ${_NEXT_LINE} -1 _INI_TEXT)
            string(STRIP "${_LINE}" _LINE)
            string(TOLOWER "${_LINE}" _LINE)
            if(_LINE MATCHES "^\\[([^]]+)\\]")
                if(CMAKE_MATCH_1 STREQUAL "info")
                    set(_IN_INFO TRUE)
                else()
                    set(_IN_INFO FALSE)
                endif()
            elseif(NOT _IN_INFO)
                continue()
            elseif(
                NOT _VERSION_MATCH
                AND _LINE MATCHES "^version[ \t]*=[ \t]*([0-9]+)-([0-9]+)-([0-9]+)"
            )
                set(ver_major ${CMAKE_MATCH_1})
                set(ver_minor ${CMAKE_MATCH_2})
                set(ver_patch ${CMAKE_MATCH_3})
                set(_VERSION_MATCH TRUE)
            elseif(
                _LINE
                    MATCHES
                    "^(alpha|beta|unreleased)[ \t]*=[ \t]*([a-z0-9]+)[ \t]*([;#].*)?$"
            )
                string(TOUPPER "${CMAKE_MATCH_1}" _STAGE_KEY)
                set(_STAGE_${_STAGE_KEY} "${CMAKE_MATCH_2}")
            endif()
        endwhile()
        if(_VERSION_MATCH)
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

    if(_STAGE_ALPHA MATCHES "^(true|1|yes|on)$")
        list(APPEND FEATURE_ALPHA_NAMES "\t\t\"${FEATURE}\"sv")
    elseif(_STAGE_BETA MATCHES "^(true|1|yes|on)$")
        list(APPEND FEATURE_BETA_NAMES "\t\t\"${FEATURE}\"sv")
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
list(
    FILTER SCENE_SETTINGS_CATALOG_INPUTS
    EXCLUDE
    REGEX "/src/(Features/DrawcallLimitFix|SceneRenderer)/"
)

# The generator rewrites only outputs whose text changed, so their objects survive an unrelated edit. The
# stamp is the output instead, or the build would see them older than the sources and rerun it every time.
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
include(cmake/FeatureTemplate.cmake)

# #######################################################################################################################
# # Shader validation config generation
# #######################################################################################################################

# Adds the variants of a diagnostic capture's stages.csv to shader-validation.yaml. STAGES_CSV in the environment names the
# capture; without it, the newest one in the game's SKSE folder is read.
add_custom_target(
    generate_shader_configs
    COMMAND
        ${Python3_EXECUTABLE}
        "${CMAKE_SOURCE_DIR}/tools/generate-shader-configs.py"
    WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
    COMMENT
        "Adding a diagnostic capture's shader variants to the validation config"
    USES_TERMINAL
    VERBATIM
)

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
# Called through `cmd /c "<absolute-path>"`: CMake shortens a command inside CMAKE_BINARY_DIR to its
# bare name, and Windows does not run a script from the current directory by its bare name.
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
install(
    TARGETS CommunityShadersCrashDump
    RUNTIME DESTINATION SKSE/Plugins COMPONENT SKSE
)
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

# A runtime file that ships beside the plugin, in SKSE/Plugins/CommunityShaders/<FOLDER> (bin when not given). One call gives it its
# install rule, its copy into the AIO folder and its line in runtime_paths.txt.
function(cs_ship_runtime _src _component)
    cmake_parse_arguments(PARSE_ARGV 2 _ship "" "FOLDER;RENAME" "")
    if(NOT _ship_FOLDER)
        set(_ship_FOLDER bin)
    endif()
    if(NOT _ship_RENAME)
        get_filename_component(_ship_RENAME "${_src}" NAME)
    endif()
    set(_folder "SKSE/Plugins/CommunityShaders/${_ship_FOLDER}")
    install(
        FILES "${_src}"
        DESTINATION "${_folder}"
        RENAME "${_ship_RENAME}"
        COMPONENT ${_component}
    )
    set_property(GLOBAL APPEND PROPERTY CS_RUNTIME_SOURCES "${_src}")
    set_property(
        GLOBAL
        APPEND
        PROPERTY CS_RUNTIME_PATHS "${_folder}/${_ship_RENAME}"
    )
endfunction()

# DXVK under names of its own, which cannot collide with the system's D3D modules. It backs the D3D11 device other plugins' overlays
# draw with (src/EnginePorts/Tripwire/ForeignDraws/SideDevice.h).
foreach(_dxvk IN ITEMS d3d11/dxvk_d3d11 dxgi/dxvk_dxgi)
    cs_ship_runtime("${CMAKE_SOURCE_DIR}/extern/dxvk/build/src/${_dxvk}.dll" DXVK)
endforeach()

# DXC for the render graph's runtime SPIR-V compilation, beside the DXVK DLLs (RenderGraphRuntime loads it from there).
foreach(_dxc IN LISTS CS_DXC_RUNTIME_DLLS)
    cs_ship_runtime("${_dxc}" DXVK)
endforeach()

# The D3D12 Agility SDK's runtime for native DirectX 12 (cmake/RenderGraph.cmake), in a folder of its own: D3D12 loads it by
# path, and it must not sit where the loader finds it for d3d12.dll's own D3D12Core.dll.
if(CS_D3D12_AGILITY_DLL)
    cs_ship_runtime("${CS_D3D12_AGILITY_DLL}" SKSE FOLDER D3D12)
    cs_ship_runtime("${CS_D3D12_AGILITY_LICENSE}" SKSE FOLDER D3D12)
endif()

# Prebuilt runtimes ship from package/; locally built fork plugins are staged below.
# The prebuilt upscaling and latency runtimes must be the reviewed files: a new version changes its line in the list with it.
set(_RUNTIME_HASHES "${CMAKE_SOURCE_DIR}/cmake/runtime-dlls.sha256")
set_property(
    DIRECTORY
    APPEND
    PROPERTY CMAKE_CONFIGURE_DEPENDS "${_RUNTIME_HASHES}"
)
file(STRINGS "${_RUNTIME_HASHES}" _RUNTIME_LINES)
foreach(_line IN LISTS _RUNTIME_LINES)
    if(NOT _line MATCHES "^([0-9a-f]+)  (.+)$")
        message(
            FATAL_ERROR
            "Not a sha256sum line in ${_RUNTIME_HASHES}: ${_line}"
        )
    endif()
    set(_expected "${CMAKE_MATCH_1}")
    set(_runtime
        "${CMAKE_SOURCE_DIR}/package/SKSE/Plugins/CommunityShaders/bin/${CMAKE_MATCH_2}"
    )
    if(NOT EXISTS "${_runtime}")
        message(FATAL_ERROR "Missing runtime: ${_runtime}")
    endif()
    file(SHA256 "${_runtime}" _actual)
    if(NOT _actual STREQUAL _expected)
        message(
            FATAL_ERROR
            "${_runtime} is not the file cmake/runtime-dlls.sha256 lists"
        )
    endif()
endforeach()

# The FSR runtimes must also be the ones the Streamline fork pins: its FidelityFX SDK submodule holds AMD's signed files.
set(_FFX_PINNED_DIR
    "${CMAKE_SOURCE_DIR}/extern/Streamline/external/fidelityfx-sdk/Kits/FidelityFX/signedbin"
)
foreach(
    _runtime
    IN
    ITEMS
        amd_fidelityfx_framegeneration_dx12.dll
        amd_fidelityfx_framegeneration_vk.dll
        amd_fidelityfx_loader_dx12.dll
        amd_fidelityfx_loader_vk.dll
        amd_fidelityfx_upscaler_dx12.dll
        amd_fidelityfx_upscaler_vk.dll
)
    if(NOT EXISTS "${_FFX_PINNED_DIR}/${_runtime}")
        message(
            FATAL_ERROR
            "Missing pinned FSR runtime ${_FFX_PINNED_DIR}/${_runtime}; run: git submodule update --init --recursive extern/Streamline"
        )
    endif()
    file(SHA256 "${_FFX_PINNED_DIR}/${_runtime}" _expected)
    file(
        SHA256
            "${CMAKE_SOURCE_DIR}/package/SKSE/Plugins/CommunityShaders/bin/${_runtime}"
        _actual
    )
    if(NOT _actual STREQUAL _expected)
        message(
            FATAL_ERROR
            "The packaged ${_runtime} is not the one that the Streamline fork pins"
        )
    endif()
endforeach()

# Only stage plugins requested by Streamline initialization. Explicit paths make
# a missing build output fail package installation instead of silently omitting it.
# "Develop" is Streamline's optimized build without its signature check. A Production interposer loads only plugins that NVIDIA signed,
# so it would refuse sl.fsr, sl.fsr_g and sl.xess, which are the fork's own.
foreach(_plugin IN ITEMS sl.interposer sl.fsr sl.fsr_g sl.xess)
    cs_ship_runtime(
        "${CMAKE_SOURCE_DIR}/extern/Streamline/_artifacts/${_plugin}/Develop_x64/${_plugin}.dll"
        Streamline
    )
endforeach()

if(AFTERMATH)
    cs_ship_runtime("${AFTERMATH_RUNTIME_DLL}" Aftermath)
    # The SDK's terms go with its runtime.
    if(EXISTS "${_AFTERMATH_ROOT}/LICENSE")
        cs_ship_runtime(
            "${_AFTERMATH_ROOT}/LICENSE"
            Aftermath
            RENAME aftermath.license.txt
        )
    else()
        message(
            WARNING
            "The Nsight Aftermath SDK at ${_AFTERMATH_ROOT} has no LICENSE file. A package from this build would ship NVIDIA's DLL without its terms."
        )
    endif()
endif()
if(CS_NVPERF_DLL)
    cs_ship_runtime("${CS_NVPERF_DLL}" DXVK)
endif()

function(cs_ship_terms _path _component _name)
    cs_ship_runtime(
        "${CMAKE_SOURCE_DIR}/extern/${_path}"
        ${_component}
        RENAME "${_name}.txt"
    )
endfunction()
set(_sl_external Streamline/external)
cs_ship_terms(dxvk/LICENSE DXVK dxvk.license)
cs_ship_terms(${_sl_external}/fidelityfx-sdk/docs/license.md Streamline fidelityfx.license)
cs_ship_terms(${_sl_external}/fidelityfx-sdk/3rdpartynotice.md Streamline fidelityfx.third-party-notice)
cs_ship_terms(${_sl_external}/xess/LICENSE.txt Streamline xess.license)
cs_ship_terms(${_sl_external}/xess/third-party-programs.txt Streamline xess.third-party-programs)
# Linked into the plugin through ORGModuleServices::Fx, both MIT.
cs_ship_runtime(
    "${VCPKG_INSTALLED_DIR}/${VCPKG_TARGET_TRIPLET}/share/tree-sitter/copyright"
    SKSE
    RENAME tree-sitter.license.txt
)
cs_ship_terms(tree-sitter-hlsl/LICENSE SKSE tree-sitter-hlsl.license)
get_property(CS_RUNTIME_SOURCES GLOBAL PROPERTY CS_RUNTIME_SOURCES)
get_property(CS_RUNTIME_PATHS GLOBAL PROPERTY CS_RUNTIME_PATHS)

# Every runtime the AIO gets from outside package/. The staging's cleanup removes what is not listed, and the staging then copies it
# again with a fresh timestamp each build, which changes the render graph's compiler fingerprint (the DLL's write time) and so every
# ORG shader cache key. CI checks the packages against this list too, so it is written in every configuration.
list(JOIN CS_RUNTIME_PATHS "\n" _runtime_paths_text)
set(_runtime_paths_file "${CMAKE_CURRENT_BINARY_DIR}/runtime_paths.txt")
file(WRITE "${_runtime_paths_file}" "${_runtime_paths_text}\n")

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
    list(APPEND _AIO_PACKAGE_FILES ${CS_RUNTIME_SOURCES})
    list(APPEND _AIO_PACKAGE_FILES ${CS_ICON_FONT_FILES})
    list(APPEND _AIO_PACKAGE_FILES ${ROOT_LICENSE_FILES})

    # Prepare AIO by copying files only when different. This avoids updating
    # timestamps for unchanged files and prevents downstream incremental
    # deploys from copying everything every build.
    set(_prepare_aio_cmds)

    # The cleanup script reads the feature paths from a file: a list does not survive -D on a command line.
    set(_feature_paths_file "${CMAKE_CURRENT_BINARY_DIR}/feature_paths.txt")
    file(WRITE "${_feature_paths_file}" "")
    foreach(_fpath IN LISTS FEATURE_PATHS)
        file(APPEND "${_feature_paths_file}" "${_fpath}\n")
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

    # The runtimes, from the same list as their install rules (cs_ship_runtime).
    foreach(_src _rel IN ZIP_LISTS CS_RUNTIME_SOURCES CS_RUNTIME_PATHS)
        get_filename_component(_dst_dir "${AIO_DIR}/${_rel}" DIRECTORY)
        list(
            APPEND _prepare_aio_cmds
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
            "${AIO_DIR}/${_rel}"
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
    # Only copy shaders when a copied file changes; copy individually so unchanged
    # files do not get their timestamps updated. Depend on every copied file, the
    # feature .ini files included, not just HLSL_FILES. This rule must not depend on
    # prepare_aio.stamp: shader validation runs it without the built DXVK and
    # Streamline DLLs.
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
                COMMENT
                    "Copy plugin DLL/PDB and the crash dump helper to ${DEPLOY_TARGET}/SKSE/Plugins"
                VERBATIM
            )

            # The shaders straight from their sources, for every shader deploy (DEPLOY_SHADERS, the shader-only and full ones
            # below): the same tree as AIO/Shaders (package/Shaders, then every feature's Shaders, less Tests), with the
            # sources' timestamps. The AIO staging restamps its copies (a git HEAD change recreates it), and the shader cache
            # takes a source newer than its entry as changed: a deploy from it would recompile every shader.
            set(_direct_shader_cmds)
            foreach(
                _shader_source
                IN
                ITEMS "${CMAKE_SOURCE_DIR}/package/Shaders" ${FEATURE_PATHS}
            )
                if(NOT _shader_source MATCHES "/Shaders$")
                    set(_shader_source "${_shader_source}/Shaders")
                endif()
                if(EXISTS "${_shader_source}")
                    list(
                        APPEND _direct_shader_cmds
                        COMMAND
                        ${ROBOCOPY_WRAPPER}
                        "${_shader_source}"
                        "${DEPLOY_TARGET}/Shaders"
                        "/E"
                        "/XD"
                        "Tests"
                        "/COPY:DAT"
                        "/R:1"
                        "/W:1"
                        "/NFL"
                        "/NDL"
                        "/NJH"
                        "/NJS"
                    )
                endif()
            endforeach()

            # Incremental shader-only copy for fast dev iteration
            # Depends ONLY on copy_shaders.stamp (no DLL, no PREPARE_AIO)
            add_custom_command(
                OUTPUT ${DEPLOY_TARGET_HASH}_shaders_only.stamp
                COMMAND
                    ${CMAKE_COMMAND} -E make_directory
                    "${DEPLOY_TARGET}/Shaders" ${_direct_shader_cmds}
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
                    "${DEPLOY_TARGET}/Shaders" ${_direct_shader_cmds}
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
                    "${DEPLOY_TARGET}/Shaders" ${_direct_shader_cmds}
                COMMAND
                    ${CMAKE_COMMAND} -E touch
                    ${DEPLOY_TARGET_HASH}_shaders_direct.stamp
                DEPENDS ${_shader_copy_inputs}
                COMMENT
                    "Shader deploy from the sources to ${DEPLOY_TARGET}/Shaders"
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
            COMMENT
                "Shader deploy from the sources (part of the plugin's build)"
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
    # Both targets reach the rule that prepares the AIO folder, and Ninja orders a shared rule only after what all its
    # targets depend on. This keeps it after the plugin.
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
# The PDB and the runtimes make the package large, so it gets maximum compression.
set(SEVENZ_AIO_ARGS
    a
    -t7z
    -mx=9
    -m0=lzma2
    -md=128m
    -mfb=273
    -ms=on
    -mmt=on
    -bd
    -y
)

# The core package: package/, the CORE features, and what the install rules add to them (the plugin and its runtimes, without which
# no shader compiles).
set(CORE_FEATURE_PATHS "${CMAKE_SOURCE_DIR}/package/")
foreach(FEATURE_PATH ${FEATURE_PATHS})
    if(EXISTS "${FEATURE_PATH}/CORE")
        list(APPEND CORE_FEATURE_PATHS "${FEATURE_PATH}/")
    endif()
endforeach()
function(core_package_commands _cmds _stage_dir _zip)
    set(${_cmds}
        COMMAND
        ${CMAKE_COMMAND}
        -E
        remove_directory
        "${_stage_dir}"
        COMMAND
        ${CMAKE_COMMAND}
        -E
        make_directory
        "${_stage_dir}/${CS_ICON_FONT_DST_REL}"
        COMMAND
        ${CMAKE_COMMAND}
        -E
        copy_directory
        ${CORE_FEATURE_PATHS}
        "${_stage_dir}"
        COMMAND
        ${CMAKE_COMMAND}
        -E
        copy
        ${CS_ICON_FONT_FILES}
        "${_stage_dir}/${CS_ICON_FONT_DST_REL}/"
    )
    foreach(_component IN ITEMS SKSE DXVK Streamline Aftermath)
        list(
            APPEND ${_cmds}
            COMMAND
            ${CMAKE_COMMAND}
            --install
            "${CMAKE_BINARY_DIR}"
            --config
            $<CONFIG>
            --prefix
            "${_stage_dir}"
            --component
            ${_component}
        )
    endforeach()
    list(
        APPEND ${_cmds}
        COMMAND
        ${CMAKE_COMMAND}
        -E
        rm
        -f
        "${_stage_dir}/CORE"
        COMMAND
        ${CMAKE_COMMAND}
        -E
        remove_directory
        "${_stage_dir}/Shaders/Tests"
        COMMAND
        ${CMAKE_COMMAND}
        -E
        chdir
        "${_stage_dir}"
        ${CMAKE_COMMAND}
        -E
        tar
        cf
        "${_zip}"
        --format=zip
        --
        .
    )
    set(${_cmds} ${${_cmds}} PARENT_SCOPE)
endfunction()

# Zip base CommunityShaders and all addons as their own zip in dist folder
if(ZIP_TO_DIST)
    set(ZIP_DIR "${CMAKE_CURRENT_BINARY_DIR}/zip")
    set(TARGET_ZIP "${CMAKE_SOURCE_DIR}/dist/${PROJECT_NAME}-${UTC_NOW}.zip")
    message("Staging the core package in ${ZIP_DIR}, zipped to ${TARGET_ZIP}")
    core_package_commands(_zip_core_cmds "${ZIP_DIR}" "${TARGET_ZIP}")
    add_custom_command(
        TARGET ${PROJECT_NAME}
        POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E remove_directory ${CMAKE_SOURCE_DIR}/dist
        COMMAND
            ${CMAKE_COMMAND} -E make_directory ${CMAKE_SOURCE_DIR}/dist
            ${_zip_core_cmds}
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

if(AIO_ZIP_TO_DIST AND NOT ZIP_TO_DIST)
    add_custom_command(
        TARGET ${PROJECT_NAME}
        POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E remove_directory ${CMAKE_SOURCE_DIR}/dist
        COMMAND ${CMAKE_COMMAND} -E make_directory ${CMAKE_SOURCE_DIR}/dist
    )
endif()

# #######################################################################################################################
# # Manual packaging targets (Package-XXX)
# #######################################################################################################################

set(DIST_PATH "${CMAKE_SOURCE_DIR}/dist")
file(MAKE_DIRECTORY "${CMAKE_SOURCE_DIR}/dist")

set(CORE_PACKAGE "${DIST_PATH}/${PROJECT_NAME}-${UTC_NOW}.zip")

# CORE_SOURCES = all content copied to the AIO directory + the SKSE plugin dll.
# No CONFIGURE_DEPENDS: packaging runs from a fresh configure, and every build would check these globs.
file(GLOB_RECURSE CORE_SOURCES "${CMAKE_SOURCE_DIR}/package/*")
# Add SKSE plugin dll as dependency (use target-file generator expression so CMake
# knows the actual output path of the target at build time)
list(APPEND CORE_SOURCES "$<TARGET_FILE:${PROJECT_NAME}>" ${CS_ICON_FONT_FILES})

foreach(FEATURE_PATH ${FEATURE_PATHS})
    if(EXISTS "${FEATURE_PATH}/CORE")
        file(GLOB_RECURSE FEATURE_SOURCES "${FEATURE_PATH}/*")
        list(APPEND CORE_SOURCES ${FEATURE_SOURCES})
    endif()
endforeach()

# Core package
core_package_commands(_core_package_cmds "${CMAKE_BINARY_DIR}/Core" "${CORE_PACKAGE}")
add_custom_command(
    OUTPUT ${CORE_PACKAGE} ${_core_package_cmds}
    DEPENDS ${PROJECT_NAME} ${CORE_SOURCES} ${CS_RUNTIME_SOURCES}
    COMMENT "Creating Core zip package"
)
add_custom_target("Package-Core" DEPENDS ${CORE_PACKAGE})

# Feature packages
foreach(FEATURE_PATH ${FEATURE_PATHS})
    if(EXISTS "${FEATURE_PATH}/CORE")
        continue()
    endif()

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
        DEPENDS ${PROJECT_NAME} ${CORE_SOURCES} ${CS_RUNTIME_SOURCES}
        COMMAND
            ${CMAKE_COMMAND} --install ${CMAKE_BINARY_DIR} --config $<CONFIG>
            --prefix ${AIO_DIR}
        COMMENT "Installing to AIO folder"
    )
    add_custom_target("AIO" DEPENDS ${AIO_DIR}/SKSE/Plugins/${PROJECT_NAME}.dll)
endif()

# The AIO archive, from the prepared AIO folder when there is one, else from a full install.
if(SEVENZ_EXECUTABLE)
    set(AIO_PACKAGE "${DIST_PATH}/${PROJECT_NAME}_AIO-${UTC_NOW}.7z")
    set(AIO_ARCHIVE_COMMAND
        "${SEVENZ_EXECUTABLE}"
        ${SEVENZ_AIO_ARGS}
        "${AIO_PACKAGE}"
        *
    )
else()
    message(STATUS "7-Zip not found; the AIO archive will be a larger .zip")
    set(AIO_PACKAGE "${DIST_PATH}/${PROJECT_NAME}_AIO-${UTC_NOW}.zip")
    set(AIO_ARCHIVE_COMMAND
        ${CMAKE_COMMAND}
        -E
        tar
        cf
        "${AIO_PACKAGE}"
        --format=zip
        --
        .
    )
endif()
set(_aio_install_cmds)
if(TARGET PREPARE_AIO)
    set(_aio_archive_inputs
        ${CMAKE_CURRENT_BINARY_DIR}/prepare_aio.stamp
        ${CMAKE_CURRENT_BINARY_DIR}/copy_shaders.stamp
    )
else()
    set(_aio_archive_inputs ${CORE_SOURCES} ${CS_RUNTIME_SOURCES})
    set(_aio_install_cmds
        COMMAND
        ${CMAKE_COMMAND}
        -E
        make_directory
        "${AIO_DIR}"
        COMMAND
        ${CMAKE_COMMAND}
        --install
        "${CMAKE_BINARY_DIR}"
        --config
        $<CONFIG>
        --prefix
        "${AIO_DIR}"
    )
endif()
add_custom_command(
    OUTPUT ${AIO_PACKAGE} ${_aio_install_cmds}
    COMMAND ${CMAKE_COMMAND} -E make_directory "${DIST_PATH}"
    COMMAND ${CMAKE_COMMAND} -E rm -f "${AIO_PACKAGE}"
    COMMAND ${CMAKE_COMMAND} -E chdir "${AIO_DIR}" ${AIO_ARCHIVE_COMMAND}
    DEPENDS ${PROJECT_NAME} ${_aio_archive_inputs}
    COMMENT "Creating AIO archive ${AIO_PACKAGE}"
)
add_custom_target("Package-AIO-Manual" DEPENDS ${AIO_PACKAGE})
if(AIO_ZIP_TO_DIST)
    add_custom_target(AIO_ZIP_PACKAGE ALL)
    add_dependencies(AIO_ZIP_PACKAGE "Package-AIO-Manual")
endif()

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
message("Try switching to build preset 'Dev-Fast' for faster iteration time")
message("*************************************************************")
