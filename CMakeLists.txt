cmake_minimum_required(VERSION 3.31)
set(CMAKE_POLICY_VERSION_MINIMUM 3.5)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
project(
    imza
    VERSION 0.8.2
    HOMEPAGE_URL "https://imza.run"
    LANGUAGES C CXX
)
include(GNUInstallDirs)
# Windows installs flatten to the prefix root: {app} IS the layout.
if(WIN32)
    set(CMAKE_INSTALL_BINDIR ".")
    set(CMAKE_INSTALL_DOCDIR ".")
endif()
set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
if(MSVC)
    add_compile_options(/W4 /utf-8)
else()
    add_compile_options(-Wall -Wextra)
    if (CMAKE_BUILD_TYPE STREQUAL "Debug")
        add_compile_options(-g -Og -Wpedantic)
    else()
        add_compile_options(-O3)
    endif()
endif()
# windows.h min/max macros and wingdi.h's ERROR collide with std:: and
# enum names unless suppressed.
if(WIN32)
    add_compile_definitions(NOMINMAX WIN32_LEAN_AND_MEAN NOGDI)
endif()
if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE "Debug")
endif()
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/$<IF:$<CONFIG:Debug>,debug,release>)
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/$<IF:$<CONFIG:Debug>,debug,release>)

option(IMZA_BUILD_TESTS "Build and run tests" YES)
option(IMZA_PACKAGE "Package the executable" YES)
option(IMZA_STATIC_RUNTIME "Statically link the C++ runtime" OFF)
message(STATUS "imza v${PROJECT_VERSION} (tests=${IMZA_BUILD_TESTS}"
    " package=${IMZA_PACKAGE} type=${CMAKE_BUILD_TYPE}"
    " static-runtime=${IMZA_STATIC_RUNTIME})")

# Vendored precompiled deps are not built with -fPIC.
set(BUILD_SHARED_LIBS OFF)

function(imza_target name)
    add_library(${name} ${ARGN})
    target_include_directories(${name} PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/include
    )
endfunction()

# Vendored C predates the warning bar.
function(imza_quiet name)
    if(MSVC)
        target_compile_options(${name} PRIVATE /w)
    else()
        target_compile_options(${name} PRIVATE -w)
    endif()
endfunction()

# Sources printing the version banner read it at compile time.
set(IMZA_VERSIONED_SOURCES
    src/protocols/mcp.cpp
    src/providers/catalog.cpp
    src/ui/status_line.cpp
    src/ui/app.cpp
    src/app/cli.cpp
    src/acp/protocol.cpp
)
set_source_files_properties(${IMZA_VERSIONED_SOURCES} PROPERTIES
    COMPILE_DEFINITIONS IMZA_VERSION="${PROJECT_VERSION}"
)

