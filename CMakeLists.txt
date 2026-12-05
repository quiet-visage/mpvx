cmake_minimum_required(VERSION 3.25...4.3)
project(mpvx
    VERSION 0.1.0
    DESCRIPTION "Modern C++26 and Slint frontend for libmpv"
    LANGUAGES CXX
)

# Standard C++26 setup
set(CMAKE_CXX_STANDARD 26)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Export compile commands for language servers (clangd)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# Configure runtime library path (RPATH) to resolve dependencies automatically
set(CMAKE_SKIP_BUILD_RPATH FALSE)
set(CMAKE_BUILD_WITH_INSTALL_RPATH FALSE)
set(CMAKE_INSTALL_RPATH_USE_LINK_PATH TRUE)

# Options
option(MPVX_BUILD_TESTS "Build mpvx unit tests" ON)
option(MPVX_ENABLE_WARNINGS "Enable strict compiler warnings" ON)
option(MPVX_ENABLE_CLOUD "Google Drive support (libcurl + glaze)" ON)
option(MPVX_BUILD_FUZZERS "Build the config/chord fuzz targets (built-in driver; AFL++ variants with afl-g++-fast)" ${MPVX_BUILD_TESTS})

# Project dependencies managed via CPM and Find modules
include(cmake/Dependencies.cmake)

# C++26 static reflection (P2996/P3394/P1306) is required (docs/configuration-ui-spec.md §9.1).
include(CheckCXXSourceCompiles)
set(CMAKE_REQUIRED_FLAGS "-std=c++26 -freflection")
check_cxx_source_compiles([=[
#include <meta>
enum class E { A [[=1]] };
int main() { static_assert(std::meta::enumerators_of(^^E).size() == 1); }
]=] MPVX_HAS_REFLECTION)
unset(CMAKE_REQUIRED_FLAGS)
if(NOT MPVX_HAS_REFLECTION)
    message(FATAL_ERROR "mpvx requires C++26 static reflection (P2996/P3394): GCC 16+ with -freflection")
endif()

# Warning flags definition (applied to our own code)
add_library(mpvx_warnings INTERFACE)
if(MPVX_ENABLE_WARNINGS)
    if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        target_compile_options(mpvx_warnings INTERFACE
            -Wall
            -Wextra
            -Wpedantic
            -Wnon-virtual-dtor
            -Wcast-align
            -Wunused
            -Woverloaded-virtual
            -Wnull-dereference
            -Wformat=2
        )
    endif()
endif()

# ==============================================================================
# mpvx_core Library (Playback and Media Management)
# ==============================================================================
add_library(mpvx_core
    src/player.cpp
    src/renderer.cpp
    src/library.cpp
    src/watch_history.cpp
    src/fs_util.cpp
    src/fuzzy.cpp
    src/file_dialog.cpp
    src/media_meta.cpp
    src/toml_subset.cpp
    src/config.cpp
    src/keymap.cpp
    src/cloud_uri.cpp
    src/local_source.cpp
    src/queue.cpp
    src/playlists.cpp
)

target_include_directories(mpvx_core
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
)

target_link_libraries(mpvx_core
    PUBLIC
        mpv::mpv
        Slint::Slint
        mpvx_warnings
        ${MPVX_EXTRA_DEPS}
)

if(TARGET PkgConfig::SYSTEMD)
    target_link_libraries(mpvx_core PRIVATE PkgConfig::SYSTEMD)
    target_compile_definitions(mpvx_core PRIVATE MPVX_HAVE_PORTAL=1)
endif()

target_compile_features(mpvx_core PUBLIC cxx_std_26)
target_compile_options(mpvx_core PUBLIC -freflection)

