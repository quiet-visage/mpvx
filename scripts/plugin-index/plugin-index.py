#!/usr/bin/env python3
"""Makes, checks and signs mpvx's list of plugins (docs/plugin-system-spec.md §11.3).

  plugin-index.py create-key FOLDER          two new keys; the public halves are printed
  plugin-index.py build ENTRIES -o FILE      index.json from one JSON file per plugin
  plugin-index.py check FILE [--previous OLD] [--download]
  plugin-index.py sign FILE --key KEY        writes FILE.sig
  plugin-index.py verify FILE --public HEX   checks FILE.sig

Needs Python 3.9 and the openssl command, nothing else.
"""

import argparse
import datetime
import hashlib
import json
import pathlib
import re
import subprocess
import sys
import tarfile
import tempfile
import urllib.request

PLATFORMS = ("linux-x86_64", "linux-aarch64", "any")
# The same names as in src/plugin/manifest.cpp.
PERMISSIONS = {
    "player.observe", "player.paths", "player.control", "player.open_uri", "player.ytdl", "player.read_file",
    "player.add_subtitles", "library.read", "playlists.write", "history.write", "library.provide", "network", "secrets",
    "sign_in", "notifications",
}
OFFICIAL_PERMISSIONS = PERMISSIONS | {"browser_cookies"}
ID = re.compile(r"(?!mpvx)[a-z][a-z0-9-]{1,31}")
REPO = re.compile(r"[A-Za-z0-9][A-Za-z0-9-]{0,38}/(?!\.\.?$)[A-Za-z0-9._-]{1,100}")
# SemVer, without build metadata. mpvx leaves out what doesn't match.
NUMBER = r"(?:0|[1-9][0-9]*)"
PRE_RELEASE = rf"(?:{NUMBER}|[0-9]*[A-Za-z-][0-9A-Za-z-]*)"
VERSION = re.compile(rf"{NUMBER}\.{NUMBER}\.{NUMBER}(?:-{PRE_RELEASE}(?:\.{PRE_RELEASE})*)?")
SHA256 = re.compile(r"[0-9a-f]{64}")
MAX_INDEX = 4 * 1024 * 1024
MAX_PACKAGE = 200 * 1024 * 1024
ED25519_DER_PREFIX = bytes.fromhex("302a300506032b6570032100")  # SubjectPublicKeyInfo before the 32 bytes


def fail(text):
    sys.exit(f"plugin-index: {text}")


def openssl(*args):
    try:
        return subprocess.run(["openssl", *map(str, args)], check=True, stdout=subprocess.PIPE).stdout
    except FileNotFoundError:
        fail("the openssl command isn't installed")
    except subprocess.CalledProcessError:
        fail(f"openssl {args[0]} failed")


# --- Keys and signatures ----------------------------------------------------------------------

def create_key(args):
    folder = pathlib.Path(args.folder).resolve()
    if any((p / ".git").exists() for p in (folder, *folder.parents)):
        fail(f"{folder} is in a git repository. Keep the keys somewhere that is never published.")
    folder.mkdir(mode=0o700, parents=True, exist_ok=True)
    files = [folder / "current.pem", folder / "next.pem"]
    for file in files:
        if file.exists():
            fail(f"{file} already exists")
    for file in files:
        print(f"\nChoose a password for {file.name}.", flush=True)
        file.touch(mode=0o600)
        openssl("genpkey", "-algorithm", "ed25519", "-aes-256-cbc", "-out", file)
    print("\nPublic keys, for index_keys() in src/plugin/index_client.cpp:")
    for file in files:
        public = openssl("pkey", "-in", file, "-pubout", "-outform", "DER")
        print(f"  {file.name}: {public[-32:].hex()}")
    print(f"\nThe private keys are in {folder}. Copy them to a second offline place; they can't be replaced.")


