#!/usr/bin/env python3
"""LPC releases (LPC1768 main firmware, LPC845 CTRL, old-unit conversion): build, pack, check, bundle for e-mail.    release.py help"""
import concurrent.futures, os, re, shutil, sys
sys.dont_write_bytecode = True
from relkit import *

P = os.path.realpath(os.path.join(HERE, "../../../.."))
ASSETS = os.path.join(HERE, "../assets")
WORK = os.path.expanduser("~/.cache/aio_lpc_release"); KEEP = os.path.join(WORK, "replaced")      # images hold the office key: outside git
CFG_H = os.path.join(P, "LPC1768/user_config.h")
SECRETS = os.environ.get("OFFICE_SECRETS") or os.path.join(P, "../AIO9_5.0/secrets.h")
# name: (file on the card and the office page, name on the LCD, for)
MAIN = {"KSNDMC_TRG": ("fw_ksn_trg.hex", "TRGL-DMC", "KSNDMC rain gauge"), "BIHAR_TRG": ("fw_bihar.hex", "TRGL-BIH", "Bihar rain gauge"),
        "KSNDMC_TWS": ("fw_ksn_tws.hex", "TWSL-DMC", "KSNDMC weather station")}
ALL = list(MAIN) + ["CTRL", "MIG"]
FILE = {**{n: t[0] for n, t in MAIN.items()}, "CTRL": "ctrl.hex", "MIG": "fw.hex"}
GROUPS = {"all": ALL, "main": list(MAIN), "trg": ["KSNDMC_TRG", "BIHAR_TRG"], "tws": ["KSNDMC_TWS"], "bihar": ["BIHAR_TRG"], "ksndmc": ["KSNDMC_TRG", "KSNDMC_TWS"]}
SOURCE = [":(glob)LPC1768/**/*.c", ":(glob)LPC1768/**/*.h", ":(glob)LPC1768/**/*.ld", ":(glob)LPC1768/**/*.s", ":(glob)LPC1768/build.sh", ":(glob)LPC845/**/*.c", ":(glob)LPC845/**/*.h",
          ":(glob)LPC845/**/*.ld", ":(glob)LPC845/**/*.s", "LPC845/build.sh", "scripts", "TEST_JIG/migrate", "FreeRTOS_Library", "CMSISv1p30_LPC17xx", ":(exclude,glob)LPC1768/tests/**"]
HEAD = ["| File | For | Version | Size (bytes) | CRC32 | Built from |", "|---|---|---|---|---|---|"]

HELP = """LPC releases                        versions now: main {ver}, CTRL {ctrl}, old-unit conversion {mig}

  release.py list                         configurations, and what this version's folder holds
  release.py notes                        start the release notes and show what changed since the last release
  release.py build [WHAT] [options]       compile, test and put the files into the release folder
  release.py check                        check the release folder: checksums, names, the copies equal, notes
  release.py email [WHAT] [options]       PDF of the notes + zip files + the text of the e-mail (it sends nothing)

WHAT (several, with spaces; nothing = all)
  all          everything below
  KSNDMC_TRG   main firmware, KSNDMC rain gauge            fw_ksn_trg.hex
  BIHAR_TRG    main firmware, Bihar rain gauge             fw_bihar.hex
  KSNDMC_TWS   main firmware, KSNDMC weather station       fw_ksn_tws.hex
  CTRL         control board (LPC845), all station types   ctrl.hex
  MIG          conversion of old units, SD card only       fw.hex
  groups       main  trg  tws  bihar  ksndmc
  A main firmware brings CTRL and MIG with it, as they are used together (see --no-ctrl).

Options of build and email
  --no-ctrl               the main firmware alone, without ctrl.hex and fw.hex
Options of build
  --replace               this version is in the folder already: put the new files in its place
                          (the old ones are kept in ~/.cache/aio_lpc_release/replaced)
  --dirty                 build although the source is not committed (tests only; written into the notes)
Option of email
  --with sd|ota|factory   what to send, with commas: --with sd,ota  (sd)
Option of all
  --out FOLDER            another release folder (to try something)  (../RELEASE/LPC)

Examples
  release.py build                    the normal release
  release.py build BIHAR_TRG          Bihar, with ctrl.hex and fw.hex; other files in the folder stay
  release.py build CTRL               only the control board
  release.py email --with sd,ota
  release.py email tws --no-ctrl      one zip with the weather station file and notes for it only
"""


