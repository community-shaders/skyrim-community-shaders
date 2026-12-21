# The presentation blend's kernels (src/SceneRenderer/Gpu/Blend): each file built for its instruction set alone, without the game's PCH
# (built for the baseline), and chosen at run time by what the CPU supports. KernelBody.h keeps FMA contraction off. Shared with the unit test (tests/DrawcallLimitFixCPU).
set(_cs_blend_kernels ${CMAKE_CURRENT_LIST_DIR}/../src/SceneRenderer/Gpu/Blend)
get_filename_component(_cs_blend_kernels ${_cs_blend_kernels} ABSOLUTE)
set_source_files_properties(${_cs_blend_kernels}/KernelsSse.cpp PROPERTIES SKIP_PRECOMPILE_HEADERS ON SKIP_UNITY_BUILD_INCLUSION ON)
set_source_files_properties(${_cs_blend_kernels}/KernelsAvx.cpp PROPERTIES SKIP_PRECOMPILE_HEADERS ON SKIP_UNITY_BUILD_INCLUSION ON COMPILE_OPTIONS /arch:AVX)
set_source_files_properties(${_cs_blend_kernels}/KernelsAvx2.cpp PROPERTIES SKIP_PRECOMPILE_HEADERS ON SKIP_UNITY_BUILD_INCLUSION ON COMPILE_OPTIONS /arch:AVX2)
set_source_files_properties(${_cs_blend_kernels}/KernelsAvx512.cpp PROPERTIES SKIP_PRECOMPILE_HEADERS ON SKIP_UNITY_BUILD_INCLUSION ON COMPILE_OPTIONS /arch:AVX512)
