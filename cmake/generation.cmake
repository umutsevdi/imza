# Build-time code generation: the two Python generators and the
# Tree-sitter grammar library. Included from the root CMakeLists.txt.

find_package(Python3 3.10 REQUIRED COMPONENTS Interpreter)
set(TREE_SITTER_GENERATOR
    "${CMAKE_CURRENT_SOURCE_DIR}/scripts/generate_tree_sitter.py")
set(TREE_SITTER_VENDOR_DIR
    "${CMAKE_CURRENT_SOURCE_DIR}/vendor/tree-sitter")
set(TREE_SITTER_GENERATED_DIR
    "${CMAKE_CURRENT_BINARY_DIR}/generated")
file(GLOB IMZA_TS_QUERY_SOURCES CONFIGURE_DEPENDS
    "${TREE_SITTER_VENDOR_DIR}/*/queries/highlights.scm")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    "${TREE_SITTER_GENERATOR}"
    "${CMAKE_CURRENT_SOURCE_DIR}/scripts/_codegen.py"
    "${CMAKE_CURRENT_SOURCE_DIR}/.gitmodules"
    ${IMZA_TS_QUERY_SOURCES})
# One invocation for both modes: --disabled drops vendor validation and
# emits empty registries, so no grammar lookup ever matches.
set(IMZA_TS_GENERATOR_ARGS
    --root "${TREE_SITTER_VENDOR_DIR}"
    --output "${TREE_SITTER_GENERATED_DIR}"
)
if(NOT IMZA_TREE_SITTER)
    list(APPEND IMZA_TS_GENERATOR_ARGS --disabled)
endif()
execute_process(
    COMMAND
        "${Python3_EXECUTABLE}"
        "${TREE_SITTER_GENERATOR}"
        ${IMZA_TS_GENERATOR_ARGS}
    COMMAND_ERROR_IS_FATAL ANY
)
include("${TREE_SITTER_GENERATED_DIR}/tree_sitter_sources.cmake")

set(PROMPTS_GENERATED_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated")
file(GLOB IMZA_PROMPT_SOURCES CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/misc/prompts/*.md")
set(IMZA_BANNER_SOURCE "${CMAKE_CURRENT_SOURCE_DIR}/misc/banner.txt")
set(IMZA_MCP_CATALOG_SOURCE "${CMAKE_CURRENT_SOURCE_DIR}/misc/mcp_catalog.json")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/scripts/generate_prompts.py"
    "${CMAKE_CURRENT_SOURCE_DIR}/scripts/_codegen.py"
    ${IMZA_PROMPT_SOURCES}
    "${IMZA_BANNER_SOURCE}"
    "${IMZA_MCP_CATALOG_SOURCE}")
execute_process(
    COMMAND
        "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/scripts/generate_prompts.py"
        --source "${CMAKE_CURRENT_SOURCE_DIR}/misc/prompts"
        --banner "${IMZA_BANNER_SOURCE}"
        --catalog "${IMZA_MCP_CATALOG_SOURCE}"
        --output "${PROMPTS_GENERATED_DIR}"
    COMMAND_ERROR_IS_FATAL ANY
)

# The core runtime is required in both modes: ts_query.h's inline helpers
# reference the tree-sitter API even when no grammar is built.
if(NOT EXISTS "${TREE_SITTER_VENDOR_DIR}/core/CMakeLists.txt")
    message(FATAL_ERROR
        "Tree-sitter runtime is missing. "
        "Run: git submodule update --init vendor/tree-sitter/core. "
        "Grammars may be skipped with -DIMZA_TREE_SITTER=OFF, but the "
        "core runtime is always compiled in.")
endif()
add_subdirectory("${TREE_SITTER_VENDOR_DIR}/core"
    "${CMAKE_CURRENT_BINARY_DIR}/tree-sitter-core" EXCLUDE_FROM_ALL)
if(IMZA_TREE_SITTER)
    add_library(imza_tree_sitter_grammars STATIC
        ${IMZA_TREE_SITTER_GRAMMAR_SOURCES})
    get_target_property(TREE_SITTER_GRAMMAR_SOURCES
        imza_tree_sitter_grammars SOURCES)
    foreach(source IN LISTS TREE_SITTER_GRAMMAR_SOURCES)
        get_filename_component(source_directory "${source}" DIRECTORY)
        set_property(SOURCE "${source}" APPEND PROPERTY
            INCLUDE_DIRECTORIES "${source_directory}")
    endforeach()
    imza_quiet(imza_tree_sitter_grammars)
    target_link_libraries(imza_tree_sitter_grammars PUBLIC tree-sitter)
else()
    # Interface-only: consumers still see tree-sitter's headers and link
    # its symbols, which ts_query.h references even with no grammar.
    add_library(imza_tree_sitter_grammars INTERFACE)
    target_link_libraries(imza_tree_sitter_grammars INTERFACE tree-sitter)
endif()

