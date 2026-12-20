#!/usr/bin/env python3
"""Records every slot of one LPC unit over the MCU-Link cable, without disturbing it, and judges each slot.

slot_rec.py <station id, 6 digits> <until, YYYY-MM-DDTHH:MM> <out folder> [--allow-cuts]
Reads memory only; attaches without a reset. Files in <out folder>: slots.log (what the unit said), verdict.log (one line a slot).
Asked for by a file in <out folder>:   readlog   read the record store 26 s into the next slot (records_*.bin, printed)
Only with --allow-cuts:                cutnow    holding one word: off      stopped just after the record is stored, until the next slot
                                                 restart  restarted just after it    early  restarted 12 s in, before it
Needs pyocd: run with its Python (bench.sh does)."""
import logging, sys, time, re, os
from datetime import datetime
from pyocd.core.helpers import ConnectHelper
logging.disable(logging.CRITICAL)
unit, until, out = sys.argv[1], datetime.fromisoformat(sys.argv[2]), sys.argv[3]; cuts = '--allow-cuts' in sys.argv
assert re.fullmatch(r'\d{6}', unit), 'station id: 6 digits'
os.makedirs(out, exist_ok=True); CUT, FLAG = (os.path.join(out, x) for x in ('cutnow', 'readlog'))
mask = lambda l: re.sub(r'\b\d{10}\b', '<number>', re.sub(r'(key|h|gb|s)=[0-9A-Za-z]+', r'\1=<k>', re.sub(r'[0-9a-fA-F]{20,}', '<m>', l)))
logf, verf = open(os.path.join(out, 'slots.log'), 'a'), open(os.path.join(out, 'verdict.log'), 'a')
def say(f, l):
    print(time.strftime('%H:%M:%S'), l, file=f, flush=True)
    if f is verf: print(time.strftime('%H:%M:%S'), l, flush=True)
store = lambda t: bytes(t.read_memory_block8(0x58000, 0x28000))
def pages(d):
    r = [(int.from_bytes(d[i*256+4:i*256+8], 'little'), i, d[i*256:i*256+256]) for i in range(640) if d[i*256:i*256+4] in (b'FLOG', b'GOLF')]
    return sorted(r)
WANT = re.compile(r'\+C|AT\+|slot|SD|card|HTTP|modem|2G|4G|fail|ERR|signal|regist|bearer|backlog|stn_id|fault|queued|finish|OTA', re.I)
last = time.time(); bad = 0
while datetime.now() < until:
    up, seen, cut = None, set(), None
    try:
        with ConnectHelper.session_with_chosen_probe(target_override='lpc1768', blocking=False, return_first=True, options={'frequency': 1000000, 'connect_mode': 'attach', 'resume_on_disconnect': False}) as s:
            t = s.target; got = bytes(t.read_memory_block8(0x1000, 6)).decode('latin1')
            if got != unit: print('the unit on the cable is', repr(got), 'not', unit, ': nothing done'); sys.exit(1)
            up = time.time(); say(logf, 'main board ON')
            if cuts and os.path.exists(CUT):
                cut = open(CUT).read().strip() or 'off'; os.remove(CUT); p = pages(store(t)); a = 0x58000 + ((p[-1][1] + 1) % 640 if p else 0) * 256
                while (time.time() - up < 12) if cut == 'early' else (t.read32(a) == 0xFFFFFFFF and time.time() - up < 70): pass
                time.sleep(.03)
                if cut == 'off': t.write32(0x40024054, 2); t.write32(0x40024044, 0xDEADC0DE)   # the unit's own "3 faults running": off until the next slot
                t.reset(); say(logf, f'CUT on purpose ({cut})'); time.sleep(.5)
            while True:
                r = bytes(t.read_memory_block8(0x10000000, 0x8000)) + bytes(t.read_memory_block8(0x2007C000, 0x8000))
                for l in re.split(r'[\r\n]+', '\n'.join(x.decode('latin1') for x in re.findall(rb'[\x20-\x7e\r\n]{6,}', r))):
                    l = mask(l.strip())
                    if len(l) > 5 and l not in seen and WANT.search(l): seen.add(l); say(logf, l[:200])
                if os.path.exists(FLAG) and time.time() - up > 26:
                    os.remove(FLAG); d = store(t); open(os.path.join(out, time.strftime('records_%d%H%M.bin')), 'wb').write(d)
                    for q, i, b in pages(d)[-40:]: say(logf, f'store {q} page {i} type {int.from_bytes(b[12:16], "little") & 255}: ' + re.sub(rb'[^ -~]+', b' ', b[16:75]).decode())
                time.sleep(.15)
    except SystemExit: raise
    except Exception: time.sleep(1)
    if up:
        last = time.time(); say(logf, 'main board OFF'); j = '\n'.join(seen)
        sent = sorted(set(re.findall(r'rec_time=(\d{4}-\d\d-\d\d,\d\d:\d\d)&rainfall=([0-9.]+)&signal=(-\d+)&bat_volt=([0-9.]+)', j)))
        rem = [x[:150] for x in seen if re.search(r'AFTER CRASH|by a fault|watchdog restart|did not finish|not damaged|Attempt [23]/3', x, re.I)]
        ok = 'HTTP/1.1 200 OK' in j; good = bool(sent and ok and not rem); bad += not good
        say(verf, f"{'ok  ' if good else 'LOOK'} on {int(time.time()-up)} s, sent {'; '.join(' '.join(x) for x in sent) or 'nothing seen'}, {'200 OK' if ok else 'no 200 seen'}{', cut: ' + cut if cut else ''}{' | ' + ' / '.join(rem) if rem else ''}")
    elif time.time() - last > 1150: say(verf, 'LOOK no slot for 19 minutes'); bad += 1; last = time.time()
print('done:', bad, 'slot(s) to look at'); sys.exit(bad > 0)
