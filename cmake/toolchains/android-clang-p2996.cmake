# Android cross toolchain (MPVX_ANDROID_ABI: arm64-v8a, or x86_64 for emulators and Waydroid): the pinned clang-p2996 reflection compiler with its hermetic
# libc++ (std::__p2996), against the NDK sysroot (docs/android-port-spec.md §4.1, §4.5).
# Built by `task android:toolchain`. Used by the android-* presets.
#
# CMAKE_SYSTEM_NAME stays "Linux" so CMake's built-in Android support does not swap in the NDK's
# own clang; ANDROID / ANDROID_ABI / ANDROID_PLATFORM are set for code (Slint's CMake) that
# keys off the NDK toolchain variables.

set(CMAKE_SYSTEM_NAME Linux)
set(ANDROID ON)
set(MPVX_ANDROID_ABI arm64-v8a CACHE STRING "Android ABI: arm64-v8a or x86_64")
list(APPEND CMAKE_TRY_COMPILE_PLATFORM_VARIABLES MPVX_ANDROID_ABI)
if(MPVX_ANDROID_ABI STREQUAL "arm64-v8a")
    set(CMAKE_SYSTEM_PROCESSOR aarch64)
elseif(MPVX_ANDROID_ABI STREQUAL "x86_64")
    set(CMAKE_SYSTEM_PROCESSOR x86_64)
else()
    message(FATAL_ERROR "MPVX_ANDROID_ABI must be arm64-v8a or x86_64, got '${MPVX_ANDROID_ABI}'")
endif()
set(ANDROID_ABI ${MPVX_ANDROID_ABI})
set(MPVX_ANDROID_API 29 CACHE STRING "Android minSdk / API level the native code targets")
set(ANDROID_PLATFORM android-${MPVX_ANDROID_API})

get_filename_component(_mpvx_root "${CMAKE_CURRENT_LIST_DIR}/../.." ABSOLUTE)
set(MPVX_CLANG_PREFIX "${_mpvx_root}/.deps/android/clang-p2996/install" CACHE PATH "clang-p2996 install prefix")
if(NOT DEFINED MPVX_ANDROID_NDK)
    if(DEFINED ENV{ANDROID_NDK_ROOT})
        set(MPVX_ANDROID_NDK "$ENV{ANDROID_NDK_ROOT}" CACHE PATH "Android NDK root")
    else()
        message(FATAL_ERROR "Set ANDROID_NDK_ROOT (task android:configure does) or MPVX_ANDROID_NDK")
    endif()
endif()
set(CMAKE_ANDROID_NDK "${MPVX_ANDROID_NDK}")
set(ANDROID_NDK "${MPVX_ANDROID_NDK}")

set(_ndk_tc "${MPVX_ANDROID_NDK}/toolchains/llvm/prebuilt/linux-x86_64")
set(_target ${CMAKE_SYSTEM_PROCESSOR}-linux-android${MPVX_ANDROID_API})
set(_libcxx "${MPVX_CLANG_PREFIX}/android/${CMAKE_SYSTEM_PROCESSOR}")
# Each ABI's own libunwind.a; without this clang takes the arm64 one, next to its builtins.
file(GLOB _unwind "${MPVX_CLANG_PREFIX}/lib/clang/*/lib/linux/${CMAKE_SYSTEM_PROCESSOR}")

set(CMAKE_C_COMPILER "${MPVX_CLANG_PREFIX}/bin/clang")
set(CMAKE_CXX_COMPILER "${MPVX_CLANG_PREFIX}/bin/clang++")
# The compilers are absolute paths, so a ccache directory in PATH never applies to them.
find_program(MPVX_CCACHE ccache)
if(MPVX_CCACHE AND NOT DEFINED CMAKE_CXX_COMPILER_LAUNCHER)
    set(CMAKE_CXX_COMPILER_LAUNCHER "${MPVX_CCACHE}" CACHE STRING "Compiler launcher")
endif()
set(CMAKE_C_COMPILER_TARGET ${_target})
set(CMAKE_CXX_COMPILER_TARGET ${_target})
set(CMAKE_ASM_COMPILER_TARGET ${_target})
set(CMAKE_SYSROOT "${_ndk_tc}/sysroot")
set(CMAKE_AR "${_ndk_tc}/bin/llvm-ar" CACHE FILEPATH "")
set(CMAKE_RANLIB "${_ndk_tc}/bin/llvm-ranlib" CACHE FILEPATH "")
set(CMAKE_STRIP "${_ndk_tc}/bin/llvm-strip" CACHE FILEPATH "")
set(CMAKE_NM "${_ndk_tc}/bin/llvm-nm" CACHE FILEPATH "")
set(CMAKE_OBJCOPY "${_ndk_tc}/bin/llvm-objcopy" CACHE FILEPATH "")

set(CMAKE_POSITION_INDEPENDENT_CODE ON)
set(CMAKE_C_FLAGS_INIT "-fPIC -fno-limit-debug-info")
set(CMAKE_CXX_FLAGS_INIT "-fPIC -fno-limit-debug-info -nostdinc++ -isystem ${_libcxx}/include/c++/v1")

# libc++/libc++abi are linked statically and stay hidden (hermetic build), so they never clash with
# the NDK libc++_shared.so that libmpv and Skia load into the same process.
set(_link "-fuse-ld=lld -L${_unwind} -rtlib=compiler-rt -unwindlib=libunwind -nostdlib++ ${_libcxx}/lib/libc++.a -lm -ldl -Wl,-z,max-page-size=16384 -Wl,--build-id=sha1")
set(CMAKE_EXE_LINKER_FLAGS_INIT "${_link}")
set(CMAKE_SHARED_LINKER_FLAGS_INIT "${_link} -Wl,--no-undefined")
set(CMAKE_MODULE_LINKER_FLAGS_INIT "${_link}")

set(CMAKE_FIND_ROOT_PATH "${CMAKE_SYSROOT}" "${_mpvx_root}/.deps/android")
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_PACKAGE ONLY)

# Rust (Slint's runtime library) links through the NDK's clang driver for the same API level.
string(TOUPPER "${CMAKE_SYSTEM_PROCESSOR}" _cpu_upper)
set(ENV{CARGO_TARGET_${_cpu_upper}_LINUX_ANDROID_LINKER} "${_ndk_tc}/bin/${_target}-clang")
set(ENV{CC_${CMAKE_SYSTEM_PROCESSOR}_linux_android} "${_ndk_tc}/bin/${_target}-clang")
set(ENV{CXX_${CMAKE_SYSTEM_PROCESSOR}_linux_android} "${_ndk_tc}/bin/${_target}-clang++")
set(ENV{AR_${CMAKE_SYSTEM_PROCESSOR}_linux_android} "${_ndk_tc}/bin/llvm-ar")
