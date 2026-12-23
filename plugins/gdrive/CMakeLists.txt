# Google Drive for mpvx, as a plugin (docs/plugin-system-spec.md §13).
#
# The including project provides mpvx::plugin_sdk, OpenSSL::Crypto, and the folder
# MPVX_GDRIVE_OUTPUT_DIR, in which the package is put together.

# Google's API, sign-in and accounts, yt-dlp and the transfers. mpvx's built-in Google Drive uses it
# as well, until the plugin replaces it.
add_library(mpvx_gdrive_core STATIC
    src/cloud/accounts.cpp
    src/cloud/drive_api.cpp
    src/cloud/json.cpp
    src/cloud/links.cpp
    src/cloud/listing.cpp
    src/cloud/oauth.cpp
    src/cloud/token_provider.cpp
    src/cloud/transfer_queue.cpp
    src/cloud/ytdlp.cpp
)
target_include_directories(mpvx_gdrive_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(mpvx_gdrive_core PUBLIC mpvx::plugin_sdk PRIVATE OpenSSL::Crypto)

# The plugin itself: a library, because on Android it is part of the app (§13.5).
add_library(mpvx_gdrive STATIC
    src/gdrive/account_service.cpp
    src/gdrive/library.cpp
    src/gdrive/page.cpp
    src/gdrive/plugin.cpp
    src/gdrive/saving.cpp
    src/gdrive/settings.cpp
    src/gdrive/streams.cpp
)
target_link_libraries(mpvx_gdrive PUBLIC mpvx_gdrive_core)

add_executable(mpvx-gdrive src/main.cpp)
target_link_libraries(mpvx-gdrive PRIVATE mpvx_gdrive)
# Only /usr and this folder exist where it runs.
set_target_properties(mpvx-gdrive PROPERTIES
    SKIP_BUILD_RPATH ON
    INSTALL_RPATH ""
    RUNTIME_OUTPUT_DIRECTORY "${MPVX_GDRIVE_OUTPUT_DIR}/bin"
)
configure_file(mpvx-plugin.json "${MPVX_GDRIVE_OUTPUT_DIR}/mpvx-plugin.json" COPYONLY)

foreach(_target IN ITEMS mpvx_gdrive_core mpvx_gdrive mpvx-gdrive)
    foreach(_flags IN ITEMS mpvx_warnings mpvx_hardening)
        if(TARGET ${_flags})
            target_link_libraries(${_target} PRIVATE ${_flags})
        endif()
    endforeach()
endforeach()
# Linked into mpvx's shared library on Android.
set_target_properties(mpvx_gdrive_core mpvx_gdrive PROPERTIES POSITION_INDEPENDENT_CODE ON)
