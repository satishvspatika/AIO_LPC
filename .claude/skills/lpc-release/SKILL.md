---
name: lpc-release
description: Compiles and releases the LPC (LPC1768 + LPC845) firmware into its release folder, for all or only some configurations, with release notes and zip files (SD card, OTA, factory) ready to attach to an e-mail. Use when asked to build, compile, release, package, re-release or send the LPC firmware, to make SD card or OTA files, or to write its release notes. "help" lists every option.
---

# LPC (LPC1768 + LPC845) firmware release

For the other boards use the `esp32-release` skill. All commands from the `AIO_LPC` folder:

```
python3 .claude/skills/lpc-release/scripts/release.py help
```

**If the user asks for help or options, run `help` and show its whole output as it is.** Turn what the user asks for into those
options: "only Bihar" is `build bihar`, "send the OTA files too" is `email --with sd,ota`. If it is not clear which version
or types are meant, show `list` and ask.

## Steps

1. **`list`**: the version in the source, what the release folder holds, the commits since the last release. A version that has
   been in the field is never built again under the same number: raise it first (the user decides the number).
   `--replace` is only for a version that stayed on test units.
2. **Test**: `/lpc-test full` must say PASS for this source. The build runs the host tests again itself.
3. **Commit** the source (with the user's yes). `build` refuses uncommitted firmware source.
4. **`build [WHAT]`**. Nothing reaches the release folder unless every file compiled, is of the right type and version, holds the
   office key, and all host tests passed. Files already there for other types stay, and their notes rows say which commit they
   are from. Run it in the background: about 1 minute.
5. **Release notes**: `build` starts them and lists the commits. Write every line marked TODO, then run `notes` again:
   - For the test team and the office, not for programmers: what they will see, in plain words, most important first.
   - Say honestly what ran on a real unit, which unit and type, and what did not. Built is not tested.
   - Faults that were in an earlier release: say what went wrong and from which version it is right.
   - No keys, passwords, phone numbers or server addresses that the team does not need.
   - The table of files is written by the tool. Do not edit it by hand.
6. **`check`** must say OK.
7. **`email [WHAT] [--with sd,ota]`**, if the user wants to send it: a PDF of the notes, one zip per kind with the PDF inside, and
   `EMAIL_....txt` with subject, text and attachment names. With only some types, the notes inside list only those.
   Read the text once and improve it. **Nothing is sent**: give the user the full paths; they send it.
8. **Report**: the folder, version and commit, the types with CRC32, the zip files with sizes, what was not tested on a unit.

## Where things go

```
Antigravity/RELEASE/LPC/v<version>/
  OTA/               fw_ksn_trg.hex, fw_bihar.hex, fw_ksn_tws.hex, ctrl.hex      for the office page
  SD_CARD/           the same four and fw.hex (old units)                        for the root of the card
  FACTORY_MCU-LINK/  full images for new boards, by the MCU-Link
  RELEASE_NOTES.md, .pdf; EMAIL_....txt; SHA256SUMS.txt; BUILD_INFO.txt and .json (commit and time of each file)
Antigravity/RELEASE/LPC/LPC-AIO_v<version>_CTRL_<version>_<MIG>[_<TYPES>][_OTA].zip     to attach
```

- Versions: `FIRMWARE_VERSION` in `LPC1768/user_config.h`, `FW845_VERSION` in `LPC845/boot/fw845_app.h` (when the CTRL changed),
  `MIG_VERSION` in `TEST_JIG/migrate/main.c` (when the conversion or the CTRL changed, as it carries the CTRL).
- When the CTRL source changed, run `LPC845/build.sh` and commit `ctrl.hex` first: the tool refuses another one.
- The e-mail holds only the card files and the notes unless the user asks for more.
- `RELEASE/make_release.sh` runs this tool.


## Not without the user's yes

Commit, push, a new version number, `--replace`, uploading to the office page, setting an update for any station, sending
an e-mail. The files hold keys: they go to the user's own team only, never to a public place or into git.
