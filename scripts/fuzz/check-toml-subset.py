#!/usr/bin/env python3
"""Differential oracle for the mpvx TOML subset parser (docs/configuration-ui-spec.md §7.2.2).

For every input file:
  * If mpvx's parser accepts it with no Error, Python's standard tomllib must accept it too,
    and both must read exactly the same section.key -> value pairs.
  * If tomllib accepts it and the input lies inside the subset mpvx implements, mpvx must not
    report an Error.

Usage: check-toml-subset.py --dump PATH/TO/mpvx_toml_dump DIR_OR_FILE...
Exit status 0 = no disagreements.
"""

import argparse
import json
import math
import os
import re
import subprocess
import sys
import tomllib

MAX_BYTES = 256 * 1024
NUMBER = re.compile(r"[+-]?(0|[1-9](_?[0-9])*)(\.[0-9](_?[0-9])*)?([eE][+-]?[0-9](_?[0-9])*)?\Z")
BARE_KEY = re.compile(r"[A-Za-z0-9_-]+\Z")
TOKEN = re.compile(r"[A-Za-z0-9_+\-.:]+")
INT64 = (-(2**63), 2**63 - 1)


def files_in(paths):
    for p in paths:
        if os.path.isdir(p):
            for root, _, names in os.walk(p):
                for n in sorted(names):
                    if not n.startswith(".") and not n.endswith(".md"):
                        yield os.path.join(root, n)
        elif os.path.isfile(p):
            yield p


def ours(dump, path):
    out = subprocess.run([dump, path], capture_output=True, check=True).stdout
    data = json.loads(out)
    values = {}
    for e in data["entries"]:
        v = e["value"]
        if e["type"] == "float":
            v = float(v)
        values[(e["section"], e["key"])] = v
    return data["errors"], values


def flatten(doc):
    out = {}
    for k, v in doc.items():
        if isinstance(v, dict):
            for k2, v2 in v.items():
                out[(k, k2)] = v2
        else:
            out[("", k)] = v
    return out


def same(a, b):
    if isinstance(a, float) or isinstance(b, float):
        if not (isinstance(a, float) and isinstance(b, float)):
            return False
        return a == b and math.copysign(1, a) == math.copysign(1, b)
    if type(a) is not type(b):
        return False
    return a == b


def scalar_in_subset(v):
    if isinstance(v, bool):
        return True
    if isinstance(v, int):
        return INT64[0] <= v <= INT64[1]
    if isinstance(v, float):
        return math.isfinite(v)
    if isinstance(v, str):
        return len(v.encode("utf-8")) <= 4096
    if isinstance(v, list):
        return len(v) <= 64 and all(isinstance(x, str) and len(x.encode("utf-8")) <= 4096 for x in v)
    return False


def number_in_subset(tok):
    if not NUMBER.match(tok):
        return False
    clean = tok.replace("_", "")
    if any(c in clean for c in ".eE"):
        f = float(clean)
        if not math.isfinite(f):
            return False
        mantissa = re.split(r"[eE]", clean)[0]
        if f == 0.0 and any(c in "123456789" for c in mantissa):
            return False  # underflow: mpvx reports it as out of range
        exp = re.split(r"[eE]", clean)[1] if re.search(r"[eE]", clean) else "0"
        if int(exp) < -300:
            return False  # subnormal territory: from_chars may report out of range
    return True


def in_subset(text, doc):
    """Conservative: True only if the text uses nothing but the mpvx TOML subset."""
    if len(text.encode("utf-8")) > MAX_BYTES:
        return False
    for k, v in doc.items():
        if isinstance(v, dict):
            if len(k) > 64:
                return False
            for k2, v2 in v.items():
                if isinstance(v2, dict) or not scalar_in_subset(v2) or len(k2) > 64:
                    return False
        elif not scalar_in_subset(v) or len(k) > 64:
            return False
    i, n = 0, len(text)
    expect, depth = "stmt", 0
    while i < n:
        c = text[i]
        if c in " \t\r":
            i += 1
            continue
        if c == "\n":
            if depth == 0:
                expect = "stmt"
            i += 1
            continue
        if c == "#":
            j = text.find("\n", i)
            j = n if j < 0 else j
            if any(ord(ch) < 0x20 and ch not in "\t\r" or ord(ch) == 0x7F for ch in text[i:j]):
                return False
            i = j
            continue
        if c == "'" or text.startswith('"""', i):
            return False
        if c == '"':
            if expect in ("stmt", "eq"):
                return False  # quoted key
            j = i + 1
            while j < n and text[j] != '"':
                if text[j] == "\\":
                    nxt = text[j + 1 : j + 2]
                    if nxt in ('"', "\\", "n", "t"):
                        j += 2
                        continue
                    if nxt == "u" and re.match(r"[0-9A-Fa-f]{4}", text[j + 2 : j + 6]):
                        j += 6
                        continue
                    return False
                j += 1
            i = j + 1
            if depth == 0:
                expect = "eol"
            continue
        if c == "[":
            if expect == "stmt":
                end = text.find("]", i)
                if text.startswith("[[", i) or end < 0 or not BARE_KEY.match(text[i + 1 : end].strip(" \t")):
                    return False
                i = end + 1
                expect = "eol"
                continue
            if expect != "value" or depth > 0:
                return False
            depth += 1
            i += 1
            continue
        if c == "]":
            depth -= 1
            i += 1
            if depth == 0:
                expect = "eol"
            continue
        if c == ",":
            i += 1
            continue
        if c == "=":
            expect = "value"
            i += 1
            continue
        m = TOKEN.match(text, i)
        if not m:
            return False
        tok = m.group(0)
        if expect == "stmt":
            if not BARE_KEY.match(tok):
                return False
            expect = "eq"
        elif expect == "value" and depth == 0:
            if tok not in ("true", "false") and not number_in_subset(tok):
                return False
            expect = "eol"
        else:
            return False
        i = m.end()
    return True


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--dump", required=True)
    ap.add_argument("paths", nargs="+")
    args = ap.parse_args()

    checked = disagreements = accepted = 0
    for path in files_in(args.paths):
        raw = open(path, "rb").read()
        if raw.startswith(b"\xef\xbb\xbf"):
            raw = raw[3:]  # mpvx strips a BOM; tomllib does not accept one
        checked += 1
        errors, mine = ours(args.dump, path)
        try:
            text = raw.decode("utf-8")
            ref = tomllib.loads(text)
        except (UnicodeDecodeError, tomllib.TOMLDecodeError, ValueError):
            ref = None
        if errors == 0 and len(raw) <= MAX_BYTES:
            accepted += 1
            if ref is None:
                print(f"DISAGREE {path}: mpvx accepts, tomllib rejects")
                disagreements += 1
                continue
            flat = flatten(ref)
            for key in sorted(set(flat) | set(mine)):
                if key not in flat or key not in mine or not same(flat[key], mine[key]):
                    print(f"DISAGREE {path}: {key[0]}.{key[1]}: mpvx={mine.get(key)!r} tomllib={flat.get(key)!r}")
                    disagreements += 1
                    break
        elif ref is not None and in_subset(text, ref):
            print(f"DISAGREE {path}: in-subset input accepted by tomllib, mpvx reports {errors} error(s)")
            disagreements += 1
    print(f"[toml-diff] {checked} inputs, {accepted} accepted by mpvx, {disagreements} disagreements")
    return 1 if disagreements else 0


if __name__ == "__main__":
    sys.exit(main())
