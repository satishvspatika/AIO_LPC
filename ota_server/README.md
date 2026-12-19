# LPC-AIO firmware-over-the-air server

One Python file, standard library only (`lpc_ota.py`), with one SQLite file and a folder of uploaded
firmware files. Design: `docs/SYSTEM_DESIGN.md` section 7.6.

## Where it runs (set up 2026-11-17)

Hostinger server `187.127.175.183`, by name `devctl.spatika.net` (the units use the name: LPC from 7.07, and the ESP32 units):

| What | Where |
|---|---|
| Code | `/opt/lpc-ota/lpc_ota.py` |
| Data | `/opt/lpc-ota/data/` (`ota.db`, `builds/<n>.hex`) |
| Settings | `/opt/lpc-ota/ota.env` (login name, password, port; readable by the service user only) |
| Service | `lpc-ota.service` (systemd, user `lpcota`, restarts by itself) |
| Units | port 80, paths under `/lpc/`, passed on by nginx (`location /lpc/` in `/etc/nginx/conf.d/spatika-health.conf`; the file before the change is `/root/spatika-health.conf.before-lpc-ota`) |
| Office page | port 5002, login `admin` and the password in `ota.env` |

The health app (port 80, 8000) and the BIH dashboard (port 5001) are separate and were not changed.

## Use (office page)

- **Top menu: the three station groups**, LPC (TRG/TWS), ESP32 (TRG/TWS) and ESP32 (DWLR), each with its station
  count and, in a red badge, how many stations need a look. Password and Log out are at the top right.
- **Inside a group**: the station type switch on one line (it scrolls sideways when the window is narrow), with
  counts; ESP32 types are grouped by station type with the display side by side, e.g. `KSNDMC TRG  Nuvoton 2
  Matrix 1`. Under the type: its sections **Stations**, **Firmware files** and **History**. Everything below is
  that type only (the LPC types also list the CTRL files and their events).
- **Live**: the Stations tab and each station's page redraw themselves (every 3 s while a station is updating,
  every 20 s otherwise): progress bar, KB done, speed and time left, and the update steps Sent, Downloading,
  Installing (ESP32: On trial), Updated. No reload is needed. A download that stops for the slot shows "paused".
- **Stations**: the type's totals at the top (stations, act now, updating now, updated), then "Act now" and "Watch" for the type (below), then one row per station: firmware, battery, signal, records
  sent the last day (and how many by backlog), last check, update state. Click a station for its page:
  latest health report, firmware update control, health history, events.
