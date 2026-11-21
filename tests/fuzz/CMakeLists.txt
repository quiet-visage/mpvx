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

mpvx_fuzz_executable(mpvx_fuzz_config fuzz_config.cpp fuzz_driver_main.cpp)
mpvx_fuzz_executable(mpvx_fuzz_chord fuzz_chord.cpp fuzz_driver_main.cpp)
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

find_package(Python3 COMPONENTS Interpreter QUIET)
if(Python3_FOUND)
    add_test(NAME fuzz_toml_differential
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/scripts/fuzz/check-toml-subset.py
            --dump $<TARGET_FILE:mpvx_toml_dump>
            ${MPVX_FUZZ_CORPUS}/config ${MPVX_FUZZ_REGRESSIONS}/config)
    set_tests_properties(fuzz_toml_differential PROPERTIES ENVIRONMENT "${MPVX_FUZZ_ENV}")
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
