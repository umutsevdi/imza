# Install tree, bundled docs skill, and CPack packaging.
# Included from the root CMakeLists.txt; all rules guarded by IMZA_PACKAGE.

# The docs skill's wiki: fresh checkouts lack the website content tree,
# so package builds fall back to a shallow imza.wiki clone.
if(IMZA_PACKAGE AND (WIN32 OR CMAKE_BUILD_TYPE STREQUAL "Release"))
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
                DESTINATION "${CMAKE_INSTALL_DATADIR}/icons/hicolor/256x256/apps"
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