def sign(args):
    file = pathlib.Path(args.file)
    errors = problems(load(file))
    if errors:
        fail("not signed:\n  " + "\n  ".join(errors))
    signature = pathlib.Path(f"{file}.sig")
    openssl("pkeyutl", "-sign", "-rawin", "-inkey", args.key, "-in", file, "-out", signature)
    if signature.stat().st_size != 64:
        fail("the key isn't an Ed25519 key")
    print(f"wrote {signature}")


def verify(args):
    if not SHA256.fullmatch(args.public):
        fail("--public needs 64 hex digits")
    with tempfile.NamedTemporaryFile() as key:
        key.write(ED25519_DER_PREFIX + bytes.fromhex(args.public))
        key.flush()
        openssl("pkeyutl", "-verify", "-rawin", "-pubin", "-keyform", "DER", "-inkey", key.name, "-in", args.file,
                "-sigfile", f"{args.file}.sig")
    print("the signature is right")


# --- The list ---------------------------------------------------------------------------------

def no_duplicates(pairs):
    out = dict(pairs)
    if len(out) != len(pairs):
        raise ValueError("the same key twice")
    return out


def load(file):
    data = pathlib.Path(file).read_bytes()
    if len(data) > MAX_INDEX:
        fail(f"{file} is larger than 4 MiB")
    try:
        return json.loads(data, object_pairs_hook=no_duplicates)
    except ValueError as e:
        fail(f"{file}: {e}")


def version_key(version):
    core, _, pre = version.partition("-")
    # A release is higher than its pre-releases; numeric parts compare as numbers.
    parts = [(0, int(p), "") if p.isdigit() else (1, 0, p) for p in pre.split(".")] if pre else []
    return [int(p) for p in core.split(".")], not pre, parts


def has_keys(value, required, where, errors):
    if not isinstance(value, dict):
        errors.append(f"{where}: must be an object")
        return False
    missing, unknown = sorted(required - value.keys()), sorted(value.keys() - required)
    errors += [f"{where}: {k} is missing" for k in missing] + [f"{where}: {k} is unknown" for k in unknown]
    return not missing


def is_count(value):
    return isinstance(value, int) and not isinstance(value, bool) and value > 0


def check_plugin(plugin, where, errors):
    if not has_keys(plugin, {"id", "name", "description", "repo", "official", "versions", "revoked"}, where, errors):
        return
    if not ID.fullmatch(str(plugin["id"])):
        errors.append(f"{where}: id must match [a-z][a-z0-9-]{{1,31}} and not start with mpvx")
    if not REPO.fullmatch(str(plugin["repo"])):
        errors.append(f"{where}: repo must be owner/name")
    for key, most in (("name", 40), ("description", 200)):
        if not isinstance(plugin[key], str) or not 0 < len(plugin[key]) <= most:
            errors.append(f"{where}: {key} must have 1 to {most} characters")
    if not isinstance(plugin["official"], bool):
        errors.append(f"{where}: official must be true or false")
    if plugin["official"] is True and not str(plugin["repo"]).startswith("quiet-visage/"):
        errors.append(f"{where}: only plugins from quiet-visage are official")
    if not isinstance(plugin["revoked"], list) or not all(VERSION.fullmatch(str(v)) for v in plugin["revoked"]):
        errors.append(f"{where}: revoked must be a list of versions")
    if not isinstance(plugin["versions"], list):
        errors.append(f"{where}: versions must be a list")
        return
    seen = set()
    for v in plugin["versions"]:
        at = f"{where} {v.get('version', '?') if isinstance(v, dict) else '?'}"
        if not has_keys(v, {"version", "protocol", "min_mpvx", "permissions", "assets"}, at, errors):
            continue
        if not VERSION.fullmatch(str(v["version"])) or not VERSION.fullmatch(str(v["min_mpvx"])):
            errors.append(f"{at}: version and min_mpvx must look like 1.0.0")
        if v["version"] in seen:
            errors.append(f"{at}: listed twice")
        seen.add(v["version"])
        if not is_count(v["protocol"]):
            errors.append(f"{at}: protocol must be 1 or more")
        for p in v["permissions"] if isinstance(v["permissions"], list) else ["(not a list)"]:
            if p not in (OFFICIAL_PERMISSIONS if plugin["official"] is True else PERMISSIONS):
                errors.append(f"{at}: {p} isn't a permission that a listed plugin can have")
        if not isinstance(v["assets"], dict) or not v["assets"]:
            errors.append(f"{at}: needs at least one asset")
            continue
        for platform, asset in v["assets"].items():
            here = f"{at} {platform}"
            if platform not in PLATFORMS:
                errors.append(f"{here}: must be one of {', '.join(PLATFORMS)}")
            if not has_keys(asset, {"url", "size", "sha256"}, here, errors):
                continue
            # The tag can't be changed later: listed repositories have immutable releases.
            if not re.fullmatch(rf"https://github\.com/{re.escape(str(plugin['repo']))}/releases/download/[^/?#]+/[^/?#]+\.tar\.gz", str(asset["url"])):
                errors.append(f"{here}: url must be a .tar.gz in a release of {plugin['repo']}")
            if not is_count(asset["size"]) or asset["size"] > MAX_PACKAGE:
                errors.append(f"{here}: size must be between 1 byte and 200 MiB")
            if not SHA256.fullmatch(str(asset["sha256"])):
                errors.append(f"{here}: sha256 must be 64 lowercase hex digits")


