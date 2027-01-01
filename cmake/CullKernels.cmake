# The CPU cull's paraboloid and portal kernels (src/SceneRenderer/Render/Direct/CullSimd.h): each file built for its instruction set alone,
# without the game's PCH (built for the baseline), and chosen at run time by what the CPU supports. Shared with the unit tests
# (tests/DrawcallLimitFixCPU).
set(_cs_cull_kernels
    ${CMAKE_CURRENT_LIST_DIR}/../src/SceneRenderer/Render/Direct
)
get_filename_component(_cs_cull_kernels ${_cs_cull_kernels} ABSOLUTE)
set_source_files_properties(
    ${_cs_cull_kernels}/CullAvx2.cpp
    PROPERTIES SKIP_PRECOMPILE_HEADERS ON COMPILE_OPTIONS /arch:AVX2
)
set_source_files_properties(
    ${_cs_cull_kernels}/CullAvx512.cpp
    PROPERTIES SKIP_PRECOMPILE_HEADERS ON COMPILE_OPTIONS /arch:AVX512
)
