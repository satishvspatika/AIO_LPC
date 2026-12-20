# LPC AIO data logger: release {VER}

**Release date:** {DATE}. Main firmware {VER}, CTRL {CTRL}, old-unit conversion {MIG}.

**Status:** TODO one line: for test units first, or for the field; which types ran on a real unit, which did not.

## What is new

- TODO what a person in the field or the office sees, one line each, most important first. No function names.

## How to update

1. Copy **all files** in `SD_CARD/` to the root of the card, not into a folder. The unit takes only the file for its own type.
2. Put the card in and wake the unit with a key, just after a slot has finished.
3. MENU > FIRMWARE UPDATE > MAIN F/W, EN to confirm. Keep the power on. The unit restarts and confirms after about 30 seconds.
4. MENU > FIRMWARE UPDATE > CTRL F/W, and wait for `CTRL UPDATE OK` (about 1 minute).
5. MENU > FIRMWARE must show {VER} and CTRL {CTRL}, with the same station ID as before.

By the office page: upload the files in `OTA/` and set them for each test station first, not for the whole type.
Station ID, settings and stored records are kept.

## What to test

| # | Units | Test | Right when |
|---|---|---|---|
| 1 | All | Update one unit of each type | The versions above are shown, same station ID, next record on the server |
| 2 | All | Leave it overnight, past 08:45 | All slots on the server; the day's rain starts again at 08:45 |
| 3 | TODO | TODO one line for each change above | TODO |

## Tested

- TODO what ran on the computer, what ran on which unit, and **what was not tested on a unit**.

## Known limits

- TODO or "None known."

## Files

| File |
|---|
