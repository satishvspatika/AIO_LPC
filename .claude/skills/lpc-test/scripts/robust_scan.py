#!/usr/bin/env python3
"""Scans firmware sources for the faults that leave a unit stuck, and compares with the accepted list.

robust_scan.py <skill dir> <project dir> [--accept "why"]     exit 1: something new, or a state with no way out

Checks: LOCK-LEAK  a return while a lock is held        LOCK-TWICE  a lock taken again by the same task
        LOCK-ORDER two locks taken in both orders       WAIT-EVER   a wait with no time limit
        LOOP-EVER  an endless loop with no way out or pause   SPIN   an empty loop waiting on a flag
        TEXT       copy / scan without a length         RESTART     a place that restarts or powers off
        KEPT       a value kept over restarts that is not in kept.txt
        STATE      states.tsv: a special state whose way in or way out is no longer in the code
accepted.txt holds what was there when it was last accepted. It means "known", not "proven right".
"""
import re, sys, os, glob, json, collections
skill, proj = sys.argv[1], sys.argv[2]
cfg = json.load(open(os.path.join(skill, 'scripts', 'scan_config.json')))
files = sorted(f for g in cfg['sources'] for f in glob.glob(os.path.join(proj, g)))
files = [f for f in files if os.path.basename(f) not in cfg.get('skip', [])]

def blank(s, keep_text):
    """Comments blanked (and string contents, unless keep_text); positions and lines stay the same."""
    out, i, n = [], 0, len(s)
    while i < n:
        two = s[i:i+2]
        if two == '//' or two == '/*':
            j = s.find('\n' if two == '//' else '*/', i); j = n if j < 0 else (j if two == '//' else j + 2)
            out.append(re.sub(r'[^\n]', ' ', s[i:j])); i = j
        elif s[i] in '"\'':
            q, j = s[i], i + 1
            while j < n and s[j] != q and s[j] != '\n': j += 2 if s[j] == '\\' else 1
            body = s[i+1:j]; out.append(q + (body if keep_text else re.sub(r'[^\n]', '_', body)) + s[j:j+1]); i = j + 1
        else: out.append(s[i]); i += 1
    return ''.join(out)[:n]

def close(s, i):
    """Index of the bracket closing the one at i."""
    a = s[i]; b = {'(': ')', '{': '}'}[a]; d = 0
    for j in range(i, len(s)):
        if s[j] == a: d += 1
        elif s[j] == b:
            d -= 1
            if d == 0: return j
    return len(s)

KEY = {'if', 'for', 'while', 'switch', 'return', 'sizeof', 'else', 'do', 'catch', 'defined'}
src, funcs = {}, []
for f in files:
    raw = open(f, errors='replace').read(); s = blank(raw, False); src[f] = (raw, s, blank(raw, True))
    pos = 0
    for m in re.finditer(r'\b([A-Za-z_]\w*)\s*\(', s):
        if m.start() < pos or m.group(1) in KEY: continue
        e = close(s, m.end() - 1); t = re.match(r'\s*(const\s*)?(__attribute__\s*\(\(.*?\)\)\s*)?\{', s[e+1:e+200])
        if not t or not re.search(r'(^|[;}\n])[ \t]*[\w\*\s\(\),]*$', s[max(0, m.start()-120):m.start()]): continue
        b = e + t.end(); z = close(s, b); funcs.append((m.group(1), f, b, z)); pos = z
line = lambda f, i: src[f][1].count('\n', 0, i) + 1
found = []
def add(kind, f, i, fn, why):
    text = ' '.join(src[f][0].split('\n')[line(f, i)-1].split()); text = re.sub(r'\s*//.*$', '', text)[:110]
    found.append((kind, os.path.relpath(f, proj), fn, text, line(f, i), why))

TAKE, GIVE = re.compile(cfg['take']), re.compile(cfg['give'])
lock = lambda m: next((g for g in m.groups() if g), m.group(0).strip('( ')) if m.groups() else m.group(0)
calls, direct = {}, {}
LOCKED = re.compile(r'\b(true|alreadyLocked)\s*\)$')
PARAM = {n for n, f, b, z in funcs if re.search(r'\b(alreadyLocked|locked)\s*\)[^()]*$', src[f][1][max(0, b-160):b])}
def called(s):
    """Functions called in s, without those told that the lock is already held (last argument true)."""
    for m in re.finditer(r'\b([A-Za-z_]\w*)\s*\(', s):
        if m.group(1) in KEY: continue
        if m.group(1) in PARAM and LOCKED.search(s[m.end():close(s, m.end()-1)+1]): continue
        yield m
