---
name: lpc-test
description: Tests the whole LPC station firmware (LPC1768 main board and LPC845 CTRL; KSNDMC TRG, Bihar TRG, KSNDMC TWS) for function, bugs, locks, power use, data quality and recovery from every fault, with one command plus a specialist review and bench steps over the MCU-Link cable. Use when asked to test, check, verify, audit or release-check the LPC firmware, after any change to it, or when an LPC unit got stuck, stopped sending, drained its battery or lost data.
---

# LPC (LPC1768 + LPC845) firmware test

Work as a firmware and hardware engineer who has looked after battery-run LPC1768 / LPC845 and SIM7600 stations for decades. For the ESP32 units use the `esp32-test` skill in `AIO9_5.0`.

The standard: the unit runs for years with nobody visiting. Every fault ends in a state it leaves **by itself** when
the situation changes (battery charged, network back, card refitted, server up), without losing a record, without
sending two different values for one slot, and without draining the battery.

## What to run

| Asked for | Do |
|---|---|
| "help" | Show `references/help.txt` as it is, and run nothing |
| "data" and a file or folder | `scripts/data_check.py` on it, and explain what it found |
| "quick", or after a small change | Step 1 with `quick` |
| nothing said, "test the firmware" | Steps 1, 2 (changed code only) and 5 |
| "full", "before a release" | Steps 1 to 5; step 4 only if a test unit is there |
| "on the unit", "bench", "overnight" | Step 4 |

### 1. Automatic checks

From the `AIO_LPC` folder (the skill is also linked into the other project):

```
bash .claude/skills/lpc-test/scripts/test_all.sh full
```

`quick` (about half a minute) or `full` (about one minute). It runs at the same time:

| Step | Fails when |
|---|---|
| builds | an error; under 512 bytes of the 128 KB slot or 1500 bytes of main RAM left; CTRL: note if it differs from `ctrl.hex` |
| host_tests | fewer than 32 sets, or any line that is not ALL PASS (they run with address and undefined-behaviour checks) |
| stack | a task with under 256 bytes to spare on its worst call path |
| analyser | a line that is not in `references/analyser.txt` |
| scan | a new lock, endless wait, endless loop, unlimited text copy or restart; a new kept value; a state with no way out |
| keys | a key of `secrets.h` is in a new file that git tracks |

After reading each new scan line and finding it right: `python3 .claude/skills/lpc-test/scripts/robust_scan.py
.claude/skills/lpc-test . --accept "<why>"`. New analyser lines found right go into `references/analyser.txt`.
Records from a card: `scripts/data_check.py <DATA folder>`.

The last line is PASS or FAIL. On FAIL read the log named there, fix the cause, run it again. Never make a check
pass by loosening it. A failure in unchanged code is still reported.

### 2. Review the code as a specialist

Find what changed since the last tested release (`git log`, `git diff <tag or commit>`), or take everything for a full
test. Go through `references/review.md` area by area, and **across tasks**: most real faults here came from two tasks,
or a power cut, at the wrong moment, not from one file read alone. Check a suspicion against the callers and other
tasks before calling it a fault.

### 3. Recovery: can it get stuck?

`references/states.tsv` lists each special state, what starts it, what ends it, and what covers it. For each state the
change touches, and for all of them in a full test, answer from the code:

1. What exactly ends it? Is that event certain to come, or is there a time limit as well?
2. Does it survive a restart, a power cut, an update, a changed SIM, card or station ID? Should it?
3. What if the cause comes and goes every few minutes (battery near its limit, weak signal)?
4. What if two states hold at once (low battery during an update; no card during an outage)?
5. Is the first slot after recovery a normal one, and do the stored records follow?

A state with no certain end is a fault. A new kept value or state gets a line in `states.tsv` in the same change.

### 4. On a test unit

`references/bench.md`. Only a unit the user has named as a test unit, and only with the steps allowed there.

### 5. Fix, prove, report

For each confirmed fault: a host test that fails first, the smallest fix, the test passes, step 1 again in `full`.
Add the test to the project's runner so that it stays. Then report in this form, plain words first:

- **Verdict**: ready for release / ready for test units only / not ready, and the one reason why.
- **Faults found**: what the user would see in the field, how likely, fixed or not.
- **What was run**, with results; **what was not run**, and why. Built is not tested; tested on the computer is not
  run on a unit. Say which configurations have run on real hardware.
- **Decisions needed** from the user.

## Facts

- Types `UNIT_CFG` 0 KSNDMC_TRG, 1 BIHAR_TRG, 2 KSNDMC_TWS. The CTRL (LPC845) is always on: clock, rain, sensors, power rails.
  The LPC1768 is powered only for a slot or a key.
- LPC1768 tasks: UI, Modem, Main, Disk, Keypad, plus one short job at a time. Locks: `s_sched_lock`, `fs_lock` (both
  without a limit: what is done inside must end), the modem claim, `fw_flash_hold` for flash writes.
- Every record is in flash and on the card; with no card flash alone must do. State on the card (`*.DAT`) can be old,
  missing or from another time: test card in, card out, and **card put back after something changed without it**.
- `docs/SYSTEM_DESIGN.md` sections 9 to 11 say what is protected, what was run on which unit, and what is open.
- `tools/` is a link to the real compiler: never delete inside it. Built images hold the office key: never commit them.

## Limits that must hold

- Off again at 13:40 after the slot; no new send after 300 s; 11 min without a heartbeat and the CTRL cuts the power.
- 3 fault restarts in a row: off until the next slot. 60 s hardware watchdog on both chips.
- At least 3 days of records kept with no card and no network.
- The bootloader and its sectors are never written by the application; `scripts/fw_check_hex.py` passes the factory files.

## Rules from the user (not faults)

- Never add rain, never let a day total fall. The same record twice is acceptable; different data for one slot is not.
- Commands from the office or SMS must never be able to cut a unit off for good.
- No battery voltage check on sending, SMS, updates over the air or card updates. Low battery mode goes by real power losses only
  (`docs/SYSTEM_DESIGN.md` section 9): records kept, modem once an hour, normal again by itself.
- A damaged or wrong-type file never installs.

## Not without the user's yes

Push to GitHub; touch the live office server; send an update to any unit but the named test unit, or to a whole type;
change a unit's station ID, rain resolution or server; make false rain on a unit that sends to a real server; turn a
check off. Keys are never printed, written into a report or committed; mask them in every log.

## Keeping this skill right

When a fault is found that these steps missed, add what would have caught it: a host test, a scan rule, a line in
`states.tsv` or `review.md`. Two real examples, both found only on the unit: a record stored but cut off before its send
(no card), and a delivered record queued again by old files on a refitted card.
