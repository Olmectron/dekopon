# usb/: games read from a USB drive (experimental)

The menu's reader of a USB drive, from the USB build of the nx2 fork of kaiHEN (branch `nx2-usb-romfs` of
Olmectron/kaihen, `usbms/`), where HEN itself has the same code to read a game's RomFS image from the drive.

- `usbms_hs.c`: the console's `usb:hs` service (USB host), for one mass-storage drive. Its shape on Switch 2 follows the
  notes of USB Tool for Switch 2 (ignotusbucius/usbtool-ns2); the code is written anew.
- `usbms.c`: SCSI over Bulk-Only Transport, the drive's partition (whole disk, MBR or GPT), FatFs, and a small file API.
- `fatfs/`: FatFs R0.16 by ChaN (its LICENSE.txt), unchanged; `ffconf.h` sets it **read-only** (FAT32 and exFAT). No
  write command is ever sent to the drive.

In nx2-flow (menu/source/usb/, GPL-2.0-or-later, commit 08ea877) the menu lists the game folders on the drive and the
USB build of the nx2 fork's HEN reads a game's RomFS from it.

## In Toronja (Switch 2 only)

Built for the Switch 2 (`OUNCE`) only: Switch 1 reads drives with libusbhsfs. `../usb_storage_switch2.cpp` opens usb:hs,
takes the drive on a thread of its own (and lets it go when it is taken out), and shows its volume to the emulator as the
read-only newlib device `ums0:` (`../readonly_devoptab.cpp`), so a ROM folder on the drive is read with `fopen`/`fread`.
The read form is 4 KiB x 4, the one known to work; nothing is ever written to the drive.

Changed here from nx2-flow:

- `ffconf.h`: `FF_USE_LABEL` 1, for `f_getlabel` (the volume's name in the menu). `f_setlabel` stays out (read-only).
- `usbms.h`, `usbms.c`: `usbms_mounted`, `usbms_stat`, `usbms_list_plain` (a folder as it is, files in parts not joined)
  and `usbms_label`, at the end of each file.
- `usbms_hs.c`: `hs_close` clears the failed-transfer mark, so that a drive taken out and put back in (a new session,
  with new endpoints) can be taken again.