def no_lambdas(s):
    """Bodies of inline functions blanked: their return does not leave the function around them."""
    for m in list(re.finditer(r'\[[^\[\]]*\]\s*\([^()]*\)\s*(?:->\s*\w+\s*)?\{', s)):
        e = close(s, m.end()-1); s = s[:m.end()] + re.sub(r'[^\n]', ' ', s[m.end():e]) + s[e:]
    return s
for n, f, b, z in funcs:
    s = src[f][1][b:z]
    direct.setdefault(n, set()).update(lock(m) for m in TAKE.finditer(s))
    calls.setdefault(n, set()).update(m.group(1) for m in called(s))
names = set(direct)
def takes(n, seen):
    if n in seen: return set()
    seen.add(n); r = set(direct.get(n, ()))
    for c in calls.get(n, ()):
        if c in names: r |= takes(c, seen)
    return r
wrap = set(cfg.get('lock_functions', []))
order = collections.defaultdict(list)
def path(s, i):
    st = []
    for j in range(i):
        if s[j] == '{': st.append(j)
        elif s[j] == '}' and st: st.pop()
    return st
for n, f, b, z in funcs:
    if n in wrap: continue
    s = no_lambdas(src[f][1][b:z+1])
    for m in TAKE.finditer(s):
        k = lock(m); p0 = s.find('(', m.start()); after = close(s, p0) + 1
        rest = s[after:after+60]; stop = len(s); start = after
        cond = re.match(r'\s*==\s*pdTRUE|\s*\)\s*\{', rest)
        head = s[max(0, s.rfind('\n', 0, m.start())):m.start()]
        if re.match(r'\s*!=\s*pdTRUE', rest) or re.search(r'!\s*$', head):
            j = after
            while j < len(s) and s[j] not in '{;': j += 1
            start = close(s, j) + 1 if s[j:j+1] == '{' else j + 1
        elif cond and re.search(r'\b(if|while)\b', head):
            j = s.find('{', after)
            if j > 0 and ';' not in s[after:j]: start, stop = j + 1, close(s, j)
        here = path(s, m.start())
        if not (cond and stop < len(s)) and here: stop = min(stop, close(s, here[-1]) if len(here) > 1 else len(s))
        gives = [g.start() for g in GIVE.finditer(s, start, len(s)) if lock(g) == k]
        for r in re.finditer(r'\breturn\b', s[start:stop]):
            i = start + r.start(); rp = path(s, i)
            if not any(g < i and (not path(s, g) or path(s, g)[-1] in rp or path(s, g) == rp) for g in gives):
                add('LOCK-LEAK', f, b + i, n, k + ' still held at this return')
        end = next((g for g in gives if path(s, g) == path(s, start) or g >= stop), stop); end = min(end, stop)
        region = s[start:end]
        for t in TAKE.finditer(region):
            order[(k, lock(t))].append((f, b + start + t.start(), n, ''))
        for c in called(region):
            if c.group(1) in names and c.group(1) not in wrap and c.group(1) != n:
                for q in takes(c.group(1), set()): order[(k, q)].append((f, b + start + c.start(), n, ' through ' + c.group(1)))
for (a, c), at in order.items():
    if a == c:
        for f, i, n, via in at: add('LOCK-TWICE', f, i, n, a + ' taken while held' + via)
    elif (c, a) in order:
        for f, i, n, via in at: add('LOCK-ORDER', f, i, n, f'{a} then {c}{via}; elsewhere {c} then {a}')