def version(): return "v" + define(CFG_H, "FIRMWARE_VERSION").lstrip("v")
def ver_of(n): return version()[1:] if n in MAIN else define(os.path.join(P, "LPC845/boot/fw845_app.h"), "FW845_VERSION") if n == "CTRL" else define(os.path.join(P, "TEST_JIG/migrate/main.c"), "MIG_VERSION")
def base(opt): return os.path.join(os.path.abspath(opt["--out"]) if "--out" in opt else os.path.join(os.path.abspath(os.environ.get("RELEASE_DIR") or os.path.join(P, "../RELEASE")), "LPC"))
def folder(opt): return os.path.join(base(opt), version())
def notes_path(out): return os.path.join(out, "RELEASE_NOTES.md")


def select(what, opt):
    res = []
    for w in what or ["all"]:
        g = GROUPS.get(w.lower()) or ([w.upper()] if w.upper() in ALL else None)
        if not g: die(f"unknown configuration {w}: see help")
        if g[0] in MAIN and "--no-ctrl" not in opt: g = g + ["CTRL", "MIG"]
        if "--no-ctrl" in opt: g = [x for x in g if x in MAIN or w.upper() == x]
        res += [x for x in g if x not in res]
    return [n for n in ALL if n in res]


def files_of(n):
    f = {"sd": "SD_CARD/" + FILE[n]}
    if n != "MIG": f["ota"] = "OTA/" + FILE[n]
    if n in MAIN: f["fac"] = f"FACTORY_MCU-LINK/MAIN_{n}_{version()}_FULL.hex"
    if n == "CTRL": f["fac"] = f"FACTORY_MCU-LINK/CTRL_{ver_of(n)}_FULL.hex"
    return f


def in_folder(out): return [n for n in ALL if os.path.exists(os.path.join(out, files_of(n)["sd"]))]


def hex_image(p):
    """The bytes an Intel HEX file holds, from its lowest address."""
    mem, up = {}, 0
    for l in read(p).split():
        b = bytes.fromhex(l[1:])
        if sum(b) & 255: die("damaged line in " + p)
        a = b[1] << 8 | b[2]
        if b[3] == 4: up = (b[4] << 8 | b[5]) << 16
        elif b[3] == 2: up = (b[4] << 8 | b[5]) << 4
        elif b[3] == 0:
            for i, x in enumerate(b[4:4 + b[0]]): mem[up + a + i] = x
    lo = min(mem); return lo, bytes(mem.get(i, 255) for i in range(lo, max(mem) + 1))


def icrc(b):
    """The CRC32 the image carries, as the office page shows it; "BAD" if the image does not match it."""
    i = b.find(b"\x49\x4d\x47\x31")          # image info: magic, board, length, CRC32 (worked out with its own field 0)
    while i >= 0:
        n = int.from_bytes(b[i+8:i+12], "little"); c = int.from_bytes(b[i+12:i+16], "little")
        if n == len(b): return "%08X" % c if crc(b[:i+12] + bytes(4) + b[i+16:]) == "%08X" % c else "BAD"
        i = b.find(b"\x49\x4d\x47\x31", i + 1)
    return "BAD"


def office_key():
    k = define(SECRETS, "SEC_OFFICE_CMD") if os.path.exists(SECRETS) else None
    if not k or len(k) < 32: die("no office key (SEC_OFFICE_CMD in AIO9_5.0/secrets.h): a release needs it")
    return k.encode()


def image_faults(n, path, key):
    lo, b = hex_image(path); bad = []
    start = {"CTRL": 0x2400}.get(n, 0x18000)
    if icrc(b) == "BAD": bad.append("its own checksum is wrong")
    if lo != start: bad.append(f"starts at {lo:#x}, not {start:#x}")
    if n in MAIN:
        name = f"{MAIN[n][1]}-{version()[1:]}"
        if name.encode() not in b: bad.append(f"{name} is not in the image")
        if key not in b: bad.append("the office key is not in the image")
        if len(b) > 131072 - 512: bad.append(f"{len(b)} bytes: less than 512 bytes of the slot left")
    elif ver_of(n).encode() not in b: bad.append(f"{ver_of(n)} is not in the image")
    if n == "MIG" and ver_of("CTRL").encode() not in b: bad.append(f"it does not carry CTRL {ver_of('CTRL')}")
    return bad


def tree(name, cfg=None):      # the CTRL build links a start-up .o that is in git; the main build makes all of its own
    d = f"{WORK}/{name}"; os.makedirs(d, exist_ok=True)
    if not os.path.lexists(d + "/tools"): os.symlink(os.path.realpath(P + "/tools"), d + "/tools")
    r, o = run(["rsync", "-a", "--delete", "--exclude", "/tools", "--exclude", ".git", "--exclude", ".claude", *(["--exclude", "*.o"] if cfg else []), P + "/", d + "/"])
    if r: die("copy failed: " + o[-300:])
    if cfg:
        p = d + "/LPC1768/user_config.h"; s, k = re.subn(r"^#define UNIT_CFG .*$", f"#define UNIT_CFG        {cfg}", read(p), flags=re.M)
        if k != 1: die("UNIT_CFG not found in user_config.h")
        write(p, s)
    return d


