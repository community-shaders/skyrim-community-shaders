# The compiler of every build: clang-cl, lld-link and llvm-lib, from one LLVM major version. The presets use it for the
# project and vcpkg-clang-cl.cmake for the dependencies, so both are built by the same compiler: MSVC and Clang return the
# standard library's comparison results differently, and objects from both crash when they share an inline function.
#
# CS_LLVM_DIR (environment) names an LLVM folder, the one holding bin/, to use instead of searching.

# CommonLib's prebuilt bundle has this version too.
set(CS_LLVM_MAJOR 22)

# CMake reads this file again for every compiler check, and a child process keeps the answer in its environment.
if(NOT DEFINED ENV{CS_LLVM_BIN_RESOLVED})
    set(_cs_llvm_dirs)
    if(DEFINED ENV{CS_LLVM_DIR})
        file(TO_CMAKE_PATH "$ENV{CS_LLVM_DIR}" _cs_llvm_dirs)
    else()
        set(_cs_programs_x86 "ProgramFiles(x86)")
        set(_cs_vswhere
            "$ENV{${_cs_programs_x86}}/Microsoft Visual Studio/Installer/vswhere.exe"
        )
        if(EXISTS "${_cs_vswhere}")
            execute_process(
                COMMAND
                    "${_cs_vswhere}" -sort -products * -requires
                    Microsoft.VisualStudio.Component.VC.Llvm.Clang -property
                    installationPath
                OUTPUT_VARIABLE _cs_vs_dirs
                OUTPUT_STRIP_TRAILING_WHITESPACE
            )
            string(REGEX REPLACE "\r?\n" ";" _cs_vs_dirs "${_cs_vs_dirs}")
            foreach(_cs_dir IN LISTS _cs_vs_dirs)
                file(TO_CMAKE_PATH "${_cs_dir}/VC/Tools/Llvm/x64" _cs_dir)
                list(APPEND _cs_llvm_dirs "${_cs_dir}")
            endforeach()
        endif()
        file(TO_CMAKE_PATH "$ENV{ProgramW6432}/LLVM" _cs_dir)
        list(APPEND _cs_llvm_dirs "${_cs_dir}")
    endif()

    set(_cs_llvm_seen "")
    foreach(_cs_dir IN LISTS _cs_llvm_dirs)
        if(
            NOT EXISTS "${_cs_dir}/bin/clang-cl.exe"
            OR NOT EXISTS "${_cs_dir}/bin/lld-link.exe"
        )
            string(
                APPEND _cs_llvm_seen
                "\n  ${_cs_dir}: no bin/clang-cl.exe and bin/lld-link.exe"
            )
            continue()
        endif()
        execute_process(
            COMMAND "${_cs_dir}/bin/clang-cl.exe" --version
            OUTPUT_VARIABLE _cs_llvm_version
        )
        string(
            REGEX MATCH "clang version ([0-9]+)[0-9.]*"
            _cs_llvm_version
            "${_cs_llvm_version}"
        )
        if(CMAKE_MATCH_1 STREQUAL CS_LLVM_MAJOR)
            set(ENV{CS_LLVM_BIN_RESOLVED} "${_cs_dir}/bin")
            break()
        endif()
        string(APPEND _cs_llvm_seen "\n  ${_cs_dir}: ${_cs_llvm_version}")
    endforeach()
    if(NOT DEFINED ENV{CS_LLVM_BIN_RESOLVED})
        message(
            FATAL_ERROR
            "Community Shaders builds with LLVM ${CS_LLVM_MAJOR}, which was not found. Looked at:${_cs_llvm_seen}\n"
            "Install the \"C++ Clang tools for Windows\" component of Visual Studio 2026, or LLVM ${CS_LLVM_MAJOR} from "
            "https://github.com/llvm/llvm-project/releases, and set CS_LLVM_DIR to its folder if it is somewhere else."
        )
    endif()
endif()
set(_cs_llvm_bin "$ENV{CS_LLVM_BIN_RESOLVED}")

set(CMAKE_C_COMPILER "${_cs_llvm_bin}/clang-cl.exe" CACHE FILEPATH "")
set(CMAKE_CXX_COMPILER "${_cs_llvm_bin}/clang-cl.exe" CACHE FILEPATH "")
set(CMAKE_LINKER "${_cs_llvm_bin}/lld-link.exe" CACHE FILEPATH "")
set(CMAKE_AR "${_cs_llvm_bin}/llvm-lib.exe" CACHE FILEPATH "")
