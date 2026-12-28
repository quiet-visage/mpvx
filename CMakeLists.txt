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
option(MPVX_WARNINGS_AS_ERRORS "Treat compiler warnings as errors" OFF)
option(MPVX_ENABLE_ANALYZER "Run GCC's static analyzer on mpvx's own sources" OFF)
option(MPVX_ENABLE_CLOUD "Google Drive support (libcurl + glaze)" ON)
option(MPVX_ENABLE_PLUGINS "Plugin host (libcurl, OpenSSL, glaze)" ON)
# While both exist (docs/plugin-system-spec.md §20, Phase 4). Both are always built and tested.
option(MPVX_GDRIVE_PLUGIN "Use the Google Drive plugin in place of the built-in Google Drive" OFF)
# The MPVX_DEBUG_* / debug.mpvx.debug_* switches (platform::debug_flag): on for Debug builds and
# the debuggable Android preset (RelWithDebInfo, so NDEBUG can't decide it).
if(CMAKE_BUILD_TYPE STREQUAL "Debug")
    set(_mpvx_debug_switches_default ON)
else()
    set(_mpvx_debug_switches_default OFF)
endif()
option(MPVX_DEBUG_SWITCHES "Compile in the debug switches (settings page, snapshot, return timer)" ${_mpvx_debug_switches_default})
option(MPVX_BUILD_FUZZERS "Build the config/chord fuzz targets (built-in driver; AFL++ variants with afl-g++-fast)" ${MPVX_BUILD_TESTS})

# Platform backend, selected at configure time (docs/android-port-spec.md §3.3). Only
# src/platform/${MPVX_PLATFORM}/ is compiled; the other backend never enters the build.
if(ANDROID)
    set(_mpvx_default_platform android)
else()
    set(_mpvx_default_platform linux)
endif()
set(MPVX_PLATFORM ${_mpvx_default_platform} CACHE STRING "Platform backend: linux or android")
set_property(CACHE MPVX_PLATFORM PROPERTY STRINGS linux android)
if(NOT MPVX_PLATFORM MATCHES "^(linux|android)$")
    message(FATAL_ERROR "MPVX_PLATFORM must be linux or android, got '${MPVX_PLATFORM}'")
endif()
message(STATUS "mpvx platform backend: ${MPVX_PLATFORM}")
if(MPVX_PLATFORM STREQUAL "android")
    # Phase 1 (spec §14): no cloud (needs curl/OpenSSL for Android, Phase 3) and no fuzzers.
    set(MPVX_ENABLE_CLOUD OFF CACHE BOOL "" FORCE)
    set(MPVX_ENABLE_PLUGINS OFF CACHE BOOL "" FORCE)
    set(MPVX_BUILD_FUZZERS OFF CACHE BOOL "" FORCE)
endif()

if(MPVX_GDRIVE_PLUGIN AND NOT (MPVX_ENABLE_CLOUD AND MPVX_ENABLE_PLUGINS))
    message(FATAL_ERROR "MPVX_GDRIVE_PLUGIN needs MPVX_ENABLE_CLOUD and MPVX_ENABLE_PLUGINS")
endif()

# Project dependencies managed via CPM and Find modules
include(cmake/Dependencies.cmake)

# C++26 static reflection (P2996/P3394/P1306) is required (docs/configuration-ui-spec.md §9.1).
# GCC 16 on desktop; the clang-p2996 fork for Android (docs/android-port-spec.md §4.1).
if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
    set(_mpvx_reflection_default "-freflection")
else()
    # The consteval keymap/schema tables need more than clang's default 1M constexpr steps
    # (GCC's limit is far higher); spike S1.
    set(_mpvx_reflection_default "-freflection-latest -fconstexpr-steps=67108864")
