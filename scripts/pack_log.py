#!/usr/bin/env python3
"""Packs the firmware's fixed log lines (7.07): about 3 KB of flash, and the log reads the same.

  pack_log.py <LPC1768 folder> <output folder>

Writes a copy of each source that has storage_log_debug("TAG", "fixed text") or ota_log(...) with that text
packed, and log_pack_dict.h, the table format_log_line() (storage_log.c) unpacks with. build.sh compiles the
copies with -DLOG_PACKED; the sources themselves are never changed and also build as they are.

A packed text starts with byte 0x01. Each byte from 0x80, and 0x02 to 0x1F, stands for the two bytes in the table at that place,
which may be such bytes again (LOG_PACK_DEPTH at most). Also packed: both texts of storage_log_debug("TAG",
x ? "this" : "that"), and the format of a snprintf (log lines, SMS answers, the screen), which then goes
through snprintf_packed() (storage_log.c). Left as they are: texts with escapes, anything sent to a server, the
modem or the CTRL (PLAIN below), and the formats of NO_FORMATS (ctrl_isp.c runs with interrupts off, before the
tasks; intermcu_protocol.c makes one inside a critical section).
Every text is unpacked again here and compared.
"""
import collections, glob, os, re, sys

LITERAL = r'(?:"(?:[^"\\\n]|\\.)*"\s*)+'
CALL = re.compile(r'(\b(?:storage_log_debug|ota_log)\(\s*"[A-Z0-9_]+"\s*,\s*)(' + LITERAL + r')(\))')
NO_FORMATS = ("intermcu_protocol.c", "ctrl_isp.c", "ctrl_isp_core.c", "telemetry_formatter.c", "text_scan.c")
FORMAT = re.compile(r'\bsnprintf(\((?:[^;"()]|\([^;"()]*\))*?,\s*)(' + LITERAL + r')(?=[,)])')
CHOICE = re.compile(r'([?:]\s*)(' + LITERAL + r')(?=\s*[:)])')
PLAIN = re.compile(r'^(AT|[/&$\{]|POST |GET |stn_no)|=%')
CODES, MIN_TEXT, MAX_DEPTH, MAX_FORMAT = 158, 8, 8, 150

def text_of(literal):
    t = "".join(re.findall(r'"((?:[^"\\]|\\.)*)"', literal))
    return t if len(t) >= MIN_TEXT and "\\" not in t and all(" " <= c <= "~" for c in t) else None

def choices(s):
    """(start, end) of each text chosen with ?: that is itself the second argument of a log call"""
    for m in re.finditer(r'\b(?:storage_log_debug|ota_log)\(', s):
        i, depth, commas, quote, free = m.end(), 1, 0, False, []
        while depth:
            c = s[i]
            if quote:
                i += c == "\\"
                quote = c != '"'
            elif c == '"':
                quote = True
            elif c in "([{":
                depth += 1
            elif c in ")]}":
                depth -= 1
            elif c == "," and depth == 1:
                commas += 1
            elif c in "?:" and depth == 1 and commas == 1:
                free.append(i)
            i += 1
        for at in free:
            c = CHOICE.match(s, at)
            if c:
                yield c.start(2), c.end(2)

def format_of(literal):
    t = text_of(literal)
    return t if t and "%" in t and not PLAIN.search(t) and len(t) < MAX_FORMAT else None

def main(src, out):
    files = {f: open(f, encoding="utf-8", errors="surrogateescape").read() for f in sorted(glob.glob(os.path.join(src, "*.c")))}
    texts = []
    for s in files.values():
        texts += [t for t in (text_of(m.group(2)) for m in CALL.finditer(s)) if t]
        texts += [t for t in (text_of(s[a:b]) for a, b in choices(s)) if t]
    for f, s in files.items():
        if os.path.basename(f) not in NO_FORMATS:
            texts += [t for t in (format_of(m.group(2)) for m in FORMAT.finditer(s)) if t]
    texts = list(dict.fromkeys(texts))
    work = [[ord(c) for c in t] for t in texts]
    table, depth = [], {}
    while len(table) < CODES:
        pairs = collections.Counter(p for w in work for p in zip(w, w[1:])
                                    if max(depth.get(p[0], 0), depth.get(p[1], 0)) < MAX_DEPTH)
        if not pairs:
            break
        (a, b), n = min(pairs.items(), key=lambda kv: (-kv[1], kv[0]))     # the same result on every run
        if n < 4:
            break
        code = 0x80 + len(table) if len(table) < 128 else len(table) - 126
        table.append((a, b))
        depth[code] = 1 + max(depth.get(a, 0), depth.get(b, 0))
        for w in work:
            i = 0
            while i < len(w) - 1:
                if w[i] == a and w[i + 1] == b:
                    w[i:i + 2] = [code]
                i += 1

    def unpack(w):
        return "".join(chr(c) if 0x20 <= c < 0x80 else unpack(table[c - 0x80 if c >= 0x80 else c + 126]) for c in w)
    packed = {}
    for t, w in zip(texts, work):
        assert unpack(w) == t, t
        packed[t] = '"' + "".join(f"\\{c:03o}" for c in [1] + w) + '"'

    def swap(m):
        t = text_of(m.group(2))
        return m.group(0) if t is None else m.group(1) + packed[t] + "\n" * m.group(2).count("\n") + m.group(3)
    def swap_format(m):
        t = format_of(m.group(2))
        return m.group(0) if t is None else "snprintf_packed" + m.group(1) + packed[t] + "\n" * m.group(2).count("\n")
    os.makedirs(out, exist_ok=True)
    count = 0
    for f, s in files.items():
        new = s
        for a, b in sorted(choices(s), reverse=True):
            t = text_of(s[a:b])
            if t:
                new = new[:a] + packed[t] + "\n" * s[a:b].count("\n") + new[b:]
        new, n = CALL.subn(swap, new)
        if os.path.basename(f) not in NO_FORMATS:
            new = FORMAT.sub(swap_format, new)
        assert new.count("\n") == s.count("\n"), f
        count += n
        with open(os.path.join(out, os.path.basename(f)), "w", encoding="utf-8", errors="surrogateescape") as h:
            h.write("int snprintf_packed(char *out, unsigned int size, const char *format, ...);\n"
                    f'#line 1 "{os.path.abspath(f)}"\n' + new)
    with open(os.path.join(out, "log_pack_dict.h"), "w") as h:
        h.write("/* Generated by scripts/pack_log.py */\n"
                f"#define LOG_PACK_DEPTH {MAX_DEPTH}\n#define LOG_PACK_FORMAT {MAX_FORMAT}\n"
                f"static const unsigned char s_log_pairs[{max(1, len(table))}][2] = {{ "
                + ", ".join(f"{{{a},{b}}}" for a, b in table) + " };\n")
    with open(os.path.join(out, "log_pack_texts.inc"), "w") as h:      # for tests/log_pack_test.c
        for t in texts:
            h.write('{ "' + t.replace('"', '\\"') + '",\n  ' + packed[t] + " },\n")
    before, after = sum(len(t) + 1 for t in texts), sum(len(w) + 2 for w in work) + 2 * len(table)
    print(f"Log text packed: {len(texts)} lines, {before} -> {after} bytes")

if __name__ == "__main__":
    main(sys.argv[1], sys.argv[2])
