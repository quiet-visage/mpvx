# Your first mpvx plugin

A plugin is a small program of its own. mpvx starts it, writes messages to its standard input and
reads messages from its standard output: one JSON object per line ([JSON-RPC 2.0](https://www.jsonrpc.org/specification)).
Any language works. This one is written in Python, needs nothing but Python's standard library, and
skips chapters named *Opening*, *Ending*, *Intro* and so on.

## Run it

From the root of this repository, with a video that has chapters:

```sh
mpvx --plugin-dev examples/plugins/chapter-skipper video.mkv
```

mpvx loads the plugin for this run only and prints every message to the terminal. `→` goes to the
plugin, `←` comes from it:

```
[plugin] chapter-skipper → {"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocol":1,…}}
[plugin] chapter-skipper ← {"jsonrpc":"2.0","id":1,"result":{"protocol":1,"subscribe":["player.chapter"]}}
[plugin] chapter-skipper → {"jsonrpc":"2.0","method":"player.chapter","params":{"load":1,"index":0,"title":"Opening","start":0,"end":90}}
[plugin] chapter-skipper ← {"jsonrpc":"2.0","method":"player.seek","params":{"to":90,"load":1}}
```

**Settings › Plugins** shows its state and log. After changing the code, press **Restart** there.

## How it works

**`mpvx-plugin.json`** describes the plugin: what to run, when, and what it may do.

- `activation: ["player"]` starts it when the first file opens.
- `permissions` lists what it uses. `player.observe` lets it see chapters, `player.control` lets it
  seek. mpvx refuses every other request with an error.

**`main.py`** reads one message at a time:

1. `initialize` comes first. The reply says which protocol version the plugin speaks and which
   events it wants, here only `player.chapter`.
2. `player.chapter` arrives when playback enters a chapter. If its title matches, the plugin answers
   with `player.seek`. The `load` number says which file is meant: if you have opened another one in
   the meantime, mpvx ignores the request.
3. `shutdown` asks it to end. A plugin that doesn't is stopped after a few seconds.

Print messages with `flush=True`, or they stay in Python's buffer. Use `sys.stderr` for your own
output: it goes to the plugin's log.

## What a plugin can't do

It runs isolated from the rest of the system. It can't see your files, other programs or the desktop.
Without the `network` permission it can't reach the internet either. If it really needs more while you
are developing, add `--plugin-no-sandbox`.

## Make it yours

1. Copy the folder. Change `id` and `name` in the manifest, and `SKIP` in `main.py`.
2. Check it, without a window. This prints every problem and works in a CI job too:

   ```sh
   mpvx --plugin-check my-plugin
   ```

## Add settings and a command

Neither needs a user interface of your own. Add this to `mpvx-plugin.json`, and Settings shows a
switch on the plugin's page, and the player's menu has a new entry:

```json
"settings": [
  { "key": "credits", "kind": "toggle", "label": "Skip credits too", "default": true }
],
"commands": [
  { "id": "undo", "label": "Go back before the skip", "contexts": ["player"], "shortcut": "Ctrl+Shift+Z" }
]
```

`initialize` then carries `"settings": {"credits": true}`, and `settings.changed` arrives when the
user changes something. Choosing the entry, or pressing its key, sends the request `command.run` with
`"command": "undo"`. Answer it with `{}` when it is done, or with an error whose message the user sees.

## Publish it

1. Put the plugin in a public GitHub repository.
2. Pack the files so that `mpvx-plugin.json` is at the top of the archive, not in a folder:

   ```sh
   tar -C my-plugin -czf my-plugin-1.0.0-any.tar.gz mpvx-plugin.json main.py
   ```

   `any` means it runs everywhere, as a script does. For a compiled program make one archive for each
   system, ending in `-linux-x86_64.tar.gz` or `-linux-aarch64.tar.gz`. Links aren't allowed in it.
3. Make a release whose tag is the version, such as `v1.0.0`, and add the archive to it.

Anyone can now install it with **Settings › Plugins › Install from GitHub**, after agreeing to its
permissions. For the next version, raise `version` and make another release; mpvx offers it as an
update. New permissions ask the user again.

Every message, permission and limit is described in the
[plugin specification](../../../docs/plugin-system-spec.md), from §4 on.
