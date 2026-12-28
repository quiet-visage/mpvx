# Google Drive for mpvx

Plays videos from Google Drive, shows Drive folders in the library, and saves online videos to
Drive. It is an optional plugin, not a part of mpvx, and starts when Drive is needed.

It uses your own Google Cloud OAuth client, so your videos only travel between your computer and
Google. The steps to create one are in Settings › Plugins › Google Drive.

## What runs where

| Part | Where |
| :--- | :--- |
| Google's API, accounts, lists of files, saving with yt-dlp | here, in a process of its own |
| Fetching the bytes of a video, the library, passwords, dialogs | mpvx |

The plugin tells mpvx an address and a key for each video. mpvx plays from there, so playback goes
on even if the plugin stops. See `docs/plugin-system-spec.md` in mpvx, §8 to §10 and §13.

## The code

- `src/cloud/`: Google and yt-dlp. Knows nothing of mpvx's plugin protocol.
- `src/gdrive/`: the plugin. `plugin.cpp` answers mpvx's messages; `account_service`, `library`,
  `streams` and `saving` do the work; `page.cpp` describes the settings page.
- `src/main.cpp`: the program. On Android there is none: mpvx calls `mpvx::gdrive::run()` itself, so
  nothing in the library may change the whole process (signals, the working folder, `exit()`).

## Files

In the plugin's state folder: `cloud-accounts.json` (accounts and OAuth clients, without passwords)
and `transfers.json`. In its cache folder: a list of folder names for each account, and videos that
are being prepared for the upload. Passwords are in the keyring, which only mpvx can open.
