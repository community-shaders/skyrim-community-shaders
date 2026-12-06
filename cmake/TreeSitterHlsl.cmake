# tree-sitter's runtime (extern/tree-sitter) and the HLSL grammar BasicRenderer uses (extern/tree-sitter-hlsl), built from
# source as one static library. Effects11's DXC rewrites (src/Features/Effects11/ORG/FxRewrite.cpp) parse preset text with it.
# Included by CMakeLists.txt and by tests/FxParseCheck, which has no vcpkg. The grammar is ABI 14, which the runtime still
# loads (TREE_SITTER_MIN_COMPATIBLE_LANGUAGE_VERSION 13).
if(TARGET cs_tree_sitter_hlsl)
    return()
endif()

get_filename_component(_cs_ts_root "${CMAKE_CURRENT_LIST_DIR}/.." ABSOLUTE)
set(_cs_ts_runtime "${_cs_ts_root}/extern/tree-sitter/lib")
set(_cs_ts_grammar "${_cs_ts_root}/extern/tree-sitter-hlsl/src")
if(NOT EXISTS "${_cs_ts_runtime}/src/lib.c" OR NOT EXISTS "${_cs_ts_grammar}/parser.c")
    message(FATAL_ERROR "tree-sitter sources are missing; run: git submodule update --init extern/tree-sitter extern/tree-sitter-hlsl")
endif()

enable_language(C)
add_library(cs_tree_sitter_hlsl STATIC
    "${_cs_ts_runtime}/src/lib.c"
    "${_cs_ts_grammar}/parser.c"
    "${_cs_ts_grammar}/scanner.c")
target_include_directories(cs_tree_sitter_hlsl
    PUBLIC "${_cs_ts_runtime}/include"
    PRIVATE "${_cs_ts_runtime}/src")
# The grammar's own tree_sitter/parser.h, for its two files only.
set_source_files_properties("${_cs_ts_grammar}/parser.c" "${_cs_ts_grammar}/scanner.c"
    PROPERTIES INCLUDE_DIRECTORIES "${_cs_ts_grammar}")
set_target_properties(cs_tree_sitter_hlsl PROPERTIES UNITY_BUILD OFF POSITION_INDEPENDENT_CODE ON)
# Third-party C: no warnings-as-errors, and parser.c's tables are too large for some optimizers' defaults.
if(MSVC)
    target_compile_options(cs_tree_sitter_hlsl PRIVATE /W0 /utf-8 /bigobj)
else()
    target_compile_options(cs_tree_sitter_hlsl PRIVATE -w)
endif()
