#!/usr/bin/env python3
"""QEMU test of src/notify.c (0.193): Telegram + e-mail direct to the MX.
Host fakes: DNS on 127.0.0.1:53 (MX for test.example, A names -> 10.0.2.2), an SMTP server with STARTTLS on
127.0.0.1:12525 (the board reaches the host at 10.0.2.2), a Telegram bot API (plain http) on 127.0.0.1:18090.
usage: tools/qemu_notify_test.py kernel8.img     (needs root for port 53, openssl, qemu-system-aarch64)"""
import socket, ssl, struct, subprocess, sys, threading, time, os, json, tempfile, re
kernel = sys.argv[1] if len(sys.argv) > 1 else "kernel8.img"
here = os.path.dirname(os.path.abspath(__file__))
tmp = tempfile.mkdtemp()
subprocess.run(["openssl", "req", "-x509", "-newkey", "ec", "-pkeyopt", "ec_paramgen_curve:prime256v1", "-nodes", "-days", "2",
                "-subj", "/CN=mail.test.example", "-keyout", tmp + "/k.pem", "-out", tmp + "/c.pem"], check=True, capture_output=True)
ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER); ctx.load_cert_chain(tmp + "/c.pem", tmp + "/k.pem")

mails, tg_msgs, dns_q = [], [], []
STARTTLS = [True]

# ---------- DNS ----------
def name_at(d, p):
    out = []
    while d[p]:
        l = d[p]; out.append(d[p + 1:p + 1 + l].decode()); p += 1 + l
    return ".".join(out), p + 1
def enc(n): return b"".join(bytes([len(x)]) + x.encode() for x in n.split(".")) + b"\0"
def dns():
    u = socket.socket(socket.AF_INET, socket.SOCK_DGRAM); u.bind(("127.0.0.1", 53))
    while True:
        d, a = u.recvfrom(512)
        qn, p = name_at(d, 12); qt = struct.unpack(">H", d[p:p + 2])[0]
        dns_q.append((qn, qt))
        q = d[12:p + 4]
        ans = b""; rc = 0; n = 0
        if qt == 15 and qn == "test.example":
            for pref, h in ((20, "mx2.test.example"), (10, "mail.test.example")):     # out of order on purpose
                rd = struct.pack(">H", pref) + enc(h)
                ans += b"\xc0\x0c" + struct.pack(">HHIH", 15, 1, 60, len(rd)) + rd; n += 1
        elif qt == 1 and qn.endswith(".test.example") or qn == "nomx.example":
            ans += b"\xc0\x0c" + struct.pack(">HHIH", 1, 1, 60, 4) + bytes([10, 0, 2, 2]); n += 1
        elif qt == 15 and qn == "nomx.example": pass
        elif qt == 15 and qn == "gone.example": rc = 3
        elif qt == 15 and qn == "nomx.example": pass
        u.sendto(d[:2] + struct.pack(">HHHHH", 0x8180 | rc, 1, n, 0, 0) + q + ans, a)
threading.Thread(target=dns, daemon=True).start()

# ---------- SMTP ----------
def smtp_client(c):
    f = c.makefile("rwb", buffering=0); tls = False
    def w(s): (c if not tls else c).sendall(s.encode())
    def rl():
        buf = b""
        while not buf.endswith(b"\n"):
            x = c.recv(1)
            if not x: return None
            buf += x
        return buf.decode().rstrip("\r\n")
    w("220 mail.test.example ESMTP fake\r\n")
    cur = {"to": [], "from": None, "data": None, "tls": False}
    while True:
        l = rl()
        if l is None: return
        cmd = l.split(" ")[0].upper()
        if cmd == "EHLO":
            w("250-mail.test.example\r\n" + ("250-STARTTLS\r\n" if STARTTLS[0] and not cur["tls"] else "") + "250 SIZE 1000000\r\n")
        elif cmd == "STARTTLS":
            w("220 go ahead\r\n"); c = ctx.wrap_socket(c, server_side=True); cur["tls"] = True
        elif cmd == "MAIL": cur["from"] = l[10:]; w("250 ok\r\n")
        elif cmd == "RCPT":
            if "bad@" in l: w("550 5.1.1 no such user\r\n")
            else: cur["to"].append(l[8:]); w("250 ok\r\n")
        elif cmd == "DATA":
            w("354 end with .\r\n"); data = b""
            while not data.endswith(b"\r\n.\r\n"):
                x = c.recv(4096)
                if not x: return
                data += x
            mails.append(dict(cur, data=data.decode())); w("250 queued\r\n")
        elif cmd == "QUIT": w("221 bye\r\n"); c.close(); return
        else: w("500 what\r\n")