def step(name, cmd, cwd=None, env=None):
    log = f"{WORK}/log/{name}.txt"; r, o = run(cmd, cwd=cwd, env={**os.environ, **(env or {})}, log=log)
    return None if r == 0 else f"{name}: failed, see {log}"


def build_main(n):
    d = tree(n, n); return step(n, ["bash", d + "/LPC1768/build.sh"], d + "/LPC1768", {"OFFICE_SECRETS": os.path.abspath(SECRETS)})


def build_ctrl():
    d = tree("CTRL"); e = step("CTRL", ["bash", d + "/LPC845/build.sh"], d + "/LPC845")
    if e: return e
    if read(d + "/LPC845/ctrl.hex") != read(P + "/LPC845/ctrl.hex"): return "CTRL: the project's LPC845/ctrl.hex is not made from this source. Run LPC845/build.sh, test, commit, then release"
    return step("MIG", ["bash", d + "/TEST_JIG/migrate/build.sh"], d + "/TEST_JIG/migrate")


def files_table(out):
    info, rows = info_load(out), list(HEAD)
    for n in in_folder(out):
        p = os.path.join(out, files_of(n)["sd"]); lo, b = hex_image(p); i = info.get(n, {})
        rows.append(f"| `{FILE[n]}` | {MAIN[n][2] if n in MAIN else 'Control board, all types' if n == 'CTRL' else 'Conversion of old units, SD card only'} | "
                    f"{MAIN[n][1] + '-' if n in MAIN else ''}{ver_of(n)} | {len(b):,} | {icrc(b)} | {i.get('commit', '-') if i.get('crc') == icrc(b) else '-'} |")
    return rows


def last_release(opt):
    b = base(opt); vs = [x for x in (os.listdir(b) if os.path.isdir(b) else []) if re.fullmatch(r"v\d+(\.\d+)+", x)]
    for v in sorted(vs, key=lambda x: [int(y) for y in x[1:].split(".")], reverse=True):
        c = sorted((i["built"], i["commit"]) for i in info_load(os.path.join(b, v)).values()); t = os.path.join(b, v, "BUILD_INFO.txt")
        if not c and os.path.exists(t): c = [("", x) for x in re.findall(r"from ([0-9a-f]{7,})", read(t))[-1:]]
        if c: return v, c[-1][1].split()[0]
    return None, None


def cmd_list(what, opt):
    out = folder(opt); have = in_folder(out); info = info_load(out); v, c = last_release(opt)
    print(f"Configurations (source {git(P, 'rev-parse', '--short', 'HEAD')}):")
    for n in ALL: print(f"  {n:11} {FILE[n]:15} {ver_of(n):9} {MAIN[n][2] if n in MAIN else 'control board, all types' if n == 'CTRL' else 'conversion of old units'}")
    print(f"\nIn {out}: {'nothing yet' if not have else ''}")
    for n in have: print(f"  {n:11} {info.get(n, {}).get('built', 'built before this skill')} {info.get(n, {}).get('commit', '')}")
    if c:
        ch = changes(P, SOURCE, c); print(f"\nFirmware changes since {v} ({c}): {len(ch.splitlines()) if ch else 'none'}" + ("\n  " + ch.replace("\n", "\n  ") if ch else ""))


def cmd_notes(what, opt):
    out = folder(opt); p = notes_path(out); lv, c = last_release(opt)
    if os.path.exists(p): print(f"The notes are there already: {p}")
    else:
        s = read(f"{ASSETS}/notes_template.md")
        for k, v in (("{VER}", version()), ("{DATE}", now("%d %b %Y")), ("{CTRL}", ver_of("CTRL")), ("{MIG}", ver_of("MIG"))): s = s.replace(k, v)
        write(p, s); print(f"Started: {p}")
    if in_folder(out): write(p, table_replace(read(p), "File", files_table(out), "Files"))
    print(f"\nFirmware changes since {lv} ({c}):\n" + (changes(P, SOURCE, c) or "none"))
    t = todo(read(p)); print(f"\nStill to write ({len(t)}):\n" + "\n".join(t) if t else "\nNothing left marked TODO.")


