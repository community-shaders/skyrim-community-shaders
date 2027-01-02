cmake_minimum_required(VERSION 3.21)
project(DclfCpuTests LANGUAGES CXX)
enable_testing()
# The tests assert in every configuration.
foreach(
    flags
    CMAKE_CXX_FLAGS_RELEASE
    CMAKE_CXX_FLAGS_RELWITHDEBINFO
    CMAKE_CXX_FLAGS_MINSIZEREL
)
    string(REGEX REPLACE "[/-]DNDEBUG" "" ${flags} "${${flags}}")
endforeach()
# From a build's vcpkg tree: configure with
# -DCMAKE_PREFIX_PATH=<build>/vcpkg_installed/x64-windows-static-md-release.
find_package(unordered_dense CONFIG REQUIRED)
find_package(fmt CONFIG REQUIRED)
function(dclf_test name source)
    add_executable(${name} ${source})
    target_compile_features(${name} PRIVATE cxx_std_23)
    target_include_directories(
        ${name}
        PRIVATE
            ../../src
            ../../extern/ORGModuleServices/include
            ../../extern/OpenRenderGraph/include
    )
    target_link_libraries(${name} PRIVATE unordered_dense::unordered_dense)
    add_test(NAME ${name} COMMAND ${name})
endfunction()
# The scheduler's tests are OMS's (extern/ORGModuleServices/tests/Async/TbbSchedulerTests.cpp) and SSETaskSchedulingFramework's.
dclf_test(DclfWaterPassesTests WaterPassesTests.cpp)
dclf_test(DclfWadingStampsTests WadingStampsTests.cpp)
dclf_test(DclfPortalProgramModelTests PortalProgramModelTests.cpp)
dclf_test(DclfPortalBytecodeTests PortalBytecodeTests.cpp)
dclf_test(DclfStreamingPolicyTests StreamingPolicyTests.cpp)
target_compile_definitions(DclfStreamingPolicyTests PRIVATE NOMINMAX)
dclf_test(DclfTextureFeedbackTests TextureFeedbackTests.cpp)
dclf_test(AlignTests AlignTests.cpp)
dclf_test(DclfCppExceptionTests CppExceptionTests.cpp)
dclf_test(DclfSkinIndicesTests SkinIndicesTests.cpp)
dclf_test(DclfCommonDefinesTests CommonDefinesTests.cpp)
dclf_test(DclfActorValuesTests ActorValuesTests.cpp)
dclf_test(AdoptedSettingCellTests AdoptedSettingCellTests.cpp)
dclf_test(DclfSceneTreeTests SceneTreeTests.cpp)
dclf_test(DclfSceneWritesTests SceneWritesTests.cpp)
dclf_test(DclfObjectRecordsTests ObjectRecordsTests.cpp)
dclf_test(DclfHookStateTests HookStateTests.cpp)
dclf_test(DclfSceneStepsTests SceneStepsTests.cpp)
dclf_test(DclfLeasedPlaceTests LeasedPlaceTests.cpp)
dclf_test(DclfMovedBuffersTests MovedBuffersTests.cpp)
dclf_test(DclfTableSizesTests TableSizesTests.cpp)
dclf_test(DclfBoneRowsTests BoneRowsTests.cpp)
dclf_test(DclfScatterRunsTests ScatterRunsTests.cpp)
dclf_test(DclfNamedRowsTests NamedRowsTests.cpp)
dclf_test(DclfSharedCountTests SharedCountTests.cpp)
dclf_test(DclfKeyedSnapshotsTests KeyedSnapshotsTests.cpp)
dclf_test(DclfLoadedCaptureTests LoadedCaptureTests.cpp)
dclf_test(DclfHiddenSweepTests HiddenSweepTests.cpp)
dclf_test(DclfHeldBindingTests HeldBindingTests.cpp)
dclf_test(DclfMapHideTests MapHideTests.cpp)
dclf_test(DclfMeshHoldersTests MeshHoldersTests.cpp)
dclf_test(DclfArmedRegionsTests ArmedRegionsTests.cpp)
dclf_test(VersionHoldsTests VersionHoldsTests.cpp)
dclf_test(LightAttachGateTests LightAttachGateTests.cpp)
dclf_test(SnapshotEventsTests SnapshotEventsTests.cpp)
dclf_test(DeferredFreesTests DeferredFreesTests.cpp)
dclf_test(DclfTexcoordFollowTests TexcoordFollowTests.cpp)
dclf_test(DclfFollowedWritesTests FollowedWritesTests.cpp)
dclf_test(DclfIndexContentsTests IndexContentsTests.cpp)
dclf_test(DclfSourceRewriteTests SourceRewriteTests.cpp)
target_sources(
    DclfSourceRewriteTests
    PRIVATE
        ../../src/SceneRenderer/Gpu/Pipelines/FrameSource.cpp
        ../../src/SceneRenderer/Gpu/Pipelines/PulledSource.cpp
)
dclf_test(BuildKeyTests BuildKeyTests.cpp)
dclf_test(DclfRayBudgetTests RayBudgetTests.cpp)
dclf_test(DclfChangeOrderTests ChangeOrderTests.cpp)
dclf_test(DclfLodFadeTests LodFadeTests.cpp)
dclf_test(DclfLodEndsTests LodEndsTests.cpp)
# The fade update's port against the shader's own text, built as C++: its inout and out parameters become references, and its includes go.
set(_fade_shader "")
foreach(
    _file
    "package/Shaders/SceneRenderer/FadeRows.hlsli"
    "package/Shaders/SceneRenderer/FadeRoots.hlsli"
    "features/Drawcall Limit Fix/Shaders/DrawcallLimitFix/Features/Fades/FadeUpdate.hlsli"
)
    set(_path "${CMAKE_CURRENT_SOURCE_DIR}/../../${_file}")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_path}")
    file(READ "${_path}" _text)
    string(REGEX REPLACE "#include[^\n]*" "" _text "${_text}")
    string(
        REGEX REPLACE "([(,] ?)(inout|out) ([A-Za-z0-9_]+) "
        "\\1\\3& "
        _text
        "${_text}"
    )
    string(APPEND _fade_shader "${_text}\n")
