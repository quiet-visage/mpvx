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
    test_remote_uri.cpp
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
)
if(CMAKE_BUILD_TYPE MATCHES "^(Release|MinSizeRel)$")
    mpvx_add_app_objects(mpvx_app_testing DEBUG_INFO)
    target_link_libraries(mpvx_tests PRIVATE mpvx_app_testing)
else()
    target_link_libraries(mpvx_tests PRIVATE mpvx_app)
endif()
# Platform tests (docs/android-port-spec.md §11.1, T-platform): own platform only.
if(MPVX_PLATFORM STREQUAL "linux")
    target_sources(mpvx_tests PRIVATE test_file_dialog.cpp)
else()
    # libslint_cpp.so references the app's slint_main(); the test binary provides an empty one.
    target_sources(mpvx_tests PRIVATE support/android_test_main.cpp)
endif()
target_include_directories(mpvx_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
if(MPVX_ENABLE_CLOUD)
    # The plugin's own tests, which move to its repository with it.
    set(_GDRIVE_TESTS ${CMAKE_SOURCE_DIR}/plugins/gdrive/tests)
    target_sources(mpvx_tests PRIVATE
        ${_GDRIVE_TESTS}/test_gdrive_accounts.cpp
        ${_GDRIVE_TESTS}/test_gdrive_library.cpp
        ${_GDRIVE_TESTS}/test_gdrive_saving.cpp
        ${_GDRIVE_TESTS}/test_gdrive_streams.cpp
        test_sdk_client.cpp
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
    )
    if(NOT MPVX_GDRIVE_PLUGIN)
        target_sources(mpvx_tests PRIVATE test_cloud_ui.cpp)
    endif()
    target_link_libraries(mpvx_tests PRIVATE mpvx_cloud mpvx_gdrive CURL::libcurl mpvx_glaze)
    if(TARGET PkgConfig::SYSTEMD)
        target_link_libraries(mpvx_tests PRIVATE PkgConfig::SYSTEMD)
        target_compile_definitions(mpvx_tests PRIVATE MPVX_HAVE_SDBUS=1)
    endif()
    target_compile_definitions(mpvx_tests PRIVATE
        MPVX_TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/data"
        MPVX_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
endif()
if(MPVX_ENABLE_PLUGINS)
    target_sources(mpvx_tests PRIVATE
        ${CMAKE_SOURCE_DIR}/src/platform/linux/plugin_args.cpp
        test_plugin_api.cpp
        test_plugin_app.cpp
        test_plugin_channel.cpp
        test_plugin_cookies.cpp
        test_plugin_example.cpp
        test_plugin_dialogs.cpp
        test_plugin_host.cpp
        test_plugin_index.cpp
        test_plugin_install.cpp
        test_plugin_installer.cpp
        test_plugin_isolation.cpp
        test_plugin_legacy_drive.cpp
        test_plugin_manifest.cpp
        test_plugin_media.cpp
        test_plugin_media_access.cpp
        test_plugin_mcp.cpp
        test_plugin_packages.cpp
        test_plugin_pictures.cpp
        test_plugin_player.cpp
        test_plugin_process.cpp
        test_plugin_registry.cpp
        test_plugin_remote_index.cpp
        test_plugin_remote_provider.cpp
        test_plugin_remote_stream.cpp
        test_plugin_remote_sync.cpp
        test_plugin_sandbox.cpp
        test_plugin_secrets.cpp
        test_plugin_sign_in.cpp
        test_plugin_sources.cpp
        test_plugin_supervisor.cpp
        test_plugin_ui.cpp
        test_plugin_video.cpp
        test_plugin_wire.cpp
    )
    target_link_libraries(mpvx_tests PRIVATE mpvx_glaze)
    add_dependencies(mpvx_tests mpvx-plugin-launch)
    target_compile_definitions(mpvx_tests PRIVATE
        MPVX_VERSION="${PROJECT_VERSION}"
        MPVX_PLUGIN_LAUNCH="$<TARGET_FILE:mpvx-plugin-launch>"
        MPVX_FAKE_PLUGIN="${CMAKE_CURRENT_SOURCE_DIR}/support/fake-plugin.py"
        MPVX_MEDIA_PLUGIN="${CMAKE_CURRENT_SOURCE_DIR}/support/media-plugin.py"
        MPVX_VIDEO_PLUGIN="${CMAKE_CURRENT_SOURCE_DIR}/support/video-plugin.py"
        MPVX_INDEX_TOOL="${CMAKE_SOURCE_DIR}/scripts/plugin-index/plugin-index.py"
        MPVX_EXAMPLES="${CMAKE_SOURCE_DIR}/examples")
endif()
if(MPVX_ENABLE_CLOUD AND MPVX_ENABLE_PLUGINS)
    # Like mpvx-gdrive, but it talks to a server of the test.
    add_executable(mpvx-gdrive-test support/gdrive_test_main.cpp)
    target_link_libraries(mpvx-gdrive-test PRIVATE mpvx_gdrive mpvx_glaze mpvx_warnings)
    set_target_properties(mpvx-gdrive-test PROPERTIES SKIP_BUILD_RPATH ON)
    target_sources(mpvx_tests PRIVATE test_plugin_gdrive.cpp)
    add_dependencies(mpvx_tests mpvx-gdrive-test)
    target_compile_definitions(mpvx_tests PRIVATE MPVX_GDRIVE_TEST_PROGRAM="$<TARGET_FILE:mpvx-gdrive-test>")
endif()
target_link_libraries(mpvx_tests
    PRIVATE
        Catch2::Catch2WithMain
        mpvx_warnings
)

target_compile_features(mpvx_tests PRIVATE cxx_std_26)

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