def cmd_build(what, opt):
    names = select(what, opt); out = folder(opt); key = office_key()
    if define(CFG_H, "PRODUCTION_BUILD") != "1": die("PRODUCTION_BUILD is not 1 in LPC1768/user_config.h: a bench build can't be released")
    dirty = git(P, "status", "--porcelain", "--", *SOURCE); commit = git(P, "rev-parse", "--short", "HEAD") + (" + uncommitted" if dirty else "")
    if dirty and "--dirty" not in opt: die("the firmware source has changes that are not committed:\n" + dirty)
    old = [n for n in names if n in in_folder(out)]
    if old and "--replace" not in opt: die(f"{version()} already has {', '.join(old)}.\nRaise FIRMWARE_VERSION in LPC1768/user_config.h, or use --replace if this version never went to the field.")
    print(f"Release {version()} from {commit}: {', '.join(names)}"); os.makedirs(WORK + "/log", exist_ok=True); os.chmod(WORK, 0o700)
    try: os.mkdir(WORK + "/running")
    except FileExistsError: die(f"another release build is going (or was cut off: remove {WORK}/running)")
    try:
        # all are always built: the host tests check every image, and it takes half a minute
        with concurrent.futures.ThreadPoolExecutor(4) as ex: faults = [x for x in list(ex.map(build_main, MAIN)) + [ex.submit(build_ctrl).result()] if x]
        if faults: die("\n".join(faults) + "\nNothing was put into the release folder.")
        dbg = {n: f"{WORK}/{n}/LPC1768/Debug" for n in MAIN}; got = {f"{n}/sd": f"{dbg[n]}/{FILE[n]}" for n in MAIN}
        got.update({f"{n}/fac": f"{dbg[n]}/LPC1768_AIO_FULL.hex" for n in MAIN})
        got.update({"CTRL/sd": f"{WORK}/CTRL/LPC845/ctrl.hex", "CTRL/fac": f"{WORK}/CTRL/LPC845/LPC845_TWS.hex", "MIG/sd": f"{WORK}/CTRL/TEST_JIG/migrate/out/fw.hex"})
        for n in ALL:
            bad = image_faults(n, got[n + "/sd"], key); faults += bad; b = hex_image(got[n + "/sd"])[1]
            print(f"  {'FAIL' if bad else 'OK  '} {n:11} {len(b):,} bytes, CRC32 {icrc(b)} {'; '.join(bad)}")
        r, o = run(["bash", f"{WORK}/BIHAR_TRG/bench/host_tests.sh"], env={**os.environ, "OUT": WORK + "/ht", "KSN_TRG_HEX": got["KSNDMC_TRG/sd"], "KSN_TWS_HEX": got["KSNDMC_TWS/sd"]}, log=WORK + "/log/host_tests.txt")
        lines = [l for l in o.splitlines() if l.strip() and not l.startswith("ld: warning: reducing alignment")]; other = [l for l in lines if "ALL PASS" not in l]; ok = len(lines) - len(other)
        print(f"  {'OK  ' if not other and ok >= 32 else 'FAIL'} host tests: {ok} sets ALL PASS" + "".join("\n       " + l for l in other[:8]))
        if other or ok < 32 or faults: die("nothing was put into the release folder. Logs: " + WORK + "/log")
        new = {}
        for n in names:
            f = files_of(n); new[f["sd"]] = read(got[n + "/sd"], "rb")
            if "ota" in f: new[f["ota"]] = new[f["sd"]]
            if "fac" in f: new[f["fac"]] = read(got[n + "/fac"], "rb")
        kept = keep_old(list(new) + ["SHA256SUMS.txt", "BUILD_INFO.json", "BUILD_INFO.txt", "RELEASE_NOTES.md"], out, KEEP)
        for x, b in new.items(): write(os.path.join(out, x), b)
        info = info_load(out)
        for n in names: info[n] = {"commit": commit, "built": now(), "crc": icrc(hex_image(got[n + "/sd"])[1])}
        info_save(out, info); write(out + "/BUILD_INFO.txt", "".join(f"{n}: built {i['built']} from {i['commit']}\n" for n, i in sorted(info.items())))
    finally: os.rmdir(WORK + "/running")
    if kept: print(f"  The files replaced are kept in {kept}")
    others = [n for n in in_folder(out) if n not in names and info.get(n, {}).get("commit") != commit]
    if others: print(f"  NOTE: not built now, from other source: {', '.join(others)}")
    sums_write(out); cmd_notes([], opt); print(f"\nIn the release folder: {out}")


