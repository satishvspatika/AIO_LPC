# AIO Telemetry Station: System Design, Memory Map, Data Flow and Test Record

State as of 2026-11-08 afternoon: LPC1768 firmware **v6.9.13**, LPC845 firmware **845-v1.5** (`446ff19`), branch
`v6.2.9-untested`. Two units: BIHAR_TRG 1923 (bench, v6.9.12 + 845-v1.5 since 09:00) and KSNDMC_TRG 1922 (v6.9.13 +
845-v1.5 since 13:10, now on a BSNL SIM).

This document is the single place for how the system is built and why, and for what has been tested. Where something
has only been built or read in code, and not run on a unit, it says so. Build steps and toolchain setup are in
`README.md`.

---

## 1. Purpose and requirements

A battery and solar powered rain (TRG) or weather (TWS) station that sends a record every 15 minutes over 4G/2G and
never loses data. It replaces deployed ESP32 + A7672S units and older LPC units, and must match the ESP32's behaviour
and server formats.

Requirements set by the product owner, in force:

| Requirement | How it is met |
|---|---|
| The 15th-minute transmission is critical | Wake at every slot; the record is saved before any send; failed sends go to a backlog |
| Slot wake 40 s after the boundary (845-v1.7: 30 s; 40 s from v6.9.55 build 12 with CTRL v1.16) | The LPC845 closes the slot at the boundary as before, but powers an LPC1768 that is off some seconds later, with the modem rail. Since CTRL v1.16 (v1.15 was an unreleased bench build) the delay is set by the LPC1768: `SLOT_WAKE_DELAY_SEC` in `user_config.h`, sent as `$W<seconds>;` at power-off whenever the CTRL reports another value (bits 10-15 of status-frame field 24; the CTRL accepts 10-55 s, starts at 30 s after any restart, and older CTRLs report 0 and are left alone). Tuning it needs a main firmware update only. The record is fixed at the boundary, so the wake time can't change any value sent. The server takes nothing before +62 s. The modem boots with its rail (no PWRKEY pulse) and needs 16-18 s to answer and 20-27 s to register (operator boots, 2026-11-08). At 30 s (v1.7 to v1.14) it was registered at the LPC1768's first check in 84 of 92 slots on 001903 (15-16 Nov), after a 26 s hold that was about 80 % of the 39 s awake. At 40 s the LPC1768 waits for registration where needed (to about +67 s) and does not pulse PWRKEY at a modem whose rail has been on under 30 s (v6.9.55 build 12); expected about 29 s awake. The modem rail can't come on earlier than the LPC1768's: the SIM holder select (P0.0) is driven by the LPC1768, so a modem booting with it unpowered could read the wrong holder. An LPC1768 already running at the boundary runs the slot itself, and a DSP or safety wake in the 40 s drops the late wake |
| Power: no chip runs flat out while waiting (v6.9.55 build 13, CTRL v1.16) | LPC1768: the FreeRTOS idle task sleeps the core (`vApplicationIdleHook`, WFI; not with a debug probe attached). LPC845: WFI at the end of its main loop; everything timed runs in the 1 ms SysTick. Sleep mode only: all clocks, timers, UARTs and both watchdogs keep running. Saving not yet measured |
| A damaged RTC read never becomes the time (CTRL v1.16) | `rtc_bcd_ok` (real BCD in range), `rtc_step_ok` (0-3 s on from the time held) or else two reads that agree; host test `bench/rtc_check_test.py`. Probe counters `rtc_bad_fields`, `rtc_steps_refused` |
| Don't lose records; don't loop and drain the battery | Flash + SD copies, backlog, missed-slot fill, send time limits, restart-loop limit |
| Rain day is 08:45 to 08:30 next day | LPC845 indexes samples from 08:45; day total resets only on a real change of rain day |
| `CUM_RF` never dips within a rain day | Never-dip rule on the LPC1768 (TRG); rain count kept across LPC845 restarts |
| No invented or random values | Missed slots are filled only from measured samples, or marked as not measured (signal -112/-110) |
| Bucket 0.5 mm | `RF_BUCKET_RESOLUTION 0.50` |
| Firmware files stay on the SD card | One card serves many stations; files are never deleted by the unit |
| No cables in the field | Both chips update from the SD card; MCU-Link only once, at the factory |
| Keep it simple and reliable | Prefer small, testable changes; anything uncertain falls back to proven behaviour |
| Every fix must hold for all three configs | Each build is made for KSNDMC_TRG, BIHAR_TRG and KSNDMC_TWS |
| Don't delay data during an outage | No hourly backoff; the modem tries at every slot |
| Memory is tight | RAM and flash checked on every build; ESP32 code is not ported as-is |

---

## 2. Hardware

Two microcontrollers on separate boards joined by a cable (LPC845 board J4 to LPC1768 board J9).

| Part | Role |
|---|---|
| **LPC845** (Cortex-M0+, 64 KB flash, 16 KB RAM) | Always on. Keeps time (DS1338 RTC), counts rain tips, reads sensors and battery, stores 3 rain days of 15-minute samples, and switches the power rails for everything else |
| **LPC1768** (Cortex-M3, 512 KB flash, 32 KB main RAM) | Powered only at slots or when an operator wakes it. Runs FreeRTOS, the SIM7600 modem, the 16x2 LCD and 3x3 keypad, the SD card, and all sending and storage |
| **SIM7600** | 4G LTE with 2G fallback, SMS, GPS. Powered by its own rail |
| **DS1338** | RTC with CR2032 backup (BT1). The coin cell connects only to the DS1338's VBAT pin, so its voltage cannot be measured on this board revision |

LPC845 power rail outputs (active low, 0 = on), read as `(GPIO PIN0 >> 26) & 7`:

| Pin | Rail | Bit in that value |
|---|---|---|
| PIO0_26 `SHDN_3V8` | SIM7600 | bit 0 |
| PIO0_27 `SHDN_3V3` | LPC1768 | bit 1 |
| PIO0_28 `SHDN_5V` | LCD | bit 2 |

So `111` = everything off (asleep), `100` = LPC1768 and modem on with LCD off (unattended slot), `000` = all on.

Other LPC845 board facts: JP1 links RST_845 to RESET (PIO0_5), JP2 links -PGM_845 to PIO0_12 (ISP). J2 is the
LPC845 SWD connector; **plugging the MCU-Link into J2 resets the LPC845** (reset status 2), which clears its RAM.
Inputs exist for BAT1, BAT2, solar (PIO0_21) and door sense. The separate JP1 on the LPC1768 board is USB power.

LPC845 reset status values (`SYSRSTSTAT`): 1 power-on, 2 reset pin, 4 watchdog, 8 brown-out, 16 software.
Status-frame field 24 carries those reset bits in bits 0-7, the clock state in bits 8-9 (CTRL v1.11) and the slot
wake delay in seconds in bits 10-15 (CTRL v1.16). CTRL v1.16 also refuses a `$S` that isn't 14 digits of a real
date and time followed by `;` (a damaged command used to set whatever it held).

---

## 3. Unit configurations

Chosen at build time with `UNIT_CFG` in `LPC1768/user_config.h`.

| Config | Server | Payload | SD update file | Notes |
|---|---|---|---|---|
| `KSNDMC_TRG` (0) | `rtdas.ksndmc.net` / 117.216.42.181:80 `/trg_gprs/update_data_sit_v3` | form fields, cumulative rain | `fw_ksn_trg.hex` | Second unit 1922 (Airtel IoT SIM), test station 1001 |
| `BIHAR_TRG` (1) | `rtdasbmsk.spatika.net` / 115.245.49.114:8085 `/Home/UpdateTRGData` | JSON, 15-min and cumulative rain | `fw_bihar.hex` | Bench station 1923, test station 1003 |
| `KSNDMC_TWS` (2) | `rtdas.ksndmc.net` / 117.216.42.181:80 `/tws_gprs/update_tws_data_v3` | form fields, temp, humidity, wind | `fw_ksn_tws.hex` | No rain total; no fill of slots not measured. Test station 1002 |

The LPC845 firmware (`ctrl.hex`, called `sensor.hex` before v6.9.26) is the same for all three.

**BIHAR_TRG** runs on bench unit 1923 (BSNL SIM). **KSNDMC_TRG** runs on unit 1922 (Airtel IoT SIM) since 2026-11-07
18:04, sending to the KSNDMC server. KSNDMC_TWS is built and passes the SD file check for each release, but has not
been run on a unit.

---

## 4. Software structure

### LPC1768 (`LPC1768/`)

| File | Purpose |
|---|---|
| `main.c` | Slot scheduler, slot run, missed-slot fill, never-dip rule, crash/stack/stuck restart logging, restart-loop limit, task creation |
| `sim7600_driver.c` | Modem power, registration, APN choice, HTTP over TCP (by name, by IP, then modem HTTP), SMS, GPS, time sync |
| `intermcu_protocol.c` | Parses LPC845 frames, sends commands, link statistics |
| `hal_power.c` | Rail and heartbeat commands to the LPC845 |
| `telemetry_formatter.c` | Server endpoints and payload formats per config |
| `storage_log.c` | SD card: debug log, day files, backlog, state files, `ERRORS.TXT` |
| `flash_log.c` | Record log in flash (sectors 25-29) |
| `flash_nvram.c` | Settings in flash (sector 1): station ID, location, last logged, calibration result |
| `errlog.c` | Error log in flash (sectors 9-11), copied to `ERRORS.TXT` |
| `fw_update.c`, `fw_app.c`, `fw_ctrl.c` | Firmware update of both chips from the SD card; watchdog |
| `ota.c` | Firmware over the air: daily check, download of the .hex to the card, hand-over to the SD update (section 7.6) |
| `ui_display.c` | LCD, keypad, screens, menu, calibration, status SMS, idle power saving |
| `boot/` | Bootloader, swap/journal core shared with the LPC845, layout header |

FreeRTOS 6.0.1. Since v6.9.8 the kernel (`tasks.c`, `list.c`, `queue.c`, `port.c`, `heap_2.c`) is compiled from
source by `build.sh` at `-O1`, the same level as the old prebuilt library. The prebuilt library ignored
`FreeRTOSConfig.h`, so stack overflow checking could not be turned on with it.

### LPC845 (`LPC845/`)

| File | Purpose |
|---|---|
| `main.c` | RTC, rain counting and debounce, sensors, 15-minute samples, rail control, frames to the LPC1768, command handling, crash handler, stack guard, rain count kept across restarts |
| `boot/boot_main.c` | LPC845 bootloader: swap, trial and rollback, watchdog start |
| `boot/fw845_recv.c`, `boot/fw845_app.c` | Receives a new image over the inter-chip link; trial confirm; watchdog feed |
| `app.ld`, `boot/boot.ld` | Linker layouts |

---

## 5. Memory architecture

### LPC1768 flash (512 KB)

| Address | Sectors | Size | Contents |
|---|---|---|---|
| 0x00000 | 0 | 4 KB | Boot stub (56 bytes) |
| 0x01000 | 1 | 4 KB | Settings (`flash_nvram`) |
| 0x02000 | 2-8 | 28 KB | Bootloader (uses 1.8 KB). Linker limit set to 0x7000 so it can never reach the error log. 7.03: sector 3 (0x3000) is checked blank as a guard (the bootloader ends at 0x2720); sectors 4-7 keep the health counts (restarts, time on per slot: a ring of 64 records of 256 B); sector 8 (0x8000) keeps the OTA state (16 records). Neither is used unless sector 3 is blank |
| 0x09000 | 9-11 | 12 KB | **Error log**: 48 pages of 256 B, a fixed ring |
| 0x0C000 | 12-15 | 16 KB | Firmware update journal |
| 0x10000 | 16 | 32 KB | Swap scratch |
| 0x18000 | 17-20 | 128 KB | **Application (slot A)**. v6.9.41: built with `-Os` (was `-O2`, which reached 128.6 KB with SMS commands): 110.4-110.9 KB, about 20 KB free for OTA and the health report. v6.9.13 uses 119,160 B (BIHAR_TRG), 119,332 B (KSNDMC_TRG), 118,108 B (KSNDMC_TWS); about 12 KB free |
| 0x38000 | 21-24 | 128 KB | Staging (slot B) for a new image |
| 0x58000 | 25-29 | 160 KB | **Record log**: 640 pages of 256 B, about 6.5 days of records |

`scripts/fw_check_hex.py` refuses any hex that writes settings (0x1000-0x2000), the error log (0x9000-0xC000), or
staging and the record log (0x38000-0x80000).

### LPC1768 RAM (32 KB main SRAM 0x10000000-0x10007FFF, plus 32 KB AHB SRAM 0x2007C000-0x20083FFF)

| Item | Size |
|---|---|
| FreeRTOS heap (`xHeap`, heap_2) | **20 KB since v6.9.15** (16 KB from v6.9.11), in AHB SRAM at 0x2007C000. Holds every task stack and queue. 4,128 B free after start-up on v6.9.14; about 6.9 KB expected on v6.9.15 (modem stack 832 words); a job task (896 words) needs about 3.7 KB |
| Modem receive buffers (`s_rx_buf`, `s_rx_temp`) | 2 KB each |
| Debug log ring buffer | 1,792 B (trimmed from 2,048 in v6.9.10) |
| HTTP request and capture buffers | 1 KB each |
| FatFs work areas | about 1.1 KB |
| **Free for the interrupt stack** | **about 6 KB** from 7.07 (variables end about 0x10006890); about 2 KB in 7.06, 16.8 KB in v6.9.11 |

The top 32 B of RAM are reserved for the IAP flash routines. RTC registers GPREG0-4 survive a reset and are used for
crash notes (GPREG0-1) and the fault restart count (GPREG4).

**AHB SRAM (v6.9.11).** Until v6.9.10 the second 32 KB block was unused (`.bss_RAM2` 0 bytes) while main RAM had
only 764 B left. v6.9.11 moves the heap there:
- `FreeRTOS_Library/portable/heap_2.c`: `xHeap` has `__attribute__((section(".bss.$RAM2")))`. The start-up code
  (`cr_startup_lpc17.c`) clears only the main `.bss`, so `prvHeapInit()` now clears the heap itself before first use;
  it starts from zero after every reset, as before.
- The USB-stick host driver was the only code that used this RAM (its buffers at 0x2007C000). It only ran for drive 1
  and the firmware mounts only drive 0 (the SD card); it is now off: `WITH_USB_MS 0` in `fat_sd/diskio.c`, and
  `fat_sd/ffconf.h` has one drive. Its code is still linked (kept by its interrupt vector) but never called. The unused
  UART `getline` helper also names 0x2007C000 and is never called.
- `hard_fault_capture` (`main.c`) saves the crash PC and LR only when the stack pointer is valid; it now accepts the
  AHB range too, since task stacks live there. Not yet forced on the unit (needs a crash test build).
- From v6.9.15 the heap is 20 KB (to 0x20080FFF); 0x20081000-0x20083FFF (12 KB) remains free.
- **Flash writes must take their data from main RAM (v6.9.18).** The boot ROM's copy-to-flash refused a source at or
  across 0x20080000 (the second AHB block). With the 20 KB heap of v6.9.15-v6.9.17, the update task (created when an
  update starts) gets its stack at 0x2007F538-0x20080338, so its first frames, holding the 256-byte page and the
  journal record, are above that address: v6.9.15 showed "UPDATE STOPPED FLASH ERROR" on 1922 (2026-11-08 evening),
  and revert, which writes a journal record from the same task, would fail the same way. Under v6.9.14 the whole
  stack was below 0x20080000 (0x2007F040-0x2007FE40), which is why the update to v6.9.15 worked. v6.9.18 copies the
  data into a static main-RAM buffer in every flash write (`fw_hal_program`, flash log, error log, settings) and logs
  the IAP status code when staging fails. Read back on 1922 through the probe: the staged v6.9.17 image was complete
  and valid; the frames put the page buffer wholly above 0x20080000 (writes worked) and the journal record across it
  (0x2007FFE0-0x20080104, the write that failed), so the boot ROM refuses a source that crosses the boundary. Units on v6.9.15-v6.9.17 run normally otherwise (their other flash writes
  come from tasks made at start-up, low in the heap), but need the probe on the LPC1768 to leave that version.

Task stacks (words of 4 bytes), with the lowest free seen on the bench:

