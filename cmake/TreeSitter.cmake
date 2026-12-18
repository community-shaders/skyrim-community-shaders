# tree-sitter's runtime (extern/tree-sitter), built from source as unofficial::tree-sitter::tree-sitter, the target the vcpkg
# port names. ORGModuleServices' FX compiler links it, and compiles the HLSL grammar (extern/tree-sitter-hlsl) itself
# (ORG_MODULE_SERVICES_TREE_SITTER_HLSL_DIR). Include it before ORGModuleServices. The grammar is ABI 14, which the runtime
# still loads (TREE_SITTER_MIN_COMPATIBLE_LANGUAGE_VERSION 13).
if(TARGET unofficial::tree-sitter::tree-sitter)
    return()
endif()

get_filename_component(_cs_ts_root "${CMAKE_CURRENT_LIST_DIR}/.." ABSOLUTE)
set(_cs_ts_runtime "${_cs_ts_root}/extern/tree-sitter/lib")
if(NOT EXISTS "${_cs_ts_runtime}/src/lib.c" OR NOT EXISTS "${_cs_ts_root}/extern/tree-sitter-hlsl/src/parser.c")
    message(FATAL_ERROR "tree-sitter sources are missing; run: git submodule update --init extern/tree-sitter extern/tree-sitter-hlsl")
endif()

enable_language(C)
add_library(cs_tree_sitter STATIC "${_cs_ts_runtime}/src/lib.c")
add_library(unofficial::tree-sitter::tree-sitter ALIAS cs_tree_sitter)
target_include_directories(cs_tree_sitter
    PUBLIC "${_cs_ts_runtime}/include"
    PRIVATE "${_cs_ts_runtime}/src")
set_target_properties(cs_tree_sitter PROPERTIES UNITY_BUILD OFF POSITION_INDEPENDENT_CODE ON)
# Third-party C: no warnings-as-errors.
if(MSVC)
    target_compile_options(cs_tree_sitter PRIVATE /W0 /utf-8)
else()
    target_compile_options(cs_tree_sitter PRIVATE -w)
endif()
