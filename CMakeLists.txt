cmake_minimum_required(VERSION 3.31)
set(CMAKE_POLICY_VERSION_MINIMUM 3.5)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
project(
    imza
    VERSION 1.0.0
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
# The build type must be settled before the flag branches below: CMake
# applies CMAKE_CXX_FLAGS_<CONFIG> at generation time.
if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE "Debug")
endif()
if(MSVC)
    add_compile_options(/W4 /utf-8)
else()
    add_compile_options(-Wall -Wextra -Wpedantic)
endif()
# windows.h min/max macros and wingdi.h's ERROR collide with std:: and
# enum names unless suppressed.
if(WIN32)
    add_compile_definitions(NOMINMAX WIN32_LEAN_AND_MEAN NOGDI)
endif()
# Presets configure one tree per config (build/debug, build/release), so
# binaries sit at the tree root and keep their historical build/<config> paths.
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})

option(IMZA_BUILD_TESTS "Build and run tests" YES)
option(IMZA_PACKAGE "Package the executable" YES)
option(IMZA_STATIC_RUNTIME "Statically link the C++ runtime" OFF)
option(IMZA_TREE_SITTER
    "Build Tree-sitter grammars for syntax highlighting and ts_query" ON)
set(IMZA_SANITIZER "" CACHE STRING
    "Optional sanitizer preset for non-MSVC builds: \"\", \"asan\", or \"tsan\"")
if(IMZA_SANITIZER AND NOT MSVC)
    if(IMZA_SANITIZER STREQUAL "asan")
        add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer)
        add_link_options(-fsanitize=address,undefined)
    elseif(IMZA_SANITIZER STREQUAL "tsan")
        add_compile_options(-fsanitize=thread -fno-omit-frame-pointer)
        add_link_options(-fsanitize=thread)
    else()
        message(FATAL_ERROR
            "Unsupported IMZA_SANITIZER='${IMZA_SANITIZER}' (expected asan or tsan)")
    endif()
endif()
message(STATUS "imza v${PROJECT_VERSION} (tests=${IMZA_BUILD_TESTS}"
    " package=${IMZA_PACKAGE} type=${CMAKE_BUILD_TYPE}"
    " static-runtime=${IMZA_STATIC_RUNTIME}"
    " tree-sitter=${IMZA_TREE_SITTER}"
    " sanitizer=${IMZA_SANITIZER})")


configure_file(
    "${CMAKE_CURRENT_SOURCE_DIR}/cmake/imza_version.h.in"
    "${CMAKE_CURRENT_BINARY_DIR}/generated/imza_version.h"
    @ONLY
)

