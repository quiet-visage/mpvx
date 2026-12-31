# cmake/Dependencies.cmake

include("${CMAKE_CURRENT_LIST_DIR}/CPM.cmake")

# 1. libmpv Dependency
list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_LIST_DIR}")
if(MPVX_PLATFORM STREQUAL "android")
    # Built by `task android:deps` from mpv-android's buildscripts (docs/android-port-spec.md §4.3).
    if(ANDROID_ABI STREQUAL "x86_64")
        set(_mpvx_mpv_arch x86_64)
    else()
        set(_mpvx_mpv_arch arm64)
    endif()
    set(MPVX_MPV_PREFIX "${CMAKE_SOURCE_DIR}/.deps/android/mpv-android/buildscripts/prefix/${_mpvx_mpv_arch}"
        CACHE PATH "Install prefix of the Android libmpv build")
    if(NOT EXISTS "${MPVX_MPV_PREFIX}/lib/libmpv.so")
        message(FATAL_ERROR "libmpv for Android not found in ${MPVX_MPV_PREFIX}: run task android:deps")
    endif()
    add_library(mpv::mpv SHARED IMPORTED)
    set_target_properties(mpv::mpv PROPERTIES
        IMPORTED_LOCATION "${MPVX_MPV_PREFIX}/lib/libmpv.so"
        IMPORTED_NO_SONAME OFF
        INTERFACE_INCLUDE_DIRECTORIES "${MPVX_MPV_PREFIX}/include")
    # libavcodec is reached directly only for av_jni_set_java_vm (spec §5.3.2, C11).
    add_library(mpvx::avcodec SHARED IMPORTED)
    set_target_properties(mpvx::avcodec PROPERTIES
        IMPORTED_LOCATION "${MPVX_MPV_PREFIX}/lib/libavcodec.so"
        INTERFACE_INCLUDE_DIRECTORIES "${MPVX_MPV_PREFIX}/include")
    set(MPV_LIBRARY "${MPVX_MPV_PREFIX}/lib/libmpv.so")
    set(MPV_INCLUDE_DIR "${MPVX_MPV_PREFIX}/include")
    set(mpv_FOUND TRUE)
else()
    find_package(mpv QUIET)
endif()

if(NOT mpv_FOUND)
    # Automatically run setup-deps.sh if libmpv is not yet downloaded
    message(STATUS "libmpv not found on system. Checking/running local dependency setup...")
    execute_process(
        COMMAND "${CMAKE_CURRENT_SOURCE_DIR}/scripts/setup-deps.sh"
        RESULT_VARIABLE _SETUP_RESULT
    )
    if(NOT _SETUP_RESULT EQUAL 0)
        message(FATAL_ERROR "Failed to run setup-deps.sh to obtain libmpv")
    endif()
    find_package(mpv REQUIRED)
endif()

message(STATUS "Found libmpv: ${MPV_LIBRARY} (includes: ${MPV_INCLUDE_DIR})")

# Look for input device libraries (required by Slint on Linux)
set(MPVX_EXTRA_DEPS "")
set(_mpvx_input_deps input mtdev evdev wacom)
if(MPVX_PLATFORM STREQUAL "android")
    set(_mpvx_input_deps "")
endif()
foreach(_dep ${_mpvx_input_deps})
    find_library(LIB_${_dep} NAMES ${_dep} HINTS "${CMAKE_CURRENT_SOURCE_DIR}/.deps/libmpv/lib")
    if(LIB_${_dep} AND NOT TARGET mpvx::${_dep})
        add_library(mpvx::${_dep} UNKNOWN IMPORTED)
        set_target_properties(mpvx::${_dep} PROPERTIES
            IMPORTED_LOCATION "${LIB_${_dep}}"
        )
        list(APPEND MPVX_EXTRA_DEPS mpvx::${_dep})
    endif()
endforeach()

# Optional: sd-bus (libsystemd) to reach the XDG Desktop Portal file chooser.
# Without it the file pickers fall back to zenity / kdialog.
find_package(PkgConfig QUIET)
if(PkgConfig_FOUND AND MPVX_PLATFORM STREQUAL "linux")
    pkg_check_modules(SYSTEMD IMPORTED_TARGET libsystemd)
endif()
if(MPVX_PLATFORM STREQUAL "android")
    # No desktop session services on Android (spec §3.1).
elseif(TARGET PkgConfig::SYSTEMD)
    message(STATUS "Found libsystemd ${SYSTEMD_VERSION}: native file picker via XDG Desktop Portal enabled")
else()
    message(WARNING "libsystemd development files not found (Fedora: systemd-devel, Debian: libsystemd-dev). "
                    "File pickers will only work when zenity or kdialog is installed.")
endif()

# Plugins (docs/plugin-system-spec.md §16): system libcurl and OpenSSL, and header-only glaze for JSON, included only from .cpp files.
if(MPVX_ENABLE_PLUGINS)
    find_package(CURL 8.0 REQUIRED)
    find_package(OpenSSL REQUIRED COMPONENTS Crypto)
    CPMAddPackage(
        NAME glaze
        GITHUB_REPOSITORY stephenberry/glaze
        VERSION 9.1.0
        DOWNLOAD_ONLY YES
    )
    if(NOT TARGET mpvx_glaze)
        add_library(mpvx_glaze INTERFACE)
        target_include_directories(mpvx_glaze SYSTEM INTERFACE "${glaze_SOURCE_DIR}/include")
    endif()
endif()

# The registrable domain of a site, for browser sign-ins (docs/plugin-system-spec.md §10.9).
if(MPVX_ENABLE_PLUGINS)
    pkg_check_modules(PSL REQUIRED IMPORTED_TARGET libpsl)
