#!/usr/bin/env python3
"""AIO firmware-over-the-air server for LPC1768 and ESP32 stations. One file, Python standard library only.
(Named lpc_ota.py and serving /lpc/ for history: it began with the LPC1768 stations. ESP32 AIO9 stations use the
same two requests.)

Units (port 80, through nginx, paths under /lpc/):
  GET /lpc/check?id=&p=&cc=&v=&c=&s=&t=[&w=] -> "OTA NONE", "OTA FW <file bytes> <file crc> <image crc>" or
                                         (v6.9.63, cc = the CTRL's running image) "OTA CTRL <same three>"
  GET /lpc/fw?id=&c=<file crc>&o=<offset>&n=<bytes>
  LPC 7.03: a check with m=f (the unit's SD card is not working) is offered a main-board build as the binary
  image the unit writes straight into flash ("OTA FW <image bytes> <image file crc> <image crc>"), made from
  the uploaded .hex; its pieces are asked for by that file crc. CTRL files are offered then from 7.07 (as the .hex).
                                      -> "@<crc32 of the piece>\n" + the piece of the .hex file
Office (port 5002, login): tabs Stations (send an update, see each station's state), Firmware files
(upload), History, Password (change the admin password; kept hashed in the database, ota.env is the fallback).

ESP32 AIO9 stations (types 10-27) use the same two requests with a .bin app image: the server checks its
segments, checksum, SHA-256 and the AIOOTA1 type block before accepting it.
A file is accepted only if it is a complete main-firmware .hex, or (v6.9.63) a CTRL ctrl.hex, whose image
header and CRC are right: the same checks the unit makes before it installs anything. A CTRL file is the
same for every station type; a station gets it only when it has no main-board update waiting.
"""
import contextlib
import datetime
import hashlib
import hmac
import html
import json
import os
import re
import secrets
import sqlite3
import struct
import threading
import time
import zlib
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import parse_qs, urlparse

DATA_DIR = os.environ.get("LPCOTA_DATA", "/opt/lpc-ota/data")
BUILDS_DIR = os.path.join(DATA_DIR, "builds")
DB_PATH = os.path.join(DATA_DIR, "ota.db")
PORT = int(os.environ.get("LPCOTA_PORT", "5002"))
BIND = os.environ.get("LPCOTA_BIND", "0.0.0.0")
ADMIN_USER = os.environ.get("LPCOTA_USER", "admin")
ADMIN_PASSWORD = os.environ.get("LPCOTA_PASSWORD", "")
CMD_KEY = os.environ.get("LPCOTA_CMD_KEY", "").strip()     # signs the commands that change something (AIO9 secrets.h, SEC_OFFICE_CMD)
# 19 Dec 2026: the key before it, while units still have it in their firmware (change_key.sh). A station that has signed
# with the new key is not heard with the old one any more. Out of ota.env once no station uses it (the Commands page says).
CMD_KEY_OLD = os.environ.get("LPCOTA_CMD_KEY_OLD", "").strip()

SLOT_A_BASE = 0x18000
SLOT_SIZE = 0x20000
IMAGE_MAGIC = 0x31474D49
BOARD_ID = 0x1768
CTRL_SLOT_A_BASE = 0x2400       # v6.9.63: CTRL (LPC845) firmware, ctrl.hex
CTRL_SLOT_SIZE = 0x6000
CTRL_BOARD_ID = 0x845
CTRL_PROFILE = 9                # builds.profile of a CTRL file: for every station type
LPC_OLD_NAMES = {0: "KSNDMC TRG", 1: "BIHAR TRG", 2: "KSNDMC TWS"}   # as written in older history events
LPC_TYPES = {p: f"LPC · {t}" for p, t in LPC_OLD_NAMES.items()}   # 23 Nov 2026: was "LPC1768 · ..." (user)
TYPES = dict(LPC_TYPES)
# ESP32 AIO9 stations. The firmware compiles its type number into an "AIOOTA1" block (ota_esp.ino):
# base + 0 for the Nuvoton UI (-N), + 1 for the Matrix UI (-M). Station ids are sent with an "E" in
# front so an ESP station never shares a key with an LPC one of the same number.
ESP_BASES = {10: "KSNDMC TRG", 12: "BIHAR TRG", 14: "KSNDMC TWS", 16: "KSNDMC TWS-AP", 18: "KSNDMC TWS-RF",
             20: "SPATIKA TRG", 22: "SPATIKA TWS", 24: "SPATIKA TWS-RF", 26: "SPATIKA TWS-RP"}
ESP_UI = ("Nuvoton", "Matrix")
ESP_TYPES = {b + ui: f"ESP32 · {name} · {ESP_UI[ui]}" for b, name in ESP_BASES.items() for ui in (0, 1)}
# DWLR (radar water-level) stations: ESP32 too, same AIOOTA1 block and requests (DWLR ota_esp.ino, from
# DWLR-D15-S.13). One type per network; no UI variant and no daily health report.
BIHAR_ESP = (12, 13)       # their server takes 8-digit station numbers, the others 6
DWLR_TYPES = {28: "ESP32 · DWLR · SPATIKA", 30: "ESP32 · DWLR · KSNDMC"}   # daily health report from DWLR-D15-S.22
ESP_TYPES.update(DWLR_TYPES)
TYPES.update(ESP_TYPES)
TYPE_KEYS = {str(p) for p in TYPES}


def sid(row):
    """The station ID as people know it. ESP32 stations check in as E<id> (to keep them apart from LPC
    stations of the same number); the E is not shown."""
    shown = (row["shown_id"] or "").split("~")[0]       # "~B": see station_key()
    if "profile" in row.keys() and row["profile"] in ESP_TYPES and shown[:1] == "E":
        return shown[1:]
    return shown


def board_name(profile):
    return "ESP32 DWLR" if profile in DWLR_TYPES else "ESP32 AIO9"


def family(profile):
    """The board family of a type: what the office page groups and labels by."""
    return "ESP32" if profile in ESP_TYPES else "LPC1768"


# The office page's top-level groups: (name, css class, types). DWLR has its own group so it is not lost
# at the end of the AIO9 type row.
AIO9_TYPES = {p: t for p, t in ESP_TYPES.items() if p not in DWLR_TYPES}
# 23 Nov 2026 (user): shown as LPC (TRG/TWS), ESP32 (TRG/TWS) and ESP32 (DWLR); were LPC1768, ESP32 AIO9, ESP32 DWLR
GROUPS = (("LPC (TRG/TWS)", "lpc1768", LPC_TYPES), ("ESP32 (TRG/TWS)", "esp32", AIO9_TYPES), ("ESP32 (DWLR)", "dwlr", DWLR_TYPES))


def group_of(profile):
    """(name, css class, types) of the group a type is in."""
    return next((g for g in GROUPS if profile in g[2]), GROUPS[0])


def type_label(profile):
    """A type's name within its group: "KSNDMC TRG · Nuvoton", "SPATIKA" (DWLR), "BIHAR TRG" (LPC)."""
    t = TYPES.get(profile, "?").split(" · ", 1)[-1]
    return t.split(" · ", 1)[-1] if profile in DWLR_TYPES else t
ESP_MAX_IMAGE = 0x1B0000        # the 8 MB layout's app slot (the unit checks its own slot size too)
MAX_UPLOAD = 2 * 1024 * 1024
MAX_FORM = 64 * 1024            # any other form
MAX_STATIONS = 5000             # a check-in needs no login: made-up numbers must not fill the disk
HEALTH_KEPT = 1500              # health reports kept per station (two a day for 400 days, and some over)
MAX_PIECE = 4096                # LPC units ask for 1 KB; ESP32 units for up to 4 KB
# Why a unit gave an image up (e= with s=3; DWLR-D15-S.26, AIO9 6.61, LPC v6.9.64). {old}: what it runs now.
FAIL_WHY = {
    "C": "it crashed again and again on trial, so the unit went back to {old}",
    "N": "it delivered no record in the 2 hours after it was installed, so the unit went back to {old}",
    "B": "it did not start (the unit's boot check refused it), so the unit stayed on {old}",
    "T": "the file is for another station type, so the unit did not install it",
    "K": "the file failed the unit's image check, so it was not installed",
    "D": "the file arrived damaged 3 times (SD card or flash fault?), so the unit stopped fetching it",
    "X": "the unit could not write it to its flash, so it was not installed",
    "": "it did not run, so the unit went back to {old}",
}

# The unit's own status changes worth an event (the rest are told by the server's events)
UNIT_EVENT = {"4": "Refused the downloaded file (its check failed): tries again at the next check",
              "5": "No working SD card: the unit can't update"}
UNIT_STATUS = {"0": "idle", "1": "downloading", "2": "file ready, installing (ESP32: new firmware on trial)", "3": "install failed, went back",
               "4": "file refused", "5": "no SD card"}

_db_lock = threading.Lock()

# Download speed for the office page: the latest pieces each station fetched, (time, bytes it has).
# Memory only: after a restart the speed shows again once a few pieces have come.
DL_SEEN = {}
_dl_lock = threading.Lock()
DL_PAUSED_AFTER_S = 90          # no piece for this long: the unit stopped for the slot, goes on next slot


def note_piece(key, have):
    now = time.time()
    with _dl_lock:
        pts = DL_SEEN.setdefault(key, [])
        if pts and have < pts[-1][1]:
            pts.clear()             # started again from the beginning
        pts.append((now, have))
        del pts[:-40]


def dl_rate(key):
    """(bytes per second over the last 2 minutes or None, seconds since the last piece or None)."""
    now = time.time()
    with _dl_lock:
        pts = list(DL_SEEN.get(key, []))
    if not pts:
        return None, None
    age = now - pts[-1][0]
    pts = [p for p in pts if pts[-1][0] - p[0] <= 120]
    if len(pts) < 3 or pts[-1][0] - pts[0][0] < 3:
        return None, age
    return (pts[-1][1] - pts[0][1]) / (pts[-1][0] - pts[0][0]), age


def fmt_left(sec):
    if sec < 60:
        return "under a minute"
    if sec < 3600:
        return f"about {round(sec / 60)} min"
    return f"about {sec / 3600:.1f} h"


# ---------------------------------------------------------------- firmware file checks

def parse_firmware_hex(data):
    """Returns (profile, version, image_crc, image_len). Raises ValueError saying what is wrong."""
    mem = {}
    base = 0
    ended = False
    for n, raw in enumerate(data.splitlines(), 1):
        line = raw.strip()
        if not line:
            continue
        if ended:
            raise ValueError(f"line {n}: data after the end record")
        if line[:1] != b":":
            raise ValueError(f"line {n}: not an Intel hex line")
        try:
            rec = bytes.fromhex(line[1:].decode("ascii"))
        except (ValueError, UnicodeDecodeError):
            raise ValueError(f"line {n}: not hex digits")
        if len(rec) < 5 or len(rec) != rec[0] + 5 or sum(rec) & 0xFF:
            raise ValueError(f"line {n}: bad length or checksum")
        addr, typ, payload = (rec[1] << 8) | rec[2], rec[3], rec[4:-1]
        if typ == 0:
            for i, b in enumerate(payload):
                mem[base + addr + i] = b
        elif typ == 1:
            ended = True
        elif typ == 2:
            base = int.from_bytes(payload, "big") << 4
        elif typ == 4:
            base = int.from_bytes(payload, "big") << 16
        elif typ not in (3, 5):
            raise ValueError(f"line {n}: unexpected record type {typ}")
    if not ended:
        raise ValueError("the file stops early (no end record)")
    if not mem:
        raise ValueError("no data in the file")
    lo, hi = min(mem), max(mem)
    ctrl = lo == CTRL_SLOT_A_BASE and hi < CTRL_SLOT_A_BASE + CTRL_SLOT_SIZE
    if not ctrl and (lo != SLOT_A_BASE or hi >= SLOT_A_BASE + SLOT_SIZE):
        raise ValueError("not a firmware file (fw_ksn_trg.hex, fw_bihar.hex, fw_ksn_tws.hex or ctrl.hex): "
                         f"its data is at 0x{lo:05X}-0x{hi:05X}")
    base = CTRL_SLOT_A_BASE if ctrl else SLOT_A_BASE
    if len(mem) != hi - lo + 1:
        raise ValueError("lines missing in the file")
    img = bytearray(mem[a] for a in range(lo, hi + 1))
    off = struct.unpack_from("<I", img, 8 * 4)[0] - base
    if off < 0 or off + 36 > len(img):
        raise ValueError("no image header")
    magic, board, length, crc, profile = struct.unpack_from("<IIIII", img, off)
    if magic != IMAGE_MAGIC or board != (CTRL_BOARD_ID if ctrl else BOARD_ID):
        raise ValueError("no image header for the " + ("CTRL" if ctrl else "main board"))
    if length != len(img):
        raise ValueError(f"image length {length} in the header, {len(img)} in the file")
    struct.pack_into("<I", img, off + 12, 0)
    if zlib.crc32(bytes(img)) & 0xFFFFFFFF != crc:
        raise ValueError("image CRC is wrong: a damaged file")
    if ctrl:
        version = bytes(img[off + 20:off + 36]).split(b"\0")[0].decode("ascii", "replace")
        return CTRL_PROFILE, version, crc, len(img)
    if profile not in LPC_TYPES:
        raise ValueError(f"unknown station type {profile}")
    version = bytes(img[off + 20:off + 36]).split(b"\0")[0].decode("ascii", "replace")
    return profile, version, crc, len(img)


def hex_to_image(data):
    """LPC 7.03: the image bytes of an uploaded (already checked) main-board .hex, from slot A's base: what a
    unit with no SD card writes into its staging slot, byte for byte as the bootloader then checks it."""
    mem, base = {}, 0
    for raw in data.splitlines():
        line = raw.strip()
        if not line:
            continue
        rec = bytes.fromhex(line[1:].decode("ascii"))
        addr, typ, payload = (rec[1] << 8) | rec[2], rec[3], rec[4:-1]
        if typ == 0:
            for i, b in enumerate(payload):
                mem[base + addr + i] = b
        elif typ == 1:
            break
        elif typ == 2:
            base = int.from_bytes(payload, "big") << 4
        elif typ == 4:
            base = int.from_bytes(payload, "big") << 16
    lo, hi = min(mem), max(mem)
    if lo != SLOT_A_BASE or hi >= SLOT_A_BASE + SLOT_SIZE or len(mem) != hi - lo + 1:
        raise ValueError("not a main-board image")
    return bytes(mem[a] for a in range(lo, hi + 1))


_LPC_BIN = {}                   # build id -> (image bytes, their CRC as 8 hex digits)
_lpc_bin_lock = threading.Lock()


def lpc_bin(build):
    """LPC 7.03: (image, crc) of an LPC main-board build for a unit with no SD card, made once from its .hex."""
    with _lpc_bin_lock:
        got = _LPC_BIN.get(build["id"])
        if got is None:
            with open(build_file(build["id"], build["profile"]), "rb") as f:
                img = hex_to_image(f.read())
            got = (img, f"{zlib.crc32(img) & 0xFFFFFFFF:08X}")
            _LPC_BIN[build["id"]] = got
        return got


def lpc_bin_build(con, file_crc):
    """The LPC main-board build whose binary image has this CRC, with the image: (build, img) or (None, None)."""
    marks = ",".join("?" * len(LPC_TYPES))
    for b in con.execute(f"SELECT * FROM builds WHERE profile IN ({marks}) ORDER BY id DESC", tuple(LPC_TYPES)):
        try:
            img, crc = lpc_bin(b)
        except (OSError, ValueError):
            continue
        if crc == file_crc:
            return b, img
    return None, None


def parse_esp_bin(data):
    """An ESP32 app image (.bin) as built by arduino-cli. Returns (profile, version, image_id, length).
    image_id is the first 4 bytes of the ELF SHA-256 in the app description: what the running unit
    reports as its image (esp_app_get_description()). Raises ValueError saying what is wrong."""
    if len(data) < 0x200 or data[0] != 0xE9:
        raise ValueError("not an ESP32 app image (.bin)")
    if len(data) > ESP_MAX_IMAGE:
        raise ValueError(f"image is {len(data)} bytes: larger than the app slot ({ESP_MAX_IMAGE})")
    nseg = data[1]
    chip_id = struct.unpack_from("<H", data, 12)[0]
    hash_appended = data[23]
    if chip_id != 0:
        raise ValueError(f"image is for another chip (chip id {chip_id}), not the ESP32")
    if not 1 <= nseg <= 16:
        raise ValueError("bad segment count: a damaged file")
    off, csum = 24, 0xEF
    for _ in range(nseg):
        if off + 8 > len(data):
            raise ValueError("the file stops inside a segment header")
        seg_len = struct.unpack_from("<I", data, off + 4)[0]
        off += 8
        if off + seg_len > len(data):
            raise ValueError("the file stops inside a segment")
        for b in data[off:off + seg_len]:
            csum ^= b
        off += seg_len
    off += 16 - (off % 16)          # padding; its last byte is the checksum
    if data[off - 1] != csum:
        raise ValueError("image checksum is wrong: a damaged file")
    if hash_appended:
        if off + 32 > len(data) or hashlib.sha256(data[:off]).digest() != data[off:off + 32]:
            raise ValueError("image SHA-256 is wrong: a damaged file")
        off += 32
    if off != len(data):
        raise ValueError(f"{len(data) - off} extra bytes after the image")
    if struct.unpack_from("<I", data, 0x20)[0] != 0xABCD5432:
        raise ValueError("no app description in the image")
    image_id = data[0x20 + 144:0x20 + 148].hex().upper()
    i = data.find(b"AIOOTA1\0")
    if i < 0 or i + 28 > len(data):
        raise ValueError("no AIOOTA1 block: this firmware has no OTA support (AIO9 v6.56 or DWLR-D15-S.13 or later needed)")
    profile = struct.unpack_from("<i", data, i + 8)[0]
    version = data[i + 12:i + 28].split(b"\0")[0].decode("ascii", "replace")
    if profile not in ESP_TYPES:
        raise ValueError(f"unknown ESP32 station type {profile}")
    return profile, version, int(image_id, 16), len(data)


def build_file(build_id, profile):
    """Where a build's file is kept: <id>.hex for LPC and CTRL, <id>.bin for ESP32."""
    return os.path.join(BUILDS_DIR, f"{build_id}.{'bin' if profile in ESP_TYPES else 'hex'}")


# ---------------------------------------------------------------- database

@contextlib.contextmanager
def db():
    """One connection per use: committed (or rolled back on an error) and always closed. sqlite3's own
    "with" only commits, and connections left open ran the service out of file handles."""
    con = sqlite3.connect(DB_PATH, timeout=10)
    con.row_factory = sqlite3.Row
    try:
        yield con
        con.commit()
    except BaseException:
        con.rollback()
        raise
    finally:
        con.close()


def init_db():
    os.makedirs(BUILDS_DIR, exist_ok=True)
    with db() as con:
        con.execute("PRAGMA journal_mode=WAL")
        con.executescript("""
        CREATE TABLE IF NOT EXISTS builds (
            id INTEGER PRIMARY KEY AUTOINCREMENT, profile INTEGER, version TEXT, image_crc TEXT,
            file_crc TEXT, size INTEGER, note TEXT, uploaded_at INTEGER);
        CREATE TABLE IF NOT EXISTS type_targets (profile INTEGER PRIMARY KEY, build_id INTEGER);
        CREATE TABLE IF NOT EXISTS stations (
            key TEXT PRIMARY KEY, shown_id TEXT, profile INTEGER, version TEXT, running_crc TEXT,
            unit_status TEXT, tried_crc TEXT, last_seen INTEGER, last_ip TEXT,
            target TEXT DEFAULT 'type', offered_crc TEXT, progress INTEGER DEFAULT 0, result TEXT DEFAULT '');
        CREATE TABLE IF NOT EXISTS events (id INTEGER PRIMARY KEY AUTOINCREMENT, at INTEGER, station TEXT, text TEXT);
        CREATE TABLE IF NOT EXISTS settings (key TEXT PRIMARY KEY, value TEXT);
        CREATE TABLE IF NOT EXISTS health (id INTEGER PRIMARY KEY AUTOINCREMENT, key TEXT, at INTEGER, data TEXT);
        CREATE INDEX IF NOT EXISTS health_key ON health (key, id);
        """)
        ecols = {r["name"] for r in con.execute("PRAGMA table_info(events)")}
        if "profile" not in ecols:
            # Office page v4: everything is kept apart by unit type. Old events get their type from the
            # station, or from the build or type name in the text; the rest (password) show for every type.
            con.execute("ALTER TABLE events ADD COLUMN profile INTEGER")
            con.execute("UPDATE events SET profile=(SELECT profile FROM stations WHERE stations.shown_id=events.station)"
                        " WHERE station != ''")
            for e in con.execute("SELECT id, text FROM events WHERE station='' OR station IS NULL").fetchall():
                p = next((k for k, t in LPC_OLD_NAMES.items() if t in e["text"]), None)
                m = re.match(r"build #(\d+)", e["text"])
                if p is None and m:
                    b = con.execute("SELECT profile FROM builds WHERE id=?", (int(m.group(1)),)).fetchone()
                    p = b["profile"] if b else None
                con.execute("UPDATE events SET profile=? WHERE id=?", (p, e["id"]))
        cols = {r["name"] for r in con.execute("PRAGMA table_info(stations)")}
        if "health" not in cols:
            con.execute("ALTER TABLE stations ADD COLUMN health TEXT DEFAULT ''")
        if "health_at" not in cols:
            con.execute("ALTER TABLE stations ADD COLUMN health_at INTEGER DEFAULT 0")
        # v6.9.63: CTRL by OTA. ctrl_target is a CTRL build id or '' (none); ctrl_crc what the unit says its
        # CTRL runs ('' from firmware before v6.9.63, which can't take a CTRL file)
        for col in ("ctrl_target", "ctrl_crc", "ctrl_offered", "ctrl_result"):
            if col not in cols:
                con.execute(f"ALTER TABLE stations ADD COLUMN {col} TEXT DEFAULT ''")
        # 22 Nov 2026: whether the unit can download now, as it says in its check (w=, DWLR-D15-S.25,
        # AIO9 6.60, LPC v6.9.64): '' not said (older firmware), '0' ready, 'b<V>' battery low, 'q<n>' records waiting
        if "wait" not in cols:
            con.execute("ALTER TABLE stations ADD COLUMN wait TEXT DEFAULT ''")
        # 23 Nov 2026: the last SEND STATUS pressed on the unit (k=1: DWLR-D15-S.28, AIO9 6.63, LPC v6.9.66)
        # 18 Dec 2026 (AIO9 7.07): the unit signs its command question (h=); once one did, unsigned ones are
        # not served signed commands and a BADSIG needs its signature (gb=)
        if "qkey" not in cols:
            con.execute("ALTER TABLE stations ADD COLUMN qkey TEXT DEFAULT ''")
        if "qsig" not in cols:
            con.execute("ALTER TABLE stations ADD COLUMN qsig INTEGER DEFAULT 0")
        if "kp" not in cols:
            con.execute("ALTER TABLE stations ADD COLUMN kp TEXT DEFAULT ''")
        if "kp_at" not in cols:
            con.execute("ALTER TABLE stations ADD COLUMN kp_at INTEGER DEFAULT 0")
        # 26 Nov 2026 (user): the latest firmware change (when the office first saw it, OTA or SD card/USB,
        # what it ran before). Stations from before: taken from their kept events, once.
        # 26 Nov 2026 (user): an older target is sent only once confirmed for that build (its image id)
        if "downgrade_ok" not in cols:
            con.execute("ALTER TABLE stations ADD COLUMN downgrade_ok TEXT DEFAULT ''")
        # 16 Dec 2026: office commands. poll_at: when the unit last asked for one (AIO9 7.06: every hour)
        if "poll_at" not in cols:
            con.execute("ALTER TABLE stations ADD COLUMN poll_at INTEGER DEFAULT 0")
        # poll_ver: the firmware it named in that question. Kept apart from version (its last check), which
        # the "Now running" history is made from
        if "poll_ver" not in cols:
            con.execute("ALTER TABLE stations ADD COLUMN poll_ver TEXT DEFAULT ''")
        # poll_sg: its last question could take signed commands (it carried a random number, z=)
        if "poll_sg" not in cols:
            con.execute("ALTER TABLE stations ADD COLUMN poll_sg INTEGER DEFAULT 0")
        # 18 Dec 2026 (user): the unit's SIM (ICCID, AIO9 7.07 sim=) and mobile number (mob= or the SIM_NUMBER answer,
        # or typed in on the station page); mobile_src: SIM, USSD, unit (kept by the unit) or typed
        if "iccid" not in cols:
            con.execute("ALTER TABLE stations ADD COLUMN iccid TEXT DEFAULT ''")
            con.execute("ALTER TABLE stations ADD COLUMN mobile TEXT DEFAULT ''")
            con.execute("ALTER TABLE stations ADD COLUMN mobile_src TEXT DEFAULT ''")
            con.execute("ALTER TABLE stations ADD COLUMN mobile_at INTEGER DEFAULT 0")
        # 19 Dec 2026 (user): what came with the hourly question (u=battery,MET day,slots sent,records waiting)
        if "hourly" not in cols:
            con.execute("ALTER TABLE stations ADD COLUMN hourly TEXT DEFAULT ''")
            con.execute("ALTER TABLE stations ADD COLUMN hourly_at INTEGER DEFAULT 0")
        con.execute("CREATE TABLE IF NOT EXISTS commands (id INTEGER PRIMARY KEY AUTOINCREMENT, key TEXT, cmd TEXT, at INTEGER,"
                    " sent_at INTEGER DEFAULT 0, sends INTEGER DEFAULT 0, done_at INTEGER DEFAULT 0,"
                    " state TEXT DEFAULT 'wait', reply TEXT DEFAULT '')")
        con.execute("CREATE INDEX IF NOT EXISTS commands_key ON commands (key, id)")
        # arg: the text to sign and send for a command that changes something, '' for the others
        if "arg" not in [c["name"] for c in con.execute("PRAGMA table_info(commands)")]:
            con.execute("ALTER TABLE commands ADD COLUMN arg TEXT DEFAULT ''")
        # batch: the same for every station of one Send (0: a command from before this)
        if "batch" not in [c["name"] for c in con.execute("PRAGMA table_info(commands)")]:
            con.execute("ALTER TABLE commands ADD COLUMN batch INTEGER DEFAULT 0")
        if "fw_at" not in cols:
            con.execute("ALTER TABLE stations ADD COLUMN fw_at INTEGER DEFAULT 0")
            con.execute("ALTER TABLE stations ADD COLUMN fw_how TEXT DEFAULT ''")
            con.execute("ALTER TABLE stations ADD COLUMN fw_from TEXT DEFAULT ''")
            for s in con.execute("SELECT key, shown_id FROM stations").fetchall():
                ev = con.execute("SELECT id, at, text FROM events WHERE station=? ORDER BY id", (s["shown_id"],)).fetchall()
                last = next((e for e in reversed(ev) if e["text"].startswith("Now running ")), None)
                m = last and re.match(r"Now running (\S+) \((a different build, )?was (.*)\)$", last["text"])
                if not m:
                    continue
                ver = m.group(1)
                was = f"another build of {ver} ({m.group(3)})" if m.group(2) else m.group(3)
                ota = any(e["id"] >= last["id"] and (e["text"].startswith(f"Installed {ver}:")
                                                     or e["text"].startswith(f"Updated to {ver}:")) for e in ev)
                con.execute("UPDATE stations SET fw_at=?, fw_how=?, fw_from=? WHERE key=?",
                            (last["at"], "OTA" if ota else "SD", was, s["key"]))
        # Only the newest EVENTS_PER_STATION events of each station are kept (user, 22 Nov 2026)
        for r in con.execute("SELECT DISTINCT station FROM events WHERE station != ''").fetchall():
            trim_events(con, r["station"])


def add_event(con, station, text, profile=None):
    """profile: the unit type it belongs to; for a station, its own when not given. None: every type."""
    if profile is None and station:
        row = con.execute("SELECT profile FROM stations WHERE shown_id=?", (station,)).fetchone()
        profile = row["profile"] if row else None
    con.execute("INSERT INTO events (at, station, text, profile) VALUES (?,?,?,?)", (int(time.time()), station, text, profile))
    if station:
        trim_events(con, station)
    else:
        con.execute("DELETE FROM events WHERE station='' AND id < (SELECT MAX(id) FROM events) - 2000")


EVENTS_PER_STATION = 10     # user, 22 Nov 2026: the last 10 events of each station; the health history shows the pattern


def trim_events(con, station):
    con.execute("DELETE FROM events WHERE station=? AND id NOT IN "
                "(SELECT id FROM events WHERE station=? ORDER BY id DESC LIMIT ?)", (station, station, EVENTS_PER_STATION))


def event_class(text):
    """Colour of an event line: failures red, finished updates green (old and new wordings)."""
    if text.startswith(("FAILED", "Update failed", "CTRL update failed", "Refused", "No working SD")):
        return "badt"
    if text.startswith(("UPDATED", "Updated", "CTRL updated")):
        return "okt"
    if text.startswith(("Download waiting", "Not downloading")):
        return "waitt"
    return ""


# ---------------------------------------------------------------- can the unit download now (w=)
OTA_MIN_BATTERY = {"ESP32": 3.7, "LPC1768": 11.0}   # as each firmware's OTA_MIN_BATTERY_V
WAIT_VALUE = re.compile(r"0|b\d{1,2}\.\d{1,2}|q\d{1,6}")


def wait_reason(w, profile):
    """Why the unit won't download now, in words, or '' (ready, or not said)."""
    if w.startswith("b"):
        return f"battery {w[1:]} V is below the {OTA_MIN_BATTERY[family(profile)]} V a download needs"
    if w.startswith("q"):
        n = int(w[1:])
        return f"{n} record{'s' if n != 1 else ''} still to send first"
    return ""


def first_check_firmware(profile):
    """The first firmware of a type that says why it is not downloading (w=)."""
    return "DWLR-D15-S.25" if profile in DWLR_TYPES else "6.60" if profile in ESP_TYPES else "v6.9.64"


