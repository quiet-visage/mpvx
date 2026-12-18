add_executable(mpvx_tests
    test_player.cpp
    test_renderer.cpp
    test_controls_ui.cpp
    test_library.cpp
    test_fuzzy.cpp
    test_watch_history.cpp
    test_picker_ui.cpp
    test_mini_player_ui.cpp
    test_reflect.cpp
    test_config.cpp
    test_keymap.cpp
    test_settings_ui.cpp
    test_renderer_policy.cpp
    test_media_meta.cpp
    test_glass_ui.cpp
    test_queue.cpp
    test_end_hud_ui.cpp
    test_playlists.cpp
    test_playlist_ui.cpp
    test_queue_ui.cpp
    platform/contract/test_ports_contract.cpp
    ${MPVX_APP_SOURCES}
)
# Platform tests (docs/android-port-spec.md §11.1, T-platform): own platform only.
if(MPVX_PLATFORM STREQUAL "linux")
    target_sources(mpvx_tests PRIVATE test_file_dialog.cpp)
else()
    # libslint_cpp.so references the app's slint_main(); the test binary provides an empty one.
    target_sources(mpvx_tests PRIVATE support/android_test_main.cpp)
endif()
target_include_directories(mpvx_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
if(MPVX_ENABLE_CLOUD)
    target_sources(mpvx_tests PRIVATE
        support/fake_google.cpp
        test_cloud_json.cpp
        test_cloud_links.cpp
        test_cloud_oauth.cpp
        test_cloud_token.cpp
        test_cloud_secret.cpp
        test_cloud_accounts.cpp
        test_cloud_stream.cpp
        test_cloud_index.cpp
        test_cloud_ytdlp.cpp
        test_cloud_transfer.cpp
        test_cloud_ui.cpp
    )
    target_link_libraries(mpvx_tests PRIVATE mpvx_cloud CURL::libcurl mpvx_glaze)
    if(TARGET PkgConfig::SYSTEMD)
        target_link_libraries(mpvx_tests PRIVATE PkgConfig::SYSTEMD)
        target_compile_definitions(mpvx_tests PRIVATE MPVX_HAVE_SDBUS=1)
    endif()
    target_compile_definitions(mpvx_tests PRIVATE MPVX_HAS_CLOUD=1
        MPVX_TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/data"
        MPVX_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
endif()
target_include_directories(mpvx_tests PRIVATE ${CMAKE_SOURCE_DIR}/src)

target_link_libraries(mpvx_tests
    PRIVATE
        mpvx_core
        Slint::Slint
        Catch2::Catch2WithMain
        mpvx_warnings
)

target_compile_features(mpvx_tests PRIVATE cxx_std_26)

# Element debug info lets tests query the UI with slint::testing::ElementHandle
# (accessible labels, default actions). Test target only; the app build is unaffected.
set(SLINT_COMPILER_ENV_VARS SLINT_EMIT_DEBUG_INFO=1)
slint_target_sources(mpvx_tests
    ../ui/app-window.slint
    EDITION ${MPVX_SLINT_EDITION}
    LIBRARY_PATHS platform=${MPVX_UI_PLATFORM_DIR}
    COMPILATION_UNITS ${MPVX_SLINT_COMPILATION_UNITS}
)
mpvx_suppress_generated_warnings(mpvx_tests)
unset(SLINT_COMPILER_ENV_VARS)

if(MPVX_PLATFORM STREQUAL "linux")
    set(_DEPS_LIB_DIR "${CMAKE_SOURCE_DIR}/.deps/libmpv/lib")
    get_target_property(_SLINT_LOC Slint::Slint IMPORTED_LOCATION)
    if(_SLINT_LOC)
        get_filename_component(_SLINT_DIR "${_SLINT_LOC}" DIRECTORY)
        set_target_properties(mpvx_tests PROPERTIES
            BUILD_RPATH "${_SLINT_DIR};${_DEPS_LIB_DIR}"
            INSTALL_RPATH "${_SLINT_DIR};${_DEPS_LIB_DIR}"
        )
        target_link_options(mpvx_tests PRIVATE
            "-Wl,--disable-new-dtags"
            "-Wl,-rpath,${_DEPS_LIB_DIR}"
            "-Wl,-rpath,${_SLINT_DIR}"
            "-Wl,-rpath-link,${_DEPS_LIB_DIR}"
            "-Wl,-rpath-link,${_SLINT_DIR}"
        )
    endif()
endif()

if(MPVX_BUILD_FUZZERS)
    add_subdirectory(fuzz)
endif()

include(CTest)
if(CMAKE_CROSSCOMPILING)
    # The binary runs on the device through `task android:test`, not through ctest.
    return()
endif()
if(EXISTS "${Catch2_SOURCE_DIR}/extras/Catch.cmake")
    list(APPEND CMAKE_MODULE_PATH "${Catch2_SOURCE_DIR}/extras")
    include(Catch)
    catch_discover_tests(mpvx_tests
        PROPERTIES
            ENVIRONMENT "LD_LIBRARY_PATH=${_DEPS_LIB_DIR}:${_SLINT_DIR}:$ENV{LD_LIBRARY_PATH}"
    )
else()
    add_test(NAME mpvx_unit_tests COMMAND mpvx_tests)
endif()

# Compile-fail check: enum_cast between enums with different enumerator names must not build.
add_test(NAME compile_fail_enum_cast_mismatch
    COMMAND ${CMAKE_CXX_COMPILER} -std=c++26 ${MPVX_REFLECTION_FLAG_LIST} -fsyntax-only
            -I${CMAKE_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/compile_fail/enum_cast_mismatch.cpp)
set_tests_properties(compile_fail_enum_cast_mismatch PROPERTIES
    PASS_REGULAR_EXPRESSION "enumerator names differ")

# Compile-fail check: a typo in a default keybind fails the build (spec §8.1, §8.3).
add_test(NAME compile_fail_bind_typo
    COMMAND ${CMAKE_CXX_COMPILER} -std=c++26 ${MPVX_REFLECTION_FLAG_LIST} -fsyntax-only
            -I${CMAKE_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/compile_fail/bind_typo.cpp)
set_tests_properties(compile_fail_bind_typo PROPERTIES
    PASS_REGULAR_EXPRESSION "unknown modifier")

# UI lint (docs/glass-visual-language-ui-spec.md §17, §19.3): theme tokens only, no
# inner-shadow + border on one element, and icons use the neutral icon ramp.
find_program(MPVX_PYTHON3 python3)
if(MPVX_PYTHON3)
    add_test(NAME lint_ui COMMAND ${MPVX_PYTHON3} ${CMAKE_SOURCE_DIR}/scripts/lint-ui.py ${CMAKE_SOURCE_DIR})
endif()