def problems(index, previous=None):
    errors = []
    if not has_keys(index, {"index", "serial", "expires", "plugins"}, "index", errors):
        return errors
    if index["index"] != 1:
        errors.append("index: must be 1")
    if not is_count(index["serial"]):
        errors.append("serial: must be 1 or more")
    try:
        datetime.datetime.strptime(str(index["expires"]), "%Y-%m-%dT%H:%M:%SZ")
    except ValueError:
        errors.append("expires: must look like 2027-03-22T00:00:00Z")
    if not isinstance(index["plugins"], list):
        return errors + ["plugins: must be a list"]
    seen = set()
    for i, plugin in enumerate(index["plugins"]):
        where = plugin.get("id", f"plugin {i + 1}") if isinstance(plugin, dict) else f"plugin {i + 1}"
        check_plugin(plugin, where, errors)
        if where in seen:
            errors.append(f"{where}: listed twice")
        seen.add(where)
    if previous is not None and not errors:
        errors += changes(index, previous)
    return errors


def changes(index, previous):
    """What may not change between two published lists."""
    errors = []
    if index["serial"] <= previous["serial"]:
        errors.append(f"serial: must be higher than {previous['serial']}")
    now = {p["id"]: p for p in index["plugins"]}
    for old in previous["plugins"]:
        plugin = now.get(old["id"])
        if plugin is None:
            errors.append(f"{old['id']}: was removed. Revoke its versions instead, so that installed copies stop.")
            continue
        versions = {v["version"]: v for v in plugin["versions"]}
        for v in old["versions"]:
            if v["version"] not in versions:
                errors.append(f"{old['id']} {v['version']}: was removed. Revoke it instead, so that installed copies stop.")
            elif versions[v["version"]] != v:
                errors.append(f"{old['id']} {v['version']}: was changed. Publish a new version instead.")
        for v in old["revoked"]:
            if v not in plugin["revoked"]:
                errors.append(f"{old['id']} {v}: can't be allowed again")
    return errors


