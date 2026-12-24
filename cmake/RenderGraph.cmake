# OpenRenderGraph on DXVK's Vulkan device (src/RenderGraph, Light Limit Fix light culling).
#
# BasicRHI adopts the VkDevice DXVK creates for the game, and OpenRenderGraph runs its
# passes on it in persistent execution. The libraries are built from source with the
# Vulkan backend, and the D3D12 one with CS_ORG_D3D12 (the native mode's
# CS_ORG_BACKEND=d3d12), from the extern/ submodules (BasicRHI, BasicTelemetry,
# OpenRenderGraph, volk). To build against local changes to those libraries, point
# CS_ORG_ROOT at another directory with the same side-by-side layout.
# They are required: every build has the render graph. Plain D3D11 (CS_ORG=0) is a runtime mode.

# BasicRHI's D3D12 backend too, for the native mode's CS_ORG_BACKEND=d3d12 (src/RenderGraph/Native/D3D12Device.cpp).
# Off builds the Vulkan backend alone; CS_ORG_BACKEND=d3d12 then fails at startup with that reason.
option(CS_ORG_D3D12 "Build BasicRHI's D3D12 backend for CS_ORG_BACKEND=d3d12" ON)
set(CS_ORG_ROOT "${CMAKE_SOURCE_DIR}/extern" CACHE PATH
    "Directory holding BasicRHI, BasicTelemetry, OpenRenderGraph and volk side by side")

set(CS_DXC_RUNTIME_DLLS)

set(_cs_org_missing)
foreach(_lib IN ITEMS OpenRenderGraph BasicRHI BasicTelemetry volk ORGModuleServices)
    if(NOT EXISTS "${CS_ORG_ROOT}/${_lib}/CMakeLists.txt")
        list(APPEND _cs_org_missing "${_lib}")
    endif()
endforeach()

if(_cs_org_missing)
    message(FATAL_ERROR "Render graph: ${_cs_org_missing} not found under CS_ORG_ROOT=${CS_ORG_ROOT}")
endif()