- **Order** (16 Dec 2026): the station lists (Stations, Act now, Watch, and the main page's lists) start with the
  station heard from last and end with the longest silent, then those never heard from. The order is worked out when
  the page is loaded; the live redraw does not move rows. The tick boxes in Send an update stay in number order.
- **Stopping an update**: the Stop button on a station's row (while it is waiting or downloading), "Stop updates
  for ticked stations" in Send an update, or "Stop update" on the station's page. A whole-type update shows as a
  banner at the top of the type's Stations tab with "Stop for the whole type"; stations set one by one keep theirs.
- **Removing a station**: "Remove station" at the bottom of its page, or "Remove" next to a stale one (no check-in
  for 26 h) in Needs attention. Its health history goes; History keeps its events. A unit that checks in again
  comes back as a new station.
- **Commands** (16 Dec 2026, AIO9 ESP32 7.06 on; LPC 7.07 on, see below): one form for every command: choose it, tick the stations (find,
  type and firmware filters), Send. Checks (status, location, settings, office numbers, update check) and changes (stop/resume,
  clock, servers, office numbers, office server) go to any number of stations; stop and office server ask for a tick that
  names how many. Change station ID and Erase all data go to one station at a time, with a tick that names it (as Set rain resolution). Send records again takes a date and one or two record times (24 hours at
  most): the unit puts those stored records back in its queue. A station's page has the same form for
  that station. Sent commands: one line per Send, opened for its stations; Waiting/Failed and station filters.
  A unit asks once an hour, after its record, and in each of the next 4 slots after a command or a SEND STATUS.
- **Signing**: the link to the units is plain HTTP, so commands that change something (and the office number list) are signed:
  `LPCOTA_CMD_KEY` in `ota.env` must be the same text as `SEC_OFFICE_CMD` in the AIO9 `secrets.h` (never in git). Without it
  the page says so and sends none. Signed is not encrypted: what is sent can be read on the way.
  Tests: `AIO9_5.0/bench/tests/test_office_cmd.sh` (ESP32), `bench/office_cmd_test.py` (LPC).
- **Changing the signing key** (19 Dec 2026): 1. deploy this page (19 Dec 2026 or later); 2. on the server
  `./change_key.sh`, paste the new `SEC_OFFICE_CMD`: the page then takes both keys (`LPCOTA_CMD_KEY_OLD`); 3. send the units
  firmware with the new key. The Commands page names the stations still on the old key; a station that has signed with the
  new one is not heard with the old one any more. 4. When it says that none is left: `./change_key.sh done`. Firmware
  updates and records don't use the key: a unit with the wrong key still gets both, only office commands and the hourly line stop.
- **Theme**: Auto (follows the device), Light or Dark, top right; remembered per browser.
- **Send an update** (on each type's tab): choose the firmware, tick the stations, Send. "Every station of this
  type" also covers stations that check in later. Try one station first.
- **CTRL firmware** (v6.9.63): upload `ctrl.hex` on Firmware files (listed as "CTRL, every type"), then choose
  it in Send an update, or on a station's page under CTRL firmware. A station takes it only after any main-board
  update, and only with main firmware v6.9.63 or later; its row shows a second, CTRL pill.
- **Firmware files**: upload the file that goes on the SD card (`fw_ksn_trg.hex`, `fw_bihar.hex`,
  `fw_ksn_tws.hex`). It is refused unless it is a whole main-firmware file with the right header and CRC.
  Uploading sends it to nobody. It is filed under its own type (read from the file) and the page then shows
  that type. The list shows the chosen type's files only.
- **History**: the chosen type's events (a password change shows under every type; CTRL file events under the
  LPC types only).
- A station checks twice a day (00:30 to 02:15 and 12:30 to 14:15, by station number; v6.9.60 and earlier: 01:00 and 13:00), or after every delivered slot with `OTA.NOW`
  on its card. It appears on the page by itself at its first check (firmware v6.9.55 build 23 and later).
- **Same number on two networks** (15 Dec 2026): a Bihar station and a KSNDMC station with the same number (leading
  zeros don't count) each have their own row, history and update; before, they shared one. The second one starts as
  a new station (stopped, if updates were stopped on the shared row). A unit moved to another network's firmware
  also gets a new row: remove the old one.

A station that went back to its old firmware is not offered the same build again: upload a new one.

## Commands (16 Dec 2026)

The unit's GET_ commands from the office page instead of SMS: **Commands** (top right) sends one to any number of
stations; a station's page has the same buttons and its own list. AIO9 ESP32 firmware 7.06 on, LPC firmware 7.07 on.

LPC units take the same commands except Set server 1, Built-in server 1, Send records again, Restart, Find SIM number and Set
rain resolution (not in their firmware yet). Get location gives the saved one; Change station ID keeps the records. A stopped LPC
unit, and one whose record did not reach its server, asks once an hour too.

| Button | Command | Answer |
|---|---|---|
| Get status | STATUS | fault codes, battery, solar, signal, records waiting, SD card, sensors, last record, clock |
| Get location | GPS | a fresh location, or the saved one (said so) |
| Get settings | CONFIG | servers, sending mode, count of SMS office numbers, build |
| Check for update now | UPDATE | the unit makes its update check in that slot, not at its next twice-a-day check |

The unit asks `GET /lpc/cmd?id=&p=&v=` once a slot after its record and gets `CMD NONE` or `CMD <n> <NAME>`; it answers with
`&a=<n>&r=OK&<field>=<value>...` on its next request, which may bring the next command (4 a slot). A command is given
again until answered, cancelled, given 8 times or 48 hours old; the last 50 of each station are kept. After 4 unanswered questions
in a row (a SIM that blocks this server, no network) a unit stops asking until its twice-a-day check or a SEND STATUS gets
through; it doesn't ask either while its GPRS battery is known to be below 3.7 V. The command waits meanwhile. **Last contact** counts these questions too.

These four change nothing on the unit and are not signed; the ones that do are (Signing, above).

## DWLR stations

DWLR (radar water-level) units are ESP32 stations too, from firmware DWLR-D15-S.13 (`DWLR/ota_esp.ino`):
types **ESP32 · DWLR · SPATIKA** (28) and **ESP32 · DWLR · KSNDMC** (30). Upload the DWLR build's `.bin`
on Firmware files; send it as for AIO9. They check at about 13:00 and 01:00 (every slot with `OTA.NOW` on
their SD card). From DWLR-D15-S.22 they send the daily health report like the AIO9 stations;
`sens` carries the radar state (RADAR-OK, or RADAR-NOECHO:<slots>,ERR:<error bursts>).

## Act now and Watch (14 Dec 2026)

Each station's problems are sorted into two levels (`HS_CODES`, `HEALTH_RULES`, `ESP_BATTERY_RULES` in `lpc_ota.py`):

- **Act now** (red): a fault, or data not reaching the server: no check-in for 26 h, update failed, SD card
  fault on an LPC unit before 7.03, clock/rain/sensor faults, 3 or more watchdog or fault restarts in a day, half the day's records or
  more not sent, a day or more of records waiting, battery below the modem's limit (ESP32 3.4 V, LPC 11 V).
  Only these count in the red badges and the Act now tile. Each one says what to do, on the Stations tab and
  on the station's page.
- **Watch** (amber, folded): worth a glance, the unit copes by itself: 1-2 restarts, a few records not sent
  or waiting (24 to 95), weak signal, low night battery, more than one power-on, no GPS fix yet, sending
  stopped by SMS. Hover a pill for what it means.
- Not listed (Health card only): an error logged now and then, fewer than 24 records waiting at the check,
  one power-on, an ESP32 night battery of 3.5-3.7 V (normal for Li-ion).
- SD card fault (19 Dec 2026, user): AIO9 ESP32 units: Health card only, as their records and updates use their own
  flash and the card only keeps a copy. DWLR, and LPC from 7.03: Watch (an LPC unit needs the card to keep more
  than about 3 days of unsent records, and before 7.07 for a CTRL update). LPC before 7.03: Act now; they always report sd=1
  and a dead card stops their check, so it mostly shows as no check-in.
- LPC 7.03, unit with no SD card (15 Dec 2026): its check carries `m=f`. The office then offers the main-board
  build as the binary image (made from the uploaded .hex, from slot A's base), which the unit writes straight
  into its staging flash: `OTA FW <image bytes> <image file crc> <image crc>`; `/lpc/fw` serves pieces of it by
  that crc. Progress is kept against the .hex size. CTRL files are offered to it from 7.07 (as the .hex).
  An office server from before this change offers the .hex: the unit refuses it (too big for its flash) and logs
  that the office server needs updating. Upload the same .hex files as before: nothing else changes.

The tiles (Stations, Act now, Updating now, Up to date) are links (15 Dec 2026): on a type's Stations tab
each one shows only its stations in the list (`&show=act|busy|ok`; click it again for all); on the main page
it lists them across every type, and a type's Act now / Updating counts lead to its filtered list. The Act
now card starts with how many stations each reason holds (`reason_counts`), so the rule that fills it shows
at once.

## Health report

ESP32 AIO9 stations send the same daily report from firmware 6.57 (with their 13:00 check, else the 01:00
one), with the same field names; their Health card, history and "needs attention" show as for LPC stations,
with their own battery limits (`ESP_BATTERY_RULES`: single Li-ion cell). They no longer use the Spatika
health server (Contabo).


Units from v6.9.60 add health fields to their daily check (`docs/SYSTEM_DESIGN.md` 7.7). From v6.9.62 the
report comes once a day (the 12:30-14:15 check) and covers the last whole MET day (08:45 to 08:30): records
sent of 96 and how many by backlog, day and night battery averages, lowest battery, errors logged and the
newest one. The fields, their
names on the page and the "needs attention" limits are `HEALTH_FIELDS` and `HEALTH_RULES` in `lpc_ota.py`:
change them there. Reports are kept 400 days.

## Update the server code

After the change is pushed, in the Hostinger browser terminal as root:

    ./deploy_now.sh            # the newest code on the branch
    ./deploy_now.sh 63fc70f    # or a given commit
    ./deploy_now.sh back       # undo the last update

It touches only `/opt/lpc-ota/lpc_ota.py` (keeping the old one as `lpc_ota.py.before`) and restarts only
`lpc-ota`; it checks the file compiles before installing it and says if it was already running that code.
Put the script in `/root` once:

    curl -fsSL -o /root/deploy_now.sh https://raw.githubusercontent.com/satishvspatika/AIO_LPC/v6.2.9-untested/ota_server/deploy_now.sh && chmod 700 /root/deploy_now.sh

The database gains its new table and columns by itself at the first start.

Do not open `ota.db` as root while the service runs (files made by root lock the service out).

## Change the password

On the **Password** tab (current password, then the new one twice, at least 8 characters). It is kept hashed in
`ota.db`; other logged-in browsers are logged out. `LPCOTA_PASSWORD` in `ota.env` is used only while no
password has been set on the page.

Forgotten password: on the server run
`sudo -u lpcota sqlite3 /opt/lpc-ota/data/ota.db "DELETE FROM settings WHERE key='admin_pw'"`; the
`ota.env` password works again (`grep PASSWORD /opt/lpc-ota/ota.env`).

## Test locally

    LPCOTA_DATA=/tmp/otatest LPCOTA_PORT=5099 LPCOTA_BIND=127.0.0.1 LPCOTA_PASSWORD=test python3 lpc_ota.py
