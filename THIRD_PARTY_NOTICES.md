# Third-party notices

Toronja itself is GPL-3.0-or-later (`LICENSE.txt`), as Azahar and Dekopon. Bundled dependencies keep their own
licences. This file records additional extensions that change the resulting license of 
the binary.

## deko3d and uam: zlib

`externals/deko3d/` is deko3d 0.5.0 (devkitPro, fincs) with two fixes from SwitchWakerHD; see
`externals/deko3d/LICENSE` and `README-toronja.md`. uam (devkitPro, fincs) is fetched by the Switch 1 build
and linked into the NRO; its own code is zlib, its Mesa parts MIT.

## dkgl (3ds-nx): EUPL-1.2

`src/video_core/renderer_opengl/dkgl/` comes from 3ds-nx (EUPL-1.2, same author as Toronja) and is not
built yet.

## usbms (nx2-flow): GPL-2.0-or-later

`src/citra_switch/usb/usbms*.{c,h}` and `ffconf.h` come from nx2-flow's `menu/source/usb/` (GPL-2.0-or-later, same
author as Toronja), with the changes listed in `src/citra_switch/usb/README.md`. They read a USB drive on Switch 2 and
are built for Switch 2 only. `src/citra_switch/pc_storage.cpp` follows nx2-flow's `menu/source/pc_switch.cpp` (the
NXN1 client) under the same licence.

## FatFs: FatFs licence (BSD-style)

`src/citra_switch/usb/fatfs/` is FatFs R0.16 by ChaN, unchanged, set read-only by `../ffconf.h`. Its licence
(`src/citra_switch/usb/fatfs/LICENSE.txt`) asks that the copyright notice and the conditions be kept with the source;
a binary needs no notice. Built for Switch 2 only.

## lsfg-vk: GPL-3.0-or-later

`externals/lsfg-vk/` is a vendored subset of [lsfg-vk](https://github.com/PancakeTAS/lsfg-vk).

Its licence is GPL-3.0-or-later, thus when building a new binary, the result is only distributable
as **GPL-3.0-or-later**. Any `toronja.nro` built with `ENABLE_LSFG=ON` must therefore be GPL-3.0-or-later.
Toronja's builds use `-DENABLE_LSFG=OFF`.
