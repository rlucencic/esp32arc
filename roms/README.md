# Acorn Archimedes ROM images

Put images of the OS ROMs here (they are copyrighted and not part of this
repository). The emulator recognises each by the version string in it and
its size:

| File | OS | Size |
|---|---|---|
| `arthur120.rom` | Arthur 1.20 (25 Sep 1987) | 512 KB |
| `riscos200.rom` | RISC OS 2.00 (05 Oct 1988) | 512 KB |
| `riscos311.rom` | RISC OS 3.11 (29 Sep 1992); 3.10 works too | 2 MB |
| `riscos201.rom` | RISC OS 2.01 (05 Jul 1990), the A540's (more than 4 MB): the desktop's (sdlarc) | 512 KB |
| `aka31.rom` | Acorn's AKA31 SCSI expansion card (SCSIFS 1.05): the desktop's A540 | 64 KB |
| `aka32.rom`, `aka35.rom` | The AKA32's and AKA35's (CDFS & SCSI 2.20): taken too, the AKA31's first | 64 KB |

`idf.py flash` writes them to the `rom_arthur120`, `rom_riscos200` and
`rom_riscos311` flash partitions.

A ROM in the `arc/roms` folder on the SD card, under any file name, is used
instead of the flashed one of the OS it holds (an Arthur image with one
byte too many, as some are, is fine).

RISC OS 2.01 and the SCSI cards' ROMs came from arcarc.nl's archive
(`ROMS/OS/ROM201`, `ROMS/Podule/Acorn/AKA31 SCSI/scsirom.rom`, `AKA32
SCSI/AKA32.ROM` and `aka35_scsi_cdfs.bin`) on 2026-12-19; the board doesn't
use them (sdlarc's data folder `arc/roms/` does, by their contents).