def smtp():
    s = socket.socket(); s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1); s.bind(("127.0.0.1", 12525)); s.listen(4)
    while True:
        c, _ = s.accept(); threading.Thread(target=lambda c=c: smtp_client(c), daemon=True).start()
threading.Thread(target=smtp, daemon=True).start()

# ---------- Telegram ----------
def tg():
    s = socket.socket(); s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1); s.bind(("127.0.0.1", 18090)); s.listen(4)
    while True:
        c, _ = s.accept(); d = b""
        while b"\r\n\r\n" not in d: d += c.recv(4096)
        h, b = d.split(b"\r\n\r\n", 1)
        cl = int(re.search(rb"Content-Length: (\d+)", h, re.I).group(1))
        while len(b) < cl: b += c.recv(4096)
        path = h.split(b" ")[1].decode()
        if path == "/botTOK123/sendMessage":
            tg_msgs.append(json.loads(b)); r = b'{"ok":true,"result":{}}'; st = "200 OK"
        else:
            r = b'{"ok":false,"error_code":401,"description":"Unauthorized"}'; st = "401 Unauthorized"
        c.sendall(("HTTP/1.1 %s\r\nContent-Type: application/json\r\nContent-Length: %d\r\nConnection: close\r\n\r\n" % (st, len(r))).encode() + r); c.close()
threading.Thread(target=tg, daemon=True).start()

# ---------- the board ----------
img = tmp + "/blank.img"; open(img, "wb").write(b"\0" * (4 << 20))
cmds = ["ip set 10.0.2.20 255.255.255.0 10.0.2.2", "~3",
        "notify telegram TOK123 4242", "notify telegram url http://10.0.2.2:18090",
        "notify mail from robo@home.example", "notify mail to add me@test.example", "notify mail to add you@test.example", "notify mail port 12525",
        "notify mx test.example", "notify mx gone.example", "notify mx nomx.example",
        "notify on", "notify test", "~4",
        "notify send ALARM: front door", "~10",
        "notify mail to del me@test.example", "notify mail to del you@test.example", "notify mail to add bad@test.example", "notify test mail", "~4",
        "notify telegram BADTOK", "notify test telegram", "~3", "notify"]
r = subprocess.run([sys.executable, os.path.join(here, "qemu_net_test.py"), kernel, img] + cmds, capture_output=True, text=True, timeout=240)
out = r.stdout + r.stderr
print(out[-5000:])
ok = True
def check(name, cond):
    global ok
    print(("OK   " if cond else "FAIL ") + name); ok = ok and cond
check("MX queried", ("test.example", 15) in dns_q)
check("MX sorted (mail.test.example first)", re.search(r"mail\.test\.example\s+mx2\.test\.example", out) is not None)
check("NXDOMAIN reported", "no such domain" in out)
check("Telegram message arrived", any(m.get("chat_id") == "4242" and "test message" in m["text"] for m in tg_msgs))
check("Telegram event arrived", any("ALARM: front door" in m["text"] for m in tg_msgs))
check("mail arrived (STARTTLS)", any(m["tls"] and "test message" in m["data"] for m in mails))
check("both recipients in one session", any(len(m["to"]) == 2 for m in mails))
check("mail event arrived", any("ALARM: front door" in m["data"] for m in mails))
check("headers", any("Subject: [RoboOS " in m["data"] and "From: robo@home.example" in m["data"] and "Message-ID: <" in m["data"] for m in mails))
check("550 shown", "no such user" in out)
check("Telegram 401 shown", "Unauthorized" in out)
print("--- first mail ---\n" + (mails[0]["data"] if mails else ""))
print("ALL OK" if ok else "SOME FAILED")
sys.exit(0 if ok else 1)
