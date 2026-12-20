"""Shared by the esp32-release and lpc-release skills (the same file in both): notes, PDF, checksums, e-mail bundles."""
import contextlib, datetime, hashlib, html, importlib.util, io, json, os, re, shutil, subprocess, sys, tempfile, zipfile, zlib

HERE = os.path.dirname(os.path.realpath(__file__))
MAIL_LIMIT = 18 * 1024 * 1024      # Gmail takes 25 MB after encoding, about 18 MB of files


def die(msg):
    print("STOP: " + msg); sys.exit(1)


def run(cmd, cwd=None, log=None, env=None):
    r = subprocess.run(cmd, cwd=cwd, env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, errors="replace")
    if log:
        with open(log, "w") as f: f.write(r.stdout)
    return r.returncode, r.stdout


def git(project, *args):
    return run(["git", "-C", project] + list(args))[1].strip()


def read(p, mode="r"):
    with open(p, mode) as f: return f.read()


def write(p, data):
    os.makedirs(os.path.dirname(p), exist_ok=True)
    with open(p, "wb" if isinstance(data, bytes) else "w") as f: f.write(data)


def sha(p): return hashlib.sha256(read(p, "rb")).hexdigest()
def crc(b): return "%08X" % (zlib.crc32(b) & 0xFFFFFFFF)
def now(f="%Y-%m-%d %H:%M"): return datetime.datetime.now().strftime(f)


def define(path, name):
    m = re.search(r'^#define\s+%s\s+"?([^"\s]*)"?' % re.escape(name), read(path), re.M)
    return m.group(1) if m else None


# ---------------------------------------------------------------- what a release folder was built from
def info_load(out):
    p = os.path.join(out, "BUILD_INFO.json")
    return json.loads(read(p)) if os.path.exists(p) else {}


def info_save(out, info):
    write(os.path.join(out, "BUILD_INFO.json"), json.dumps(info, indent=1, sort_keys=True) + "\n")


def sums_write(out):
    skip = {"SHA256SUMS.txt", ".DS_Store", "BUILD_INFO.json", "BUILD_INFO.txt"}
    files = sorted(os.path.relpath(os.path.join(d, f), out) for d, _, fs in os.walk(out) for f in fs
                   if f not in skip and not f.startswith(("RELEASE_NOTES", "EMAIL_")))
    write(os.path.join(out, "SHA256SUMS.txt"), "".join(f"{sha(os.path.join(out, f))}  {f}\n" for f in files))
    return len(files)


def sums_check(out):
    """Lines that are wrong; the notes are text that people still correct, so they are not counted."""
    p = os.path.join(out, "SHA256SUMS.txt")
    if not os.path.exists(p): return ["no SHA256SUMS.txt"]
    bad = []
    for l in read(p).splitlines():
        h, f = l.split(None, 1); q = os.path.join(out, f)
        if os.path.basename(f).startswith("RELEASE_NOTES"): continue
        if not os.path.exists(q): bad.append("missing: " + f)
        elif sha(q) != h: bad.append("changed: " + f)
    return bad


def keep_old(paths, out, keep):
    """Files about to be replaced go to <keep>/<version>_<time>/, never deleted."""
    paths = [p for p in paths if os.path.exists(os.path.join(out, p))]
    if not paths: return None
    dst = os.path.join(keep, os.path.basename(out) + "_" + now("%Y%m%d_%H%M%S"))
    for p in paths:
        os.makedirs(os.path.dirname(os.path.join(dst, p)), exist_ok=True)
        shutil.copy2(os.path.join(out, p), os.path.join(dst, p))
    return dst


# ---------------------------------------------------------------- release notes
def table_replace(md, first_cell, table, heading):
    """Put `table` in place of the table whose first header cell is first_cell; add it under heading if there is none."""
    lines, out, i, done = md.splitlines(), [], 0, False
    while i < len(lines):
        if not done and re.match(r"^\|\s*%s\s*\|" % re.escape(first_cell), lines[i]):
            while i < len(lines) and lines[i].startswith("|"): i += 1
            out += table; done = True
            continue
        out.append(lines[i]); i += 1
    if not done: out += ["", "## " + heading, ""] + table
    return "\n".join(out).rstrip() + "\n"


def todo(md): return [l.strip() for l in md.splitlines() if "TODO" in l]


