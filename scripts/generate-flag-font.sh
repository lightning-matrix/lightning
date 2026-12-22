#!/usr/bin/env bash
# Regenerate the bundled flag font and its test fixture from Mozilla's
# Twemoji COLRv0 release (graphics CC-BY 4.0, font code Apache-2.0).
#
# data/fonts/TwemojiCountryFlags.ttf: the same subset talkjs's
# country-flag-emoji-polyfill ships (regional indicators, U+1F3F4 and the tag
# letters, so England/Scotland/Wales too), kept as TTF because DirectWrite
# does not load WOFF2, and renamed so it cannot collide with an installed
# Twemoji. tests/data/NoFlagColorEmoji.ttf: a colour face named like Windows'
# emoji font that has the regional-indicator letters but no flag ligatures.
# Requires fonttools (nix-shell -p python3Packages.fonttools).
set -euo pipefail
cd "$(dirname "$0")/.."
url=https://github.com/mozilla/twemoji-colr/releases/download/v0.7.0/Twemoji.Mozilla.ttf
sha256=6d90152ee0d29e82fe2a87793af5aa4b7ad13e6538360889e141e81ed299ee8e

work=$(mktemp -d); trap 'rm -rf "$work"' EXIT
curl -sfL -o "$work/twemoji.ttf" "$url"
echo "$sha256  $work/twemoji.ttf" | sha256sum -c -

pyftsubset "$work/twemoji.ttf" --drop-tables+=FFTM \
    --unicodes=U+1F1E6-1F1FF,U+1F3F4,U+E0061-E007A,U+E007F \
    --output-file="$work/flags.ttf"
pyftsubset "$work/twemoji.ttf" --drop-tables+=FFTM --layout-features='' \
    --unicodes=U+1F600,U+1F1E6-1F1FF,U+1F3F4 \
    --output-file="$work/noflags.ttf"

python3 -P - "$work" <<'EOF'
import sys
from fontTools.ttLib import TTFont
work = sys.argv[1]
for src, dst, family in (
        ("flags.ttf", "data/fonts/TwemojiCountryFlags.ttf", "Twemoji Country Flags"),
        ("noflags.ttf", "tests/data/NoFlagColorEmoji.ttf", "Segoe UI Emoji")):
    font = TTFont(f"{work}/{src}")
    name = font["name"]
    postscript = family.replace(" ", "")
    for record in list(name.names):
        if record.nameID in (1, 4):
            record.string = family
        elif record.nameID == 3:
            record.string = f"{postscript}-Regular"
        elif record.nameID == 6:
            record.string = postscript
    font.save(dst)
EOF
python3 -P - data/fonts/TwemojiCountryFlags.ttf <<'EOF'
# Qt's DirectWrite engine sizes a COLRv0 glyph from the base glyph's own
# outline and draws nothing when that is empty, so make each empty base glyph a
# composite of its layers.
import struct, sys

path = sys.argv[1]
data = open(path, "rb").read()
count = struct.unpack(">H", data[4:6])[0]
tables = {}
for i in range(count):
    tag, _, offset, length = struct.unpack(">4sIII", data[12 + 16 * i:28 + 16 * i])
    tables[tag] = bytearray(data[offset:offset + length])

head, maxp, loca, glyf, hmtx, colr = (
    tables[t] for t in (b"head", b"maxp", b"loca", b"glyf", b"hmtx", b"COLR"))
glyphs = struct.unpack(">H", maxp[4:6])[0]
long_loca = struct.unpack(">h", head[50:52])[0]
offsets = list(struct.unpack(f">{glyphs + 1}{'I' if long_loca else 'H'}", loca))
if not long_loca:
    offsets = [2 * o for o in offsets]
outlines = [bytes(glyf[offsets[g]:offsets[g + 1]]) for g in range(glyphs)]
metrics = struct.unpack(">H", tables[b"hhea"][34:36])[0]

base_count, base_at, layer_at = struct.unpack(">HII", colr[2:12])
max_points, max_contours, max_elements = struct.unpack(
    ">HH", maxp[10:14]) + struct.unpack(">H", maxp[28:30])
for i in range(base_count):
    base, first, layers = struct.unpack(">HHH", colr[base_at + 6 * i:base_at + 6 * i + 6])
    if outlines[base]:
        continue
    parts, boxes, points, contours = [], [], 0, 0
    for j in range(first, first + layers):
        layer = struct.unpack(">H", colr[layer_at + 4 * j:layer_at + 4 * j + 2])[0]
        outline = outlines[layer]
        if not outline:
            continue
        n = struct.unpack(">h", outline[:2])[0]
        if n <= 0:
            sys.exit(f"layer glyph {layer} is not a simple glyph")
        parts.append(layer)
        boxes.append(struct.unpack(">4h", outline[2:10]))
        contours += n
        points += struct.unpack(">H", outline[8 + 2 * n:10 + 2 * n])[0] + 1
    if not parts:
        continue
    box = (min(b[0] for b in boxes), min(b[1] for b in boxes),
           max(b[2] for b in boxes), max(b[3] for b in boxes))
    glyph = bytearray(struct.pack(">h4h", -1, *box))
    for k, layer in enumerate(parts):
        # words, x/y offsets, more components
        flags = 0x0003 | (0x0020 if k + 1 < len(parts) else 0)
        glyph += struct.pack(">HHhh", flags, layer, 0, 0)
    outlines[base] = bytes(glyph)
    lsb_at = 4 * base + 2 if base < metrics else 4 * metrics + 2 * (base - metrics)
    hmtx[lsb_at:lsb_at + 2] = struct.pack(">h", box[0])
    max_points = max(max_points, points)
    max_contours = max(max_contours, contours)
    max_elements = max(max_elements, len(parts))

new_glyf, new_offsets = bytearray(), [0]
for outline in outlines:
    new_glyf += outline + b"\0" * (-len(outline) % 4)
    new_offsets.append(len(new_glyf))
tables[b"glyf"] = new_glyf
tables[b"loca"] = struct.pack(f">{glyphs + 1}I", *new_offsets)
head[50:52] = struct.pack(">h", 1)
head[8:12] = bytes(4)
maxp[10:14] = struct.pack(">HH", max_points, max_contours)
maxp[28:32] = struct.pack(">HH", max_elements, 1)


def checksum(blob):
    blob = bytes(blob) + b"\0" * (-len(blob) % 4)
    return sum(struct.unpack(f">{len(blob) // 4}I", blob)) & 0xFFFFFFFF


header, body = bytearray(data[:12]), bytearray()
start = 12 + 16 * count
directory = {}
# Table data keeps its original file order; the directory stays sorted by tag.
order = sorted(range(count), key=lambda i: struct.unpack(">I", data[20 + 16 * i:24 + 16 * i])[0])
for i in order:
    tag = data[12 + 16 * i:16 + 16 * i]
    blob = bytes(tables[tag])
    directory[tag] = struct.pack(">4sIII", tag, checksum(blob), start + len(body), len(blob))
    body += blob + b"\0" * (-len(blob) % 4)
out = header + b"".join(directory[t] for t in sorted(directory)) + body
head_at = struct.unpack(">I", directory[b"head"][8:12])[0]
out[head_at + 8:head_at + 12] = struct.pack(">I", (0xB1B0AFBA - checksum(out)) & 0xFFFFFFFF)
open(path, "wb").write(out)
EOF
ls -la data/fonts/TwemojiCountryFlags.ttf tests/data/NoFlagColorEmoji.ttf
