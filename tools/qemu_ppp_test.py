#!/usr/bin/env python3
"""
QEMU test of data over LTE (src/ppp.c + netdev.c + modem.c 0.170) with a fake modem + PPP server on the mini UART:
ATD*99# -> CONNECT, LCP (MRU, magic, PAP asked), PAP, IPCP (Nak with 10.64.1.5 + DNS 8.8.8.8 / 8.8.4.4, own address
10.64.0.1), then IPv4: ICMP echo requests are answered for any address, so `ping 8.8.8.8` on the board works.
Also checks: `net lte auto` dials with no cable / WiFi, leaving data mode (+++ guard, ATH) on `net lte off`,
an SMS job queued during the data call ends it and the call is dialed again afterwards.
usage: tools/qemu_ppp_test.py kernel8.img sd.img
"""
import os, socket, struct, subprocess, sys, time

kernel, sdimg = sys.argv[1], sys.argv[2]
pl, mini = "/tmp/rpi_ppp_pl011.sock", "/tmp/rpi_ppp_mini.sock"
for p in (pl, mini):
    if os.path.exists(p): os.unlink(p)
q = subprocess.Popen(["qemu-system-aarch64", "-M", "raspi3b", "-kernel", kernel, "-display", "none",
                      "-drive", f"file={sdimg},if=sd,format=raw",
                      "-serial", f"unix:{pl},server=on,wait=off", "-serial", f"unix:{mini},server=on,wait=off",
                      "-monitor", "none"] + (["-device", "usb-kbd", "-device", "usb-net,netdev=n0", "-netdev", "user,id=n0,restrict=on"] if os.environ.get("DUAL") else []), stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
for _ in range(50):
    if os.path.exists(pl) and os.path.exists(mini): break
    time.sleep(0.1)
a = socket.socket(socket.AF_UNIX); a.connect(pl); a.settimeout(0.02)
b = socket.socket(socket.AF_UNIX); b.connect(mini); b.settimeout(0.02)

console = b""
mbuf = b""
ppp = False                 # data mode: bytes are PPP
frames_in = b""
log = []
sms_texts = []
in_text = None
state = {"ipcp_nak": False, "lcp_acked": False, "pap": False, "ipcp_ok": False, "echo": 0, "ip_rx": 0, "ppp_dials": 0}
last_tx = time.time()
quiet_since = time.time()
plus_seen = []              # silence before +++ (guard time)

def mreply(x): b.sendall(x if isinstance(x, bytes) else x.encode())

def fcs(data):
    f = 0xFFFF
    for c in data:
        f ^= c
        for _ in range(8): f = (f >> 1) ^ 0x8408 if f & 1 else f >> 1
    return (~f) & 0xFFFF

def send_ppp(proto, data):
    body = bytes([0xFF, 3]) + struct.pack(">H", proto) + data
    body += struct.pack("<H", fcs(body))
    out = bytearray([0x7E])
    for c in body:
        out += bytes([0x7D, c ^ 0x20]) if c < 0x20 or c in (0x7D, 0x7E) else bytes([c])
    out.append(0x7E)
    mreply(bytes(out))

def cp(proto, code, ident, data=b""):
    send_ppp(proto, bytes([code, ident]) + struct.pack(">H", len(data) + 4) + data)

def cksum(d):
    if len(d) % 2: d += b"\0"
    s = sum(struct.unpack(">%dH" % (len(d) // 2), d))
    while s >> 16: s = (s & 0xFFFF) + (s >> 16)
    return (~s) & 0xFFFF

def ppp_frame(f):
    if len(f) < 6 or fcs(f[:-2]) != struct.unpack("<H", f[-2:])[0]:
        log.append("bad fcs"); return
    proto = struct.unpack(">H", f[2:4])[0]; d = f[4:-2]
    if proto == 0xC021 and len(d) >= 4:
        code, ident = d[0], d[1]
        if code == 1: cp(0xC021, 2, ident, d[4:]); state["lcp_acked"] = True
        elif code == 9: cp(0xC021, 10, ident, d[4:])
        elif code == 5: cp(0xC021, 6, ident)
    elif proto == 0xC023 and d and d[0] == 1:
        state["pap"] = True; cp(0xC023, 2, d[1], b"\x02ok")
    elif proto == 0x8021 and d and d[0] == 2:
        state["peer_acked"] = True
    elif proto == 0x8021 and d and d[0] == 1:
        opts = d[4:]
        if b"\x03\x06\x00\x00\x00\x00" in opts:
            state["ipcp_nak"] = True
            cp(0x8021, 3, d[1], bytes([3, 6, 10, 64, 1, 5, 0x81, 6, 8, 8, 8, 8, 0x83, 6, 8, 8, 4, 4]))
        else:
            cp(0x8021, 2, d[1], opts); state["ipcp_ok"] = True
    elif proto == 0x0021 and len(d) >= 28 and d[9] == 1 and d[20] == 8:
        state["ip_rx"] += 1
        state["echo"] += 1
        ihl = (d[0] & 15) * 4
        icmp = bytearray(d[ihl:]); icmp[0] = 0; icmp[2:4] = b"\0\0"
        icmp[2:4] = struct.pack(">H", cksum(bytes(icmp)))
        ip = bytearray(d[:ihl]); ip[12:16], ip[16:20] = d[16:20], d[12:16]; ip[8] = 60; ip[10:12] = b"\0\0"
        ip[10:12] = struct.pack(">H", cksum(bytes(ip)))
        send_ppp(0x0021, bytes(ip) + bytes(icmp))

def start_ppp():
    global ppp
    ppp = True; state["ppp_dials"] += 1
    state.update(ipcp_nak=False, lcp_acked=False, pap=False, ipcp_ok=False, peer_acked=False, resend_at=time.time() + 2)
    cp(0xC021, 1, 7, bytes([1, 4, 5, 0xDC, 3, 4, 0xC0, 0x23, 5, 6, 1, 2, 3, 4]))     # MRU, PAP, magic
    cp(0x8021, 1, 3, bytes([3, 6, 10, 64, 0, 1]))                                       # our address: the gateway

def modem_line(l):
    global in_text
    log.append(l)
    if l in ("AT", "ATE0", "AT+CMEE=2", "AT+CMGF=1", 'AT+CSCS="GSM"', "AT+CNMI=2,1,0,0,0", "AT+CLIP=1", "AT+COPS=3,0",
             "AT+CMGD=1,4", "ATH", "AT&W", "AT+CGNSSPWR=1") or l.startswith("AT+CGDCONT") or l.startswith("AT+IPR="):
        mreply("\r\nOK\r\n")
    elif l == "ATI": mreply("\r\nA7670E-FASE\r\n\r\nOK\r\n")
    elif l == "AT+CPIN?": mreply("\r\n+CPIN: READY\r\n\r\nOK\r\n")
    elif l == "AT+CSQ": mreply("\r\n+CSQ: 20,0\r\n\r\nOK\r\n")
    elif l == "AT+CREG?": mreply("\r\n+CREG: 0,2\r\n\r\nOK\r\n")
    elif l == "AT+CEREG?": mreply("\r\n+CEREG: 0,1\r\n\r\nOK\r\n")
    elif l == "AT+COPS?": mreply('\r\n+COPS: 0,0,"Orange SK"\r\n\r\nOK\r\n')
    elif l == "AT+CGNSSINFO": mreply("\r\n+CGNSSINFO: ,,,,,,,,,,,,,,,\r\n\r\nOK\r\n")
    elif l == "ATD*99#":
        mreply("\r\nCONNECT 150000000\r\n"); start_ppp()
    elif l.startswith('AT+CMGS="'):
        in_text = l[9:-1]; mreply("\r\n> ")
    else:
        mreply("\r\nERROR\r\n")

def pump(sec):
    global console, mbuf, frames_in, ppp, in_text, last_tx, quiet_since
    end = time.time() + sec
    while time.time() < end:
        try: console += a.recv(65536)
        except socket.timeout: pass
        try: d = b.recv(65536)
        except socket.timeout: d = b""
        if d:
            if b"+" not in d: quiet_since = time.time()      # the last time the board sent something that is not the start of +++
            if not frames_in.endswith(b"+") and not d.startswith(b"+"): quiet_since = time.time()
            last_tx = time.time()
        if ppp:
            frames_in += d
            if b"+++" in frames_in:                      # may arrive in pieces
                ppp = False; frames_in = b""; mreply("\r\nOK\r\n"); log.append("+++ guard %.1fs" % (time.time() - quiet_since)); continue
            while True:
                s = frames_in.find(b"\x7e")
                if s < 0: frames_in = b""; break
                e = frames_in.find(b"\x7e", s + 1)
                if e < 0: frames_in = frames_in[s:]; break
                raw = frames_in[s + 1:e]; frames_in = frames_in[e:]
                if not raw: continue
                out = bytearray(); esc = False
                for c in raw:
                    if esc: out.append(c ^ 0x20); esc = False
                    elif c == 0x7D: esc = True
                    else: out.append(c)
                ppp_frame(bytes(out))
            if state["lcp_acked"] and not state["peer_acked"] and time.time() > state["resend_at"]:   # a real server repeats its request
                state["resend_at"] = time.time() + 2
                cp(0x8021, 1, 3, bytes([3, 6, 10, 64, 0, 1]))
            continue
        mbuf += d
        while True:
            if in_text is not None and b"\x1a" in mbuf:
                t, mbuf = mbuf.split(b"\x1a", 1)
                sms_texts.append((in_text, t.decode().strip())); in_text = None
                mreply("\r\n+CMGS: 1\r\n\r\nOK\r\n"); continue
            if in_text is not None: break
            i = mbuf.find(b"\r")
            if i < 0: break
            l = mbuf[:i].decode(errors="replace").strip(); mbuf = mbuf[i + 1:]
            if l: modem_line(l)

def send(cmd, wait=1.0):
    a.sendall(cmd.encode() + b"\r"); pump(wait)

fails = 0
def check(c, m):
    global fails
    print(("ok:   " if c else "FAIL: ") + m)
    if not c: fails += 1

pump(5)
send("modem on", 6)
send("modem apn internet", 1)
if os.environ.get("DUAL"):
    # LAN (QEMU usb-net, restrict=on: DHCP + gateway 10.0.2.2 work, the internet does not) + LTE as the way out
    send("net lte auto", 1)
    pump(65)
    send("net lte", 1.5)
    check(b"internet through it: NO" in console, "the LAN probe found no internet")
    check(b"internet goes through: LTE" in console and state["ppp_dials"] >= 1, "default route moved to LTE while the LAN stays up")
    check(b"LAN: up" in console, "LAN still up")
    console = b""
    send("ping 10.0.2.2 2", 5)
    check(b"2 received" in console and state["echo"] == 0, "the LAN gateway is pinged over the LAN, not over PPP")
    console = b""
    send("ping 8.8.8.8 2", 6)
    check(state["echo"] >= 1, "internet addresses go over PPP (%d echoes)" % state["echo"])
    if fails and os.environ.get("DEBUG"): print(console.decode(errors="replace")[-3000:]); print(log[-25:])
    q.kill(); print("\n%d FAILED" % fails if fails else "\nall OK"); sys.exit(1 if fails else 0)
send("net lte on", 1)
pump(20)
check(state["ppp_dials"] >= 1, "board dialed ATD*99# (data call)")
check(state["lcp_acked"] and state["pap"], "LCP acked, PAP sent (the server asked for it)")
check(state["ipcp_nak"] and state["ipcp_ok"], "IPCP: Nak round and ack")
send("net lte", 1.5)
check(b"internet goes through: LTE" in console and b"10.64.1.5" in console, "`net lte`: PPP up, address 10.64.1.5, carries the network")
send("ip", 1.5)
check(b"default route (internet)" in console, "`ip`: LTE is the default route")
console = b""
send("ping 8.8.8.8", 8)
check(state["echo"] >= 1, "the ping went out over PPP (fake server saw %d echo requests)" % state["echo"])
check(b"4 received" in console, "ping answered 4 of 4")
# an SMS queued during the data call ends it, the SMS goes out, the call is dialed again
d0 = state["ppp_dials"]
send('modem sms +421900111222 hello over lte', 1)
pump(14)
check(any(t[1] == "hello over lte" for t in sms_texts), "SMS sent while data was up (data mode left first): %r" % (sms_texts,))
g = [float(l.split()[2][:-1]) for l in log if l.startswith("+++ guard")]
check(bool(g) and min(g) >= 1.0, "+++ after a guard time of >= 1 s of silence (%s)" % g)
pump(20)
check(state["ppp_dials"] > d0 and state["ipcp_ok"], "data call dialed again after the SMS (%d -> %d)" % (d0, state["ppp_dials"]))
# off
send("net lte off", 1)
pump(10)
check(not ppp, "net lte off: data mode left")
ipr = [l for l in log if l.startswith("AT+IPR=")]
check("AT+IPR=115200" in ipr and ipr[-1] == "AT+IPR=9600", "speed raised for the data call and back to 9600 afterwards: %s" % ipr[-4:])
iprd = [i for i, l in enumerate(log) if l == "AT+IPR=115200"]
atd = [i for i, l in enumerate(log) if l == "ATD*99#"]
check(bool(iprd) and bool(atd) and iprd[0] < atd[0], "AT+IPR=115200 came before ATD*99#")
send("modem", 1.5)
check(b"data speed 115200 baud" in console, "`modem` shows the data speed")
send("net lte", 1.5)
check(b"LTE data (PPP over the modem): off" in console, "status says off")
send("net lte auto", 1)
pump(40)
check(ppp, "auto: no cable, no WiFi -> dialed after ~20 s")
if fails and os.environ.get("DEBUG"): print(console.decode(errors="replace")[-3000:]); print(log[-25:])
q.kill()
print("\n%d FAILED" % fails if fails else "\nall OK")
sys.exit(1 if fails else 0)