include(FetchContent)
if(WIN32)
    set(BUILD_CURL_EXE OFF CACHE BOOL "" FORCE)
    set(BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
    set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
    set(BUILD_TESTING OFF CACHE BOOL "" FORCE)
    set(CURL_USE_SCHANNEL ON CACHE BOOL "" FORCE)
    set(CURL_USE_OPENSSL OFF CACHE BOOL "" FORCE)
    set(CURL_ZLIB OFF CACHE BOOL "" FORCE)
    set(CURL_BROTLI OFF CACHE BOOL "" FORCE)
    set(CURL_ZSTD OFF CACHE BOOL "" FORCE)
    set(USE_LIBIDN2 OFF CACHE BOOL "" FORCE)
    set(USE_NGHTTP2 OFF CACHE BOOL "" FORCE)
    set(CURL_USE_LIBPSL OFF CACHE BOOL "" FORCE)
    set(CURL_DISABLE_LDAP ON CACHE BOOL "" FORCE)
    set(CURL_DISABLE_LDAPS ON CACHE BOOL "" FORCE)
    FetchContent_Declare(curl
        GIT_REPOSITORY https://github.com/curl/curl.git
        GIT_TAG curl-8_22_0
        GIT_SHALLOW TRUE
        EXCLUDE_FROM_ALL
    )
    FetchContent_MakeAvailable(curl)
else()
    find_package(CURL REQUIRED)
endif()

# ---- Dependencies ----
set(FTXUI_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(FTXUI_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(FTXUI_BUILD_DOCS OFF CACHE BOOL "" FORCE)
set(FTXUI_ENABLE_INSTALL OFF CACHE BOOL "" FORCE)
FetchContent_Declare(
    ftxui
    GIT_REPOSITORY https://github.com/ArthurSonzogni/ftxui
    GIT_TAG v7.0.3
    EXCLUDE_FROM_ALL
)
FetchContent_MakeAvailable(ftxui)

set(CLI11_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(CLI11_BUILD_DOCS OFF CACHE BOOL "" FORCE)
set(CLI11_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(CLI11_PRECOMPILED ON CACHE BOOL "" FORCE)
FetchContent_Declare(
    cli11
    GIT_REPOSITORY https://github.com/CLIUtils/CLI11.git
    GIT_TAG        v2.7.2
    EXCLUDE_FROM_ALL
)

FetchContent_Declare(
    glaze
    GIT_REPOSITORY https://github.com/stephenberry/glaze.git
    GIT_TAG        v5.7.1
    EXCLUDE_FROM_ALL
)

FetchContent_Declare(
    lua
    GIT_REPOSITORY https://github.com/lua/lua.git
    GIT_TAG        v5.4.9
    EXCLUDE_FROM_ALL
)

FetchContent_Declare(
    doctest
    GIT_REPOSITORY https://github.com/doctest/doctest.git
    GIT_TAG v2.4.12
    EXCLUDE_FROM_ALL
)

set(CMARK_STATIC ON CACHE BOOL "" FORCE)
set(CMARK_SHARED OFF CACHE BOOL "" FORCE)
set(CMARK_TESTS OFF CACHE BOOL "Disable cmark-gfm tests" FORCE)
FetchContent_Declare(
    cmarkgfm
    GIT_REPOSITORY https://github.com/github/cmark-gfm.git
    GIT_TAG 0.29.0.gfm.13
    EXCLUDE_FROM_ALL
)
FetchContent_MakeAvailable(glaze cmarkgfm cli11)
FetchContent_MakeAvailable(lua)
if(IMZA_BUILD_TESTS)
    FetchContent_MakeAvailable(doctest)
endif()

# cmark-gfm static linkage requires these wherever markdown is touched.
add_library(imza_cmark INTERFACE)
target_include_directories(imza_cmark INTERFACE
    ${cmarkgfm_SOURCE_DIR}/src
    ${cmarkgfm_BINARY_DIR}/src
    ${cmarkgfm_SOURCE_DIR}/extensions
)
target_compile_definitions(imza_cmark INTERFACE
    CMARK_GFM_STATIC_DEFINE
    CMARK_GFM_EXTENSIONS_STATIC_DEFINE
)

add_library(imza_lua STATIC ${lua_SOURCE_DIR}/onelua.c)
target_compile_definitions(imza_lua PRIVATE MAKE_LIB)
target_include_directories(imza_lua PUBLIC ${lua_SOURCE_DIR})
imza_quiet(imza_lua)
target_compile_options(imza_lua PRIVATE $<$<NOT:$<CONFIG:Debug>>:-O2>)

find_package(Python3 3.10 REQUIRED COMPONENTS Interpreter)
set(TREE_SITTER_GENERATOR
    "${CMAKE_CURRENT_SOURCE_DIR}/scripts/generate_tree_sitter.py")
set(TREE_SITTER_VENDOR_DIR
    "${CMAKE_CURRENT_SOURCE_DIR}/vendor/tree-sitter")
set(TREE_SITTER_GENERATED_DIR
    "${CMAKE_CURRENT_BINARY_DIR}/generated")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    "${TREE_SITTER_GENERATOR}"
    "${CMAKE_CURRENT_SOURCE_DIR}/.gitmodules")
execute_process(
    COMMAND
        "${Python3_EXECUTABLE}"
        "${TREE_SITTER_GENERATOR}"
        --root "${TREE_SITTER_VENDOR_DIR}"
        --output "${TREE_SITTER_GENERATED_DIR}"
    COMMAND_ERROR_IS_FATAL ANY
)
include("${TREE_SITTER_GENERATED_DIR}/tree_sitter_sources.cmake")

set(PROMPTS_GENERATED_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated")
file(GLOB IMZA_PROMPT_SOURCES "${CMAKE_CURRENT_SOURCE_DIR}/misc/prompts/*.md")
set(IMZA_BANNER_SOURCE "${CMAKE_CURRENT_SOURCE_DIR}/misc/banner.txt")
set(IMZA_MCP_CATALOG_SOURCE "${CMAKE_CURRENT_SOURCE_DIR}/misc/mcp_catalog.json")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/scripts/generate_prompts.py"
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

add_subdirectory("${TREE_SITTER_VENDOR_DIR}/core"
    "${CMAKE_CURRENT_BINARY_DIR}/tree-sitter-core" EXCLUDE_FROM_ALL)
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

# New test files are picked up without a manual reconfigure.
file(GLOB TEST_SOURCES CONFIGURE_DEPENDS "test/*.cpp")

# Network transport (no ftxui, no cmark)
imza_target(imza_network
    src/network/aws_sign.cpp
    src/network/json_io.cpp
    src/network/json_rpc.cpp
    src/network/stream_event.cpp
    src/network/transport.cpp
    src/network/openai_provider.cpp
    src/network/openai_responses_provider.cpp
    src/network/anthropic_provider.cpp
    src/network/models.cpp
    src/network/web.cpp
)
target_link_libraries(imza_network PRIVATE
    glaze::glaze
    CURL::libcurl
)

# External protocol adapters (no ftxui, no cmark)
imza_target(imza_protocols
    src/protocols/mcp.cpp
    src/protocols/mcp_oauth.cpp
)
target_link_libraries(imza_protocols PUBLIC
    imza_network
    glaze::glaze
)
# Platform services and stateless domain support (no ftxui, no cmark)
imza_target(imza_foundation
    src/platform/clipboard.cpp
    src/platform/command_runner.cpp
    src/platform/config.cpp
    src/platform/config_store.cpp
    src/platform/credential_subsystem.cpp
    src/platform/console_mode.cpp
    src/platform/file_lock.cpp
    src/platform/json_file.cpp
    src/platform/migration.cpp
    src/platform/process.cpp
    src/platform/update.cpp
    src/providers/catalog.cpp
    src/providers/pricing.cpp
    src/providers/subscriptions.cpp
    src/workspace/files.cpp
    src/workspace/git.cpp
)
target_link_libraries(imza_foundation PUBLIC
    imza_network
    imza_protocols
    glaze::glaze
)
if(APPLE)
    # The keychain is reached through /usr/bin/security, never the native API:
    # an unsigned, re-signed-on-update binary would lose access each release.
elseif(NOT WIN32)
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(LIBSECRET REQUIRED IMPORTED_TARGET libsecret-1)
    target_link_libraries(imza_foundation PRIVATE PkgConfig::LIBSECRET)
endif()

if(NOT WIN32)
    target_compile_definitions(imza_foundation PRIVATE
        "IMZA_INSTALL_PREFIX=\"${CMAKE_INSTALL_PREFIX}\""
        "IMZA_INSTALL_BINDIR=\"${CMAKE_INSTALL_BINDIR}\""
        "IMZA_INSTALL_DOCDIR=\"${CMAKE_INSTALL_DOCDIR}\""
    )
endif()

# Domain state and runtime infrastructure (no ftxui, no cmark)
imza_target(imza_runtime
    src/conversation/format.cpp
    src/conversation/input_history.cpp
    src/conversation/persistence.cpp
    src/conversation/session.cpp
    src/conversation/tool_format.cpp
    src/conversation/session_store.cpp
    src/providers/provider_store.cpp
    src/tools/mcp_catalog.cpp
    src/runtime/mcp_subsystem.cpp
    src/tools/web.cpp
    src/workspace/review_subsystem.cpp
    src/runtime/bg_process_subsystem.cpp
    src/runtime/main_thread_queue.cpp
    src/runtime/modal_queue.cpp
    src/runtime/notification_store.cpp
    src/runtime/subagent_subsystem.cpp
    src/tools/skills.cpp
    src/tools/skill_subsystem.cpp
    src/workspace/attachments.cpp
    src/workspace/environment.cpp
)
target_include_directories(imza_runtime PRIVATE
    ${PROMPTS_GENERATED_DIR}
)
target_link_libraries(imza_runtime PUBLIC
    imza_foundation
    imza_network
    imza_protocols
)

# Application composition, turns, and tools (ftxui-free)
imza_target(imza_execution
    src/acp/adapter.cpp
    src/acp/protocol.cpp
    src/acp/updates.cpp
    src/acp/wire.cpp
    src/app/acp_runner.cpp
    src/app/application_state.cpp
    src/app/cli.cpp
    src/app/flows.cpp
    src/app/one_shot.cpp
    src/app/slash_commands.cpp
    src/permissions/evaluator.cpp
    src/permissions/shell.cpp
    src/permissions/permission_store.cpp
    src/permissions/filesystem.cpp
    src/permissions/shell_analysis.cpp
    src/permissions/verdict.cpp
    src/tools/tool.cpp
    src/tools/file_ops.cpp
    src/tools/lua.cpp
    src/tools/bindings/bg.cpp
    src/tools/bindings/bindings.cpp
    src/tools/bindings/canvas.cpp
    src/tools/bindings/core.cpp
    src/tools/bindings/fs.cpp
    src/tools/bindings/plan.cpp
    src/tools/bindings/build.cpp
    src/tools/bindings/web.cpp
    src/tools/bindings/mcp.cpp
    src/tools/bindings/subagent.cpp
    src/tools/bindings/session.cpp
    src/turn/delegation.cpp
    src/turn/prompt_store.cpp
    src/turn/stream_updates.cpp
    src/turn/turn_runner.cpp
)
target_include_directories(imza_execution PRIVATE
    ${PROMPTS_GENERATED_DIR}
    ${TREE_SITTER_GENERATED_DIR}
)
target_link_libraries(imza_execution PRIVATE
    CLI11::CLI11
)
target_link_libraries(imza_execution PUBLIC
    imza_foundation
    imza_network
    imza_runtime
    imza_lua
    imza_tree_sitter_grammars
)

# UI: ftxui components + renderers
imza_target(imza_ui
    src/ui/annotations.cpp
    src/ui/app.cpp
    src/ui/autocomplete.cpp
    src/ui/components.cpp
    src/ui/frame_pulse.cpp
    src/ui/greeting.cpp
    src/ui/markdown.cpp
    src/ui/modals/commit.cpp
    src/ui/modals/connect.cpp
    src/ui/modals/mcp.cpp
    src/ui/modals/migrate.cpp
    src/ui/modals/permissions.cpp
    src/ui/modals/signin.cpp
    src/ui/modals/sessions.cpp
    src/ui/modals/skills.cpp
    src/ui/modals/subagents.cpp
    src/ui/modals/tools.cpp
    src/ui/modals/usage.cpp
    src/ui/one_shot_output.cpp
    src/ui/review_syntax.cpp
    src/ui/scroll.cpp
    src/ui/side_panel.cpp
    src/ui/sidechat.cpp
    src/ui/status_line.cpp
    src/ui/syntax.cpp
    src/ui/chat.cpp
    src/ui/plan_doc.cpp
    src/ui/tab_plan.cpp
    src/ui/tab_review.cpp
)
target_include_directories(imza_ui PRIVATE
    ${CMAKE_CURRENT_BINARY_DIR}/generated
)
target_link_libraries(imza_ui PUBLIC
    imza_execution
    ftxui::ftxui
    imza_cmark
    libcmark-gfm-extensions_static
    libcmark-gfm_static
    imza_tree_sitter_grammars
)

set(IMZA_MAIN_SOURCES src/main.cpp)
if(WIN32)
    list(APPEND IMZA_MAIN_SOURCES misc/resource.rc)
endif()
add_executable(imza ${IMZA_MAIN_SOURCES})
target_include_directories(imza PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)
target_link_libraries(imza PRIVATE
    imza_foundation
    imza_ui
)
# Do not add -static-libgcc alongside this: GCC 12+ pulls _dl_find_object
# (GLIBC_2.35) in through the static unwinder, which raises the glibc floor
# above the build host.
if(IMZA_STATIC_RUNTIME AND UNIX AND NOT APPLE)
    target_link_options(imza PRIVATE -static-libstdc++)
endif()

if (IMZA_BUILD_TESTS)
    add_executable(imza_tests ${TEST_SOURCES})
    target_include_directories(imza_tests PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/include
    )
    target_compile_definitions(imza_tests PRIVATE
        "IMZA_PROMPT_SOURCE_DIR=\"${CMAKE_CURRENT_SOURCE_DIR}/misc/prompts\""
    )
    target_link_libraries(imza_tests PRIVATE
        imza_execution
        imza_ui
        imza_cmark
        doctest::doctest
    )
    if(WIN32)
        # The loopback HTTP fixtures speak Winsock directly; do not rely on
        # curl pulling the library in transitively.
        target_link_libraries(imza_tests PRIVATE ws2_32)
    endif()
endif()
# The docs skill's wiki: fresh checkouts lack the website content tree,
# so package builds fall back to a shallow imza.wiki clone.
if(IMZA_PACKAGE)
    set(IMZA_WIKI_DIR "${CMAKE_SOURCE_DIR}/www/src/content/wiki")
    if(NOT EXISTS "${IMZA_WIKI_DIR}/Home.md")
        set(IMZA_WIKI_DIR "${CMAKE_CURRENT_BINARY_DIR}/wiki-snapshot")
        if(NOT EXISTS "${IMZA_WIKI_DIR}/Home.md")
            message(STATUS
                "Packaging: cloning imza.wiki for the imza-docs skill…")
            execute_process(
                COMMAND
                    git clone --depth 1
                    https://github.com/umutsevdi/imza.wiki.git
                    "${IMZA_WIKI_DIR}"
                COMMAND_ERROR_IS_FATAL ANY
            )
        endif()
    endif()

    set(IMZA_DOCS_SKILL_DIR "${CMAKE_CURRENT_BINARY_DIR}/docs-skill")
    file(REMOVE_RECURSE "${IMZA_DOCS_SKILL_DIR}")
    file(MAKE_DIRECTORY "${IMZA_DOCS_SKILL_DIR}")
    file(COPY_FILE
        "${CMAKE_SOURCE_DIR}/misc/docs-skill/SKILL.md"
        "${IMZA_DOCS_SKILL_DIR}/SKILL.md")
    file(COPY_FILE
        "${CMAKE_SOURCE_DIR}/CHANGELOG.txt"
        "${IMZA_DOCS_SKILL_DIR}/CHANGELOG.md")
    file(COPY "${IMZA_WIKI_DIR}/" DESTINATION "${IMZA_DOCS_SKILL_DIR}/wiki"
        PATTERN ".git" EXCLUDE
        PATTERN "images" EXCLUDE)
endif()

# ---- Install tree: the single source of truth for packaging ----
# CPack consumes these rules for deb/rpm/pkg; the Windows installer
# stages the same tree with `cmake --install` and bundles it whole.
# Multi-config Windows leaves CMAKE_BUILD_TYPE empty, so the Release
# check applies only to single-config platforms.
if(IMZA_PACKAGE AND (WIN32 OR CMAKE_BUILD_TYPE STREQUAL "Release"))
    install(TARGETS imza
        RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}"
    )
    install(DIRECTORY "${IMZA_DOCS_SKILL_DIR}/"
        DESTINATION "${CMAKE_INSTALL_DOCDIR}/skills/imza-docs"
    )
    install(
        FILES "${CMAKE_SOURCE_DIR}/README.md"
        DESTINATION "${CMAKE_INSTALL_DOCDIR}"
        RENAME README.txt
    )
    install(
        FILES "${CMAKE_SOURCE_DIR}/LICENSE"
        DESTINATION "${CMAKE_INSTALL_DOCDIR}"
        RENAME LICENSE.txt
    )
    install(FILES "${CMAKE_SOURCE_DIR}/misc/LICENSE.thirdparty.txt"
        DESTINATION "${CMAKE_INSTALL_DOCDIR}"
    )
    if(NOT WIN32)
        set(CPACK_PACKAGE_NAME "${PROJECT_NAME}")
        set(CPACK_PACKAGE_VERSION "${PROJECT_VERSION}")
        set(CPACK_PACKAGE_VENDOR "Umut Sevdi")
        set(CPACK_PACKAGE_CONTACT "Umut Sevdi <mail@umutsevdi.com>")
        set(CPACK_PACKAGE_DESCRIPTION_SUMMARY
            "A terminal coding agent that keeps you in the loop."
        )
        set(CPACK_PACKAGE_DESCRIPTION
            "Imza is a batteries-included, model-agnostic coding agent with
            native performance and a small runtime footprint."
        )
        set(CPACK_COMPONENTS_ALL Unspecified)
        set(CPACK_PACKAGING_INSTALL_PREFIX "${CMAKE_INSTALL_PREFIX}")
        set(CPACK_RESOURCE_FILE_LICENSE "${CMAKE_CURRENT_SOURCE_DIR}/LICENSE")
        set(CPACK_RESOURCE_FILE_README "${CMAKE_CURRENT_SOURCE_DIR}/README.md")

        if(CMAKE_SYSTEM_PROCESSOR STREQUAL "x86_64")
            set(IMZA_ARCH "x64")
        elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "aarch64|arm64")
            set(IMZA_ARCH "arm64")
        else()
            message(FATAL_ERROR
                "Unsupported package architecture: ${CMAKE_SYSTEM_PROCESSOR}"
            )
        endif()
        if(APPLE)
            set(IMZA_OS "macos")
            set(CPACK_PRODUCTBUILD_IDENTIFIER "com.umutsevdi.imza")
            set(CPACK_GENERATOR "productbuild")
            configure_file("${CMAKE_SOURCE_DIR}/LICENSE"
                "${CMAKE_CURRENT_BINARY_DIR}/LICENSE.txt" COPYONLY)
            configure_file("${CMAKE_SOURCE_DIR}/README.md"
                "${CMAKE_CURRENT_BINARY_DIR}/README.txt" COPYONLY)
            set(CPACK_RESOURCE_FILE_LICENSE
                "${CMAKE_CURRENT_BINARY_DIR}/LICENSE.txt")
            set(CPACK_RESOURCE_FILE_README
                "${CMAKE_CURRENT_BINARY_DIR}/README.txt")
        else()
            set(IMZA_OS "linux")
            set(CPACK_RPM_PACKAGE_REQUIRES "libcurl, libsecret")
            set(CPACK_RPM_PACKAGE_LICENSE "GPL-3.0-or-later")
            set(CPACK_RPM_PACKAGE_GROUP "Development/Tools")
            set(CPACK_RPM_PACKAGE_DESCRIPTION
                "${CPACK_PACKAGE_DESCRIPTION}"
            )
            set(CPACK_DEBIAN_PACKAGE_RELEASE "1")
            set(CPACK_DEBIAN_PACKAGE_DEPENDS "libcurl4, libsecret-1-0")
            if(IMZA_ARCH STREQUAL "x64")
                set(CPACK_DEBIAN_PACKAGE_ARCHITECTURE "amd64")
            else()
                set(CPACK_DEBIAN_PACKAGE_ARCHITECTURE "arm64")
            endif()
            install(
                FILES "${CMAKE_SOURCE_DIR}/LICENSE"
                DESTINATION "${CMAKE_INSTALL_DOCDIR}"
                RENAME copyright
            )
            install(
                FILES "${CMAKE_SOURCE_DIR}/misc/imza.desktop"
                DESTINATION "${CMAKE_INSTALL_DATADIR}/applications"
            )
            install(
                FILES "${CMAKE_SOURCE_DIR}/misc/icon.png"
                DESTINATION "${CMAKE_INSTALL_DATADIR}/icons/hicolor/128x128/apps"
                RENAME imza.png
            )
            set(CPACK_GENERATOR "DEB;RPM")
        endif()
        set(CPACK_PACKAGE_FILE_NAME
            "imza-${PROJECT_VERSION}-${IMZA_OS}-${IMZA_ARCH}")
        include(CPack)
    else()
        # Windows resolves bundled skills against the exe directory.
        install(FILES "${CMAKE_SOURCE_DIR}/misc/imza.ico"
            DESTINATION "${CMAKE_INSTALL_BINDIR}"
        )
    endif()
endif()