def filter_rows(md, first_cell, keep):
    """The notes for a bundle with only some configurations: the builds table holds only those."""
    out, inside = [], False
    for l in md.splitlines():
        if l.startswith("|"):
            c = l.strip("|").split("|")[0].strip().strip("`")
            if c == first_cell: inside = True
            elif inside and not set(c) <= set(":-") and c not in keep: continue
        else: inside = False
        out.append(l)
    return "\n".join(out) + "\n"


def pdf(md, dst):
    spec = importlib.util.spec_from_file_location("notes_to_pdf", os.path.join(HERE, "notes_to_pdf.py"))
    m = importlib.util.module_from_spec(spec); spec.loader.exec_module(m)
    with tempfile.TemporaryDirectory() as t:
        p = os.path.join(t, "RELEASE_NOTES.md"); write(p, md); old = sys.argv; sys.argv = ["x", p]
        try:
            with contextlib.redirect_stdout(io.StringIO()): m.main()
        finally: sys.argv = old
        q = os.path.join(t, "RELEASE_NOTES.pdf")
        if not os.path.exists(q): die("no PDF was made: Google Chrome is needed for it")
        shutil.copy(q, dst)


def plain(md):
    s = re.sub(r"\*\*(.+?)\*\*", r"\1", md).replace("`", "")
    out = []
    for l in s.splitlines():
        if l.startswith("|"):
            c = [x.strip() for x in l.strip().strip("|").split("|")]
            if all(re.fullmatch(r":?-*:?", x) for x in c): continue
            out.append("  " + "  |  ".join(c))
        elif l.startswith("  ") and out and out[-1].startswith("- "): out[-1] += " " + l.strip()
        else: out.append(re.sub(r"^#+\s*(\d+\.\s*)?", "", l))
    return "\n".join(out)


def sections(md):
    """[(heading, text)] of the ## sections; the part before the first one has heading ''."""
    res, h, buf = [], "", []
    for l in md.splitlines():
        if l.startswith("## "): res.append((h, "\n".join(buf).strip())); h, buf = l[3:].strip(), []
        else: buf.append(l)
    return res + [(h, "\n".join(buf).strip())]


def email_text(md, subject, names, files):
    secs = sections(md); status = re.search(r"\*\*Status:?.*?(?=\n\n|\Z)", md, re.S)
    body = [f"Subject: {subject}", "", "Hello,", "", "Please find the firmware release attached.", ""]
    if status: body += [plain(status.group(0).replace("\n", " ")), ""]   # joined first: bold text may run over a line end
    body += ["For: " + ", ".join(names), "", "Attached:"] + [f"- {os.path.basename(f)} ({os.path.getsize(f)/1e6:.1f} MB)" for f in files]
    for want in (r"new\b|changed", r"test$|to test"):
        for h, t in secs:
            if re.search(want, h, re.I) and not re.search("tested", h, re.I) and t:
                body += ["", plain("## " + h).upper(), "", plain(t)]
    return "\n".join(body + ["", "How to update, and the known limits, are in RELEASE_NOTES.pdf inside the file.", "", "Regards", ""])


def zip_make(dst, entries):
    """entries: (name in the zip, path or bytes)"""
    tmp = dst + ".part"
    with zipfile.ZipFile(tmp, "w", zipfile.ZIP_DEFLATED) as z:
        for name, src in entries:
            z.writestr(name, src if isinstance(src, bytes) else read(src, "rb"))
    with zipfile.ZipFile(tmp) as z:
        if z.testzip(): die("the zip is damaged: " + dst)
    os.replace(tmp, dst)


def changes(project, paths, since):
    """Commits that touched the firmware since the commit of the last release."""
    rng = [since + "..HEAD"] if since else ["-15"]
    return git(project, "log", "--no-merges", "--format=%h %ad %s", "--date=short", *rng, "--", *paths)


def options(args, known):
    """Splits ['X', '--flash', '4', '--replace'] by known = {'--flash': True (has a value), '--replace': False}."""
    what, opt, i = [], {}, 0
    while i < len(args):
        a = args[i]
        if a.startswith("--"):
            k, eq, v = a.partition("=")
            if k not in known: die(f"unknown option {k}: see help")
            if known[k]:
                if not eq:
                    i += 1
                    if i >= len(args): die(f"{k} needs a value: see help")
                    v = args[i]
                opt[k] = v
            else: opt[k] = True
        else: what += [x for x in a.split(",") if x]
        i += 1
    return what, opt
