# pulled-source: writes the rewritten form of Lighting, Effect, Water and Particle that the game compiles for most objects, so
# tools/validate-shaders.py can compile it too.
#
#   cmake -S tools/pulled-source -B build/pulled-source -G Ninja -DCMAKE_BUILD_TYPE=Release
#   cmake --build build/pulled-source
#
# The rewrite is the game's own source file, which needs the standard library only.
cmake_minimum_required(VERSION 3.21)
project(pulled-source LANGUAGES CXX)

set(_src "${CMAKE_CURRENT_LIST_DIR}/../../src")

add_executable(
    pulled-source
    main.cpp
    "${_src}/SceneRenderer/Gpu/Pipelines/PulledSource.cpp"
)
target_compile_features(pulled-source PRIVATE cxx_std_20)
target_include_directories(pulled-source PRIVATE "${_src}")