| Task | Priority | Size | Lowest free | Notes |
|---|---|---|---|---|
| UiTask | 3 | 512 | 190 | |
| ModemTask | 2 | 512 (was 768) | 286 | |
| MainTask | 1 | 1088 (was 960) | 286 (was 160) | Runs the slots |
| DiskTask | 1 | 512 | 324 | Feeds the hardware watchdog; writes the error log |
| KbdTask | 3 | 160 | not measured | |
| Jobs: SMS, GPS, firmware update, test send | 1-2 | 896 (was 768) | SMS 118 (at 768), update about 450 | One at a time; refused safely if no memory. GPS not measured |

### LPC845 flash (64 KB, 1 KB sectors)

| Address | Sectors | Contents |
|---|---|---|
| 0x0000 | 0-3 | Bootloader (2.2 KB of 4 KB) |
| 0x1000 | 4-7 | Update journal (64-byte records, 64 pages) |
| 0x2000 | 8 | Swap scratch |
| 0x2400 | 9-32 | **Application (slot A)**, 24 KB. 845-v1.5 uses 19,516 B |
| 0x8400 | 33-56 | Staging (slot B) |
| 0xE400 | | Free to 60 KB |

Image info at slot base + 0xC0; vector 8 points to it (patched by `scripts/fw_image.py --lpc845`). The CRP word at
0x2FC is checked by `fw_check_hex.py --lpc845`, as some values lock the chip for good.

### LPC845 RAM (16 KB)

| Range | Contents |
|---|---|
| 0x10000000-0x10002510 | Application variables (data + bss), including 3 rain days of samples (845-v1.5) |
| 0x10002800-0x10002818 | `.noinit`: the kept rain count (magic, slot tips, day tips, rain day, restored flag, check value). **Fixed address from 845-v1.5**, so every later version finds it after an update restart; the linker stops the build if variables reach it. Before v1.5 it followed the variables and moved when they grew (v1.3 to v1.4 lost the count; `$T` restored it) |
| Above that to 0x10003FE0 | Stack, filled with 0xA5A5A5A5 at start-up; deepest use seen about 1.1 KB of 6.9 KB |
| 0x10003FE0-0x10003FFF | Reserved for IAP flash routines |

The LPC845 bootloader uses RAM only up to 0x1000082C, so it cannot overwrite the kept rain count.

---

## 6. Inter-chip link

UART at 9600 baud, LPC1768 UART3 to LPC845 USART0.

**LPC845 to LPC1768, once a second:** a `$D` status frame with present time, last record time, last 15-minute tips,
battery ADC, temperature, humidity, wind speed and direction, live tips, day tips, rail states, wake reason, reset
status, firmware version and a checksum. Also the replies to the commands below.

**LPC1768 to LPC845:**

| Command | Meaning |
|---|---|
| `$H;` | Heartbeat. The LPC845 cuts all power after 11 minutes without one |
| `$f<n>;` / `$n<n>;` | Rails off / on (bit 1 LPC1768, 2 modem, 4 LCD). `$f7;` powers everything off (sleep) |
| `$S<time>;` | Set the RTC |
| `$G<time>;` | Get the stored sample for that slot (missed-slot fill) |
| `$C` / `$c` | Calibration start / stop |
| `$R;` | Erase data: restart the rain-day total |
| `$T<tips>;` | Return the stored day total after an LPC845 power loss (adds once only) |
| `$UQ`, `$UB`, `$UD`, `$UE`, `$UR`, `$UC`, `$UK` | LPC845 firmware update: query, begin, data, end, restart, confirm, reported |

---

## 7. Design flow

### 7.1 A 15-minute slot (unattended)

1. **Boundary.** The LPC845 stores the slot's tips and battery in its day samples (`store_data`), then switches on the
   LPC1768 and modem rails (LCD stays off).
2. **+0 to +5 s.** The LPC1768 boots and checks that LPC845 frames are arriving (5 s). With no frames it stores and
   sends nothing, so a record of zeros can't be made; the slot is filled later.
3. **Missed-slot fill.** Slots missed while off are rebuilt from the LPC845's stored samples (signal -104) or, if the
   LPC845 was off too, filled as not measured (-112 this rain day, -110 an earlier one) on TRG only. A filled row
   needs a record from the same rain day (CUM_RF carried from it) or from the rain day just before (CUM_RF 0, as the
   total restarts at 08:45 and nothing was counted; v6.9.12). A rain day further on, or no record at all, stays
   empty (`NO_DATA_FOR_RAIN_DAY` in SLOTS.CSV). Rain 0 and the last record's battery in every filled row.
   If the LPC845's slot time is invalid (its clock lost, or not yet set after a restart), the slot is named from the
   LPC1768's clock rounded down to the quarter hour, and an ERROR is logged (v6.9.13). Before that only the server
   payload used the corrected time; SLOTS.CSV, the DATA file and backlog entries kept the LPC845's (e.g.
   `20000101001500`). The rain is still the count the LPC845 closed, so it may land one slot late, never lost.
4. **Hold to +62 s.** Servers refuse a record sent less than 62 s after its boundary. The hold counts all the time
   since the slot began (fixed in v6.9.2). Nothing is waiting for sensors here: the record was closed at the boundary (log text corrected in
   v6.9.55 build 12).
5. **Never-dip check (TRG).** `CUM_RF` is raised to the newest stored record's total if it would drop.
6. **Modem on and registered.** Up to 2 tries; 1 try after about an hour with no network. A missing SIM stops after
   one CFUN cycle. A modem whose rail came on less than 30 s ago is waited for, not pulsed (build 12). The log gives
   `Modem answered Ns` and `Registered Ns after the modem's power came on`: the figures that set the CTRL's wake delay.