def faults_of(out, names, key):
    bad = []; p = notes_path(out); md = read(p) if os.path.exists(p) else ""
    for n in names:
        f = {k: os.path.join(out, x) for k, x in files_of(n).items()}; miss = [k for k, x in f.items() if not os.path.exists(x)]
        if miss: bad.append(f"{n}: no {', '.join(miss)} file"); continue
        bad += [f"{n}: {x}" for x in image_faults(n, f["sd"], key)]; lo, b = hex_image(f["sd"])
        if "ota" in f and sha(f["ota"]) != sha(f["sd"]): bad.append(f"{n}: the OTA and SD card files are not the same")
        if "fac" in f:
            flo, fb = hex_image(f["fac"])
            if fb[lo - flo:lo - flo + len(b)] != b: bad.append(f"{n}: the factory file holds another firmware")
        if not re.search(r"\| `%s` \|.*%s" % (re.escape(FILE[n]), icrc(b)), md): bad.append(f"{n}: the notes do not have this file's CRC32 (run: notes)")
    return bad


def cmd_check(what, opt):
    out = folder(opt); names = in_folder(out)
    if not names: die("nothing in " + out)
    bad = faults_of(out, names, office_key()) + sums_check(out)
    if os.path.exists(notes_path(out)): bad += ["notes: " + x for x in todo(read(notes_path(out)))]
    print("\n".join("FAIL " + x for x in bad) if bad else f"OK {out}: {', '.join(names)}; checksums, versions, office key, notes"); sys.exit(1 if bad else 0)


def cmd_email(what, opt):
    out = folder(opt); have = in_folder(out); names = select(what, opt) if what or "--no-ctrl" in opt else have
    miss = [n for n in names if n not in have]
    if miss or not names: die(f"not in {out}: {', '.join(miss) or 'anything'}. Build first.")
    kinds = [x.strip() for x in opt.get("--with", "sd").lower().split(",")]
    if set(kinds) - {"sd", "ota", "factory"}: die("--with is sd, ota, factory, or several with commas")
    bad = faults_of(out, names, office_key()) + sums_check(out)
    if bad: die("the release folder is not right:\n" + "\n".join(bad))
    md = read(notes_path(out))
    if todo(md): die("the release notes are not finished:\n" + "\n".join(todo(md)))
    part = set(names) != set(have); tag = "_" + "+".join(names) if part else ""; made = []
    if part: md = filter_rows(md, "File", [FILE[n] for n in names])
    pdfp = os.path.join(out, f"RELEASE_NOTES{tag}.pdf"); pdf(md, pdfp)
    for k in kinds:
        fk = {"sd": "sd", "ota": "ota", "factory": "fac"}[k]; top = {"sd": "SD_CARD", "ota": "OTA", "factory": "FACTORY_MCU-LINK"}[k]
        e = [(files_of(n)[fk], os.path.join(out, files_of(n)[fk])) for n in names if fk in files_of(n)]
        if not e: die(f"nothing of {', '.join(names)} for {k}")
        z = os.path.join(base(opt), f"LPC-AIO_{version()}_CTRL_{ver_of('CTRL')}_{ver_of('MIG')}{tag}" + ("" if k == "sd" else "_" + top) + ".zip")
        zip_make(z, e + [("RELEASE_NOTES.pdf", pdfp)]); made.append(z)
    subject = f"LPC-AIO firmware release {version()} (CTRL {ver_of('CTRL')}, {ver_of('MIG')})" + (f": {', '.join(names)}" if part else "") + (" for testing" if re.search("for testing|release candidate|bench units first|test units", md, re.I) else "")
    t = os.path.join(out, f"EMAIL{tag or '_' + version()}.txt"); write(t, email_text(md, subject, [f"{MAIN[n][2]} ({n})" if n in MAIN else n for n in names], made))
    for z in made: print(f"{z}  ({os.path.getsize(z)/1e6:.1f} MB)")
    print(f"{pdfp}\n{t}")
    if sum(map(os.path.getsize, made)) > MAIL_LIMIT: print("NOTE: together too big for one e-mail (Gmail: 25 MB after encoding). Send them one by one.")


if __name__ == "__main__":
    a = sys.argv[1:]; c = a[0] if a else "help"
    if c in ("help", "-h", "--help") or "--help" in a or "-h" in a: print(HELP.format(ver=version(), ctrl=ver_of("CTRL"), mig=ver_of("MIG"))); sys.exit()
    f = {"list": cmd_list, "notes": cmd_notes, "build": cmd_build, "check": cmd_check, "email": cmd_email}.get(c) or die(f"unknown command {c}: see help")
    f(*options(a[1:], {"--no-ctrl": False, "--with": True, "--out": True, "--replace": False, "--dirty": False}))
