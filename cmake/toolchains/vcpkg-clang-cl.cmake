# The toolchain of the vcpkg dependencies (cmake/triplets): the project's compiler with the flags vcpkg gives its Windows builds.
include("${CMAKE_CURRENT_LIST_DIR}/clang-cl.cmake")

# vcpkg's helpers name its folder in one of two variables, and neither reaches CMake's compiler checks.
foreach(_cs_root IN ITEMS "${Z_VCPKG_ROOT_DIR}" "${_VCPKG_ROOT_DIR}")
    if(_cs_root)
        set(ENV{CS_VCPKG_ROOT_RESOLVED} "${_cs_root}")
    endif()
endforeach()
include("$ENV{CS_VCPKG_ROOT_RESOLVED}/scripts/toolchains/windows.cmake")