7. **Save first.** The record goes to flash, then to the SD day file (the last row is compared first, so a restart
   can't add a second copy).
8. **Send.** Up to 3 tries, one per route (by name, by IP, by modem HTTP). The route that worked then carries up to 15
   backlog records. No new send starts after 300 s. (7.02) A backlog record the server answers with anything but a success (a refusal,
   HTTP 400/500, a "duplicate" page) gets a strike and the next record is tried in the same slot; after 3 slots it
   goes to `REJECTED.TXT`. Up to 20 records are tried a slot; the scan goes on from the last one (it read the whole
   file again for every record). Before 7.02 such an answer stopped the backlog at that record in every slot.
   A set-aside record (flag 2, kept in `BACKLOG.DAT`) gets 2 more tries in the 08:45, 09:30 and 11:30 slots after
   the normal backlog; only a slot whose own record got through uses one. Then flag 1 (delivered) or 3 (final),
   each noted in `REJECTED.TXT`. SD backlog only; the flash queue sets aside for good after 3 slots.
9. **Not delivered?** The record goes to the SD backlog, or to the flash queue if there is no card.
10. **GPS** (01:00, 07:00, 13:00, 19:00 with no saved position; 13:00 only once a position is saved; skipped below
    11.8 V), then a check for incoming SMS.
11. **Finish.** `SLOTS.CSV` line, stack margins logged, last slot saved, then `$f7;` to power off.

Measured on the bench: about **71 s** on-time for a normal slot, about **92 s** with no SIM, about **170 s** at a GPS
slot with no fix.

### 7.2 Operator use

DSP wakes the unit (LPC845 key wake). The LCD stays on until 90 s after the last key, or after the end of a job
(status SMS, GPS, update). Jobs still running after 8 minutes are cancelled, and the unit restarts if that fails.
Calibration: 5-minute run decided at 5 minutes (exactly 10 tips is PASS), then 1 minute to read, so about 6 minutes.
Power-off is refused during a slot, a job, a firmware update, and in the 5 s before a boundary. A slot that comes
while the LCD is on runs normally and is marked `OPERATOR` in `SLOTS.CSV`.

### 7.3 Screens and menu (v6.9.6 onward)

Scroll (read-only; EN does nothing): Station ID landing page, date/time, rainfall (TRG) or temp/humidity and wind
(TWS), battery, signal, location, last logged, backlog, field calibration result (TRG), and **POWER SAVE**,
which is one UP from the landing page (EN there powers off).

MENU (actions): SEND STATUS SMS, SEND GPS SMS, KEY TEST, ERASE DATA, FIRMWARE UPDATE, SET DATE/TIME, SET STATION ID.
BACK from an action returns to MENU. SEND GPS SMS (v6.9.40, was GPS UPDATE + SEND GPS SMS): with no saved position it
searches, saves and sends; with one it asks `SEND SAVED GPS?` / `EN=SEND UP=NEW`: EN sends the saved position at
once, UP searches first. Keypad sends are STAT_AD-F (from the field); SMS queries are answered STAT_AD-C (console/office). GPS needs only the modem on, so it works with no network (the SMS
then reports NO NETWORK). Solar voltage is off the LCD and its calculation removed (v6.9.40); the status SMS keeps its
SOLAR_CHARGING field as N for the format. The CALIB key starts calibration directly on TRG. DSP opens the power save prompt. SEND HEALTH
will go second in the menu when built. `TEST SEND` is switched off (`ENABLE_TEST_SEND 0`).

Landing page (v6.9.32, all three types): config name centred on line 1, station ID centred on line 2 (`ID: 1923` for
KSNDMC, `ID: 00001923` for Bihar). No version there: the next screen (v6.9.13) shows both chips'
versions, named as the two updates: `MAIN  v6.9.13` / `CTRL  845-v1.5`. The LPC845's is read about 11 s after boot
(`----` until then, or if it never answers) and replaced at once after a CTRL F/W update.

### 7.4 Time

The server's `Date:` header is checked on every delivered record and the RTC corrected if it is 20 s or more off
(15 s after a refused record; v6.9.63, was 90 s and 45 s: a clock 60-89 s fast sent before the server's +62 s). Tower time (`CCLK`) is used only if the RTC has no valid time; GPS also corrects it on
a good fix. With no valid clock a scheduled wake gives up after 3 minutes, or 2 with no network (v6.9.4). The bench
unit's clock reads 6-8 s behind the server and the Mac.

**LPC845 RTC watch (845-v1.5).** The LPC845 reads the DS1338 (I2C0, PIO0_10/11) every 100 ms. On 2026-11-07 unit
1922 stopped sending after 19:15: the I2C0 master jammed (STAT 0x800, start requested, nothing pending, both bus lines
high) while the modem was on. 845-v1.3 ignored the driver's errors, so the time read as zeros (2000-00-00), the minute
never changed and no slot wake came. Since v1.5:
- Both transfers of every read are checked. On failure I2C0 is reset (CFG 0, then re-init) and the last good time is
  kept (`rtc_i2c_resets` counts these). `Set_Time` retries once after a reset.
- If the halt bit is set, or the seconds stop for 3 s, the clock is restarted (`rtc_kicks`).
- Safety net: if the time is invalid (year < 24) or unread for 60 s with the LPC1768 off, the LPC845 wakes it after
  15 minutes (`bad_clock_wakes`) so it can take tower or server time.
Jams come only while the unit is awake, about 1-7 per slot on 1922 (the modem is the likely source); none seen asleep.

### 7.4b SMS commands (v6.9.41)

`VARSHA <CMD> [value]` (as the ESP32 fleet, any case, `=` optional) or the older `#CMD[=value]`. Parsed in
`sms_cmd.c` (host test `tests/sms_cmd_test.c`), run in `sim7600_check_incoming_sms()` after each slot's send (and every
few seconds while the LCD is on). `AT+CMGL="ALL"` (1 KB copy); up to 4 whole messages per slot, each with its own sender,
each deleted by its index (`AT+CMGD=<i>`) before it runs. More, or one cut off at the end of the copy, stay on the SIM
for the next slot (v6.9.42; v6.9.41 deleted everything after 4, cut ones included). SMS sent while the modem is off are held by
the network and delivered 10-30 s after the next registration, so since v6.9.44 a listening slot keeps the modem on
until `SMS_LISTEN_SEC` (25 s) after registration, checking every 5 s (`sms_listen()` in main.c). Testing: every slot
(`SMS_LISTEN_ALL_SLOTS 1`); later only the hh:00 slots in `SMS_LISTEN_HOURS` (3-4 a day, user 2026-11-13). v6.9.45:
the window first sets automatic radio mode (`AT+CNMP=2`, `sim7600_prepare_sms_listen()`) and waits for `+CREG` voice/SMS
registration (10 s at most): slots register 4G-only (`CNMP=38`) for data, and BSNL then delivers no SMS at all (001903,
2026-11-13 12:30 and 12:45 windows got nothing; in automatic mode on LTE with `+CREG: 0,1` SMS arrive at once). v6.9.46 (field
and M2M SIMs): a command whose SMS-centre time stamp is more than `SMS_MAX_AGE_MIN` (24 h) older than the unit's clock
is deleted unrun (until v6.9.43 nothing was ever read or deleted, so field SIMs can hold old `#TIME=` commands); no
valid clock means unknown age, and it runs. UCS2 bodies (hex in text mode, sent by phones with a Kannada/Hindi
keyboard) are decoded when plain ASCII. Once a power-on the slot logs `SIM message store: used of total` (ERROR
when full: the network can't deliver then). M2M plans that block person-to-person SMS can't be fixed in firmware:
the log then shows `registered for SMS` with `No SMS waiting`. v6.9.47: the window registers afresh (`AT+COPS=2`, `AT+COPS=0`) so other operators' SMS centres hear the unit is back, and each SMS taken keeps it open 20 s more (90 s at most): an SMS centre hands queued messages over one at a time. v6.9.48: a slot that sends nothing (CTRL silent, TWS without temperature/humidity) still listens (`sms_only_session()`), and no window starts once the slot's 300 s are used. Replies go to the sender and start
`STN <id>`. A sender that isn't a phone number (operator adverts) gets nothing.

| Command | Who | Does |
|---|---|---|
| `GET_STATUS` (`#STATUS`, `#STAT`) | anyone | ESP32 status SMS, `STATUS-C`, to the sender |
| `GET_GPS` (`#GPS`) | anyone | saved position, `STAT_AD-C`, to the sender |
| `GET_CONFIG` | anyone | ID, type, MAIN and CTRL versions, server mode, server 2, number of office numbers |
| `SET_TIME YYYYMMDDHHMMSS` (`#TIME=`) | office | sets the clock as the server correction does (rain-day total kept) |
| `SET_STN_ID <1-6 or 1-8 digits>` | office | zero-padded to the type's length, saved to flash |
| `SET_SERVER_2 host=..;port=..;path=/..;key=..` / `OFF` | office | server 2 (key optional: replaces the payload key for server 2) |
| `SET_SERVER_MODE 0/1/2` | office | 0 server 1 only, 1 server 2 only (live + backlog), 2 both (server 2 gets one copy of the live record, no backlog, its clock not used) |
| `SET_OTA_SERVER <host> [port]` / `OFF` (build 23) | office | where the unit asks for firmware (section 7.6); kept in `OTASRV.DAT` on the card; OFF goes back to the built-in address |
| `ADD_NUM` / `DEL_NUM <number>`, `GET_NUM` | office | office number list (up to 5, last 10 digits; the last one can't be removed) |
| `STOP` / `RESUME` (v6.9.48) | office | STOP: no HTTP sends at all, nothing queued (junk values are never sent, even after RESUME); the record is still written to the card; the modem still listens for SMS; while stopped the clock is corrected from network time (`AT+CCLK?`). Kept in flash (`sending_stopped`); SLOTS.CSV `STOPPED`, GET_CONFIG and the LCD backlog screen show it. RESUME: sending from the next slot |
| `ERASE_DATA <station ID>` (v6.9.48) | office | The keypad's ERASE DATA (`data_erase_all()`). The ID must be this unit's (leading zeros ignored). Done by the main task only: after the slot is recorded, or at once with the LCD on (the UI holds its power save until the erase is over, v6.9.54). Not done with CTRL silent (its rain total would be left behind) |

**v6.9.49 to v6.9.54 (13 Nov, first test-team production cut with CTRL v1.14 and MIG-1.9):**
- Listening slots (v6.9.55 build 8): 11:00, 11:15, 16:00, 16:15 (`SMS_LISTEN_ALL_SLOTS 0`, `SMS_LISTEN_SLOTS 1100, 1115, 1600, 1615`). Each re-joins the network (COPS=2/0) after 4 s SMS quiet, so other operators' SMS centres are alerted; the second of each pair catches what the first didn't. Was 11:00 and 17:00 only. Other slots do no
  SMS check at all (no extra modem time). A listening slot always reads the SIM once; the window itself only with
  `SMS_LISTEN_MIN_BUDGET_SEC` (120 s) of the slot left. Commands live 48 h (`SMS_MAX_AGE_MIN`); `SET_TIME` is refused
  when more than 15 min old by the network's time (`AT+CCLK?`), not this unit's clock.
- STOP: decided first in the slot; the record goes to flash (empty payload: never sent, skipped by the no-network
  run, Last Logged and station ID recovery) and the card; the modem comes on only on listening slots.
- Slot name: the main board's own name (`own_name`, from its clock at slot start) wins. CTRL closes a slot only when
  it sees the boundary minute, so a clock set forward over it skips the close. CTRL's record for a later slot: the
  slot's own sample is asked for (`$G`); for an earlier slot (or none): no 15-min rain of its own, CUM_RF kept.
- Settings sector writes and CTRL commands run with the scheduler suspended (no interleaving between tasks);
  telemetry copy and clock writes in critical sections; modem acquire is one test-and-set; sleep never powers the
  modem off or restarts under a started slot (it defers); backlog entries are kept whole on a full card.
- TWS wind: CTRL v1.14 counts a pulse only when PIO0_19 holds its new level for 2 samples 1 ms apart
  (`wind_sample_1ms()` in SysTick), not every SCT edge: sub-ms spikes from a mains supply had read 53-85 m/s with the
  cups still. The main board still sends a 15-min average above `WS_AVG_MAX_MPS` (30) as 0.0 and logs it. The LCD
  shows the last 3 s (`lcd_wind_speed`), not the slot average.

**v6.9.55 (14 Nov, in progress): SMS from other operators, every slot listens. Builds 1-3's radio changes below were REVERTED in build 4 (see end of this note).** The modem starts by itself at the
slot boundary and registers during the sensor hold, in automatic mode on LTE with voice/SMS (`+CREG: 0,1`). Switching
it to 4G-only (`CNMP=38`) at about +34 s dropped the voice/SMS part just when another operator's SMS centre, told
the unit was back, tried to deliver; it backed off, and the window's re-attach (`COPS=2`/`0`) did not bring it back
(001903, 13 Nov: Jio SMS of 15:38 missed the 15:46 and 16:01 windows, came 19 s after an LCD power-on at 16:35, where
the mode is never changed). Now: where the learned plan wants 4G and `+CEREG` and `+CREG` are both registered at the
start, the radio mode is left alone (`s_sms_reg_from_power_on`), counted as 4G in 1 s; `sim7600_prepare_sms_listen()`
then only checks `+CREG` (no CNMP, no re-attach). `sim7600_power_off()` sends `AT+CNMP=2` before `AT+CPOF` (the modem
keeps its mode over a power-off), so the next self-registration includes SMS. `SMS_LISTEN_ALL_SLOTS 1` (user,
2026-11-14). `TESTING_DEBUG_LOG` removed: `PRODUCTION_BUILD` is the only build switch; test cards carry `DEBUGLOG.ON`.
SMS send (same build, 14 Nov 08:30): BSNL on LTE confirmed a reply (`+CMGS`) 102 s after Ctrl+Z; the 60 s wait had
given up, the modem (still busy, so silent) was restarted and the reply sent again (4 copies reached the Jio phone).
Now `send_sms_to_number()` waits `SMS_CMGS_MORE_MS` (120 s) more, and once the text is handed over
(`s_sms_handed_over`) `sim7600_send_sms()` never repeats it; only `+CMS ERROR` or no `>` prompt allows the second try.
The UI's deferred power save also waits for `!sim7600_is_busy()` (it had retried every 50 ms, 340 log lines).
Build 3 (14 Nov 08:50): at 08:45 the modem's own registration was on 3G (`CEREG 0,4`, `CREG 0,1`), so the LTE-only
check failed, 4G was forced, none in 6 s, then 2G: SMS registration lost again (GET_GPS/GET_NUM not delivered).
Now `auto_registration_kept()`: CREG registered at the start, then up to max(10 s, plan's 4G wait) for CEREG or
CGREG, any access technology (COPS AcT); kept unless the plan says no 4G and it is on 4G. Kept on 3G/2G:
`s_net_mode` 0, nothing learned. Policy message: "Sent on 2G (no 4G this time)" unless `datafail4` caused it.
Build 4 (14 Nov 09:10, user decision): 09:00 kept 4G in automatic mode, data dropped after CGACT (`CEREG 0,4`), all 3
attempts failed, and the window (SMS-registered since power-on) still got the 08:55 Jio SMS: none. Jio delivery
delays 20-57 min match its own retry timer, not an alert on re-registration, so keeping registration gains nothing.
Reverted: `auto_registration_kept`, `CNMP=2` before `CPOF`, the no-re-attach window. Kept: every slot listens,
no repeat of a handed-over SMS (`s_sms_handed_over`, `SMS_CMGS_MORE_MS`), UI sleep waits for the modem, the policy
message, one build switch. Known limit: other operators' SMS 20-60 min; BSNL next slot.
Build 5 (14 Nov 09:55): `SMS_LISTEN_SEC` 10 (was 25; user): every SMS that came today was on the SIM at the first
check after registering, so the wait caught nothing; slots had taken ~36 s (data ~7 s). Office list default adds
9980052058 (Airtel, 5 of 5). Airtel->BSNL measured 12 and 17 min (retry timer, like Jio).
Build 14 (16 Nov, SMS flow review): `SMS_LISTEN_SEC` 20 (4 slots a day listen now, not 96; first SMS came up to
10 s after the fresh join), `SMS_LISTEN_MORE_SEC` 60 and `SMS_LISTEN_MAX_SEC` 240 (the next queued SMS comes
30-50 s after the reply to the one before: 14 Nov 10:37-10:39; with 8 s the unit switched off 14 s after the last
SMS and the rest of the queue waited a slot or a day). `sms_listen()` reads the SIM again (twice at most, inside
the slot's time) when its last check took any. `list_sms()`: the `AT+CMGL` wait ends on the list's own
`\r\nOK\r\n`, and only an error line ends it early (`s_list_wait`): `ERROR` inside a message's text used to
stop the list being read, leaving that message on the SIM to block all later commands.
Build 6 (14 Nov 11:00): Airtel re-delivered 3 commands (same SMSC stamp) after first deliveries that coincided
with `COPS=2` (09:31:17) or our `AT+CMGS` in progress (+CMTI at 10:37:29, 10:38:14); the SMSC, without the
acknowledgement, fell back to its retry timer and held its FIFO for the number (1 h+), released by a new SMS.
Now: `sim7600_prepare_sms_listen()` CNMP=2 and waits `SMS_REG_WAIT_SEC` (15) for CREG before any COPS=2/0;
`note_sms_arrival()` (+CMTI seen in `wait_response`/`clear_rx`, or messages listed) gates replies and power-off
(`wait_sms_quiet`, `SMS_QUIET_MS` 4 s, max 15 s); the list is re-read until it stops growing; repeats (sender,
stamp, text in the last 10, `sms_seen_*` in sms_cmd.c, host-tested, `SMSSEEN.DAT` fixed 350 B) are not answered.
User idea parked: unit-originated SMS after HTTP as a trigger (doubtful: goes via BSNL's SMSC, not Airtel's).

Office numbers start as `SMS_OFFICE_NUMBERS` (user_config.h, = the status SMS number) and live, with server 2 and the
mode, in the settings sector's second page 0x1100 (`remote_settings_t`, CRC; blank or damaged = defaults). Every
settings write now writes both pages (512 bytes), so neither can erase the other.

### 7.5 Firmware update from the SD card

LPC1768: MENU > FIRMWARE UPDATE copies the config's file (`fw_bihar.hex` etc.) to staging, checks it, restarts into
the bootloader, which swaps it in and gives it 3 boots under a 5-minute watchdog. The new image confirms itself after
30 s with good LPC845 frames, or is rolled back. `REVERT F/W` goes back to the previous image.

LPC845 (CTRL F/W): the LPC1768 sends `ctrl.hex` over the link (about 60 s, about 330 B/s), the LPC845 checks it,
swaps it in (about 9 s) and runs it on trial until the LPC1768 confirms it with `$UC`. A hang on trial is restarted
by the bootloader's 5.3-minute watchdog and rolled back. Updates are refused within 3 minutes of a slot. The LPC845
restart drops the rails, so the LPC1768 restarts too; the rain count is kept (845-v1.3).

CTRL chip with no bootloader (v6.9.33; a replaced CTRL board, blank or on old firmware): CTRL F/W finds the LPC845
silent and shows `NO CTRL BOOTLDR` / `FIT JP1+JP2, EN`. With both jumpers on the CTRL board (checked: a moment's
pull-down on P0.5/P1.0 loses to the board's 4K7 pull-ups only through a fitted jumper) EN saves the request in RTC
GPREG0/1 (magic + ctrl.hex CRC) and restarts. At boot, after `storage_log_init()` and before any task, `ctrl_isp.c`
runs the migration image's M1 method (TEST_JIG/migrate, proven on 2114) bare-metal, interrupts off, timed by the DWT
cycle counter: ctrl.hex checked again (same CRC as the menu saw), LPC845 ROM loader entered at a quarter clock with
the 52-byte RAM stub holding the rails, then `ctrl_isp_core.c` writes rescue sector 0, sectors 1-63 (CTRL bootloader
built in from `LPC845/LPC845_BOOT.bin`, firmware from ctrl.hex at 0x2400, rest blank), sector 0 last, and compares
the whole chip. LCD: CTRL.HEX / CTRL CHIP progress, then the result and `REMOVE JP1+JP2`; once both are off for 1 s
the LPC1768 restarts. The result goes to the debug log and `UPDATE.TXT` ("CTRL ROM LOADER: ..."). Any failure leaves
sector 0 as the rescue program or blank (boot ROM opens its loader), so CTRL F/W with the jumpers starts over.
Host test `LPC1768/tests/ctrl_isp_test.c` (in bench/host_tests.sh): simulated NOR flash, real ctrl.hex and CTRL
bootloader, power cut after each of the 219 flash operations then rerun, 600 runs with random operation failures,
file changed after the check; mutation-checked. Main stack at boot about 1.4 KB of 14 KB free; task stacks
unchanged; +2.2 KB main RAM, about 10 KB code. Spare CTRL boards should still get the bootloader by MCU-Link first.

Outcomes are written to `UPDATE.TXT`.

### 7.6 Firmware over the air (OTA; v6.9.55 build 23, on the bench from 2026-11-17)

OTA only brings the firmware file to the SD card. The file is the same `.hex` that goes on a card by hand, and it
is checked and installed by the code of section 7.5 (`fw_update_check`, `fw_update_stage`, the bootloader's swap,
trial and rollback). No OTA code writes to flash. `ENABLE_OTA` (user_config.h) switches it off.

**Server.** Ours, `187.127.175.183` port 80 (user, 2026-11-17: the address itself; no name yet). Changed without a
new build by `OTASRV.DAT` on the card (`host port`), written by SMS `SET_OTA_SERVER <host> [port]` / `OFF`
(office numbers only). Source and set-up: `ota_server/`.

**When the unit asks** (`ota_slot_step`, after a slot whose record was delivered, after the SMS check, modem still
held): on its check slots (00:30 and 12:30 + 15 min x (station number mod 8); v6.9.60: 01:00 and 13:00), on every slot while a download is unfinished,
at the first slot after an install (to report), and on every slot if the card holds `OTA.NOW` (bench). Never with
backlog pending, a card fault, firmware on trial, or the battery under 11.8 V (a reading under 2 V is a broken
sense line and is allowed, as for the SD update). v6.9.61: the check always goes on its slots; only a download
waits, and only below 11.0 V (`OTA_MIN_BATTERY_V`). The keypad SD update uses the same 11.0 V (was 11.8 V). **From 7.07 neither has a battery check** (section 9, Low battery).

**Protocol** (plain HTTP GET, text, one socket kept open; `sim7600_http_get`):

| Request | Answer |
|---|---|
| `/lpc/check?id=<station>&p=<type 0-2>&v=<version>&c=<running image CRC>&s=<0 idle, 1 downloading, 3 failed>&t=<image CRC that failed>&w=<can it download now>` | `OTA NONE` or `OTA FW <file bytes> <file CRC> <image CRC>` |
| `/lpc/fw?id=<station>&c=<file CRC>&o=<offset>&n=<bytes, up to 1024>` | `@<CRC-32 of the piece>` + newline + the piece. 404 `OTA GONE` if the file was withdrawn |

`w=` (v6.9.64; ESP32 AIO9 6.60+, DWLR-D15-S.25+): `0` ready to download, `b<volts>` battery below the download limit, `q<n>` records still to send. The unit uses the same test after an offer, so the office page shows why an offered file is not coming ("Waiting: battery low", "Waiting: records to send") and when the next check is. Older units send no `w=`; the page then says the firmware doesn't tell why.

`e=` (v6.9.64; AIO9 6.61, DWLR-D15-S.26), with `s=3`: why the unit gave that image up. `C` crashed again and again on trial, `N` delivered no record within 2 h of the install (the unit went back), `B` did not start / did not stay, `T` another station type, `K` not a good image, `D` arrived damaged 3 times, `X` flash write failed. New firmware from OTA must deliver a record within 8 slots on every unit type (LPC: OTA.DAT phase I, then FW_J_REVERT_REQ), so an update can't leave a unit running but silent.

An image is known by its CRC (builds share a version string), so the office can also send an older build.

**Download.** Pieces of 1024 bytes, each checked against its CRC, appended to `OTA.TMP` and synced to the card
before the next is asked for: the file's size is how far the download has got, so a power cut or a lost network
goes on from there at the next slot. Three bad replies in a row stop it for this slot. No new piece is asked for
within 330 s of the next slot. A reply is at most about 1.2 KB, inside the driver's 2 KB buffers, and the modem's
receive mode is left as the data posts use it.

**Install** (`ota_install_step`, at the end of `run_slot`, after SLOTS.CSV and LASTSLOT.DAT: a restart any earlier
would have the slot taken for unfinished and sent again). Needs 300 s to the next slot, else it waits for the next
one. The file is checked as a card file is, its image CRC must be the one offered, it is copied to staging, and the
unit restarts into the bootloader.

**State**, `OTA.DAT` on the card: `<file CRC> <image CRC> <file bytes> <phase>`: `D` downloading, `I` install started,
`F` that image did not stay (rolled back) or its file was refused. An `F` image is never taken again; a different
build is. The server learns the result from the next check: the running CRC is the target (updated), or `s=3`
with the failed image.

**Not there, by choice (user, 2026-11-17: as small as possible):** no signature (5.1 KB of flash is left; the
unit takes firmware only from the one server address, so the server's security is the protection), no binary
format (the .hex is about 353 KB against 126 KB), no OTA without a card, no CTRL update yet.

**Airtel M2M SIMs** reach only approved addresses (bench 2026-11-17: the socket opens, the request goes, and it is
closed in 1 s with no reply; BSNL reaches the server). On such a SIM the check costs a few seconds and logs
`OTA: no answer`. Airtel has to approve `187.127.175.183` port 80.

Memory: image 125.6-126.0 KB of 128 KB (was 121.2-121.5); +0.4 KB RAM; main task worst-case stack unchanged
(3504 of 4352 B: the OTA path needs 1408 B under 1032 B of slot frames). Host tests: `tests/ota_test.c` (pretend
server, card and clock: resume, bad replies, withdrawn or changed file, rollback, time limit; mutation-checked)
and `tests/ota_get_test.c` (the reply parser as it stands in the driver, cut at every position).

**v6.9.57-v6.9.59 (2026-11-17, 1922):** the request closes the network and tries again when the modem refuses
to open the connection (`+CIPOPEN: 0,4 ERROR`, socket 0 still closing after the data post on 2G), 3 attempts;
the failing step and the modem's reply go into the `OTA:` log line; a failed daily check is retried at the next
3 delivered slots that day (`OTARETRY.DAT`); a check put off for records still to send is logged. After an
install the unit powers off once the new firmware is confirmed (it stayed on to the next slot), and a slot that
`LASTSLOT.DAT` shows finished is not sent again after the install restart. Proven by OTA on 2G, 16:45.

**v6.9.63: CTRL firmware by OTA.** The check also says what the CTRL runs (`&cc=<image CRC>`, between `p` and `v`;
`00000000` until the CTRL has answered this boot). The server may answer `OTA CTRL <file bytes> <file CRC> <image
CRC>`, the same form as `OTA FW`, but only when no main-board update is waiting for that station. The file is
`ctrl.hex`, fetched exactly as a main file (same pieces, `OTA.TMP`, resume). OTA.DAT uses lower-case phases for it
(`d`, `i`, `f`); `s` and `t` cover it, and the server tells the two apart by the CRC. Install (`ota_install_ctrl`,
at the end of the slot, 300 s to the next): no rain in this slot or the one before (the CTRL counts nothing for the
~10 s it installs), the file checked as CTRL F/W checks `ctrl.hex` and its image CRC the one offered, the CTRL
asked (`$UQ`) and not on trial, then sent with the code of MENU > FIRMWARE UPDATE > CTRL (about 70 s), phase `i`,
`$UR`. The CTRL restarts into it and powers this board up (`woke=B`), which confirms it (`$UC`, fw_app.c) as after a
keypad update; its bootloader puts the old one back after 3 failed trial starts. The next check: CTRL running the
image, `-` and reported; else `f` (never taken again; another build is). A CTRL with no bootloader: `f`. A link
failure while sending: the file is dropped and fetched again at a later check (at most twice a day), not `f`.
Office page: `ctrl.hex` uploads as "CTRL, every type"; it can be chosen in Send an update (ticked stations, or
every station of the type as they are now) or per station (CTRL firmware: Gets); stations list and page show its
state. CTRL's CRC not learned during the slot's hold (a late wake): the check asks the CTRL itself, only on check slots, a CTRL download or right after a CTRL install; a CTRL silent after its install is asked at check slots only. Host test `tests/ota_test.c` section 16 (mutation-checked); local server run: download identical, success,
failure, main first.

**7.03: check-in and update with no SD card.** Before 7.03 a dead card stopped the check (the unit still sent its
records from flash) and the download needed the card, so such units could not be reached. Now:
- The check runs without the card; records waiting are counted from the flash queue. The health report says
  `sd=0`. The restart counts (`rst`, `wdt`) and the time on per scheduled slot (`dur`) are kept in flash too
  (sectors 4-7, since the last report taken), so it reports them without the card; with the card, `dur` is
  from SLOTS.CSV (last 24 h) as before, and the restart counts from flash.
- The check adds `&m=f`. The office then offers the binary image (made from the uploaded .hex), and the unit
  writes it straight into staging (slot B, erased first) with the same 1 KB pieces; each 256-B page is checked
  after it is written. Resume: from the piece holding the first blank page. A page that holds other data, or a
  failed write: slot B erased, started again (once a slot).
- Phase `L` (download to flash). Complete: `fw_update_slot_b_info` must give the image CRC and length offered,
  for this unit's type (else `F`, `e=T`); damaged: fetched again up to 3 times (`e=D`). Then journal PENDING
  and restart; the bootloader checks the whole image CRC before the swap, as for a card update. Trial and the
  8-slot revert run as before.
- The OTA state is kept in flash sector 8 as well as `OTA.DAT` (written only when it changes; 16 records with a
  CRC, newest sequence wins), so a card that dies mid-update carries on from flash. Used only if sector 3 is blank
  (the bootloader uses 1.8 KB of 2-8); otherwise the unit with no card checks in but takes no update.
- Without the card, a missed check is not retried the same day (the retry note `OTA_RETRY` is on the card):
  the next check slot asks. MENU SEND STATUS counts the flash queue (`q=`) as the slot check does.
- CTRL files: from 7.07 with no card too. The .hex text (about 60 KB) goes into slot B as it is (phase `l`), and is checked and sent to the CTRL from there (`FW_FILE_IN_SLOT_B`, fw_update.c). Before 7.07 not without the card. An office server from before 7.03 answers
  `m=f` with the .hex (too big for slot B): not taken, logged.

### 7.7 Health report (v6.9.60, `health.c`; office side in `ota_server/lpc_ota.py`)

The report rides on the OTA check: the same `GET /lpc/check`, with more short fields after the update ones.
No second connection, no second server. A unit without them is unaffected. **Twice a day** (user,
2026-11-17): the check now also runs at 01:00 (`OTA_NIGHT_FIRST_SLOT`) besides 13:00, both plus the
station's offset (station number mod 8 slots; 1922: 01:30 and 13:30), each with the report, so the night
battery is seen. A failed one is tried at the next 3 delivered slots (`OTARETRY.DAT`). With `OTA.NOW` on
the card (bench) the report goes with every check. The twice-daily check goes even with records waiting
(that station is the one to see); only a download waits for them ("download put off"). `rst` and `wdt` count
since the last report the server took (`HEALTH.DAT`, written at a fault boot and after a report); `late` is
slots queued. Volts are handled as hundredths: `atof`/`%f` pulled in 12 KB of C library.

| Field | Meaning | Source on the unit |
|---|---|---|
| `hs` | `OK`, or fault codes joined by `.` (as the ESP32's `health_sts`), e.g. `RTC_FAIL.WDOG` | flags below |
| `bv`, `bmin` | battery now; lowest of the last 24 h (V) | telemetry; `SLOTS.CSV` battery column |
| `sv` | solar (V), TWS | telemetry |
| `sig`, `net`, `op` | signal (dBm), 2 or 4 (G), operator | this slot |
| `ok`, `late`, `miss` | of the last 96 slots: sent in their own slot, sent later from the queue, missed or unit off | last 96 rows of `SLOTS.CSV` |
| `q` | records waiting now | backlog count |
| `dur` | average time on per slot (s) | `SLOTS.CSV` duration column |
| `rst`, `wdt` | restarts and watchdog restarts, 24 h | `SLOTS.CSV` boot column, reset reason |
| `sd` | SD card 1 working, 0 fault | storage |
| `ctrl` | CTRL firmware version | link |
| `clk` | clock corrected by (s) at the last server correction | RTC check |
| `sens` | TWS sensors, e.g. `TH-OK,WS-OK,WD-FAIL` | sensor checks |
| `gps` | `lat,lon` when known | GPS |

Values: up to 40 characters of `0-9 A-Z a-z . , : + -` (the unit turns others into `-`, the server drops
the rest). Path buffer 400 B. The last 9000 B of `SLOTS.CSV` are read in 256 B pieces at report time, so
nothing new is written each slot. Not sent yet: `sv` and `sens` (no reading for them on the 1768 side).
Image +1.9 KB (128.7-129.0 KB of 128 KB slot, 2.1 KB left on BIHAR); main task worst stack 3536 of 4352 B
(the SMS path; unchanged order). Host tests: `tests/health_test.c` (pretend SLOTS.CSV over 9 KB, duplicate
slot rows, unit off, queued, restart counts, location signs, damaged rows) and new cases in `ota_test.c`.

Office (`ota_server/lpc_ota.py`): `HEALTH_FIELDS` names each field, `HEALTH_RULES` sets when it needs a look
(battery under 11.0 V, lowest under 11.0 V (v6.9.61; were 11.8 and 11.5 V), 4+ slots missed, 4+ records waiting, signal -105 dBm or weaker, any
watchdog restart, SD fault, `hs` not OK; plus no check-in for 26 h and a failed update). Stations page: a tab per
type with counts, "Needs attention" across all types, one row per station; a page per station with the latest
report, 60 past reports (kept 400 days) and its events.

v6.9.61 (first night of v6.9.60 on 1922, 17 Nov): two ways a half-day's report was lost, now closed.
- A battery under 11.8 V (`GPS_MIN_BATTERY_V`) skipped the whole check. 1922 dropped 4 of 9 checks at 11.5-11.8 V.
  Now a low battery (under 11.0 V, `OTA_MIN_BATTERY_V`, user's choice) holds back only a download ("download put off: battery low"): the check, the health report
  and an install report still go. On an ordinary slot a download under way still waits for a good battery.
- A check slot whose record was not delivered never ran the check. `ota_slot_not_sent()` (from `run_slot`, on
  BACKLOG or LOST) writes OTARETRY.DAT for today, so the next delivered slot that day asks, with the usual 3 tries.
- Check times moved half an hour earlier (user, 17 Nov): 00:30 and 12:30 plus the station's offset (station
  number mod 8 slots), so 00:30-02:15 and 12:30-14:15. 1922: 01:00 and 13:00.

**v6.9.62 (user, 18 Nov): one report a day, about the last whole MET day.** Only the day check (12:30 +
offset, 1922 13:00) and its retries carry the report; the night check (00:30 + offset) only asks for
firmware (a partial day at night would read worse than it is and can't be compared day to day). The report
covers the MET day 08:45 the day before to 08:30 today, named by its close date (`day`, as the DATA file).
It is counted from the unit's **flash** record and error logs, not the card (1922, 17 Nov 21:00: the card
lost every write of one slot; counted from SLOTS.CSV it would have looked like a missed slot).

| Field | Meaning | Source on the unit |
|---|---|---|
| `day` | close date YYYYMMDD of the day reported | now, or a record of that day before 08:45 |
| `sent` | records of that day delivered (in their own slot or later), of 96 | flash records with a payload, minus those still waiting |
| `bk` | ... of them delivered later than their own slot (backlog, gap/off-filled) | outage/resumed markers in the flash log |
| `bd`, `bn` | average battery 10:00-15:45 and 22:00-03:45 (V); left out with no reading | flash records' battery |
| `bmin` | lowest battery that day (was: last 24 h) | flash records' battery |
| `ne`, `err` | error log entries that day (each error at most once a day), newest one's text (48 chars) | flash error log |
| `ok`, `late`, `miss` | no longer sent (v6.9.60-61 only) | |

Still waiting: the queue sends oldest first, so the waiting records are the newest late ones; the day now
running's late records count first, any more waiting are the reported day's. Off-filled records (signal -110/-112)
carry a copied battery value and are left out of the battery figures. A space is sent as `+` (and a `+` of
its own as `-`). `dur`, `q`, `rst`, `wdt`, `bv`, `sig`, `net`, `op`, `ctrl`, `clk`, `gps` as before.
Image 130.1-130.4 KB of 128 KB slot, **628 B left on BIHAR**: the next feature needs space found first.
Main task worst stack unchanged (824 B spare; the report path is not the deepest). Host test
`tests/health_test.c` rewritten (missing, stopped, off-filled, late and still-waiting records, averages, error
window, night bench report, no clock).

Office page v4 (same change): everything is kept apart by unit type. A type switch at the top of Stations,
Firmware files and History (each type with its station count and how many need a look); Needs attention,
firmware list, uploads (filed under the file's own type, the page then shows that type) and history show one
type. Events carry their type (`events.profile`, filled in for old events from the station or the type/build
named in the text; a password change belongs to every type). Rules added: 4+ of 96 not sent, any error logged,
night battery average under 11.5 V.

Same day, after the user saw it live: (1) `ctrl` was always empty. A timed slot runs inside the main task
before its loop reaches `fw_app_step`, so the CTRL version query never ran (only keypad and restart boots
knew the version). `fw_app_ctrl_poll()` now runs the query each second of the slot's wait for the server's
+62 s (about 16 s, from +7 s). CRC TRG 2198E7EA / BIHAR 4660D911 / TWS F6354295, BIHAR 584 B left.
(2) Office page made shorter: stations list = firmware with CTRL next to it, sent of 96 (by backlog),
battery day / night average, carrier; Needs attention shows under the problems a line "Sent 92/96 (3 by
backlog) · Battery day / night · carrier"; the Health card is one status line (watchdog/fault restarts and
SD fault folded in), the day, sent, not sent, the three battery figures, battery now, errors with the newest,
network, waiting, time on, clock. The 24-hour counts of v6.9.60-61 reports are no longer shown.

---

## 8. Data storage

Every record goes to **flash and SD**. The card is the second copy; with no card everything runs from flash.

SD card files:

| File | Contents |
|---|---|
| `DATA/<station>_<YYYYMMDD>.TXT` | Records for one rain day, named by the date it closes on (`NN,date,time,rf15,cum,signal,battery`) |
| `BACKLOG.DAT` | Records waiting to be sent (each 401 bytes, sent flag) |
| `SLOTS.CSV` | One line per slot: time, slot, result, reason, tries, signal, seconds, battery, boot type, backlog |
| `UPDATE.TXT` | Firmware update outcomes |
| `ERRORS.TXT`, `ERRORS.OLD` | Copy of the flash error log; rolls at 64 KB, so at most 128 KB |
| `REJECTED.TXT` | Records the server refused 3 times; "DELIVERED ON RETRY" / "STILL REFUSED, FINAL" after the 08:45 / 09:30 / 11:30 retries |
| `LOG/<YYMMDD>.TXT`, `HTTPLOG.TXT`, `DEBUG.TXT` | Debug logs (about 1 MB a day). To be switched off in production |
| `LASTSLOT.DAT`, `LASTLOG.DAT`, `FLASHSYN.DAT`, `ERRSYNC.DAT`, `RATMODE.DAT`, `SDCHECK.DAT` | State |
| `fw_bihar.hex`, `fw_ksn_trg.hex`, `fw_ksn_tws.hex`, `ctrl.hex` | Firmware files, never deleted by the unit |

Flash record log: each page holds the SD record and the HTTP payload (up to 167 characters; Bihar's is about 140).
Outage start and end are marked, so after a card failure the unit can work out which records never reached the
server and queue them again. When a card comes back, flash copies across what it missed, up to 96 records a slot.
With no card and no network, the oldest records are overwritten after about 3 days (2.7 to 3.3: each record not sent takes
two pages, the record and its queue mark). With deliveries about 1.5 to 6.5 days are held.

---

## 9. Protection against faults

| Fault | LPC1768 | LPC845 |
|---|---|---|
| Crash (hard fault) | Location saved in RTC registers (task stacks in AHB SRAM accepted since v6.9.11), restart, logged at boot | Restart at once (845-v1.2) |
| Stack overflow | FreeRTOS check on every task switch; task name saved, restart, logged (v6.9.8) | Pattern at the stack's edge checked every 100 ms (845-v1.2) |
| Task stops responding | Main, UI, Modem and (v6.9.63) Keypad check in; a task silent for 360 / 60 / 180 / 30 s is logged, then restart (v6.9.9) | Main loop must feed the watchdog |
| Everything stops | 60 s hardware watchdog, fed only by the disk task | 60 s watchdog once running normally; 5.3 min on a firmware trial. CTRL v1.17: fed only while the 1 ms tick still counts, so a stopped tick (rain debounce, clock read and heartbeat cut all stop with it) restarts the chip |
| LPC1768 hangs with power on | LPC845 cuts all power after 11 min with no heartbeat | |
| Unattended wake never ends (v6.9.63) | The main loop sends the heartbeat whatever it is doing, so the 11-minute cut can't catch it. A slot wake with the LCD off and no key pressed that is still on at `UNATTENDED_MAX_ON_SEC` (780 s, +13:40 after the boundary) logs ERROR and sends `$f7` every 10 s (UI task) | |
| SMS handed to the network, never confirmed (v6.9.63) | Not sent again (v6.9.55 rule). The LCD now says `NOT CONFIRMED` / `MAY HAVE SENT` (GPS SMS: `MAY HAVE SENT`), not a failure: 1922, 18 Nov 12:08, no `+CMGS` in 226 s on 2G, yet the phone had it at 12:09; "failed" invited a second send | |
| Operator asks for power save while busy (v6.9.63) | `sleep_blocker()` names what is busy on the LCD (`STOPPING GPS...`, `SENDING DATA...`, `UPDATE RUNNING` etc.); a GPS search or status SMS is cancelled, and power goes off when it is done. EN during SEND GPS used to do nothing (1922, 18 Nov) | |
| Repeated fault restarts | After 3 in a row, powers off until the next slot (v6.9.9) | |
| Restart loses rain | | Slot tips, day total and its rain day kept in `.noinit` across crash, watchdog and update restarts (845-v1.3). Power loss falls back to `$T` |
| LPC845 silent | No record made (no zeros); slot filled later | |
| `CUM_RF` would drop | Held at the stored total (TRG) | Day total can't carry past 08:45 after a restart |
| Restart mid-slot | Slot runs again without a second stored copy; sent again (the server may see a repeat) | |
| Bad clock | Gives up after 3 min (2 with no network) | Jammed I2C reset, stopped RTC restarted, wake after 15 min with no valid time (845-v1.5). Stuck/halted judged only from good reads (845-v1.6) |
| Modem hung | Between the two power-on tries the 3.8V rail is held off 3 s, so the modem really restarts (v6.9.14; before, it was switched straight back on) | |
| `$f7` lost | Sent again at 10, 20 and 30 s if still powered, unless a slot is due (then restart and run it). The UI task checks in while waiting (v6.9.14) | |
| Bucket rebound | | A rise within 500 ms of a counted tip is the same tip (CTRL v1.18; was counted twice) |
| Clock set by hand (MENU > SET DATE/TIME) | Same rain day as the clock it corrects: rain total kept (`TIME SET`). Another rain day or no valid clock: total from 0 (`TIME SET, RF 0`). 7.02; before, always from 0 | |
| Backlog record the server won't take | Any non-success answer is a strike; set aside after 3 slots, the rest keeps going (7.02; it held the whole backlog for good) | |
| Card read error during the backlog (7.06) | `BACKLOG.DAT` is deleted only after it was read to its end with nothing left to send or retry (`storage_backlog_scan`). Before, a read or open error counted as "nothing waiting" and the file went with its unsent records | |
| Flash queue record sent but not marked (7.06) | Backlog stops for the slot (it was picked and sent again, up to 15 times a slot); a refused one that can't be set aside stays queued | |
| Two tasks using flash at once (7.06) | Error log and record log hold the other tasks off from "prepare" to the flash command (`fw_flash_hold`), as the update code did | |
| SIM full of messages (7.06) | A list over the 2 KB receive buffer (about 12 adverts) is taken up to its last whole message, those deleted, the rest next time. Before, its closing OK never fitted: no SMS command was seen again until the SIM was cleared | |
| Damaged `$G` reply (7.06) | Replies carry no check, so a stored sample is asked for until two in a row are the same (`record_settled`); if only one ever comes it is used, as before | |
| Web page instead of the server's answer (7.06) | An operator or proxy page with "200 OK" is not a delivery unless it contains Success (`reply_is_web_page`; 761 of 761 logged KSNDMC answers do): the record stays queued | KSNDMC only. The Bihar server's answers have not been seen: a page from it still counts as delivered |
| TWS without temperature/humidity (7.06) | Sent with 000.0 for the missing values and "No temp/humidity: sent as 0, check sensor" in the error log (user, 2026-12-16; replaces the v6.9.38 rule that skipped the slot: 001824 sent nothing from 8 to 16 Dec). If the sensor answers again by the time of the send, its live reading is used. Backlog and gap-fill records likewise | On the server 0 °C with 0 % means no sensor |
| Long SMS in UCS2, adverts with a '#' (7.06) | A UCS2 command over 41 characters was cut and could not be read: now decoded as it is stored (`sms_copy_body`). A text with a '#' but no VARSHA and no known command is answered only to office numbers | |
| Start-up code and code size (7.06) | `Reset_Handler` kept two constants at the end of the code block; over 4 KB away the build failed ("offset out of range"). They are now beside the loop (`cr_startup_lpc17.c`) | |
| Damaged `$T` (rain total given back after a CTRL restart) (7.06) | Checked on the LPC1768 (user, 2026-12-16: there, not in the CTRL): the total the CTRL then reports must be what it had plus what was returned (`rain_return_check`). A higher one is thrown away with `$R` and CUM_RF carries on from the last record by the never-dip rule; a lower one is covered by that rule already (`tests/rain_return_test.c`) | CTRL v1.18 unchanged |
| Impossible values | 15-min rain over 100 mm logged as ERROR; value sent as read (v6.9.14). No battery range check: the battery may be 12 V or 3.3-3.7 V under the new power design, so its limits come later as a per-unit setting with the low-voltage cut-off | |
| No SIM / no network | Record saved to backlog; 1 try a slot after about an hour | |
| Stuck job (SMS, GPS, test) | Cancelled at 8 min, restart if that fails | |

**Error log.** Every `ERROR` line also goes to flash (sectors 9-11), with the version and time: at most 8 writes a
boot, repeats counted instead of rewritten, only one entry waiting at a time. The disk task writes it within a second
and copies new entries to `ERRORS.TXT` every 30 s. It survives power loss, firmware updates and ERASE DATA. Before the
restart-loop power-off, the unit waits for each message to be written (v6.9.10).

---

### Low battery (7.07, 2026-12-20)

No voltage is looked at anywhere for sending, SMS, updates over the air or updates from the card (user: "dont have battery check";
`OTA_MIN_BATTERY_V` is gone). What counts is the power really going:

- **Loss:** the CTRL says it started because the supply came back (wake `B`, its reset a power-on or brown-out) and the LPC1768
  started with it, or the LPC1768 alone saw a brown-out. Each writes one page (`TYPE_POWER`, 0) in the flash log. Normal slots
  write nothing extra.
- **From 2 in a row** the slot's record is stored before the modem comes on, so its rain is kept if the power goes again.
- **From 3 in a row** (no completed modem session between): the modem rail is cut at the start, the record is stored and queued
  (`LOW_BATTERY` in SLOTS.CSV), and the modem is tried once an hour, never in a start that is itself a loss.
- **End:** the first modem session that ends with the power still there (`TYPE_POWER`, 1). The stored records follow.
- A key at the unit gives the modem at once. A stopped unit (VARSHA STOP) keeps its hourly question and listening slots.
- **Run on 001961, 2026-12-20** (CTRL v1.19, SD card in): battery connector off and on 3 times before 11:29. Flash log: 3 loss pages;
  11:30 and 11:45 stored with the modem off (`LOW_BATTERY`); 12:00 tried, all three delivered, held page written; 12:15 normal.
  50 records, none missing or twice; office 15 of 15 sent, 0 waiting. Not tried: a weak battery that sags under the modem's load.
- Works with CTRL v1.18 and v1.19. If the supply dips so far that only the LPC1768 loses its power-on state and the CTRL does
  not notice, the loss is not seen; the slot then behaves as before 7.07.

## 10. Test record

All on the bench unit: BIHAR_TRG, station 1923, BSNL SIM, bench power supply (battery readings 13.3-13.4 V; about
0.1 V lower with the LCD on). Unless noted, results were checked on the card and on the server.

### 2026-11-06: LPC845 bootloader and SD update

| Test | Result |
|---|---|
| Hosted: swap/rollback simulation, every power-cut point | Pass: 4,619 (LPC1768) and 4,914 (LPC845) scenarios, no image lost |
| Hosted: LPC845 transfer protocol, 40 updates in a row | Pass |
| LPC845 update from SD to 845-v1.1 | Pass (`845 UPDATE OK`); `$T` restored the total within 2 s |
| Transfers stopping at random points ("845 NO ANSWER") | Found and fixed: the LPC845 UART interrupt wrote while the transmitter was full |
| Rollback from hanging firmware 845-BAD | Pass: hang from 22:40, recovered 22:56:35, rolled back |
| No zero records while the LPC845 is silent | Pass on rerun: 22:45 filled (-112, CUM_RF 2), 23:00 normal. The first run had sent false zeros at 21:45-22:15 (fixed) |
| Overnight run | 40 of 40 slots first try; 96 of 96 records for the rain day; 0 damaged frames |
| 08:45 rain-day change | Pass: total to 0, new day file |

### 2026-11-07: robustness work

| Version | Test | Result |
|---|---|---|
| v6.9.0 | Never-dip: LPC845 total forced to 0 by probe | Pass: `CUM_RF would have dropped to 00.00 mm, keeping 01.00 mm`; server showed 1 |
| 845-v1.0 | Final LPC845 firmware installed by SD | Pass |
| v6.9.1 | Idle off at 90 s | Pass |
| v6.9.1 | Calibration PASS (10 tips) / FAIL (7 tips) at exactly 5:00; power-down at 6:02 | Pass |
| v6.9.1 | Status SMS keeps the LCD on, then off about 90 s after it ends | Pass |
| v6.9.1 | Slot with the LCD on (09:45, 10:15) | Pass, marked OPERATOR |
| v6.9.1 | Calibration tips kept out of the rain total | Pass |
| v6.9.2 | Send at +62 s instead of +67 s (10:45, 11:00, 11:15) | Pass: accepted first try, about 71 s on-time |
| v6.9.2 | No SIM for 3 slots, tips given, SIM back | Pass: 3 records held (-113), all sent with the next slot in 21 s, values exact, no duplicates; no-SIM slot 92 s |
| v6.9.3/4 | LPC1768 power cut 8 s, 66 s into a slot | Before the last-row check: 2 rows on the card. v6.9.4: 1 row, delivered on the rerun |
| v6.9.4 | Card out during a slot | Record kept in flash; card caught up next slot |
| v6.9.6 | Read-only scroll and action menu | Pass (checked by hand) |
| v6.9.8 | Status SMS on the new kernel build | Pass; first SMS took 65 s on 2G |
| 845-v1.2 | Forced crash, stack damage, hang (by probe) | Pass: restart 0.1 s, 0.1 s, 60 s (watchdog) |
| 845-v1.3 | 3 tips, then forced crash and hang | Pass: tips kept through both; 14:45 record 1.5 mm, CUM_RF 7.5 |
| v6.9.9T/U | Forced stack overflow in UI (test build) | Pass: `RESTARTED AFTER STACK OVERFLOW in task UiTa` |
| v6.9.9T/U | UI task stopped | Pass: restart after 62 s, logged |
| v6.9.9T/U | All tasks stopped | Pass: hardware watchdog restart, logged |
| v6.9.9T/U/10T | Third fault restart in a row | Pass: powered off; message in `ERRORS.TXT` from v6.9.10 |
| v6.9.9 | Flash error log copied to `ERRORS.TXT` | Pass, with version and time |
| v6.9.10 | Long run 15:35-17:25 | Pass: 8 of 8 slots first try (71-73 s), no restarts, no new errors; stacks steady (Ui 190, Modem 286, Main 276-286, Disk 346-348 words), heap 4,128 B |
| v6.9.11 | All three configs build; heap at 0x2007C000; main RAM free about 16.8 KB | Pass (map checked) |
| v6.9.11 | Install by SD (MAIN F/W) at 17:25 | Pass: trial, confirmed healthy at +30 s |
| v6.9.11 | First slot 17:30, with 1 tip | Pass: sent first try, 0.5 mm, CUM_RF 9.0 to 9.5; heap 4,128 B; stacks same as v6.9.10; 0 damaged frames. 85 s on-time: slow network (CIPOPEN 6 s, server reply 6 s), not firmware |
| all | Hosted tests rerun before each commit | Pass |

### 2026-11-07 evening to 2026-11-08: second unit, RTC jam, gap fill

Unit 1922 (KSNDMC_TRG, Airtel IoT SIM) unless noted.

| Version | Test | Result |
|---|---|---|
| v6.9.11 | KSNDMC_TRG programmed by MCU-Link (chip erase), station ID 1922 from the build default | Pass: 18:15-19:15 sent to the KSNDMC server |
| 845-v1.3 | Silence after 19:15 | Found: LPC845 I2C0 jam, time read as zeros, no slot wakes (see 7.4). A loose CR2032 was a separate problem |
| v6.9.11 | Clock restored after the silence | 19:30-20:45 filled as -112 with CUM_RF 6.5; 21:00 onward normal; no duplicate 21:30 |
| 845-v1.4 | Update by SD | Pass (`845 UPDATE OK`); kept count lost as `.noinit` moved, `$T` restored CUM_RF 6.5. Led to the fixed address |
| 845-v1.4 | RTC stopped with the halt bit (`rtc_lost845.py halt`) | Showed the real fault: I2C jammed 26 s after the rails came on, 78 restarts did nothing. Led to v1.5 |
| 845-v1.5 | Installed by MCU-Link at 21:28 | Pass: 13 kept tips survived |
| 845-v1.5 | I2C0 forced off 3 times (`rtc_lost845.py jam`) | Pass: 3 of 3 recovered, time never invalid |
| 845-v1.5 | RTC stopped at 00:14 with the halt bit | Pass: restarted at once, wake at 21:33:55, tower time set 21:34:28, no repeat send |
| v6.9.11 + 845-v1.5 | Overnight 21:45-09:00, probe watching the LPC845 | Pass: every slot sent first try (38 of 38 to 07:00); 43 natural jams cleared, clock never invalid, no safety wakes; stacks and heap steady; no new errors; 08:45 day total to 0 |
| v6.9.11 | GPS search at 01:00 and 07:00 | 90 s, no fix (indoors); slot takes 101 s instead of about 8 s |
| v6.9.12 | Gap-fill rule host test (11 cases, month and year ends, two-day gap, no history) | Pass |
| v6.9.11 | 1922: SIM out 07:15-08:45, then no power 08:47-12:44 | 7 slots kept as -113, 15 filled as -112 (same rain day), all delivered by 13:01 with the 12:45 and 13:00 slots. No-SIM slot 29 s. On the weak battery the LPC1768 never started (no boot line) and the probe got no answer; on the supply it started at once |
| v6.9.12 | 1922: operator start at 12:44:47, 13 s before a slot | Ran the 12:45 slot and 15 backlogs, then slept 78 s after the slot: 224 s awake, as designed (the idle count pauses during a slot) |
| v6.9.13 | Slot naming with an invalid LPC845 slot time (host test with the real function) | Pass: `20000101001500` at 21:09:45 named `20261107210000`; empty named from the clock; valid left alone |
| v6.9.13 | All three configs build; hosted update tests | Pass; variables end at 0x10003CCC (+24 B) |
| v6.9.13 | Installed on 1922 by SD; versions screen | Pass: `MAIN  v6.9.13` / `CTRL  845-v1.5` |
| v6.9.14 + 845-v1.6 | Built and host-tested only (not on a unit yet): slot naming from the start-of-slot clock (4 cases incl. a slot run past the next boundary); all three configs build (117,524 / 117,696 / 116,316 B after dropping the battery range check, about 1.5 KB smaller as `send_raw` is no longer copied into every caller); hosted update tests; static stack the same as v6.9.13 | Pass |
| v6.9.14 + 845-v1.6 | Installed on 1922 by SD (2026-11-08 ~16:00): versions screen MAIN v6.9.14, CTRL 845-v1.6 | Pass |
| 845-v1.6 | `rtc_lost845.py jam` on 1922, unit awake: 3 forced I2C0 failures each recovered within 2 s, time never read as zeros, `kicks=0` (no clock restart from failed reads) | Pass |
| 845-v1.6 + v6.9.14 | `rtc_lost845.py safety` on 1922 (first run on a unit): clock set to 2000-01-01 while asleep, safety wake 1 s later (LCD off), clock back to network time 35 s after the wake, unit back asleep; day tips kept | Pass |
| v6.9.14 | 16:15 slot after the tests: on 16:15:00, off 16:16:25; three I2C jams during the modem-on time recovered | Pass |
| v6.9.14 | 1922, 16:04-16:46: update and 845 update OK; log quiet (no CIPCLOSE or SMS-poll lines); safety wake at 16:07 ran the current slot (16:00, named from this clock), found it already stored, sent it again without a second row; day file rows 00-32 with no gap or repeat | Pass |
| v6.9.15 | Built and host-tested only (not on a unit yet): station ID parser on all three payload formats and bad inputs; all three configs build (117,984 / 118,156 / 116,776 B); hosted update tests; heap 20 KB (`.bss_RAM2` 0x5000 in the map); static stack with the real limits: modem 456 B spare (was about -820 B at 512 words), status SMS 744, main 1016 | Pass |
| v6.9.16 | Built and host-tested only (not on a unit yet): learned radio mode (net_policy test: 10 site scenarios, file formats), voice-only registration wait, no-SIM stop; all three configs build (119,952 / 120,124 / 118,748 B of 131,072); hosted update tests; modem stack 400 B spare | Pass |
| v6.9.17 | Built and host-tested only (not on a unit yet): operator-tied learning and the 2G-to-4G rescue (net_policy test: 2G switched off, SIM swap same/other operator, unreadable IMSI, file round trips); all three configs build (120,440 / 120,612 / 119,236 B); hosted update tests; modem stack 368 B spare | Pass |
| v6.9.15 | Staging v6.9.17 on 1922: "UPDATE STOPPED FLASH ERROR" (update task stack across 0x20080000) | **Fail**, fixed in v6.9.18 |
| v6.9.18 | Built and host-tested only: every flash write from a main-RAM buffer (all four at 0x1000xxxx in the map); IAP status logged on a failed staging; all three configs build (120,732 / 120,900 / 119,528 B); hosted update tests | Pass |
| v6.9.18 | 1922: written to slot A by MCU-Link on the LPC1768 (sectors 17-20 only; journal, settings, records untouched), read back identical; 18:30 slot sent | Pass |
| v6.9.18 | 1922: update from v6.9.18 itself (SAME F/W, REDO): PENDING written to journal page 8 (the write that failed on v6.9.15), 12 swap steps, trial boot, CONFIRMED, "UPDATE OK, now running v6.9.18" | Pass |
| v6.9.18 | BIHAR 1923: written to slot A by MCU-Link from v6.9.16 (journal REPORTED, nothing in progress; settings 001923 untouched), read back identical | Pass |
| v6.9.16 | BIHAR 18:15/18:30, first slots on learned mode: in 4G-only mode its modem reported registration by +CGREG (not +CEREG), so the slot was counted as 2G and 4G as missing (`P2 ... M02`); 18:15 also waited 17 s on +CREG (voice only) before 2G | **Fail** (misclassified), fixed in v6.9.19 |
| v6.9.19 | Built and host-tested only: registered mode taken from the mode the modem was held to (4G-only = 4G whichever of CEREG/CGREG/CREG answers); all three configs build (120,892 / 121,060 / 119,688 B); hosted tests | Pass |
| v6.9.18 | 1922 19:00 slot: 4G in 1 s, data refused once ("no network service"), radio restart and re-attach, sent at +89 s (about 20 s lost to the network); then the scheduled GPS search ran 90 s with no fix: slot 3 min | Network and GPS, not the radio mode logic |
| v6.9.20 | Built and host-tested only (not on a unit yet): automatic GPS off; data recovery stays on the SIM's operator (fresh attach on the same APN, then only that operator's APNs; the full list only for an unknown SIM: worst case under a minute instead of 3); 4G "registration denied" (+CEREG: 0,3) switches to 2G at once; sleep waits for a new firmware's confirmation (at most 2 min); all three configs build (121,400 / 121,568 / 120,204 B); hosted tests | Pass |
| v6.9.19 | BIHAR: installed from SD by v6.9.18 (18:51), so its update path works; 18:45-19:15 registered on LTE in about 1 s, `RATMODE.DAT` back to `P4 ... R01` | Pass |
| v6.9.20 | Installed from SD on both units (1922 from v6.9.18, BIHAR from v6.9.19), "UPDATE OK, now running v6.9.20" reported by the user | Pass |
| v6.9.21 | Built and host-tested only: application compiled with `-ffunction-sections -fdata-sections` (the link already had `--gc-sections`), so unused functions are dropped (USB-stick host, `f_mkfs`, `f_printf`, NXP driver helpers): 121,400 to 108,596 B (BIHAR), about 22 KB free of 128 KB; vector table identical, stack figures identical; hosted tests | Pass |
| v6.9.21 on units (2026-11-08) | 1922: SD install 19:36, then SAME F/W REDO 20:41 (staged in 8 s, confirmed at 30 s). BIHAR: SD install 20:48 (staged in 11 s). Slots on both 6-8 s, stacks and heap (6,944 B) as on v6.9.20, no new errors. **SIM swap BSNL to Airtel on both:** operator change logged (40471 to 40445), learning reset, `airteliot.com` chosen, one 16 s search allowance then 6 s; first Airtel slot on BIHAR had two harmless `CGACT` "unknown" replies (the modem attached on power-on with the old `bsnlnet` context, which Airtel accepted). **Card out on 1922 20:42-22:28:** every slot sent; the seven records written to the card from flash at 22:31 in order, no gaps or doubles; the swap made while the card was out was logged at the first slot with the card back | Pass |
| Overnight 2026-11-08/09, both units back on BSNL SIMs | 1922 (its own SIM 404719180719647): all 33 slots 23:30-07:30 sent in 6 s, no "no network service" at all, so the evening refusals were the network, not the SIM. BIHAR (its own SIM 404719200808782): all slots sent, 7-9 s, except 23:45 (72 s: first slot after the swap, data up on the old `airteliot.com`, `NETOPEN` failed twice, sent by modem HTTP) and 07:00 (37 s: `CIPOPEN` by name got no answer in 20 s, the retry by IP got `+CIPOPEN: 0,4 ERROR` at once as socket 0 was still opening, sent by modem HTTP). Swap back logged on both (40445 to 40471) | Pass; two fixes in v6.9.22 |
| v6.9.22 | Built and host-tested only: after activating data, `AT+CGCONTRDP` is read and if the connection is on another of this firmware's APNs (left from another SIM), a fresh attach on the SIM's own APN before sending; an APN in the carrier's own words counts as fine (parser host-tested on the logged replies, suffix `.mncNNN.mccNNN.gprs`, quotes, case, bad replies). A `CIPOPEN` with no answer at all now closes the network (`AT+NETCLOSE`) so the next try starts clean. All three configs build (108,852 / 108,828 / 107,728 B); hosted update tests; static stack unchanged (modem 368 B spare) | Pass |
| v6.9.22 on units (2026-11-09) | SD install on both (BIHAR 07:41, 1922 the same morning). BIHAR SIM swaps: to Airtel at 08:00 (data already on `airteliot.com`, no re-attach needed, 10 s); back to BSNL at 08:15: data came up on `airteliot.com` again, the check saw it, re-attached on `bsnlnet` and sent in **21 s** (the same case took 72 s on v6.9.21). Stacks and heap unchanged | Pass |
| 845-v1.7 | BIHAR from 09:20 and 1922 from 10:34, 2026-11-09: wake at hh:mm:30, registered at the first check at +62 s, awake about 40 s a slot (was 68-81 s). BIHAR: 6 of 6 slots with a SIM sent first time on BSNL. 1922: BSNL refused data ("no network service") in 3 of 4 slots (10:45, 11:15, 11:30), against 1 of about 40 on the old wake that morning and 8 on the afternoon of 11-08; same network as BIHAR, so watched overnight before commit | Pass so far; overnight pending |
| v6.9.22T test build, 1922 | Settings cut: KEY TEST LEFT erases the settings sector and cuts power before rewriting it. Woke as 1922, ERROR "Settings sector was blank ... station ID 001922 taken from the newest record", sector rewritten, 11:15 sent as 001922. The ID is now stored padded (001922), same as the payload | Pass |
| v6.9.22T test build, 1922 | Forced crash: KEY TEST ENTER jumps to 0xF0000000. Restarted in 4 s; ERRORS.TXT "RESTARTED AFTER CRASH: pc=0xF0000000 lr=0x0002372D cfsr=0x00000001" (lr in ui_display_task_step); next slot normal. The line had run time (T+0.2 s), not the date: fixed in v6.9.23 | Pass |
| v6.9.22, BIHAR | SIM removed 10:20-11:20: each slot stopped 2 s after "SIM not inserted" (5 s awake), record kept; 11:30 sent its own record and the 4 late ones (24 s) | Pass |
| v6.9.22U test build, 1922 | Catch-up cut: TESTCUT.TXT cuts power after the 2nd record is copied from flash to the card and before FLASHSYN.DAT notes it. Next slot repeated only the newest row, which the day file recognised: no duplicate rows | Pass |
| v6.9.22U, 1922 | Cut during the send (`bench/cut845.py`, 12:30 slot): the record was stored in flash but never queued, so it was lost (server had no 12:30). Queuing happens only when a send fails, and the cut came before that | **Fail, fixed in v6.9.23** |
| v6.9.23, 1922 | Same cut at 13:45: at the next boot `queue_unfinished_slot` finds the newest record newer than LASTSLOT.DAT and already on the card, queues it ("stored but did not finish (power lost?)"), sent at 14:00. Server has 13:45 once | Pass |
| v6.9.24, 1922 | LCD flash at a slot wake: the LPC1768 drove the LCD pins (backlight included) at start-up before knowing the boot type. Pins now held low until the status frame says operator boot (or the 3 s fallback). 14:00 slot: LCD stayed dark | Pass |
| v6.9.24, 1922 | 12 V off 10 s at 14:11 (whole unit): operator boot 14:12:02, clock right, LPC845 rain count restored from the 14:00 record (rainday 1.00 kept), sleep at 14:13:32; 14:15-15:15 sent once each, no false gap rows | Pass |
| v6.9.24, 1922 | Card filled to 0 bytes (`bench/fill_card.sh`): 15:45 failed to write the card and kept the record in flash, sent it; 16:00 copied 15:30 and 15:45 to the card. No 15:45 debug lines reached the card at all, so the card was probably not readable at 15:45 rather than full: every file has up to a cluster of slack, enough for a day row and a slot's log. Records and sends proven; the full-card write path itself not exercised. v6.9.25: a short write is cut back off the day file (no half row for the catch-up to append after), and the error says "SD card full" | Partly: recovery Pass |
| v6.9.24, 1922 | 5 tries on CGACT "no network service" (added in v6.9.24): at 14:00 all 5 failed in 13 s and the radio restart cleared it as before. Back to 2 tries in v6.9.25 | Reverted |
| CTRL v1.8, 1922 | Slot closed once (`bench/repeat_close.py`): at 17:15:40 the probe set `last_rec_min` back to 14, as a clock set back across 17:15 does. repeat_closes 0 to 1, rain_day_tips 2 kept, late_wakes 1 kept, no wake pending. Before v1.8 the slot closed again and its stored count was overwritten with the tips since the first close | Pass |
| v6.9.26 + CTRL v1.8 | Names: the control board version is plain v1.8 and the LCD says CTRL, never 845; its SD file is `ctrl.hex` (was `sensor.hex`). Backlog: one more try 3 s after a send that failed before reaching the server (not after a refusal, an unanswered send, a lost network or the slot time) | Installed on 1922 17:03; overnight pending |
| v6.9.26, 1922 to KSNDMC_TWS | First real type change since the DATA clean-up was added. Crash loop: `storage_erase_station_data` passed f_readdir a FILINFO with `lfname` left as stack garbage (`_USE_LFN` 1), FatFs wrote the long name there; pc=0x28DE0 in get_fileinfo, cfsr 0x400, every boot until the erase finished, so 3 faults then off. Recovered by removing DATA from the card. Then the 17:30 slot wake ran its slot at +1 s and slept before `fw_app_step` reached the type check: 120 old TRG records copied to the card as 001002 files (card only; queue was empty, so nothing old was sent). **Fail, both fixed in v6.9.27:** FILINFO zeroed; the check runs in `fw_app_init` before any slot (firmware on trial still waits for its confirmation). 17:30 TWS record delivered, 200 OK | Fail, fixed |
| CTRL v1.9 + v6.9.28, 1922 (TWS 1002) | Sensors fitted 17:50: T/H read 0 (no I2C answer at 0x40), WD 6-24 deg, WS max about 0.7 m/s, battery 0.23 V from 17:45 (11.87 V at 17:30, same firmware): battery sense lost with the new TWS cable. Compared with TWS845 (LPC845) and TWS5_1_0_5 (LPC1768): CTRL v1.9 reads the device ID (0x10 HDC1080, else HDC2022/2080) and uses each one's sequence, unsigned bytes, a real conversion wait (the old empty loops were removed by -Os), HDC1080 -902 as TWS845. v6.9.28 wind scaling as TWS5: speed = pulses per second / 4, direction = ADC x 360 / 4095 (was the ESP32's 0.45 m/2 pulses, ADC 140-3950). TWS5's two-point calibration defaults (+2.8 C, humidity x0.75 +10.45) not taken | Built; cable to check |
| CTRL v1.9 by MCU-Link, 1922 18:05 | HDC1080 found (ID 0x10): 24.8-25.2 C, 58-72 %. P0_18 (wind direction) ADC 18-56 and P0_17 (battery sense, next pin) 0-4 with the new TWS cable: both inputs unconnected; same code as TWS845, so the cable. v6.9.28 also logs ERROR at each slot for a battery below 2 V (sense line) and, on TWS, temperature and humidity both 0 (no sensor answer), and lets an update through on a battery below 2 V (it blocked CTRL v1.9: "BATTERY LOW NOT UPDATING"). 1922 back to KSNDMC_TRG (station 1922) until a new cable; TWS resumes then | Cable fault; T/H Pass |
| CTRL v1.10, built 2026-11-09 evening | Pre-night review: v1.9's T/H read busy-waits about 0.1 s every 10 s even with no sensor (every TRG unit: 959 failed reads on 1922 by 19:47). The receive buffer holds one command, so a second one inside that time is dropped, e.g. the $f7 sent 100 ms after $f4 at sleep (the LPC1768 resends it after 10 s, so only power is lost). v1.10 stops when the sensor doesn't answer its ID request, and drops the 35 ms wait after the read (removed by -Os before v1.9). 20,184 B of 24 KB | Built |
| v6.9.28 + CTRL v1.10, 1922 overnight 2026-11-09/10 | CTRL v1.9 to v1.10 by SD 20:25 (rain total kept: 4 tips). SIM taken out 20:30-22:00 (user test): 7 slots "No SIM inserted", stored and queued, each asleep by +36 s; SIM back for 22:15: all 7 sent in that slot. 44 of 44 slots accounted for to 07:15; BSNL refusal only at 22:16 (cleared in the slot), 22:30-07:15 all first try in 5-7 s; no crash, no damaged frames, no $f7 resend | Pass |
| v6.9.28 + CTRL v1.10, BIHAR 1923 overnight 2026-11-09/10 | CTRL v1.7 to v1.10 by SD 20:33. Same SIM-out test (20:30-22:00): 7 queued, all sent at 22:15; 44 of 44 slots; no BSNL refusal at all (1922: one), no crash, no damaged frames. BIHAR's card (not 1922's) loses the last 20-150 bytes of the log at the end of some slots (NULs from a sector start: 23 on the 8th, 6 on the 9th): the write is made and the card reports ready (CTRL_SYNC waits), then the power goes. Records are written earlier and complete | Pass; log loss to v6.9.29 |
| v6.9.29, built 2026-11-10 | 1 s pause (`SD_SETTLE_BEFORE_POWER_OFF_MS`) after the last log write before $f7, and before each $f7 resend. bench/host_tests.sh: KSNDMC update tests take KSN_TRG_HEX / KSN_TWS_HEX (were stale paths). All three configs built, host and update tests pass | Built; to check on BIHAR (no NUL gaps for a day) |
| v6.9.32, built 2026-11-12 | Bihar station ID is 8 digits (`STATION_ID_DIGITS` 8 for BIHAR_TRG, 6 for KSNDMC): payload `StnNo`, `DATA/<ID>_<date>.TXT` and LCD padded to 8 (stored `001923` sends as `00001923`); SET STATION ID edits all 8 digits. Sector 1 and the record-log fallback take 4-8 digits (bytes 0-11 hold the ID). Landing page simplified (see 7.3). All three configs build, host and update tests pass; host check of ID padding, payloads and landing lines for all three types | Built; not on a unit yet |
| v6.9.33, built 2026-11-12 | CTRL bootloader by the LPC845 ROM loader from CTRL F/W when the CTRL chip has none (section 7.5): ctrl_isp.c (boot-time, bare-metal) + ctrl_isp_core.c (sector plan), stub/rescue from TEST_JIG/migrate. Host test ctrl_isp_test.c ALL PASS (power cut at each of 219 operations, random failures, changed file; mutation-checked), found and fixed: a sector 0 that fails 6 writes is left erased, not half-written. All three configs build (largest 119.5 KB), host + update tests pass, static stacks unchanged | Built; bench test on 1922 next (erase CTRL by MCU-Link, then CTRL F/W with JP1+JP2) |
| v6.9.34, built 2026-11-12 | `PRODUCTION_BUILD` 1 in user_config.h (build.sh reads it): KEY TEST hidden, TEST SEND refused, debug log only with DEBUGLOG.ON, no -DDEBUG (NXP CHECK_PARAM would stop the unit in check_failed() until the watchdog); 0 = bench build with all three on. Bihar day file: the first record after the update renames DATA/<6-digit ID>_<date>.TXT to the 8-digit name, so one MET day (08:45 to 08:30, named by its closing date) stays one file. Status SMS keeps all digits after the leading zeros (user confirmed). MENU > SET DATE/TIME: DD-MM-YYYY HH:MM digit editor (prefilled from the clock), checked by intermcu_ts14_believable (2024-2079, real day of the month, 00:00-23:59), refused while a slot runs or is due; asks RAIN DAY CHANGES (LPC845 starts a new rain-day total at its next sample) or TIME GOES BACK (earlier slots recorded and sent again) before setting; sets the LPC845 RTC as the server sync does ($S), logs old -> new to the debug log and UPDATE.TXT; the server still corrects it on the next delivery past 90 s. SMS #TIME= now checked the same way (was sent to the LPC845 unchecked) and replies RTC NOT SET if bad. Field switches: `ENABLE_KEY_TEST` 0 (MENU > KEY TEST hidden; on automatically in TEST_FAULTS builds). `SD_DEBUG_LOG_DEFAULT` 0: debug log (LOG/, HTTPLOG.TXT) off unless the card holds `DEBUGLOG.ON` at its root, read at every boot; boot lines are held in the ring until then and dropped if off. Errors still go to the flash error log and ERRORS.TXT; SLOTS.CSV, DATA/, UPDATE.TXT always written; PWROFF.DAT stays on (review: with the log off, the card's last write before $f7 would otherwise be LASTSLOT.DAT/FLASHSYN.DAT/LASTLOG.DAT/SLOTS.CSV, which BIHAR's card can lose). New host test tests/station_id_test.c for all three types. All three configs build, host tests pass, static stacks within 8 B of v6.9.33 | Built; bench cards need DEBUGLOG.ON to keep logging |
| v6.9.35, built 2026-11-12 | From the v6.9.34 bench run. (1) SET DATE/TIME asks nothing more (user: no RAIN DAY prompt): setting the time by hand starts afresh, clock_set_by_hand() in main.c: $S then $R (LPC845 rain-day total 0), settings-sector mark rain_reset_seq = newest flash-log seq (records up to it no longer feed CUM_RF: never-dip floor, restore after an LPC845 restart, gap fill), scheduler and LASTSLOT.DAT set to the new time's slot (no instant slot, no gap fill across the jump); Erase Data clears the mark. UPDATE.TXT and LCD say TIME SET, RF 0. (2) Seconds went 00, 01, 00 after a set: the LPC1768 both ticked its copy of the time and took each frame's; now it adds a second only in a second with no frame, and skips the next two frames' times after any clock set. Event simulation: steps back 4039 in 5.5 h with late frames before, 0 after. (3) Bench 14:54: MAIN F/W from v6.9.34 stopped with SD READ ERROR (card and files checked fine on the Mac): fw_file_* read through s_backlog_file, which a slot running meanwhile (the instant slot after a time set) reopened; firmware reads now have their own FIL (s_fw_file, +~550 B RAM). (4) station_nvram_params_t was 257 bytes (reserved 174), now exactly 256 with a static assert. All three configs build, host tests pass, stacks unchanged | Built; on the conversion card |
| CTRL v1.11, built 2026-11-12 | Software clock fallback. Bench: an old CTRL board put on by the ROM loader route kept its time frozen at every set (RTC not running), so no slot boundary would ever come. Now: RTC silent for 3 s (RTC_FAULT_NO_ANSWER) or its seconds still after two restarts (RTC_FAULT_STUCK) -> Present_Date_Time moved on from the 1 s SysTick count (soft_clock_100ms, clock_add_second with Next_Date carries); Get_Time stops copying the RTC; $S still sets the time; RTC restarts limited to once a minute; RTC taken back, with the software time written into it, after 10 second-changes in a row; safety-net wake only with no valid time at all. Clock state in bits 8-9 of the reset-status field (0 RTC, 1 silent, 2 stuck): the frame keeps exactly 27 commas. (First build added a 28th field: every LPC1768 firmware's frame_checksum_ok drops a frame with any other comma count, so on the bench all readings went to 0, the CTRL version stayed blank and the new main firmware couldn't confirm itself; bench/frame_compat_test.py now builds a frame from the real CTRL sprintf and checks it with the real LPC1768 check, and fails on that build.) Software time kept across CTRL restarts that keep RAM (update, watchdog) in .noinit with a check value, not across POR, BOD or reset pin; restored with its fault state. FRO-based (about +-1%): up to about 9 s per slot, corrected by the server past 90 s. Host simulation of the real functions: healthy, halted at power-on, frozen (fault at 6 s, clock within 1 s over 30 min, 1 restart/min), silent, frozen-then-healthy and silent-then-answers all as designed; leap-day/month/year carries. Code 20.5 KB of 24 KB (+444 B), RAM +28 B, CTRL bootloader binary unchanged. Host tests pass | Built; bench test on the old CTRL board next |
| v6.9.36 + MIG-1.6, built 2026-11-12 | Main chip for CTRL v1.11: clock state from bits 8-9 of frame field 24 (reset status), reset bits kept as the low byte; DATE/TIME screen shows `HH:MM:SS RTC BAD` while the CTRL keeps the time itself; once per boot in a slot an ERROR line (same text, so the error log counts repeats). Review fix: clock_set_by_hand changed the clock and the scheduler's last slot in separate steps, so the main loop could pair the new time with the old last slot (a slot at once) or the reverse; now both change under s_sched_lock, which the main loop also holds while it reads the clock and decides (released before run_slot and before sleeping). LOCATION screen: a GPS result shows for 3 s, then LAT/LON again (user). MIG-1.6 = MIG-1.5 with CTRL v1.11 built in. All three configs build (largest 121.6 KB), host and update tests pass, stacks unchanged (main 920 B spare) | Built; card not yet updated |
| v6.9.37, built 2026-11-12 | TESTING build: `TESTING_DEBUG_LOG 1` in user_config.h turns the SD debug log on by default with PRODUCTION_BUILD 1 (KEY TEST hidden, no -DDEBUG), so every test unit logs to its own card; build.sh says TESTING build. Set it to 0 for the production release (user: log on until testing is signed off). SEND GPS SMS (from the ESP32's SEND GPS and the old 1768 GET_GPS): MENU > SEND GPS SMS runs the GPS UPDATE job, then sends `<NETWORK>,<TRG|TWS>,STAT_AD-F,<ID without leading zeros>,<YYYY-MM-DDTHH:MM>,SIM_1,<CSQ_DBM>,<LAT>,<LON>,0.0` to STATUS_SMS_DEST_NUMBER with the fresh fix or the saved position (0.000000 if none, as the ESP32); an incoming SMS with #GPS or GET_GPS gets the same with STAT_AD-C and the saved position, to the sender. sim7600_build_gps_sms() only builds (static buffers); callers send with sim7600_send_sms() at their own level, so the modem task keeps its 360 B spare. All three configs build, host tests pass | Built; not on a unit yet |
| v6.9.38-v6.9.40 + CTRL v1.12/v1.13 + MIG-1.7/1.8, 2026-11-13 | v6.9.38 (released, tag v6.9.38): TWS slot with temp or humidity 0 never stored or sent; a re-run slot resends its stored copy; error log once a day per message; software-clock units corrected at 15 s. CTRL v1.12: no time after a cold start until the RTC is seen ticking (dead RTC's frozen time withheld). v6.9.39 + CTRL v1.13: CTRL reads T/H at start; TWS slot uses CTRL live readings after a CTRL restart; GPS time when no clock and no network; daily error match fixed for lines cut at 96 chars. v6.9.40: solar voltage off; one SEND GPS SMS item (saved position, UP for a new search); SET DATE/TIME before SET STATION ID | v6.9.38 on 001903: power-switch test passed (stuck RTC time withheld, network time at +15 s, 10:45 slot real values) |
| v6.9.12 + 845-v1.5 | BIHAR 1923 off 19:00 to 09:00, both installed by SD at power-up | Pass: 19:15-08:30 sent as -110 with CUM 10, 08:45 as -112 with CUM 0, live from 09:00, backlog done in 4 slots (15 a slot); 845 UPDATE OK |

### Not tested yet

- Bad-clock wait (v6.9.4 change)
- GPS job stack margin, and GPS fix at all (no fix seen, even with the antenna)
- Damaged-frame count comparison (no damaged frames occurred)
- KSNDMC_TWS: records and server proven (1002, 17:30 and 17:45, 2026-11-09), HDC1080 proven; wind direction, wind speed against a reference, and battery on the TWS cable wait for a new cable
- `rtc_lost845.py safety` (safety wake alone) on a unit
- v6.9.13 slot naming on a unit (needs the LPC845 clock lost at a slot)
- Real battery drain; long outages
- A card that stays full for many slots (the full-card write path, v6.9.25)
- Power cut at the firmware swap on a unit (the LPC845 cannot time it; covered by host tests)

---

## 11. Known issues and open items

| Item | Status |
|---|---|
| GPS never gets a fix | Deferred (user, 2026-11-08). Every search is a cold start of 90 s. **Automatic searches off from v6.9.20** (`GPS_AUTO_SEARCH 0`): they added about 93 s to the 01:00/07:00/13:00/19:00 slots (19:00 on 1922 took 3 min). The GPS menu still searches |
| Blank LCD seen once | Closed: the 12 V battery was not connected (user, 2026-11-08) |
| BSNL 4G at 1922 since 17:45, 2026-11-08 | Registration denied once (+CEREG: 0,3), then 4G registers but refuses data ("no network service") until a radio restart; recovered each time in about 20 s. Network side. v6.9.20: denial goes straight to 2G; recovery re-attaches on bsnlnet instead of trying Airtel/Jio APNs. Both units moved to Airtel SIMs on 2026-11-08 evening: no refusals since. Whether it follows 1922's BSNL SIM is untested |
| Sleep during a new firmware's first 30 s | An unconfirmed trial boot counts against it (3 and the old firmware returns). v6.9.20 holds sleep until confirmed, at most 2 min (1922 18:50: power save pressed in the same second as the confirmation) |
| `CIPOPEN` timeouts | Seen once (BIHAR 07:00, 2026-11-09): no answer in 20 s, and the retry failed at once because socket 0 was still opening. v6.9.22 closes the network after an unanswered open so the retry by IP gets a clean start. Watch |
| First slot after a SIM swap | The modem attaches on power-on with the APN it last stored, before the firmware sets the new one. Airtel accepted `bsnlnet` and sent; BSNL gave an address on `airteliot.com` but `NETOPEN` failed (BIHAR 23:45, 72 s). v6.9.22 checks the APN in use and attaches again on the SIM's own APN first (about 10-20 s, once per swap) |
| Status SMS marked "Flag Invalid" by the server | Ignored (user, 2026-11-08) |
| RAM | Fixed in v6.9.11: heap in AHB SRAM, about 16.8 KB main RAM free (was 764 B). Confirm on the long run |
| SMS on 2G can take over a minute | Watch (power) |
| Bihar SMS number | Closed: 9980945474 stays as the production number (user, 2026-11-09) |
| Low battery | Closed in 7.07 (user, 2026-12-20): see "Low battery" in section 9. Simulated (`power_loss_test`) and run on 001961 on 2026-12-20; a really weak battery not yet |
| Log noise | Fixed in v6.9.14: the SMS poll and socket closes are no longer logged unless a message arrives |
| Modem task stack | **Fixed in v6.9.15.** v6.9.10 cut it from 768 to 512 words, but `bench/stack_callgraph.py` kept the old limits, so the "200 B spare" reported since was against 768 words: at 512 the worst path (an SMS command reply that fails, restarts a silent modem and syncs the clock) was about 820 B short. 74 words free was measured on 1922 in the safety-wake slot (2026-11-08 16:07). Now 832 words (456 B spare in the worst case), heap 20 KB; the script's limits match the firmware |
| LPC845 clock set back across a boundary | A server correction of 90 s or more across xx:00/15/30/45 runs that boundary twice: the stored 15-min sample keeps only the second part (CUM_RF stays right). Rare; not fixed |
| LPC845 I2C0 jams while the modem is on | Recovered by 845-v1.5. Hardware cause (noise or supply dip on the RTC bus) worth a look on the next board |
| RTC coin cell | Can't be measured on this board; firmware can only detect a stop. ADC link proposed for the next board |
| Old 4G registration taken in 2G-only mode | Fixed in v6.9.63 (1922, 18 Nov 11:31): "straight to 2G" set CNMP=13, then the LTE `+CEREG: 0,1` the modem booted with was taken as LTE at once; data took 17 s while the radio changed and the plan learned 4G works. In 2G-only mode CEREG is now ignored and CGREG counts only once COPS shows the modem off LTE |
| First `AT+CGACT` wait | v6.9.63: 12 s (was 25 s). 1922, 18 Nov 09:16 on 2G: no answer in 25 s, the retry OK in under 1 s. The second try keeps 25 s. Check on the next card: how often a first try took over 12 s and still succeeded |
| Flash, 7.06 | BIHAR 130,520 of 131,072 bytes (552 spare), KSNDMC_TRG 130,228, KSNDMC_TWS 129,396. Least task stack spare: Modem 440 B (static count) |
| Room made for 7.07 (19 Dec 2026; no feature changed) | Bihar 125,140 of 131,072 bytes (5,932 free; was about 550), KSNDMC_TRG 124,844, KSNDMC_TWS 123,964. (1) Fixed log lines packed by the build (`scripts/pack_log.py`), unpacked in `format_log_line`: the log reads the same. (2) `text_scan.c` in place of the C library's sscanf. (3) Kernel functions nothing calls are left out. Main RAM free for the interrupt stack: about 6 KB (it had fallen to about 2 KB): the debug ring and the two SMS lists are in AHB SRAM after the heap (0x20081000-0x20081EFF), which start-up does not clear. The heap stays at 0x2007C000. Least task stack spare: Modem 424 B (static count). Host-tested; not run on a unit |
| 7.07 fixes (19 Dec 2026; as the ESP32 units) | (1) A message's text could hold a whole SMS list line with an office number in it and run as a command from that number: each message is now read by itself (AT+CMGR), sender and text from that answer (`read_inbox`). (2) A wrong office address (SET_OTA_SERVER) cut the unit off: after 4 tries without an answer (12 if it had worked) the built-in office is asked too, and an address that never answered is dropped once the built-in one answers (`office_srv.h`; counts kept in OTASRV.DAT). (3) New firmware on trial: slots where the modem answered but found no network no longer count towards the 8 without a delivery; 80 slots (20 h) in all; none counted while sending is stopped. Sizes: Bihar 125,896 (5,176 free), KSNDMC_TRG 125,600, KSNDMC_TWS 124,740. Host-tested (sms_list_test, ota_test); not run on a unit |
| 7.07 hourly values (19 Dec 2026, user; as the ESP32 units) | Once an hour, after the slot's record (slot by station number), `GET /lpc/cmd?...&u=<battery>,<MET day>,<slots sent>,<waiting>`, signed (HMAC-SHA256, `office_sign.c`); `ota_hourly_step` (ota.c), `health_hourly` (health.c: from the flash record log). One connection try; after 4 in a row with no answer none until a check or SEND STATUS gets through (OTAHOUR.DAT). The office page needed no change and gives an LPC no commands. The key comes from the AIO9 project's secrets.h, only in a build with OFFICE_SECRETS set (make_release.sh does): the images in Debug/ are in git and must not hold it; a build without it sends no hourly values. Sizes with it: Bihar 127,932 (3,140 free), KSNDMC_TRG 127,636, KSNDMC_TWS 126,764; main RAM free about 5.3 KB. Host-tested, the question also against the real office page (bench/hourly_test.sh); not run on a unit |
| 7.07 full audit + CTRL v1.19, 2026-12-19 | Every LPC1768 and LPC845 source read. Fixed: a backlog record that is never answered no longer stops the backlog (the next is tried; set aside after 8 slots); ADD_NUM/DEL_NUM take one 10-digit number only; an SMS that cannot be deleted is not run; NOT ALLOWED answered once an hour per number; SET_TIME age checked by the unit's clock when there is no network time; clock put back over slots already recorded: no second record (`flash_log_has_slot`, its rain is in the next new slot's day total); modem HTTP route: an answer that cannot be read is not taken as delivered; an SD card holding its data line low cost up to 75 s at every file operation (watchdog restarts): 2 s, then 10 min without it; two tasks saving settings at once lost one change; station ID of all zeros refused; unused ispuart.c removed. CTRL v1.19: the solar charger's line wrote past its 32-byte buffer (limit was 120). Compiler check: v1.18 rebuilt is byte for byte the released ctrl.hex. 29 test sets pass (new: `tests/slot_again_test.c`, `LPC845/tests/solar_rx_test.c`), three types build with the office key (Bihar 2,420 B free, KSNDMC_TRG 2,720, KSNDMC_TWS 3,580), least stack spare 352 B (Modem). Not run on a unit |
| 7.07 more room, 2026-12-19 | No feature changed. `scripts/pack_log.py` now also packs the texts with values (log lines, SMS answers, the screen) and those chosen with ?:; unpacked just before use (`snprintf_packed`, storage_log.c). What goes to the servers, the modem and the CTRL stays plain. Flash free, with the office key: Bihar 5,064 B (was 2,420), KSNDMC_TRG 5,348 (2,720), KSNDMC_TWS 6,128 (3,580); 148 B more RAM used, 5.1 KB of main RAM free; least stack spare 344 B (Modem). Every build now checks each format against its values (`-Werror=format`). 29 test sets pass (`log_pack_test`: all 450 texts come back exactly). Compiler settings tried (one LTO part, -Oz, merged constants, no jump tables, ipa-pta): all bigger, left as they were. Not run on a unit |
| 7.07 office commands, 2026-12-19 (user) | As the AIO9 ESP32 units: the answer to the hourly question may be a command (`ota_hourly_step`, ota.c; the changes themselves are the SMS ones, `change_run`, sim7600_driver.c). Up to 4 a slot; the next 4 slots after a command or a SEND STATUS ask too. STATUS, GPS (the saved one), CONFIG, UPDATE, and signed: STOP, RESUME, SET_TIME, SET_STN_ID, SET_SERVER_2, SET_SERVER_MODE, GET/ADD/DEL_NUM, SET_OTA_SERVER, ERASE_DATA. Not: SET_SERVER_1, RESEND, RESTART, SIM_NUMBER. A command runs only if signed for this station and this question, and is noted in `OFFCMD.DAT` before it runs: given again it is answered, not run again (ERASE_DATA is noted in the settings sector too, `flash_nvram_note_erase`, so it runs once only with no card as well; the others can run twice without harm). A stopped unit puts its modem on once an hour for the question, and a unit whose record was not delivered asks too: a STOP or a wrong server 2 can be undone from the office. Flash free with the key: Bihar 2,856 B, KSNDMC_TRG 3,136, KSNDMC_TWS 3,920; main RAM 3.4 KB; least stack spare 392 B (Modem). Tests: `ota_test`, `office_cmd_test.py` (the unit's code on the real office page, 47 checks, with lost answers, altered and recorded commands, no card, and a change of key). Not run on a unit |
| 7.07 2G/4G choice with no card, 2026-12-19 | Seen on 001961 (7.06, card failed, Airtel IoT SIM): the live send failed in every second slot (:00, :30), each time registered on 4G (COPS act 9, CSQ 31) and then `no network service`, 4 min awake; delivered from flash a slot later. The choice is learned in `RATMODE.DAT` on the card, so with no card every slot tried 4G first. Now one byte of the remote settings page (`use_2g`) keeps "4G registers but can't send here" while there is no card: 2G first, a full 4G check twice a day, every 4th slot in an outage (`net_policy_no_file`). Written only when it changes. Host-tested (`net_policy_test.c`); not yet run on a unit |
| 7.07 fixes from the first office tests on 001961, 2026-12-19 | SEND STATUS and the hourly question did not get through: at 15:10 (4G) the request reached nginx with 10 characters damaged, each having only lost 1 bits (again at 15:25; both times two stretches of 0.5-0.7 ms, 53 characters = 4.60 ms apart: the rhythm of the modem's 2G transmit bursts, 0.58 ms every 4.62 ms, disturbing the LPC1768-to-modem serial line; how they get in is not known); at 15:16, 15:19, 15:36 and 15:42 the modem connected, sent, and the connection closed in about 1 s with nothing in nginx's log: the packets at the server (15:42) show the request never arriving and a reset with other IP markings than the unit's, most likely from a filter in the IoT SIM's network, which the user says allows `spatika.net` by name. So the office is now asked by name, `devctl.spatika.net`, as the ESP32 units do. SEND STATUS also switches the data connection on before it asks (its first try always failed, after 25 s; a slot's record post does that first). The request now has the same lines as the ESP32 units' (`User-Agent: aio9`). The screen lost its text with the backlight on: its setup is given again at every key and every 5 s (`lcd_setup_again`). Seen on 001961 at 16:22 with a BSNL SIM: the office got the request whole and answered; with the Airtel IoT SIM it was cut off by address, by name, with the ESP32's lines and on port 5002 alike. The no-card 2G note now belongs to the SIM it was learned with (`use_2g_sim`): it made another SIM start on 2G. 17:02 to 17:16: 001961 took 7.07 over the air with no card (126 pieces in about 35 s on 2G), installed it and was confirmed by its next record. After that restart it sent the 17:00 record again (the stored copy): with no card nothing said the slot was finished; now it is marked sent in flash just before the restart (`flash_log_slot_marked_sent`, main.c `slot_finished`). Seen on 001961 the same evening, all with no card: CTRL v1.18 to v1.19 over the air (17:31, running 17:46); office commands status, settings, location, check, stop and resume (18:01 to 19:16, one slot skipped); an install at 19:31 by the fixed build, the 19:30 record sent once ("finished before restart: not resent"). Firmware: (1) an office request answered 400, or dropped within 5 s with no answer, is asked once more on a new connection, the one-try hourly question too; (2) the screen shows `SMS OK,OFFICE NO` (it always said `STATUS SENT OK` once the SMS had gone); (3) with no card the 4 slots after a command or a SEND STATUS ask too: kept in sector 8 beside the OTA state, outside its crc, so an older version still reads the record; (4) SEND STATUS during a CTRL download with no card says it is downloading. (5) on 2G, or with the network unknown, the unit waits 2 s after connecting before it hands the data to the modem (`radio_quiet`: rain records by all three ways, office questions; not between a file's pieces, which have their own check), so that the radio is quiet. Rain records use the same wire with no check on the way: this lowers the risk, it does not prove it gone. Host-tested (`ota_test.c`, `http_get_test.c`), not yet run on the unit |
| 7.07 erase and install in one slot, 2026-12-19/20 (bf1258b) | Found in a second look at what changed since the full audit. With "Erase all data" and a finished download in the same slot, the install step marked the delivered record as sent after the erase had wiped it: record numbers start again at 1, so the mark could hide a later record waiting to be sent, and after the restart the slot was recorded again with the day total at 0. Now no install in a slot that ended with an erase (`do_requested_erase` tells, main.c): the file waits for the next slot; and `flash_log_mark_sent` writes no mark for a record that is not there. Test: `slot_again_test.c`. Seen on 001961, no card: erase by the office page (22:15; store empty, the 22:30 record is number 1), SET_TIME and GET_NUM; 23:45 erase and download together, no install; 00:00 installed, the record sent once. After an erase the office page counts only the slots since then ("1 of 56 slots sent today"), the next daily report too: both count the record log. The compiler's static analyser over both chips' sources found nothing real |
| 7.07 record cut off before its send, no card, 2026-12-20 (308d2fd) | Power lost after a slot's record was stored and before it was sent, and the unit back only at a later slot: with no card the record was never sent, as only LASTSLOT.DAT on the card tells that a slot did not finish (the ESP32 units have had this since 7.06, `live_mark_*`). Now with no card every delivered record is marked sent in flash (one page more a slot: over 3 days of records still kept, each sector erased about every 3 days), and at the next slot a newest record with no mark, not queued, not stopped and not in an outage is queued (`flash_log_left_unsent`, main.c `queue_unfinished_slot`). With a working card nothing changes. Worst case the last record from before the card failed, or from an older version, goes out twice with the same values. Test: `slot_again_test.c` (10 days with no card, cut-offs, outages). Seen on 001961 (the unit stopped over the cable just after it stored its record): the build before never sent the 00:30 record, and the office page counted it as sent; this one queued the 01:30 record at 01:45 and sent it with its own values. A card put back at 07:15 after an erase done without it: its old LASTSLOT.DAT and FLASHSYN.DAT made the unit queue the delivered 07:00 record again; a record marked sent in flash is now never queued |
| 7.07 check, then send (2G), 2026-12-21 | On 2G the modem's transmit bursts can damage characters on the serial line to it, which has no check. `send_checked` (sim7600_driver.c, CHECKED_SEND): on 2G or an unknown network a record is given with `AT+CIPSEND=0,` and ATE1, the modem repeats it and holds it; the same: Ctrl+Z sends it; different: ESC throws it away and it is given again on the same connection, after two whole tries in pieces of 20 characters. Not undamaged at all: connection closed, no modem-HTTP way (no check there), the record is kept. A modem that repeats nothing, or the same changed text twice, is sent to in the ordinary way until its power goes off, with the echo turned off first (or the request is read back as part of the server's answer). Room made with `ask()` (clear, send, wait), no behaviour change. Host test `checked_send_test` (36,000 runs, no damaged record out). Run on 001961 (BSNL 2G) in a TEST build of this code: its 14:30 record passed at the first try (0.16 s) and KSNDMC accepted it; 22 sends to the office server, 16 of them checked, damage added on purpose: 15 sent undamaged, 1 given up safely (one ':' made into Ctrl+Z); a clean send 3.86 s against 3.82 s. No natural damage seen. Not covered: 4G, and the GET questions to the office. The echo turned off before the ordinary way came after that run: host-tested and built only. |
| 7.06 fixes | Host-tested (`tests/backlog_test.c` 11-13, `tests/sms_list_test.c`, `tests/record_twice_test.c`) and built; not run on a unit |
| Flash | v6.9.63 (with CTRL by OTA, after shortening 77 long log lines, about 2.1 KB): BIHAR 130,296 of 131,072 bytes (776 spare), KSNDMC_TRG 129,988, KSNDMC_TWS 129,744. About 25 KB of the image is text strings: the next room comes from there |

---

## 12. Plan

The programming jig is a separate project in `TEST_JIG/` (design, learnings and tests in
`TEST_JIG/TEST_JIG.md`). Nothing from it goes into the production firmware.

**Done:** stack, watchdog, error log, LPC845 protection, rain count kept, RAM relieved (v6.9.11); RTC jam recovery
(845-v1.5); gap fill for the day after an off period (v6.9.12); KSNDMC_TRG on a second unit.

**Batch 1 status (v6.9.14 + 845-v1.6, 2026-11-08):** modem lockup (rail held off between tries), `$f7` lost
(re-sent), data sanity (logged), log noise, RTC watch on stale reads: done; on 1922 since 2026-11-08 16:00.
SD lockup: already covered (every card wait has a time limit; a hang is caught by the 60 s watchdog, card loss
tested in v6.9.4). Dead LPC845 link: already logged as ERROR and the slot filled later; no change. Bad-clock wait:
passed on 1922 (`rtc_lost845.py safety`). Low-battery handling: on hold.

**Batch 2 code review (v6.9.15, 2026-11-08):** every write that a power cut can interrupt, read before any power
is pulled. Found and fixed: (1) `FLASHSYN.DAT` was saved once after a catch-up of up to 96 records, so a cut part way
through wrote every record already copied to the card again (only the newest repeat is recognised); it is now saved
after each record. (2) The settings sector (station ID, unit type, calibration, GPS position) has one copy, erased and
rewritten on each save, with no spare sector for a second; a cut in between left it blank and the unit came back as
the build default ID (`001061` for a BIHAR build), sending under the wrong station without a word. A blank sector now
takes the ID from the newest stored record's payload and logs ERROR; only a unit with no records uses the default.
The GPS position save runs during an unattended slot with the modem on, the likeliest time for a weak-battery
brownout. Checked and safe: state files (fixed length, overwritten in place), day files (newest row repeat
recognised), backlog file (entries appear only once their size is written at close; a cut between a send and
marking it sent sends it once more), ERRORS.TXT rotation, the record log and error log in flash (CRC on every page,
torn pages skipped, a half-erased sector erased again), the LPC845 rain total after a battery disconnect (returned
from the newest record; only rain while unpowered and in the unfinished slot is missing). Still to do on the unit:
the power-cut tests themselves.

**Next batches**, each tested before the next:

1. Handling failures: modem and SD lockups, `$f7` ignored, data sanity (out-of-range values, rain during a bad clock),
   dead LPC845 link report and fill, bad-clock test.
2. Power cycling: power cuts during every kind of write, card loss, full card.
3. Power and network flow: SIM check first (a no-SIM slot to about 20-30 s), recovery by failure type (CFUN, rescan,
   stop early on denied), roaming (clear blocked networks), 4G every slot: today it starts on the mode that last worked (4G by default) and
   switches after 5 polls, so a unit that once fell back to 2G stayed there. **Done in v6.9.16 (learned per site,
   `net_policy.c`, host test `LPC1768/tests/net_policy_test.c`):** 4G is searched first for about twice its learned
   registration time (6-20 s; 16 s with no history). Where 2G is what delivers, 4G gets a 6 s look, or none once 4G
   has been missing 4 times or registered without data twice; a full 20 s 4G check runs every 16 power-ons, spaced to
   32 and 64 while those checks fail, and back to 16 once 4G works. A slot that registers on 4G but whose data fails
   twice running moves the unit to 2G first; 2G failing the same way moves it back. An outage on both teaches
   nothing. CREG alone (voice/SMS) waits up to 8 s more for data registration (CEREG/CGREG). The mode registered on is the mode the modem
   was held to (v6.9.19): BIHAR's modem reports LTE registration by CGREG. A SIM reported "not
   inserted" 3 times stops the power-on at once (was about 30 s). State in `RATMODE.DAT`, 30 fixed characters, e.g.
   `P4 C00 R01 M00 F00 G00 X0 L0 N40471`; older files are read. **v6.9.17:** the learning belongs to one operator
   (IMSI MCC+MNC, the `N` field): a SIM from another operator starts afresh, another SIM from the same operator
   keeps it; and with 4G skipped, no 2G after 15 s switches to 4G in the same power-on (2G switched off, or a 4G-only
   SIM such as Jio), so a unit can't sit on a mode that has gone until the next full check. Simulated per day: good 4G 1.0 s of 4G search per slot,
   2G-only 0.8 s, 4G-without-data 0.1 s with 4 first sends delayed a slot, then adaptive wake (measure first).

**Then:** KSNDMC_TRG on the bench (after the long run), then KSNDMC_TWS last (needs sensors); health report twice a
day (01:00 and 13:00) with SEND HEALTH; OTA through the health server with a signature check; production settings
(debug log switch, solar on TRG); real-battery test; factory programming script; merge to `main`.

**On hold:** hourly backoff in outages; GPS power reduction until GPS works; old-unit fallback mode; ESP32 test jig
(separate project).

---

## 13. Bench methods

The scripts are in `bench/`, listed in `bench/README.md`.

- **Toolchain:** `arm-none-eabi-*` from `../LPC/TWS6/tools/arm-toolchain/bin`. Builds: `LPC1768/build.sh`,
  `LPC845/build.sh`. The other configs are built by changing `UNIT_CFG` in a copy of the tree.
- **Probe:** MCU-Link on J2 (LPC845) with pyOCD (`pyocd`, Python API `session_with_chosen_probe(target_override=
  'lpc845', connect_mode='attach')`). Attaching does not reset the chip; plugging the cable in does.
- **What the probe was used for:** reading `rain_day_tips`, `rf_val`, `reset_status`, rails and the update journal;
  forcing the day total to 0 (never-dip test); setting `wake_key_pressed` to wake the unit; cutting the LPC1768 rail
  (GPIO SET 0xA0002200 / CLR 0xA0002280, bit 27) to simulate a power cut mid-slot; forcing a crash (PC to 0xF0000000),
  a hang (PC to a branch-to-self in RAM) and stack damage; timing restarts by writing a marker into `wake_reason`.
- **LPC1768 fault tests:** a build with `TEST_FAULTS` makes KEY TEST force faults: UP overflows the UI stack, DOWN
  stops the UI task, RIGHT stops every task. Never ship it.
- **SD card on the Mac:** mounts as `/Volumes/NO NAME`; copy with `cp -X`, check with `cmp`, then `diskutil eject`.
  Take the card out only when the unit is asleep and not within 2 minutes after a boundary.
