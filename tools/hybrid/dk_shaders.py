#!/usr/bin/env python3
"""Builds on the PC the deko3d shaders a console couldn't, for its next run (after 3ds-nx's
tools/switch/dk_shaders.py).

The hybrid build keeps each game's compiled shaders in
<Toronja user folder>/shaders/deko3d/<title id>/ (on the SD card) (<v|g|f>_<hash>.dksh) and builds the missing ones
on the console with its own uam. When that fails it leaves the shader's source beside them as
<v|g|f>_<hash>.glsl. Copy the folder to the PC, run this on it, and copy the .dksh back:

    python tools/hybrid/dk_shaders.py <folder> [--uam C:/devkitPro/tools/bin/uam.exe]

A folder copied from one console also fills another's (or a fresh SD card's) ahead of time: the
names are hashes of the shader sources, the same on every console running the same build.
"""
import argparse
import os
import shutil
import subprocess
import sys

STAGES = {"v": "vert", "g": "geom", "f": "frag", "c": "comp"}


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("folder")
    ap.add_argument("--uam", default=shutil.which("uam") or "C:/devkitPro/tools/bin/uam.exe")
    args = ap.parse_args()
    if not os.path.exists(args.uam):
        sys.exit(f"uam not found at {args.uam} (devkitPro's switch-tools, or --uam)")

    built = failed = 0
    for name in sorted(os.listdir(args.folder)):
        base, ext = os.path.splitext(name)
        if ext != ".glsl" or base[:1] not in STAGES:
            continue
        out = os.path.join(args.folder, base + ".dksh")
        if os.path.exists(out):
            continue
        r = subprocess.run([args.uam, "-s", STAGES[base[0]], "-o", out, os.path.join(args.folder, name)],
                           capture_output=True, text=True)
        if r.returncode == 0 and os.path.exists(out):
            built += 1
            os.remove(os.path.join(args.folder, name))
        else:
            failed += 1
            print(f"{name}: {(r.stderr or r.stdout).strip()[:400]}")
    print(f"{built} built, {failed} failed")


if __name__ == "__main__":
    main()
