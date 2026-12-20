# LPC on a test unit, by the MCU-Link cable

Ask which unit, and whether it sends to a real server. Cable on the LPC1768 debug connector (J2 is the CTRL: plugging in there resets it). Record:

```
bash .claude/skills/lpc-test/scripts/bench.sh <station id> 2026-12-20T09:20 <folder outside git> [--allow-cuts]
```

in the background, with `caffeinate -is` for a night. It only reads, checks that the right unit is on the cable, and writes one
line a slot to `verdict.log` (`ok` or `LOOK`) and what the unit said to `slots.log`. `touch <folder>/readlog` adds the record store.
`--allow-cuts` only when the user agreed to stop the unit in the middle of a slot.

| # | Do | Right when |
|---|---|---|
| B1 | Run 24 h untouched, 08:45 included | every slot `ok`; record store: each record once, with its sent mark (no card) |
| B2 | `echo off > <folder>/cutnow`; then `restart`; then `early` | `off`: that record is queued and sent next slot, once. Others: sent once |
| B3 | SIM out for 2 slots, back in | one try a slot, no restart; stored records follow |
| B4 | Antenna off 4 h, back | sent in order afterwards, 4 records kept a hour |
| B5 | `bench/` fault scripts (`fault845.py`, `slotwake845.py`, TEST_FAULTS build keys) | restart times as in `bench/README.md`, rain kept |
| B6 | Card out for a day, **erase all data or update meanwhile**, card back | nothing already sent is queued again; the card is caught up |
| B7 | Main update and CTRL update by the office, with and without a card; power cut half way | installed, confirmed, record sent once |
| B8 | Cable off. Battery off and on again 3 times, each time while the modem is on; then leave it 1 h | after the 3rd: records stored, modem off; within the hour one try, then normal, and every record on the server once |
| B9 | Supply down to the point where the modem browns out, 2 h, then up | one drop-out an hour at most; as B8 afterwards |

A same-version update: target on the station page, "Check for update now", "Send it anyway", "Check for update now". The unit
takes office commands once an hour, and in the next 4 slots after one. Put back everything changed, and write which tests
ran on which unit and build in `docs/SYSTEM_DESIGN.md`.