# The Vulkan backend always: CS reaches the GPU through DXVK by default. The D3D12 backend with CS_ORG_D3D12, for the
# native mode's CS_ORG_BACKEND=d3d12. PIX and Tracy GPU zones belong to the host. Streamline: CS owns slInit and the
# evaluates; native mode's device comes up through BasicRHI's Streamline support (DeviceCreateInfo::streamlineHost), on the
# fork's headers. BasicRHI's direct Streamline calls resolve to CS's forwarders (Features/Upscaling/StreamlineImports.cpp).
set(BASICRHI_ENABLE_D3D12 ${CS_ORG_D3D12} CACHE BOOL "" FORCE)
set(BASICRHI_ENABLE_VULKAN ON CACHE BOOL "" FORCE)
set(BASICRHI_ENABLE_STREAMLINE ON CACHE BOOL "" FORCE)
set(BASICRHI_STREAMLINE_HEADERS_DIR "${CMAKE_SOURCE_DIR}/extern/Streamline/include" CACHE PATH "" FORCE)
set(BASICRHI_ENABLE_PIX OFF CACHE BOOL "" FORCE)
set(BASICRHI_ENABLE_RESHAPE OFF CACHE BOOL "" FORCE)
set(BASICRHI_ENABLE_TRACY_GPU_PROFILING OFF CACHE BOOL "" FORCE)
set(BASICRHI_ENABLE_TRACY_CPU_PROFILING ${TRACY_SUPPORT} CACHE BOOL "" FORCE)
set(BASICRHI_ENABLE_IMGUI OFF CACHE BOOL "" FORCE)
set(BASICRHI_BUILD_TESTS OFF CACHE BOOL "" FORCE)
# Memory write validation (CS_ORG_MEMCHECK): the layer, and ORG's pass annotations that feed it.
set(BASICRHI_ENABLE_MEMCHECK ${CS_ORG_MEMCHECK} CACHE BOOL "" FORCE)
set(OPENRENDERGRAPH_ENABLE_MEMCHECK ${CS_ORG_MEMCHECK} CACHE BOOL "" FORCE)
# The GPU memory ledger (CS_GPU_LEDGER): ORG's ledger, and BasicRHI's memory tap that feeds it.
set(BASICRHI_ENABLE_MEMORY_TAP ${CS_GPU_LEDGER} CACHE BOOL "" FORCE)
set(OPENRENDERGRAPH_ENABLE_GPU_LEDGER ${CS_GPU_LEDGER} CACHE BOOL "" FORCE)
# CS links the compiled spdlog library (SPDLOG_COMPILED_LIB); header-only copies would collide.
set(BASICRHI_SPDLOG_TARGET spdlog::spdlog CACHE STRING "" FORCE)
set(OPENRENDERGRAPH_SPDLOG_TARGET spdlog::spdlog CACHE STRING "" FORCE)
set(ORG_ASYNC_STATE_GRAPH_SPDLOG_TARGET spdlog::spdlog CACHE STRING "" FORCE)
set(BASICTELEMETRY_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(BASICTELEMETRY_BUILD_TOOLS OFF CACHE BOOL "" FORCE)
set(BASICTELEMETRY_BUILD_ARTIFACTS OFF CACHE BOOL "" FORCE)
set(OPENRENDERGRAPH_ENABLE_SUBMODULE_FALLBACK ON CACHE BOOL "" FORCE)
set(OPENRENDERGRAPH_FORWARD_BASICRHI_DEP_OPTIONS OFF CACHE BOOL "" FORCE)
# The persistent schedule inspector (the menu's "Render graph schedule" window): Dear ImGui only, CS's imgui::imgui.
set(OPENRENDERGRAPH_ENABLE_SCHEDULE_UI ON CACHE BOOL "" FORCE)
# The memory introspection widget (the menu's "Render graph memory" window): Dear ImGui and ImPlot.
set(OPENRENDERGRAPH_ENABLE_MEMORY_UI ON CACHE BOOL "" FORCE)
set(OPENRENDERGRAPH_BUILD_TESTS OFF CACHE BOOL "" FORCE)

# Nsight Perf for OpenRenderGraph's Telemetry/NvPerfCapture (NvPerf's Vulkan backend): ORG_ENABLE_NVPERF and the
# NVPerf::Host target come from CMakeLists.txt's NVPERF_SUPPORT block, which also delay-loads and installs the DLL.
add_subdirectory("${CS_ORG_ROOT}/OpenRenderGraph" "${CMAKE_BINARY_DIR}/extern/OpenRenderGraph" EXCLUDE_FROM_ALL)

# Runtime SPIR-V compilation (every render-graph shader): ORGModuleServices' content-addressed DXC service. Required.
set(ORG_MODULE_SERVICES_ENABLE_DXC ON CACHE BOOL "" FORCE)
set(ORG_MODULE_SERVICES_ENABLE_VULKAN ON CACHE BOOL "" FORCE)
set(ORG_MODULE_SERVICES_BUILD_TESTS OFF CACHE BOOL "" FORCE)
# The named-slot shader scanner is for hosts of render graph modules, which CS is not.
set(ORG_MODULE_SERVICES_SHADER_SLOTS OFF CACHE BOOL "" FORCE)
# The FX compiler, for Effects11's .fx presets on the render graph (src/Features/Effects11/ORG/ORGFxRuntime.cpp). Its DXC
# rewrites parse with tree-sitter: the runtime from extern/tree-sitter (cmake/TreeSitter.cmake), the grammar from
# extern/tree-sitter-hlsl.
set(ORG_MODULE_SERVICES_FX ON CACHE BOOL "" FORCE)
set(ORG_MODULE_SERVICES_TREE_SITTER_HLSL_DIR "${CMAKE_SOURCE_DIR}/extern/tree-sitter-hlsl" CACHE PATH "" FORCE)
include("${CMAKE_SOURCE_DIR}/cmake/TreeSitter.cmake")
# FlickerScope's gates and output worker, for src/FlickerScope/Analyzer.cpp (development builds).
set(ORG_MODULE_SERVICES_FLICKER_SCOPE ON CACHE BOOL "" FORCE)
add_subdirectory("${CS_ORG_ROOT}/ORGModuleServices" "${CMAKE_BINARY_DIR}/extern/ORGModuleServices" EXCLUDE_FROM_ALL)
target_link_libraries(${PROJECT_NAME} PRIVATE ORGModuleServices::ORGModuleServices ORGModuleServices::Host ORGModuleServices::Fx ORGModuleServices::FlickerScope)
# The shader hazard check (src/RenderGraph/ShaderHazards.cpp), in the builds with CS_SHADER_CHECK only. Its version is its
# source's hash, so results of another version are not reused.
add_subdirectory("${CMAKE_SOURCE_DIR}/tools/shader-check" "${CMAKE_BINARY_DIR}/tools/shader-check" EXCLUDE_FROM_ALL)
set(_shader_check_sources "${CMAKE_SOURCE_DIR}/tools/shader-check/ShaderCheck.cpp" "${CMAKE_SOURCE_DIR}/tools/shader-check/ShaderCheck.h")
set_property(DIRECTORY "${CMAKE_SOURCE_DIR}" APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${_shader_check_sources})
set(_shader_check_version "")
foreach(_source IN LISTS _shader_check_sources)
    file(SHA256 "${_source}" _source_hash)
    string(APPEND _shader_check_version "${_source_hash}")
endforeach()
string(SHA256 _shader_check_version "${_shader_check_version}")
string(SUBSTRING "${_shader_check_version}" 0 16 _shader_check_version)
# A header of its own, so a changed checker rebuilds only the file that reads it.
file(CONFIGURE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/cmake/ShaderCheckVersion.h"
    CONTENT "#pragma once\n#define CS_SHADER_CHECK_VERSION \"${_shader_check_version}\"\n")
set_source_files_properties("${CMAKE_SOURCE_DIR}/src/RenderGraph/ShaderHazards.cpp" PROPERTIES SKIP_UNITY_BUILD_INCLUSION ON)
set(_shader_check_build "$<OR:$<BOOL:${CS_SHADER_CHECK}>,$<CONFIG:Debug>>")
target_link_libraries(${PROJECT_NAME} PRIVATE "$<${_shader_check_build}:ShaderCheck>")
# Optimized in Dev-Fast too, since it runs on every shader compile.
if(SC_DEVFAST_OPTS)
    foreach(_target IN ITEMS ShaderCheck SPIRV-Tools-opt SPIRV-Tools-static)
        target_compile_options(${_target} PRIVATE /O2 /Ob2)
    endforeach()
endif()
# OMS's Dear ImGui renderer backend (src/RenderGraph/ImGuiBasicRHI.h is CS's adapter), on CS's imgui::imgui.
set(ORG_MODULE_SERVICES_IMGUI_TARGET "imgui::imgui" CACHE STRING "" FORCE)
include("${CS_ORG_ROOT}/ORGModuleServices/cmake/ImGuiBackend.cmake")
target_link_libraries(${PROJECT_NAME} PRIVATE ORGModuleServices::ImGui)
# OMS's shaders (GenerateMips, ResolveMultisample, PrefixSum, SortScatter, Hzb, ImGui, the raster programs' FullscreenVS and
# their includes, among them HzbTest.hlsli, OrgResources.hlsli and FidelityFX's ffx_a.h and ffx_spd.h), which CS compiles
# at runtime with its programs from Data/Shaders/ORGModuleServices (org::services::kGenerateMipsShader). DCLF's cull shaders include HzbTest.hlsli by that
# path. Copied into package/Shaders at configure time, with FidelityFX-LICENSE.txt, so every path that ships
# package/Shaders ships them; the copies are generated (.gitignore) and follow the OMS checkout.
if(ORG_MODULE_SERVICES_SHADER_DIR)
    file(GLOB _oms_pass_shaders "${ORG_MODULE_SERVICES_SHADER_DIR}/*.hlsl" "${ORG_MODULE_SERVICES_SHADER_DIR}/*.hlsli"
        "${ORG_MODULE_SERVICES_SHADER_DIR}/*.h" "${ORG_MODULE_SERVICES_SHADER_DIR}/*.txt")
    file(COPY ${_oms_pass_shaders} DESTINATION "${CMAKE_SOURCE_DIR}/package/Shaders/ORGModuleServices")
    set_property(DIRECTORY "${CMAKE_SOURCE_DIR}" APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${_oms_pass_shaders})
endif()
# The Vulkan SDK's DXC: it has SPIR-V code generation (the Windows SDK's does not).
# Forward slashes: the install script would read the variable's backslashes as escapes.
file(TO_CMAKE_PATH "$ENV{VULKAN_SDK}" _vulkan_sdk)
foreach(_dll IN ITEMS dxcompiler.dll dxil.dll)
    if(EXISTS "${_vulkan_sdk}/Bin/${_dll}")
        list(APPEND CS_DXC_RUNTIME_DLLS "${_vulkan_sdk}/Bin/${_dll}")
    endif()
endforeach()
if(NOT CS_DXC_RUNTIME_DLLS)
    message(WARNING "Render graph: VULKAN_SDK has no dxcompiler.dll; runtime SPIR-V compilation will be unavailable in game")
endif()
# The Windows SDK's redistributable FXC. Windows' own copy changes with its updates, and some game folders hold an old one. A shader's
# cache key names its compiler, so the shaders a package ships are only found when every player compiles with the same one.
find_file(CS_FXC_RUNTIME_DLL d3dcompiler_47.dll
    PATHS "$ENV{WindowsSdkDir}/Redist/D3D/x64" "$ENV{ProgramFiles\(x86\)}/Windows Kits/10/Redist/D3D/x64"
    NO_DEFAULT_PATH)
if(CS_FXC_RUNTIME_DLL)
    file(TO_CMAKE_PATH "${CS_FXC_RUNTIME_DLL}" _fxc_dll)
    list(APPEND CS_DXC_RUNTIME_DLLS "${_fxc_dll}")
else()
    message(WARNING "Render graph: the Windows SDK has no redistributable d3dcompiler_47.dll; shipped FXC shaders will not be found")
endif()

# The render-graph compute passes compile their HLSL at runtime through ORGModuleServices' programs
# (ORGModuleServices/Programs/ComputeProgram.h), like Drawcall Limit Fix's Lighting builds; the sources ship with the other shaders.
target_link_libraries(${PROJECT_NAME} PRIVATE OpenRenderGraph::OpenRenderGraph OpenRenderGraph::ScheduleUI OpenRenderGraph::MemoryUI BasicRHI::BasicRHI)
if(CS_ORG_MEMCHECK)
    target_link_libraries(${PROJECT_NAME} PRIVATE BasicRHI::MemCheck)
endif()
# Unbounded lock-free queues (tbb::concurrent_queue): the render graph's compute submitter. Static, as CS's scheduler's.
if(NOT TARGET TBB::tbb)
    find_package(TBB CONFIG REQUIRED)
endif()
target_link_libraries(${PROJECT_NAME} PRIVATE TBB::tbb)
# CS's executor, OMS's org::async::TbbScheduler (src/RenderGraph/Async/Lanes.h): the frame's lanes, graph and program builds, and
# DCLF's jobs run on it.
include(${CMAKE_CURRENT_LIST_DIR}/FrameExecutor.cmake)
target_link_libraries(${PROJECT_NAME} PRIVATE FrameExecutor)
if(CS_ORG_D3D12)
    # d3d12.h and the DXGI headers of the DirectX-Headers package come with BasicRHI (Microsoft::DirectX-Headers).
    target_compile_definitions(${PROJECT_NAME} PRIVATE CS_ORG_HAS_D3D12=1)
    target_link_libraries(${PROJECT_NAME} PRIVATE d3d12 dxgi)

    # The DirectX 12 Agility SDK's runtime (D3D12Core.dll), shipped in SKSE/Plugins/CommunityShaders/D3D12. Native DirectX 12
    # loads it through a device factory when Windows' own D3D12 runtime has no enhanced barriers (Windows 10); see
    # src/RenderGraph/Native/D3D12Device.cpp. It comes from Microsoft's NuGet package, pinned by version and hash. Only the
    # runtime ships: the package's licence lists D3D12Core.dll as distributable, and the debug layer is left out.
    # CS_D3D12_AGILITY_NUPKG names a local copy of the package for builds without network access.
    set(CS_D3D12_AGILITY_VERSION 621)
    set(_agility_package_version 1.621.0)
    set(_agility_sha256 560fb6b1904812529fb505a71840674ec1f34bbe48fba47729170370cdaf0141)
    set(CS_D3D12_AGILITY_NUPKG "" CACHE FILEPATH "A local Microsoft.Direct3D.D3D12 ${_agility_package_version} .nupkg (else it is downloaded)")
    set(_agility_deps "${CMAKE_BINARY_DIR}/_deps/d3d12-agility-${_agility_package_version}")
    set(_agility_nupkg "${CS_D3D12_AGILITY_NUPKG}")
    if(NOT _agility_nupkg)
        set(_agility_nupkg "${_agility_deps}/microsoft.direct3d.d3d12.${_agility_package_version}.nupkg")
        if(NOT EXISTS "${_agility_nupkg}")
            file(
                DOWNLOAD
                "https://api.nuget.org/v3-flatcontainer/microsoft.direct3d.d3d12/${_agility_package_version}/microsoft.direct3d.d3d12.${_agility_package_version}.nupkg"
                "${_agility_nupkg}"
                EXPECTED_HASH SHA256=${_agility_sha256}
                STATUS _agility_status
            )
            list(GET _agility_status 0 _agility_code)
            if(NOT _agility_code EQUAL 0)
                file(REMOVE "${_agility_nupkg}")
                message(FATAL_ERROR "Could not download the D3D12 Agility SDK ${_agility_package_version} (${_agility_status}). "
                                    "Set CS_D3D12_AGILITY_NUPKG to a local copy of the package.")
            endif()
        endif()
    endif()
    file(SHA256 "${_agility_nupkg}" _agility_actual)
    if(NOT _agility_actual STREQUAL _agility_sha256)
        message(FATAL_ERROR "${_agility_nupkg} is not Microsoft.Direct3D.D3D12 ${_agility_package_version} (SHA-256 ${_agility_actual})")
    endif()
    if(NOT EXISTS "${_agility_deps}/extracted/build/native/bin/x64/D3D12Core.dll")
        file(ARCHIVE_EXTRACT INPUT "${_agility_nupkg}" DESTINATION "${_agility_deps}/extracted"
            PATTERNS build/native/bin/x64/D3D12Core.dll LICENSE.txt)
    endif()
    # Beside the build, where cs-test's stage picks them up (tools/cs-test/cstest/stage.py).
    set(CS_D3D12_AGILITY_DIR "${CMAKE_BINARY_DIR}/D3D12Agility")
    set(CS_D3D12_AGILITY_DLL "${CS_D3D12_AGILITY_DIR}/D3D12Core.dll")
    set(CS_D3D12_AGILITY_LICENSE "${CS_D3D12_AGILITY_DIR}/d3d12-agility.license.txt")
    file(MAKE_DIRECTORY "${CS_D3D12_AGILITY_DIR}")
    file(COPY_FILE "${_agility_deps}/extracted/build/native/bin/x64/D3D12Core.dll" "${CS_D3D12_AGILITY_DLL}" ONLY_IF_DIFFERENT)
    file(COPY_FILE "${_agility_deps}/extracted/LICENSE.txt" "${CS_D3D12_AGILITY_LICENSE}" ONLY_IF_DIFFERENT)
    # A header of its own (beside FeatureVersions.h), so a new SDK version rebuilds only the file that reads it.
    file(CONFIGURE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/cmake/D3D12AgilityVersion.h"
        CONTENT "#pragma once\n#define CS_D3D12_AGILITY_VERSION ${CS_D3D12_AGILITY_VERSION}\n")
endif()
# D3D11On12's header brings the Windows SDK's d3d12.h, which clashes with DirectX-Headers' in a unity batch.
set_source_files_properties(${CMAKE_CURRENT_SOURCE_DIR}/src/EnginePorts/Tripwire/ForeignDraws/SideDeviceD3D12.cpp
    PROPERTIES SKIP_UNITY_BUILD_INCLUSION ON)
# volk must come before any Vulkan header there, which a unity batch cannot promise.
set_source_files_properties(${CMAKE_CURRENT_SOURCE_DIR}/src/EnginePorts/Tripwire/ForeignDraws/EngineMirrors.cpp
    PROPERTIES SKIP_UNITY_BUILD_INCLUSION ON)
# Debug info in the render-graph libraries, so hang and crash dumps name their frames and locals (they build without it).
foreach(_org_target IN ITEMS OpenRenderGraph BasicRHI)
    target_compile_options(${_org_target} PRIVATE ${SC_DEBUG_INFO})
endforeach()

message(STATUS "Render graph: OpenRenderGraph from ${CS_ORG_ROOT}")

# Drawcall Limit Fix (src/Features/DrawcallLimitFix/), on ORGModuleServices.
get_target_property(_cs_dclf_plugin_sources ${PROJECT_NAME} SOURCES)
include("${CS_ORG_ROOT}/ORGModuleServices/cmake/AsyncPrimitives.cmake")
target_link_libraries(${PROJECT_NAME} PRIVATE ORGModuleServices::AsyncPrimitives)
# DCLF's CPU publication graph shares ORGModuleServices' scheduler/runtime; it is linked explicitly and can be exercised
# without a live frame switch.
include(${CMAKE_CURRENT_LIST_DIR}/DclfSceneGraph.cmake)
target_link_libraries(${PROJECT_NAME} PRIVATE DclfSceneGraph)
# The engine's scene writer hooks are SceneWriterFramework's (extern/SceneWriterFramework), shared with every plugin that
# embeds it or installs its standalone DLL. CS's copy is one candidate in its provider election (DCLF::SceneWriter).
include(${CMAKE_SOURCE_DIR}/extern/SceneWriterFramework/cmake/SWFEmbed.cmake)
target_link_libraries(${PROJECT_NAME} PRIVATE swf::embedded)
# The plugin's source glob also finds these two; they are compiled only in their independently testable libraries, without
# the game's PCH.
list(FILTER _cs_dclf_plugin_sources EXCLUDE REGEX "/SceneGraph\.cpp$")
# The CPU cull's frustum kernels and CPU detection: ORGModuleServices' sphere cull. Its kernels get the plugin's floating-point and
# optimisation options, so they build as they did inside the plugin.
include("${CS_ORG_ROOT}/ORGModuleServices/cmake/SphereCull.cmake")
target_compile_options(ORGSphereCull PRIVATE "$<$<CONFIG:DEBUG>:${SC_DEBUG_OPTS}>" "$<$<CONFIG:RELEASE>:${SC_RELEASE_OPTS}>")
target_link_libraries(${PROJECT_NAME} PRIVATE ORGModuleServices::SphereCull)
# The CPU cull's paraboloid and portal kernels (SceneRenderer/Render/Direct/CullSimd.h): each file built for its instruction set alone, without
# the game's PCH (built for the baseline), and chosen at run time by what the CPU supports.
set(_cs_dclf_simd ${CMAKE_SOURCE_DIR}/src/SceneRenderer/Render/Direct)
set_source_files_properties(${_cs_dclf_simd}/CullAvx2.cpp PROPERTIES SKIP_PRECOMPILE_HEADERS ON COMPILE_OPTIONS /arch:AVX2)
set_source_files_properties(${_cs_dclf_simd}/CullAvx512.cpp PROPERTIES SKIP_PRECOMPILE_HEADERS ON COMPILE_OPTIONS /arch:AVX512)
# The presentation blend's kernels (SceneRenderer/Gpu/Blend/Kernels.h), built the same way.
include(${CMAKE_CURRENT_LIST_DIR}/BlendKernels.cmake)
message(STATUS "Drawcall Limit Fix: built")
set_property(TARGET ${PROJECT_NAME} PROPERTY SOURCES ${_cs_dclf_plugin_sources})
