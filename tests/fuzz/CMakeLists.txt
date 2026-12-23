# Fuzz targets (docs/configuration-ui-spec.md §7.2.2). They link only mpvx_core (no Slint UI
# sources), so they build in seconds. GCC has no libFuzzer: every target links the built-in
# mutation driver, and *_afl variants link AFL++'s libAFLDriver.a when built with afl-g++-fast.

set(MPVX_FUZZ_RPATH "${_SLINT_DIR};${_DEPS_LIB_DIR}")

function(mpvx_fuzz_executable name)
    add_executable(${name} ${ARGN})
    target_link_libraries(${name} PRIVATE mpvx_core mpvx_warnings)
    target_include_directories(${name} PRIVATE ${CMAKE_SOURCE_DIR}/src ${CMAKE_CURRENT_SOURCE_DIR})
    target_compile_features(${name} PRIVATE cxx_std_26)
    set_target_properties(${name} PROPERTIES BUILD_RPATH "${MPVX_FUZZ_RPATH}")
endfunction()

# The driver doesn't depend on the target, so it is compiled once.
add_library(mpvx_fuzz_driver OBJECT fuzz_driver_main.cpp)
target_link_libraries(mpvx_fuzz_driver PRIVATE mpvx_core mpvx_warnings)

mpvx_fuzz_executable(mpvx_fuzz_config fuzz_config.cpp $<TARGET_OBJECTS:mpvx_fuzz_driver>)
mpvx_fuzz_executable(mpvx_fuzz_chord fuzz_chord.cpp $<TARGET_OBJECTS:mpvx_fuzz_driver>)
mpvx_fuzz_executable(mpvx_fuzz_playlist_parse fuzz_playlist_parse.cpp $<TARGET_OBJECTS:mpvx_fuzz_driver>)
mpvx_fuzz_executable(mpvx_fuzz_watch_history fuzz_watch_history.cpp $<TARGET_OBJECTS:mpvx_fuzz_driver>)
mpvx_fuzz_executable(mpvx_fuzz_fuzzy fuzz_fuzzy.cpp $<TARGET_OBJECTS:mpvx_fuzz_driver>)
mpvx_fuzz_executable(mpvx_fuzz_dict fuzz_dict_main.cpp)
mpvx_fuzz_executable(mpvx_toml_dump toml_dump_main.cpp)

# The dictionary is generated from the reflected schema, so it can never drift.
set(MPVX_FUZZ_DICT ${CMAKE_CURRENT_BINARY_DIR}/config.dict)
add_custom_command(
    OUTPUT ${MPVX_FUZZ_DICT}
    COMMAND mpvx_fuzz_dict ${MPVX_FUZZ_DICT}
    DEPENDS mpvx_fuzz_dict
    COMMENT "Generating fuzz dictionary from the config schema"
    VERBATIM)
add_custom_target(mpvx_fuzz_dict_file ALL DEPENDS ${MPVX_FUZZ_DICT})

set(MPVX_FUZZ_CORPUS ${CMAKE_CURRENT_SOURCE_DIR}/corpus)
set(MPVX_FUZZ_REGRESSIONS ${CMAKE_CURRENT_SOURCE_DIR}/regressions)
set(MPVX_FUZZ_ENV "LD_LIBRARY_PATH=${_DEPS_LIB_DIR}:${_SLINT_DIR}:$ENV{LD_LIBRARY_PATH}")

add_test(NAME fuzz_config_smoke
    COMMAND mpvx_fuzz_config
        --corpus ${MPVX_FUZZ_CORPUS}/config
        --regressions ${MPVX_FUZZ_REGRESSIONS}/config
        --dict ${MPVX_FUZZ_DICT}
        --iterations 50000 --seed 1)
set_tests_properties(fuzz_config_smoke PROPERTIES ENVIRONMENT "${MPVX_FUZZ_ENV}" TIMEOUT 300)

