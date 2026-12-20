add_compile_definitions(SKYRIM)
set(CommonLibPath "extern/CommonLibSSE-NG")
set(CommonLibName "CommonLibSSE")

add_library("${PROJECT_NAME}" SHARED)

target_compile_features("${PROJECT_NAME}" PRIVATE cxx_std_23)

set_property(GLOBAL PROPERTY USE_FOLDERS ON)

include(AddCXXFiles)
add_cxx_files("${PROJECT_NAME}")
# The tripwire handles' self-test lives with the tests. It needs the plugin's handles, so the plugin compiles it.
target_sources("${PROJECT_NAME}" PRIVATE tests/Tripwire/TripwireSelfTest.cpp)

configure_file(
    ${CMAKE_CURRENT_SOURCE_DIR}/cmake/Plugin.h.in
    ${CMAKE_CURRENT_BINARY_DIR}/cmake/Plugin.h
    @ONLY
)

configure_file(
    ${CMAKE_CURRENT_SOURCE_DIR}/cmake/BuildInfo.cpp.in
    ${CMAKE_CURRENT_BINARY_DIR}/cmake/BuildInfo.cpp
    @ONLY
)
set_source_files_properties(
    ${CMAKE_CURRENT_BINARY_DIR}/cmake/BuildInfo.cpp
    PROPERTIES SKIP_PRECOMPILE_HEADERS ON SKIP_UNITY_BUILD_INCLUSION ON
)

configure_file(
    ${CMAKE_CURRENT_SOURCE_DIR}/cmake/Version.rc.in
    ${CMAKE_CURRENT_BINARY_DIR}/cmake/version.rc
    @ONLY
)

target_sources(
    "${PROJECT_NAME}"
    PRIVATE
        ${CMAKE_CURRENT_BINARY_DIR}/cmake/Plugin.h
        ${CMAKE_CURRENT_BINARY_DIR}/cmake/BuildInfo.cpp
        ${CMAKE_CURRENT_BINARY_DIR}/cmake/version.rc
)

target_precompile_headers("${PROJECT_NAME}" PRIVATE include/PCH.h)

# LTO defaults ON; presets can override via cache variable to skip the
# expensive link during development iteration.
if(NOT DEFINED CACHE{CMAKE_INTERPROCEDURAL_OPTIMIZATION})
    set(CMAKE_INTERPROCEDURAL_OPTIMIZATION ON)
endif()
set(CMAKE_INTERPROCEDURAL_OPTIMIZATION_DEBUG OFF)

# The prebuilt CommonLib calls functions that standard libraries before 14.51 (Visual Studio 2022's too)
# lack. CommonLib's own check compares the compilers only, and every preset has the same Clang.
set(_commonlib_prebuilt ON)
if(DEFINED ENV{VCToolsVersion} AND "$ENV{VCToolsVersion}" VERSION_LESS 14.51)
    set(_commonlib_prebuilt OFF)
endif()
set(COMMONLIB_PREBUILT ${_commonlib_prebuilt} CACHE BOOL "Use prebuilt CommonLibSSE" FORCE)
set(COMMONLIB_PREBUILT_MULTICONFIG
    ON
    CACHE BOOL
    "Use prebuilt CommonLibSSE in multi-config generators"
    FORCE
)

set(Boost_USE_STATIC_LIBS ON)
set(Boost_USE_STATIC_RUNTIME ON)

set(BUILD_TESTS OFF)

add_compile_definitions(
    $<$<CONFIG:DEBUG>:_ITERATOR_DEBUG_LEVEL=0>
    $<$<CONFIG:DEBUG>:_HAS_ITERATOR_DEBUGGING=0>
)

# Build flavors (Release config), selected by presets:
#   shipping (ALL):      IPO=ON (default) -> /O2 with ThinLTO, full PDB
#   PR / CI (PR preset): IPO=OFF, SC_COMPILE_PDB=OFF -> /O2 without LTO,
#                        public-symbols PDB only
#   dev (Dev-Fast):      IPO=OFF, SC_DEVFAST_OPTS=ON -> /Od, full PDB; must never ship
option(
    SC_DEVFAST_OPTS
    "Use minimal optimization (/Od) for fast dev iteration"
    OFF
)
option(
    SC_COMPILE_PDB
    "Generate compile-time debug info (full PDB). OFF leaves only linker public symbols"
    ON
)

add_compile_definitions(_UNICODE UNICODE)

# The global type hashes let the linker merge debug types without comparing them.
set(SC_DEBUG_INFO "/Z7;-gcodeview-ghash")

set(SC_DEBUG_OPTS "/fp:strict;${SC_DEBUG_INFO};/Od;/Gy")

# Not /fp:fast: clang-cl's drops every NaN and infinity check. This is the strict order of operations without errno, which
# also keeps the copies of engine arithmetic exact.
set(SC_RELEASE_OPTS "/fp:precise;/clang:-fno-math-errno;/Gy;/Gw;/GS-")
if(SC_DEVFAST_OPTS)
    list(APPEND SC_RELEASE_OPTS /Od)