function(imza_target name)
    add_library(${name} ${ARGN})
    target_include_directories(${name} PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/include
        ${CMAKE_CURRENT_BINARY_DIR}/generated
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

include(FetchContent)
include(cmake/deps.cmake)
include(cmake/generation.cmake)

# New test files are picked up without a manual reconfigure.
file(GLOB TEST_SOURCES CONFIGURE_DEPENDS "test/*.cpp")

# ---- Library layout ----
# Strict 1:1 directory-to-library acyclic DAG; each library links only the
# tiers beneath it (verified to have zero circular module dependencies):
#   imza_common        src/common       (value types, queues, utilities)
#   imza_treesitter    src/common/ts_query.cpp (on common, tree-sitter)
#   imza_network       src/network      (on common, libcurl)
#   imza_platform      src/platform     (on network, libsecret)
#   imza_mcp           src/mcp          (on platform)
#   imza_providers     src/providers    (on platform)
#   imza_workspace     src/workspace    (on platform)
#   imza_conversation  src/conversation (on providers, workspace, mcp)
#   imza_permissions   src/permissions  (on conversation)
#   imza_tools         src/tools        (on permissions, lua, treesitter)
#   imza_turn          src/turn         (on tools)
#   imza_app           src/app                  (on turn, CLI11)
#   imza_acp           src/frontends/acp        (on app)
#   imza_headless      src/frontends/headless   (on app)
#   imza_tui           src/frontends/tui        (on app, ftxui, cmark, treesitter)
# Support libraries: imza_lua, imza_cmark, imza_tree_sitter_grammars.

# Common value types, queues, and compiled utilities (no curl, no ftxui, no cmark)
imza_target(imza_common
    src/common/main_thread_queue.cpp
    src/common/notification_store.cpp
    src/common/sha256.cpp
    src/common/shell_policy.cpp
    src/common/text_edit.cpp
    src/common/types.cpp
    src/common/url.cpp
    src/common/util.cpp
)
target_link_libraries(imza_common PUBLIC
    glaze::glaze
)

# Tree-sitter query predicate engine (no ftxui, no curl)
imza_target(imza_treesitter
    src/common/ts_query.cpp
)
target_link_libraries(imza_treesitter PUBLIC
    imza_common
    imza_tree_sitter_grammars
)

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
target_link_libraries(imza_network PUBLIC
    imza_common
)
target_link_libraries(imza_network PRIVATE
    CURL::libcurl
)

# Platform services (no ftxui, no cmark)
imza_target(imza_platform
    src/platform/bg_process_subsystem.cpp
    src/platform/clipboard.cpp
    src/platform/command_runner.cpp
    src/platform/config.cpp
    src/platform/config_store.cpp
    src/platform/console_mode.cpp
    src/platform/credential_subsystem.cpp
    src/platform/file_io.cpp
    src/platform/file_lock.cpp
    src/platform/json_file.cpp
    src/platform/process.cpp
    src/platform/subprocess.cpp
    src/platform/update.cpp
)
target_link_libraries(imza_platform PUBLIC
    imza_network
)
if(APPLE)
    # The keychain is reached through /usr/bin/security, never the native API:
    # an unsigned, re-signed-on-update binary would lose access each release.
elseif(NOT WIN32)
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(LIBSECRET REQUIRED IMPORTED_TARGET libsecret-1)
    target_link_libraries(imza_platform PRIVATE PkgConfig::LIBSECRET)
endif()
if(NOT WIN32)
    target_compile_definitions(imza_platform PRIVATE
        "IMZA_INSTALL_PREFIX=\"${CMAKE_INSTALL_PREFIX}\""
        "IMZA_INSTALL_BINDIR=\"${CMAKE_INSTALL_BINDIR}\""
        "IMZA_INSTALL_DOCDIR=\"${CMAKE_INSTALL_DOCDIR}\""
    )
endif()

# MCP client, OAuth, bundled catalog, and server lifecycle manager
imza_target(imza_mcp
    src/mcp/mcp.cpp
    src/mcp/mcp_catalog.cpp
    src/mcp/mcp_oauth.cpp
    src/mcp/mcp_subsystem.cpp
)
target_link_libraries(imza_mcp PUBLIC
    imza_platform
)
if(WIN32)
    target_link_libraries(imza_mcp PRIVATE bcrypt)
endif()

# Providers, catalog, pricing, subscriptions, and migration
imza_target(imza_providers
    src/providers/catalog.cpp
    src/providers/migration.cpp
    src/providers/pricing.cpp
    src/providers/provider_store.cpp
    src/providers/subscriptions.cpp
)
target_link_libraries(imza_providers PUBLIC
    imza_platform
)

# Workspace discovery, git, files, skills, attachments, and review state
imza_target(imza_workspace
    src/workspace/attachments.cpp
    src/workspace/environment.cpp
    src/workspace/file_ops.cpp
    src/workspace/files.cpp
    src/workspace/git.cpp
    src/workspace/review_ai.cpp
    src/workspace/review_subsystem.cpp
    src/workspace/skill_subsystem.cpp
    src/workspace/skills.cpp
)
target_link_libraries(imza_workspace PUBLIC
    imza_platform
)

# Conversation transcript, persistence, formatting, and session store
imza_target(imza_conversation
    src/conversation/format.cpp
    src/conversation/input_history.cpp
    src/conversation/modal_queue.cpp
    src/conversation/persistence.cpp
    src/conversation/session.cpp
    src/conversation/session_store.cpp
    src/conversation/tool_format.cpp
    src/conversation/transcript.cpp
    src/conversation/usage.cpp
)
target_link_libraries(imza_conversation PUBLIC
    imza_providers
    imza_workspace
    imza_mcp
)

# Permission policy engine and session grants
imza_target(imza_permissions
    src/permissions/evaluator.cpp
    src/permissions/filesystem_gate.cpp
    src/permissions/permission_store.cpp
    src/permissions/shell_analysis.cpp
    src/permissions/shell_gate.cpp
    src/permissions/verdict.cpp
    src/permissions/web_gate.cpp
)
target_link_libraries(imza_permissions PUBLIC
    imza_conversation
)

# Model-facing tools and Lua sandbox bindings
imza_target(imza_tools
    src/tools/bindings/bg.cpp
    src/tools/bindings/bindings.cpp
    src/tools/bindings/build.cpp
    src/tools/bindings/canvas.cpp
    src/tools/bindings/core.cpp
    src/tools/bindings/fs.cpp
    src/tools/bindings/mcp.cpp
    src/tools/bindings/plan.cpp
    src/tools/bindings/session.cpp
    src/tools/bindings/subagent.cpp
    src/tools/bindings/web.cpp
    src/tools/lua.cpp
    src/tools/tool.cpp
    src/tools/web.cpp
)
target_link_libraries(imza_tools PUBLIC
    imza_permissions
    imza_lua
    imza_treesitter
)

# Turn execution, delegation, streaming updates, and prompts
imza_target(imza_turn
    src/turn/compaction.cpp
    src/turn/delegation.cpp
    src/turn/prompt_store.cpp
    src/turn/stream_updates.cpp
    src/turn/subagent_subsystem.cpp
    src/turn/turn_runner.cpp
)
target_link_libraries(imza_turn PUBLIC
    imza_tools
)

# Application composition, CLI, flows, and slash commands
imza_target(imza_app
    src/app/application_state.cpp
    src/app/cli.cpp
    src/app/modal_flow.cpp
    src/app/session_flow.cpp
    src/app/settings_flow.cpp
    src/app/slash_commands.cpp
    src/app/slash_flow.cpp
    src/app/turn_flow.cpp
    src/app/workspace_flow.cpp
)
target_link_libraries(imza_app PRIVATE
    CLI11::CLI11
)
target_link_libraries(imza_app PUBLIC
    imza_turn
)

# Frontends (all peer shells on top of imza_app)

# ACP JSON-RPC stdio server and session adapter
imza_target(imza_acp
    src/frontends/acp/adapter.cpp
    src/frontends/acp/protocol.cpp
    src/frontends/acp/stdio_server.cpp
    src/frontends/acp/updates.cpp
)
target_link_libraries(imza_acp PUBLIC
    imza_app
)

# Headless one-shot CLI runner (--ask / --exec)
imza_target(imza_headless
    src/frontends/headless/one_shot.cpp
)
target_link_libraries(imza_headless PUBLIC
    imza_app
)

# Interactive TUI: ftxui components + renderers
imza_target(imza_tui
    src/frontends/tui/annotations.cpp
    src/frontends/tui/app.cpp
    src/frontends/tui/autocomplete.cpp
    src/frontends/tui/diff_view.cpp
    src/frontends/tui/frame_pulse.cpp
    src/frontends/tui/greeting.cpp
    src/frontends/tui/markdown.cpp
    src/frontends/tui/pickers.cpp
    src/frontends/tui/text_layout.cpp
    src/frontends/tui/widgets.cpp
    src/frontends/tui/modals/commit.cpp
    src/frontends/tui/modals/migrate.cpp
    src/frontends/tui/modals/model_picker.cpp
    src/frontends/tui/modals/sessions.cpp
    src/frontends/tui/modals/settings/connections_tab.cpp
    src/frontends/tui/modals/settings/mcp_tab.cpp
    src/frontends/tui/modals/settings/permissions_tab.cpp
    src/frontends/tui/modals/settings/preferences_tab.cpp
    src/frontends/tui/modals/settings/row_list.cpp
    src/frontends/tui/modals/settings/settings_modal.cpp
    src/frontends/tui/modals/settings/skills_tab.cpp
    src/frontends/tui/modals/settings/subagents_tab.cpp
    src/frontends/tui/modals/signin.cpp
    src/frontends/tui/modals/tools.cpp
    src/frontends/tui/modals/usage.cpp
    src/frontends/tui/one_shot_output.cpp
    src/frontends/tui/review_syntax.cpp
    src/frontends/tui/scroll.cpp
    src/frontends/tui/side_panel.cpp
    src/frontends/tui/sidechat.cpp
    src/frontends/tui/status_line.cpp
    src/frontends/tui/syntax.cpp
    src/frontends/tui/chat.cpp
    src/frontends/tui/plan_doc.cpp
    src/frontends/tui/tab_plan.cpp
    src/frontends/tui/tab_review.cpp
)
target_link_libraries(imza_tui PUBLIC
    imza_app
    ftxui::ftxui
    imza_cmark
    libcmark-gfm-extensions_static
    libcmark-gfm_static
    imza_treesitter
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
    imza_acp
    imza_headless
    imza_tui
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
        imza_acp
        imza_headless
        imza_tui
        imza_cmark
        doctest::doctest
    )
    enable_testing()
    include(${doctest_SOURCE_DIR}/scripts/cmake/doctest.cmake)
    doctest_discover_tests(imza_tests)
    if(WIN32)
        # The loopback HTTP fixtures speak Winsock directly; do not rely on
        # curl pulling the library in transitively.
        target_link_libraries(imza_tests PRIVATE ws2_32)
    endif()
endif()
include(cmake/packaging.cmake)