add_test(NAME fuzz_chord_smoke
    COMMAND mpvx_fuzz_chord
        --corpus ${MPVX_FUZZ_CORPUS}/chord
        --regressions ${MPVX_FUZZ_REGRESSIONS}/chord
        --dict ${MPVX_FUZZ_DICT}
        --iterations 200000 --seed 1 --max-len 64)
set_tests_properties(fuzz_chord_smoke PROPERTIES ENVIRONMENT "${MPVX_FUZZ_ENV}" TIMEOUT 300)

# Playlist files (docs/playlists-queue-spec.md §5.2, §8): limits and round-trip.
add_test(NAME fuzz_playlist_parse_smoke
    COMMAND mpvx_fuzz_playlist_parse
        --corpus ${MPVX_FUZZ_CORPUS}/playlist
        --regressions ${MPVX_FUZZ_REGRESSIONS}/playlist
        --iterations 100000 --seed 1 --max-len 4096)
set_tests_properties(fuzz_playlist_parse_smoke PROPERTIES ENVIRONMENT "${MPVX_FUZZ_ENV}" TIMEOUT 300)

# Watch history TSV & path canonicalization (docs/watch-history-resume-spec.md §9.2).
add_test(NAME fuzz_watch_history_smoke
    COMMAND mpvx_fuzz_watch_history
        --corpus ${MPVX_FUZZ_CORPUS}/watch_history
        --regressions ${MPVX_FUZZ_REGRESSIONS}/watch_history
        --iterations 100000 --seed 1 --max-len 8192)
set_tests_properties(fuzz_watch_history_smoke PROPERTIES ENVIRONMENT "${MPVX_FUZZ_ENV}" TIMEOUT 300)

# Library search scorer (mpvx/fuzzy.hpp): scores only real in-order matches, deterministically.
add_test(NAME fuzz_fuzzy_smoke
    COMMAND mpvx_fuzz_fuzzy
        --corpus ${MPVX_FUZZ_CORPUS}/fuzzy
        --regressions ${MPVX_FUZZ_REGRESSIONS}/fuzzy
        --iterations 200000 --seed 1 --max-len 1024)
set_tests_properties(fuzz_fuzzy_smoke PROPERTIES ENVIRONMENT "${MPVX_FUZZ_ENV}" TIMEOUT 300)

find_package(Python3 COMPONENTS Interpreter QUIET)
if(Python3_FOUND)
    add_test(NAME fuzz_toml_differential
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/scripts/fuzz/check-toml-subset.py
            --dump $<TARGET_FILE:mpvx_toml_dump>
            ${MPVX_FUZZ_CORPUS}/config ${MPVX_FUZZ_REGRESSIONS}/config)
    set_tests_properties(fuzz_toml_differential PROPERTIES ENVIRONMENT "${MPVX_FUZZ_ENV}")
endif()

