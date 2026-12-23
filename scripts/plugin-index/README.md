# The list of plugins

mpvx offers the plugins in a signed list, `index.json`, from the repository `quiet-visage/mpvx-plugins` ([Plugin System Spec §11.3](../../docs/plugin-system-spec.md)). `plugin-index.py` makes, checks and signs it. It needs Python and the `openssl` command.

## Once: the keys

On a computer or USB drive that you keep offline:

```sh
./plugin-index.py create-key /media/usb/mpvx-keys
```

This makes two keys, each with its own password: `current.pem`, and `next.pem` for the day when the first one has to be replaced. It prints their public halves, 64 hex digits each. Those go into `index_keys()` in `src/plugin/index_client.cpp`; they aren't secret. **Copy the two files to a second offline place.** If both keys are lost, no released mpvx can get a new list. The tool refuses to put them in a git repository.

## Each change to the list

The repository has one file per plugin, `plugins/<id>.json`, with the fields shown in §11.3. A pull request changes one of them. After it is merged:

```sh
./plugin-index.py build plugins --serial 43 -o index.json   # one higher than the published list
./plugin-index.py check index.json --previous published/index.json
./plugin-index.py sign index.json --key /media/usb/mpvx-keys/current.pem
./plugin-index.py verify index.json --public <64 hex digits>
```

Then publish a release with `index.json` and `index.json.sig`. The list expires after 90 days, or `--days`. 30 days later mpvx starts to warn before it installs something, so publish a new one in time even if nothing changed.

## In the repository's CI

```sh
./plugin-index.py check index.json --previous published/index.json --download
```

`--download` also gets the packages of new versions and compares their size, checksum, ID, version and permissions with the entry. With the `gh` command it checks that GitHub Actions built them in the plugin's own repository. CI never signs: whoever takes over the repository must not be able to publish a list that mpvx accepts.

## When a plugin turns out to be harmful

Add the version to the plugin's `revoked` and publish a list. mpvx then stops it wherever it is installed. A published version can't be changed or removed from the list, and a revoked one can't be allowed again; `check --previous` refuses both.