# ==============================================================================
# mpvx_cloud Library (Google Drive, docs/google-drive-spec.md §3.1, §9.1)
# ==============================================================================
# Only this library sees glaze and curl; the app talks to it through include/mpvx/cloud.hpp.
if(MPVX_ENABLE_CLOUD)
    add_library(mpvx_cloud STATIC
        src/cloud/http.cpp
        src/cloud/json.cpp
        src/cloud/oauth.cpp
        src/cloud/token_provider.cpp
        src/cloud/secret_store.cpp
        src/cloud/accounts.cpp
        src/cloud/drive_api.cpp
        src/cloud/drive_stream.cpp
        src/cloud/drive_index.cpp
        src/cloud/drive_source.cpp
        src/cloud/links.cpp
        src/cloud/ytdlp.cpp
        src/cloud/transfer_queue.cpp
        src/cloud/service.cpp
    )
    target_include_directories(mpvx_cloud PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_link_libraries(mpvx_cloud
        PUBLIC mpvx_core
        PRIVATE CURL::libcurl OpenSSL::Crypto mpvx_glaze mpvx_warnings
    )
    if(TARGET PkgConfig::SYSTEMD)
        target_link_libraries(mpvx_cloud PRIVATE PkgConfig::SYSTEMD)
        target_compile_definitions(mpvx_cloud PRIVATE MPVX_HAVE_SDBUS=1)
    endif()
    set(MPVX_CLOUD_LIBS mpvx_cloud)
    set(MPVX_CLOUD_DEFS MPVX_HAS_CLOUD=1)
else()
    set(MPVX_CLOUD_LIBS "")
    set(MPVX_CLOUD_DEFS "")
endif()

# ==============================================================================
# mpvx Application Executable
# ==============================================================================
# App glue that uses the Slint-generated MainWindow. app-window.h is generated per target, so
# these sources are compiled into both the app and the test executable (tests/CMakeLists.txt).
set(MPVX_APP_SOURCES
    ${CMAKE_CURRENT_SOURCE_DIR}/src/app/config_bridge.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/app/key_controller.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/app/renderer_policy.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/app/keybinds_controller.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/app/settings_controller.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/app/cloud_controller.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/app/queue_builder.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/app/end_hud_controller.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/app/playlist_picker.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/app/playlist_controller.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/app/queue_controller.cpp
)

add_executable(mpvx
    src/main.cpp
    ${MPVX_APP_SOURCES}
)
target_include_directories(mpvx PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)

target_link_libraries(mpvx
    PRIVATE
        mpvx_core
        ${MPVX_CLOUD_LIBS}
        Slint::Slint
        mpvx_warnings
)
target_compile_definitions(mpvx PRIVATE ${MPVX_CLOUD_DEFS})

target_compile_features(mpvx PRIVATE cxx_std_26)

# Slint language edition: slint-project.json is the single source (the LSP and viewer read it
# directly). slint_target_sources compiles .slint files, not the project file, so pass it on.
file(READ "${CMAKE_CURRENT_SOURCE_DIR}/slint-project.json" _SLINT_PROJECT_JSON)
string(JSON MPVX_SLINT_EDITION GET "${_SLINT_PROJECT_JSON}" edition)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/slint-project.json")

# The generated UI code is one ~2.7 MB translation unit by default; at -O3 it compiles serially
# for minutes. Splitting it lets the build compile the pieces in parallel.
set(MPVX_SLINT_COMPILATION_UNITS 8 CACHE STRING "Number of .cpp files the Slint compiler generates per target")

# Compile Slint UI templates and link into executable
slint_target_sources(mpvx
    ui/app-window.slint
    EDITION ${MPVX_SLINT_EDITION}
    COMPILATION_UNITS ${MPVX_SLINT_COMPILATION_UNITS}
)

# Linker RPATH & rpath-link configuration for Linux
if(UNIX AND NOT APPLE)
    set(_DEPS_LIB_DIR "${CMAKE_CURRENT_SOURCE_DIR}/.deps/libmpv/lib")
    if(Slint_DIR)
        get_filename_component(_SLINT_DIR "${Slint_DIR}/../.." ABSOLUTE)
    endif()
    if(_SLINT_DIR)
        set_target_properties(mpvx PROPERTIES
            BUILD_RPATH "${_SLINT_DIR};${_DEPS_LIB_DIR}"
            INSTALL_RPATH "${_SLINT_DIR};${_DEPS_LIB_DIR}"
        )
        target_link_options(mpvx PRIVATE
            "-Wl,--disable-new-dtags"
            "-Wl,-rpath,${_DEPS_LIB_DIR}"
            "-Wl,-rpath,${_SLINT_DIR}"
            "-Wl,-rpath-link,${_DEPS_LIB_DIR}"
            "-Wl,-rpath-link,${_SLINT_DIR}"
        )
    endif()
endif()

# ==============================================================================
# Installation
# ==============================================================================
include(GNUInstallDirs)
install(TARGETS mpvx
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
)

# ==============================================================================
# Testing
# ==============================================================================
if(MPVX_BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()

# ==============================================================================
# Formatting & Tooling
# ==============================================================================
find_program(CLANG_FORMAT_EXE NAMES clang-format)
if(CLANG_FORMAT_EXE)
    file(GLOB_RECURSE ALL_SOURCE_FILES
        ${CMAKE_CURRENT_SOURCE_DIR}/include/*.hpp
        ${CMAKE_CURRENT_SOURCE_DIR}/src/*.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/tests/*.cpp
    )
    add_custom_target(format
        COMMAND ${CLANG_FORMAT_EXE} -i -style=file ${ALL_SOURCE_FILES}
        COMMENT "Formatting all C++ source files with clang-format"
    )
    add_custom_target(format-check
        COMMAND ${CLANG_FORMAT_EXE} --dry-run -Werror -style=file ${ALL_SOURCE_FILES}
        COMMENT "Checking C++ source file formatting with clang-format"
    )
endif()