endif()
set(MPVX_REFLECTION_FLAGS "${_mpvx_reflection_default}" CACHE STRING "Compiler flags that enable C++26 reflection")
separate_arguments(MPVX_REFLECTION_FLAG_LIST UNIX_COMMAND "${MPVX_REFLECTION_FLAGS}")
include(CheckCXXSourceCompiles)
set(CMAKE_REQUIRED_FLAGS "-std=c++26 ${MPVX_REFLECTION_FLAGS}")
check_cxx_source_compiles([=[
#include <meta>
enum class E { A [[=1]] };
int main() { static_assert(std::meta::enumerators_of(^^E).size() == 1); }
]=] MPVX_HAS_REFLECTION)
unset(CMAKE_REQUIRED_FLAGS)
if(NOT MPVX_HAS_REFLECTION)
    message(FATAL_ERROR "mpvx requires C++26 static reflection (P2996/P3394): GCC 16+ with -freflection, "
                        "or clang-p2996 (task android:toolchain). Flags tried: ${MPVX_REFLECTION_FLAGS}")
endif()

# Warning flags definition (applied to our own code)
add_library(mpvx_warnings INTERFACE)
if(MPVX_ENABLE_WARNINGS)
    if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        target_compile_options(mpvx_warnings INTERFACE
            # Baseline
            -Wall
            -Wextra
            -Wpedantic
            -Wnon-virtual-dtor
            -Wcast-align
            -Wunused
            -Woverloaded-virtual
            -Wnull-dereference
            -Wformat=2
            # Tier 1: high-signal code-smell catchers (GCC + Clang)
            -Wshadow
            -Wswitch-enum
            -Wundef
            -Wdouble-promotion
            -Wcast-qual
            # Tier 2: narrowing, sign conversions, C-style casts
            -Wconversion
            -Wsign-conversion
            -Wold-style-cast
        )
        if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
            target_compile_options(mpvx_warnings INTERFACE
                -Wimplicit-fallthrough=3
                -Wfloat-equal  # Clang also reports it inside defaulted operator==
                -Wsuggest-override
                -Wduplicated-cond
                -Wduplicated-branches
                -Wlogical-op
                -Wnrvo
            )
        elseif(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
            target_compile_options(mpvx_warnings INTERFACE
                -Wimplicit-fallthrough
                -Winconsistent-missing-override
                -Wthread-safety
            )
        endif()
        if(MPVX_WARNINGS_AS_ERRORS)
            target_compile_options(mpvx_warnings INTERFACE -Werror)
        endif()
    endif()
endif()
if(MPVX_ENABLE_ANALYZER)
    if(NOT CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
        message(FATAL_ERROR "MPVX_ENABLE_ANALYZER needs GCC (-fanalyzer)")
    endif()
    # With GCC's default search limits one large source needs over 3.7 GB; with these, about 1.8 GB.
    target_compile_options(mpvx_warnings INTERFACE -fanalyzer
        --param=analyzer-bb-explosion-factor=1 --param=analyzer-max-enodes-per-program-point=4)
endif()

# Tier 3: runtime & stack hardening (always active regardless of MPVX_ENABLE_WARNINGS)
add_library(mpvx_hardening INTERFACE)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(mpvx_hardening INTERFACE
        $<$<CONFIG:Debug>:-ftrivial-auto-var-init=pattern>
        $<$<NOT:$<CONFIG:Debug>>:-ftrivial-auto-var-init=zero>
    )
endif()
if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
    target_compile_definitions(mpvx_hardening INTERFACE
        $<$<CONFIG:Debug>:_GLIBCXX_ASSERTIONS>
    )
endif()

# Options for Slint's generated C++ translation units: not gated by our strict project warnings, and
# not analyzed (the analyzer would spend hours in them).
function(mpvx_set_generated_options target)
    set(_options -w)
    if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
        # They don't use reflection, and with -freflection GCC 16 takes far longer to compile the
        # destructors of large classes: 872 s instead of 66 s for the unit that holds MainWindow.
        list(APPEND _options -fno-reflection)
    endif()
    if(MPVX_ENABLE_ANALYZER)
        list(APPEND _options -fno-analyzer)
    endif()
    get_target_property(_srcs ${target} SOURCES)
    foreach(_src IN LISTS _srcs)
        if(_src MATCHES "slint_generated_.*\\.cpp$")
            set_source_files_properties("${_src}" PROPERTIES COMPILE_OPTIONS "${_options}")
        endif()
    endforeach()
endfunction()

# ==============================================================================
# mpvx_core Library (Playback and Media Management)
# ==============================================================================
add_library(mpvx_core STATIC
    src/player.cpp
    src/renderer.cpp
    src/library.cpp
    src/watch_history.cpp
    src/fs_util.cpp
    src/fuzzy.cpp
    src/file_filters.cpp
    src/media_meta.cpp
    src/toml_subset.cpp
    src/config.cpp
    src/keymap.cpp
    src/cloud_uri.cpp
    src/remote_uri.cpp
    src/local_source.cpp
    src/queue.cpp
    src/playlists.cpp
    src/gl_renderer.cpp
)

# Platform backends (docs/android-port-spec.md §3.2, §3.3): one definition of each port per platform.
set(MPVX_PLATFORM_SOURCES_linux
    src/platform/linux/paths_xdg.cpp
    src/platform/linux/url_opener_xdg.cpp
    src/platform/linux/file_dialog_linux.cpp
    src/platform/linux/debug_flag_env.cpp
    src/platform/linux/desktop_linux.cpp
)
set(MPVX_PLATFORM_SOURCES_android
    src/platform/android/paths_context.cpp
    src/platform/android/url_opener_intent.cpp
    src/platform/android/file_dialog_saf.cpp
    src/platform/android/log_logcat.cpp
    src/platform/android/gl_context_egl.cpp
    src/platform/android/jni_bridge.cpp
    src/platform/android/content_fd.cpp
    src/platform/android/saf_tree_source.cpp
    src/platform/android/fonts_android.cpp
    src/platform/android/desktop_android.cpp
)
target_sources(mpvx_core PRIVATE ${MPVX_PLATFORM_SOURCES_${MPVX_PLATFORM}})

# Compile-time capabilities (spec §3.4).
if(MPVX_PLATFORM STREQUAL "android")
    set(MPVX_CAP_DESKTOP false)
    set(MPVX_CAP_ANDROID true)
    set(MPVX_CAP_YTDLP false)
    set(MPVX_CAP_KEYBOARD_UI false)
    set(MPVX_CAP_IN_WINDOW_MINI false)
    set(MPVX_CAP_GL_VIDEO true)
else()
    set(MPVX_CAP_DESKTOP true)
    set(MPVX_CAP_ANDROID false)
    set(MPVX_CAP_YTDLP true)
    set(MPVX_CAP_KEYBOARD_UI true)
    set(MPVX_CAP_IN_WINDOW_MINI true)
    set(MPVX_CAP_GL_VIDEO false) # desktop switches in the Phase 0 GL renderer change
endif()
# @platform Slint library (spec §3.6): both directories export the same component names.
if(MPVX_PLATFORM STREQUAL "android")
    set(MPVX_UI_PLATFORM_DIR "${CMAKE_CURRENT_SOURCE_DIR}/ui/platform/android")
else()
    set(MPVX_UI_PLATFORM_DIR "${CMAKE_CURRENT_SOURCE_DIR}/ui/platform/desktop")
endif()
configure_file(include/mpvx/platform/caps.hpp.in
    "${CMAKE_CURRENT_BINARY_DIR}/generated/include/mpvx/platform/caps.hpp" @ONLY)

target_include_directories(mpvx_core
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<BUILD_INTERFACE:${CMAKE_CURRENT_BINARY_DIR}/generated/include>
        $<INSTALL_INTERFACE:include>
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
)

target_link_libraries(mpvx_core
    PUBLIC
        mpv::mpv
        Slint::Slint
        mpvx_warnings
        mpvx_hardening
        ${MPVX_EXTRA_DEPS}
)

if(MPVX_PLATFORM STREQUAL "linux" AND TARGET PkgConfig::SYSTEMD)
    target_link_libraries(mpvx_core PRIVATE PkgConfig::SYSTEMD)
    target_compile_definitions(mpvx_core PRIVATE MPVX_HAVE_PORTAL=1)
endif()
if(MPVX_PLATFORM STREQUAL "android")
    target_link_libraries(mpvx_core PUBLIC log EGL)
endif()

target_compile_features(mpvx_core PUBLIC cxx_std_26)
target_compile_options(mpvx_core PUBLIC ${MPVX_REFLECTION_FLAG_LIST})

# ==============================================================================
# Plugin SDK (docs/plugin-system-spec.md §16)
# ==============================================================================
if(MPVX_ENABLE_CLOUD OR MPVX_ENABLE_PLUGINS)
    add_subdirectory(sdk/cpp)

    # The keyring, for plugins and for the built-in Google Drive
    add_library(mpvx_secrets STATIC src/plugin/secret_store.cpp)
    target_include_directories(mpvx_secrets PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_link_libraries(mpvx_secrets PUBLIC mpvx_core mpvx::plugin_sdk PRIVATE mpvx_warnings)
    if(TARGET PkgConfig::SYSTEMD)
        target_link_libraries(mpvx_secrets PRIVATE PkgConfig::SYSTEMD)
        target_compile_definitions(mpvx_secrets PRIVATE MPVX_HAVE_SDBUS=1)
    else()
        target_compile_definitions(mpvx_secrets PRIVATE MPVX_HAVE_SDBUS=0)
    endif()
endif()

# ==============================================================================
# Google Drive's own code, shared by the plugin and the built-in version
# ==============================================================================
if(MPVX_ENABLE_CLOUD)
    # mpvx finds the plugins in "plugins" beside itself.
    if(MPVX_GDRIVE_PLUGIN)
        set(MPVX_GDRIVE_OUTPUT_DIR "${CMAKE_CURRENT_BINARY_DIR}/plugins/gdrive")
    else()
        set(MPVX_GDRIVE_OUTPUT_DIR "${CMAKE_CURRENT_BINARY_DIR}/plugins-unused/gdrive")
    endif()
    # mpvx looks for bundled plugins in <build>/plugins, so its intermediate files go elsewhere.
    add_subdirectory(plugins/gdrive ${CMAKE_BINARY_DIR}/plugin-build/gdrive)
endif()

# ==============================================================================
# mpvx_plugin Library (docs/plugin-system-spec.md §16)
# ==============================================================================
# The app talks to it through include/mpvx/plugin.hpp.
if(MPVX_ENABLE_PLUGINS)
    add_library(mpvx_plugin STATIC
        src/plugin/api.cpp
        src/plugin/api_account.cpp
        src/plugin/api_library.cpp
        src/plugin/api_media.cpp
        src/plugin/api_player.cpp
        src/plugin/api_source.cpp
        src/plugin/api_ui.cpp
        src/plugin/check.cpp
        src/plugin/consent.cpp
        src/plugin/cookies.cpp
        src/plugin/dialogs.cpp
        src/plugin/exec.cpp
        src/plugin/host.cpp
        src/plugin/host_commands.cpp
        src/plugin/host_install.cpp
        src/plugin/host_sources.cpp
        src/plugin/host_ui.cpp
        src/plugin/http_rules.cpp
        src/plugin/index.cpp
        src/plugin/index_client.cpp
        src/plugin/installer.cpp
        src/plugin/instance.cpp
        src/plugin/isolation.cpp
        src/plugin/item_ids.cpp
        src/plugin/jobs.cpp
        src/plugin/legacy_drive.cpp
        src/plugin/loop.cpp
        src/plugin/manifest.cpp
        src/plugin/media_access.cpp
        src/plugin/outbox.cpp
        src/plugin/packages.cpp
        src/plugin/player_watch.cpp
        src/plugin/process.cpp
        src/plugin/registry.cpp
        src/plugin/remote_hub.cpp
        src/plugin/remote_index.cpp
        src/plugin/remote_provider.cpp
        src/plugin/remote_stream.cpp
        src/plugin/remote_sync.cpp
        src/plugin/sandbox.cpp
        src/plugin/secrets.cpp
        src/plugin/settings.cpp
        src/plugin/sign_in.cpp
        src/plugin/supervisor.cpp
        src/plugin/trace.cpp
    )
    target_include_directories(mpvx_plugin PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_compile_definitions(mpvx_plugin PRIVATE MPVX_VERSION="${PROJECT_VERSION}")
    target_link_libraries(mpvx_plugin
        PUBLIC mpvx_core mpvx_secrets mpvx::plugin_sdk
        PRIVATE CURL::libcurl OpenSSL::Crypto PkgConfig::PSL mpvx_warnings
    )

    # Runs bwrap (§7.1). Its own small program: only libc and system calls, never instrumented.
    add_executable(mpvx-plugin-launch src/plugin/launch_main.cpp)
    target_link_libraries(mpvx-plugin-launch PRIVATE mpvx_warnings mpvx_hardening)
    target_compile_features(mpvx-plugin-launch PRIVATE cxx_std_26)
    target_compile_options(mpvx-plugin-launch PRIVATE -fno-exceptions -fno-rtti -fno-sanitize=all)
    target_link_options(mpvx-plugin-launch PRIVATE -nostdlib++ -fno-sanitize=all)
    set(MPVX_PLUGIN_LIBS mpvx_plugin)
    set(MPVX_PLUGIN_DEFS MPVX_HAS_PLUGINS=1)
else()
    set(MPVX_PLUGIN_LIBS "")
    set(MPVX_PLUGIN_DEFS MPVX_HAS_PLUGINS=0)
endif()

# ==============================================================================
# mpvx_cloud Library (Google Drive, docs/google-drive-spec.md §3.1, §9.1)
# ==============================================================================
# Only this library sees glaze and curl; the app talks to it through include/mpvx/cloud.hpp.
if(MPVX_ENABLE_CLOUD)
    add_library(mpvx_cloud STATIC
        src/cloud/drive_index.cpp
        src/cloud/drive_source.cpp
        src/cloud/drive_stream.cpp
        src/cloud/loopback.cpp
        src/cloud/service.cpp
    )
    target_include_directories(mpvx_cloud PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_link_libraries(mpvx_cloud
        PUBLIC mpvx_core mpvx_secrets mpvx_gdrive_core mpvx::plugin_sdk
        PRIVATE CURL::libcurl OpenSSL::Crypto mpvx_warnings
    )
    if(TARGET PkgConfig::SYSTEMD)
        target_link_libraries(mpvx_cloud PRIVATE PkgConfig::SYSTEMD)
        target_compile_definitions(mpvx_cloud PRIVATE MPVX_HAVE_SDBUS=1)
    else()
        target_compile_definitions(mpvx_cloud PRIVATE MPVX_HAVE_SDBUS=0)
    endif()
endif()
if(MPVX_ENABLE_CLOUD AND NOT MPVX_GDRIVE_PLUGIN)
    set(MPVX_CLOUD_LIBS mpvx_cloud)
    set(MPVX_CLOUD_DEFS MPVX_HAS_CLOUD=1)
else()
    set(MPVX_CLOUD_LIBS "")
    set(MPVX_CLOUD_DEFS MPVX_HAS_CLOUD=0)
endif()

# ==============================================================================
# mpvx Application Executable
# ==============================================================================
# App glue that uses the Slint-generated MainWindow, shared by the app and the tests.
set(MPVX_APP_SOURCES
    ${CMAKE_CURRENT_SOURCE_DIR}/src/app/config_bridge.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/app/key_controller.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/app/renderer_policy.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/app/keybinds_controller.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/app/settings_controller.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/app/cloud_controller.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/app/queue_builder.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/app/end_hud_controller.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/app/mini_player_controller.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/app/picker_ui_controller.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/app/playlist_picker.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/app/playlist_controller.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/app/queue_controller.cpp
)
if(MPVX_ENABLE_PLUGINS)
    list(APPEND MPVX_APP_SOURCES
        ${CMAKE_CURRENT_SOURCE_DIR}/src/app/plugin_app.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/src/app/plugin_bridge.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/src/app/plugin_controller.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/src/app/plugin_dialogs.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/src/app/plugin_pages.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/src/app/plugin_rows.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/src/app/plugin_sources.cpp
    )
endif()
# Video output backend, chosen by the gl_video capability (spec §3.4, §5.3.1).
if(MPVX_CAP_GL_VIDEO STREQUAL "true")
    list(APPEND MPVX_APP_SOURCES ${CMAKE_CURRENT_SOURCE_DIR}/src/app/video_output_gl.cpp)
else()
    list(APPEND MPVX_APP_SOURCES ${CMAKE_CURRENT_SOURCE_DIR}/src/app/video_output_sw.cpp)
endif()

# Slint language edition: slint-project.json is the single source (the LSP and viewer read it
# directly). slint_target_sources compiles .slint files, not the project file, so pass it on.
file(READ "${CMAKE_CURRENT_SOURCE_DIR}/slint-project.json" _SLINT_PROJECT_JSON)
string(JSON MPVX_SLINT_EDITION GET "${_SLINT_PROJECT_JSON}" edition)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/slint-project.json")

# The generated UI code is one ~2.7 MB translation unit by default; at -O3 it compiles serially
# for minutes. Splitting it lets the build compile the pieces in parallel.
set(MPVX_SLINT_COMPILATION_UNITS 8 CACHE STRING "Number of .cpp files the Slint compiler generates per target")

# The app glue and the generated UI as one set of objects. `DEBUG_INFO` adds Slint's element debug
# info, which tests need to query the UI with slint::testing::ElementHandle (accessible labels,
# default actions).
function(mpvx_add_app_objects target)
    cmake_parse_arguments(ARG "DEBUG_INFO" "" "" ${ARGN})
    add_library(${target} OBJECT ${MPVX_APP_SOURCES})
    target_include_directories(${target} PUBLIC ${CMAKE_SOURCE_DIR}/src)
    target_link_libraries(${target} PUBLIC mpvx_core ${MPVX_CLOUD_LIBS} ${MPVX_PLUGIN_LIBS} Slint::Slint PRIVATE mpvx_warnings)
    target_compile_definitions(${target} PUBLIC ${MPVX_CLOUD_DEFS} ${MPVX_PLUGIN_DEFS})
    target_compile_features(${target} PUBLIC cxx_std_26)
    # The translation domain defaults to the target name.
    set_target_properties(${target} PROPERTIES SLINT_TRANSLATION_DOMAIN mpvx)
    if(ARG_DEBUG_INFO)
        set(SLINT_COMPILER_ENV_VARS SLINT_EMIT_DEBUG_INFO=1)
    endif()
    slint_target_sources(${target}
        ${CMAKE_SOURCE_DIR}/ui/app-window.slint
        EDITION ${MPVX_SLINT_EDITION}
        LIBRARY_PATHS platform=${MPVX_UI_PLATFORM_DIR}
        COMPILATION_UNITS ${MPVX_SLINT_COMPILATION_UNITS}
    )
    mpvx_set_generated_options(${target})
endfunction()

# The app and the tests link the same objects, so the UI is compiled once. Only Release keeps a
# separate copy for the tests (tests/CMakeLists.txt): the shipped binary carries no debug info.
if(CMAKE_BUILD_TYPE MATCHES "^(Release|MinSizeRel)$")
    mpvx_add_app_objects(mpvx_app)
else()
    mpvx_add_app_objects(mpvx_app DEBUG_INFO)
endif()

if(MPVX_PLATFORM STREQUAL "android")
    # Android: the app is a shared library loaded by NativeActivity. Slint's runtime library owns
    # android_main and calls slint_main(), defined in the Android entry (spec §3.5, §4.2).
    add_library(mpvx SHARED
        src/platform/android/entry.cpp
        src/app/app_run.cpp
    )
    target_link_libraries(mpvx PRIVATE mpvx_app mpvx::avcodec mpvx_warnings android EGL)
else()
    add_executable(mpvx
        src/platform/linux/main.cpp
        src/platform/linux/plugin_args.cpp
        src/app/app_run.cpp
    )
    target_include_directories(mpvx PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_link_libraries(mpvx PRIVATE mpvx_app mpvx_warnings)
    if(MPVX_ENABLE_PLUGINS)
        add_dependencies(mpvx mpvx-plugin-launch)  # started from the folder of mpvx
    endif()
    if(MPVX_GDRIVE_PLUGIN)
        add_dependencies(mpvx mpvx-gdrive)
    endif()
endif()
target_compile_definitions(mpvx PRIVATE MPVX_DEBUG_SWITCHES=$<BOOL:${MPVX_DEBUG_SWITCHES}>)
target_compile_features(mpvx PRIVATE cxx_std_26)

# Linker RPATH & rpath-link configuration for Linux
if(MPVX_PLATFORM STREQUAL "linux")
    set(_DEPS_LIB_DIR "${CMAKE_CURRENT_SOURCE_DIR}/.deps/libmpv/lib")
    if(Slint_DIR)
        get_filename_component(_SLINT_DIR "${Slint_DIR}/../.." ABSOLUTE)
    endif()
    if(_SLINT_DIR)
        set_target_properties(mpvx PROPERTIES
            BUILD_RPATH "${_SLINT_DIR};${_DEPS_LIB_DIR}"
            # Installed: the private copies next to it (see Installation), never this checkout.
            INSTALL_RPATH "$ORIGIN/../lib/mpvx"
            INSTALL_RPATH_USE_LINK_PATH FALSE
        )
        target_link_options(mpvx PRIVATE
            # RPATH, not RUNPATH: it also applies to what the bundled libraries load.
            "-Wl,--disable-new-dtags"
            "-Wl,-rpath-link,${_DEPS_LIB_DIR}"
            "-Wl,-rpath-link,${_SLINT_DIR}"
        )
    endif()
endif()

# ==============================================================================
# Installation
# ==============================================================================
include(GNUInstallDirs)
if(MPVX_PLATFORM STREQUAL "linux")
    install(TARGETS mpvx
        RUNTIME_DEPENDENCY_SET mpvx_runtime
        RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
    )
    # Libraries that come from this checkout (.deps, the CPM cache, the build directory) go to
    # <prefix>/lib/mpvx; system libraries are left to the system.
    set(_bundled_roots "")
    foreach(_root IN ITEMS "${CMAKE_SOURCE_DIR}" "${CMAKE_BINARY_DIR}" "${CPM_SOURCE_CACHE}")
        if(_root)
            string(REGEX REPLACE "([][+.*()^$?|\\\\])" "\\\\\\1" _root "${_root}")
            list(APPEND _bundled_roots "^${_root}/")
        endif()
    endforeach()
    install(RUNTIME_DEPENDENCY_SET mpvx_runtime
        DIRECTORIES "${_SLINT_DIR}" "${_DEPS_LIB_DIR}"
        POST_INCLUDE_REGEXES ${_bundled_roots}
        POST_EXCLUDE_REGEXES ".*"
        LIBRARY DESTINATION lib/mpvx
    )
    if(MPVX_ENABLE_PLUGINS)
        install(TARGETS mpvx-plugin-launch RUNTIME DESTINATION lib/mpvx)
        # For systems whose AppArmor restricts user namespaces (docs/plugin-system-spec.md §16). A
        # package installs it in /etc/apparmor.d; without one, the user does that once. Filled in
        # while installing, because `cmake --install` can be given another prefix.
        install(CODE "set(MPVX_PLUGIN_LAUNCH_PATH \"\${CMAKE_INSTALL_PREFIX}/lib/mpvx/mpvx-plugin-launch\")
            configure_file(\"${CMAKE_CURRENT_SOURCE_DIR}/packaging/apparmor/mpvx-plugin-launch.in\"
                \"\$ENV{DESTDIR}\${CMAKE_INSTALL_PREFIX}/share/mpvx/apparmor/mpvx-plugin-launch\" @ONLY)")
    endif()
    if(MPVX_GDRIVE_PLUGIN)
        install(TARGETS mpvx-gdrive RUNTIME DESTINATION lib/mpvx/plugins/gdrive/bin)
        install(FILES plugins/gdrive/mpvx-plugin.json plugins/gdrive/README.md LICENSE DESTINATION lib/mpvx/plugins/gdrive)
    endif()
else()
    install(TARGETS mpvx LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR})
endif()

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
        ${CMAKE_CURRENT_SOURCE_DIR}/plugins/*.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/plugins/*.hpp
        ${CMAKE_CURRENT_SOURCE_DIR}/sdk/*.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/sdk/*.hpp
        ${CMAKE_CURRENT_SOURCE_DIR}/src/*.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/src/*.hpp
        ${CMAKE_CURRENT_SOURCE_DIR}/tests/*.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/tests/*.hpp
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