# Google Drive parsers (docs/google-drive-spec.md §12.4): one target per wire DTO, plus links,
# gdrive:// URIs, yt-dlp progress lines and the OAuth loopback request.
if(MPVX_ENABLE_CLOUD)
    function(mpvx_cloud_fuzz name)
        mpvx_fuzz_executable(${name} ${ARGN} $<TARGET_OBJECTS:mpvx_fuzz_driver>)
        target_link_libraries(${name} PRIVATE mpvx_cloud mpvx_glaze)
    endfunction()
    function(mpvx_cloud_fuzz_test name corpus iterations)
        add_test(NAME ${name}_smoke
            COMMAND ${name}
                --corpus ${MPVX_FUZZ_CORPUS}/${corpus}
                --regressions ${MPVX_FUZZ_REGRESSIONS}/${corpus}
                --iterations ${iterations} --seed 1 --max-len 4096)
        set_tests_properties(${name}_smoke PROPERTIES ENVIRONMENT "${MPVX_FUZZ_ENV}" TIMEOUT 300)
    endfunction()
    set(MPVX_CLOUD_DTOS
        "file_list=mpvx::cloud::wire::FileList"
        "about=mpvx::cloud::wire::About"
        "change_list=mpvx::cloud::wire::ChangeList"
        "token=mpvx::cloud::wire::TokenResponse"
        "client_secret=mpvx::cloud::wire::ClientSecretFile"
        "api_error=mpvx::cloud::wire::ApiError"
        "ytdlp_info=mpvx::cloud::wire::ytdlp::InfoDict"
        "ytdlp_playlist=mpvx::cloud::wire::ytdlp::Playlist")
    foreach(entry IN LISTS MPVX_CLOUD_DTOS)
        string(REPLACE "=" ";" parts "${entry}")
        list(GET parts 0 dto)
        list(GET parts 1 type)
        mpvx_cloud_fuzz(mpvx_fuzz_cloud_json_${dto} fuzz_cloud_json.cpp)
        target_compile_definitions(mpvx_fuzz_cloud_json_${dto} PRIVATE "MPVX_FUZZ_DTO=${type}")
        mpvx_cloud_fuzz_test(mpvx_fuzz_cloud_json_${dto} cloud_json 5000)
    endforeach()
    mpvx_cloud_fuzz(mpvx_fuzz_drive_link fuzz_drive_link.cpp)
    mpvx_cloud_fuzz_test(mpvx_fuzz_drive_link drive_link 100000)
    mpvx_cloud_fuzz(mpvx_fuzz_cloud_uri fuzz_cloud_uri.cpp)
    mpvx_cloud_fuzz_test(mpvx_fuzz_cloud_uri cloud_uri 100000)
    mpvx_cloud_fuzz(mpvx_fuzz_ytdlp_progress fuzz_ytdlp_progress.cpp)
    mpvx_cloud_fuzz_test(mpvx_fuzz_ytdlp_progress ytdlp_progress 100000)
    mpvx_cloud_fuzz(mpvx_fuzz_oauth_callback fuzz_oauth_callback.cpp)
    mpvx_cloud_fuzz_test(mpvx_fuzz_oauth_callback oauth_callback 100000)
endif()

# Plugins (docs/plugin-system-spec.md §19.4, §28.1).
if(MPVX_ENABLE_PLUGINS)
    foreach(name IN ITEMS cookie_filter http_source plugin_envelope plugin_index plugin_manifest plugin_page scheme_template supervisor)
        mpvx_fuzz_executable(mpvx_fuzz_${name} fuzz_${name}.cpp $<TARGET_OBJECTS:mpvx_fuzz_driver>)
        target_link_libraries(mpvx_fuzz_${name} PRIVATE mpvx_plugin mpvx_glaze)
        foreach(seed IN ITEMS 1 2)  # two halves, which can run at the same time
            add_test(NAME fuzz_${name}_smoke_${seed}
                COMMAND mpvx_fuzz_${name}
                    --corpus ${MPVX_FUZZ_CORPUS}/${name}
                    --regressions ${MPVX_FUZZ_REGRESSIONS}/${name}
                    --iterations 25000 --seed ${seed} --max-len 4096)
            set_tests_properties(fuzz_${name}_smoke_${seed} PROPERTIES ENVIRONMENT "${MPVX_FUZZ_ENV}" TIMEOUT 300)
        endforeach()
    endforeach()
endif()

# AFL++ variants: libAFLDriver.a provides main() and calls LLVMFuzzerTestOneInput.
if(CMAKE_CXX_COMPILER MATCHES "afl-")
    find_library(MPVX_AFL_DRIVER NAMES AFLDriver
        PATHS /usr/lib64/afl /usr/lib/afl /usr/local/lib/afl /usr/local/lib64/afl)
    if(MPVX_AFL_DRIVER)
        mpvx_fuzz_executable(mpvx_fuzz_config_afl fuzz_config.cpp)
        target_link_libraries(mpvx_fuzz_config_afl PRIVATE ${MPVX_AFL_DRIVER})
        mpvx_fuzz_executable(mpvx_fuzz_chord_afl fuzz_chord.cpp)
        target_link_libraries(mpvx_fuzz_chord_afl PRIVATE ${MPVX_AFL_DRIVER})
    else()
        message(WARNING "afl-g++-fast in use but libAFLDriver.a not found; *_afl targets skipped")
    endif()
endif()
