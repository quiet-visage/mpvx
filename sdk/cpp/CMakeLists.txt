# The plugin SDK (docs/plugin-system-spec.md §8, §16): what a plugin written in C++ and mpvx share.
# It uses nothing of mpvx but the headers include/mpvx/{plugin,remote_uri,library_source}.hpp.
#
# The including project provides the target mpvx_glaze (glaze's headers) and the flags for C++26
# reflection in MPVX_REFLECTION_FLAG_LIST.
add_library(mpvx_plugin_sdk STATIC
    src/channel.cpp
    src/client.cpp
    src/files.cpp
    src/http.cpp
    src/process.cpp
    src/transport.cpp
)
add_library(mpvx::plugin_sdk ALIAS mpvx_plugin_sdk)

find_package(CURL 8.0 REQUIRED)
target_include_directories(mpvx_plugin_sdk PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${CMAKE_CURRENT_SOURCE_DIR}/../../include
)
target_link_libraries(mpvx_plugin_sdk PUBLIC mpvx_glaze PRIVATE CURL::libcurl)
foreach(_flags IN ITEMS mpvx_warnings mpvx_hardening)
    if(TARGET ${_flags})
        target_link_libraries(mpvx_plugin_sdk PRIVATE ${_flags})
    endif()
endforeach()
target_compile_features(mpvx_plugin_sdk PUBLIC cxx_std_26)
target_compile_options(mpvx_plugin_sdk PUBLIC ${MPVX_REFLECTION_FLAG_LIST})
# Linked into mpvx's shared library on Android.
set_target_properties(mpvx_plugin_sdk PROPERTIES POSITION_INDEPENDENT_CODE ON)
