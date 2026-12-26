# Vendored dependencies (FetchContent) and their target wiring.
# Included from the root CMakeLists.txt; runs after the options are set.
# Vendored precompiled deps are not built with -fPIC.
set(BUILD_SHARED_LIBS OFF)

# Vendored dependency knobs: turn off everything imza does not use, so
# configure stays quiet and nothing extra builds.
foreach(knob
    FTXUI_BUILD_EXAMPLES FTXUI_BUILD_TESTS FTXUI_BUILD_DOCS
    FTXUI_ENABLE_INSTALL CLI11_BUILD_EXAMPLES CLI11_BUILD_DOCS
    CLI11_BUILD_TESTS CMARK_TESTS)
    set(${knob} OFF CACHE BOOL "" FORCE)
endforeach()
set(CLI11_PRECOMPILED ON CACHE BOOL "" FORCE)
set(CMARK_STATIC ON CACHE BOOL "" FORCE)
set(CMARK_SHARED OFF CACHE BOOL "" FORCE)

# Windows bundles its own curl; other platforms take the system one.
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
FetchContent_Declare(
    ftxui
    GIT_REPOSITORY https://github.com/ArthurSonzogni/ftxui
    GIT_TAG v7.0.3
    EXCLUDE_FROM_ALL
)
FetchContent_MakeAvailable(ftxui)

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
target_compile_options(imza_lua PRIVATE
    $<$<NOT:$<CONFIG:Debug>>:$<IF:$<CXX_COMPILER_ID:MSVC>,/O2,-O2>>)

