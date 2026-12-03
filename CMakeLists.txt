# AirPlay receiver for the MCH2022 badge
cmake_minimum_required(VERSION 3.22.1)

# Read firmware version from version.txt, then tag it with the commit it was
# built from (and -dirty if the tree has uncommitted changes) so the version
# shown in the web UI and mDNS TXT record ("fv") identifies the exact build.
# esp_app_format truncates PROJECT_VER to 31 chars + NUL, so this always fits.
file(READ "${CMAKE_SOURCE_DIR}/version.txt" PROJECT_VER)
string(STRIP "${PROJECT_VER}" PROJECT_VER)

# Set by build.yml (-DFIRMWARE_BETA=ON) only for beta.yml's rolling pre-release,
# so a board flashed from it is identifiable as a beta build rather than a
# release or a plain dev build.
option(FIRMWARE_BETA "Tag PROJECT_VER as a beta build" OFF)
if(FIRMWARE_BETA)
    set(PROJECT_VER "${PROJECT_VER}-beta")
endif()

find_package(Git QUIET)
if(GIT_EXECUTABLE)
    # Reconfigure (and thus re-run these commands) whenever HEAD or the index
    # changes, so switching branches/commits or staging a change picks up a
    # fresh hash/dirty state without a full clean build.
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
                 "${CMAKE_SOURCE_DIR}/.git/HEAD" "${CMAKE_SOURCE_DIR}/.git/index")
    execute_process(
        COMMAND ${GIT_EXECUTABLE} rev-parse --short HEAD
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
        OUTPUT_VARIABLE GIT_HASH
        OUTPUT_STRIP_TRAILING_WHITESPACE
        ERROR_QUIET
        RESULT_VARIABLE GIT_HASH_RESULT)
    if(GIT_HASH_RESULT EQUAL 0 AND GIT_HASH)
        set(PROJECT_VER "${PROJECT_VER}-g${GIT_HASH}")
        execute_process(
            COMMAND ${GIT_EXECUTABLE} status --porcelain
            WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
            OUTPUT_VARIABLE GIT_DIRTY
            OUTPUT_STRIP_TRAILING_WHITESPACE
            ERROR_QUIET)
        if(GIT_DIRTY)
            set(PROJECT_VER "${PROJECT_VER}-dirty")
        endif()
    endif()
endif()

# Add components directory
set(EXTRA_COMPONENT_DIRS "${CMAKE_SOURCE_DIR}/components")

include($ENV{IDF_PATH}/tools/cmake/version.cmake)
if(IDF_VERSION_MAJOR LESS 6 OR (IDF_VERSION_MAJOR EQUAL 6 AND IDF_VERSION_MINOR LESS 1))
    message(FATAL_ERROR
        "ESP-IDF 6.1 or newer is required; found "
        "${IDF_VERSION_MAJOR}.${IDF_VERSION_MINOR}.${IDF_VERSION_PATCH}.")
endif()

# Board configs live in config/, so ESP-IDF no longer finds sdkconfig.defaults
# by itself — it only auto-detects one at the project root. Without this a bare
# "idf.py build" would silently configure with no defaults at all instead of
# failing, so restore the base layer when the caller has not chosen one.
if(NOT SDKCONFIG_DEFAULTS AND NOT DEFINED ENV{SDKCONFIG_DEFAULTS})
    set(SDKCONFIG_DEFAULTS "${CMAKE_SOURCE_DIR}/config/sdkconfig.defaults")
endif()

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(airplay2-receiver VERSION ${PROJECT_VER})
