#!/usr/bin/env python3
"""A game's own entry in the Homebrew Menu, as the 3ds-nx ports have: an NRO with the game's title
and icon that opens Toronja straight into that game (launch screen, game, back to the menu).

    python tools/hybrid/make_game_entry.py toronja-game-entry.nro "sdmc:/roms/3ds/<file>.3ds" \\
        --title "<title>" [--author "<publisher>"] [--icon icon.jpg|png] \\
        [--toronja sdmc:/switch/toronja.nro] [--out <name>.nro]

toronja-game-entry.nro comes with every hybrid build (build/switch1/src/citra_switch/). This only
writes the two paths into it and puts the title and icon in its assets: no rebuild, and nothing of
the game goes into the file but its path. Copy the result anywhere under sdmc:/switch/.

The icon: a 256x256 JPEG as it is, or any image when Pillow is installed (pip install pillow). With
none, the entry keeps Toronja's icon.

For an entry on the HOME menu instead (an installed title, with the application's memory), point a
forwarder at the NRO this makes; 3ds-nx's tools/switch/make_forwarder.py does that with nx-hbloader.
"""
import argparse
import io
import os
import struct
import sys

MAGIC = b"TORONJA-GAME-ENTRY-V1"
FIELD_MAGIC, FIELD_NRO, FIELD_ROM = 32, 256, 768  # game_entry.c's struct GameEntry
NACP_SIZE = 0x4000
NACP_LANGS = 16


def read_assets(data):
    """(image, icon, nacp, romfs) of an NRO"""
    if data[0x10:0x14] != b"NRO0":
        sys.exit("not an NRO")
    size = struct.unpack_from("<I", data, 0x18)[0]
    image, rest = data[:size], data[size:]
    if rest[:4] != b"ASET":
        sys.exit("the NRO has no assets (icon, NACP): use the toronja-game-entry.nro of a build")
    (icon_off, icon_size, nacp_off, nacp_size, romfs_off, romfs_size) = struct.unpack_from("<6Q", rest, 8)
    return (image, rest[icon_off:icon_off + icon_size], rest[nacp_off:nacp_off + nacp_size],
            rest[romfs_off:romfs_off + romfs_size])


def write_assets(image, icon, nacp, romfs):
    header_size = 8 + 6 * 8
    icon_off = header_size
    nacp_off = icon_off + len(icon)
    romfs_off = nacp_off + len(nacp)
    header = b"ASET" + struct.pack("<I", 0) + struct.pack(
        "<6Q", icon_off, len(icon), nacp_off, len(nacp), romfs_off if romfs else 0, len(romfs))
    return image + header + icon + nacp + romfs


def put_string(buf, offset, size, text):
    raw = text.encode("utf-8")[:size - 1]
    buf[offset:offset + size] = raw + b"\0" * (size - len(raw))


def make_icon(path):
    data = open(path, "rb").read()
    try:
        from PIL import Image
    except ImportError:
        if data[:2] != b"\xff\xd8":
            sys.exit("the icon must be a JPEG without Pillow (pip install pillow)")
        return data
    img = Image.open(io.BytesIO(data)).convert("RGB").resize((256, 256), Image.LANCZOS)
    out = io.BytesIO()
    img.save(out, "JPEG", quality=92)
    return out.getvalue()


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("template", help="toronja-game-entry.nro from a hybrid build")
    ap.add_argument("rom", help="the game as the console sees it, e.g. sdmc:/roms/3ds/game.3ds")
    ap.add_argument("--title", required=True)
    ap.add_argument("--author", default="Toronja")
    ap.add_argument("--icon")
    ap.add_argument("--toronja", default="sdmc:/switch/toronja.nro", help="where toronja.nro is on the SD card")
    ap.add_argument("--out")
    args = ap.parse_args()

    for name, value, size in (("ROM path", args.rom, FIELD_ROM), ("Toronja path", args.toronja, FIELD_NRO)):
        if not value.startswith("sdmc:/"):
            sys.exit(f"the {name} must be a console path (sdmc:/...): {value}")
        if len(value.encode("utf-8")) >= size:
            sys.exit(f"the {name} is too long (at most {size - 1} bytes)")
        if '"' in value:
            sys.exit(f'the {name} can\'t hold a " (the loader\'s argument quoting)')

    data = bytearray(open(args.template, "rb").read())
    at = data.find(MAGIC)
    if at < 0 or data.find(MAGIC, at + 1) >= 0:
        sys.exit("the template's entry block isn't there (once): use the toronja-game-entry.nro of a build")
    put_string(data, at + FIELD_MAGIC, FIELD_NRO, args.toronja)
    put_string(data, at + FIELD_MAGIC + FIELD_NRO, FIELD_ROM, args.rom)

    image, icon, nacp, romfs = read_assets(bytes(data))
    nacp = bytearray(nacp.ljust(NACP_SIZE, b"\0"))
    for lang in range(NACP_LANGS):
        put_string(nacp, lang * 0x300, 0x200, args.title)
        put_string(nacp, lang * 0x300 + 0x200, 0x100, args.author)
    if args.icon:
        icon = make_icon(args.icon)

    out = args.out or "".join(c if c.isalnum() or c in " -_" else "_" for c in args.title).strip() + ".nro"
    with open(out, "wb") as f:
        f.write(write_assets(image, icon, bytes(nacp), romfs))
    print(f"{out}: opens {args.rom} in {args.toronja}")


if __name__ == "__main__":
    main()
