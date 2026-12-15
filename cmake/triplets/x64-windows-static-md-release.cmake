set(VCPKG_TARGET_ARCHITECTURE x64)
set(VCPKG_CRT_LINKAGE dynamic)
set(VCPKG_LIBRARY_LINKAGE static)
set(VCPKG_BUILD_TYPE release)

set(VCPKG_CHAINLOAD_TOOLCHAIN_FILE "${CMAKE_CURRENT_LIST_DIR}/../toolchains/vcpkg-clang-cl.cmake")
# vcpkg leaves the Visual Studio environment out when a triplet names a toolchain file.
set(VCPKG_LOAD_VCVARS_ENV ON)
# The compiler itself is already part of each package's hash.
set(VCPKG_ENV_PASSTHROUGH_UNTRACKED CS_LLVM_DIR)
