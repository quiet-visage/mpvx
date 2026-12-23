# Google Drive for mpvx, as a plugin (docs/plugin-system-spec.md §13).
#
# The including project provides mpvx::plugin_sdk and OpenSSL::Crypto.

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

foreach(_target IN ITEMS mpvx_gdrive_core)
    foreach(_flags IN ITEMS mpvx_warnings mpvx_hardening)
        if(TARGET ${_flags})
            target_link_libraries(${_target} PRIVATE ${_flags})
        endif()
    endforeach()
endforeach()
# Linked into mpvx's shared library on Android.
set_target_properties(mpvx_gdrive_core PROPERTIES POSITION_INDEPENDENT_CODE ON)