def build(args):
    entries = sorted(pathlib.Path(args.entries).glob("*.json"))
    plugins = []
    for file in entries:
        plugin = load(file)
        if not isinstance(plugin, dict) or plugin.get("id") != file.stem:
            fail(f"{file}: must be named after its id")
        plugins.append(plugin)
    expires = datetime.datetime.now(datetime.timezone.utc) + datetime.timedelta(days=args.days)
    index = {"index": 1, "serial": args.serial, "expires": expires.strftime("%Y-%m-%dT00:00:00Z"), "plugins": plugins}
    errors = problems(index)
    if errors:
        fail("\n  ".join(["the entries have problems:", *errors]))
    pathlib.Path(args.output).write_text(json.dumps(index, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")
    print(f"wrote {args.output}: {len(plugins)} plugins, serial {args.serial}")


def check_package(plugin, version, platform, asset, attestation):
    where = f"{plugin['id']} {version['version']} {platform}"
    with tempfile.TemporaryDirectory() as folder:
        file = pathlib.Path(folder) / "package.tar.gz"
        digest, size = hashlib.sha256(), 0
        with urllib.request.urlopen(asset["url"], timeout=60) as reply, file.open("wb") as out:
            while part := reply.read(1 << 20):
                size += len(part)
                if size > asset["size"]:
                    return [f"{where}: is larger than {asset['size']} bytes"]
                digest.update(part)
                out.write(part)
        if size != asset["size"] or digest.hexdigest() != asset["sha256"]:
            return [f"{where}: isn't the file that the entry describes"]
        if attestation:
            done = subprocess.run(["gh", "attestation", "verify", str(file), "--repo", plugin["repo"]], check=False)
            if done.returncode != 0:
                return [f"{where}: wasn't built by GitHub Actions in {plugin['repo']}"]
        # Only read, never unpacked.
        errors = [f"{where}: has no mpvx-plugin.json at the top"]
        with tarfile.open(file, "r:gz") as package:
            for entry in package:
                if not (entry.isfile() or entry.isdir()):
                    return [f"{where}: {entry.name} is a link or special file"]
                if entry.name.removeprefix("./") == "mpvx-plugin.json" and entry.size <= 256 * 1024:
                    manifest = json.loads(package.extractfile(entry).read())
                    same = (manifest.get("id") == plugin["id"] and manifest.get("version") == version["version"]
                            and set(manifest.get("permissions", [])) == set(version["permissions"]))
                    errors = [] if same else [f"{where}: its mpvx-plugin.json has another id, version or permissions"]
    return errors


def check(args):
    index = load(args.file)
    previous = load(args.previous) if args.previous else None
    errors = problems(index, previous)
    if args.download and not errors:
        known = [(p["id"], v) for p in (previous or {"plugins": []})["plugins"] for v in p["versions"]]
        for plugin in index["plugins"]:
            for version in plugin["versions"]:
                if (plugin["id"], version) in known:
                    continue  # was checked when it was added
                for platform, asset in version["assets"].items():
                    errors += check_package(plugin, version, platform, asset, not args.no_attestation)
    if errors:
        fail("\n  ".join([f"{args.file} has problems:", *errors]))
    print(f"{args.file} is right: {len(index['plugins'])} plugins, serial {index['serial']}")


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    commands = parser.add_subparsers(required=True)

    c = commands.add_parser("create-key")
    c.add_argument("folder")
    c.set_defaults(run=create_key)

    c = commands.add_parser("build")
    c.add_argument("entries")
    c.add_argument("--serial", type=int, required=True)
    c.add_argument("--days", type=int, default=90, help="until it expires")
    c.add_argument("-o", "--output", default="index.json")
    c.set_defaults(run=build)

    c = commands.add_parser("check")
    c.add_argument("file")
    c.add_argument("--previous", help="the list that is published now")
    c.add_argument("--download", action="store_true", help="also check the packages of new versions")
    c.add_argument("--no-attestation", action="store_true", help="don't check where they were built")
    c.set_defaults(run=check)

    c = commands.add_parser("sign")
    c.add_argument("file")
    c.add_argument("--key", required=True)
    c.set_defaults(run=sign)

    c = commands.add_parser("verify")
    c.add_argument("file")
    c.add_argument("--public", required=True)
    c.set_defaults(run=verify)

    args = parser.parse_args()
    args.run(args)


if __name__ == "__main__":
    main()
