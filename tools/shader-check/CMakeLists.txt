# ShaderCheck: finds SPIR-V that a GPU driver is known to compile wrongly (ShaderCheck.h), and its command line tool, shader-check.
#
#   cmake -S tools/shader-check -B build/shader-check -G Ninja -DCMAKE_BUILD_TYPE=Release \
#       -DCMAKE_TOOLCHAIN_FILE=$VCPKG_ROOT/scripts/buildsystems/vcpkg.cmake
#   cmake --build build/shader-check
#   python tools/shader-check/tests/run_tests.py
#
# SPIRV-Tools comes from BasicRHI's submodule, whose internal headers the library needs. The tool reads the shader store through
# ORGModuleServices, which needs zstd.
cmake_minimum_required(VERSION 3.24)
project(shader-check LANGUAGES C CXX)

set(_extern "${CMAKE_CURRENT_LIST_DIR}/../../extern")
set(_spirv_tools "${_extern}/BasicRHI/third_party/SPIRV-Tools")

if(NOT TARGET SPIRV-Tools-opt)
    set(SPIRV-Headers_SOURCE_DIR "${_extern}/BasicRHI/third_party/SPIRV-Headers")
    set(SPIRV_SKIP_EXECUTABLES ON CACHE BOOL "" FORCE)
    set(SPIRV_SKIP_TESTS ON CACHE BOOL "" FORCE)
    set(SPIRV_WERROR OFF CACHE BOOL "" FORCE)
    set(SPIRV_TOOLS_BUILD_STATIC ON CACHE BOOL "" FORCE)
    set(SKIP_SPIRV_TOOLS_INSTALL ON CACHE BOOL "" FORCE)
    add_subdirectory("${_spirv_tools}" "${CMAKE_CURRENT_BINARY_DIR}/SPIRV-Tools" EXCLUDE_FROM_ALL)
endif()

add_library(ShaderCheck STATIC ShaderCheck.cpp ShaderCheck.h)
target_compile_features(ShaderCheck PUBLIC cxx_std_20)
target_include_directories(ShaderCheck PUBLIC "${CMAKE_CURRENT_LIST_DIR}")
target_include_directories(ShaderCheck SYSTEM PRIVATE "${_spirv_tools}" "${_spirv_tools}/include" "${_extern}/BasicRHI/third_party/SPIRV-Headers/include"
    "$<TARGET_PROPERTY:SPIRV-Tools-opt,BINARY_DIR>/../.." "$<TARGET_PROPERTY:SPIRV-Tools-opt,BINARY_DIR>/../../..")
target_link_libraries(ShaderCheck PRIVATE SPIRV-Tools-opt)

if(PROJECT_IS_TOP_LEVEL)
    include("${_extern}/ORGModuleServices/cmake/ShaderStore.cmake")
    add_executable(shader-check main.cpp)
    target_link_libraries(shader-check PRIVATE ShaderCheck ORGModuleServices::ShaderStore)

    # run_tests.py --driver: what a GPU's driver makes of the test cases.
    find_package(Vulkan QUIET)
    if(Vulkan_FOUND)
        add_executable(driver-oracle tests/driver-oracle.cpp)
        target_compile_features(driver-oracle PRIVATE cxx_std_20)
        target_link_libraries(driver-oracle PRIVATE Vulkan::Vulkan)
    endif()
endif()
