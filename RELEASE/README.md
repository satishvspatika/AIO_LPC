# RELEASE: the LPC release tools

Releases are no longer kept in this repo (23 Nov 2026). `make_release.sh` writes each one to the common release
folder next to the projects, `Antigravity/RELEASE/LPC/` (set `RELEASE_DIR` to use another folder). Older releases
are in this repo's git history.

```
RELEASE/                 (in this repo: the tools)
  make_release.sh        builds everything from source, tests it, packages one release
  notes_to_pdf.py        RELEASE_NOTES.md -> .html and .pdf (used by make_release.sh)

Antigravity/RELEASE/LPC/ (the releases)
  v6.9.66/
    RELEASE_NOTES.md     written by hand for each release (.html and .pdf are generated)
    OTA/                 upload to the office page (copied from SD_CARD by hand: the main files and ctrl.hex)
    SD_CARD/             copy to the root of a unit's SD card
      fw_ksn_trg.hex       main firmware, KSNDMC rain gauge
      fw_bihar.hex         main firmware, Bihar rain gauge
      fw_ksn_tws.hex       main firmware, KSNDMC weather station
      ctrl.hex             CTRL firmware (all types)
      fw.hex               old-unit conversion image (MIG); ignored by units already converted
    FACTORY_MCU-LINK/    full chip images for programming with the MCU-Link
    SHA256SUMS.txt       checksums of every image
    BUILD_INFO.txt       when it was built and from which git commit
  LPC-AIO_v6.9.66_CTRL_v1.17_MIG-1.10.zip   the bundle to email: SD_CARD/ + RELEASE_NOTES.pdf only
```

## Making a release

From 20 Dec 2026 the tool is the `lpc-release` skill: ask Claude for `/lpc-release`, or run `RELEASE/make_release.sh help` for every
option (only some types, OTA files in the e-mail, and so on). It starts the notes, compiles, tests, fills the folder, and makes
the PDF, the zip and the text of the e-mail. `RELEASE_NOTES.md` holds what is written by hand; the table of files is written by the tool.
