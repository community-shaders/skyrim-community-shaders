# OpenRenderGraph on CS's own Vulkan or D3D12 device (src/RenderGraph).
#
# The libraries are built from the extern/ submodules. To build against local changes to them, point CS_ORG_ROOT at another
# directory with the same side-by-side layout.

# Off builds the Vulkan backend alone; CS_ORG_NATIVE_BACKEND=d3d12 then fails at startup with that reason.
option(
    CS_ORG_D3D12
    "Build BasicRHI's D3D12 backend for CS_ORG_NATIVE_BACKEND=d3d12"
    ON
)
set(CS_ORG_ROOT
    "${CMAKE_SOURCE_DIR}/extern"
    CACHE PATH
    "Directory holding BasicRHI, BasicTelemetry, OpenRenderGraph and volk side by side"
)

set(CS_DXC_RUNTIME_DLLS)

set(_cs_org_missing)
foreach(
    _lib
    IN
    ITEMS OpenRenderGraph BasicRHI BasicTelemetry volk ORGModuleServices
)
    if(NOT EXISTS "${CS_ORG_ROOT}/${_lib}/CMakeLists.txt")
        list(APPEND _cs_org_missing "${_lib}")
    endif()
endforeach()

if(_cs_org_missing)
    message(
        FATAL_ERROR
        "Render graph: ${_cs_org_missing} not found under CS_ORG_ROOT=${CS_ORG_ROOT}; run: git submodule update --init --recursive"
    )
endif()

