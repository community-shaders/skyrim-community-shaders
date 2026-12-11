# FlickerScope's CPU gates (src/FlickerScope/Core.cpp) as a test, and an offline replay of a run's feature dump.
#
#   cmake -S tests/FlickerScopeCore -B build/FlickerScopeCore
#   cmake --build build/FlickerScopeCore --config Release
#   ctest --test-dir build/FlickerScopeCore -C Release
#   build/FlickerScopeCore/Release/flickerscope-core.exe --replay <run>/flickerscope/<name>/features.bin
cmake_minimum_required(VERSION 3.21)
project(FlickerScopeCore LANGUAGES CXX)
enable_testing()

get_filename_component(_cs_root "${CMAKE_CURRENT_LIST_DIR}/../.." ABSOLUTE)

add_executable(flickerscope-core "${CMAKE_CURRENT_LIST_DIR}/CoreTests.cpp" "${_cs_root}/src/FlickerScope/Core.cpp")
target_compile_features(flickerscope-core PRIVATE cxx_std_23)
target_include_directories(flickerscope-core PRIVATE "${_cs_root}/src")
if(MSVC)
    target_compile_options(flickerscope-core PRIVATE /W4 /WX /permissive- /utf-8 /EHsc)
endif()

add_test(NAME FlickerScopeCore.gates COMMAND flickerscope-core)
