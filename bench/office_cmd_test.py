#!/usr/bin/env python3
"""Office commands, end to end: the LPC firmware's own code (ota_test as the unit) against ota_server/lpc_ota.py on this
computer, and a change of the signing key. From host_tests.sh: office_cmd_test.py <folder> <unit, new key> <unit, old key> <new> <old>"""
import http.cookiejar, os, re, sqlite3, subprocess, sys, tempfile, time, urllib.error, urllib.parse, urllib.request
O, NEW_UNIT, OLD_UNIT, NEW, OLD = sys.argv[1:6]
ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
PORT = 5084
U = f"http://127.0.0.1:{PORT}"
D = tempfile.mkdtemp(dir=O)
bad = n = 0


def want(what, ok, seen=""):
    global bad, n
    n += 1
    if not ok:
        bad += 1
        print(f"FAILED office_cmd_test: {what}: {seen}")


def serve(**keys):
    env = dict(os.environ, LPCOTA_DATA=D, LPCOTA_PORT=str(PORT), LPCOTA_BIND="127.0.0.1", LPCOTA_PASSWORD="testonly", PYTHONDONTWRITEBYTECODE="1", **keys)
    p = subprocess.Popen([sys.executable, f"{ROOT}/ota_server/lpc_ota.py"], env=env, stdout=open(f"{D}/log", "a"), stderr=subprocess.STDOUT)
    for _ in range(100):
        try:
            urllib.request.urlopen(U + "/login").read()
            break
        except OSError:
            time.sleep(0.05)
    post("/login", user="admin", password="testonly")
    return p


web = urllib.request.build_opener(urllib.request.HTTPCookieProcessor(http.cookiejar.CookieJar()))


def get(path):
    return web.open(U + path).read().decode()


def post(to, **f):
    if to != "/login":
        f["csrf"] = re.search(r"name='csrf' value='([0-9a-f]*)'", get("/?tab=commands")).group(1)
    return urllib.parse.unquote_plus(web.open(U + to, urllib.parse.urlencode(f).encode()).geturl())


def upload(name, data):
    csrf = re.search(r"name='csrf' value='([0-9a-f]*)'", get("/?tab=commands")).group(1)
    b = "----aio"
    body = (f"--{b}\r\nContent-Disposition: form-data; name=\"csrf\"\r\n\r\n{csrf}\r\n--{b}\r\nContent-Disposition: form-data; "
            f"name=\"file\"; filename=\"{name}\"\r\nContent-Type: application/octet-stream\r\n\r\n").encode() + data + f"\r\n--{b}--\r\n".encode()
    web.open(urllib.request.Request(U + "/upload", body, {"Content-Type": f"multipart/form-data; boundary={b}"})).read()


def db(sql, *a):
    con = sqlite3.connect(f"{D}/ota.db", timeout=5)
    try:
        return con.execute(sql, a).fetchall()
    finally:
        con.close()


class Unit:
    def __init__(self, program):
        self.p = subprocess.Popen([program], env=dict(os.environ, OFFICE_URL=U), stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)

    def say(self, line):
        self.p.stdin.write(line + "\n")
        self.p.stdin.flush()

    def slot(self, k=2, sent=1, fault=""):
        """One slot; 2, 6, 10 ... are the hourly ones of station 1922."""
        self.say(fault or "ok")
        self.say(f"slot {k} {sent}")
        out = ""
        while True:
            line = self.p.stdout.readline()
            out += line
            if line.startswith("END") or not line:
                return out


def send(cmd, sure=True, **f):
    return post("/cmd", stn=KEY, cmd=cmd, back=f"/s?k={KEY}", **(dict(sure="1") if sure else {}), **f)


def last(cols="state, reply"):
    return db(f"SELECT {cols} FROM commands ORDER BY id DESC LIMIT 1")[0]