# PIX and Tracy GPU zones belong to the host. Streamline: CS owns slInit and the evaluates; the device comes up through
# BasicRHI's Streamline support (DeviceCreateInfo::streamlineHost), on the fork's headers and with the
# functions of the module CS loaded.
set(BASICRHI_ENABLE_D3D12 ${CS_ORG_D3D12} CACHE BOOL "" FORCE)
set(BASICRHI_ENABLE_VULKAN ON CACHE BOOL "" FORCE)
set(BASICRHI_ENABLE_STREAMLINE ON CACHE BOOL "" FORCE)
set(BASICRHI_STREAMLINE_HEADERS_DIR
    "${CMAKE_SOURCE_DIR}/extern/Streamline/include"
    CACHE PATH
    ""
    FORCE
)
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
# The check of the frame's waits (org::runtime::NoteLateWait), in the builds that stop on a mismatch.
set(OPENRENDERGRAPH_ENABLE_WAIT_ORDER_CHECK
    ${CS_STOP_ON_MISMATCH}
    CACHE BOOL
    ""
    FORCE
)
# CS links the compiled spdlog library (SPDLOG_COMPILED_LIB); header-only copies would collide.
set(BASICRHI_SPDLOG_TARGET spdlog::spdlog CACHE STRING "" FORCE)
set(OPENRENDERGRAPH_SPDLOG_TARGET spdlog::spdlog CACHE STRING "" FORCE)
set(ORG_ASYNC_STATE_GRAPH_SPDLOG_TARGET spdlog::spdlog CACHE STRING "" FORCE)
set(BASICTELEMETRY_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(BASICTELEMETRY_BUILD_TOOLS OFF CACHE BOOL "" FORCE)
set(BASICTELEMETRY_BUILD_ARTIFACTS OFF CACHE BOOL "" FORCE)
set(OPENRENDERGRAPH_ENABLE_SUBMODULE_FALLBACK ON CACHE BOOL "" FORCE)
set(OPENRENDERGRAPH_FORWARD_BASICRHI_DEP_OPTIONS OFF CACHE BOOL "" FORCE)
# The menu's "Render graph memory" window: CS's imgui::imgui and ImPlot.
set(OPENRENDERGRAPH_ENABLE_MEMORY_UI ON CACHE BOOL "" FORCE)
set(OPENRENDERGRAPH_BUILD_TESTS OFF CACHE BOOL "" FORCE)

add_subdirectory(
    "${CS_ORG_ROOT}/OpenRenderGraph"
    "${CMAKE_BINARY_DIR}/extern/OpenRenderGraph"
    EXCLUDE_FROM_ALL
)

# Runtime SPIR-V compilation (every render-graph shader): ORGModuleServices' content-addressed DXC service. Required.
set(ORG_MODULE_SERVICES_ENABLE_DXC ON CACHE BOOL "" FORCE)
set(ORG_MODULE_SERVICES_ENABLE_VULKAN ON CACHE BOOL "" FORCE)
set(ORG_MODULE_SERVICES_BUILD_TESTS OFF CACHE BOOL "" FORCE)
# The named-slot shader scanner is for hosts of render graph modules, which CS is not.
set(ORG_MODULE_SERVICES_SHADER_SLOTS OFF CACHE BOOL "" FORCE)
# The FX compiler, for Effects11's .fx presets (src/Features/Effects11/Passes/FxRuntime.cpp). Its DXC
# rewrites parse with tree-sitter: the runtime is vcpkg's, the grammar is extern/tree-sitter-hlsl. The grammar is C,
# and CMake wants the language enabled where the plugin links it.
enable_language(C)
find_package(unofficial-tree-sitter CONFIG REQUIRED)
set(ORG_MODULE_SERVICES_FX ON CACHE BOOL "" FORCE)
set(ORG_MODULE_SERVICES_TREE_SITTER_HLSL_DIR
    "${CMAKE_SOURCE_DIR}/extern/tree-sitter-hlsl"
    CACHE PATH
    ""
    FORCE
)
# CS does not use the frame analysis library this builds.
set(ORG_MODULE_SERVICES_FLICKER_SCOPE OFF CACHE BOOL "" FORCE)
add_subdirectory(
    "${CS_ORG_ROOT}/ORGModuleServices"
    "${CMAKE_BINARY_DIR}/extern/ORGModuleServices"
    EXCLUDE_FROM_ALL
)
target_link_libraries(
    ${PROJECT_NAME}
    PRIVATE
        ORGModuleServices::ORGModuleServices
        ORGModuleServices::Host
        ORGModuleServices::Fx
)
# Optimized in Dev-Fast too, since BasicRHI's lowering runs it on every SPIR-V module.
if(SC_DEVFAST_OPTS)
    foreach(_target IN ITEMS SPIRV-Tools-opt SPIRV-Tools-static)
        target_compile_options(${_target} PRIVATE /O2 /Ob2)
    endforeach()
endif()
# OMS's Dear ImGui renderer backend (src/RenderGraph/ImGuiBasicRHI.h is CS's adapter), on CS's imgui::imgui.
set(ORG_MODULE_SERVICES_IMGUI_TARGET "imgui::imgui" CACHE STRING "" FORCE)
include("${CS_ORG_ROOT}/ORGModuleServices/cmake/ImGuiBackend.cmake")
target_link_libraries(${PROJECT_NAME} PRIVATE ORGModuleServices::ImGui)
# OMS's shaders and their includes, which CS compiles at runtime from Data/Shaders/ORGModuleServices; DCLF's cull shaders
# include HzbTest.hlsli by that path. Copied into package/Shaders at configure time, with FidelityFX-LICENSE.txt, so every
# path that ships package/Shaders ships them. The copies are ignored by git.
if(ORG_MODULE_SERVICES_SHADER_DIR)
    file(
        GLOB _oms_pass_shaders
        CONFIGURE_DEPENDS
        "${ORG_MODULE_SERVICES_SHADER_DIR}/*.hlsl"
        "${ORG_MODULE_SERVICES_SHADER_DIR}/*.hlsli"
        "${ORG_MODULE_SERVICES_SHADER_DIR}/*.h"
        "${ORG_MODULE_SERVICES_SHADER_DIR}/*.txt"
    )
    file(
        COPY ${_oms_pass_shaders}
        DESTINATION "${CMAKE_SOURCE_DIR}/package/Shaders/ORGModuleServices"
    )
    set_property(
        DIRECTORY "${CMAKE_SOURCE_DIR}"
        APPEND
        PROPERTY CMAKE_CONFIGURE_DEPENDS ${_oms_pass_shaders}
    )
endif()
# The Vulkan SDK's DXC: it has SPIR-V code generation (the Windows SDK's does not).
# Forward slashes: the install script would read the variable's backslashes as escapes.
file(TO_CMAKE_PATH "$ENV{VULKAN_SDK}" _vulkan_sdk)
if(NOT EXISTS "${_vulkan_sdk}/Bin/dxcompiler.dll")
    message(
        FATAL_ERROR
        "VULKAN_SDK (${_vulkan_sdk}) has no Bin/dxcompiler.dll, without which no shader compiles in game"
    )
endif()
list(APPEND CS_DXC_RUNTIME_DLLS "${_vulkan_sdk}/Bin/dxcompiler.dll")
# The validator that signs shaders for D3D12. Newer SDKs have it inside dxcompiler.dll and ship no dxil.dll.
if(EXISTS "${_vulkan_sdk}/Bin/dxil.dll")
    list(APPEND CS_DXC_RUNTIME_DLLS "${_vulkan_sdk}/Bin/dxil.dll")
endif()

target_link_libraries(
    ${PROJECT_NAME}
    PRIVATE
        OpenRenderGraph::OpenRenderGraph
        OpenRenderGraph::MemoryUI
        BasicRHI::BasicRHI
)
if(CS_ORG_MEMCHECK)
    target_link_libraries(${PROJECT_NAME} PRIVATE BasicRHI::MemCheck)
endif()
# Unbounded lock-free queues (tbb::concurrent_queue): the render graph's compute submitter. Static, as CS's scheduler's.
if(NOT TARGET TBB::tbb)
    find_package(TBB CONFIG REQUIRED)
endif()
target_link_libraries(${PROJECT_NAME} PRIVATE TBB::tbb)
# CS's executor (src/RenderGraph/Async/Lanes.h): the frame's lanes, graph and program builds, and DCLF's jobs run on it. The scheduler
# under it is SSETaskSchedulingFramework's (extern/SSETaskSchedulingFramework), shared with every plugin that uses the framework and with
# Skyrim's job lists. CS's copy is one candidate in its provider election (Scheduling::TaskFramework). It is built on OMS's
# TbbScheduler, which ORGModuleServices defines above.
include(
    ${CMAKE_SOURCE_DIR}/extern/SSETaskSchedulingFramework/cmake/TSFEmbed.cmake
)
target_link_libraries(
    ${PROJECT_NAME}
    PRIVATE ORGModuleServices::AsyncScheduler tsf::embedded
)
if(CS_ORG_D3D12)
    # d3d12.h and the DXGI headers of the DirectX-Headers package come with BasicRHI (Microsoft::DirectX-Headers).
    target_compile_definitions(${PROJECT_NAME} PRIVATE CS_ORG_HAS_D3D12=1)
    target_link_libraries(${PROJECT_NAME} PRIVATE d3d12 dxgi)

    # The DirectX 12 Agility SDK's runtime (cmake/ports/directx12-agility), shipped in SKSE/Plugins/CommunityShaders/D3D12. Native
    # DirectX 12 loads it through a device factory when Windows' own D3D12 runtime has no enhanced barriers (Windows 10); see
    # src/RenderGraph/Native/D3D12Device.cpp.
    # Copied beside the build.
    set(CS_D3D12_AGILITY_DLL "${CMAKE_BINARY_DIR}/D3D12Agility/D3D12Core.dll")
    set(CS_D3D12_AGILITY_LICENSE
        "${CMAKE_BINARY_DIR}/D3D12Agility/d3d12-agility.license.txt"
    )
    set(_vcpkg_packages "${VCPKG_INSTALLED_DIR}/${VCPKG_TARGET_TRIPLET}")
    file(MAKE_DIRECTORY "${CMAKE_BINARY_DIR}/D3D12Agility")
    file(
        COPY_FILE "${_vcpkg_packages}/bin/D3D12Core.dll"
        "${CS_D3D12_AGILITY_DLL}"
        ONLY_IF_DIFFERENT
    )
    file(
        COPY_FILE "${_vcpkg_packages}/share/directx12-agility/copyright"
        "${CS_D3D12_AGILITY_LICENSE}"
        ONLY_IF_DIFFERENT
    )
endif()
# D3D11On12's header brings the Windows SDK's d3d12.h, which clashes with DirectX-Headers' in a unity batch.
# In EngineMirrors.cpp, volk must come before any Vulkan header, which a batch cannot promise.
set_source_files_properties(
    ${CMAKE_CURRENT_SOURCE_DIR}/src/EnginePorts/Tripwire/ForeignDraws/SideDeviceD3D12.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/EnginePorts/Tripwire/ForeignDraws/EngineMirrors.cpp
    PROPERTIES SKIP_UNITY_BUILD_INCLUSION ON
)
# Debug info in the render-graph libraries, so hang and crash dumps name their frames and locals (they build without it).
foreach(_org_target IN ITEMS OpenRenderGraph BasicRHI)
    target_compile_options(${_org_target} PRIVATE ${SC_DEBUG_INFO})
endforeach()

message(STATUS "Render graph: OpenRenderGraph from ${CS_ORG_ROOT}")

include("${CS_ORG_ROOT}/ORGModuleServices/cmake/AsyncPrimitives.cmake")
target_link_libraries(
    ${PROJECT_NAME}
    PRIVATE ORGModuleServices::AsyncPrimitives
)
# DCLF's CPU publication graph (src/SceneRenderer/Runtime/SceneGraph.h).
include("${CS_ORG_ROOT}/ORGModuleServices/cmake/AsyncStateGraph.cmake")
target_link_libraries(
    ${PROJECT_NAME}
    PRIVATE ORGModuleServices::AsyncStateGraph
)
# The engine's scene writer hooks are SceneWriterFramework's (extern/SceneWriterFramework), shared with every plugin that
# embeds it or installs its standalone DLL. CS's copy is one candidate in its provider election (DCLF::SceneWriter).
include(${CMAKE_SOURCE_DIR}/extern/SceneWriterFramework/cmake/SWFEmbed.cmake)
target_link_libraries(${PROJECT_NAME} PRIVATE swf::embedded)
# The CPU cull's frustum kernels and CPU detection: ORGModuleServices' sphere cull. Its kernels get the plugin's floating-point and
# optimisation options, so they build as they did inside the plugin.
include("${CS_ORG_ROOT}/ORGModuleServices/cmake/SphereCull.cmake")
target_compile_options(
    ORGSphereCull
    PRIVATE
        "$<$<CONFIG:DEBUG>:${SC_DEBUG_OPTS}>"
        "$<$<CONFIG:RELEASE>:${SC_RELEASE_OPTS}>"
)
target_link_libraries(${PROJECT_NAME} PRIVATE ORGModuleServices::SphereCull)
# The CPU cull's paraboloid and portal kernels.
include(${CMAKE_CURRENT_LIST_DIR}/CullKernels.cmake)
# The presentation blend's kernels (SceneRenderer/Gpu/Blend/Kernels.h), built the same way.
include(${CMAKE_CURRENT_LIST_DIR}/BlendKernels.cmake)