endif()

# 2. Slint GUI Toolkit
if(MPVX_PLATFORM STREQUAL "android")
    # Built from source with Slint's own CMake (Corrosion + cargo for the ABI's Rust target). It
    # selects the Android backend and the Skia renderer, and its runtime library provides
    # android_main, which calls our slint_main() (docs/android-port-spec.md §4.2).
    set(MPVX_SLINT_SOURCE_DIR "${CMAKE_SOURCE_DIR}/.deps/android/slint" CACHE PATH "Slint source checkout (task android:deps)")
    if(NOT EXISTS "${MPVX_SLINT_SOURCE_DIR}/api/cpp/CMakeLists.txt")
        message(FATAL_ERROR "Slint source not found in ${MPVX_SLINT_SOURCE_DIR}: run task android:deps")
    endif()
    # The .slint -> C++ compiler runs on the host: reuse the desktop prebuilt of the same version.
    file(GLOB _mpvx_host_slint_compiler "${CMAKE_SOURCE_DIR}/.cpm-cache/slintprebuilt/*/bin/slint-compiler")
    if(_mpvx_host_slint_compiler)
        list(GET _mpvx_host_slint_compiler 0 _mpvx_host_slint_compiler)
        set(SLINT_COMPILER "${_mpvx_host_slint_compiler}" CACHE STRING "" FORCE)
    else()
        set(SLINT_COMPILER "download" CACHE STRING "" FORCE)
    endif()
    set(SLINT_FEATURE_TESTING ON CACHE BOOL "" FORCE) # headless UI tests on device (spec §11.1 T-ui)
    # Skia tries its wgpu (Vulkan) surface before OpenGL unless the opengl feature is on. The video
    # path (GlVideoRenderer) needs Slint to render with GL ES so mpv can share its context.
    set(SLINT_FEATURE_RENDERER_SKIA_OPENGL ON CACHE BOOL "" FORCE)
    set(SLINT_FEATURE_BACKEND_WINIT OFF CACHE BOOL "" FORCE)
    set(SLINT_FEATURE_SYSTEM_TRAY OFF CACHE BOOL "" FORCE)
    add_subdirectory("${MPVX_SLINT_SOURCE_DIR}/api/cpp" "${CMAKE_BINARY_DIR}/_deps/slint-build" EXCLUDE_FROM_ALL SYSTEM)
    # Slint force-caches BUILD_SHARED_LIBS=ON on Android (its runtime must be a .so). Keep the rest
    # of the build static: every shared library would carry its own copy of the hermetic libc++.
    set(BUILD_SHARED_LIBS OFF)
    # With an external compiler, Slint defines slint_target_sources() only in its installed
    # package config; do here what that config does.
    if(NOT TARGET Slint::slint-compiler)
        add_executable(Slint::slint-compiler IMPORTED GLOBAL)
        set_target_properties(Slint::slint-compiler PROPERTIES IMPORTED_LOCATION "${SLINT_COMPILER}")
    endif()
    # The APK can't read files from the build machine: compile images and fonts into the binary.
    # (Slint defaults to embedding only for the web and iOS.)
    set(DEFAULT_SLINT_EMBED_RESOURCES embed-files CACHE STRING "" FORCE)
    if(NOT COMMAND slint_target_sources)
        include("${MPVX_SLINT_SOURCE_DIR}/api/cpp/cmake/SlintMacro.cmake")
    endif()
    set(Slint_FOUND TRUE)
    set(Slint_DIR "${MPVX_SLINT_SOURCE_DIR}/api/cpp")
endif()

# First check if Slint is installed locally on the system
if(NOT Slint_FOUND)
    find_package(Slint QUIET)
endif()

if(NOT Slint_FOUND)
    message(STATUS "Slint not found locally on system. Using CPM to fetch Slint C++ SDK...")

    set(SLINT_VERSION "1.19.0")
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64")
        set(SLINT_URL "https://github.com/slint-ui/slint/releases/download/v${SLINT_VERSION}/Slint-cpp-${SLINT_VERSION}-Linux-x86_64.tar.gz")
        set(SLINT_SHA256 8637927d05b90ab4c52c283490c0293d9d28ad3746c09fefead8da40170216b7)
    elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND CMAKE_SYSTEM_PROCESSOR MATCHES "aarch64|arm64")
        set(SLINT_URL "https://github.com/slint-ui/slint/releases/download/v${SLINT_VERSION}/Slint-cpp-${SLINT_VERSION}-Linux-arm64.tar.gz")
        set(SLINT_SHA256 1c288850f871de18215227500d9b90df0ec557f2b199d22e88632a526f7279b0)
    else()
        message(FATAL_ERROR "Unsupported platform for prebuilt Slint binary. Please install Slint or Rust toolchain.")
    endif()

    CPMAddPackage(
        NAME SlintPrebuilt
        URL "${SLINT_URL}"
        URL_HASH "SHA256=${SLINT_SHA256}"
        DOWNLOAD_ONLY YES
    )

    list(PREPEND CMAKE_PREFIX_PATH "${SlintPrebuilt_SOURCE_DIR}")
    set(Slint_DIR "${SlintPrebuilt_SOURCE_DIR}/lib/cmake/Slint")
    find_package(Slint REQUIRED CONFIG)
endif()

message(STATUS "Found Slint: ${Slint_DIR}")

# 3. Test dependencies (Catch2)
if(MPVX_BUILD_TESTS)
    CPMAddPackage(
        NAME Catch2
        GITHUB_REPOSITORY catchorg/Catch2
        VERSION 3.7.1
        SYSTEM YES
    )
endif()
