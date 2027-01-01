set(VCPKG_TARGET_ARCHITECTURE x64)
set(VCPKG_CRT_LINKAGE dynamic)
set(VCPKG_LIBRARY_LINKAGE static)
set(VCPKG_BUILD_TYPE release)

set(VCPKG_CHAINLOAD_TOOLCHAIN_FILE
    "${CMAKE_CURRENT_LIST_DIR}/../toolchains/vcpkg-clang-cl.cmake"
)
# vcpkg leaves the Visual Studio environment out when a triplet names a toolchain file.
set(VCPKG_LOAD_VCVARS_ENV ON)
# Set by BuildRelease.bat for ALL-VS2022. Part of the packages' hash, so those built with another Visual Studio are not reused.
set(VCPKG_ENV_PASSTHROUGH VCPKG_VISUAL_STUDIO_PATH)
# The compiler itself is already part of each package's hash.
set(VCPKG_ENV_PASSTHROUGH_UNTRACKED CS_LLVM_DIR)

if(PORT STREQUAL "directxtex")
    # Clang's OpenMP runtime (libomp140.x86_64.dll) is not in the Visual C++ redistributable, so the plugin must not import it.
    list(APPEND VCPKG_CMAKE_CONFIGURE_OPTIONS -DBC_USE_OPENMP=OFF)
endif()
