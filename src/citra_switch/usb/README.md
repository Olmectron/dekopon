# usb/: games read from a USB drive (experimental)

The menu's reader of a USB drive, from the USB build of the nx2 fork of kaiHEN (branch `nx2-usb-romfs` of
Olmectron/kaihen, `usbms/`), where HEN itself has the same code to read a game's RomFS image from the drive.

- `usbms_hs.c`: the console's `usb:hs` service (USB host), for one mass-storage drive. Its shape on Switch 2 follows the
  notes of USB Tool for Switch 2 (ignotusbucius/usbtool-ns2); the code is written anew.
- `usbms.c`: SCSI over Bulk-Only Transport, the drive's partition (whole disk, MBR or GPT), FatFs, and a small file API.
- `fatfs/`: FatFs R0.16 by ChaN (its LICENSE.txt), unchanged; `ffconf.h` sets it **read-only** (FAT32 and exFAT). No
  write command is ever sent to the drive.

The menu (Settings > Games from: USB drive) lists the game folders on the drive: `exefs/` and `romfs.bin`, one file or a
folder of parts `00`, `01`, ... as on the card. Each gets a small folder on the card, `/nx2-flow/usb/<name>/`, with its
code, name and icon; its RomFS stays on the drive, and the title's `nx2.ini` names it as `usb:/<path>`. Only the USB build
of the nx2 fork's HEN reads that.
