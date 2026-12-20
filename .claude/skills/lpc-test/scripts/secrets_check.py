#!/usr/bin/env python3
"""secrets_check.py <secrets.h> <repo>: is any key of secrets.h in a file git tracks? Prints names only, never a key."""
import os, re, subprocess, sys
bad = n = old = 0
kp = os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'references', 'known_keys.txt')
known = {tuple(l.split()[:2]) for l in open(kp) if l.strip() and l[0] != '#'} if os.path.exists(kp) else set()
for name, v in re.findall(r'#define\s+(\w+)\s+"([^"]{12,})"', open(sys.argv[1]).read()):
    n += 1
    if re.fullmatch(r'[\w.-]+\.(net|com|in|gov)(\..*)?|[\d.]+', v) or '/' in v: continue   # an address, not a key
    for form, pat in (('text', v), ('hex', v.encode().hex().upper())):
        r = subprocess.run(['git', '-C', sys.argv[2], 'grep', '-lF', '-f', '-'], input=pat, text=True, capture_output=True).stdout.split('\n')
        for f in filter(None, r):
            if (name, f) in known: old += 1
            else: print(f'KEY IN GIT  {name} ({form}) in {f}'); bad += 1
print(f'{n} values checked, {bad} new in tracked files, {old} known'); sys.exit(bad > 0)
