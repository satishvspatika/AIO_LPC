#!/usr/bin/env python3
"""Checks the quality of stored records: data_check.py <day file or folder> ...   (ESP32 day files, LPC DATA/*.TXT)

Record: NN,YYYY-MM-DD,HH:MM,<values>,signal,battery. Slot 00 is 08:45, slot 95 is 08:30 next morning.
Errors: a slot twice with different values, slot number not matching the time, the day's rain total falling,
        rain without the total rising by it, a value out of range, a damaged line.
Notes:  missing and filled slots, the same record twice, battery not read."""
import sys, os, re, glob, collections
paths = [f for a in sys.argv[1:] for f in (glob.glob(os.path.join(a, '**', '*'), recursive=True) if os.path.isdir(a) else [a])]
paths = sorted(p for p in paths if re.search(r'_\d{8}\.txt$', p, re.I) and 'lastrecorded' not in p.lower() and os.path.isfile(p))
errors = total = 0
if not paths: print('no day files found'); sys.exit(2)
for p in paths:
    err, note, rows = [], collections.Counter(), {}
    for ln, l in enumerate(open(p, errors='replace').read().replace('\r', '').split('\n'), 1):
        if not l.strip(): continue
        c = l.strip().split(',')
        m = len(c) in (7, 9, 10, 11) and re.fullmatch(r'\d\d', c[0]) and re.fullmatch(r'\d{4}-\d\d-\d\d', c[1]) and re.fullmatch(r'(\d\d):(\d\d)', c[2])
        try: v = [float(x) for x in c[3:]]
        except ValueError: m = None
        if not m: err.append(f'line {ln}: damaged: {l[:60]!r}'); continue
        n, mins = int(c[0]), int(m.group(1)) * 60 + int(m.group(2))
        if mins % 15 or (mins - 525) // 15 % 96 != n: err.append(f'line {ln}: slot {n:02d} does not match {c[2]}')
        sig, bat = v[-2], v[-1]
        if n in rows:
            if rows[n][1] == c[1:]: note['same record twice'] += 1
            else: err.append(f'line {ln}: slot {n:02d} twice with different values')
            continue
        rows[n] = (ln, c[1:], v, len(c))
        filled = sig <= -111
        note['filled'] += filled; note['battery not read'] += bat < 1
        if not -120 <= sig <= 0: err.append(f'line {ln}: signal {sig:g}')
        if not 0 <= bat <= 20: err.append(f'line {ln}: battery {bat:g}')
        k = len(c)
        if k in (9, 10, 11):
            t, h, ws, wd = v[k-9:k-5] if k == 9 else v[1:5]
            for nm, x, lo, hi in (('temperature', t, -20, 60), ('humidity', h, 0, 100), ('wind speed', ws, 0, 60), ('wind direction', wd, 0, 360)):
                if not lo <= x <= hi: err.append(f'line {ln}: {nm} {x:g}')
            if t == 0 and h == 0: note['temperature/humidity missing (0)'] += 1
        if k == 11 and v[5] and not 600 <= v[5] <= 1100: err.append(f'line {ln}: pressure {v[5]:g}')
    prev = None
    for n in sorted(rows):
        ln, c, v, k = rows[n]
        if k == 9: break
        cum, inst = (v[1], v[0]) if k == 7 else (v[0], None)
        if prev is not None:
            if cum < prev[1] - .005: err.append(f'line {ln}: day total falls from {prev[1]:g} to {cum:g}')
            elif inst is not None and n == prev[0] + 1 and abs(cum - prev[1] - inst) > .011 and v[-2] > -111:
                err.append(f'line {ln}: total rises by {cum-prev[1]:.2f}, slot rain {inst:g}')
        if inst is not None and not 0 <= inst <= 100: err.append(f'line {ln}: slot rain {inst:g}')
        prev = (n, cum)
    if rows: note['missing'] = max(rows) - min(rows) + 1 - len(rows)
    errors += len(err); total += len(rows)
    print(f"{'ERROR' if err else 'OK   '} {os.path.basename(p)}: {len(rows)} slots" + ''.join(f', {k}: {n}' for k, n in note.items() if n))
    for e in err[:12]: print('      ', e)
    if len(err) > 12: print(f'       ... {len(err)-12} more')
print(f'{len(paths)} files, {total} slots, {errors} errors'); sys.exit(1 if errors else 0)