endforeach()
file(
    WRITE "${CMAKE_CURRENT_BINARY_DIR}/shaders/FadeUpdateShader.h"
    "${_fade_shader}"
)
dclf_test(DclfFadeUpdateTests FadeUpdateTests.cpp)
target_sources(
    DclfFadeUpdateTests
    PRIVATE ../../src/Features/DrawcallLimitFix/Features/Fades/FadeUpdate.cpp
)
target_include_directories(
    DclfFadeUpdateTests
    PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/shaders"
)
dclf_test(DclfNearestLightsTests NearestLightsTests.cpp)
dclf_test(CameraAnglesTests CameraAnglesTests.cpp)
dclf_test(DclfRecordLatchTests RecordLatchTests.cpp)
dclf_test(DclfRecordingIndexTests RecordingIndexTests.cpp)
# What late look turns the drawn camera by.
dclf_test(LookMathTests LookMathTests.cpp)
dclf_test(DueMenuTests DueMenuTests.cpp)
dclf_test(UiCommandTests UiCommandTests.cpp)
dclf_test(DisplacementSlotsTests DisplacementSlotsTests.cpp)
dclf_test(HistoryResetTests HistoryResetTests.cpp)
dclf_test(SlotParityTests SlotParityTests.cpp)
dclf_test(ParkGateTests ParkGateTests.cpp)
dclf_test(ClockSourceTests ClockSourceTests.cpp)
dclf_test(SeqlockTests SeqlockTests.cpp)
dclf_test(CursorClipTests CursorClipTests.cpp)
target_compile_definitions(CursorClipTests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
target_link_libraries(CursorClipTests PRIVATE user32)
dclf_test(CloudCaptureWindowTests CloudCaptureWindowTests.cpp)
dclf_test(SkyModesTests SkyModesTests.cpp)
if(WIN32)
    # Which files an Effects11 preset may name.
    dclf_test(PresetPathTests PresetPathTests.cpp)
    dclf_test(DclfSceneMirrorTests SceneMirrorTests.cpp)
    target_include_directories(DclfSceneMirrorTests BEFORE PRIVATE Stubs)
    target_compile_definitions(DclfSceneMirrorTests PRIVATE NOMINMAX)
    target_link_libraries(DclfSceneMirrorTests PRIVATE fmt::fmt-header-only)
    # The presentation blend's kernels, each instruction set the CPU has against the scalar reference.
    include(../../cmake/BlendKernels.cmake)
    include(../../extern/ORGModuleServices/cmake/SphereCull.cmake)
    dclf_test(DclfBlendKernelTests BlendKernelTests.cpp)
    target_sources(
        DclfBlendKernelTests
        PRIVATE
            ${_cs_blend_kernels}/Reference.cpp
            ${_cs_blend_kernels}/KernelsSse.cpp
            ${_cs_blend_kernels}/KernelsAvx.cpp
            ${_cs_blend_kernels}/KernelsAvx512.cpp
    )
    target_link_libraries(
        DclfBlendKernelTests
        PRIVATE ORGModuleServices::SphereCull
    )
    # The CPU cull's wide kernels, each instruction set the CPU has against the scalar form.
    include(../../cmake/CullKernels.cmake)
    dclf_test(DclfCullKernelsTests CullKernelsTests.cpp)
    dclf_test(DclfPortalProgramsCpuTests PortalProgramsCpuTests.cpp)
    target_sources(
        DclfPortalProgramsCpuTests
        PRIVATE
            ../../src/Features/DrawcallLimitFix/Features/Portals/PortalProgramsCpu.cpp
    )
    foreach(target DclfCullKernelsTests DclfPortalProgramsCpuTests)
        target_sources(
            ${target}
            PRIVATE
                ${_cs_cull_kernels}/CullAvx2.cpp
                ${_cs_cull_kernels}/CullAvx512.cpp
        )
        target_link_libraries(${target} PRIVATE ORGModuleServices::SphereCull)
    endforeach()
endif()
