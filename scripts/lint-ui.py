#!/usr/bin/env python3
"""UI lint for docs/glass-visual-language-ui-spec.md §17.

1. No hex color literals in ui/**/*.slint outside ui/theme.slint (every color is a token, so
   both polarities stay complete).
2. No element combines inner-shadow-* with border-width: Slint paints the inner shadow over the
   element's own border, erasing the top segment of the hairline (§3.1). The specular edge lives
   on an inset child (GlassSurface).
3. Icon color rule (§19.3): every `colorize:` uses the neutral icon ramp the sidebar uses
   (icon-muted at rest, icon-primary when hovered / selected / active, icon-disabled), its
   media-* twin over video, or a semantic status token. Icons never take the accent; state
   that needs color is carried by the surface (raised fill, focus ring), not the glyph.

Exit status 1 on any finding. Usage: scripts/lint-ui.py [repo root]
"""
import pathlib
import re
import sys

root = pathlib.Path(sys.argv[1] if len(sys.argv) > 1 else pathlib.Path(__file__).resolve().parent.parent)
ui = root / "ui"
hex_re = re.compile(r"#[0-9a-fA-F]{6,8}\b")
colorize_re = re.compile(r"\bcolorize\s*:([^;]*);", re.S)
ICON_TOKENS = {
    "icon-primary", "icon-muted", "icon-disabled",                      # theme polarity
    "media-icon", "media-icon-muted", "media-icon-disabled", "media-accent",  # over video
    "banner-warn-text", "danger", "keycap-unset-stroke",               # semantic status
}
findings = []

def strip_comments(text: str) -> str:
    text = re.sub(r"/\*.*?\*/", lambda m: "\n" * m.group(0).count("\n"), text, flags=re.S)
    return re.sub(r"//[^\n]*", "", text)

def element_blocks(text: str):
    """Yield (start_line, own_text) for every { ... } block, excluding nested blocks' bodies."""
    stack = []  # (start index, line, list of own-text chunks)
    line = 1
    seg_start = 0
    for i, ch in enumerate(text):
        if ch == "\n":
            line += 1
        elif ch == "{":
            if stack:
                stack[-1][2].append(text[seg_start:i])
            stack.append((i, line, []))
            seg_start = i + 1
        elif ch == "}":
            if not stack:
                continue
            start, start_line, chunks = stack.pop()
            chunks.append(text[seg_start:i])
            yield start_line, "".join(chunks)
            seg_start = i + 1

for path in sorted(ui.rglob("*.slint")):
    rel = path.relative_to(root)
    text = strip_comments(path.read_text())
    if path.name not in ("theme.slint", "themes.slint"):
        for n, line in enumerate(text.splitlines(), 1):
            for m in hex_re.finditer(line):
                findings.append(f"{rel}:{n}: hex color {m.group(0)} outside theme.slint/themes.slint; use a Theme token")
    for m in colorize_re.finditer(text):
        n = text.count("\n", 0, m.start()) + 1
        tokens = re.findall(r"\bTheme\.([a-z0-9-]+)", m.group(1))
        if not tokens:
            findings.append(f"{rel}:{n}: colorize without a Theme icon token")
        for tok in tokens:
            if tok not in ICON_TOKENS:
                findings.append(f"{rel}:{n}: icon colorize uses Theme.{tok}; use icon-muted / icon-primary "
                                "(sidebar ramp) or a media-*/status token")
    for start_line, own in element_blocks(text):
        if re.search(r"\binner-shadow-(color|blur|offset-[xy])\s*:", own) and re.search(r"\bborder-width\s*:", own):
            findings.append(f"{rel}:{start_line}: element sets both inner-shadow-* and border-width; "
                            "put the specular on an inset child (GlassSurface)")

for f in findings:
    print(f)
print(f"lint-ui: {len(findings)} finding(s)")
sys.exit(1 if findings else 0)