else()
    list(APPEND SC_RELEASE_OPTS /O2)
endif()
# PR/CI: no compile-time debug info; the linker's /DEBUG below still emits a public-symbols-only PDB.
if(SC_COMPILE_PDB)
    list(APPEND SC_RELEASE_OPTS ${SC_DEBUG_INFO})
endif()

target_compile_options(
    "${PROJECT_NAME}"
    PRIVATE
        /W4
        /WX
        /permissive-
        /Zc:__cplusplus
        # Unlike MSVC, Clang compiles an intrinsic only where its instruction set is on. The plugin uses SSE4.1 without a
        # check, and 64-bit Windows itself requires the 16-byte compare-exchange. Anything newer needs a check at run time
        # and its own function or file.
        -msse4.1
        -mcx16
        # CommonLib's prebuilt target passes MSVC's /Zc:preprocessor on.
        -Wno-unused-command-line-argument
        # Fields left out of a braced list have their default, and flat lists for nested aggregates are the house style.
        -Wno-missing-field-initializers
        -Wno-missing-braces
        # Engine classes have bases with fields of their own. The Windows ABI lays them out as offsetof assumes.
        -Wno-invalid-offsetof
        # T() returns the translated text of a printf format.
        -Wno-format-security
        # Upstream's code is written against MSVC's warnings, which leave these patterns out.
        -Wno-sign-compare
        -Wno-switch
        -Wno-logical-op-parentheses
        -Wno-unused-const-variable
        -Wno-unused-but-set-variable
        -Wno-unused-lambda-capture
        -Wno-nonportable-include-path
        -Wno-microsoft-exception-spec
        # The release profile compiles the bodies of the diagnostic scopes out and leaves their fields.
        "$<$<BOOL:${CS_RELEASE_PROFILE}>:-Wno-unused-private-field>"
        "$<$<CONFIG:DEBUG>:${SC_DEBUG_OPTS}>"
        "$<$<CONFIG:RELEASE>:${SC_RELEASE_OPTS}>"
)

# /DEBUG also in the PR builds: the $<TARGET_PDB_FILE> packaging rules need a PDB to exist.
target_link_options(
    ${PROJECT_NAME}
    PRIVATE
        /WX
        /INCREMENTAL:NO
        /DEBUG:GHASH
        "$<IF:$<OR:$<CONFIG:DEBUG>,$<BOOL:${SC_DEVFAST_OPTS}>>,/OPT:NOREF$<SEMICOLON>/OPT:NOICF,/OPT:REF$<SEMICOLON>/OPT:ICF>"
)

add_subdirectory(${CommonLibPath} ${CommonLibName} EXCLUDE_FROM_ALL)

# Map Debug to Release imported location for the prebuilt CommonLibSSE target.
# This ensures that Debug builds of the plugin link against the prebuilt Release
# CommonLibSSE.lib instead of compiling it from source.
if(TARGET CommonLibSSE)
    get_target_property(_imported CommonLibSSE IMPORTED)
    if(_imported)
        get_target_property(_loc_release CommonLibSSE IMPORTED_LOCATION_RELEASE)
        set_target_properties(
            CommonLibSSE
            PROPERTIES IMPORTED_LOCATION_DEBUG "${_loc_release}"
        )
    endif()
endif()

# CommonLibSSE-NG turns IPO on for itself when it builds from source.
if(NOT CMAKE_INTERPROCEDURAL_OPTIMIZATION)
    set_target_properties(
        ${CommonLibName}
        PROPERTIES
            INTERPROCEDURAL_OPTIMIZATION OFF
            INTERPROCEDURAL_OPTIMIZATION_RELEASE OFF
    )
endif()

set(CMAKE_MAP_IMPORTED_CONFIG_DEBUG Release)
find_package(spdlog CONFIG REQUIRED)
find_package(fmt CONFIG REQUIRED)

target_include_directories(
    ${PROJECT_NAME}
    PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include
    PRIVATE ${CMAKE_CURRENT_BINARY_DIR}/cmake ${CMAKE_CURRENT_SOURCE_DIR}/src
)

target_link_libraries(
	${PROJECT_NAME}
	PUBLIC
	CommonLibSSE::CommonLibSSE
)
target_link_libraries(${PROJECT_NAME} PRIVATE fmt::fmt)
target_link_libraries(${PROJECT_NAME} PRIVATE wintrust.lib)

# Registered before CMakeLists.txt's packaging POST_BUILD copies, so they pick up the signed DLL.
add_custom_command(
    TARGET "${PROJECT_NAME}"
    POST_BUILD
    COMMAND
        ${CMAKE_COMMAND} -DFILE=$<TARGET_FILE:${PROJECT_NAME}> -P
        "${CMAKE_CURRENT_SOURCE_DIR}/cmake/SignPlugin.cmake"
    VERBATIM
)