def check_times(profile, stn_no):
    """The unit's two daily checks as (hour, minute): 01:00/13:00 (ESP32) or 00:30/12:30 (LPC1768), later by
    station number (15 min steps over 4 or 8 slots, as ota_due() / check_slot() in the firmware)."""
    if profile in ESP_TYPES:
        base, spread = ((1, 0), (13, 0)), 4
    else:
        base, spread = ((0, 30), (12, 30)), 8
    off = (stn_no % spread) * 15
    return [((h * 60 + m + off) // 60, (m + off) % 60) for h, m in base]


def next_check(s, now=None):
    """'about 13:15 today' / 'within 15 min': when the unit asks the server next."""
    if s["unit_status"] in ("1", "2"):
        return "within 15 minutes (it checks every slot while downloading)"
    now = now or time.time()
    digits = re.sub(r"\D", "", sid(s)) or "0"
    lt = time.localtime(now)
    best = None
    for day in (0, 1):
        for h, m in check_times(s["profile"], int(digits)):
            t = time.mktime((lt.tm_year, lt.tm_mon, lt.tm_mday + day, h, m, 0, 0, 0, -1)) + 5 * 60
            if t > now and (best is None or t < best):
                best = t
    if best is None:
        return "at its next check"
    day = "today" if time.localtime(best).tm_mday == lt.tm_mday else "tomorrow"
    return f"about {time.strftime('%H:%M', time.localtime(best))} {day}"


def build_version(con, build_id):
    b = con.execute("SELECT version FROM builds WHERE id=?", (int(build_id),)).fetchone() if str(build_id).isdigit() else None
    return f"{b['version']} (file #{build_id})" if b else f"file #{build_id}"


# Station numbers are given out per network, so two stations can have the same one: 00001958 of Bihar and
# 001958 of KSNDMC. KSNDMC TRG and TWS are one network.
NETWORKS = {1: "B", 12: "B", 13: "B", 28: "D", 30: "D", **{p: "S" for p in range(20, 28)}}


def network(profile):
    return NETWORKS.get(profile, "K")


def station_key(con, stn_id, profile):
    """The key of a station's row. 15 Dec 2026: two stations with the same number (leading zeros dropped) on
    different networks shared one row and overwrote each other. The first one keeps the plain number (rows from
    before stay as they are); the other gets its network's letter after it ("1958~B", also in its shown_id, so
    that its events are its own). An id holds only letters and digits, so "~" can't be part of one."""
    plain = stn_id.lstrip("0") or "0"
    own = f"{plain}~{network(profile)}"
    if con.execute("SELECT 1 FROM stations WHERE key=?", (own,)).fetchone():
        return own
    row = con.execute("SELECT profile FROM stations WHERE key=?", (plain,)).fetchone()
    return plain if row is None or row["profile"] not in TYPES or network(row["profile"]) == network(profile) else own


def own_id(key, stn_id):
    """The id to store and log events under: with the key's network letter, if it has one."""
    return stn_id + key[key.index("~"):] if "~" in key else stn_id


def piece_key(con, stn_id, build):
    """The key of the station asking for a piece of a build. A piece request doesn't say the unit's type: a
    main file tells it, and a CTRL file (every type) goes to the row it was offered to."""
    if build["profile"] != CTRL_PROFILE:
        return station_key(con, stn_id, build["profile"])
    plain = stn_id.lstrip("0") or "0"
    row = con.execute("SELECT key FROM stations WHERE (key=? OR key LIKE ?) AND ctrl_offered=? ORDER BY last_seen DESC",
                      (plain, plain + "~%", build["image_crc"])).fetchone()
    return row["key"] if row else plain


def target_build(con, st):
    """The build this station should be running, or None."""
    if st["target"] == "hold":
        return None
    if st["target"] == "type":
        row = con.execute("SELECT build_id FROM type_targets WHERE profile=?", (st["profile"],)).fetchone()
        build_id = row["build_id"] if row else None
    else:
        build_id = int(st["target"])
    if build_id is None:
        return None
    return con.execute("SELECT * FROM builds WHERE id=?", (build_id,)).fetchone()


# ---------------------------------------------------------------- health report
# The daily report rides on the unit's check (/lpc/check), as more short fields after the update ones.
# One list defines each field: what the unit sends, how the office page names it, and when it needs
# a look. A unit without them (before v6.9.60) is unaffected. Planned unit side: docs/SYSTEM_DESIGN.md 7.7.

HEALTH_FIELDS = [   # (field, label, unit)
    ("hs", "Health status", ""),                    # "OK" or fault codes joined by ".", e.g. WDOG.CRASH
    ("day", "Day reported", ""),                    # v6.9.62: MET day 08:45 to 08:30, named by its close date YYYYMMDD
    ("sent", "Records sent that day", "of 96"),     # v6.9.62: delivered, in their own slot or later
    ("bk", "... of them by backlog", ""),           # v6.9.62: delivered later than their own slot
    ("bd", "Battery average, day (10:00-16:00)", "V"),
    ("bn", "Battery average, night (22:00-04:00)", "V"),
    ("bmin", "Battery lowest that day", "V"),       # up to v6.9.61: lowest in the last 24 h
    ("bv", "Battery now", "V"),
    ("ne", "Errors logged that day", ""),           # v6.9.62
    ("err", "Newest error that day", ""),           # v6.9.62
    ("sv", "Solar", "V"),
    ("sig", "Signal", "dBm"),
    ("net", "Network", ""),                         # 2 or 4 (G)
    ("op", "Operator", ""),
    ("q", "Records waiting now", ""),
    ("dur", "Average time on per slot", "s"),
    ("rst", "Fault restarts since last report", ""),
    ("wdt", "Watchdog restarts since last report", ""),
    ("sd", "SD card", ""),                          # 1 working, 0 fault
    ("ctrl", "CTRL firmware", ""),
    ("clk", "Clock corrected by", "s"),
    ("pon", "Power-ons since last report", ""),     # ESP32 (DWLR-D15-S.26, AIO9 6.61): battery changed or ran flat, power cut
    ("sens", "Sensors", ""),                        # TWS: e.g. TH-OK,WS-OK,WD-OK
    ("gps", "Location", ""),                        # lat,lon
    ("ok", "Slots sent on time, 24 h", "of 96"),    # v6.9.60-61 only (shown when sent)
    ("late", "Queued to send later, 24 h", ""),     # v6.9.60-61 only
    ("miss", "Slots missed or unit off, 24 h", ""), # v6.9.60-61 only
]
HEALTH_UNITS = {k: u for k, _, u in HEALTH_FIELDS}
HEALTH_VALUE = re.compile(r"[0-9A-Za-z_.,:+ -]{0,60}")   # ESP32 (6.57) codes use '_' (RTC_FAIL)


def _f(v):
    return float(v)


# 14 Dec 2026 (user: most stations showed under Needs attention, and the real faults did not say what
# was wrong): two levels. "bad" = Act now (a fault, or data not reaching the server): only these count in
# the red badges. "wait" = Watch (worth a glance, the unit copes by itself). Things a working unit does
# every day (an error now and then, a few records waiting at the check, one restart, a power-on during
# a visit, no GPS fix) are on the station's Health card only. Each rule carries what to do.
HS_CODES = {   # health code: (class, plain text, what to do); a code not listed here is "wait"
    "RTC_FAIL": ("bad", "Clock (RTC) fault", "Records may carry wrong times. Replace the RTC coin cell, then set the date and time on the keypad."),
    "BROWNOUT": ("bad", "Brown-out restart", "The supply dipped while the modem sent. Check the battery, its wiring and the charger or solar panel."),
    "RAIN_SPIKE": ("bad", "Rain spike rejected", "An impossible jump in rain was thrown away. Check the gauge cable and connector for water or a loose wire."),
    "RAIN_CALC": ("bad", "Rain total check failed", "The day's rain total did not add up. Compare the portal with the gauge; report it with the station number."),
    "TH_STUCK": ("bad", "Temperature/humidity stuck", "The sensor gives the same value hour after hour. Check its cable; replace the sensor if it stays."),
    "TH_UNREAL": ("bad", "Temperature/humidity out of range", "The sensor reads impossible values. Check its cable and connector; replace the sensor if it stays."),
    "WS_FAULT": ("bad", "Wind speed sensor fault", "Check the anemometer turns freely and its cable."),
    "WD_FAIL": ("bad", "Wind direction sensor fault", "Check the wind vane cable and connector."),
    "RADAR_NOECHO": ("bad", "Radar gets no echo", "No water-level reading for an hour or more. Check the radar points at the water, nothing blocks it, and its cable."),
    "RAIN_RESET": ("wait", "Rain counter restarted", "Seen after a power cut or firmware change; the day's total is kept. Look only if it repeats."),
    "NO_GPS": ("wait", "No location yet", "The unit has not got a location fix. Use SEND GPS on the keypad once it has signal."),
    "STOPPED": ("wait", "Live sending stopped", "Sending was stopped on purpose. When it should report again: Resume sending on the Commands page, or SMS VARSHA RESUME."),
}
IGNORED_HS = {"OK", "", "WDOG", "CRASH"}   # restarts have rules of their own


def _hs_issues(v):
    out = []
    for c in v.split("."):
        if c in IGNORED_HS:
            continue
        cls, text, tip = HS_CODES.get(c, ("wait", c, "Reported by the unit; see its Health card."))
        out.append((cls, text, tip))
    return out


HEALTH_RULES = [    # (field, test, class, text, what to do)
    ("sd", lambda v: v == "0", "bad", lambda v: "SD card fault",
     "Records are kept in the unit's flash and still sent, but before LPC 7.03 the unit stops checking in and "
     "cannot be updated without the card. Re-seat or replace the SD card, then update it."),
    ("wdt", lambda v: _f(v) >= 3, "bad", lambda v: f"{v} watchdog restarts",
     "The firmware hung and restarted several times in a day. Update to the latest firmware; if it goes on, bring the unit in."),
    ("wdt", lambda v: 1 <= _f(v) < 3, "wait", lambda v: f"{v} watchdog restart(s)",
     "The unit restarted by itself and carried on. Look if it is seen again tomorrow."),
    ("rst", lambda v: _f(v) >= 3, "bad", lambda v: f"{v} fault restarts",
     "The firmware crashed several times in a day. Update to the latest firmware; if it goes on, bring the unit in."),
    ("rst", lambda v: 1 <= _f(v) < 3, "wait", lambda v: f"{v} fault restart(s)",
     "The unit restarted by itself and carried on. Look if it is seen again tomorrow."),
    ("bv", lambda v: _f(v) < 11.0, "bad", lambda v: f"Battery {v} V",
     "The battery is nearly flat. Check the solar panel (clean, facing the sun, cable) and the charger; replace the battery if it does not hold."),
    ("bmin", lambda v: _f(v) < 11.0, "wait", lambda v: f"Battery fell to {v} V",
     "The battery ran low in the night. Check the solar panel and charger before it goes flat."),
    ("bn", lambda v: _f(v) < 11.5, "wait", lambda v: f"Night battery average {v} V",
     "The battery is not charging fully. Check the solar panel and charger."),
    ("sent", lambda v: _f(v) <= 48, "bad", lambda v: f"{96 - int(_f(v))} of 96 not sent",
     "Half the day's records or more did not reach the server. Check signal, SIM balance and validity, antenna and battery."),
    ("sent", lambda v: 48 < _f(v) <= 92, "wait", lambda v: f"{96 - int(_f(v))} of 96 not sent",
     "Some records were late or missed; the backlog resends them. Look if it goes on."),
    ("miss", lambda v: _f(v) >= 4, "wait", lambda v: f"{v} slots missed",
     "Some records were missed; the backlog resends them. Look if it goes on."),
    ("q", lambda v: _f(v) >= 96, "bad", lambda v: f"{v} records waiting",
     "A day or more of records has not reached the server. Check signal, SIM balance and validity, and battery."),
    ("q", lambda v: 24 <= _f(v) < 96, "wait", lambda v: f"{v} records waiting",
     "Records are queued and being resent. Look if the number grows."),
    ("sig", lambda v: _f(v) <= -105, "wait", lambda v: f"Weak signal {v} dBm",
     "Check the antenna and its cable; move or raise the antenna if it stays weak."),
    ("pon", lambda v: _f(v) >= 2, "wait", lambda v: f"{v} power-ons",
     "The unit lost power more than once (battery ran flat, loose wire, or work on site)."),
]

# ESP32 AIO9 stations (firmware 6.57 on) run the modem on a single Li-ion cell (4.2 V full), not the LPC
# units' 12 V battery: their own battery limits. The modem stays off below 3.4 V (no data, no check).
# A night average of 3.5-3.7 V is normal for Li-ion and no longer flagged (14 Dec 2026).
ESP_BATTERY_RULES = [
    ("bv", lambda v: _f(v) < 3.4, "bad", lambda v: f"Battery {v} V: modem off",
     "Below 3.4 V the unit only logs: nothing is sent until the battery charges. Check the solar panel (clean, facing the sun, cable) and charger; replace the battery if it does not hold."),
    ("bmin", lambda v: _f(v) < 3.4, "wait", lambda v: f"Battery fell to {v} V",
     "The modem was off for part of the day. Check the solar panel and charger before it goes flat."),
    ("bn", lambda v: _f(v) < 3.5, "wait", lambda v: f"Night battery average {v} V",
     "The battery is not charging fully. Check the solar panel and charger."),
]
# 15 Dec 2026 (user): on an ESP32 unit the SD card only keeps a copy of the records and the files for a keypad
# install; records are kept and sent from its own flash and OTA writes its flash directly. A card that is
# missing or failed is Watch there, not Act now. 19 Dec 2026 (user): not listed at all on AIO9 units (Health card
# only); Watch on DWLR, and on LPC from 7.03 (records and main-board updates run without the card there too).
DWLR_SD_RULE = ("sd", lambda v: v == "0", "wait", lambda v: "SD card fault",
                "Records and updates do not need it on this unit; only the copy on the card stops. Re-seat or replace the card at the next visit.")
LPC_SD_RULE = ("sd", lambda v: v == "0", "wait", lambda v: "SD card fault",
               "Records are still kept in the unit's flash and sent, and the main firmware still updates. Without it only "
               "about 3 days of unsent records are kept, and before 7.07 the CTRL can't be updated. Re-seat or replace the card at the next visit.")
LPC_CARDLESS = (7, 3)
ESP_HEALTH_RULES = [r for r in HEALTH_RULES if r[0] not in ("bv", "bmin", "bn", "sd")] + ESP_BATTERY_RULES
DWLR_HEALTH_RULES = ESP_HEALTH_RULES + [DWLR_SD_RULE]
LPC_HEALTH_RULES = [r for r in HEALTH_RULES if r[0] != "sd"] + [LPC_SD_RULE]


def health_rules(s):
    if s["profile"] in DWLR_TYPES:
        return DWLR_HEALTH_RULES
    if s["profile"] in ESP_TYPES:
        return ESP_HEALTH_RULES
    v = version_parts(s["version"] or "")
    return LPC_HEALTH_RULES if v and v[0] == "" and v[1] >= LPC_CARDLESS else HEALTH_RULES


MOBILE_RE = re.compile(r"[0-9]{10}|[0-9]{13}")       # Indian mobile, or 13-digit M2M
ICCID_RE = re.compile(r"[0-9]{18,22}")
MOBILE_FROM = {"SIM": "read from the SIM", "USSD": "asked of the network (USSD)", "unit": "reported by the unit", "typed": "typed in here"}


def note_sim(con, key, iccid, mob, src, now):
    """18 Dec 2026: what the unit says about its SIM. A new ICCID (SIM swapped) clears a number that came with the old one."""
    st = con.execute("SELECT shown_id, profile, iccid, mobile FROM stations WHERE key=?", (key,)).fetchone()
    if st is None:
        return
    iccid = iccid if ICCID_RE.fullmatch(iccid or "") else ""
    mob = mob if MOBILE_RE.fullmatch(mob or "") else ""
    if iccid and iccid != (st["iccid"] or ""):
        if st["iccid"]:
            add_event(con, st["shown_id"], f"SIM changed: ICCID {st['iccid']} is now {iccid}"
                      + (f"; mobile number {st['mobile']} cleared (it was the old SIM's)" if st["mobile"] and not mob else ""), st["profile"])
            if not mob:
                con.execute("UPDATE stations SET mobile='', mobile_src='', mobile_at=0 WHERE key=?", (key,))
        con.execute("UPDATE stations SET iccid=? WHERE key=?", (iccid, key))
    if mob and mob != (st["mobile"] or ""):
        add_event(con, st["shown_id"], f"Mobile number {mob} ({MOBILE_FROM.get(src, src)})", st["profile"])
        con.execute("UPDATE stations SET mobile=?, mobile_src=?, mobile_at=? WHERE key=?", (mob, src, now, key))
    elif mob:
        con.execute("UPDATE stations SET mobile_at=? WHERE key=?", (now, key))   # the same number again: confirmed


def store_health(con, key, q, now):
    if "sim" in q or "mob" in q:
        note_sim(con, key, q.get("sim", ""), q.get("mob", ""), "unit", now)
    h = {k: q[k] for k, _, _ in HEALTH_FIELDS if k in q and HEALTH_VALUE.fullmatch(q[k])}
    if not h:
        return
    data = json.dumps(h, separators=(",", ":"))
    con.execute("INSERT INTO health (key, at, data) VALUES (?,?,?)", (key, now, data))
    con.execute("UPDATE stations SET health=?, health_at=? WHERE key=?", (data, now, key))
    con.execute("DELETE FROM health WHERE key=? AND (at < ? OR id <= (SELECT id FROM health WHERE key=? ORDER BY id DESC LIMIT 1 OFFSET ?))",
                (key, now - 400 * 86400, key, HEALTH_KEPT))


# ---------------------------------------------------------------- SEND STATUS on the unit (k=1)
# 23 Nov 2026 (user): SEND STATUS on a unit's keypad also reaches this page. The unit sends its usual check
# marked k=1, with what it sees now. Kept apart from the daily health report (it has no day figures, and
# must not replace that card). Answered "OTA NONE": no offer, no CTRL offer, no result change: the
# button never starts a download; the slot checks do that.
KEYPAD_FIELDS = ("bv", "sig", "net", "op", "q", "sd")


def keypad_text(kp):
    parts = []
    if "bv" in kp:
        parts.append(f"battery {kp['bv']} V")
    if "sig" in kp:
        parts.append(f"signal {kp['sig']} dBm")
    if kp.get("net") in ("2", "4"):
        parts.append(f"{kp['net']}G")
    if kp.get("op") and kp["op"] != "NA":
        parts.append(kp["op"])
    if "q" in kp:
        parts.append(f"{kp['q']} record{'' if kp['q'] == '1' else 's'} waiting")
    if "sd" in kp:
        parts.append("SD card OK" if kp["sd"] == "1" else "SD card FAULT")
    return ", ".join(parts)


# ---------------------------------------------------------------- unit requests

def unit_check(q, ip):
    stn = q.get("id", "")
    if not re.fullmatch(r"[0-9A-Za-z]{1,12}", stn):
        return "OTA NONE\n"
    try:
        profile = int(q.get("p", "-1"))
    except ValueError:
        profile = -1
    version = q.get("v", "")[:16]
    crc = q.get("c", "").upper()[:8]
    status = q.get("s", "0")[:1]
    tried = q.get("t", "").upper()[:8]
    cc = q.get("cc", "").upper()[:8]
    wait = q.get("w", "")
    if not WAIT_VALUE.fullmatch(wait):
        wait = ""
    why = q.get("e", "")[:1].upper()     # 22 Nov 2026: with s=3, why the unit gave that image up
    to_flash = q.get("m") == "f" and profile in LPC_TYPES    # LPC 7.03: no SD card, the image goes to flash
    now = int(time.time())
    with _db_lock, db() as con:
        key = station_key(con, stn, profile)
        stn = own_id(key, stn)
        st = con.execute("SELECT * FROM stations WHERE key=?", (key,)).fetchone()
        prev_wait = (st["wait"] or "") if st is not None else ""
        keypad = q.get("k") == "1"
        if keypad and "w" not in q:
            wait = prev_wait            # the keypad check does not say: keep what the slot check said
        if st is None and (profile not in TYPES or con.execute("SELECT COUNT(*) FROM stations").fetchone()[0] >= MAX_STATIONS):
            return "OTA NONE\n"
        if st is None:
            con.execute("INSERT INTO stations (key, shown_id, profile, version, running_crc, unit_status, tried_crc,"
                        " last_seen, last_ip, wait) VALUES (?,?,?,?,?,?,?,?,?,?)",
                        (key, stn, profile, version, crc, status, tried, now, ip, wait))
            add_event(con, stn, f"First check-in: {TYPES.get(profile, '?')}, running {version}", profile)
            if "~" in key:      # it shared the other station's row until now: if updates were stopped there, so here
                con.execute("UPDATE stations SET target='hold' WHERE key=? AND EXISTS"
                            " (SELECT 1 FROM stations WHERE key=? AND target='hold')", (key, key.split("~")[0]))
            st = con.execute("SELECT * FROM stations WHERE key=?", (key,)).fetchone()
        else:
            if st["running_crc"] != crc:
                same = version == st["version"]
                add_event(con, stn, f"Now running {version}" + (f" (a different build, was {st['running_crc']})" if same
                                                                 else f" (was {st['version']})"))
                # 26 Nov 2026 (user): the latest firmware change on the station page, with how it came
                how = "OTA" if (crc == (st["offered_crc"] or "") or status == "2") else "SD"
                was = f"another build of {version} ({st['running_crc']})" if same else (st["version"] or "")
                con.execute("UPDATE stations SET fw_at=?, fw_how=?, fw_from=? WHERE key=?", (now, how, was, key))
            if st["unit_status"] != status and status in UNIT_EVENT:
                add_event(con, stn, UNIT_EVENT[status])
            # 18 Dec 2026: a type the page does not know is not taken (one request without login moved a station
            # out of every list); its version must look like one
            if profile not in TYPES:
                profile = st["profile"]
            if not re.fullmatch(r"[0-9A-Za-z.\-]{0,16}", version):
                version = st["version"]
            con.execute("UPDATE stations SET shown_id=?, profile=?, version=?, running_crc=?, unit_status=?,"
                        " tried_crc=?, last_seen=?, last_ip=?, wait=? WHERE key=?",
                        (stn, profile, version, crc, status, tried, now, ip, wait, key))
            st = con.execute("SELECT * FROM stations WHERE key=?", (key,)).fetchone()
        if keypad:
            kp = {k: q[k] for k in KEYPAD_FIELDS if k in q and HEALTH_VALUE.fullmatch(q[k])}
            con.execute("UPDATE stations SET kp=?, kp_at=? WHERE key=?", (json.dumps(kp, separators=(",", ":")), now, key))
            add_event(con, stn, f"SEND STATUS on the unit: running {version}" + (f", {keypad_text(kp)}" if kp else ""))
            fixed = current_result(st, target_build(con, st))
            if fixed != (st["result"] or ""):
                con.execute("UPDATE stations SET result=? WHERE key=?", (fixed, key))
            return "OTA NONE\n"
        store_health(con, key, q, now)
        build = target_build(con, st)
        reply = "OTA NONE\n"
        result = st["result"]
        offered = None
        if build is None:
            result = ""
        elif build["profile"] != profile:
            result = "target is for another station type: not offered"
        elif build["image_crc"] == crc and status == "2" and profile in ESP_TYPES:
            # ESP32: running the new image but still on trial (kept only once it has sent a record)
            if not result.startswith("on trial"):
                add_event(con, stn, f"Installed {build['version']}: on trial until it sends its first record")
            result = "on trial: running the new firmware, not confirmed yet"
        elif build["image_crc"] == crc:
            if st["offered_crc"] == crc and not result.startswith("updated"):
                add_event(con, stn, f"Updated to {build['version']}: running and confirmed")
            result = "updated: running the target" if st["offered_crc"] == crc else "running the target"
        elif status == "3" and tried == build["image_crc"]:
            text = FAIL_WHY.get(why, FAIL_WHY[""]).format(old=version)
            if not result.startswith("FAILED"):
                add_event(con, stn, f"Update failed: {build['version']}: {text}")
            result = f"FAILED: {text}"
        elif (held := version_not_newer(build["version"], version)) and (st["downgrade_ok"] or "") != build["image_crc"]:
            # 26 Nov 2026 (user): a target that is not newer than what the unit runs (older, e.g. units put on
            # S.31 by SD card while the type still points at S.30, or the same version from another build) is
            # never sent by itself: only after "Send it anyway" on the station page. A unit part-way through
            # that download gets OTA NONE and drops it.
            if not result.startswith(held):
                add_event(con, stn, f"Not sent {build['version']}: " + ("older than" if held == "older" else "the same version as")
                          + f" {version} on the unit ({crc}). Confirm on the station page to send it.")
            result = f"{held}: {build['version']} vs {version} on the unit"
        else:
            reply = f"OTA FW {build['size']} {build['file_crc']} {build['image_crc']}\n"
            if to_flash:
                try:
                    img, bcrc = lpc_bin(build)
                    reply = f"OTA FW {len(img)} {bcrc} {build['image_crc']}\n"
                except (OSError, ValueError) as e:
                    add_event(con, stn, f"No SD card on the unit, and no flash image of build #{build['id']} ({e}): its .hex offered")
            offered = build["image_crc"]
            hold = wait_reason(wait, profile)
            if st["offered_crc"] != offered:
                add_event(con, stn, f"Offered {build['version']} (file #{build['id']}, {build['size'] // 1024} KB)"
                          + (f": the unit waits, {hold}" if hold else ""))
                # a different file than last offered: the unit starts it from 0, so must the page
                # (the old file's progress was shown against the new file's size)
                con.execute("UPDATE stations SET progress=0 WHERE key=?", (key,))
            elif hold and wait != prev_wait:
                add_event(con, stn, f"Download waiting: {hold}")
            if st["offered_crc"] == offered and status == "1" and (st["progress"] or 0) > 0:
                # part-way through: still a download (it showed "Starting download" again after every check)
                result = f"downloading: {100 * st['progress'] // build['size']}%"
            else:
                result = "offered, waiting for the unit"
        if offered:
            con.execute("UPDATE stations SET offered_crc=?, result=? WHERE key=?", (offered, result, key))
        else:
            con.execute("UPDATE stations SET result=? WHERE key=?", (result, key))
        if offered is None:
            reply = ctrl_check(con, st, stn, cc, status, tried, to_flash) or reply
    return reply


CTRL_CARDLESS = (7, 7)     # LPC 7.07: takes a CTRL file with no card (the same .hex, kept in its staging slot)


def ctrl_check(con, st, stn, cc, status, tried, no_card=False):
    """v6.9.63: the CTRL file this station should get, as the reply, or None. Only once no main-board
    update is waiting, and only to a unit that says what its CTRL runs (v6.9.63 on)."""
    con.execute("UPDATE stations SET ctrl_crc=? WHERE key=?", (cc, st["key"]))
    if not (st["ctrl_target"] or "").isdigit():
        return None
    b = con.execute("SELECT * FROM builds WHERE id=? AND profile=?", (int(st["ctrl_target"]), CTRL_PROFILE)).fetchone()
    if b is None:
        return None
    result, offered, reply = st["ctrl_result"] or "", None, None
    if cc == b["image_crc"]:
        if st["ctrl_offered"] == cc and not result.startswith("updated"):
            add_event(con, stn, f"CTRL updated to {b['version']}: running")
        result = "updated: running the target" if st["ctrl_offered"] == cc else "running the target"
    elif status == "3" and tried == b["image_crc"]:
        if not result.startswith("FAILED"):
            add_event(con, stn, f"CTRL update failed: {b['version']} did not run, so the CTRL went back")
        result = "FAILED: the CTRL went back to its old firmware. Upload a new CTRL file to try again"
    elif not re.fullmatch(r"[0-9A-F]{8}", cc) or cc == "00000000":
        result = "waiting: the unit needs main firmware v6.9.63 or later first"
    elif no_card and not ((v := version_parts(st["version"])) and v[0] == "" and v[1] >= CTRL_CARDLESS):
        result = "waiting: the unit's SD card is not working (before 7.07 a CTRL file needs it)"
    else:
        reply = f"OTA CTRL {b['size']} {b['file_crc']} {b['image_crc']}\n"
        offered = b["image_crc"]
        if st["ctrl_offered"] != offered:
            add_event(con, stn, f"Offered CTRL {b['version']} ({b['size'] // 1024} KB)")
        result = "offered, waiting for the unit"
    con.execute("UPDATE stations SET ctrl_result=?" + (", ctrl_offered=?" if offered else "") + " WHERE key=?",
                (result, offered, st["key"]) if offered else (result, st["key"]))
    return reply


# ---------------------------------------------------------------- office commands (16 Dec 2026)
# User: the VARSHA SMS commands from this page, as SMS is unreliable. A unit (AIO9 ESP32 7.06 on) asks once an hour,
# and in each of the next 4 slots after a command or a SEND STATUS:
#   GET /lpc/cmd?id=&p=&v=                         -> "CMD NONE" or "CMD <n> <NAME>"
#   GET /lpc/cmd?id=&p=&v=&a=<n>&r=OK&<field>=...  its answer to command n; the reply may bring the next command
# A command is given again until it is answered, cancelled, given CMD_OFFERS times or CMD_EXPIRES_S old. These change nothing on the unit.
#
# Commands that change something (CHANGES): the link is plain HTTP, so they are signed (HMAC-SHA256, CMD_KEY) together with the random
# number in the unit's question (z=):  "CMD <n> SET <made at> <signature> <text>". The unit refuses one that is made up, altered, for another
# station or recorded earlier, runs a number only once, and signs its answer. The text is the SMS without VARSHA.
COMMANDS = {"STATUS": ("Get status", "Battery, signal, records waiting, faults and sensors as they are now"),
            "GPS": ("Get location", "ESP32: a fresh location from the network (takes the unit a minute or two). LPC: the one saved on the unit"),
            "CONFIG": ("Get settings", "Servers, sending mode and firmware build"),
            "UPDATE": ("Check for update now", "The unit looks for its firmware update in the same slot, not at its next twice-a-day check")}
CMD_FIELDS = ("hs", "bv", "sv", "sig", "net", "op", "q", "sd", "rst", "wdt", "clk", "pon", "gps", "sens", "last", "now", "sim", "mob",
              "img", "unit", "mode", "s1", "s1t", "s2", "srv", "nums", "stop", "fix", "upd")
# name: (title, what it does)
CHANGES = {"STOP": ("Stop sending", "Records made while stopped stay on the unit and are not sent later, also not after Resume, unless you use Send records again. It still answers here and by SMS"),
           "RESUME": ("Resume sending", "Sends new records again from its next slot. For those made while it was stopped, use Send records again"),
           "SET_TIME": ("Set the clock", "To this server's time (India)"),
           "SET_SERVER_1": ("Set server 1", "The main server, for when it moves. The unit tries the new one with its next record. If that one does not store it, the "
                            "record goes to the old server at once, and after 4 such slots the unit stays with the old one. Get settings shows how it went"),
           "SERVER_1_DEFAULT": ("Built-in server 1", "Back to the main server in its firmware"),
           "SET_SERVER_2": ("Set server 2", "Where a second copy of each record goes"),
           "SERVER_2_OFF": ("Server 2 off", "Forgets server 2; the unit sends to server 1 only"),
           "SET_SERVER_MODE": ("Choose servers", "Which servers get the records"),
           "GET_NUM": ("List office numbers", "The numbers whose SMS commands the unit obeys"),
           "ADD_NUM": ("Add an office number", "It may then change settings by SMS"),
           "DEL_NUM": ("Remove an office number", "The last one can't be removed"),
           "SET_OTA_SERVER": ("Change office server", "The unit then checks in there and no longer here"),
           "OTA_SERVER_DEFAULT": ("Built-in office server", "Back to the address in its firmware"),
           "RESEND": ("Send records again", "The unit's stored records of one time, or from one time to another (24 hours at most). The server may get some twice, "
                      "with the same values. Slots without a reading are left out"),
           "RESTART": ("Restart the unit", "After it has answered. Settings and records are kept"),
           "SIM_NUMBER": ("Find SIM number and test SMS", "The unit reads its own mobile number from its SIM, or asks the network with the USSD code you give, "
                          "and sends a test SMS to the office number you give (one of its own office numbers). The number goes on the station's page. "
                          "Give a USSD code only if you have checked it on a phone with the same kind of SIM (BSNL or Airtel); at most 3 USSD tries a day. "
                          "Firmware 7.07 from 18 Dec on; older units answer that they don't know it"),
           "SET_RF_RES": ("Set rain resolution", "Wipes the unit's records and unsent backlog, then it restarts, as on the keypad. Nothing happens if it is set so already"),
           "SET_STN_ID": ("Change station ID", "ESP32: wipes the unit's records and unsent backlog (LPC keeps them). It comes back here as a new station"),
           "ERASE_DATA": ("Erase all data", "Wipes the unit's records and unsent backlog (an ESP32 then restarts). Nothing can bring them back")}
# The order on the page. 16 Dec 2026 (user): one area for every command, any number of stations
CMD_GROUPS = (("Check", ("STATUS", "GPS", "CONFIG", "GET_NUM", "UPDATE", "SIM_NUMBER")),
              ("Change", ("STOP", "RESUME", "SET_TIME", "SET_SERVER_1", "SERVER_1_DEFAULT", "SET_SERVER_MODE", "SET_SERVER_2", "SERVER_2_OFF", "ADD_NUM", "DEL_NUM",
                          "RESEND", "RESTART", "SET_OTA_SERVER", "OTA_SERVER_DEFAULT")),
              ("Wipes the unit: one station at a time", ("SET_RF_RES", "SET_STN_ID", "ERASE_DATA")))
CMD_ONE = ("SET_RF_RES", "SET_STN_ID", "ERASE_DATA")        # never to several: each needs its own value, and nothing brings the records back
CMD_SURE = ("STOP", "SET_SERVER_1", "SET_OTA_SERVER", "SET_RF_RES", "SET_STN_ID", "ERASE_DATA",
            # 18 Dec 2026: these change where records go or restart the unit: the same confirm tick
            "RESTART", "SET_SERVER_MODE", "SET_SERVER_2", "SERVER_2_OFF", "SERVER_1_DEFAULT", "OTA_SERVER_DEFAULT", "DEL_NUM")
CMD_ONE_NETWORK = ("SET_SERVER_1", "SET_SERVER_2", "SET_SERVER_MODE", "SET_OTA_SERVER")   # never across networks   # a tick that names the station, or how many
CMD_EXPIRES_S = 48 * 3600
CMD_OFFERS = 8                  # given to the unit this many times at most: one it can't answer must not run every slot, or hold up the next
CMD_KEPT = 50                   # commands kept per station
CMD_FIRST_FIRMWARE = (7, 6)
CMD_FIRST_LPC = (7, 7)
CMD_NOT_LPC = ("SET_SERVER_1", "SERVER_1_DEFAULT", "RESEND", "RESTART", "SIM_NUMBER", "SET_RF_RES")     # not in the LPC firmware (no room yet)


def heard_at(s):
    """When the unit was last heard from: its check, or (AIO9 7.06 on) its question for commands every hour."""
    return max(s["last_seen"] or 0, s["poll_at"] or 0)


HOURLY_RE = re.compile(r"([0-9]{1,2}\.[0-9]{2}),([0-9]{1,8}),([0-9]{1,3}),([0-9]{1,6})")


def hourly_text(s):
    """19 Dec 2026 (user): '21 of 21 slots sent today, 0 waiting, battery 4.05 V', as the unit said at its last hourly
    question (AIO9 7.07 on); '' when it never did. Counted against the slots due by then, not 96: the day is not over."""
    m = HOURLY_RE.fullmatch(s["hourly"] or "")
    if not m:
        return ""
    bat, day, sent, waiting = m[1], m[2], int(m[3]), m[4]
    t = time.gmtime(s["hourly_at"] + 19800 + 86400 - (8 * 60 + 45) * 60)     # the MET day (08:45 to 08:30) by its closing date
    due = min(96, (t.tm_hour * 60 + t.tm_min) // 15 + 1)
    out = []
    if day == time.strftime("%Y%m%d", t):       # else the unit's clock is wrong: the count would mislead
        out.append(f"{sent} of {max(due, sent)} slots sent today")
    return ", ".join(out + [f"{waiting} waiting", f"battery {bat} V"])


def cmd_version(s):
    """The firmware the unit named last, in its check or in its question for commands. The question comes every hour,
    the check twice a day: a unit just updated to 7.06 could not be sent a command until its next check."""
    return s["poll_ver"] if s["poll_ver"] and (s["poll_at"] or 0) >= (s["last_seen"] or 0) else s["version"]


def unit_cmd(q):
    stn = q.get("id", "")
    try:
        profile = int(q.get("p", "-1"))
    except ValueError:
        profile = -1
    if not re.fullmatch(r"[0-9A-Za-z]{1,12}", stn) or profile not in TYPES:
        return "CMD NONE\n"
    now = int(time.time())
    z = q.get("z", "") if CMD_KEY and re.fullmatch(r"[0-9a-f]{16}", q.get("z", "")) else ""
    with _db_lock, db() as con:
        if "g" in q:
            change_answer(con, q, now)      # before the station is looked up: it may just have changed its number
        key = station_key(con, stn, profile)
        ver = q.get("v", "")
        if not re.fullmatch(r"[0-9A-Za-z.\-]{1,16}", ver):
            ver = ""
        row = con.execute("SELECT qsig, qkey FROM stations WHERE key=?", (key,)).fetchone()
        if row is None:
            return "CMD NONE\n"         # not on the page yet: its first check puts it there
        # AIO9 7.07: a signed question; a station that signed once must always sign (else: unsigned commands only)
        skey = signed_with(f"AIO9Q1|{stn}|{z}", q.get("h", ""), 16) if z else ""
        if skey and skey != CMD_KEY and row["qkey"] == key_mark(CMD_KEY):
            skey = ""                   # it has the new key: somebody else with the old one
        q_ok = bool(skey)
        skey = skey or CMD_KEY_OLD or CMD_KEY       # an unsigned question: firmware 7.06, from before the new key
        if not q_ok and (row["qsig"] or "h" in q):
            return "CMD NONE\n"         # not from the unit: nothing changed, nothing handed out
        if q_ok and not row["qsig"]:
            con.execute("UPDATE stations SET qsig=1 WHERE key=?", (key,))
        if q_ok and row["qkey"] != key_mark(skey):
            con.execute("UPDATE stations SET qkey=? WHERE key=?", (key_mark(skey), key))
        con.execute("UPDATE stations SET poll_at=?, poll_ver=?, poll_sg=? WHERE key=?", (now, ver, 1 if z else 0, key))
        if q_ok and HOURLY_RE.fullmatch(q.get("u", "")):
            con.execute("UPDATE stations SET hourly=?, hourly_at=? WHERE key=?", (q["u"], now, key))
        bad_ok = q.get("r") != "BADSIG" or not (q_ok or "gb" in q) or (
            CMD_KEY and hmac.compare_digest(q.get("gb", "").encode("utf-8", "replace"), cmd_sign(f"AIO9BAD1|{q.get('a', '')}", skey)[:32].encode()))
        if q_ok and ("sim" in q or "mob" in q):
            note_sim(con, key, q.get("sim", ""), q.get("mob", ""), "unit", now)
        if re.fullmatch(r"[0-9]{1,12}", q.get("a", "")) and "g" not in q and bad_ok:
            reply = {k: q[k] for k in CMD_FIELDS if k in q and HEALTH_VALUE.fullmatch(q[k])}
            # a signed command is done only by a signed answer
            con.execute("UPDATE commands SET state=?, done_at=?, reply=? WHERE id=? AND key=? AND state='wait' AND sent_at>0"
                        + (" AND arg=''" if q.get("r") != "BADSIG" else ""),
                        ("done" if q.get("r") == "OK" else "badsig" if q.get("r") == "BADSIG" else "unknown", now, json.dumps(reply, separators=(",", ":")), int(q["a"]), key))
        c = con.execute("SELECT id, cmd, arg, at FROM commands WHERE key=? AND state='wait' AND at>? AND sends<?"
                        + ("" if z else " AND arg=''") + " ORDER BY id LIMIT 1",
                        (key, now - CMD_EXPIRES_S, CMD_OFFERS)).fetchone()
        if c is None:
            return "CMD NONE\n"
        con.execute("UPDATE commands SET sent_at=?, sends=sends+1 WHERE id=?", (now, c["id"]))
        if c["arg"]:
            text = c["arg"]
            if c["cmd"] == "SET_TIME":
                text = "SET_TIME " + time.strftime("%Y%m%d%H%M%S", time.gmtime(time.time() + 19800 + 2))   # +2 s: on its way
            sig = cmd_sign(f"AIO9CMD1|{stn}|{z}|{c['id']}|{c['at']}|{text}", skey)
            return f"CMD {c['id']} SET {c['at']} {sig} {text}\n"
        return f"CMD {c['id']} {c['cmd']}\n"


def cmd_sign(text, key):
    return hmac.new(key.encode(), text.encode(), hashlib.sha256).hexdigest()


def signed_with(text, sig, n):
    """The key sig (its first n digits) was made with: the new one, the one before it, or ''."""
    for key in (CMD_KEY, CMD_KEY_OLD):
        if key and hmac.compare_digest(cmd_sign(text, key)[:n].encode(), sig.encode("utf-8", "replace")):
            return key
    return ""


def key_mark(key):
    """Says which key, without showing it."""
    return hashlib.sha256(b"mark|" + key.encode()).hexdigest()[:8] if key else ""


def change_answer(con, q, now):
    """A unit's signed answer to a command that changes something. Taken by the command's number alone (after SET_STN_ID
    the unit may have another number), and also when the office had cancelled it: the unit did it."""
    if not CMD_KEY or not re.fullmatch(r"[0-9]{1,12}", q.get("a", "")) or q.get("r") not in ("OK", "FAIL"):
        return
    c = con.execute("SELECT * FROM commands WHERE id=? AND arg<>'' AND state IN ('wait','cancel') AND sent_at>0", (int(q["a"]),)).fetchone()
    m = q.get("m", "")
    if c is None or not re.fullmatch(r"[ -~]{0,200}", m):
        return
    key = signed_with(f"AIO9ANS1|{c['id']}|{c['at']}|{q['r']}|{m}", q["g"], 32)
    had = con.execute("SELECT qkey FROM stations WHERE key=?", (c["key"],)).fetchone()
    if not key or (key != CMD_KEY and had and had["qkey"] == key_mark(CMD_KEY)):
        return
    con.execute("UPDATE commands SET state=?, done_at=?, reply=? WHERE id=?",
                ("done" if q["r"] == "OK" else "failed", now, json.dumps({"m": m}), c["id"]))
    if c["cmd"] == "SIM_NUMBER":       # "SIM 9480012345 (SIM|USSD|KEPT) ICCID 8991..."
        num = re.search(r"\bSIM ([0-9]{10}|[0-9]{13}) \((SIM|USSD|KEPT)\)", m)
        icc = re.search(r"\bICCID ([0-9]{18,22})\b", m)
        note_sim(con, c["key"], icc.group(1) if icc else "", num.group(1) if num else "",
                 {"KEPT": "unit"}.get(num.group(2), num.group(2)) if num else "", now)
    st = con.execute("SELECT shown_id, profile FROM stations WHERE key=?", (c["key"],)).fetchone()
    if st:
        add_event(con, st["shown_id"], f"Office command {CHANGES.get(c['cmd'], (c['cmd'],))[0]}: {m}", st["profile"])


def command_block(s):
    """Why this station can't take office commands, or ''."""
    if s["profile"] in DWLR_TYPES:
        return "Office commands are for AIO9 ESP32 and LPC stations, not for DWLR yet."
    lpc = s["profile"] in LPC_TYPES
    v = version_parts(cmd_version(s))
    if v and v[0] == "" and v[1] >= (CMD_FIRST_LPC if lpc else CMD_FIRST_FIRMWARE):
        return ""
    return f"Needs firmware {'7.07' if lpc else '7.06'} or later; this station runs {cmd_version(s) or 'an unknown version'}."


def change_block(s):
    """Why this station can't be sent a change, or ''."""
    if command_block(s):
        return command_block(s)
    if not CMD_KEY:
        return "The server has no signing key yet (LPCOTA_CMD_KEY in ota.env): see the README."
    if not s["poll_sg"]:
        return "The unit has not asked for signed commands yet: it does within an hour, or in the slot after a SEND STATUS."
    return ""


def resend_text(day, start, end):
    """The records from start to end (quarter hours; no end: the one at start; an end before start: the next day)."""
    try:
        a = datetime.datetime.strptime(f"{day} {start}", "%Y-%m-%d %H:%M")
        b = datetime.datetime.strptime(f"{day} {end or start}", "%Y-%m-%d %H:%M")
    except ValueError:
        return "", "Give the date and the time of the first record."
    if b < a:
        b += datetime.timedelta(days=1)
    if a.minute % 15 or b.minute % 15:
        return "", "Records are made at 00, 15, 30 and 45 minutes past the hour: give one of those times."
    if a > datetime.datetime(1970, 1, 1) + datetime.timedelta(seconds=time.time() + 19800):
        return "", "That time is still to come."
    return f"RESEND {a:%Y%m%d%H%M}" + (f" {b:%Y%m%d%H%M}" if b > a else ""), ""


def change_text(cmd, f, s):
    """(text to send, '') or ('', what is wrong with the form)."""
    v = {k: f.get(k, "").strip() for k in ("host", "port", "path", "key", "mode", "num", "id", "res", "date", "from", "to", "ussd")}
    host_ok = re.fullmatch(r"[A-Za-z0-9-]+(\.[A-Za-z0-9-]+)+", v["host"])
    port_ok = re.fullmatch(r"[0-9]{1,5}", v["port"] or "80") and 1 <= int(v["port"] or 80) <= 65535
    if cmd in ("STOP", "RESUME", "GET_NUM", "SET_TIME", "RESTART"):
        return cmd, ""
    if cmd == "SET_RF_RES":
        return (f"SET_RF_RES {v['res']}", "") if v["res"] in ("0.25", "0.5") else ("", "Choose the rain resolution.")
    if cmd == "RESEND":
        return resend_text(v["date"], v["from"], v["to"])
    if cmd == "SERVER_1_DEFAULT":
        return "SET_SERVER_1 OFF", ""
    if cmd == "SERVER_2_OFF":
        return "SET_SERVER_2 OFF", ""
    if cmd == "OTA_SERVER_DEFAULT":
        return "SET_OTA_SERVER OFF", ""
    if cmd in ("SET_SERVER_1", "SET_SERVER_2"):
        name = f"Server {cmd[-1]}"
        if not host_ok or len(v["host"]) > 60:
            return "", f"{name}: give a host name or address, without http://."
        if not port_ok:
            return "", f"{name}: the port is 1 to 65535."
        if not (cmd == "SET_SERVER_1" and not v["path"]) and not re.fullmatch(r"/[A-Za-z0-9._~/?&=%+-]{0,60}", v["path"]):
            return "", f"{name}: the path starts with / and has at most 61 characters."
        if not re.fullmatch(r"[A-Za-z0-9._-]{0,14}", v["key"]):
            return "", f"{name}: the key has at most 14 letters, digits, dots, hyphens or underscores."
        return f"{cmd} host={v['host']};port={v['port'] or 80}" + (f";path={v['path']}" if v["path"] else "") + (f";key={v['key']}" if v["key"] else ""), ""
    if cmd == "SET_SERVER_MODE":
        return (f"SET_SERVER_MODE {v['mode']}", "") if v["mode"] in ("0", "1", "2") else ("", "Choose which servers.")
    if cmd == "SIM_NUMBER":
        n = re.sub(r"[ +-]", "", v["num"])
        if n and not re.fullmatch(r"[0-9]{10,13}", n):
            return "", "Office number for the test SMS: 10 digits, or leave it empty."
        if v["ussd"] and not re.fullmatch(r"[*#][0-9*#]{1,18}#", v["ussd"]):
            return "", "USSD code: starts with * or #, ends with #, only digits, * and # (like *1#). Or leave it empty."
        return " ".join(x for x in ("SIM_NUMBER", n[-10:] if n else "", v["ussd"]) if x), ""
    if cmd in ("ADD_NUM", "DEL_NUM"):
        n = re.sub(r"[ +-]", "", v["num"])
        return (f"{cmd} {n[-10:]}", "") if re.fullmatch(r"[0-9]{10,13}", n) else ("", "Give the 10-digit phone number.")
    if cmd == "SET_OTA_SERVER":
        if not host_ok or len(v["host"]) > 43 or not port_ok:
            return "", "Office server: give a host name or address without http://, and a port 1 to 65535."
        return f"SET_OTA_SERVER {v['host']} {v['port'] or 80}", ""
    digits = 8 if s["profile"] in BIHAR_ESP or s["profile"] == 1 else 6       # 1: LPC Bihar
    if cmd == "SET_STN_ID":
        ok = re.fullmatch(r"[0-9]{1,%d}" % digits, v["id"]) and int(v["id"])
        return (f"SET_STN_ID {v['id']}", "") if ok else ("", f"The station ID is 1 to {digits} digits, not all 0.")
    if cmd == "ERASE_DATA":
        own = re.sub(r"[^0-9]", "", sid(s))     # the unit checks that this is its own number
        return (f"ERASE_DATA {int(own)}", "") if own and len(own) <= 8 else ("", "Not erased: this station has no number.")
    return "", "No such command."


def cmd_title(cmd):
    return (COMMANDS.get(cmd) or CHANGES.get(cmd) or (cmd,))[0]


def some_names(names, most=6):
    """'1981, 1982' or, for many, '40 stations'."""
    return ", ".join(names) if len(names) <= most else f"{len(names)} stations"


def send_command(cmd, f, keys):
    """Puts cmd in the queue of each station. Nothing is queued when the form is wrong. Returns the message for the page."""
    if cmd not in COMMANDS and cmd not in CHANGES:
        return "Not sent: choose a command."
    title, now = cmd_title(cmd), int(time.time())
    keys = list(dict.fromkeys(keys))
    todo, sent, already, cant, unset = [], [], [], [], []
    with _db_lock, db() as con:
        stations = [s for s in (con.execute("SELECT * FROM stations WHERE key=?", (k,)).fetchone() for k in keys) if s is not None]
        if not stations:
            return "Not sent: tick at least one station."
        if cmd in CMD_ONE and len(keys) != 1:
            return f"Not sent: {title} goes to one station at a time."
        if cmd in CMD_SURE and f.get("sure") != str(len(keys)):
            return f"Not sent: tick the box to confirm {title} for {_plural(len(keys), 'station')}."
        if cmd in CMD_ONE_NETWORK and len({network(s["profile"]) for s in stations}) > 1:
            return f"Not sent: {title} goes to stations of one network at a time (the ticked ones are on different networks)."
        for s in stations:
            why = command_block(s) if cmd in COMMANDS else change_block(s)
            if not why and cmd in CMD_NOT_LPC and s["profile"] in LPC_TYPES:
                why = f"LPC units don't have {title} yet."
            if why:
                cant.append((sid(s), why))
                continue
            text, wrong = ("", "") if cmd in COMMANDS else change_text(cmd, f, s)
            if wrong:
                return f"Not sent. {wrong}"
            if cmd == "SET_STN_ID":     # 18 Dec 2026: two units with one ID overwrite each other's records
                new = int(text.split()[1])
                for o in con.execute("SELECT * FROM stations WHERE key<>?", (s["key"],)):
                    d = re.sub(r"[^0-9]", "", sid(o))
                    if d and int(d) == new and o["profile"] in TYPES and network(o["profile"]) == network(s["profile"]):
                        return f"Not sent: station {sid(o)} already has the ID {new} on this network."
            todo.append((s, text))
        batch = con.execute("SELECT COALESCE(MAX(batch), 0) + 1 FROM commands").fetchone()[0]
        for s, text in todo:
            if con.execute("SELECT 1 FROM commands WHERE key=? AND cmd=? AND arg=? AND state='wait' AND at>? AND sends<?",
                           (s["key"], cmd, text, now - CMD_EXPIRES_S, CMD_OFFERS)).fetchone():
                already.append(sid(s))
                continue
            con.execute("INSERT INTO commands (key, cmd, at, arg, batch) VALUES (?,?,?,?,?)", (s["key"], cmd, now, text, batch))
            con.execute("DELETE FROM commands WHERE key=? AND id NOT IN (SELECT id FROM commands WHERE key=?"
                        " ORDER BY id DESC LIMIT ?)", (s["key"], s["key"], CMD_KEPT))
            if cmd in CHANGES:
                add_event(con, s["shown_id"], f"Office: {title} asked for", s["profile"])
            sent.append(sid(s))
            if cmd == "UPDATE" and target_build(con, s) is None:
                unset.append(sid(s))
    parts = []
    if sent:
        parts.append(f"{title}: waiting for {some_names(sent)}. Normally within the hour.")
    if unset:
        parts.append(f"No update is set for {some_names(unset)}: choose one first, or the check finds nothing.")
    if already:
        parts.append(f"{'Already' if sent else 'Not sent again: already'} waiting for {some_names(already)}.")
    if cant:
        parts.append(f"{'Skipped' if sent or already else 'Not sent to'} {some_names([n for n, _ in cant])}. {cant[0][1]}")
    return " ".join(parts)


def cancel_commands(f):
    """Cancels one command (id) or all of one Send that still wait (batch)."""
    col = "id" if re.fullmatch(r"[0-9]{1,12}", f.get("id", "")) else "batch"
    v = f.get(col, "")
    if not re.fullmatch(r"[1-9][0-9]{0,11}", v):
        return "Not cancelled: no such command."
    with _db_lock, db() as con:
        gone = con.execute(f"SELECT COUNT(*) FROM commands WHERE {col}=? AND state='wait' AND arg<>'' AND sent_at>0", (int(v),)).fetchone()[0]
        n = con.execute(f"UPDATE commands SET state='cancel' WHERE {col}=? AND state='wait'", (int(v),)).rowcount
    if not n:
        return "Not cancelled: answered already."
    return (f"Cancelled for {_plural(n, 'station')}." if col == "batch" else "Command cancelled.") + (
        f" It was sent already to {_plural(gone, 'station')}: the unit may have done it." if gone else "")


def unit_piece(q):
    """Returns (status, body)."""
    stn = q.get("id", "")
    file_crc = q.get("c", "").upper()
    try:
        off, n = int(q.get("o", "")), int(q.get("n", ""))
    except ValueError:
        return 400, b"OTA BAD\n"
    if not re.fullmatch(r"[0-9A-F]{8}", file_crc) or not 0 <= off <= MAX_UPLOAD or n < 1 or n > MAX_PIECE:
        return 400, b"OTA BAD\n"
    img = None
    with db() as con:
        build = con.execute("SELECT * FROM builds WHERE file_crc=?", (file_crc,)).fetchone()
        if build is None:
            build, img = lpc_bin_build(con, file_crc)    # LPC 7.03: the binary image, for a unit with no card
    if build is None:
        return 404, b"OTA GONE\n"
    if img is not None:
        piece = img[off:off + n]
    else:
        try:
            with open(build_file(build["id"], build["profile"]), "rb") as f:
                f.seek(off)
                piece = f.read(n)
        except OSError:
            return 404, b"OTA GONE\n"
    if not piece:
        return 416, b"OTA END\n"
    # Progress is kept against the .hex size, so the page's percentages hold for the binary too
    got = off + len(piece) if img is None else (off + len(piece)) * build["size"] // len(img)
    with _db_lock, db() as con:
        col = "ctrl_result" if build["profile"] == CTRL_PROFILE else "result"
        key = piece_key(con, stn, build)
        st = con.execute("SELECT shown_id, progress FROM stations WHERE key=?", (key,)).fetchone()
        con.execute(f"UPDATE stations SET progress=?, {col}=? WHERE key=?",
                    (got, f"downloading: {100 * got // build['size']}%", key))
        if st is not None:
            what = ("CTRL " if build["profile"] == CTRL_PROFILE else "") + build["version"]
            if off == 0 and (st["progress"] or 0) <= len(piece):     # not a first piece fetched again
                add_event(con, st["shown_id"], f"Download of {what} started")
            if got >= build["size"] > (st["progress"] or 0):
                add_event(con, st["shown_id"], f"Downloaded all of {what} ({build['size'] // 1024} KB): installs when the slot ends")
    if build["profile"] != CTRL_PROFILE:
        note_piece(key, got)
    return 200, b"@%08X\n" % (zlib.crc32(piece) & 0xFFFFFFFF) + piece


# ---------------------------------------------------------------- office login and password

SESSIONS = {}
FAILED_LOGINS = {}
# 18 Dec 2026: every form that changes something carries a token made from the login session, so a page on another
# site can't post to this one for somebody logged in (the cookie's SameSite=Strict is the first guard)
FORM_KEY = secrets.token_bytes(32)


def form_token(session):
    return hmac.new(FORM_KEY, session.encode(), hashlib.sha256).hexdigest()[:32]
PBKDF2_ROUNDS = 200_000


def get_setting(key):
    with db() as con:
        row = con.execute("SELECT value FROM settings WHERE key=?", (key,)).fetchone()
    return row["value"] if row else None


def hash_password(pw):
    salt = secrets.token_hex(16)
    digest = hashlib.pbkdf2_hmac("sha256", pw.encode(), bytes.fromhex(salt), PBKDF2_ROUNDS).hex()
    return f"pbkdf2${PBKDF2_ROUNDS}${salt}${digest}"


def password_ok(user, pw):
    """The password set on the Password tab, or the one in ota.env while none has been set there."""
    if not hmac.compare_digest(user.encode(), ADMIN_USER.encode()):
        return False
    stored = get_setting("admin_pw")
    if stored:
        try:
            _, rounds, salt, digest = stored.split("$")
            test = hashlib.pbkdf2_hmac("sha256", pw.encode(), bytes.fromhex(salt), int(rounds)).hex()
        except ValueError:
            return False
        return hmac.compare_digest(test, digest)
    return bool(ADMIN_PASSWORD) and hmac.compare_digest(
        hashlib.sha256(pw.encode()).digest(), hashlib.sha256(ADMIN_PASSWORD.encode()).digest())


# ---------------------------------------------------------------- office pages

PAGE_CSS = """
:root{color-scheme:light;--bg:#f4f6f9;--card:#fff;--ink:#101828;--ink2:#344054;--mute:#667085;--line:#e4e7ec;--line2:#d0d5dd;--soft:#f9fafb;--acc:#2558d6;--acc-ink:#fff;--acc-soft:#eaf0fd;
--ok:#067647;--ok-bg:#ecfdf3;--bad:#c01e14;--bad-bg:#fef3f2;--wait:#b54708;--wait-bg:#fffaeb;--busy:#175cd3;--busy-bg:#eff8ff;--off-bg:#f2f4f7;
--esp:#0e7a63;--lpc:#3e4fa3;--dwlr:#a15c12;--s1:#2a78d6;--s2:#eb6834;--s3:#1baf7a;--shadow:0 1px 2px rgba(16,24,40,.05);--r:12px}
@media (prefers-color-scheme: dark){:root:not([data-theme=light]){color-scheme:dark;--bg:#0c1016;--card:#141a23;--ink:#eef1f5;--ink2:#c9d0da;--mute:#97a1b0;--line:#252e3b;--line2:#323d4d;--soft:#19212c;--acc:#6aa1ff;--acc-ink:#0b1220;--acc-soft:#17284a;
--ok:#47cd89;--ok-bg:#0f2c1d;--bad:#f97066;--bad-bg:#371614;--wait:#fdb022;--wait-bg:#33250b;--busy:#84adff;--busy-bg:#14264a;--off-bg:#1f2732;
--esp:#16967a;--lpc:#5b6cc4;--dwlr:#c07424;--s1:#3987e5;--s2:#d95926;--s3:#199e70;--shadow:none}}
:root[data-theme=dark]{color-scheme:dark;--bg:#0c1016;--card:#141a23;--ink:#eef1f5;--ink2:#c9d0da;--mute:#97a1b0;--line:#252e3b;--line2:#323d4d;--soft:#19212c;--acc:#6aa1ff;--acc-ink:#0b1220;--acc-soft:#17284a;
--ok:#47cd89;--ok-bg:#0f2c1d;--bad:#f97066;--bad-bg:#371614;--wait:#fdb022;--wait-bg:#33250b;--busy:#84adff;--busy-bg:#14264a;--off-bg:#1f2732;
--esp:#16967a;--lpc:#5b6cc4;--dwlr:#c07424;--s1:#3987e5;--s2:#d95926;--s3:#199e70;--shadow:none}
*{box-sizing:border-box}[hidden]{display:none!important}
body{margin:0;background:var(--bg);color:var(--ink);font:14px/1.5 Inter,system-ui,-apple-system,"Segoe UI",Roboto,sans-serif;-webkit-font-smoothing:antialiased;font-feature-settings:"tnum" 1}
/* App bar: brand, tabs and account on one line */
header{background:var(--card);border-bottom:1px solid var(--line);position:sticky;top:0;z-index:5}
/* 18 Dec 2026 (user): two thin rows. Brand, search and account on top; the station groups on their own line below,
   so no group is pushed out of sight however many buttons the top row has */
.top{max-width:1200px;margin:0 auto;padding:0 24px;display:flex;flex-wrap:wrap;align-items:center;gap:0 16px}
.top>.brand{flex:1;min-width:0;height:52px}
.brand{display:flex;align-items:center;gap:10px;text-decoration:none;color:var(--ink);flex:none}
.brand .mark{width:30px;height:30px;border-radius:8px;background:linear-gradient(135deg,var(--acc),var(--esp));color:#fff;display:grid;place-items:center;font-weight:800;font-size:11px;letter-spacing:.04em}
.brand b{font-size:15px;display:block;line-height:1.15;letter-spacing:-.01em}.brand small{color:var(--mute);font-size:12px;display:block;line-height:1.2}
/* Top menu: the station groups */
nav.groups{order:3;flex-basis:100%;display:flex;gap:4px;height:42px;overflow-x:auto;scrollbar-width:none;min-width:0;
margin:0 -12px;padding:0;box-shadow:0 -1px 0 var(--line)}nav.groups::-webkit-scrollbar{display:none}
.gtab{display:flex;align-items:center;gap:7px;padding:0 12px;color:var(--mute);text-decoration:none;border-bottom:2px solid transparent;margin-bottom:-1px;white-space:nowrap;font-weight:600;font-size:14px}
.gtab:hover{color:var(--ink);background:var(--soft)}.gtab.on{color:var(--ink)}
.gtab .sw{width:9px;height:9px;border-radius:3px;background:var(--mute);flex:none}
.gtab.lpc1768 .sw{background:var(--lpc)}.gtab.esp32 .sw{background:var(--esp)}.gtab.dwlr .sw{background:var(--dwlr)}
.gtab.on.lpc1768{border-bottom-color:var(--lpc)}.gtab.on.esp32{border-bottom-color:var(--esp)}.gtab.on.dwlr{border-bottom-color:var(--dwlr)}
.topr{display:flex;align-items:center;gap:10px;flex:none}
.top .out{color:var(--ink2);text-decoration:none;font-size:13px;font-weight:600;padding:6px 12px;border:1px solid var(--line2);border-radius:8px;white-space:nowrap}
.top .out:hover{background:var(--soft)}.top button.out{height:auto;line-height:1.5}
.find input{height:32px;width:150px;font-size:13px}@media (max-width:760px){.find input{width:110px}}
label.tick.sure{border-color:var(--wait);background:var(--wait-bg)}.top .out.on{background:var(--acc-soft);border-color:var(--acc);color:var(--acc)}
.theme{display:inline-flex;border:1px solid var(--line2);border-radius:8px;overflow:hidden}
.theme button{background:var(--card);color:var(--mute);border:0;border-radius:0;padding:5px 10px;font-size:12px;font-weight:600;height:auto}
.theme button+button{border-left:1px solid var(--line2)}.theme button.on{background:var(--acc-soft);color:var(--acc)}
main{max-width:1200px;margin:0 auto;padding:24px}
/* Cards and text */
.card{background:var(--card);border:1px solid var(--line);border-radius:var(--r);padding:20px 22px;margin-bottom:16px;box-shadow:var(--shadow);min-width:0}
h2{margin:0 0 4px;font-size:15px;font-weight:700;letter-spacing:-.005em}.hint{margin:0 0 14px;color:var(--mute);font-size:13.5px;max-width:860px}
.head{display:flex;justify-content:space-between;align-items:center;gap:12px;flex-wrap:wrap;margin-bottom:14px}.head h2{margin:0}
.msg{padding:12px 16px;border-radius:10px;margin-bottom:16px;background:var(--busy-bg);color:var(--ink);border:1px solid var(--line);border-left:4px solid var(--busy)}
.msg.bad{background:var(--bad-bg);border-left-color:var(--bad)}
.mute{color:var(--mute)}.okt{color:var(--ok)}.badt{color:var(--bad)}.waitt{color:var(--wait)}
a{color:var(--acc)}code,.crc{font:12px ui-monospace,SFMono-Regular,Menlo,Consolas,monospace;color:var(--mute)}
/* Controls */
input,select,button{font:inherit;font-size:14px;height:36px;padding:0 12px;border:1px solid var(--line2);border-radius:8px;background:var(--card);color:var(--ink);max-width:100%}
input[type=checkbox],input[type=radio]{height:auto;padding:0;accent-color:var(--acc)}input[type=file]{height:auto;padding:6px}
input:focus,select:focus,button:focus-visible{outline:3px solid var(--acc-soft);outline-offset:0;border-color:var(--acc)}
button{background:var(--acc);color:var(--acc-ink);border-color:var(--acc);cursor:pointer;font-weight:600;white-space:nowrap}
button:hover{filter:brightness(1.08)}
button.plain{background:var(--card);color:var(--ink2);border-color:var(--line2)}button.plain:hover{background:var(--soft);filter:none}
button.del{background:var(--card);color:var(--bad);border-color:var(--line2)}button.del:hover{background:var(--bad-bg);border-color:var(--bad);filter:none}
button.small{height:28px;padding:0 10px;font-size:12.5px}
label.f{display:block;font-weight:600;margin:14px 0 6px;font-size:13px;color:var(--ink2)}label.f:first-child{margin-top:0}
.stack{display:flex;flex-direction:column;gap:16px}.row{display:flex;gap:8px;flex-wrap:wrap;align-items:center}
.upd{display:flex;align-items:center;gap:8px;flex-wrap:wrap}.rowact{margin:0}
.pw input{width:100%;max-width:340px}
details summary{cursor:pointer;color:var(--acc);font-size:13.5px;font-weight:600}
/* Commands: the form and the history */
.cstep{margin:0 0 8px}.cf{border:0;margin:12px 0 0;padding:0;display:flex;gap:12px;flex-wrap:wrap}.cf label{display:flex;flex-direction:column;gap:4px;font-size:12.5px;font-weight:600;color:var(--ink2)}
#ccmd{min-width:280px}.cpick{max-height:340px;overflow:auto;border:1px solid var(--line);border-radius:10px;margin-top:10px}.cpick th{position:sticky;top:0;z-index:1;border-top:0}
.cpick td{padding:7px 12px}.crow label{cursor:pointer}.crow.cant td{color:var(--mute);background:var(--soft)}button:disabled{opacity:.5;cursor:not-allowed;filter:none}
button.danger{background:var(--bad);border-color:var(--bad);color:#fff}#csurebox{align-self:flex-start}
.cl{border-top:1px solid var(--line);padding:11px 0}.cl:first-child{border-top:0}.clh{display:grid;grid-template-columns:minmax(150px,1fr) 120px 270px 170px 120px;gap:12px;align-items:center}
.clh>.pill{justify-self:start}.clt .sub{white-space:normal;overflow-wrap:anywhere}.cls{font-weight:600;text-decoration:none}.clw{font-size:12.5px}.cla{justify-self:end}.clp{display:flex;gap:6px;flex-wrap:wrap}
.clo{justify-self:start}.clo i{font-style:normal}.clr{margin-top:5px;font-size:13.5px;color:var(--ink2);overflow-wrap:anywhere}.clr .nw{white-space:nowrap}
.clb{max-height:360px;overflow:auto;border:1px solid var(--line);border-radius:10px;margin-top:10px}.clb td{padding:7px 12px}.pager{justify-content:center;padding-top:12px;border-top:1px solid var(--line)}
#commands .clh{grid-template-columns:minmax(150px,1fr) minmax(150px,auto) 190px 80px}
@media (max-width:860px){.clh,#commands .clh{display:flex;flex-wrap:wrap;gap:6px 12px}.clt{flex-basis:100%}#ccmd{min-width:0;width:100%}}
/* Whole-type banner */
.banner{display:flex;justify-content:space-between;align-items:center;gap:16px;flex-wrap:wrap;padding:14px 18px;margin:0 0 16px;
border:1px solid var(--line);border-left:4px solid var(--wait);background:var(--wait-bg);border-radius:var(--r)}
.banner>div{flex:1 1 380px;min-width:0}.banner b{display:block;font-size:14px}.banner span{color:var(--ink2);font-size:13.5px}.banner span b{display:inline;color:var(--ink)}
.banner form{margin:0}
.card.danger{border-color:var(--line)}.card.danger .head{align-items:center;gap:16px;flex-wrap:wrap;margin:0}.card.danger .head>div{flex:1 1 420px}
/* Status pills and progress */
.pill{display:inline-flex;align-items:center;gap:6px;padding:2px 10px;border-radius:999px;font-size:12.5px;font-weight:600;white-space:nowrap;line-height:20px;border:1px solid transparent}
.pill::before{content:"";width:6px;height:6px;border-radius:50%;background:currentColor;flex:none}
.pill.ok{background:var(--ok-bg);color:var(--ok)}.pill.bad{background:var(--bad-bg);color:var(--bad)}
.pill.wait{background:var(--wait-bg);color:var(--wait)}.pill.busy{background:var(--busy-bg);color:var(--busy)}
.pill.off{background:var(--off-bg);color:var(--mute)}
td .pill{margin:1px 0}
.bar{height:6px;background:var(--off-bg);border-radius:99px;overflow:hidden;margin-top:8px;min-width:150px}
.bar i{display:block;height:100%;background:var(--busy);border-radius:99px;transition:width .8s ease}
.bar.live i{background-image:linear-gradient(45deg,rgba(255,255,255,.28) 25%,transparent 25%,transparent 50%,rgba(255,255,255,.28) 50%,rgba(255,255,255,.28) 75%,transparent 75%);background-size:16px 16px;animation:stripes 1s linear infinite}
@keyframes stripes{to{background-position:16px 0}}
.bar.big{height:10px;min-width:0;flex:1;margin:0}
.prog{display:flex;align-items:center;gap:12px;margin:12px 0 4px}.prog .js-pct{font-weight:700;min-width:44px;text-align:right}
.sub{color:var(--mute);font-size:12px;margin-top:3px;white-space:nowrap}
/* Tick boxes */
.ticks{display:flex;flex-wrap:wrap;gap:8px}
.tick{display:flex;align-items:center;gap:9px;padding:7px 12px;border:1px solid var(--line2);border-radius:8px;cursor:pointer;background:var(--card);max-width:100%;font-size:13.5px}
.tick:hover{border-color:var(--acc)}.tick:has(input:checked){border-color:var(--acc);background:var(--acc-soft)}
.tick input{margin:0;width:16px;height:16px}.tick span{min-width:0;overflow-wrap:anywhere}.tick.hide{display:none}
/* Tables */
.scroll{overflow-x:auto;margin:0 -22px;padding:0 22px}table{border-collapse:collapse;width:100%;font-size:13.5px}
th,td{text-align:left;padding:10px 12px;border-bottom:1px solid var(--line);vertical-align:top}
th{color:var(--mute);font-weight:600;font-size:11.5px;text-transform:uppercase;letter-spacing:.05em;white-space:nowrap;background:var(--soft);border-top:1px solid var(--line)}
th:first-child,td:first-child{padding-left:14px}
tr:last-child td{border-bottom:0}table.list tr:hover td{background:var(--soft)}
table.list td{vertical-align:middle}td.nw{white-space:nowrap}td.seen{min-width:118px}
td a{text-decoration:none;font-weight:600}td a:hover{text-decoration:underline}
.steps{margin:0 0 14px;padding-left:20px;color:var(--ink2);font-size:13.5px}.steps li{margin:3px 0}
/* Login */
.login{max-width:380px;margin:14vh auto;padding:28px}.login input{width:100%;margin-bottom:10px}.login button{width:100%;height:40px}
.login .brand{margin-bottom:18px}
/* Board and station type switch (type_bar) */
.ct{display:inline-block;min-width:20px;padding:0 6px;border-radius:999px;background:var(--off-bg);color:var(--ink2);font-size:12px;font-weight:600;line-height:19px;text-align:center}
.topt.on>.ct{background:rgba(255,255,255,.22);color:inherit}.gtab.on>.ct{background:var(--acc-soft);color:var(--acc)}
.flag{display:inline-block;min-width:19px;padding:0 5px;border-radius:999px;background:var(--bad);color:#fff;font-size:11.5px;font-weight:700;line-height:19px;text-align:center;margin-left:-3px}
.types{display:flex;gap:10px;flex-wrap:nowrap;overflow-x:auto;scrollbar-width:thin;padding-bottom:2px;margin:0 0 18px}
.tgrp{display:flex;align-items:center;flex:none;background:var(--card);border:1px solid var(--line);border-radius:10px;padding:3px;gap:2px}
.tbase{padding:0 8px 0 9px;font-size:11.5px;font-weight:700;color:var(--mute);text-transform:uppercase;letter-spacing:.05em;white-space:nowrap}
.topt{display:flex;align-items:center;gap:7px;padding:5px 11px;border-radius:7px;color:var(--ink2);text-decoration:none;font-weight:600;font-size:13px;white-space:nowrap}
.topt:hover{background:var(--soft)}.topt.on{background:var(--acc);color:var(--acc-ink)}.topt.on .flag{box-shadow:0 0 0 2px var(--acc)}
.here{display:flex;align-items:center;gap:10px;flex-wrap:wrap;margin:0 0 6px}
/* A type's sections: Stations, Firmware files, History */
nav.sect{display:flex;gap:4px;border-bottom:1px solid var(--line2);margin:0 0 18px;overflow-x:auto;scrollbar-width:none}nav.sect::-webkit-scrollbar{display:none}
nav.sect a{display:flex;align-items:center;gap:7px;padding:10px 14px;color:var(--mute);text-decoration:none;font-weight:600;font-size:14px;border-bottom:2px solid transparent;margin-bottom:-1px;white-space:nowrap}
nav.sect a:hover{color:var(--ink)}nav.sect a.on{color:var(--acc);border-bottom-color:var(--acc)}nav.sect a.on .ct{background:var(--acc-soft);color:var(--acc)}
.here h1{margin:0;font-size:22px;font-weight:700;letter-spacing:-.015em}.here .mute{font-size:14px}
.fam{display:inline-block;padding:2px 8px;border-radius:6px;font-size:11px;font-weight:700;letter-spacing:.05em;background:var(--line);color:var(--ink);vertical-align:middle;white-space:nowrap}
.fam.esp32{background:var(--esp);color:#fff}.fam.dwlr{background:var(--dwlr);color:#fff}.fam.lpc1768{background:var(--lpc);color:#fff}
.dot{display:inline-block;width:8px;height:8px;border-radius:50%;margin-right:9px;background:var(--ok);vertical-align:middle;box-shadow:0 0 0 3px var(--ok-bg)}
.dot.bad{background:var(--bad);box-shadow:0 0 0 3px var(--bad-bg)}.dot.wait{background:var(--wait);box-shadow:0 0 0 3px var(--wait-bg)}
.kv{display:grid;grid-template-columns:repeat(auto-fill,minmax(210px,1fr));gap:16px 24px}
.kv>div{display:flex;flex-direction:column;gap:3px;min-width:0}.kv>div>span:first-child{color:var(--mute);font-size:11.5px;text-transform:uppercase;letter-spacing:.05em;font-weight:600}
/* Summary tiles */
.tiles{display:grid;grid-template-columns:repeat(4,1fr);gap:12px;margin:0 0 16px}
.tile{background:var(--card);border:1px solid var(--line);border-radius:var(--r);padding:14px 18px;box-shadow:var(--shadow);position:relative;overflow:hidden}
.tile::before{content:"";position:absolute;left:0;top:0;bottom:0;width:3px;background:var(--line2)}
.tile span{display:block;color:var(--mute);font-size:12px;font-weight:600}
.tile b{display:block;font-size:26px;line-height:1.2;font-weight:700;letter-spacing:-.02em;margin-top:2px}
.tile.look::before{background:var(--bad)}.tile.busy::before{background:var(--busy)}.tile.ok::before{background:var(--ok)}
.tile.look b{color:var(--bad)}.tile.busy b{color:var(--busy)}.tile.ok b{color:var(--ok)}
a.tile{color:inherit;text-decoration:none;cursor:pointer;transition:border-color .12s,box-shadow .12s}
a.tile:hover{border-color:var(--acc)}a.tile.on{border-color:var(--acc);box-shadow:0 0 0 2px var(--acc-soft)}
a.tile small{display:block;color:var(--mute);font-size:11px;margin-top:2px}
.why{display:flex;flex-wrap:wrap;gap:6px;margin:0 0 12px}
.live-tag{display:inline-flex;align-items:center;gap:6px;font-size:12px;color:var(--mute);font-weight:600}
.live-tag i{width:7px;height:7px;border-radius:50%;background:var(--mute)}
.live-tag.on{color:var(--busy)}.live-tag.on i{background:var(--busy);animation:pulse 1.4s ease-in-out infinite}
@keyframes pulse{50%{opacity:.25}}
/* Update steps */
.steps-bar{list-style:none;display:flex;margin:18px 0 10px;padding:0}
.steps-bar li{flex:1;position:relative;text-align:center;font-size:12.5px;color:var(--mute);font-weight:600}
.steps-bar li::before{content:"";position:absolute;top:13px;left:-50%;width:100%;height:2px;background:var(--line);z-index:0}
.steps-bar li:first-child::before{display:none}
.steps-bar .num{position:relative;z-index:1;display:grid;place-items:center;width:28px;height:28px;margin:0 auto 6px;border-radius:50%;background:var(--card);border:2px solid var(--line2);font-size:12px}
.steps-bar li.done{color:var(--ink)}.steps-bar li.done .num{background:var(--ok);border-color:var(--ok);color:#fff;font-size:0}
.steps-bar li.done .num::after{content:"✓";font-size:13px}.steps-bar li.done::before,.steps-bar li.now::before,.steps-bar li.fail::before{background:var(--ok)}
.steps-bar li.now{color:var(--busy)}.steps-bar li.now .num{border-color:var(--busy);color:var(--busy);box-shadow:0 0 0 4px var(--busy-bg)}
.steps-bar li.fail{color:var(--bad)}.steps-bar li.fail .num{background:var(--bad);border-color:var(--bad);color:#fff}
/* Station page */
.hero{display:flex;justify-content:space-between;align-items:flex-start;gap:12px;flex-wrap:wrap}
.hero h1{margin:0;font-size:24px;letter-spacing:-.015em;display:flex;align-items:center;gap:10px;flex-wrap:wrap}
.back{display:inline-flex;align-items:center;gap:4px;margin:0 0 14px;text-decoration:none;font-weight:600;font-size:13.5px;color:var(--mute)}.back:hover{color:var(--acc)}
@media (max-width:980px){.brand small{display:none}}
@media (max-width:760px){
.top{padding:8px 14px 0;gap:8px 10px}.top>.brand{height:auto;flex:1 1 auto}
.topr{gap:6px;flex-wrap:wrap;padding-bottom:8px;flex:1 1 100%;min-width:0}.topr .find{flex:1 1 140px;order:-1}.topr .find input{width:100%}
nav.groups{margin:0 -14px;padding:0 6px}
.theme button{padding:4px 7px;font-size:11.5px}.top .out{padding:5px 9px;font-size:12.5px}
main{padding:14px}.card{padding:16px}.scroll{margin:0 -16px;padding:0 16px}
.tiles{grid-template-columns:repeat(2,1fr);gap:10px}.tile{padding:12px 14px}.tile b{font-size:22px}
.gtab{padding:0 10px}.here h1{font-size:19px}
.steps-bar .lbl{font-size:11px}}
/* 18 Dec 2026 (user): phones. Lists become one card per station; each value has its column name; nothing wider than the screen */
@media (max-width:640px){
html,body{overflow-x:hidden}main{padding:12px}.card{padding:14px;border-radius:10px}
.scroll{margin:0;padding:0}
table.list,table.list tbody,table.list tr,table.list td{display:block;width:100%}
table.list tr:has(th){display:none}
table.list tr{border:1px solid var(--line);border-radius:10px;padding:8px 12px;margin:0 0 10px;background:var(--card)}
table.list tr:hover td{background:none}
table.list td{border:0;padding:5px 0;display:flex;justify-content:space-between;align-items:center;gap:12px;text-align:right;min-width:0}
table.list td>*{min-width:0}
table.list td[data-label]::before{content:attr(data-label);color:var(--mute);font-size:11px;font-weight:600;text-transform:uppercase;
letter-spacing:.04em;text-align:left;flex:none}
table.list td:first-child{font-size:15px;padding-bottom:7px;margin-bottom:3px;border-bottom:1px solid var(--line);justify-content:flex-start;text-align:left}
table.list td:first-child::before{display:none}
td.seen{min-width:0}.sub{white-space:normal}
.here h1{font-size:18px}.hero h1{font-size:20px}.tiles{gap:8px}.tile b{font-size:20px}
.row>input,.row>select{flex:1 1 0;min-width:0}input,select{max-width:100%}#ccmd{width:100%}
.kv{grid-template-columns:1fr 1fr;gap:12px}
/* the three station groups side by side, each in its own third (names wrap), so none is out of sight */
nav.groups{display:grid;grid-template-columns:repeat(3,1fr);height:auto;gap:0;overflow:visible}
.gtab{white-space:normal;flex-direction:column;justify-content:center;text-align:center;gap:3px;padding:8px 4px;font-size:12.5px;line-height:1.25}
.gtab .sw{display:none}
.types{flex-wrap:wrap}
/* a value and its small second line stay together on the right */
table.list td{justify-content:flex-end}table.list td[data-label]::before{margin-right:auto}
/* the command station picker: the tick beside the station, not on a line of its own */
.cpick table.list tr{display:grid;grid-template-columns:30px 1fr;column-gap:6px}
.cpick table.list td:first-child{grid-row:1 / span 9;border:0;margin:0;padding:6px 0;justify-content:flex-start;align-items:flex-start}
.cpick table.list tr:has(th){display:none}
}
"""

# 23 Nov 2026 (user): the top menu is the three station groups; inside a group, the type and then its sections
SECTIONS = [("stations", "Stations"), ("firmware", "Firmware files"), ("history", "History")]


def esc(v):
    return html.escape(str(v if v is not None else ""))


def version_parts(v):
    """'DWLR-D15-S.31' -> ('DWLR-D15-S.', (31,), ''), '6.56c' -> ('', (6, 56), 'c'); None if no number at the end."""
    m = re.fullmatch(r"(.*?)(\d+(?:\.\d+)*)([a-z]?)", (v or "").strip())
    return (m.group(1), tuple(int(x) for x in m.group(2).split(".")), m.group(3)) if m else None


def version_not_newer(target, running):
    """'older' / 'same' when the target is not a newer release of the same line than the unit runs, else ''.
    Different lines (S. vs K.) or names that can't be read give '', so nothing is held back by a name the
    office can't compare. (The exact running build never gets here: that is 'running the target'.)"""
    a, b = version_parts(target), version_parts(running)
    if not (a and b and a[0] == b[0]):
        return ""
    return "older" if (a[1], a[2]) < (b[1], b[2]) else "same" if (a[1], a[2]) == (b[1], b[2]) else ""


def fw_change_text(s):
    """26 Nov 2026: the station's latest firmware change as the office saw it (HTML)."""
    if not s["fw_at"]:
        return "<span class='mute'>not seen by the office (it already ran this firmware at its first check)</span>"
    how = "by OTA" if s["fw_how"] == "OTA" else "not by OTA: SD card or USB"
    return (f"{esc(when(s['fw_at']))} · <b>{how}</b>"
            + (f"<br><span class='mute'>before: {esc(s['fw_from'])}. The time is the unit's first check on the new "
               f"firmware.</span>" if s["fw_from"] else ""))


def when(ts):
    if not ts:
        return "never"
    age = int(time.time()) - ts
    text = time.strftime("%d %b %H:%M", time.localtime(ts))
    if age < 60:
        return f"{text} (just now)"
    if age < 3600:
        return f"{text} ({age // 60} min ago)"
    if age < 172800:
        return f"{text} ({age // 3600} h ago)"
    return f"{text} ({age // 86400} days ago)"


TYPED_TABS = ("stations", "firmware", "history")


def nav_counts():
    """Per type: stations, stations that need a look, firmware files; and the types with a station or a file."""
    with db() as con:
        stations = con.execute("SELECT * FROM stations").fetchall()
        builds = con.execute("SELECT profile FROM builds").fetchall()
    counts = type_counts(stations)
    flagged = {p: 0 for p in TYPES}
    for st in stations:
        if st["profile"] in flagged and needs_action(attention(st, health_of(st))):
            flagged[st["profile"]] += 1
    files = {p: 0 for p in TYPES}
    files[CTRL_PROFILE] = 0
    for b in builds:
        if b["profile"] in files:
            files[b["profile"]] += 1
    used = {st["profile"] for st in stations} | {b["profile"] for b in builds}
    return {"counts": counts, "flagged": flagged, "files": files, "used": used}


def _plural(n, word):
    return f"{n} {word}{'' if n == 1 else 's'}"


def _flag(n):
    return (f"<span class='flag' title='{_plural(n, 'station')} need{'s' if n == 1 else ''} action'>{n}</span>"
            if n else "")


def group_nav(tab, ptype, nc):
    """The top menu: the three station groups, each with its station count and (red) how many need a look.
    A group keeps the section (Stations, Firmware files, History) that is open."""
    counts, flagged, used = nc["counts"], nc["flagged"], nc["used"]
    sect = tab if tab in TYPED_TABS else "stations"
    out = []
    for name, cls, group in GROUPS:
        n = sum(counts[p] for p in group)
        bad = sum(flagged[p] for p in group)
        on = ptype in group
        first = max(group, key=lambda p: (counts[p], p in used, -p))
        out.append(f"<a href='/?tab={sect}&type={ptype if on else first}' class='gtab {cls}{' on' if on else ''}'"
                   f" title='{esc(name)}: {_plural(n, 'station')}" + (f", {bad} need action" if bad else "") + "'>"
                   f"<i class='sw'></i>{esc(name)}<span class='ct'>{n}</span>{_flag(bad)}</a>")
    return "".join(out)


def type_bar(tab, ptype, nc):
    """Inside a group: which station type (one line; ESP32 types grouped by station type with the display
    variants side by side, "KSNDMC TRG  Nuvoton 2  Matrix 1"; it scrolls sideways when narrow), then the
    chosen type's sections: Stations, Firmware files, History."""
    counts, flagged, used, files = nc["counts"], nc["flagged"], nc["used"], nc["files"]
    cur = group_of(ptype)

    def opt(text, p):
        return (f"<a href='/?tab={tab}&type={p}' class='topt{' on' if p == ptype else ''}'"
                f" title='{esc(TYPES[p])}: {_plural(counts[p], 'station')}"
                + (f", {flagged[p]} need action" if flagged[p] else "") + f"'>{esc(text)}"
                f"<span class='ct'>{counts[p]}</span>{_flag(flagged[p])}</a>")

    bases = {}      # station type -> [(display variant or "", type number)], in GROUPS order
    for p in cur[2]:
        if cur[2] is AIO9_TYPES and p not in used and p != ptype:
            continue    # an AIO9 type shows once it has a station or a build
        base, _, variant = type_label(p).partition(" · ")
        bases.setdefault(base, []).append((variant, p))
    tgroups = []
    for base, items in bases.items():
        if len(items) == 1 and not items[0][0]:
            tgroups.append(f"<div class='tgrp'>{opt(base, items[0][1])}</div>")
        else:
            tgroups.append(f"<div class='tgrp'><span class='tbase'>{esc(base)}</span>"
                           + "".join(opt(v or base, p) for v, p in items) + "</div>")
    nfiles = files.get(ptype, 0) + (files.get(CTRL_PROFILE, 0) if ptype in LPC_TYPES else 0)
    extra = {"stations": counts[ptype], "firmware": nfiles}
    sects = "".join(f"<a href='/?tab={k}&type={ptype}' class='{'on' if k == tab else ''}'>{t}"
                    + (f"<span class='ct'>{extra[k]}</span>" if k in extra else "") + "</a>" for k, t in SECTIONS)
    return (f"<div class='types' role='tablist' aria-label='Station type'>{''.join(tgroups)}</div>"
            f"<div class='here'><span class='fam {cur[1]}'>{esc(cur[0])}</span><h1>{esc(type_label(ptype))}</h1></div>"
            f"<nav class='sect' aria-label='Section'>{sects}</nav>")


# Theme: Auto (follows the device), Light or Dark; kept per browser in localStorage
THEME_HEAD_JS = ("<script>try{var t=localStorage.getItem('theme');if(t==='light'||t==='dark')"
                 "document.documentElement.setAttribute('data-theme',t)}catch(e){}</script>")
THEME_SWITCH_JS = ("<script>(function(){var r=document.documentElement,bs=document.querySelectorAll('.theme button');"
                   "function mark(){var t=r.getAttribute('data-theme')||'auto';bs.forEach(function(b){b.classList.toggle('on',b.dataset.t===t)})}"
                   "bs.forEach(function(b){b.onclick=function(){var t=b.dataset.t;try{localStorage.setItem('theme',t)}catch(e){}"
                   "if(t==='auto')r.removeAttribute('data-theme');else r.setAttribute('data-theme',t);mark()}});mark()})()</script>")


def label_cells(body):
    """18 Dec 2026: for phones, each cell of a list table gets its column's name (data-label), so a row can be
    shown as a card. Cells are counted with their colspan."""
    def one_table(m):
        t = m.group(0)
        names = [re.sub(r"<[^>]+>", "", h).strip() for h in re.findall(r"<th\b[^>]*>(.*?)</th>", t, flags=re.S)]
        if not names:
            return t

        def one_row(rm):
            row, col = rm.group(0), [0]
            if "<th" in row:
                return row

            def one_cell(cm):
                i = col[0]
                span = re.search(r"colspan=['\"]?([0-9]+)", cm.group(0))
                col[0] += int(span.group(1)) if span else 1
                if i >= len(names) or not names[i] or "data-label" in cm.group(0):
                    return cm.group(0)
                return cm.group(0)[:-1] + f" data-label='{esc(names[i])}'>"
            return re.sub(r"<td\b[^>]*>", one_cell, row)
        return re.sub(r"<tr\b.*?</tr>", one_row, t, flags=re.S)
    return re.sub(r"<table class='list'.*?</table>", one_table, body, flags=re.S)


def page(title, body, tab=None, message="", script="", ptype=None, type_bar_shown=True):
    body = label_cells(body)
    head = (f"<!doctype html><html lang='en'><head><meta charset='utf-8'>"
            f"<meta name='viewport' content='width=device-width,initial-scale=1'><title>{esc(title)}</title>"
            f"<style>{PAGE_CSS}{HEALTH_CHART_CSS}</style>{THEME_HEAD_JS}</head><body>")
    if tab is None:
        return (head + f"<main>{body}</main></body></html>").encode()
    nc = nav_counts()
    nav = group_nav(tab, ptype, nc)
    bar = type_bar(tab, ptype, nc) if type_bar_shown and tab in TYPED_TABS and ptype in TYPES else ""
    msg = ""
    if message:
        cls = "msg bad" if message.lower().startswith(("file refused", "wrong", "not ", "no ", "the new", "build #")) and "deleted" not in message else "msg"
        msg = f"<div class='{cls}'>{esc(message)}</div>"
    return (head + "<header><div class='top'><a class='brand' href='/'><span class='mark'>AIO</span>"
            "<span><b>AIO Stations</b><small>Firmware updates &amp; health</small></span></a>"
            f"<nav class='groups' aria-label='Station groups'>{nav}</nav>"
            "<span class='topr'><span class='theme' role='group' aria-label='Theme'>"
            "<button type='button' data-t='auto' title='Follow this computer or phone'>Auto</button>"
            "<button type='button' data-t='light'>Light</button><button type='button' data-t='dark'>Dark</button></span>"
            "<form class='find' method='get' action='/find' role='search'><input name='q' placeholder='Find a station'"
            " aria-label='Find a station' size='14' maxlength='22'></form>"
            f"<a class='out{' on' if tab == 'commands' else ''}' href='/?tab=commands'>Commands</a>"
            f"<a class='out{' on' if tab == 'password' else ''}' href='/?tab=password'>Password</a>"
            "<form method='post' action='/logout' style='margin:0'><button class='out plain'>Log out</button></form>"
            f"</span></div>{THEME_SWITCH_JS}"
            f"</header><main>{bar}{msg}{body}</main>{script}</body></html>").encode()


def build_name(b, with_type=False):
    """A build as listed: version and number; CTRL files say so; the type only where several types mix."""
    if b["profile"] == CTRL_PROFILE:
        return f"{b['version']} · CTRL board (#{b['id']})"
    return f"{b['version']} (#{b['id']})" + (f" · {TYPES.get(b['profile'], '?')}" if with_type else "")


def ctrl_state(s, b):
    """v6.9.63: (pill class, text) for the station's CTRL update, or None when none is set."""
    if b is None:
        return None
    res = s["ctrl_result"] or ""
    if res.startswith("FAILED"):
        return "bad", "CTRL update failed"
    if res.startswith("updated"):
        return "ok", f"CTRL updated to {b['version']}"
    if res == "running the target":
        return "ok", "CTRL up to date"
    if res.startswith("downloading"):
        return "busy", f"CTRL {res}"
    if res.startswith("waiting: the unit needs"):
        return "wait", "CTRL: needs v6.9.63 first"
    if res.startswith("offered"):
        why = wait_reason(s["wait"] or "", s["profile"])
        if why:
            return "wait", f"CTRL waiting: {why}"
        if time.time() - (s["last_seen"] or 0) >= OFFER_START_S:
            return "wait", f"CTRL offered, not started: asks again {next_check(s)}"
        return "busy", "CTRL: starting download"
    return "wait", f"CTRL {b['version']} at next check"


def ctrl_build(con, s):
    t = s["ctrl_target"] or ""
    return con.execute("SELECT * FROM builds WHERE id=? AND profile=?", (int(t), CTRL_PROFILE)).fetchone() if t.isdigit() else None


def station_state(s, build):
    """(pill class, pill text, detail line, download percent or None) in plain words."""
    res = current_result(s, build)
    us = s["unit_status"]
    if res.startswith("FAILED"):
        text = res.split(": ", 1)[-1] if ": " in res else "the unit went back to its old firmware"
        return "bad", "Update failed", text[:1].upper() + text[1:].rstrip(".") + ". It won't take this file again: upload a new build to try again.", None
    if res.startswith("target is for another"):
        return "bad", "Wrong type", "The chosen firmware is for a different station type. Choose another.", None
    # 26 Nov 2026 (user): a unit that already runs a newer version than its update (e.g. put on it by SD card
    # or USB), or another build of the same version, is up to date: the Update column must not go on showing
    # the old OTA target next to the newer Firmware. The target is only a note; nothing is sent.
    if held_back(s, build):
        older = res.startswith("older")
        return ("ok", "Up to date",
                (f"It runs {s['version'] or '?'}, newer than the update set for it ({build['version']}), so nothing "
                 "is sent. To take it back to the older one, press 'Send it anyway' on the station page."
                 if older else
                 f"It runs {build['version']}, another build than the update file ({s['running_crc'] or '?'}, the "
                 f"file is {build['image_crc']}), so nothing is sent. Press 'Send it anyway' on the station page "
                 "to replace it with this file."), None)
    if us == "4":
        return "bad", "File refused", "The unit refused the downloaded file. It will try again at its next check.", None
    if us == "5":
        return "bad", "No SD card", "The unit has no working SD card, so it can't update.", None
    if s["target"] == "hold":
        return "off", "Updates stopped", "This station won't update until you resume it.", None
    if build is None:
        return "off", "No update set", "", None
    if res.startswith("on trial"):
        return ("busy", f"On trial: {build['version']}",
                "Running the new firmware. It is kept once it has sent a record; if it crashes or sends nothing "
                "for 2 hours it goes back to its old firmware by itself.", None)
    if res.startswith("updated"):
        return "ok", f"Updated to {build['version']}", "", None
    if res == "running the target":
        return "ok", "Up to date", "", None
    if res.startswith("downloading"):
        pct = s["progress"] * 100 // build["size"] if build["size"] else 0
        pct = max(0, min(100, pct))
        if pct >= 100:
            if s["profile"] in DWLR_TYPES:
                return ("busy", "Downloaded", "Checked; it installs when this slot ends and reports the new version "
                        "in the next slot.", 100)
            if s["profile"] in ESP_TYPES:
                return ("busy", "Downloaded", "Checked; it installs when this slot ends. From firmware 6.56c the unit "
                        "reports the new version in the next slot; older firmware reports it at its next "
                        "twice-a-day check (13:00 or 01:00, up to 45 min later by station number).", 100)
            return ("busy", "Downloaded", "Installs when this slot ends, then reports the new version at its next "
                    "check (12:30-14:15 or 00:30-02:15).", 100)
        why = wait_reason(s["wait"] or "", s["profile"])
        text = dl_text(s, build)
        if why and "KB/s" not in text:
            return ("wait", f"Download paused {pct}%", f"{text}. The unit goes on once nothing holds it back: {why}. "
                    f"Next check {next_check(s)}.", pct)
        return "busy", f"Downloading {pct}%", text, pct
    if us == "2":
        return "busy", "Installing", "", None
    if res.startswith("offered"):
        return offered_state(s, build)
    return "wait", "Waiting for next check", f"It gets {build['version']} at its next check, {next_check(s)}.", None


OFFER_START_S = 10 * 60     # a unit that is ready asks for the first piece within seconds of the offer


def offered_state(s, build):
    """The unit was offered the file at its last check and has not asked for any of it: why, in words.
    From DWLR-D15-S.25 / AIO9 6.60 / LPC v6.9.64 the unit says in the check whether it can download (w=)."""
    w = s["wait"] or ""
    at = time.strftime("%H:%M", time.localtime(s["last_seen"])) if s["last_seen"] else "?"
    nxt = next_check(s)
    if w.startswith("b"):
        return ("wait", "Waiting: battery low",
                f"Offered {build['version']} at {at}. The unit won't download yet: {wait_reason(w, s['profile'])}. "
                f"It asks again at its next check, {nxt}.", None)
    if w.startswith("q"):
        return ("wait", "Waiting: records to send",
                f"Offered {build['version']} at {at}. The unit won't download yet: {wait_reason(w, s['profile'])}. "
                f"It asks again at its next check, {nxt}.", None)
    if time.time() - (s["last_seen"] or 0) < OFFER_START_S:
        return "busy", "Starting download", f"Offered {build['version']} at {at}: the unit is starting the download.", None
    if w == "0":
        return ("wait", "Download not started",
                f"Offered {build['version']} at {at}. The unit was ready but asked for none of the file, so the "
                f"answer most likely did not reach it on a weak network. It asks again at its next check, {nxt}.", None)
    return ("wait", "Offered, not started",
            f"Offered {build['version']} at {at}, but the unit asked for none of the file. Its firmware "
            f"({s['version'] or '?'}) doesn't say why: most often a low battery or records still to send, sometimes "
            f"a lost answer on a weak network. From {first_check_firmware(s['profile'])} on it says which. "
            f"It asks again at its next check, {nxt}.", None)


def current_result(s, build):
    """The stored result, unless it speaks of a firmware the unit no longer runs. 26 Nov 2026 (user): a SEND
    STATUS from the keypad (or any check that returns early) updates the version but not the result, and AIO9
    units check for updates only twice a day: so after an SD card/USB change the page showed "Updated to 7.01"
    next to Firmware 7.02 for up to 12 h. Worked out again from what the unit runs now."""
    res = s["result"] or ""
    if (build is not None and s["target"] != "hold" and s["running_crc"] != build["image_crc"]
            and res.startswith(("updated", "running the target", "on trial", "older", "same"))):
        held = version_not_newer(build["version"], s["version"])
        return f"{held}: {build['version']} vs {s['version']} on the unit" if held else ""
    return res


def held_back(s, build):
    """The unit runs a newer version than its update, or another build of the same version: nothing is sent."""
    res = current_result(s, build)
    return res.startswith(("older", "same")) and s["target"] != "hold" and build is not None


def short_text(s, label, build):
    """The line under the pill in the stations list: download progress, or why it waits and until when."""
    if held_back(s, build):
        return (f"set update {build['version']} is older" if current_result(s, build).startswith("older")
                else f"set update is another build of {build['version']}")
    if label.startswith(("Downloading", "Download paused")):
        return dl_text(s, build)
    if label.startswith(("Waiting", "Download not started", "Offered, not started")):
        w = s["wait"] or ""
        why = f"Battery {w[1:]} V · " if w.startswith("b") else f"{w[1:]} records waiting · " if w.startswith("q") else ""
        return why + "next check " + next_check(s).replace("about ", "~").replace(" (it checks every slot while downloading)", "")
    return ""


def dl_text(s, build):
    """'580 of 1266 KB · 6.4 KB/s · about 2 min left', or 'paused' between slots."""
    size = build["size"] or 1
    have = max(0, min(s["progress"] or 0, size))
    text = f"{have // 1024} of {size // 1024} KB"
    rate, age = dl_rate(s["key"])
    if age is not None and age > DL_PAUSED_AFTER_S:
        return text + " · paused, goes on in the unit's next slot"
    if rate and rate > 0:
        return text + f" · {rate / 1024:.1f} KB/s · {fmt_left((size - have) / rate)} left"
    return text


UPDATE_STEPS = ("Sent", "Downloading", "Installing", "Updated")


DOWNLOAD_LABELS = ("Downloading", "Download paused", "Starting download", "Waiting: ", "Download not started", "Offered, not started")
STOPPABLE_LABELS = ("Waiting for next check",) + DOWNLOAD_LABELS


def update_step(label):
    """Where the update is, for the stepper: 1-4 the step it is at (5 all done), -n failed at step n, 0 none."""
    if label.startswith(("Updated", "Up to date")):
        return 5
    if label.startswith(("On trial", "Downloaded", "Installing")):
        return 3
    if label.startswith(DOWNLOAD_LABELS):
        return 2
    if label.startswith("Waiting for next check"):
        return 1
    if label == "Update failed":
        return -3
    if label == "File refused":
        return -2
    return 0


def stepper(s, label):
    names = list(UPDATE_STEPS)
    if s["profile"] in ESP_TYPES:
        names[2] = "On trial"
    return (f"<ol class='steps-bar js-steps' data-step='{update_step(label)}'>"
            + "".join(f"<li data-i='{i}'><span class='num'>{i}</span><span class='lbl'>{esc(n)}</span></li>"
                      for i, n in enumerate(names, 1)) + "</ol>")


def live_row(s, build, ctrl):
    """One station's live state, as the office page's script redraws it."""
    cls, label, detail, pct = station_state(s, build)
    a = attention(s, health_of(s))
    return {"k": s["key"], "cls": cls, "label": label, "detail": detail, "pct": pct,
            "short": short_text(s, label, build), "hourly": hourly_text(s),
            "step": update_step(label), "seen": when(heard_at(s)), "ver": s["version"] or "—",
            "crc": s["running_crc"] or "", "dot": a[0][0] if a else "ok",
            "dot_t": ", ".join(t for _, t in a), "ctrl": list(ctrl) if ctrl else None, "busy": cls == "busy"}


def tile_counts(rows):
    return {"total": len(rows), "look": sum(r["dot"] == "bad" for r in rows),
            "busy": sum(r["busy"] for r in rows), "ok": sum(r["cls"] == "ok" for r in rows)}


def live_json(q):
    with db() as con:
        if q.get("k"):
            stations = con.execute("SELECT * FROM stations WHERE key=?", (q["k"],)).fetchall()
        else:
            try:
                p = int(q.get("type", ""))
            except ValueError:
                p = -1
            stations = con.execute("SELECT * FROM stations WHERE profile=?", (p,)).fetchall()
        rows = [live_row(s, target_build(con, s), ctrl_state(s, ctrl_build(con, s))) for s in stations]
    return json.dumps({"rows": rows, "busy": any(r["busy"] for r in rows), "tiles": tile_counts(rows),
                       "at": time.strftime("%H:%M:%S")}).encode()


LIVE_JS = """<script>
(function(){
var URL_=%s,timer=null;
function each(el,sel,f){el.querySelectorAll(sel).forEach(f);}
function apply(d){
  d.rows.forEach(function(r){
    document.querySelectorAll('[data-k="'+r.k+'"]').forEach(function(el){
      each(el,'.js-pill',function(p){p.className='pill js-pill '+r.cls;p.textContent=r.label;p.title=r.detail||'';});
      each(el,'.js-bar',function(b){b.hidden=(r.pct===null);b.firstElementChild.style.width=(r.pct||0)+'%%';
        b.classList.toggle('live',r.cls==='busy'&&r.pct!==null&&r.pct<100);});
      each(el,'.js-pct',function(p){p.textContent=r.pct===null?'':r.pct+'%%';});
      each(el,'.js-detail',function(p){p.textContent=r.detail;p.hidden=!r.detail;});
      each(el,'.js-short',function(p){p.textContent=r.short;p.hidden=!r.short;});
      each(el,'.js-seen',function(p){p.textContent=r.seen;});
      each(el,'.js-hourly',function(p){p.textContent=r.hourly;p.hidden=!r.hourly;});
      each(el,'.js-ver',function(p){p.textContent=r.ver;});
      each(el,'.js-crc',function(p){p.textContent=r.crc;});
      each(el,'.js-dot',function(p){p.className='dot js-dot'+(r.dot==='ok'?'':' '+r.dot);p.title=r.dot_t;});
      each(el,'.js-steps',function(o){o.dataset.step=r.step;paint(o);});
    });
  });
  for(var k in d.tiles){var t=document.getElementById('tile-'+k);if(t)t.textContent=d.tiles[k];}
  var s=document.getElementById('live');
  if(s){s.className='live-tag'+(d.busy?' on':'');s.lastChild.textContent=d.busy?' Live · every 3 s':' Live · '+d.at;}
  return d.busy;
}
function paint(o){
  var n=parseInt(o.dataset.step||'0',10);
  o.querySelectorAll('li').forEach(function(li){
    var i=parseInt(li.dataset.i,10);
    li.className=n<0?(i<-n?'done':i===-n?'fail':''):(i<n?'done':i===n?'now':'');
  });
}
document.querySelectorAll('.js-steps').forEach(paint);
function tick(){
  if(document.hidden){timer=setTimeout(tick,5000);return;}
  fetch(URL_,{credentials:'same-origin',cache:'no-store'})
    .then(function(r){if(!r.ok||r.redirected)throw 0;return r.json();})
    .then(function(d){timer=setTimeout(tick,apply(d)?3000:20000);})
    .catch(function(){timer=setTimeout(tick,30000);});
}
document.addEventListener('visibilitychange',function(){if(!document.hidden){clearTimeout(timer);tick();}});
timer=setTimeout(tick,1500);
})();
</script>"""


def live_script(url):
    return LIVE_JS % json.dumps(url)


STALE_AFTER_S = 26 * 3600      # A unit checks once a day: no check for longer than this needs a look
TYPE_SLUG = {0: "ksn-trg", 1: "bihar-trg", 2: "ksn-tws"}


def health_of(s):
    try:
        return json.loads(s["health"] or "{}")
    except (ValueError, TypeError, IndexError, KeyError):
        return {}


def attention_full(s, h):
    """What needs a look at this station: [(class, text, what to do)], Act now ("bad") first."""
    out = []
    now = int(time.time())
    if not heard_at(s):
        out.append(("wait", "Never checked in",
                    "Added on the page but not heard from yet. Check it is powered, has signal, and its SIM reaches this server."))
    elif now - heard_at(s) > STALE_AFTER_S:
        out.append(("bad", f"No check-in for {(now - heard_at(s)) // 3600} h",
                    "See the note on the station's page for the likely reason; check power, battery, antenna and SIM on site."))
    elif now - (s["last_seen"] or 0) > STALE_AFTER_S:
        # AIO9 7.06 asks for commands once an hour: that contact must not hide an update check that stopped
        out.append(("bad", f"No update check for {(now - s['last_seen']) // 3600} h" if s["last_seen"] else "No update check yet",
                    "The unit is in contact (it asks for commands) but its update check and health report don't arrive."
                    " Send it \"Check for update now\" from the Commands page."))
    res = s["result"] or ""
    if res.startswith("FAILED"):
        out.append(("bad", "Update failed", "The unit is back on its old firmware. See the station's events for why; send a new build."))
    if (s["ctrl_result"] or "").startswith("FAILED"):
        out.append(("bad", "CTRL update failed", "See the station's events for why."))
    elif res.startswith("target is for another"):
        out.append(("bad", "Wrong firmware type set", "The firmware chosen is for another station type: choose the right one."))
    if s["unit_status"] in ("4", "5"):
        out.append(("bad", UNIT_STATUS[s["unit_status"]].capitalize(), "See the station's events."))
    if h and s["health_at"] and now - s["health_at"] <= STALE_AFTER_S + 3600:
        if h.get("hs"):
            out.extend(_hs_issues(h["hs"]))
        for key, test, cls, text, tip in health_rules(s):
            v = h.get(key)
            if v is None or v == "":
                continue
            try:
                hit = test(v)
            except ValueError:
                hit = False
            if hit:
                out.append((cls, text(v), tip))
    out.sort(key=lambda a: a[0] != "bad")
    return out


def attention(s, h):
    """[(class, text)], Act now first (the station lists and the live rows)."""
    return [(c, t) for c, t, _ in attention_full(s, h)]


def needs_action(a):
    """True if any item is Act now: only these count in the red badges and the "need a look" totals."""
    return any(c == "bad" for c, *_ in a)


# 15 Dec 2026 (user: the tiles were not clickable; most stations were under Act now with no idea why).
# A tile opens the list of its stations; the Act now card says how many stations each reason holds.
SHOW = {"act": "Act now", "busy": "Updating now", "ok": "Updated / up to date"}


def shows(show, s, build):
    """True if station s belongs to the tile 'show' (one of SHOW)."""
    if show == "act":
        return needs_action(attention(s, health_of(s)))
    return station_state(s, build)[0] == show


def reason_of(text):
    """An Act now item's reason, without the station's own numbers, for the count by reason."""
    for part, name in (("No check-in for", "No check-in for over 26 h"), ("of 96 not sent", "Half the day or more not sent"),
                       ("records waiting", "A day or more of records waiting"), ("watchdog restart", "3 or more watchdog restarts"),
                       ("fault restart", "3 or more fault restarts"), ("Battery", "Battery flat")):
        if part in text:
            return name
    return text


def reason_counts(items):
    """[(reason, stations)], most first, over [(station, attention_full)] (Act now items only)."""
    n = {}
    for _, a in items:
        for r in {reason_of(t) for c, t, _ in a if c == "bad"}:
            n[r] = n.get(r, 0) + 1
    return sorted(n.items(), key=lambda kv: (-kv[1], kv[0]))


def tiles_html(counts, href, show, ids=False):
    """The four tiles as links: href(show) is where each one leads; the tile shown now leads back to all."""
    def one(key, cls, label, n):
        on = key == show
        link = href("" if on or key == "" else key)
        idattr = f" id='tile-{ {'': 'total', 'act': 'look'}.get(key, key)}'" if ids else ""
        hint = "show all" if on else ("all stations" if key == "" else "show these")
        return (f"<a class='tile {cls}{' on' if on else ''}' href='{esc(link)}'><span>{label}</span>"
                f"<b{idattr}>{n}</b><small>{hint}</small></a>")
    return ("<div class='tiles'>" + one("", "", "Stations", counts["total"]) + one("act", "look", "Act now", counts["look"])
            + one("busy", "busy", "Updating now", counts["busy"]) + one("ok", "ok", SHOW["ok"], counts["ok"]) + "</div>")


def silent_text(s, h):
    """For a station not heard from for over STALE_AFTER_S: what its last check and report said, so the
    likely reason is on the page rather than unknown (user, 22 Nov 2026). '' while it checks in."""
    now = int(time.time())
    if not heard_at(s) or now - heard_at(s) <= STALE_AFTER_S:
        return ""
    esp = s["profile"] in ESP_TYPES
    low, flat = (3.6, 3.4) if esp else (11.5, 11.0)
    seen = []
    clues = []
    bat = [(_num(h, k), n) for k, n in (("bmin", "lowest"), ("bn", "night average"), ("bv", "at the check"))]
    bat = [(v, n) for v, n in bat if v is not None]
    if bat:
        seen.append("battery " + ", ".join(f"{v:g} V {n}" for v, n in bat))
        if min(v for v, _ in bat) < low:
            clues.append("the battery was low: it may have run flat (the modem stays off below "
                         f"{flat:g} V, so the unit can't send even while it still logs)")
    w = s["wait"] or ""
    if w.startswith("b"):
        clues.append(f"at its last check the battery was {w[1:]} V")
    sig = _num(h, "sig")
    if sig is not None:
        seen.append(f"signal {sig:g} dBm")
        if sig <= -105:
            clues.append("the signal was weak: the network may have dropped it")
    q = _num(h, "q")
    if q:
        seen.append(f"{q:g} records waiting")
    for k, n in (("rst", "fault restarts"), ("wdt", "watchdog restarts"), ("pon", "power-ons")):
        v = _num(h, k)
        if v:
            seen.append(f"{v:g} {n}")
            clues.append(f"it had {v:g} {n} before")
    if h.get("sd") == "0":
        clues.append("its SD card had a fault (before LPC 7.03 that alone stops an LPC unit checking in, while it "
                     "still sends its records)")
    res = s["result"] or ""
    if s["unit_status"] == "2" or res.startswith("on trial"):
        clues.append("it had just installed new firmware: if that firmware can't send, the unit goes back to the old "
                     "one by itself within about 2 hours and is heard again")
    elif res.startswith("downloading") or s["unit_status"] == "1":
        clues.append("it was downloading firmware (that never stops it sending its records)")
    hours = (now - heard_at(s)) // 3600
    text = f"Not heard from for {hours} h (last check {when(s['last_seen'])})."
    if seen:
        text += f" Its last report ({when(s['health_at'])}): " + ", ".join(seen) + "."
    text += (" Likely: " + "; ".join(clues) + "." if clues else
             " Nothing in its last report points to a cause: check power, antenna and SIM on site.")
    return text


def fmt_health(key, v):
    if v is None or v == "":
        return "<span class='mute'>—</span>"
    unit = HEALTH_UNITS.get(key, "")
    if key == "sd":
        return "<span class='okt'>OK</span>" if v == "1" else "<span class='badt'>Fault</span>"
    if key == "hs":
        return "<span class='okt'>OK</span>" if v == "OK" else f"<span class='badt'>{esc(v.replace('.', ', '))}</span>"
    if key == "net":
        return esc(f"{v}G") if v in ("2", "4") else esc(v)
    if key == "day" and re.fullmatch(r"\d{8}", v):
        try:
            t = time.mktime(time.strptime(v, "%Y%m%d"))
        except ValueError:
            return esc(v)
        return esc(time.strftime("%d %b", time.localtime(t - 86400)) + " 08:45 to " + time.strftime("%d %b", time.localtime(t)) + " 08:30")
    if key == "err":
        return f"<span class='badt'>{esc(v)}</span>"
    if key == "gps" and "," in v:
        lat, _, lon = v.partition(",")
        return f"<a href='https://maps.google.com/?q={esc(lat)},{esc(lon)}' target='_blank' rel='noopener'>{esc(v)}</a>"
    return esc(v) + (f" <span class='mute'>{esc(unit)}</span>" if unit else "")


def _v(h, k, unit=""):
    v = h.get(k)
    if v in (None, ""):
        return "<span class='mute'>—</span>"
    return esc(v) + (f" <span class='mute'>{unit}</span>" if unit else "")


def fw_text(s, h):
    """Main firmware with the CTRL firmware next to it."""
    if s["profile"] in ESP_TYPES:      # ESP32 stations have no CTRL board
        return f"<b>{esc(s['version']) or '—'}</b>"
    ctrl = h.get("ctrl") or ""
    return (f"<b>{esc(s['version']) or '—'}</b> <span class='mute'>· CTRL</span> "
            + (f"<b>{esc(ctrl)}</b>" if ctrl else "<span class='mute'>—</span>"))


def sent_text(h):
    """'92/96 (3 backlog)' from a v6.9.62 report; '—' from an older one."""
    if h.get("sent") in (None, ""):
        return "<span class='mute'>—</span>"
    bk = h.get("bk") or "0"
    return f"<b>{esc(h['sent'])}</b><span class='mute'>/96</span> <span class='mute'>({esc(bk)} backlog)</span>"


def summary_line(h):
    """The short line under a station in Needs attention: not sent, day/night battery, carrier."""
    bits = []
    if h.get("sent") not in (None, ""):
        try:
            int(h["sent"])
            bits.append(f"Sent {esc(h['sent'])}/96 ({esc(h.get('bk') or '0')} by backlog)")
        except ValueError:
            pass
    if h.get("bd") or h.get("bn"):
        bits.append(f"Battery day {esc(h.get('bd') or '—')} V / night {esc(h.get('bn') or '—')} V")
    if h.get("op"):
        bits.append(esc(h["op"]) + (f" {esc(h['net'])}G" if h.get("net") in ("2", "4") else ""))
    return " · ".join(bits)


def status_text(h):
    """One line: OK, or what went wrong (restarts and SD card folded in)."""
    bad = []
    try:
        if int(h.get("wdt") or 0):
            bad.append(f"{h['wdt']} watchdog restart(s)")
        if int(h.get("rst") or 0):
            bad.append(f"{h['rst']} fault restart(s)")
    except ValueError:
        pass
    if h.get("sd") == "0":
        bad.append("SD card fault")
    try:
        if int(h.get("pon") or 0):
            bad.append(f"{h['pon']} power-on(s)")
    except ValueError:
        pass
    if not bad and h.get("hs") not in (None, "", "OK"):
        bad.append(h["hs"].replace(".", ", "))
    if not h:
        return "<span class='mute'>—</span>"
    return f"<span class='badt'>{esc(', '.join(bad))}</span>" if bad else "<span class='okt'>OK</span>"


def health_rows(s, h):
    """The Health card: (label, html), short and in the order asked for (user, 18 Nov)."""
    try:
        not_sent = str(max(0, 96 - int(h["sent"]))) if h.get("sent") not in (None, "") else ""
    except ValueError:
        not_sent = ""
    errs = _v(h, "ne")
    if h.get("err"):
        errs += f" <span class='mute'>· newest:</span> <span class='badt'>{esc(h['err'])}</span>"
    net = " · ".join(x for x in (_v(h, "sig", "dBm") if h.get("sig") else "",
                                 esc(h["net"] + "G") if h.get("net") in ("2", "4") else "",
                                 esc(h.get("op") or "")) if x) or "<span class='mute'>—</span>"
    rows = [
        ("Status", status_text(h)),
        ("Day reported", fmt_health("day", h.get("day"))),
        ("Slots sent", sent_text(h)),
        ("Slots not sent", esc(not_sent) if not_sent else "<span class='mute'>—</span>"),
        ("Battery, day average (10:00-16:00)", _v(h, "bd", "V")),
        ("Battery, night average (22:00-04:00)", _v(h, "bn", "V")),
        ("Battery, lowest that day", _v(h, "bmin", "V") if h.get("sent") not in (None, "") else "<span class='mute'>—</span>"),
        ("Battery now", _v(h, "bv", "V")),
        ("Errors that day", errs),
        ("Network", net),
        ("Records waiting now", _v(h, "q")),
        ("Time on per slot", _v(h, "dur", "s")),
        ("Clock corrected by", _v(h, "clk", "s")),
    ]
    if h.get("pon") not in (None, ""):
        rows.append(("Power-ons since last report", _v(h, "pon")))
    if h.get("sv"):
        rows.append(("Solar", _v(h, "sv", "V")))
    if h.get("sens"):
        rows.append(("Sensors", _v(h, "sens")))
    if h.get("gps"):
        rows.append(("Location", fmt_health("gps", h["gps"])))
    return rows


HISTORY_COLS = [
    ("Day", lambda d: fmt_health("day", d.get("day"))),
    ("Sent", sent_text),
    ("Day avg", lambda d: _v(d, "bd", "V")),
    ("Night avg", lambda d: _v(d, "bn", "V")),
    ("Lowest", lambda d: _v(d, "bmin", "V") if d.get("sent") not in (None, "") else "<span class='mute'>—</span>"),
    ("Errors", lambda d: _v(d, "ne")),
    ("Carrier", lambda d: _v(d, "op")),
    ("Status", status_text),
]


# ---------------------------------------------------------------- health history charts (user, 22 Nov 2026)
# Server-drawn SVG, one small chart per measure (one axis each), a point per reported day. Hover shows
# the day's values. Colours: categorical slots 1-3 (validated palette, light and dark), text stays ink.
CHART_DAYS = 30


def _num(d, k):
    try:
        return float(d[k])
    except (KeyError, TypeError, ValueError):
        return None


def _day_of(r, d):
    """(sort key, axis label, tooltip title) of a report: the MET day it covers, or the day it came."""
    v = d.get("day") or ""
    if re.fullmatch(r"\d{8}", v):
        try:
            t = time.mktime(time.strptime(v, "%Y%m%d")) - 86400
            return v, time.strftime("%d %b", time.localtime(t)), fmt_health_plain_day(v)
        except ValueError:
            pass
    t = time.localtime(r["at"])
    return time.strftime("%Y%m%d", t), time.strftime("%d %b", t), "Report of " + time.strftime("%d %b %H:%M", t)


def fmt_health_plain_day(v):
    t = time.mktime(time.strptime(v, "%Y%m%d"))
    return (time.strftime("%d %b", time.localtime(t - 86400)) + " 08:45 to "
            + time.strftime("%d %b", time.localtime(t)) + " 08:30")


def _ticks(lo, hi, n=3):
    """About n round tick values covering lo..hi, and the range they span."""
    if hi <= lo:
        hi = lo + 1
    raw = (hi - lo) / n
    mag = 10 ** int(f"{raw:e}".split("e")[1])
    step = next(m * mag for m in (1, 2, 2.5, 5, 10) if m * mag >= raw)
    start = step * int(lo // step)
    ticks = []
    v = start
    while v < hi + step * 0.999:
        ticks.append(round(v, 6))
        v += step
    return ticks, ticks[0], ticks[-1]


def _fmt(v):
    return f"{v:g}"


def health_chart(title, unit, days, series, kind="line", ref=None, y_min=None, y_max=None):
    """One chart. days: [(label, tip title, {key: value})]; series: [(key, name, css var)].
    kind 'line' or 'bar' (bars stack in series order). ref: (value, label) dashed guide line."""
    W, H, L, R, T, B = 560, 190, 44, 92, 12, 26
    pw, ph = W - L - R, H - T - B
    n = len(days)
    vals = [d[2].get(k) for d in days for k, _, _ in series if d[2].get(k) is not None]
    if not vals:
        return ""
    if kind == "bar":
        tops = [sum(d[2].get(k) or 0 for k, _, _ in series) for d in days]
        lo, hi = 0, max(tops + [ref[0] if ref else 0, 1])
    else:
        lo, hi = min(vals + ([ref[0]] if ref else [])), max(vals + ([ref[0]] if ref else []))
        pad = (hi - lo) * 0.15 or abs(hi) * 0.02 or 1
        lo, hi = lo - pad, hi + pad
    if y_min is not None:
        lo = y_min
    if y_max is not None:
        hi = max(hi, y_max)
    ticks, lo, hi = _ticks(lo, hi)
    step = pw / n

    def x(i):
        return L + step * (i + 0.5)

    def y(v):
        return T + ph - (v - lo) / (hi - lo) * ph

    o = [f"<figure class='hc'><figcaption><b>{esc(title)}</b>" + (f" <span class='mute'>{esc(unit)}</span>" if unit else "")]
    side = []       # labels right of the plot: [y, text, css class], spread apart below
    if len(series) > 1:
        o.append("<span class='hc-leg'>" + "".join(
            f"<span><i style='background:var({c})'></i>{esc(nm)}</span>" for _, nm, c in series) + "</span>")
    o.append(f"</figcaption><svg viewBox='0 0 {W} {H}' role='img' aria-label='{esc(title)}, last {n} days'>")
    for t in ticks:
        o.append(f"<line class='hc-grid' x1='{L}' x2='{L + pw}' y1='{y(t):.1f}' y2='{y(t):.1f}'/>"
                 f"<text class='hc-ax' x='{L - 6}' y='{y(t) + 4:.1f}' text-anchor='end'>{_fmt(t)}</text>")
    every = max(1, -(-n // 7))
    for i, (lab, _, _) in enumerate(days):
        if (n - 1 - i) % every == 0:
            o.append(f"<text class='hc-ax' x='{x(i):.1f}' y='{H - 8}' text-anchor='middle'>{esc(lab)}</text>")
    if ref is not None and lo <= ref[0] <= hi:
        o.append(f"<line class='hc-ref' x1='{L}' x2='{L + pw}' y1='{y(ref[0]):.1f}' y2='{y(ref[0]):.1f}'/>"
                 )
        side.append([y(ref[0]) + 4, ref[1], "hc-ax"])
    if kind == "bar":
        bw = max(3.0, min(22.0, step - 4))
        for i, (_, _, d) in enumerate(days):
            base = 0.0
            parts = [(k, c, d.get(k)) for k, _, c in series if d.get(k)]
            for j, (k, c, v) in enumerate(parts):
                y0, y1 = y(base), y(base + v)
                top = j == len(parts) - 1
                hgt = max(0.0, y0 - y1 - (0 if j == 0 else 2))
                r_ = min(4.0, bw / 2, hgt) if top else 0
                xl = x(i) - bw / 2
                if r_:
                    o.append(f"<path fill='var({c})' d='M{xl:.1f},{y1 + hgt:.1f}V{y1 + r_:.1f}q0,-{r_:.1f} {r_:.1f},-{r_:.1f}"
                             f"H{xl + bw - r_:.1f}q{r_:.1f},0 {r_:.1f},{r_:.1f}V{y1 + hgt:.1f}Z'/>")
                else:
                    o.append(f"<rect fill='var({c})' x='{xl:.1f}' y='{y1:.1f}' width='{bw:.1f}' height='{hgt:.1f}'/>")
                base += v
    else:
        for k, nm, c in series:
            pts = [(x(i), y(d.get(k))) if d.get(k) is not None else None for i, (_, _, d) in enumerate(days)]
            seg, segs = [], []
            for p in pts:
                if p is None:
                    if seg:
                        segs.append(seg)
                    seg = []
                else:
                    seg.append(p)
            if seg:
                segs.append(seg)
            for sg in segs:
                if len(sg) > 1:
                    o.append(f"<polyline class='hc-line' style='stroke:var({c})' points='"
                             + " ".join(f"{a:.1f},{b:.1f}" for a, b in sg) + "'/>")
            for p in pts:
                if p:
                    o.append(f"<circle class='hc-dot' cx='{p[0]:.1f}' cy='{p[1]:.1f}' r='4' style='fill:var({c})'/>")
            last = next((p for p in reversed(pts) if p), None)
            if last and len(series) > 1:     # direct label at the newest point
                side.append([last[1] + 4, nm, "hc-lab"])
    side.sort()
    for a in range(1, len(side)):           # at least 14 px between labels, pushed down
        side[a][0] = max(side[a][0], side[a - 1][0] + 14)
    over = side[-1][0] - (T + ph + 4) if side else 0
    for lab in side:                        # and back up if the last one fell off the plot
        lab[0] -= max(0, over)
    o += [f"<text class='{c}' x='{L + pw + 6}' y='{yy:.1f}'>{esc(t)}</text>" for yy, t, c in side]
    for i, (lab, tip, d) in enumerate(days):
        lines = [tip] + [f"{nm}: " + (_fmt(d[k]) + (f" {unit}" if unit else "") if d.get(k) is not None else "—")
                         for k, nm, _ in series]
        o.append(f"<rect class='hc-hit' x='{L + step * i:.1f}' y='{T}' width='{step:.1f}' height='{ph}' "
                 f"data-tip='{esc(chr(10).join(lines))}'/>")
    o.append("</svg></figure>")
    return "".join(o)


def health_charts(reports, profile):
    """The charts of a station's last CHART_DAYS daily reports (newest report of each day), oldest first."""
    by_day = {}
    for r in reports:
        try:
            d = json.loads(r["data"])
        except ValueError:
            continue
        key, lab, tip = _day_of(r, d)
        if key not in by_day or r["at"] > by_day[key][0]:
            vals = {k: _num(d, k) for k in ("bd", "bn", "bmin", "bv", "sent", "sig", "ne", "q")}
            vals["restarts"] = (_num(d, "wdt") or 0) + (_num(d, "rst") or 0) if (d.get("wdt") or d.get("rst")) else None
            vals["pon"] = _num(d, "pon")
            vals["notsent"] = 96 - vals["sent"] if vals["sent"] is not None else None
            by_day[key] = (r["at"], lab, tip, vals)
    days = [(lab, tip, v) for _, (_, lab, tip, v) in sorted(by_day.items())][-CHART_DAYS:]
    if not days:
        return ""
    vmin = OTA_MIN_BATTERY[family(profile)]
    bat = [("bd", "Day average", "--s1"), ("bn", "Night average", "--s2"), ("bmin", "Lowest", "--s3")]
    if not any(d[2].get(k) is not None for d in days for k, _, _ in bat):
        bat = [("bv", "At the check", "--s1")]
    charts = [
        health_chart("Battery", "V", days, bat, ref=(vmin, f"download {vmin:g} V")),
        health_chart("Records sent of 96", "", days, [("sent", "Sent", "--s1")], kind="bar",
                     ref=(92, "needs a look"), y_max=96),
        health_chart("Signal", "dBm", days, [("sig", "Signal", "--s1")], ref=(-105, "weak")),
        health_chart("Errors, restarts and power-ons", "", days,
                     [("ne", "Errors", "--s1"), ("restarts", "Fault restarts", "--s2"), ("pon", "Power-ons", "--s3")],
                     kind="bar"),
    ]
    charts = [c for c in charts if c]
    if not charts:
        return ""
    span = f"{len(days)} day{'s' if len(days) != 1 else ''}"
    return (f"<p class='hint'>One point per reported day, the newest on the right ({span}). "
            "Point at a day to see its values.</p><div class='hc-grid-wrap'>" + "".join(charts) + "</div>")


HEALTH_CHART_CSS = """
.hc-grid-wrap{display:grid;grid-template-columns:repeat(auto-fit,minmax(min(100%,440px),1fr));gap:18px 28px}
.hc{margin:0;min-width:0;position:relative}.hc figcaption{display:flex;flex-wrap:wrap;gap:4px 14px;align-items:baseline;font-size:14px;margin-bottom:4px}
.hc-leg{display:flex;gap:12px;flex-wrap:wrap;color:var(--mute);font-size:12px}.hc-leg i{display:inline-block;width:10px;height:10px;border-radius:3px;margin-right:5px;vertical-align:-1px}
.hc svg{width:100%;height:auto;display:block;overflow:visible}
.hc-grid{stroke:var(--line);stroke-width:1}.hc-ref{stroke:var(--mute);stroke-width:1;stroke-dasharray:4 4;opacity:.8}
.hc-ax{fill:var(--mute);font-size:11px}.hc-lab{fill:var(--ink);font-size:11px}
.hc-line{fill:none;stroke-width:2;stroke-linejoin:round;stroke-linecap:round}.hc-dot{stroke:var(--card);stroke-width:2}
.hc-hit{fill:transparent;cursor:crosshair}.hc-hit:hover{fill:var(--ink);fill-opacity:.06}
.hc-tip{position:fixed;z-index:20;pointer-events:none;background:var(--card);color:var(--ink);border:1px solid var(--line);
border-radius:8px;padding:6px 10px;font-size:12px;line-height:1.5;white-space:pre;box-shadow:0 4px 14px rgba(0,0,0,.15)}
.hc-tip b{display:block}
details.tbl summary{cursor:pointer;color:var(--acc);font-weight:600;font-size:14px;margin-top:14px}
"""

HEALTH_CHART_JS = """<script>
(function(){var tip=null;
document.addEventListener('mouseover',function(e){var t=e.target;if(!t.classList||!t.classList.contains('hc-hit'))return;
 if(!tip){tip=document.createElement('div');tip.className='hc-tip';document.body.appendChild(tip);}
 var l=t.getAttribute('data-tip').split('\\n');tip.innerHTML='';var b=document.createElement('b');b.textContent=l[0];tip.appendChild(b);
 tip.appendChild(document.createTextNode(l.slice(1).join('\\n')));tip.hidden=false;});
document.addEventListener('mousemove',function(e){if(tip&&!tip.hidden){var x=e.clientX+14,y=e.clientY+14;
 if(x+tip.offsetWidth>innerWidth-8)x=e.clientX-tip.offsetWidth-14;tip.style.left=x+'px';tip.style.top=y+'px';}});
document.addEventListener('mouseout',function(e){if(tip&&e.target.classList&&e.target.classList.contains('hc-hit'))tip.hidden=true;});
})();
</script>"""


def type_counts(stations):
    counts = {p: 0 for p in TYPES}
    for s in stations:
        if s["profile"] in counts:
            counts[s["profile"]] += 1
    return counts


def pick_type(ptype):
    """The type asked for, or the one with the most stations."""
    if ptype in TYPES:
        return ptype
    with db() as con:
        counts = type_counts(con.execute("SELECT profile FROM stations").fetchall())
    return max(TYPES, key=lambda p: (counts[p], -p))


def newest_first(stations):
    """16 Dec 2026 (user): the station lists start with the unit heard from last (heard_at: a check, health report,
    SEND STATUS, finished update or question for commands) and end with the longest silent, then those never heard from.
    Stations heard from at the same second keep the order given."""
    return sorted(stations, key=lambda s: -heard_at(s))


def stations_tab(ptype, search, show=""):
    with db() as con:
        builds = con.execute("SELECT * FROM builds ORDER BY id DESC").fetchall()
        targets = {r["profile"]: r["build_id"] for r in con.execute("SELECT * FROM type_targets")}
        stations = con.execute("SELECT * FROM stations ORDER BY CAST(key AS INTEGER), key").fetchall()
        st_builds = {s["key"]: target_build(con, s) for s in stations}
        st_ctrl = {s["key"]: ctrl_state(s, ctrl_build(con, s)) for s in stations}
    by_id = {b["id"]: b for b in builds}
    h = []

    # A whole-type update is easy to miss at the bottom of the page: say so first, with its Stop button
    wb_type = by_id.get(targets.get(ptype))
    if wb_type:
        h.append(f"<div class='banner'><div><b>Whole-type update is on</b><span>Every {esc(TYPES[ptype])} station, "
                 f"including ones that check in later, gets <b>{esc(wb_type['version'])}</b> (#{wb_type['id']}). Stations "
                 "set one by one keep their own setting.</span></div>"
                 f"<form method='post' action='/type'><input type='hidden' name='profile' value='{ptype}'>"
                 f"<input type='hidden' name='build' value=''><input type='hidden' name='back' value='/?tab=stations&type={ptype}'>"
                 "<button class='del'>Stop for the whole type</button></form></div>")

    # At a glance, kept up to date by the page's script
    tiles = tile_counts([live_row(s, st_builds[s["key"]], st_ctrl[s["key"]]) for s in stations if s["profile"] == ptype])
    show = show if show in SHOW else ""
    h.append(tiles_html(tiles, lambda k: f"/?tab=stations&type={ptype}" + (f"&show={k}#list" if k else ""), show, ids=True))

    # The type's stations
    esp = ptype in ESP_TYPES
    rows = newest_first(s for s in stations if s["profile"] == ptype)
    if search:
        rows = [s for s in rows if search.lstrip("0") in s["shown_id"].lstrip("0")]
    if show:
        rows = [s for s in rows if shows(show, s, st_builds[s["key"]])]
    h.append(f"<div class='card' id='list'><div class='head'>"
             f"<div class='row' style='gap:12px'><h2>{'Stations: ' + SHOW[show] if show else 'Stations'}</h2><span id='live' class='live-tag'><i></i> Live</span></div>"
             f"<form method='get' action='/' class='row'><input type='hidden' name='tab' value='stations'>"
             f"<input type='hidden' name='type' value='{ptype}'>"
             + (f"<input type='hidden' name='show' value='{show}'>" if show else "")
             + f"<input name='q' value='{esc(search)}' "
             f"placeholder='Find a station ID' size='16'><button class='plain'>Find</button></form></div>"
             "<div class='scroll'><table class='list'><tr><th>Station</th><th>Firmware</th>"
             + "<th>Sent (last day)</th><th>Battery day / night</th><th>Carrier</th>"
             + "<th>Last contact</th><th>Update</th></tr>")
    for s in rows:
        hl = health_of(s)
        cls, label, detail, pct = station_state(s, st_builds[s["key"]])
        a = attention(s, hl)
        dot = (f"<span class='dot js-dot {a[0][0]}' title='{esc(', '.join(t for _, t in a))}'></span>" if a
               else "<span class='dot js-dot'></span>")
        live = pct is not None and pct < 100
        bar = (f"<div class='bar js-bar{' live' if live else ''}'{'' if pct is not None else ' hidden'}>"
               f"<i style='width:{pct or 0}%'></i></div>")
        short = short_text(s, label, st_builds[s["key"]])
        bar += f"<div class='sub js-short'{'' if short else ' hidden'}>{esc(short)}</div>"
        if hl.get("bd") or hl.get("bn"):
            bat = f"{esc(hl.get('bd') or '—')} / {esc(hl.get('bn') or '—')} <span class='mute'>V</span>"
        else:
            bat = "<span class='mute'>—</span>"
        carrier = esc(hl.get("op") or "") + (f" <span class='mute'>{esc(hl['net'])}G</span>" if hl.get("net") in ("2", "4") else "")
        hourly = hourly_text(s)
        middle = (f"<td class='nw'>{sent_text(hl)}<div class='sub js-hourly'{'' if hourly else ' hidden'}>{esc(hourly)}</div></td><td class='nw'>{bat}</td>"
                  f"<td class='nw'>{carrier or '<span class=mute>—</span>'}</td>")
        # Stop, while the update has not reached the unit yet (once downloaded it installs anyway)
        stop = (f"<form method='post' action='/station' class='rowact'><input type='hidden' name='key' value='{esc(s['key'])}'>"
                f"<input type='hidden' name='target' value='hold'><input type='hidden' name='back' value='/?tab=stations&type={ptype}'>"
                "<button class='del small' title='Cancel this station&#39;s update'>Stop</button></form>"
                if label.startswith(STOPPABLE_LABELS) else "")
        fw = (f"<b class='js-ver'>{esc(s['version']) or '—'}</b><div class='sub crc js-crc'>{esc(s['running_crc'])}</div>"
              if esp else fw_text(s, hl))
        h.append(f"<tr data-k='{esc(s['key'])}'><td class='nw'>{dot}<a href='/s?k={esc(s['key'])}'><b>{esc(sid(s))}</b></a></td>"
                 f"<td class='nw'>{fw}</td>{middle}"
                 f"<td class='seen js-seen'>{esc(when(heard_at(s)))}</td>"
                 f"<td class='nw'><div class='upd'><span class='pill js-pill {cls}' title='{esc(detail)}'>{esc(label)}</span>{stop}</div>{bar}"
                 + (f"<div style='margin-top:4px'><span class='pill {st_ctrl[s['key']][0]}'>{esc(st_ctrl[s['key']][1])}</span></div>"
                    if st_ctrl[s["key"]] else "") + "</td></tr>")
    if not rows:
        h.append(f"<tr><td colspan='7' class='mute'>{'No station matches.' if search or show else 'No station of this type has checked in yet.'}</td></tr>")
    h.append("</table></div>")
    if show:
        h.append(f"<p class='hint' style='margin:10px 0 0'>Only {SHOW[show]} stations are shown. "
                 f"<a href='/?tab=stations&type={ptype}'>Show all {_plural(tiles['total'], 'station')}</a></p>")
    if not any(health_of(s) for s in rows) and rows:
        h.append("<p class='hint' style='margin:10px 0 0'>Battery, signal and slot counts come in the daily health "
                 "report: " + ("DWLR firmware DWLR-D15-S.22 on." if ptype in DWLR_TYPES else "ESP32 firmware 6.57 on." if esp else
                               "firmware v6.9.60 on; the last whole day from v6.9.62.")
                 + "</p>")
    h.append("</div>")

    # Send an update, for this type only
    tb = [b for b in builds if b["profile"] == ptype or (b["profile"] == CTRL_PROFILE and ptype in LPC_TYPES)]
    h.append("<div class='card'><h2>Send an update</h2>")
    if not tb:
        h.append(f"<p class='hint' style='margin:0'>No firmware of this type uploaded yet: see "
                 f"<a href='/?tab=firmware&type={ptype}'>Firmware files</a>.</p></div>")
    else:
        opts = "<option value=''>Choose the firmware…</option>" + "".join(
            f"<option value='{b['id']}'>{esc(build_name(b))}{' · ' + esc(b['note']) if b['note'] else ''}</option>" for b in tb)
        follow = sum(1 for s in stations if s["profile"] == ptype and s["target"] == "type")
        held = sum(1 for s in stations if s["profile"] == ptype and s["target"] == "hold")
        ticks = "".join(f"<label class='tick'><input type='checkbox' name='stn' value='{esc(s['key'])}'>"
                        f"<span><b>{esc(sid(s))}</b> <span class='mute'>{esc(s['version'] or 'not seen yet')}</span></span></label>"
                        for s in stations if s["profile"] == ptype)
        h.append("<p class='hint'>Choose the firmware, tick the stations, press Send. Try one station first. "
                 + ("An ESP32 station downloads it over a few slots, checks it, restarts into it and keeps it once it "
                    "has sent a record; otherwise it goes back to its old firmware by itself.</p>" if ptype in ESP_TYPES else
                    "A CTRL file goes to the CTRL board of the ticked stations, after any main-board update; "
                    "they need main firmware v6.9.63 or later.</p>") +
                 f"<form method='post' action='/send' class='stack'><input type='hidden' name='back' value='/?tab=stations&type={ptype}'>"
                 f"<div><label class='f' for='bsel'>1. Firmware</label><select id='bsel' name='build' required>{opts}</select></div>"
                 f"<div><label class='f'>2. Stations</label><div class='ticks'>{ticks or '<span class=mute>None yet.</span>'}</div></div>"
                 "<label class='tick' style='align-self:flex-start'><input type='checkbox' name='all' value='1'>"
                 f"<span>Every station of this type, including ones that check in later</span></label>"
                 f"<label class='tick sure' style='align-self:flex-start'><input type='checkbox' name='sure_all' value='{follow}'>"
                 f"<span>Yes, every one: <b>{_plural(follow, 'station')}</b> now"
                 + (f" ({held} stopped {'one is' if held == 1 else 'ones are'} left out)" if held else "")
                 + ". Tried on one station first?</span></label>"
                 "<div class='row'><button>Send update</button>"
                 "<button class='del' name='act' value='stop' formnovalidate>Stop updates for ticked stations</button></div></form>")
        h.append("</div>")
    h.append("<details><summary>Add a station that hasn't checked in yet</summary>"
             "<form method='post' action='/station/add' class='row' style='margin-top:10px'>"
             f"<input type='hidden' name='back' value='/?tab=stations&type={ptype}'>"
             "<input name='id' placeholder='Station ID, e.g. 001922' size='18' required pattern='[0-9A-Za-z]{1,12}'>"
             "<select name='profile'>" + "".join(f"<option value='{p}'{' selected' if p == ptype else ''}>{t}</option>"
                                                 for p, t in TYPES.items()) +
             "</select><button class='plain'>Add</button></form></details>")

    # Needs attention: this type's stations (the type switch above counts the others).
    # 26 Nov 2026 (user): at the bottom of the Stations tab (it was above the stations list)
    flagged = []
    for s in newest_first(stations):
        if s["profile"] != ptype:
            continue
        a = attention_full(s, health_of(s))
        if a:
            flagged.append((s, a))
    # 14 Dec 2026 (user): Act now (faults, data not arriving: with what to do) apart from Watch
    act = [(st, a) for st, a in flagged if needs_action(a)]
    watch = [(st, a) for st, a in flagged if not needs_action(a)]

    def _rm(st, a):
        if not any(t.startswith("No check-in for") for _, t, _ in a):
            return ""
        return (f"<form method='post' action='/station/delete' class='rowact' onsubmit=\"return confirm('Remove station {esc(sid(st))} from the office page? Its health history goes too; the History tab keeps its events. If the unit checks in again it comes back as a new station.')\">"
                f"<input type='hidden' name='key' value='{esc(st['key'])}'><input type='hidden' name='back' value='/?tab=stations&type={st['profile']}'>"
                "<button class='del small'>Remove</button></form>")

    def _table(items, with_tips):
        out = ["<div class='scroll'><table><tr><th>Station</th><th>What</th></tr>"]
        for st, a in items:
            pills = " ".join(f"<span class='pill {c}' title='{esc(tip)}'>{esc(t)}</span>" for c, t, tip in a)
            line = summary_line(health_of(st))
            tips = ""
            if with_tips:
                todo = [(t, tip) for c, t, tip in a if c == "bad"]
                silent = silent_text(st, health_of(st))
                tips = "".join(f"<div class='hint' style='margin-top:4px'><b>{esc(t)}:</b> {esc(tip)}</div>" for t, tip in todo)
                if silent:
                    tips += f"<div class='hint' style='margin-top:4px'>{esc(silent)}</div>"
            out.append(f"<tr><td class='nw'><a href='/s?k={esc(st['key'])}'><b>{esc(sid(st))}</b></a></td>"
                       f"<td><div class='upd' style='flex-wrap:wrap'>{pills}{_rm(st, a)}</div>{tips}"
                       f"{'<div class=mute style=margin-top:4px>' + line + '</div>' if line else ''}</td></tr>")
        out.append("</table></div>")
        return "".join(out)

    h.append(f"<div class='card' id='act'><h2>Act now <span class='mute' style='font-size:14px;font-weight:500'>{len(act)}</span></h2>")
    if act:
        h.append("<div class='why'>" + "".join(f"<span class='pill bad'>{esc(r)}: {n}</span>" for r, n in reason_counts(act))
                 + "</div>")
        h.append(_table(act, True))
    else:
        h.append("<p class='hint' style='margin:0'><span class='okt'>Nothing.</span> Every station of this type "
                 "checked in within 26 hours and reports no fault.</p>")
    h.append("</div>")
    if watch:
        h.append(f"<div class='card'><details><summary><h2 style='display:inline'>Watch "
                 f"<span class='mute' style='font-size:14px;font-weight:500'>{len(watch)}</span></h2> "
                 "<span class='mute'>worth a glance; the units cope by themselves (hover a pill for what it means)</span></summary>")
        h.append(_table(watch, False))
        h.append("</details></div>")

    # Live: the rows, bars and tiles are redrawn in place (every 3 s while a station is updating), so
    # nothing ticked or typed on the page is lost (it used to reload the whole page every 30 s)
    return "".join(h), live_script(f"/live?type={ptype}")


def command_state(c):
    """(pill class, text) of a command."""
    if c["state"] == "done":
        return "ok", "Done" if c["arg"] else "Answered"
    if c["state"] == "cancel":
        return "off", "Cancelled"
    if c["state"] == "unknown":
        return "bad", "Not known to this firmware"
    if c["state"] == "failed":
        return "bad", "Not done"
    if c["state"] == "badsig":
        return "bad", "Refused: signing keys differ"
    if int(time.time()) - c["at"] > CMD_EXPIRES_S:
        return "bad", "No answer in 48 h"
    if c["sends"] >= CMD_OFFERS and int(time.time()) - c["sent_at"] > 900:
        return "bad", f"No answer after {CMD_OFFERS} tries"
    return ("busy", "Sent, waiting for the answer") if c["sent_at"] else ("wait", "Waiting for the unit")


def command_reply(c):
    """The unit's answer in words (HTML)."""
    if c["arg"] and c["state"] in ("done", "failed"):
        try:
            return esc(json.loads(c["reply"] or "{}").get("m", ""))
        except ValueError:
            return ""
    if c["state"] == "badsig":
        return "LPCOTA_CMD_KEY on the server is not the key in the unit's firmware."
    if c["state"] != "done":
        return ""
    try:
        d = json.loads(c["reply"] or "{}")
    except ValueError:
        d = {}
    if c["cmd"] == "UPDATE" and d.get("upd") == "NO":
        return "<span class='badt'>Not looked for</span>: the slot's record had not reached the server, or sending is stopped. Send it again after that."
    if c["cmd"] == "UPDATE":
        return "Looked for an update in that slot: see Firmware update on the station's page."
    if c["cmd"] == "GPS":
        if not d.get("gps"):
            return "<span class='badt'>No location</span>: none is saved" + (" (search for it on the unit's keypad)." if c["profile"] in LPC_TYPES else " and the network gave none.")
        return fmt_health("gps", d["gps"]) + (" <span class='okt'>fresh</span>" if d.get("fix") == "NEW" else
                                              " <span class='mute'>the saved one" + ("" if c["profile"] in LPC_TYPES else ": the network gave none now") + "</span>")
    if c["cmd"] == "CONFIG":
        mode = {"0": "server 1 only", "1": "server 2 only", "2": "both servers"}.get(d.get("mode", ""), d.get("mode", ""))
        trial = {"1": " (new, on trial)", "2": " (set from the office)", "3": " (the new one was given up)"}.get(d.get("s1t", ""), "")
        bits = [("Sends to", mode), ("Server 1", d["s1"] + trial if d.get("s1") else ""), ("Server 2", d.get("s2") or "none"), ("Office server", d.get("srv")),
                ("SMS office numbers", d.get("nums")), ("Build", d.get("img")), ("Unit", (d.get("unit") or "").strip())]
        out = ", ".join(f"<span class='mute'>{k}</span> {esc(v)}" for k, v in bits if v)
        return out + (", <span class='badt'>sending stopped by SMS</span>" if d.get("stop") == "1" else "")
    out = [fmt_health("hs", d["hs"])] if d.get("hs") else []
    if d.get("bv"):
        out.append(f"battery <b>{esc(d['bv'])} V</b>")
    if d.get("sv"):
        out.append(f"solar {esc(d['sv'])} V")
    net = " ".join(x for x in (f"{d['sig']} dBm" if d.get("sig") else "", f"{d['net']}G" if d.get("net") in ("2", "4") else "",
                               d.get("op") or "") if x)
    if net:
        out.append(esc(net))
    if d.get("q"):
        out.append(f"{esc(d['q'])} record{'' if d['q'] == '1' else 's'} waiting")
    if d.get("sd"):
        out.append("SD card " + fmt_health("sd", d["sd"]))
    if d.get("mob"):
        out.append(f"mobile {esc(d['mob'])}")
    if d.get("sens"):
        out.append(f"sensors {esc(d['sens'])}")
    for k, n in (("rst", "fault restarts"), ("wdt", "watchdog restarts"), ("pon", "power-ons")):
        if d.get(k) not in (None, "", "0"):
            out.append(f"{esc(d[k])} {n} since the last report")
    if d.get("last"):
        out.append(f"last record {esc(d['last'])}")
    if d.get("now"):
        out.append(f"<span class='mute'>unit's clock {esc(d['now'])}</span>")
    return ", ".join(out)


def change_detail(c):
    """What a change was asked for, in words, under its name. A server key is not shown."""
    v = (c["arg"] or "").partition(" ")[2]
    if not v or v == "OFF":
        return ""
    if c["cmd"] == "SET_SERVER_MODE":
        v = {"0": "Server 1 only", "1": "Server 2 only", "2": "Both servers"}.get(v, v)
    elif c["cmd"] in ("SET_SERVER_1", "SET_SERVER_2"):
        d = dict(x.split("=", 1) for x in v.split(";") if "=" in x)
        v = f"{d.get('host', '')}:{d.get('port', '')}{d.get('path', '')}" + (", with a key" if d.get("key") else "")
    elif c["cmd"] == "SET_OTA_SERVER":
        v = v.replace(" ", ":")
    return f"<div class='sub'>{esc(v)}</div>"


def cancel_form(field, v, back, label="Cancel"):
    return (f"<form method='post' action='/cmd/cancel' class='rowact'><input type='hidden' name='{field}' value='{v}'>"
            f"<input type='hidden' name='back' value='{esc(back)}'><button class='del small'>{label}</button></form>")


def command_answer(c):
    a = command_reply(c)
    return f"{a} <span class='mute nw'>· {esc(when(c['done_at']))}</span>" if a and c["done_at"] else a


def commands_rows(con, key):
    """The newest commands of one station."""
    return con.execute("SELECT commands.*, stations.shown_id, stations.profile FROM commands JOIN stations ON stations.key=commands.key"
                       " WHERE commands.key=? ORDER BY commands.id DESC LIMIT 10", (key,)).fetchall()


def command_line(c, back, station):
    """One command to one station: what, when, how it stands and the answer."""
    cls, text = command_state(c)
    a = command_answer(c)
    return (f"<div class='cl'><div class='clh'><div class='clt'><b>{esc(cmd_title(c['cmd']))}</b>{change_detail(c)}</div>"
            + (f"<a class='cls' href='/s?k={esc(c['key'])}'>{esc(sid(c))}</a>" if station else "")
            + f"<span class='pill {cls}'>{esc(text)}</span><span class='clw mute'>{esc(when(c['at']))}</span>"
            f"<span class='cla'>{cancel_form('id', c['id'], back) if cls in ('wait', 'busy') else ''}</span></div>"
            + (f"<div class='clr'>{a}</div>" if a else "") + "</div>")


CMD_PAGE = 20       # Sends on one page of the history
CMD_KIND = {"ok": "done", "bad": "failed", "wait": "waiting", "busy": "waiting", "off": "cancelled"}


def commands_history(con, flt="all", find="", pg=0, opened=()):
    """(HTML, anything waiting, number of pages): one line per Send, its stations shown when opened."""
    groups = {}
    for c in con.execute("SELECT commands.*, stations.shown_id, stations.profile FROM commands JOIN stations ON stations.key=commands.key"
                         " ORDER BY commands.id DESC"):
        groups.setdefault(c["batch"] or -c["id"], []).append(c)
    find, shown, busy = find.strip().lower(), [], False
    for b, rows in groups.items():
        kinds = [CMD_KIND[command_state(c)[0]] for c in rows]
        busy = busy or "waiting" in kinds
        if find:
            kept = [(c, k) for c, k in zip(rows, kinds) if find in sid(c).lower()]
            rows, kinds = [c for c, _ in kept], [k for _, k in kept]
        if rows and (flt == "all" or flt in kinds):
            shown.append((b, rows, kinds))
    pages = max(1, -(-len(shown) // CMD_PAGE))
    pg = max(0, min(pg, pages - 1))
    back, h = "/?tab=commands", []
    for b, rows, kinds in shown[pg * CMD_PAGE:(pg + 1) * CMD_PAGE]:
        if len(rows) == 1:
            h.append(command_line(rows[0], back, True))
            continue
        c, is_open = rows[0], str(b) in opened
        pills = "".join(f"<span class='pill {cls}'>{kinds.count(k)} {k}</span>" for cls, k in
                        (("bad", "failed"), ("wait", "waiting"), ("ok", "done"), ("off", "cancelled")) if k in kinds)
        h.append(f"<div class='cl{' open' if is_open else ''}'><div class='clh'><div class='clt'><b>{esc(cmd_title(c['cmd']))}</b>{change_detail(c)}</div>"
                 f"<button type='button' class='plain small clo' data-b='{b}' aria-expanded='{'true' if is_open else 'false'}'>"
                 f"{_plural(len(rows), 'station')} <i>{'▴' if is_open else '▾'}</i></button><span class='clp'>{pills}</span>"
                 f"<span class='clw mute'>{esc(when(c['at']))}</span>"
                 f"<span class='cla'>{cancel_form('batch', b, back, 'Cancel waiting') if 'waiting' in kinds and b > 0 and not find else ''}</span></div>")
        if is_open:
            order = {"failed": 0, "waiting": 1, "done": 2, "cancelled": 3}
            h.append("<div class='clb'><table class='list'>")
            for k, c in sorted(zip(kinds, rows), key=lambda x: (order[x[0]], sid(x[1]))):
                cls, text = command_state(c)
                h.append(f"<tr><td class='nw'><a href='/s?k={esc(c['key'])}'>{esc(sid(c))}</a></td><td class='nw'><span class='pill {cls}'>{esc(text)}</span></td>"
                         f"<td>{command_answer(c) or '<span class=mute>—</span>'}</td></tr>")
            h.append("</table></div>")
        h.append("</div>")
    if not h:
        h.append("<p class='hint' style='margin:10px 0 0'>" + ("Nothing matches." if groups else "No commands sent yet.") + "</p>")
    if pages > 1:
        h.append(f"<div class='row pager'><button type='button' class='plain small' data-pg='{pg - 1}'{' disabled' if pg == 0 else ''}>Newer</button>"
                 f"<span class='mute'>Page {pg + 1} of {pages}</span>"
                 f"<button type='button' class='plain small' data-pg='{pg + 1}'{' disabled' if pg == pages - 1 else ''}>Older</button></div>")
    return "".join(h), busy


def commands_live(q):
    """JSON for the page's script: the history again, and each station's last contact."""
    key = q.get("k", "")
    with db() as con:
        if key:
            rows = commands_rows(con, key)
            log, seen = station_log(rows), {}
            busy = any(command_state(c)[0] in ("wait", "busy") for c in rows)
        else:
            flt = q.get("f", "all") if q.get("f") in ("waiting", "failed") else "all"
            pg = int(q["p"]) if re.fullmatch(r"[0-9]{1,5}", q.get("p", "")) else 0
            log, busy = commands_history(con, flt, q.get("q", "")[:20], pg, q.get("o", "").split(","))
            seen = {s["key"]: when(heard_at(s)) for s in con.execute("SELECT * FROM stations")}
    return json.dumps({"log": log, "seen": seen, "busy": busy}).encode()


def station_log(rows):
    return "".join(command_line(c, f"/s?k={c['key']}", False) for c in rows)


COMMANDS_JS = """<script>
(function(){
var url=%s,box=document.getElementById('cmdlog'),last='',timer=null,st={f:'all',q:'',p:0,o:[]};
function load(){
  clearTimeout(timer);
  var u=url+(url.indexOf('?')<0?'?f='+st.f+'&q='+encodeURIComponent(st.q)+'&p='+st.p+'&o='+st.o.join(','):'');
  fetch(u,{credentials:'same-origin',cache:'no-store'})
    .then(function(r){if(!r.ok||r.redirected)throw 0;return r.json();})
    .then(function(d){
      if(box&&d.log!==last){box.innerHTML=d.log;last=d.log;}
      document.querySelectorAll('[data-ck]').forEach(function(e){if(d.seen[e.dataset.ck])e.textContent=d.seen[e.dataset.ck];});
      timer=setTimeout(tick,d.busy?10000:30000);})
    .catch(function(){timer=setTimeout(tick,30000);});
}
function tick(){if(document.hidden){timer=setTimeout(tick,5000);return;}load();}
timer=setTimeout(tick,5000);
if(box)box.addEventListener('click',function(e){
  var b=e.target.closest('[data-b]'),p=e.target.closest('[data-pg]');
  if(b){var i=st.o.indexOf(b.dataset.b);if(i<0)st.o.push(b.dataset.b);else st.o.splice(i,1);load();}
  if(p&&!p.disabled){st.p=+p.dataset.pg;load();}});
document.querySelectorAll('[data-hf]').forEach(function(b){b.addEventListener('click',function(){
  document.querySelectorAll('[data-hf]').forEach(function(x){x.classList.toggle('on',x===b);});st.f=b.dataset.hf;st.p=0;load();});});
var hq=document.getElementById('hq'),ht=null;
if(hq)hq.addEventListener('input',function(){clearTimeout(ht);ht=setTimeout(function(){st.q=hq.value;st.p=0;load();},250);});

var form=document.getElementById('cform');if(!form)return;
var $=function(i){return document.getElementById(i);};
var sel=$('ccmd'),find=$('cfind'),type=$('ctype'),ver=$('cver'),all=$('call'),cant=$('ccant'),sure=$('csure'),go=$('cgo');
var rows=[].slice.call(form.querySelectorAll('.crow')),fixed=form.dataset.one||'';
function opt(){return sel.options[sel.selectedIndex].dataset;}
function box1(r){return r.querySelector('input');}
function why(r){return r.dataset.no||(opt().sign?r.dataset.nosign:'')||'';}
function chosen(){return rows.filter(function(r){return box1(r).checked;});}
function plural(n){return n+' station'+(n===1?'':'s');}
function show(){
  var t=find.value.trim().toLowerCase();
  rows.forEach(function(r){
    r.hidden=(t&&r.dataset.t.indexOf(t)<0)||(type.value&&r.dataset.p!==type.value)||(ver.value&&r.dataset.v!==ver.value)||(!!why(r)&&!cant.checked);});
  $('cnone').hidden=rows.some(function(r){return !r.hidden;});
  var v=rows.filter(function(r){return !r.hidden&&!why(r);});
  all.checked=v.length>0&&v.every(function(r){return box1(r).checked;});
  all.disabled=!!opt().one||!v.length;
}
function state(keep){
  var names=fixed?[fixed]:chosen().map(function(r){return r.dataset.n;}),n=names.length,cmd=sel.value;
  if(!fixed){
    $('cpick').textContent=n?plural(n)+' chosen: '+names.slice(0,12).join(', ')+(n>12?' and '+(n-12)+' more':''):'No station chosen';
    $('cclear').hidden=!n;}
  if(!keep)sure.checked=false;
  sure.value=n;
  $('csurebox').hidden=!(opt().sure&&n);
  $('csuretext').textContent='Yes: '+(cmd?sel.options[sel.selectedIndex].text:'')+' on '+(n===1?names[0]:plural(n));
  go.disabled=!cmd||!n||(!!opt().sure&&!sure.checked);
  go.textContent=cmd==='ERASE_DATA'&&n?'Erase all data on '+names[0]:fixed?'Send':n?'Send to '+plural(n):'Send';
  go.classList.toggle('danger',!!opt().one);
}
function command(){
  var d=opt();
  $('ctip').textContent=d.tip||'';
  form.querySelectorAll('[data-for]').forEach(function(e){var on=e.dataset.for===sel.value;e.hidden=!on;e.disabled=!on;});
  var first=true;
  rows.forEach(function(r){var w=why(r),i=box1(r);i.disabled=!!w;if(w||(d.one&&i.checked&&!first))i.checked=false;else if(i.checked)first=false;
    r.classList.toggle('cant',!!w);r.querySelector('.cwhy').textContent=w;});
  if(!fixed)show();state();
}
sel.addEventListener('change',command);sure.addEventListener('change',function(){state(true);});
if(!fixed){
  [find,type,ver,cant].forEach(function(e){e.addEventListener('input',show);});
  find.addEventListener('keydown',function(e){if(e.key==='Enter')e.preventDefault();});
  all.addEventListener('change',function(){rows.forEach(function(r){if(!r.hidden&&!why(r))box1(r).checked=all.checked;});state();});
  rows.forEach(function(r){box1(r).addEventListener('change',function(){
    if(opt().one&&box1(r).checked)rows.forEach(function(x){if(x!==r)box1(x).checked=false;});show();state();});});
  $('cclear').addEventListener('click',function(){rows.forEach(function(r){box1(r).checked=false;});show();state();});
}
command();
})();
</script>"""


def commands_script(key=""):
    return COMMANDS_JS % json.dumps("/cmd/live" + (f"?k={key}" if key else ""))


def command_choice(no_sign="", lpc=False):
    """The command list, its explanation and the fields each command needs. no_sign: why signed ones can't go (one station)."""
    h = ["<select id='ccmd' name='cmd' aria-label='Command'><option value=''>Choose a command…</option>"]
    for group, cmds in CMD_GROUPS:
        h.append(f"<optgroup label='{esc(group)}'>")
        for c in cmds:
            if lpc and c in CMD_NOT_LPC:
                continue
            title, tip = (COMMANDS.get(c) or CHANGES[c])[:2]
            h.append(f"<option value='{c}' data-tip='{esc(tip)}.'" + (" data-sign='1'" if c in CHANGES else "")
                     + (" data-one='1'" if c in CMD_ONE else "") + (" data-sure='1'" if c in CMD_SURE else "")
                     + (" disabled" if no_sign and c in CHANGES else "") + f">{esc(title)}</option>")
        h.append("</optgroup>")
    h.append("</select><p class='hint' id='ctip' style='margin:8px 0 0'></p>")

    def text(name, label, hint="", size=18, kind="text", need=True):
        return (f"<label>{esc(label)}<input type='{kind}' name='{name}' placeholder='{esc(hint)}' size='{size}' autocomplete='off'"
                f"{' required' if need else ''}></label>")
    server = text("host", "Host name or IP", "server.example.com", 24) + text("port", "Port", "80", 6, need=False)
    fields = {"SET_SERVER_1": text("host", "Host name or IP", "server.example.com", 24) + text("port", "Port (80 if empty)", "80", 6, need=False)
                              + text("path", "Path, if it changes", "", 20, need=False) + text("key", "Key, if it changes", "", 14, need=False),
              "SET_SERVER_2": server + text("path", "Path", "/api/data", 20) + text("key", "Key, if any", "", 14, need=False),
              "SET_SERVER_MODE": "<label>Send records to<select name='mode' required><option value=''>Choose…</option><option value='0'>Server 1 only</option>"
                                 "<option value='1'>Server 2 only</option><option value='2'>Both servers</option></select></label>",
              "SIM_NUMBER": text("num", "Office number for the test SMS (one of the unit's)", "10 digits", 14, "tel", need=False)
                            + text("ussd", "USSD code, only if checked on a phone", "like *1#", 10, need=False),
              "ADD_NUM": text("num", "Phone number", "10 digits", 14, "tel"), "DEL_NUM": text("num", "Phone number", "10 digits", 14, "tel"),
              "SET_OTA_SERVER": server, "SET_STN_ID": text("id", "New station ID", "", 14),
              "SET_RF_RES": "<label>Rain for one tip<select name='res' required><option value=''>Choose…</option><option value='0.5'>0.5 mm</option>"
                            "<option value='0.25'>0.25 mm</option></select></label>",
              "RESEND": text("date", "Date of the first record", "", 12, "date")
                        + "<label>First record<input type='time' name='from' step='900' required></label>"
                        + "<label>Last record (leave empty for one)<input type='time' name='to' step='900'></label>"}
    h += [f"<fieldset class='cf' data-for='{c}' hidden disabled>{x}</fieldset>" for c, x in fields.items()]
    return "".join(h)


COMMAND_SEND = ("<label class='tick' id='csurebox' hidden><input type='checkbox' name='sure' id='csure' value=''><span id='csuretext'></span></label>"
                "<div><button id='cgo'>Send</button></div>")


def commands_card(s, rows):
    """The Commands card on a station's page: the same form, for this station only."""
    why = command_block(s)
    h = "<div class='card' id='commands'><h2>Commands</h2>"
    if why:
        h += f"<p class='hint' style='margin:0'><b>Not available.</b> {esc(why)}</p>"
    else:
        no_sign = change_block(s)
        h += ("<p class='hint'>The unit takes commands once an hour, and in each of the next 4 slots after a command or a SEND STATUS.</p>"
              f"<form method='post' action='/cmd' id='cform' class='stack' data-one='{esc(sid(s))}'><input type='hidden' name='stn' value='{esc(s['key'])}'>"
              f"<input type='hidden' name='back' value='/s?k={esc(s['key'])}'><div>{command_choice(no_sign, s['profile'] in LPC_TYPES)}"
              + (f"<p class='hint' style='margin:8px 0 0'>Only status, location, settings and update check for now. {esc(no_sign)}</p>" if no_sign else "")
              + f"</div>{COMMAND_SEND}</form>")
    if rows:
        h += f"<h2 style='margin-top:20px'>Latest</h2><div id='cmdlog' class='clog'>{station_log(rows)}</div>"
    return h + "</div>"


def commands_tab():
    """The Commands page: any command to any number of stations, and what came back."""
    with db() as con:
        stations = newest_first(con.execute("SELECT * FROM stations ORDER BY CAST(key AS INTEGER), key").fetchall())
        log, _ = commands_history(con)
    stations = [s for s in stations if s["profile"] in TYPES]

    def tname(s):
        return TYPES[s["profile"]].replace("ESP32 · ", "", 1)
    types = sorted({tname(s) for s in stations})
    vers = sorted({cmd_version(s) or "?" for s in stations}, reverse=True)
    old = [sid(s) for s in stations if CMD_KEY_OLD and s["qsig"] and s["qkey"] != key_mark(CMD_KEY)]
    h = ["<div class='here' style='margin-bottom:16px'><h1>Commands</h1></div>"
         + (f"<div class='banner'><div><b>New signing key</b><span>{f'Still on the old one: {esc(some_names(old, 20))}. Update their firmware' if old else 'No station uses the old one: take LPCOTA_CMD_KEY_OLD out of ota.env'}.</span></div></div>"
            if CMD_KEY_OLD else "") + "<div class='card'><form method='post' action='/cmd' id='cform' class='stack'>"
         "<input type='hidden' name='back' value='/?tab=commands'>"
         f"<div><h2 class='cstep'>1. Command</h2>{command_choice()}</div><div><h2 class='cstep'>2. Stations</h2>"
         "<div class='row'><input id='cfind' type='search' placeholder='Find a station' aria-label='Find a station' size='16'>"
         "<select id='ctype' aria-label='Type'><option value=''>All types</option>" + "".join(f"<option>{esc(t)}</option>" for t in types) + "</select>"
         "<select id='cver' aria-label='Firmware'><option value=''>All firmware</option>" + "".join(f"<option>{esc(v)}</option>" for v in vers) + "</select>"
         "<label class='mute' style='font-size:13px'><input type='checkbox' id='ccant'> Show stations that can't take it</label></div>"
         "<div class='cpick'><table class='list'><thead><tr><th><input type='checkbox' id='call' aria-label='Tick every station shown'></th><th>Station</th><th>Type</th>"
         "<th>Firmware</th><th>Last contact</th></tr></thead><tbody>"]
    for s in stations:
        no, ver = command_block(s), cmd_version(s) or "?"
        h.append(f"<tr class='crow' data-t='{esc((sid(s) + ' ' + tname(s)).lower())}' data-n='{esc(sid(s))}' data-p='{esc(tname(s))}' data-v='{esc(ver)}'"
                 f" data-no='{esc(no)}' data-nosign='{esc(change_block(s))}'><td><input type='checkbox' name='stn' value='{esc(s['key'])}' id='c_{esc(s['key'])}'></td>"
                 f"<td class='nw'><label for='c_{esc(s['key'])}'><b>{esc(sid(s))}</b></label></td><td class='nw'>{esc(tname(s))}</td><td class='nw'>{esc(ver)}</td>"
                 f"<td class='seen'><span data-ck='{esc(s['key'])}'>{esc(when(heard_at(s)))}</span><div class='sub cwhy' style='white-space:normal'></div></td></tr>")
    h.append("</tbody></table><p class='hint' id='cnone' style='margin:12px 14px' hidden>No station to show. Commands need ESP32 firmware 7.06 or LPC firmware 7.07.</p></div>"
             "<div class='row' style='margin-top:10px'><span id='cpick'></span><button type='button' class='plain small' id='cclear' hidden>Clear</button></div></div>"
             f"{COMMAND_SEND}</form></div><div class='card'><div class='head' style='margin-bottom:6px'><h2>Sent commands</h2><div class='row'>"
             "<span class='theme'><button type='button' class='on' data-hf='all'>All</button><button type='button' data-hf='waiting'>Waiting</button>"
             "<button type='button' data-hf='failed'>Failed</button></span><input id='hq' type='search' placeholder='Station' aria-label='Find a station in the history' size='12'>"
             "</div></div><p class='hint'>Units ask for commands once an hour, and in each of the next 4 slots after a command or a SEND STATUS. "
             f"One not answered in 48 hours, or after {CMD_OFFERS} tries, is dropped.</p><div id='cmdlog' class='clog'>{log}</div></div>")
    return "".join(h), commands_script()


def mobile_rows(s):
    """18 Dec 2026 (user): the unit's mobile number and SIM, and a box to type the number when the unit can't find it."""
    if s["mobile"]:
        num = (f"<b>{esc(s['mobile'])}</b> <span class='mute'>{esc(MOBILE_FROM.get(s['mobile_src'], s['mobile_src']))}"
               f"{', ' + esc(when(s['mobile_at'])) if s['mobile_at'] else ''}</span>")
    else:
        num = "<span class='mute'>not known: use Find SIM number and test SMS, or type it here</span>"
    form = (f"<form method='post' action='/station/mobile' class='row' style='gap:8px;margin-top:6px'>"
            f"<input type='hidden' name='key' value='{esc(s['key'])}'><input name='mobile' type='tel' size='14' maxlength='16' "
            f"placeholder='10 or 13 digits' aria-label='Mobile number' autocomplete='off'><button class='plain'>Save</button></form>")
    return (f"<div><span>Mobile number</span><span>{num}{form}</span></div>"
            f"<div><span>SIM (ICCID)</span><span class='crc'>{esc(s['iccid']) or '<span class=mute>not reported yet (firmware 7.07 on)</span>'}</span></div>")


def station_page(key, message=""):
    with db() as con:
        s = con.execute("SELECT * FROM stations WHERE key=?", (key,)).fetchone()
        if s is None:
            return None
        build = target_build(con, s)
        builds = con.execute("SELECT * FROM builds WHERE profile=? ORDER BY id DESC", (s["profile"],)).fetchall()
        cbuild = ctrl_build(con, s)
        cbuilds = con.execute("SELECT * FROM builds WHERE profile=? ORDER BY id DESC", (CTRL_PROFILE,)).fetchall()
        reports = con.execute("SELECT * FROM health WHERE key=? ORDER BY id DESC LIMIT 90", (key,)).fetchall()
        events = con.execute("SELECT * FROM events WHERE station=? ORDER BY id DESC LIMIT ?",
                             (s["shown_id"], EVENTS_PER_STATION)).fetchall()
        cmds = commands_rows(con, key)
    hl = health_of(s)
    cls, label, detail, pct = station_state(s, build)
    af = attention_full(s, hl)
    a = [(c, t) for c, t, _ in af]
    back = f"/?tab=stations&type={s['profile']}"
    h = [f"<div data-k='{esc(s['key'])}'><a class='back' href='{back}'>← {esc(TYPES.get(s['profile'], '?'))} stations</a>"]

    # Summary
    pills = (" ".join(f"<span class='pill {c}' title='{esc(tip)}'>{esc(t)}</span>" for c, t, tip in af)
             or "<span class='pill ok'>No problem reported</span>")
    # 14 Dec 2026 (user): say what each problem means and what to do
    todo = "".join(f"<li><b>{esc(t)}</b> <span class='mute'>({'act now' if c == 'bad' else 'watch'})</span>: {esc(tip)}</li>"
                   for c, t, tip in af)
    todo = f"<ul class='hint' style='margin:12px 0 0;padding-left:18px'>{todo}</ul>" if todo else ""
    fw = (f"<b class='js-ver'>{esc(s['version']) or '—'}</b>" if s["profile"] in ESP_TYPES else fw_text(s, hl))
    h.append(f"<div class='card'><div class='hero'><h1>"
             f"{esc(sid(s))} <span class='fam {group_of(s['profile'])[1]}'>{group_of(s['profile'])[0]}</span> "
             f"<span class='mute' style='font-size:15px;font-weight:500'>{esc(TYPES.get(s['profile'], '?').split(' · ', 1)[-1])}</span></h1>"
             f"<div>{pills}</div></div>"
             + (f"<p class='msg bad' style='margin:14px 0 0'>{esc(silent_text(s, hl))}</p>" if silent_text(s, hl) else "")
             + todo
             + f"<div class='kv' style='margin-top:16px'>"
             f"<div><span>Firmware</span><span>{fw} <span class='crc js-crc'>{esc(s['running_crc'])}</span></span></div>"
             f"<div><span>Last contact</span><span class='js-seen'>{esc(when(heard_at(s)))}</span></div>"
             + (f"<div><span>At its last hourly contact</span><span><span class='js-hourly'>{esc(hourly_text(s))}</span></span></div>"
                if hourly_text(s) else "")
             + (f"<div><span>Last check for updates</span><span>{esc(when(s['last_seen']))}</span></div>" if s["poll_at"] else "")
             + f"<div><span>Last firmware change</span><span>{fw_change_text(s)}</span></div>"
             + (f"<div><span>Board</span>{board_name(s['profile'])}</div>" if s["profile"] in ESP_TYPES else "")
             + f"<div><span>Last health report</span>{esc(when(s['health_at'])) if s['health_at'] else '<span class=mute>none yet (firmware ' + ('DWLR-D15-S.22' if s['profile'] in DWLR_TYPES else '6.57' if s['profile'] in ESP_TYPES else 'v6.9.60') + ' on)</span>'}</div>" +
             (f"<div><span>Last SEND STATUS on the unit</span><span>{esc(when(s['kp_at']))}"
                + (f"<br><span class='mute'>{esc(keypad_text(json.loads(s['kp'] or '{}')))}</span>" if s["kp"] else "")
                + "</span></div>" if s["kp_at"] else "")
             + mobile_rows(s)
             + f"<div><span>From address</span><span class='crc'>{esc(s['last_ip'])}</span></div></div></div>")

    if s["profile"] not in DWLR_TYPES:
        h.append(commands_card(s, cmds))

    # Health: the daily report comes with the check (LPC1768; ESP32 from firmware 6.57)
    # Health: shown for every station; an ESP32 station without a report yet says which firmware sends it
    esp_first = ("DWLR-D15-S.22" if s["profile"] in DWLR_TYPES else "6.57") if s["profile"] in ESP_TYPES else ""
    if not hl and esp_first:
        h.append("<div class='card'><h2>Health</h2><p class='hint' style='margin:0'>No daily health report yet. "
                 f"It comes once a day with the unit's 13:00 check (up to 45 min later by station number), from firmware "
                 f"<b>{esp_first}</b> on; this station runs <b>{esc(s['version'] or 'unknown')}</b>. "
                 "The first report follows the first whole day (08:45 to 08:30) on that firmware.</p></div>")
    if hl or s["profile"] not in ESP_TYPES:
        old_report = bool(hl) and hl.get("sent") in (None, "")
        when_txt = "about 13:00 (up to 45 min later by station number)" if s["profile"] in ESP_TYPES else "12:30-14:15"
        h.append(f"<div class='card'><h2>Health</h2><p class='hint'>From the daily report at {when_txt}, about the day "
                 "08:45 to 08:30 before it." + (" <b>This report is from firmware before v6.9.62</b>, which doesn't send "
                                                "the day's counts or battery averages." if old_report else "") +
                 "</p><div class='kv'>")
        for label_, value in health_rows(s, hl):
            h.append(f"<div><span>{esc(label_)}</span><span>{value}</span></div>")
        h.append("</div></div>")

    # Health history: the pattern over the last days first (user, 22 Nov 2026), the table under it
    charts = health_charts(reports, s["profile"])
    h.append("<div class='card'><h2>Health history</h2>" + (charts or "<p class='hint' style='margin:0'>No health report yet: "
             "the charts start with the first daily report.</p>"))
    if reports:
        h.append(f"<details class='tbl'><summary>Table of the reports ({len(reports)})</summary><div class='scroll'>"
                 "<table><tr><th>Received</th>" + "".join(f"<th>{esc(t)}</th>" for t, _ in HISTORY_COLS) + "</tr>")
        for r in reports:
            try:
                d = json.loads(r["data"])
            except ValueError:
                d = {}
            h.append(f"<tr><td class='nw'>{esc(when(r['at']))}</td>" +
                     "".join(f"<td class='nw'>{fn(d)}</td>" for _, fn in HISTORY_COLS) + "</tr>")
        h.append("</table></div></details>")
    h.append("</div>")

    # Update
    opts = [("type", "Follow the type's update"), ("hold", "No update (stopped)")] + [
        (str(b["id"]), build_name(b)) for b in builds]
    sel = "".join(f"<option value='{esc(v)}'{' selected' if v == s['target'] else ''}>{esc(t)}</option>" for v, t in opts)
    live = pct is not None and pct < 100
    bar = (f"<div class='prog js-bar-wrap'><div class='bar big js-bar{' live' if live else ''}'{'' if pct is not None else ' hidden'}>"
           f"<i style='width:{pct or 0}%'></i></div><span class='js-pct'>{'' if pct is None else str(pct) + '%'}</span></div>")
    held = held_back(s, build)
    steps = stepper(s, label) if build is not None and s["target"] != "hold" and not held else ""
    older = held and current_result(s, build).startswith("older")
    target_txt = (f"<p class='hint' style='margin:4px 0 0'>{'Set update (not sent)' if held else 'Target'}: "
                  f"<b>{esc(build['version'])}</b> <span class='crc'>{esc(build['image_crc'])}</span>"
                  + (" · older than the firmware it runs" if older else " · another build of the version it runs" if held else "")
                  + "</p>" if build is not None else "")
    h.append(f"<div class='card'><div class='head'><div class='row' style='gap:12px'><h2>Firmware update</h2>"
             f"<span id='live' class='live-tag'><i></i> Live</span></div>"
             f"<span class='pill js-pill {cls}'>{esc(label)}</span></div>{target_txt}{steps}{bar}"
             f"<p class='hint js-detail'{'' if detail else ' hidden'}>{esc(detail)}</p>"
             f"<form method='post' action='/station' class='row' style='margin-top:10px'><input type='hidden' name='key' value='{esc(s['key'])}'>"
             f"<input type='hidden' name='back' value='/s?k={esc(s['key'])}'><label class='mute' for='tsel'>Update target</label>"
             f"<select id='tsel' name='target'>{sel}</select><button>Set</button>"
             + ("<button class='del' name='target' value='hold' formnovalidate>Stop update</button>"
                if s["target"] != "hold" and label.startswith(STOPPABLE_LABELS) else "") + "</form>"
             + (f"<form method='post' action='/station/downgrade' class='row' style='margin-top:10px' "
                f"onsubmit=\"return confirm('Send {esc(build['version'])} to {esc(sid(s))}? It runs {esc(s['version'] or '?')}"
                + (", which is newer. The unit goes back to " if older else ", another build of the same version. The unit gets this file of ")
                + f"{esc(build['version'])} at its next check.')\">"
                f"<input type='hidden' name='key' value='{esc(s['key'])}'><input type='hidden' name='crc' value='{esc(build['image_crc'])}'>"
                f"<button class='del'>Send it anyway</button><span class='mute'>"
                + ("takes the unit back to the older " if older else "replaces its build with this file of ")
                + f"{esc(build['version'])}</span></form>" if held else ""))
    # v6.9.63: CTRL (LPC1768 stations only: ESP32 stations have no CTRL board)
    if s["profile"] in ESP_TYPES:
        h.append("</div>")
    else:
        cst = ctrl_state(s, cbuild)
        copts = [("", "Nothing")] + [(str(b["id"]), build_name(b)) for b in cbuilds]
        csel = "".join(f"<option value='{esc(v)}'{' selected' if v == (s['ctrl_target'] or '') else ''}>{esc(t)}</option>" for v, t in copts)
        h.append(f"<h2 style='margin-top:18px'>CTRL firmware</h2><p class='hint'>Running CRC "
                 f"<span class='crc'>{esc(s['ctrl_crc']) or '— (main firmware before v6.9.63 does not say)'}</span></p>"
                 + (f"<p style='margin:0 0 6px'><span class='pill {cst[0]}'>{esc(cst[1])}</span></p>" if cst else "") +
                 f"<form method='post' action='/station/ctrl' class='row'><input type='hidden' name='key' value='{esc(s['key'])}'>"
                 f"<input type='hidden' name='back' value='/s?k={esc(s['key'])}'><label class='mute' for='csel'>Gets</label>"
                 f"<select id='csel' name='target'>{csel}</select><button>Set</button></form></div>")

    # Events (every station: an ESP32 station's update steps show here too)
    h.append(f"<div class='card'><h2>Events</h2><p class='hint'>The last {EVENTS_PER_STATION}, newest first.</p>"
             "<div class='scroll'><table><tr><th>When</th><th>What happened</th></tr>")
    for e in events:
        t = e["text"]
        h.append(f"<tr><td class='nw'>{esc(when(e['at']))}</td><td class='{event_class(t)}'>{esc(t)}</td></tr>")
    if not events:
        h.append("<tr><td colspan='2' class='mute'>Nothing yet.</td></tr>")
    h.append("</table></div></div>")
    # Remove the station (e.g. a stale one): stations row and health history; events stay in History
    stale = bool(heard_at(s)) and int(time.time()) - heard_at(s) > STALE_AFTER_S
    h.append("<div class='card danger'><div class='head'><div><h2>Remove station</h2><p class='hint' style='margin:4px 0 0'>"
             + ("This station has not checked in for over 26 hours. " if stale else "")
             + "Removes it from this page with its health history. The History tab keeps its events. "
             "If the unit checks in again, it comes back as a new station.</p></div>"
             + f"<form method='post' action='/station/delete' class='rowact' onsubmit=\"return confirm('Remove station {esc(sid(s))} from the office page? Its health history goes too; the History tab keeps its events. If the unit checks in again it comes back as a new station.')\">"
                     f"<input type='hidden' name='key' value='{esc(s['key'])}'><input type='hidden' name='back' value='/?tab=stations&type={s['profile']}'>"
             "<button class='del'>Remove station</button></form></div></div>")
    h.append("</div>")
    return page(f"Station {sid(s)}", "".join(h), "stations", message, live_script(f"/live?k={s['key']}") + commands_script(s["key"]) + HEALTH_CHART_JS,
                ptype=s["profile"], type_bar_shown=False)


def firmware_tab(ptype):
    with db() as con:
        ctrl_too = CTRL_PROFILE if ptype in LPC_TYPES else ptype     # ESP32 stations have no CTRL board
        builds = con.execute("SELECT * FROM builds WHERE profile IN (?,?) ORDER BY profile, id DESC", (ptype, ctrl_too)).fetchall()
        targets = {r["build_id"] for r in con.execute("SELECT build_id FROM type_targets WHERE build_id IS NOT NULL")}
        used_by = {}
        for s in con.execute("SELECT shown_id, profile, target FROM stations WHERE target NOT IN ('type','hold')"):
            used_by.setdefault(int(s["target"]), []).append(sid(s))
        for s in con.execute("SELECT shown_id, profile, ctrl_target FROM stations WHERE ctrl_target != ''"):
            if s["ctrl_target"].isdigit():
                used_by.setdefault(int(s["ctrl_target"]), []).append(sid(s) + " (CTRL)")
    # 23 Nov 2026: Firmware files sits inside its station group, so it explains that group's files only
    if ptype in LPC_TYPES:
        what = ("The file that goes on the SD card: <code>fw_ksn_trg.hex</code>, <code>fw_bihar.hex</code> or "
                "<code>fw_ksn_tws.hex</code>, or <code>ctrl.hex</code> for the CTRL board (one file for every LPC type).")
        accept = ".hex"
    elif ptype in DWLR_TYPES:
        what = "The DWLR build's <code>.bin</code> (DWLR-D15-S.13 or later)."
        accept = ".bin"
    else:
        what = ("The build's <code>.bin</code> (AIO9 v6.56 or later). Its station type and display (Nuvoton or Matrix) "
                "are read from the file. For 4 MB units upload the 4 MB build.")
        accept = ".bin"
    h = ["<div class='card'><h2>Upload firmware</h2>"
         f"<ol class='steps'><li>{what}</li>"
         "<li>The station type and version are read from the file. A damaged or wrong file is refused.</li>"
         "<li>It is filed under its own type: a file of another type shows under that type.</li>"
         f"<li>Uploading sends it to nobody. Choose stations under <a href='/?tab=stations&type={ptype}'>Stations</a>.</li></ol>"
         "<form method='post' action='/upload' enctype='multipart/form-data' class='stack'>"
         f"<input type='hidden' name='back' value='/?tab=firmware&type={ptype}'>"
         f"<div><label class='f'>File</label><input type='file' name='file' accept='{accept}' required></div>"
         "<div><label class='f'>Note (optional)</label><input name='note' placeholder='e.g. SMS fix, for test team' size='34' maxlength='60'></div>"
         "<div><button>Upload</button></div></form></div>"]
    h.append(f"<div class='card'><h2>Firmware files{' (and CTRL board files)' if ptype in LPC_TYPES else ''}</h2><div class='scroll'><table>"
             "<tr><th>Version</th><th>Type</th><th>Uploaded</th><th>Note</th><th>Set for</th><th></th></tr>")
    for b in builds:
        users = []
        if b["id"] in targets:
            users.append(f"all {TYPES.get(b['profile'], '?')}")
        users += used_by.get(b["id"], [])
        h.append(f"<tr><td class='nw'><b>{esc(b['version'])}</b> <span class='mute'>#{b['id']}</span><br>"
                 f"<span class='crc'>CRC {esc(b['image_crc'])} · {b['size'] // 1024} KB</span></td>"
                 f"<td class='nw'>{esc(TYPES.get(b['profile'], 'LPC CTRL board, every LPC type'))}</td><td>{esc(when(b['uploaded_at']))}</td>"
                 f"<td>{esc(b['note'])}</td><td>{esc(', '.join(users)) or '<span class=mute>nobody</span>'}</td>"
                 f"<td><form method='post' action='/build/delete' onsubmit=\"return confirm('Delete {esc(b['version'])} (#{b['id']})?')\">"
                 f"<input type='hidden' name='back' value='/?tab=firmware&type={ptype}'>"
                 f"<input type='hidden' name='id' value='{b['id']}'><button class='del small'>Delete</button></form></td></tr>")
    if not builds:
        h.append(f"<tr><td colspan='6' class='mute'>No {esc(TYPES[ptype])} firmware uploaded yet.</td></tr>")
    h.append("</table></div></div>")
    return "".join(h)


def history_tab(ptype):
    with db() as con:
        # Office events of no type show under every type, except CTRL files: only LPC stations have a CTRL board
        ctrl_ok = 1 if ptype in LPC_TYPES else 0
        events = con.execute("SELECT * FROM events WHERE profile=? OR (profile IS NULL AND (? OR text NOT LIKE '%CTRL%'))"
                             " ORDER BY id DESC LIMIT 300", (ptype, ctrl_ok)).fetchall()
    h = [f"<div class='card'><h2>History</h2><p class='hint'>The newest first, the last {EVENTS_PER_STATION} of each station. "
         "Office events of no type (password) show under every type; CTRL file events under the LPC types.</p><div class='scroll'><table>"
         "<tr><th>When</th><th>Station</th><th>What happened</th></tr>"]
    for e in events:
        t = e["text"]
        cls = event_class(t)
        h.append(f"<tr><td class='nw'>{esc(when(e['at']))}</td><td class='nw'>{esc(sid({'shown_id': e['station'], 'profile': e['profile']})) or '<span class=mute>office</span>'}</td>"
                 f"<td class='{cls}'>{esc(t)}</td></tr>")
    if not events:
        h.append("<tr><td colspan='3' class='mute'>Nothing yet.</td></tr>")
    h.append("</table></div></div>")
    return "".join(h)


def password_tab():
    return ("<div class='card pw'><h2>Change the password</h2>"
            f"<p class='hint'>The user name stays <b>{esc(ADMIN_USER)}</b>. At least 8 characters. "
            "Everyone else logged in is logged out.</p>"
            "<form method='post' action='/password' class='stack'>"
            "<div><label class='f'>Current password</label><input type='password' name='current' autocomplete='current-password' required></div>"
            "<div><label class='f'>New password</label><input type='password' name='new' autocomplete='new-password' minlength='8' required></div>"
            "<div><label class='f'>New password again</label><input type='password' name='new2' autocomplete='new-password' minlength='8' required></div>"
            "<div><button>Change password</button></div></form></div>")


def home_tab(show=""):
    """26 Nov 2026 (user): the main page after login. It used to open the type with the most stations (DWLR):
    now one overview of every group and type, each row leading to that type's stations."""
    with db() as con:
        stations = con.execute("SELECT * FROM stations").fetchall()
        targets = {r["profile"]: r["build_id"] for r in con.execute("SELECT * FROM type_targets")}
        builds = {b["id"]: b for b in con.execute("SELECT id, version FROM builds")}
        st_builds = {s["key"]: target_build(con, s) for s in stations}
    per = {p: {"n": 0, "look": 0, "busy": 0, "ok": 0, "seen": 0} for p in TYPES}
    for s in stations:
        if s["profile"] not in per:
            continue
        r = per[s["profile"]]
        cls = station_state(s, st_builds[s["key"]])[0]
        r["n"] += 1
        r["look"] += needs_action(attention(s, health_of(s)))
        r["busy"] += cls == "busy"
        r["ok"] += cls == "ok"
        r["seen"] = max(r["seen"], heard_at(s))
    tot = {k: sum(r[k] for r in per.values()) for k in ("n", "look", "busy", "ok")}
    show = show if show in SHOW else ""
    h = [tiles_html({"total": tot["n"], "look": tot["look"], "busy": tot["busy"], "ok": tot["ok"]},
                    lambda k: "/?tab=home" + (f"&show={k}#list" if k else ""), show)]
    if show:
        h.append(home_list(show, [s for s in stations if s["profile"] in per], st_builds))
    for name, cls, group in GROUPS:
        used = [p for p in group if per[p]["n"] or p in targets]
        h.append(f"<div class='card'><div class='head'><h2><span class='fam {cls}'>{esc(name)}</span></h2>"
                 f"<span class='mute'>{_plural(sum(per[p]['n'] for p in group), 'station')}</span></div>")
        if not used:
            h.append("<p class='hint' style='margin:0'>No station of this group has checked in yet.</p></div>")
            continue
        h.append("<div class='scroll'><table class='list'><tr><th>Type</th><th>Stations</th><th>Act now</th>"
                 "<th>Updating now</th><th>Whole-type update</th><th>Latest contact</th></tr>")
        for p in used:
            r = per[p]
            wb = builds.get(targets.get(p))
            look = (f"<a href='/?tab=stations&type={p}&show=act#list'><span class='pill bad'>{r['look']}</span></a>"
                    if r["look"] else "<span class='mute'>—</span>")
            busy = (f"<a href='/?tab=stations&type={p}&show=busy#list'><span class='pill busy'>{r['busy']}</span></a>"
                    if r["busy"] else "<span class='mute'>—</span>")
            h.append(f"<tr><td class='nw'><a href='/?tab=stations&type={p}'><b>{esc(type_label(p))}</b></a></td>"
                     f"<td>{r['n']}</td><td>{look}</td><td>{busy}</td>"
                     f"<td class='nw'>{esc(wb['version']) if wb else '<span class=mute>none</span>'}</td>"
                     f"<td class='seen'>{esc(when(r['seen'])) if r['seen'] else '<span class=mute>—</span>'}</td></tr>")
        h.append("</table></div></div>")
    return "".join(h)


def home_list(show, stations, st_builds):
    """The main page's list behind a tile: the stations of every type that the tile counts."""
    rows = newest_first(s for s in stations if shows(show, s, st_builds[s["key"]]))
    h = [f"<div class='card' id='list'><div class='head'><h2>{SHOW[show]} <span class='mute' style='font-size:14px;"
         f"font-weight:500'>{len(rows)}</span></h2><a href='/?tab=home'>Show all types</a></div>"]
    if show == "act" and rows:
        items = [(s, attention_full(s, health_of(s))) for s in rows]
        h.append("<div class='why'>" + "".join(f"<span class='pill bad'>{esc(r)}: {n}</span>" for r, n in reason_counts(items))
                 + "</div>")
    if not rows:
        h.append("<p class='hint' style='margin:0'>None.</p></div>")
        return "".join(h)
    h.append("<div class='scroll'><table class='list'><tr><th>Station</th><th>Type</th><th>"
             + ("What" if show == "act" else "Update") + "</th><th>Last contact</th></tr>")
    for s in rows:
        if show == "act":
            what = " ".join(f"<span class='pill {c}' title='{esc(tip)}'>{esc(t)}</span>"
                            for c, t, tip in attention_full(s, health_of(s)) if c == "bad")
        else:
            _, label, detail, _ = station_state(s, st_builds[s["key"]])
            what = f"<span class='pill {show}' title='{esc(detail)}'>{esc(label)}</span>"
        h.append(f"<tr><td class='nw'><a href='/s?k={esc(s['key'])}'><b>{esc(sid(s))}</b></a></td>"
                 f"<td class='nw'><a href='/?tab=stations&type={s['profile']}'>{esc(TYPES.get(s['profile'], '?'))}</a></td>"
                 f"<td><div class='upd' style='flex-wrap:wrap'>{what}</div></td>"
                 f"<td class='seen'>{esc(when(heard_at(s)))}</td></tr>")
    h.append("</table></div></div>")
    return "".join(h)


def find_page(q):
    """18 Dec 2026: the station search in the top bar, over every type."""
    q = re.sub(r"[^0-9A-Za-z]", "", q)[:22]
    with db() as con:
        stations = con.execute("SELECT * FROM stations").fetchall()
        st_builds = {s["key"]: target_build(con, s) for s in stations}
    want = q.lstrip("0").upper()
    # 18 Dec 2026: also a mobile number (5 digits or more of it) or an ICCID
    rows = [s for s in stations if want and (want in sid(s).upper().lstrip("E0") or want in s["key"].upper()
                                             or (len(q) >= 5 and q.isdigit() and (q in (s["mobile"] or "") or q in (s["iccid"] or ""))))] if q else []
    if len(rows) == 1:
        return None, rows[0]["key"]
    h = [f"<div class='card'><div class='head'><h2>Stations matching “{esc(q)}” <span class='mute' style='font-size:14px;"
         f"font-weight:500'>{len(rows)}</span></h2></div>"]
    if not rows:
        h.append("<p class='hint' style='margin:0'>No station has that number. Type part of the station ID, e.g. 1982.</p></div>")
        return "".join(h), None
    h.append("<div class='scroll'><table class='list'><tr><th>Station</th><th>Type</th><th>Firmware</th><th>Update</th>"
             "<th>Last contact</th></tr>")
    for s in newest_first(rows):
        _, label, detail, _ = station_state(s, st_builds[s["key"]])
        cls = station_state(s, st_builds[s["key"]])[0]
        h.append(f"<tr><td class='nw'><a href='/s?k={esc(s['key'])}'><b>{esc(sid(s))}</b></a></td>"
                 f"<td class='nw'><a href='/?tab=stations&type={s['profile']}'>{esc(TYPES.get(s['profile'], '?'))}</a></td>"
                 f"<td class='nw'>{esc(s['version'] or '—')}</td>"
                 f"<td><span class='pill {cls}' title='{esc(detail)}'>{esc(label)}</span></td>"
                 f"<td class='seen'>{esc(when(heard_at(s)))}</td></tr>")
    h.append("</table></div></div>")
    return "".join(h), None


def office_page(tab, message="", q=None):
    q = q or {}
    if tab == "password":
        return page("Password", password_tab(), tab, message)
    if tab == "commands":
        body, script = commands_tab()
        return page("Commands", body, tab, message, script)
    if tab == "home":
        return page("AIO Stations", home_tab(q.get("show", "")), tab, message)
    try:
        ptype = int(q.get("type", ""))
    except ValueError:
        ptype = -1
    ptype = pick_type(ptype)
    name = TYPES[ptype]
    if tab == "firmware":
        return page(f"{name} firmware", firmware_tab(ptype), tab, message, ptype=ptype)
    if tab == "history":
        return page(f"{name} history", history_tab(ptype), tab, message, ptype=ptype)
    body, script = stations_tab(ptype, q.get("q", "").strip()[:12], q.get("show", ""))
    return page(f"{name} stations", body, "stations", message, script, ptype=ptype)


def login_page(error=""):
    err = f"<p class='badt'>{esc(error)}</p>" if error else ""
    return page("Log in", f"<div class='card login'><div class='brand'><span class='mark'>AIO</span><span><b>AIO Stations</b>"
                "<small>Firmware updates &amp; health</small></span></div>"
                f"<p class='hint'>Log in to continue.</p>{err}"
                "<form method='post' action='/login'>"
                "<input name='user' placeholder='User' autocomplete='username' required>"
                "<input name='password' type='password' placeholder='Password' autocomplete='current-password' required>"
                "<button>Log in</button></form></div>")


def parse_multipart(ctype, body):
    m = re.search(r'boundary="?([^";]+)"?', ctype)
    if not m:
        return {}
    parts = {}
    for seg in body.split(b"--" + m.group(1).encode())[1:]:
        if seg.startswith(b"--"):
            break
        head, _, data = seg.partition(b"\r\n\r\n")
        if data.endswith(b"\r\n"):
            data = data[:-2]
        name = re.search(rb'name="([^"]*)"', head)
        if name:
            parts[name.group(1).decode("utf-8", "replace")] = data
    return parts


def do_upload(parts):
    data = parts.get("file", b"")
    note = parts.get("note", b"").decode("utf-8", "replace").strip()[:60]
    if not data:
        return "No file chosen.", None
    try:
        if data[:1] == b"\xe9":
            profile, version, image_crc, _ = parse_esp_bin(data)
        else:
            profile, version, image_crc, _ = parse_firmware_hex(data)
    except ValueError as e:
        return f"File refused: {e}", None
    image_crc = f"{image_crc:08X}"
    file_crc = f"{zlib.crc32(data) & 0xFFFFFFFF:08X}"
    with _db_lock, db() as con:
        same = con.execute("SELECT id FROM builds WHERE file_crc=? OR image_crc=?", (file_crc, image_crc)).fetchone()
        if same:
            return f"Build #{same['id']} is this same firmware: nothing uploaded.", profile
        cur = con.execute("INSERT INTO builds (profile, version, image_crc, file_crc, size, note, uploaded_at)"
                          " VALUES (?,?,?,?,?,?,?)", (profile, version, image_crc, file_crc, len(data), note, int(time.time())))
        build_id = cur.lastrowid
        tmp = os.path.join(BUILDS_DIR, f"{build_id}.tmp")
        with open(tmp, "wb") as f:
            f.write(data)
        os.replace(tmp, build_file(build_id, profile))
        kind = TYPES.get(profile, "CTRL")
        add_event(con, "", f"build #{build_id} uploaded: {kind} {version} ({image_crc}) {note}",
                  None if profile == CTRL_PROFILE else profile)
    return (f"Uploaded {version} for {kind} as #{build_id}. "
            "Nobody gets it yet: send it from the Stations tab."), (None if profile == CTRL_PROFILE else profile)


def is_id(v):
    """A row number from a form (isdigit() alone also takes other scripts' digits, and numbers too big for SQLite)."""
    return re.fullmatch(r"[0-9]{1,12}", v) is not None


def do_send(f, stn_keys):
    if f.get("act") == "stop":                       # "Stop updates for ticked stations"
        stopped = []
        with _db_lock, db() as con:
            for key in dict.fromkeys(stn_keys):
                st = con.execute("SELECT * FROM stations WHERE key=?", (key,)).fetchone()
                if st is None:
                    continue
                con.execute("UPDATE stations SET target='hold', result='', offered_crc=NULL, progress=0 WHERE key=?", (key,))
                add_event(con, st["shown_id"], "Office: updates stopped")
                stopped.append(sid(st))
        if not stopped:
            return "Nothing stopped: tick at least one station."
        return (f"Updates stopped for {', '.join(stopped)}. A station already on trial or installing keeps that firmware; "
                "choose a build on its page to update it again.")
    if not is_id(f.get("build", "")):
        return "No firmware chosen."
    build_id = int(f["build"])
    all_type = f.get("all") == "1"
    with _db_lock, db() as con:
        b = con.execute("SELECT * FROM builds WHERE id=?", (build_id,)).fetchone()
        if b is None:
            return "No such firmware."
        if all_type and b["profile"] != CTRL_PROFILE:
            # 18 Dec 2026: a whole-type send needs its confirm tick, with the count the page showed
            follow = con.execute("SELECT COUNT(*) FROM stations WHERE profile=? AND target='type'", (b["profile"],)).fetchone()[0]
            if f.get("sure_all") != str(follow):
                return (f"Not sent: tick 'Yes, every one' to send {b['version']} to {_plural(follow, 'station')}"
                        " (or the number of stations changed meanwhile: look again).")
        sent, skipped = [], []
        if b["profile"] == CTRL_PROFILE:
            # v6.9.63: a CTRL file, to the ticked stations (or every station of the type shown, as they are now)
            keys = list(stn_keys)
            if all_type and f.get("back", "").startswith("/?tab=stations&type="):
                t = f["back"].rsplit("=", 1)[-1]
                keys += [r["key"] for r in con.execute("SELECT key FROM stations WHERE profile=?", (int(t),))] if t.isdigit() else []
            for key in dict.fromkeys(keys):
                st = con.execute("SELECT * FROM stations WHERE key=?", (key,)).fetchone()
                if st is None:
                    continue
                con.execute("UPDATE stations SET ctrl_target=?, ctrl_result='', ctrl_offered='' WHERE key=?", (str(build_id), key))
                add_event(con, st["shown_id"], f"Office: CTRL to get {b['version']}")
                sent.append(sid(st))
            if not sent:
                return "Not sent: tick at least one station."
            return (f"CTRL {b['version']} set for {', '.join(sent)}. Each takes it at its next check, after any "
                    "main-board update (main firmware v6.9.63 or later needed).")
        for key in stn_keys:
            st = con.execute("SELECT * FROM stations WHERE key=?", (key,)).fetchone()
            if st is None:
                continue
            if st["profile"] != b["profile"]:
                skipped.append(sid(st))
                continue
            con.execute("UPDATE stations SET target=?, result='', offered_crc=NULL, progress=0 WHERE key=?", (str(build_id), key))
            add_event(con, st["shown_id"], f"Office: to get {b['version']}")
            sent.append(sid(st))
        if all_type:
            con.execute("INSERT INTO type_targets (profile, build_id) VALUES (?,?) "
                        "ON CONFLICT(profile) DO UPDATE SET build_id=excluded.build_id", (b["profile"], build_id))
            # 18 Dec 2026: stopped stations ('hold') stay stopped (they were turned back on and got the build)
            n_type = 0
            for st in con.execute("SELECT * FROM stations WHERE profile=? AND target='type'", (b["profile"],)).fetchall():
                con.execute("UPDATE stations SET target='type', result='', offered_crc=NULL, progress=0 WHERE key=?", (st["key"],))
                n_type += 1
            add_event(con, "", f"office set: all {TYPES[b['profile']]} stations get build #{build_id} {b['version']}", b["profile"])
    if not sent and not all_type:
        return "Not sent: tick at least one station of this type." + (f" Skipped (other type): {', '.join(skipped)}." if skipped else "")
    parts = []
    if sent:
        parts.append(f"{b['version']} set for {', '.join(sent)}")
    if all_type:
        parts.append(f"{b['version']} set for every {TYPES[b['profile']]} station ({n_type} now, and any that check in later;"
                     " stopped ones left out)")
    msg = ". ".join(parts) + ". Each station takes it at its next check."
    if skipped:
        msg += f" Skipped (other type): {', '.join(skipped)}."
    return msg


class Handler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"
    server_version = "lpc-ota"
    sys_version = ""
    timeout = 30

    def log_message(self, fmt, *args):
        pass

    def client_ip(self):
        ip = self.client_address[0]
        if ip == "127.0.0.1" and self.headers.get("X-Real-IP"):
            return self.headers["X-Real-IP"]
        return ip

    def send(self, status, body, ctype="text/html; charset=utf-8", headers=()):
        # 18 Dec 2026: also the live lists (JSON with HTML in it, /cmd/live): their Cancel forms had no token, so a
        # Cancel after the list refreshed itself was refused as "page too old"
        tok = self.session() if ctype.startswith(("text/html", "application/json")) else None
        if tok:     # 18 Dec 2026: the form token into every form that posts
            hidden = f"<input type='hidden' name='csrf' value='{form_token(tok)}'>".encode()
            body = re.sub(rb"(<form\b[^>]*method=['\"]?post['\"]?[^>]*>)", lambda m: m.group(1) + hidden, body, flags=re.I)
        self.send_response(status)
        self.send_header("Content-Type", ctype)
        self.send_header("Content-Length", str(len(body)))
        if ctype.startswith("text/html"):
            self.send_header("Cache-Control", "no-store")
        for k, v in headers:
            self.send_header(k, v)
        self.end_headers()
        if self.command != "HEAD":
            self.wfile.write(body)

    def redirect(self, where, headers=()):
        self.send(303, b"", headers=(("Location", where),) + tuple(headers))

    def session(self):
        m = re.search(r"(?:^|;\s*)lpcota=([0-9a-f]{48})", self.headers.get("Cookie", ""))
        now = time.time()
        if len(SESSIONS) > 20:      # 18 Dec 2026: old sessions were never removed
            for t in [t for t, until in SESSIONS.items() if until <= now]:
                SESSIONS.pop(t, None)
        if m and SESSIONS.get(m.group(1), 0) > now:
            return m.group(1)
        return None

    def oops(self):
        """18 Dec 2026: a fault shows a plain page (and goes to the log), not a dropped connection."""
        import traceback
        traceback.print_exc()
        try:
            self.close_connection = True
            self.send(500, page("Something went wrong", "<div class='card'><h2>Something went wrong</h2><p class='hint'>"
                                "Nothing was changed by this page. Go <a href='/'>back to the overview</a> and try again; "
                                "if it happens again, note what you pressed.</p></div>"))
        except Exception:
            pass

    def form(self):
        """Returns (first value of each field, all values of each field), or (None, None) if too large or no length.
        Only a firmware upload by somebody logged in may be big (17 Dec 2026: anybody could make the server read 2 MB,
        or wait, with a length below 0)."""
        upload = urlparse(self.path).path == "/upload" and self.session() is not None
        length = self.headers.get("Content-Length") or "0"
        if not re.fullmatch(r"[0-9]{1,9}", length) or int(length) > (MAX_UPLOAD if upload else MAX_FORM):
            return None, None
        body = self.rfile.read(int(length))
        ctype = self.headers.get("Content-Type", "")
        if ctype.startswith("multipart/form-data"):
            return (parse_multipart(ctype, body) if upload else {}), {}
        lists = parse_qs(body.decode("utf-8", "replace"))
        return {k: v[0] for k, v in lists.items()}, lists

    def do_GET(self):
        try:
            self.get_page()
        except Exception:
            self.oops()

    def do_HEAD(self):
        if urlparse(self.path).path.startswith("/lpc/"):    # 18 Dec 2026: a HEAD wrote a check-in like a GET
            return self.send(405, b"", "text/plain")
        self.do_GET()

    def get_page(self):
        url = urlparse(self.path)
        q = {k: v[0] for k, v in parse_qs(url.query).items()}
        if url.path == "/lpc/check":
            return self.send(200, unit_check(q, self.client_ip()).encode(), "text/plain")
        if url.path == "/lpc/cmd":
            return self.send(200, unit_cmd(q).encode(), "text/plain")
        if url.path == "/lpc/fw":
            status, body = unit_piece(q)
            return self.send(status, body, "application/octet-stream")
        if url.path.startswith("/lpc/"):
            return self.send(404, b"OTA BAD\n", "text/plain")
        if url.path == "/login":
            return self.send(200, login_page())
        if url.path == "/logout":
            return self.redirect("/")       # 18 Dec 2026: log out by the button (POST) only
        if not self.session():
            return self.redirect("/login")
        if url.path == "/find":
            body, key = find_page(q.get("q", ""))
            if key:
                return self.redirect(f"/s?k={key}")
            return self.send(200, page("Find a station", body, "find"))
        if url.path == "/":
            # no tab and no type: the overview (it used to open the type with the most stations)
            return self.send(200, office_page(q.get("tab", "stations" if "type" in q else "home"), q.get("m", ""), q))
        if url.path == "/live":
            return self.send(200, live_json(q), "application/json", (("Cache-Control", "no-store"),))
        if url.path == "/cmd/live":
            return self.send(200, commands_live(q), "application/json", (("Cache-Control", "no-store"),))
        if url.path == "/s":
            body = station_page(q.get("k", ""), q.get("m", ""))
            if body:
                return self.send(200, body)
        self.send(404, page("Not found", "<div class='card'>Not found. <a href='/'>Back</a></div>"))

    def do_POST(self):
        try:
            self.post_form()
        except Exception:
            self.oops()

    def post_form(self):
        url = urlparse(self.path)
        if url.path.startswith("/lpc/"):
            self.close_connection = True     # its body is not read: it must not be taken for the next request
            return self.send(404, b"OTA BAD\n", "text/plain")
        f, lists = self.form()
        if f is None:
            self.close_connection = True
            return self.send(413, page("Too large", "<div class='card'>File too large. <a href='/'>Back</a></div>"))
        if url.path == "/login":
            ip = self.client_ip()
            count, since = FAILED_LOGINS.get(ip, (0, 0))
            if count >= 8 and time.time() - since < 900:
                return self.send(429, login_page("Too many wrong tries. Wait 15 minutes."))
            if not password_ok(f.get("user", ""), f.get("password", "")):
                FAILED_LOGINS[ip] = (count + 1 if time.time() - since < 900 else 1, time.time())
                time.sleep(1)
                return self.send(401, login_page("Wrong user or password."))
            FAILED_LOGINS.pop(ip, None)
            token = secrets.token_hex(24)
            SESSIONS[token] = time.time() + 12 * 3600
            return self.redirect("/", (("Set-Cookie", f"lpcota={token}; Path=/; HttpOnly; SameSite=Strict; Max-Age=43200"),))
        token = self.session()
        if not token:
            return self.redirect("/login")
        sent_token = f.get("csrf", "")
        if isinstance(sent_token, bytes):
            sent_token = sent_token.decode("ascii", "replace")
        origin = self.headers.get("Origin", "")
        if (not hmac.compare_digest(sent_token, form_token(token))
                or (origin and urlparse(origin).netloc != self.headers.get("Host", ""))):
            return self.send(403, page("Not done", "<div class='card'><h2>Not done</h2><p class='hint'>The page was "
                                       "too old or did not come from this site. <a href='/'>Open it again</a> and retry.</p></div>"))
        if url.path == "/logout":
            SESSIONS.pop(token, None)
            return self.redirect("/login", (("Set-Cookie", "lpcota=; Path=/; Max-Age=0"),))
        message, tab = "", "stations"
        if url.path == "/upload":
            parts = {k: (v if isinstance(v, bytes) else v.encode()) for k, v in f.items()}
            message, up_type = do_upload(parts)
            tab = "firmware"
            f = {"back": f"/?tab=firmware&type={up_type}" if up_type is not None else
                 parts.get("back", b"").decode("utf-8", "replace")}
        elif url.path == "/send":
            message = do_send(f, lists.get("stn", []))
        elif url.path == "/cmd":
            tab = "commands"
            message = send_command(f.get("cmd", ""), f, lists.get("stn", []))
        elif url.path == "/cmd/cancel":
            tab = "commands"
            message = cancel_commands(f)
        elif url.path == "/station":
            target = f.get("target", "type")
            if target in ("type", "hold") or is_id(target):
                with _db_lock, db() as con:
                    st = con.execute("SELECT * FROM stations WHERE key=?", (f.get("key", ""),)).fetchone()
                    if st:
                        con.execute("UPDATE stations SET target=?, result='', offered_crc=NULL, progress=0, downgrade_ok=''"
                                    " WHERE key=?", (target, st["key"]))
                        add_event(con, st["shown_id"], "Office: " + ("updates resumed (follows its type)" if target == "type" else "updates stopped"
                                                                     if target == "hold" else f"to get {build_version(con, target)}"))
                        message = (f"Updates stopped for {sid(st)}." if target == "hold" else
                                   f"Updates resumed for {sid(st)}." if target == "type" else
                                   f"Station {sid(st)} set. It acts on this at its next check.")
        elif url.path == "/station/mobile":
            # 18 Dec 2026 (user): typed in from the phone that got the unit's test SMS. Empty: forgotten
            n = re.sub(r"[ +-]", "", f.get("mobile", ""))
            n = n[2:] if len(n) in (12, 15) and n.startswith("91") else n[1:] if len(n) == 11 and n.startswith("0") else n
            with _db_lock, db() as con:
                st = con.execute("SELECT * FROM stations WHERE key=?", (f.get("key", ""),)).fetchone()
                if st is None:
                    message = "No such station."
                elif n and not MOBILE_RE.fullmatch(n):
                    message = "Not saved: the mobile number is 10 digits (13 for an M2M SIM)."
                else:
                    con.execute("UPDATE stations SET mobile=?, mobile_src=?, mobile_at=? WHERE key=?",
                                (n, "typed" if n else "", int(time.time()) if n else 0, st["key"]))
                    add_event(con, st["shown_id"], f"Office: mobile number {'set to ' + n if n else 'removed'} (typed in)")
                    message = f"{sid(st)}: mobile number {'saved' if n else 'removed'}."
            f = {"back": f"/s?k={f.get('key', '')}"}
        elif url.path == "/station/downgrade":
            # 26 Nov 2026 (user): confirmed "Send it anyway" for that one older build (its image id)
            with _db_lock, db() as con:
                st = con.execute("SELECT * FROM stations WHERE key=?", (f.get("key", ""),)).fetchone()
                build = target_build(con, st) if st else None
                if build is not None and build["image_crc"] == f.get("crc", ""):
                    con.execute("UPDATE stations SET downgrade_ok=?, result='' WHERE key=?", (build["image_crc"], st["key"]))
                    add_event(con, st["shown_id"], f"Office: confirmed sending {build['version']} (runs {st['version']}"
                              + (", another build)" if build["version"] == st["version"] else ")"))
                    message = f"{sid(st)} gets {build['version']} at its next check."
                else:
                    message = "The target changed meanwhile: nothing confirmed. Look again."
            f = {"back": f"/s?k={f.get('key', '')}"}
        elif url.path == "/station/delete":
            with _db_lock, db() as con:
                st = con.execute("SELECT * FROM stations WHERE key=?", (f.get("key", ""),)).fetchone()
                if st:
                    con.execute("DELETE FROM health WHERE key=?", (st["key"],))
                    con.execute("DELETE FROM commands WHERE key=?", (st["key"],))
                    con.execute("DELETE FROM stations WHERE key=?", (st["key"],))
                    add_event(con, st["shown_id"], "Office: station removed from the office page", st["profile"])
                    message = f"Station {sid(st)} removed. If it checks in again it comes back as a new station."
                    f = {"back": f"/?tab=stations&type={st['profile']}"}
        elif url.path == "/station/ctrl":
            target = f.get("target", "")
            if target == "" or is_id(target):
                with _db_lock, db() as con:
                    st = con.execute("SELECT * FROM stations WHERE key=?", (f.get("key", ""),)).fetchone()
                    if st:
                        con.execute("UPDATE stations SET ctrl_target=?, ctrl_result='', ctrl_offered='' WHERE key=?", (target, st["key"]))
                        add_event(con, st["shown_id"], "Office: " + (f"CTRL to get {build_version(con, target)}" if target else "no CTRL update"))
                        message = (f"Station {sid(st)}: CTRL set. It acts on this at its next check." if target else
                                   f"Station {sid(st)}: no CTRL update.")
        elif url.path == "/station/add":
            stn = f.get("id", "").strip()
            if re.fullmatch(r"[0-9]{1,10}", stn) and f.get("profile", "").isdigit() and int(f["profile"]) in AIO9_TYPES:
                stn = "E" + (stn.zfill(6) if len(stn) <= 6 else stn)   # 18 Dec 2026: the unit checks in as E001982
            message = "Not added: give the station ID (letters and digits) and its type."
            if re.fullmatch(r"[0-9A-Za-z]{1,12}", stn) and f.get("profile", "") in TYPE_KEYS:
                with _db_lock, db() as con:
                    key = station_key(con, stn, int(f["profile"]))
                    con.execute("INSERT OR IGNORE INTO stations (key, shown_id, profile, version, running_crc, unit_status,"
                                " tried_crc, last_seen, last_ip) VALUES (?,?,?,'','','0','',0,'')",
                                (key, own_id(key, stn), int(f["profile"])))
                message = f"Station {stn} added."
        elif url.path == "/type":
            if f.get("profile", "") in TYPE_KEYS and (f.get("build", "") == "" or is_id(f["build"])):
                with _db_lock, db() as con:
                    build = int(f["build"]) if f.get("build") else None
                    con.execute("INSERT INTO type_targets (profile, build_id) VALUES (?,?) "
                                "ON CONFLICT(profile) DO UPDATE SET build_id=excluded.build_id", (int(f["profile"]), build))
                    add_event(con, "", f"office set: all {TYPES[int(f['profile'])]} stations get "
                                       f"{'build #' + str(build) if build else 'nothing'}", int(f["profile"]))
                    message = (f"Every {TYPES[int(f['profile'])]} station set to get build #{build}." if build else
                               f"Whole-type update stopped for {TYPES[int(f['profile'])]}.")
        elif url.path == "/build/delete":
            tab = "firmware"
            if is_id(f.get("id", "")):
                build_id = int(f["id"])
                with _db_lock, db() as con:
                    b = con.execute("SELECT profile FROM builds WHERE id=?", (build_id,)).fetchone()
                    used = con.execute("SELECT 1 FROM type_targets WHERE build_id=? UNION SELECT 1 FROM stations WHERE target=?"
                                       " UNION SELECT 1 FROM stations WHERE ctrl_target=?",
                                       (build_id, str(build_id), str(build_id))).fetchone()
                    if used:
                        message = f"Build #{build_id} is still set for a station or a type: stop that first on the Stations tab."
                    else:
                        con.execute("DELETE FROM builds WHERE id=?", (build_id,))
                        try:
                            os.remove(build_file(build_id, b["profile"] if b else -1))
                        except OSError:
                            pass
                        add_event(con, "", f"build #{build_id} deleted", b["profile"] if b else None)
                        message = f"Build #{build_id} deleted."
        elif url.path == "/password":
            tab = "password"
            new = f.get("new", "")
            if not password_ok(ADMIN_USER, f.get("current", "")):
                time.sleep(1)
                message = "Wrong current password: not changed."
            elif len(new) < 8:
                message = "The new password must be at least 8 characters: not changed."
            elif new != f.get("new2", ""):
                message = "The new password was not the same both times: not changed."
            else:
                with _db_lock, db() as con:
                    con.execute("INSERT INTO settings (key, value) VALUES ('admin_pw', ?) "
                                "ON CONFLICT(key) DO UPDATE SET value=excluded.value", (hash_password(new),))
                    add_event(con, "", "office password changed")
                for t in list(SESSIONS):
                    if t != token:
                        SESSIONS.pop(t, None)
                message = "Password changed. Use the new one from now on."
        from urllib.parse import quote
        back = f.get("back", "") if isinstance(f.get("back", ""), str) else ""
        if not re.fullmatch(r"/(\?tab=commands|\?tab=(stations|firmware|history)&type=[0-9]{1,2}|s\?k=[0-9A-Za-z]{1,12}(~[A-Z])?)", back):
            back = f"/?tab={tab}"
        self.redirect(back + ("&m=" + quote(message) if message else ""))


if __name__ == "__main__":
    init_db()
    if not ADMIN_PASSWORD and not get_setting("admin_pw"):
        print("No password set (LPCOTA_PASSWORD in ota.env): nobody can log in to the office page")
    server = ThreadingHTTPServer((BIND, PORT), Handler)
    server.daemon_threads = True
    server.block_on_close = False
    server.serve_forever()
