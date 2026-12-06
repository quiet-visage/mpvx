# Host (x86_64 Linux) build with the pinned clang-p2996 compiler and its libc++: spike S1
# (docs/android-port-spec.md §4.1, §15) and the second-compiler check of `task check`.
get_filename_component(_mpvx_root "${CMAKE_CURRENT_LIST_DIR}/../.." ABSOLUTE)
set(MPVX_CLANG_PREFIX "${_mpvx_root}/.deps/android/clang-p2996/install" CACHE PATH "clang-p2996 install prefix")
set(CMAKE_C_COMPILER "${MPVX_CLANG_PREFIX}/bin/clang")
set(CMAKE_CXX_COMPILER "${MPVX_CLANG_PREFIX}/bin/clang++")
set(CMAKE_CXX_FLAGS_INIT "-stdlib=libc++")
set(_libdir "${MPVX_CLANG_PREFIX}/lib/x86_64-unknown-linux-gnu")
set(CMAKE_EXE_LINKER_FLAGS_INIT "-stdlib=libc++ -fuse-ld=lld -Wl,-rpath,${_libdir}")
set(CMAKE_SHARED_LINKER_FLAGS_INIT "-stdlib=libc++ -fuse-ld=lld -Wl,-rpath,${_libdir}")