srv = serve(LPCOTA_CMD_KEY=OLD)
u = old = new = None
try:
    u = old = Unit(OLD_UNIT)
    get("/lpc/check?id=001922&p=1&cc=00000000&v=7.06&c=AAAA1111&s=0&t=00000000&w=0")
    KEY = db("SELECT key FROM stations")[0][0]
    PAGE = "/s?k=" + urllib.parse.quote(KEY)
    want("older LPC firmware: none", "Needs firmware 7.07" in send("STOP"))
    get("/lpc/check?id=001922&p=1&cc=00000000&v=7.07&c=AAAA1111&s=0&t=00000000&w=0")
    u.slot()
    # Looking
    for c, a in (("STATUS", "battery"), ("GPS", ""), ("CONFIG", "server 1 only")):
        send(c); u.slot(); want(c, last()[0] == "done", last()); want(c + " on the page", a in get(PAGE))
    send("UPDATE"); o = u.slot(); want("update: looked in the same slot", "checks=1" in o and last()[0] == "done", o)
    send("UPDATE"); o = u.slot(sent=0); want("update: record not delivered", "checks=0" in o and "Not looked for" in get(PAGE), o)
    # Changes
    want("stop needs the tick", "tick the box" in send("STOP", sure=False))
    send("STOP"); o = u.slot(); want("stop", "stopped=1" in o and "runs=1" in o and last()[0] == "done", o); want("its words", "SENDING STOPPED" in last()[1])
    o = u.slot(3, 0); want("a stopped unit still asks (slots after a command)", "asked=1" in o, o)
    for k in (4, 5, 7): u.slot(k, 0)
    want("... then hourly only", "asked=0" in u.slot(8, 0) and "asked=1" in u.slot(10, 0))
    send("RESUME"); o = u.slot(14, 0); want("a stopped unit is started again", "stopped=0" in o and last()[0] == "done", o)
    send("SET_SERVER_2", host="varsha.rtdas-backup.example.in", port="8085", path="/a/b-c/Data.aspx?x=1&y=2", key="abc_1-2.x")
    o = u.slot(); want("server 2", "s2=varsha.rtdas-backup.example.in:8085/a/b-c/Data.aspx?x=1&y=2" in o and last()[0] == "done", (o, last()))
    send("SET_SERVER_MODE", mode="2"); want("mode", "mode=2" in u.slot()); want("mode done", last()[0] == "done")
    send("SERVER_2_OFF"); want("server 2 off", "mode=0 s2=:" in u.slot())
    send("SET_SERVER_MODE", mode="1"); u.slot(); want("a refused one is Not done", last()[0] == "failed", last())
    send("ADD_NUM", num="9000000001"); send("GET_NUM"); send("DEL_NUM", num="9000000002"); o = u.slot()
    want("three in a slot", [r[0] for r in db("SELECT state FROM commands ORDER BY id DESC LIMIT 3")] == ["failed", "done", "done"], o)
    want("numbers listed", "9980945474 9000000001" in db("SELECT reply FROM commands WHERE cmd='GET_NUM'")[0][0])
    send("SET_TIME"); want("clock", "runs=1" in u.slot() and last()[0] == "done")
    for c, f in (("RESTART", {}), ("SIM_NUMBER", {}), ("SET_SERVER_1", dict(host="a.b.in")), ("RESEND", {"date": "2026-01-01", "from": "10:00"})):
        want(c + " not for LPC", "LPC units don't have" in send(c, **f))
    want("... nor in its list", "value='RESTART'" not in get(PAGE) and "value='STOP'" in get(PAGE))
    # A lost answer: given again, answered again, not run again
    send("ERASE_DATA"); o = u.slot(fault="lose"); want("erase ran, answer lost twice", "erases=1" in o, o)
    db_state = last()[0]; o = u.slot(); want("erased once only", "erases=1" in o and "runs=0" in o and last()[0] == "done", (db_state, o))
    # Made up, altered or recorded
    send("SET_SERVER_MODE", mode="0"); o = u.slot(fault="forge"); want("altered: refused", "runs=0" in o and last()[0] == "badsig", (o, last()))
    send("STOP"); u.slot(); send("RESUME"); o = u.slot(fault="replay"); want("recorded: refused", "stopped=1" in o and "runs=0" in o and "signature wrong" in o, (o, last()))
    want("the real one after it", "stopped=0" in u.slot())
    # No SD card
    u.say("card 0")
    send("STOP"); want("no card: stop runs", "stopped=1" in u.slot()); send("RESUME"); want("no card: resume runs", "stopped=0" in u.slot())
    send("ERASE_DATA"); o = u.slot(); want("no card: erase runs", "erases=2" in o and last()[0] == "done" and "ERASING" in last()[1], (o, last()))
    send("ERASE_DATA"); o = u.slot(fault="lose"); want("no card: erase ran, answer lost", "erases=3" in o, o)
    o = u.slot(); want("no card: erased once only", "erases=3" in o and "runs=0" in o and last()[0] == "done", (o, last()))
    u.say("card 1")
    # 19 Dec 2026: an SD card fault on the page: AIO9 ESP32 Health card only, DWLR and LPC from 7.03 Watch, older LPC Act now
    for i, (p, v, cls) in enumerate(((11, "7.07", None), (30, "DWLR-D15-S.32", "wait"), (0, "7.03", "wait"), (0, "7.06", "wait"), (0, "6.9.64", "bad"), (2, "", "bad"))):
        sid = f"00250{i}"
        get(f"/lpc/check?id={sid}&p={p}&v={v}&c=AAAA1111&s=0&t=00000000&hs=OK&sd=0&sent=96")
        k = db(f"SELECT key FROM stations WHERE shown_id='{sid}'")[0][0]
        row = re.search(r"<tr[^>]*>(?:(?!</tr>).)*" + sid + r"(?:(?!</tr>).)*</tr>", get(f"/?tab=stations&type={p}"), re.S)
        got = re.findall(r"js-dot ([a-z]+)' title='[^']*SD card fault", row.group(0)) if row else "no row"
        want(f"SD fault, type {p} {v or 'no version'}: {cls or 'not listed'}", got == ([cls] if cls else []), (got, row and row.group(0)[:600]))
        card = get("/s?k=" + urllib.parse.quote(k)); want("... on its Health card", "<span>Status</span><span><span class='badt'>SD card fault" in card)
    # 19 Dec 2026: a CTRL file for a unit with no card: offered from 7.07, not before
    with open(os.path.join(ROOT, "LPC845", "ctrl.hex"), "rb") as f: ctrl = f.read()
    for sid, v, yes in (("002511", "7.06", False), ("002512", "7.07", True), ("002513", "7.06", "card")):
        ask = f"/lpc/check?id={sid}&p=0&v={v}&c=AAAA1111&s=0&t=00000000&cc=12345678&w=0" + ("" if yes == "card" else "&m=f")
        get(ask); k = db(f"SELECT key FROM stations WHERE shown_id='{sid}'")[0][0]
        if not db("SELECT 1 FROM builds WHERE profile=9"): upload("ctrl.hex", ctrl)
        bid, crc, img = db("SELECT id, file_crc, image_crc FROM builds WHERE profile=9")[0]
        post("/station/ctrl", key=k, target=str(bid), back="/")
        want(f"CTRL file, {v}, {'card' if yes == 'card' else 'no card'}", (get(ask) == f"OTA CTRL {len(ctrl)} {crc} {img}\n") == bool(yes), get(ask))
        if yes: want("... its pieces", get(f"/lpc/fw?id={sid}&c={crc}&o=0&n=1024").split("\n", 1)[1][:200] == ctrl[:1024].decode()[:200])
    # A new signing key: the server first, with the old one kept; the units one by one
    srv.terminate(); srv.wait(); srv = serve(LPCOTA_CMD_KEY=NEW, LPCOTA_CMD_KEY_OLD=OLD)
    want("the page says who has the old one", "Still on the old one: 001922" in get("/?tab=commands"), re.findall("Still on.{60}", get("/?tab=commands")))
    send("STOP"); want("old key: still works", "stopped=1" in u.slot() and last()[0] == "done", last())
    u = new = Unit(NEW_UNIT); u.slot(); send("STOP"); o = u.slot(); want("new key works", "stopped=1" in o and last()[0] == "done", (o, last()))
    want("nobody on the old one", "No station uses the old one" in get("/?tab=commands"))
    send("RESUME"); o = old.slot(); want("the old key is not heard for it any more", "runs=0" in o and last()[0] == "wait", (o, last()))
    want("... the new one is", "stopped=0" in new.slot() and last()[0] == "done")
    srv.terminate(); srv.wait(); srv = serve(LPCOTA_CMD_KEY=NEW); send("GET_NUM"); new.slot(); want("old key taken out", last()[0] == "done", last())
    # and the next change after that
    srv.terminate(); srv.wait(); srv = serve(LPCOTA_CMD_KEY="3" * 64, LPCOTA_CMD_KEY_OLD=NEW); send("GET_NUM"); new.slot(); want("a second change of key", last()[0] == "done", last())
    # A new station ID: comes back as a new station, the command is answered
    send("SET_STN_ID", id="1930"); o = new.slot(); want("new ID", "id=00001930" in o and last()[0] == "done", (o, last()))
finally:
    for x in (old, new):
        if x:
            x.p.stdin.close(); x.p.wait()
            want("the unit's own checks", x.p.returncode == 0, x.p.returncode)
    srv.terminate()
if "Traceback" in open(f"{D}/log").read():
    want("server faults", False, open(f"{D}/log").read()[-1500:])
print(f"{'FAILED' if bad else 'ALL PASS'}: office_cmd_test, {n} checks (the unit's code on the real office page)")