for n, f, b, z in funcs:
    s = src[f][1][b:z+1]
    for m in re.finditer(r'\bportMAX_DELAY\b', s): add('WAIT-EVER', f, b + m.start(), n, 'waits with no time limit')
    for m in re.finditer(r'\b(while\s*\(\s*(1|true)\s*\)|for\s*\(\s*;\s*;\s*\))', s):
        j = m.end()
        while j < len(s) and s[j].isspace(): j += 1
        body = s[j:close(s, j)] if s[j:j+1] == '{' else s[j:s.find(';', j)+1]
        if not re.search(r'\b(break|return|goto|vTaskDelay|vTaskDelayUntil|delay|ulTaskNotifyTake)\b', body):
            add('LOOP-EVER', f, b + m.start(), n, 'no way out and no pause: only a watchdog ends it')
    for m in re.finditer(r'\bwhile\s*\(', s):
        e = close(s, m.end()-1)
        if re.match(r'\s*(;|\{\s*\})', s[e+1:e+12]) and not re.search(r'\}\s*$', s[:m.start()]) and not re.search(r'--|\+\+|tick|millis|timeout', s[m.end():e], re.I):
            add('SPIN', f, b + m.start(), n, 'waits on a flag with no limit')
    for m in re.finditer(r'\b(strcpy|strcat|sprintf|vsprintf|gets)\s*\(', s):
        e = close(s, m.end()-1); arg = src[f][0][b+m.end():b+e]
        if m.group(1) == 'strcpy' and re.search(r',\s*"[^"]*"\s*$', arg): continue
        add('TEXT', f, b + m.start(), n, m.group(1) + ': no length')
    for m in re.finditer(r'\bv?f?sscanf\s*\(', s):
        e = close(s, m.end()-1); arg = src[f][2][b+m.end():b+e]
        if re.search(r'%l?(s|\[)', arg): add('TEXT', f, b + m.start(), n, 'scan into a text without a width')
    for m in re.finditer(cfg['restart'], s): add('RESTART', f, b + m.start(), n, 'restarts or powers off here')

# Values kept over restarts: every one has to be known
kept = set()
for f in files:
    r = src[f][2]
    for rx in cfg['kept']:
        for m in re.finditer(rx, r): kept.add('var ' + m.group(1))
    ns = '?'
    for m in re.finditer(r'\.begin\(\s*"([^"]+)"|\.put[A-Za-z0-9]+\(\s*"([^"]+)"', r):
        if m.group(1): ns = m.group(1)
        else: kept.add(f'nvs {os.path.basename(f)}:{ns}:{m.group(2)}')
    for rx in cfg.get('kept_files', []):
        for m in re.finditer(rx, r): kept.add('file ' + m.group(1))
kp = os.path.join(skill, 'references', 'kept.txt'); ap = os.path.join(skill, 'references', 'accepted.txt')
rd = lambda p: [l.rstrip('\n') for l in open(p)] if os.path.exists(p) else []
known = {l for l in rd(kp) if l and l[0] != '#'}
sig = collections.Counter('\t'.join(x[:4]) for x in found)
old = collections.Counter(l for l in rd(ap) if l and l[0] != '#')
bad = 0
allsrc = '\n'.join(src[f][2] for f in files)
for l in rd(os.path.join(skill, 'references', 'states.tsv')):
    if not l or l[0] == '#': continue
    c = l.split('\t')
    if len(c) < 5: print('STATE      line with fewer than 5 columns:', l[:80]); bad += 1; continue
    for what, rx in (('way in', c[1]), ('way out', c[2])):
        for one in rx.split(' && '):
            if not re.search(one, allsrc): print(f'STATE      "{c[0]}": its {what} is not in the code any more ({one})'); bad += 1
if '--accept' in sys.argv:
    why = sys.argv[sys.argv.index('--accept') + 1]; import time
    open(ap, 'w').write(f'# {time.strftime("%Y-%m-%d")}: {why}\n# Known when accepted, not proven right. kind, file, function, line\n' + '\n'.join(sorted(sig.elements())) + '\n')
    open(kp, 'w').write(f'# {time.strftime("%Y-%m-%d")}: {why}\n# Every value kept over restarts. A new one needs a line in states.tsv if it can change what the unit does.\n' + '\n'.join(sorted(kept)) + '\n')
    print(f'accepted: {len(found)} places, {len(kept)} kept values'); sys.exit(bad > 0)
new = sig - old; left = collections.Counter(new)
for x in found:
    k = '\t'.join(x[:4])
    if '--all' in sys.argv or left[k] > 0:
        left[k] -= 1; print(f'{x[0]:<10} {x[1]}:{x[4]} {x[2]}(): {x[5]}\n           {x[3]}')
bad += sum(new.values())
for k in sorted(kept - known): print('KEPT       new value kept over restarts:', k); bad += 1
gone = sum((old - sig).values())
print(f'{len(files)} files, {len(funcs)} functions: {sum(new.values())} new, {sum((sig & old).values())} known, {gone} gone; {len(kept)} kept values; by kind', dict(collections.Counter(x[0] for x in found)))
sys.exit(1 if bad else 0)
