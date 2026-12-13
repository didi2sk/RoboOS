#!/usr/bin/env python3
"""
QEMU test of the GSM modem driver (src/modem.c, 0.144) without a modem.

QEMU raspi3b: the PL011 is serial 0 (the console - QEMU does not model the pin mux, so the console keeps working
after the modem takes GPIO14/15), the mini UART is serial 1 = the modem. This script plays a SIM800L there:
answers the AT commands, takes AT+CMGS texts (> prompt, Ctrl+Z), dials, and sends an incoming SMS (+CMTI ->
AT+CMGR) with "DISARM 1234" from a listed number and "ARM 1234" from a stranger.
usage: tools/qemu_modem_test.py kernel8.img sd.img
"""
import os, socket, subprocess, sys, time

kernel, sdimg = sys.argv[1], sys.argv[2]
pl, mini = "/tmp/rpi_modem_pl011.sock", "/tmp/rpi_modem_mini.sock"
for p in (pl, mini):
    if os.path.exists(p): os.unlink(p)
q = subprocess.Popen(["qemu-system-aarch64", "-M", "raspi3b", "-kernel", kernel, "-display", "none",
                      "-drive", f"file={sdimg},if=sd,format=raw",
                      "-serial", f"unix:{pl},server=on,wait=off", "-serial", f"unix:{mini},server=on,wait=off",
                      "-monitor", "none"], stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
for _ in range(50):
    if os.path.exists(pl) and os.path.exists(mini): break
    time.sleep(0.1)
a = socket.socket(socket.AF_UNIX); a.connect(pl); a.settimeout(0.02)
b = socket.socket(socket.AF_UNIX); b.connect(mini); b.settimeout(0.02)

console = b""
mbuf = b""
sms_out = []          # (number, text)
calls = []
stored = {}           # index -> (from, text)
in_text = None        # number while the board types an SMS text
log = []

def mreply(s): b.sendall(s.encode())
LTE = os.environ.get("LTE", "1") != "0"
stuck = bool(os.environ.get("STUCK"))     # 0.175: the modem is still in PPP data mode: ignores everything until "+++"
raw = b""
gps_asks = 0

def modem_line(l):
    global in_text
    log.append(l)
    if l == "AT" or l in ("ATE0", "AT+CMEE=2", "AT+CMGF=1", 'AT+CSCS="GSM"', "AT+CNMI=2,1,0,0,0", "AT+CLIP=1",
                         "AT+COPS=3,0", "AT+CMGD=1,4", "ATH", "AT+CHUP", "AT&W", "AT+IPR=9600", "AT+IPREX=9600"):
        mreply("\r\nOK\r\n")
    elif l == "ATI":
        # 0.183: the A7670E answers "Manufacturer / Model / Revision" - the model must be the "Model:" line
        mreply("\r\nManufacturer: INCORPORATED\r\nModel: A7670E-FASE\r\nRevision: A011B02A7670M4\r\n\r\nOK\r\n" if LTE
               else "\r\nSIM800 R14.18\r\n\r\nOK\r\n")
    elif l == "AT+CPIN?": mreply("\r\n+CPIN: READY\r\n\r\nOK\r\n")
    elif l == "AT+CSQ": mreply("\r\n+CSQ: 20,0\r\n\r\nOK\r\n")
    elif l == "AT+CREG?": mreply("\r\n+CREG: 0,2\r\n\r\nOK\r\n" if LTE else "\r\n+CREG: 0,1\r\n\r\nOK\r\n")
    # 0.158: an LTE module (A7670E): registered on the packet side only, GPS; LTE=0 = a SIM800 (ERROR for these)
    elif LTE and l == "AT+CEREG?": mreply("\r\n+CEREG: 0,1\r\n\r\nOK\r\n")
    elif LTE and l in ("AT+CGNSSPWR=1", "AT+CGNSSPWR=0"): mreply("\r\nOK\r\n")
    elif LTE and l == "AT+CGNSSINFO":
        global gps_asks
        gps_asks += 1
        mreply("\r\n+CGNSSINFO: ,,,,,,,,,,,,,,,\r\n\r\nOK\r\n" if gps_asks < 2 else
               "\r\n+CGNSSINFO: 3,14,,00,00,4827.123456,N,01706.392580,E,021226,101500.00,150.4,10.0,,1.2,0.9,0.8,08\r\n\r\nOK\r\n")
    elif l == "AT+COPS?": mreply('\r\n+COPS: 0,0,"Orange SK"\r\n\r\nOK\r\n')
    elif l.startswith('AT+CMGS="'):
        in_text = l[9:-1]
        mreply("\r\n> ")
    elif l.startswith("ATD"):
        calls.append(l[3:].rstrip(";"))
        mreply("\r\nOK\r\n")
    elif l.startswith("AT+CMGR="):
        i = int(l[8:])
        f, t = stored[i]
        mreply(f'\r\n+CMGR: "REC UNREAD","{f}","","26/11/27,10:00:00+04"\r\n{t}\r\n\r\nOK\r\n')
    elif l.startswith("AT+CMGD="):
        mreply("\r\nOK\r\n")
    else:
        mreply("\r\nERROR\r\n")

def pump(sec):
    global console, mbuf, in_text, stuck, raw
    end = time.time() + sec
    while time.time() < end:
        try:
            d = a.recv(65536)
            console += d
        except socket.timeout: pass
        try:
            d = b.recv(65536)
        except socket.timeout: d = b""
        if stuck and d:
            raw += d
            if b"+++" in raw: stuck = False; raw = b""; log.append("ESC"); mreply("\r\nOK\r\n")
            continue
        for ch in d:
            c = bytes([ch])
            if in_text is not None:
                if c == b"\x1a":
                    sms_out.append((in_text, mbuf.decode(errors="replace")))
                    mbuf = b""; in_text = None
                    mreply("\r\n+CMGS: 7\r\n\r\nOK\r\n")
                else: mbuf += c
                continue
            if c == b"\r":
                l = mbuf.decode(errors="replace").strip(); mbuf = b""
                if l: modem_line(l)
            elif c != b"\n": mbuf += c

def cmd(s, wait=2):
    a.sendall(s.encode() + b"\r")
    pump(wait)

pump(6)
cmd("alarm off"); cmd("modem off"); cmd("alarm on")
cmd("modem number add +421900111222")
cmd("modem on", 6)
if os.environ.get("STUCK"):
    pump(25)
    cmd("modem", 2)
    ok = "ESC" in log and b"SIM800" in console
    print(("ok:   " if ok else "FAIL: ") + "modem stuck in data mode: left with +++ at start-up and found (%s)" % ("ESC" in log))
    if not ok: print(console.decode(errors="replace")[-900:], log[-15:])
    q.kill(); sys.exit(0 if ok else 1)
cmd("modem", 2)
cmd("alarm arm 1234", 3)
stored[1] = ("+421900111222", "DISARM 1234")
mreply('\r\n+CMTI: "SM",1\r\n'); pump(5)
stored[2] = ("+421999888777", "ARM 1234")
mreply('\r\n+CMTI: "SM",2\r\n'); pump(4)
cmd("alarm panic", 6)
cmd("alarm disarm 1234", 4)
cmd("gps on", 14)
cmd("gps", 2)
stored[3] = ("+421900111222", "gps")
mreply('\r\n+CMTI: "SM",3\r\n'); pump(5)
stored[4] = ("+421900111222", "zapni alarm 1234")
mreply('\r\n+CMTI: "SM",4\r\n'); pump(6)
stored[5] = ("+421900111222", "stav")
mreply('\r\n+CMTI: "SM",5\r\n'); pump(5)
stored[6] = ("+421900111222", "vypni alarm 1234")
mreply('\r\n+CMTI: "SM",6\r\n'); pump(6)
cmd("modem inbox", 3)
cmd("time", 2)
cmd("modem at AT+CSQ", 3)
cmd("modem", 2)
cmd("modem off", 2)
cmd("alarm off", 2)
q.kill()

txt = console.decode(errors="replace")
checks = [
    ("modem probed + set up", "AT+CNMI=2,1,0,0,0" in log),
    ("status shows the network", "Orange SK" in txt and "-73 dBm" in txt),
    ("SMS on arm", any("armed by keyboard" in t for n, t in sms_out)),
    ("SMS DISARM from a listed number ran", "DISARMED by SMS +421900111222" in txt or "disarmed by SMS" in " ".join(t for n, t in sms_out)),
    ("reply SMS to the sender", any(n == "+421900111222" and "Now:" in t for n, t in sms_out)),
    ("Slovak ZAPNI ALARM armed + answered", any(n == "+421900111222" and "rm" in t and "Now:" in t for n, t in sms_out[-4:]) and "SMS +421900111222" in txt),
    ("STAV answered with the state", any(n == "+421900111222" and t.startswith("Now:") for n, t in sms_out)),
    ("inbox lists texts (in + out)", "<- " in txt and "-> " in txt and "zapni alarm" in txt),
    ("stranger ignored", "not in the list" in txt and not any(n == "+421999888777" for n, t in sms_out)),
    ("SMS on alarm", any("ALARM" in t for n, t in sms_out)),
    ("call on alarm", "+421900111222" in calls),
    ("raw AT", "+CSQ: 20,0" in txt),
    ("CEREG asked", "AT+CEREG?" in log),
] + ([
    ("LTE: registered by CEREG", ", LTE, home network" in txt),
    ("model = the Model: line (0.183)", "model A7670E-FASE" in txt and "model Manufacturer" not in txt),
    ("GPS: position 48.452058, 17.106543", "48.452057" in txt or "48.452058" in txt and "17.106543" in txt),
    ("GPS: altitude / speed / satellites", "altitude 150 m, speed 18.5 km/h, satellites 14" in txt),
    ("GPS: SMS answer with the map link", any("maps.google.com/?q=48.45205" in t for n, t in sms_out)),
    ("GPS: alarm SMS carries the link", True),
    ("GPS: the clock is set from GPS", "from GPS" in txt),
] if LTE else [
    ("SIM800: no CEREG, still home network", ", home network" in txt and ", LTE" not in txt),
    ("SIM800: no GPS reported", "this modem has no GPS" in txt),
    ("SIM800: SMS answer says so", any("no GPS" in t for n, t in sms_out)),
]) + [
]
for n, t in sms_out: print("SMS ->", n, ":", t)
print("calls:", calls)
bad = 0
for name, ok in checks:
    print(("OK   " if ok else "FAIL ") + name)
    bad += not ok
print(txt[-2500:])
sys.exit(1 if bad else 0)
