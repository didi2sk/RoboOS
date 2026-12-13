#!/usr/bin/env python3
"""
QEMU test of the modem's MQTT side (0.164): needs mosquitto + usb-net. The mini UART (serial 1) is a fake SIM800L / A7670.
usage: tools/qemu_modem_mqtt_test.py kernel8.img sd.img     (use a COPY of the image: settings are saved on it)
"""
import json, os, shutil, socket, subprocess, sys, time

kernel, sdimg = sys.argv[1], sys.argv[2]
pl, mini = "/tmp/rpi_mm_pl011.sock", "/tmp/rpi_mm_mini.sock"
for p in (pl, mini):
    if os.path.exists(p): os.unlink(p)
open("/tmp/mm.conf", "w").write("listener 1883 0.0.0.0\nallow_anonymous true\nuser root\n")
mos = subprocess.Popen(["mosquitto", "-c", "/tmp/mm.conf"], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
time.sleep(0.5)
sublog = open("/tmp/mm_sub.log", "w")
sub = subprocess.Popen(["mosquitto_sub", "-h", "127.0.0.1", "-t", "roboos/#", "-t", "homeassistant/#", "-v"], stdout=sublog, stderr=subprocess.STDOUT)
q = subprocess.Popen(["qemu-system-aarch64", "-M", "raspi3b", "-kernel", kernel, "-display", "none",
                      "-drive", f"file={sdimg},if=sd,format=raw", "-device", "usb-net,netdev=n0", "-netdev", "user,id=n0",
                      "-serial", f"unix:{pl},server=on,wait=off", "-serial", f"unix:{mini},server=on,wait=off",
                      "-monitor", "none"], stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
for _ in range(50):
    if os.path.exists(pl) and os.path.exists(mini): break
    time.sleep(0.1)
a = socket.socket(socket.AF_UNIX); a.connect(pl); a.settimeout(0.02)
b = socket.socket(socket.AF_UNIX); b.connect(mini); b.settimeout(0.02)

console = b""; mbuf = b""; sms_out = []; calls = []; in_text = None; log = []
def mreply(s): b.sendall(s.encode())
def modem_line(l):
    global in_text
    log.append(l)
    if l in ("AT", "ATE0", "AT+CMEE=2", "AT+CMGF=1", 'AT+CSCS="GSM"', "AT+CNMI=2,1,0,0,0", "AT+CLIP=1", "AT+COPS=3,0", "AT+CMGD=1,4", "ATH", "AT+CHUP", "AT&W", "ATA") or l.startswith("AT+CMGD="):
        mreply("\r\nOK\r\n")
    elif l == "ATI": mreply("\r\nSIM800 R14.18\r\n\r\nOK\r\n")
    elif l == "AT+CPIN?": mreply("\r\n+CPIN: READY\r\n\r\nOK\r\n")
    elif l == "AT+CSQ": mreply("\r\n+CSQ: 20,0\r\n\r\nOK\r\n")
    elif l == "AT+CREG?": mreply("\r\n+CREG: 0,1\r\n\r\nOK\r\n")
    elif l == "AT+COPS?": mreply('\r\n+COPS: 0,0,"Orange SK"\r\n\r\nOK\r\n')
    elif l == "AT+GMR": mreply("\r\nVersion line\r\nsecond line\r\n\r\nOK\r\n")
    elif l.startswith('AT+CMGS="'): in_text = l[9:-1]; mreply("\r\n> ")
    elif l.startswith("ATD"): calls.append(l[3:].rstrip(";")); mreply("\r\nOK\r\n")
    elif l.startswith("AT+CMGR="):
        mreply('\r\n+CMGR: "REC UNREAD","+421777000111","","26/11/27,10:00:00+04"\r\nHello "Robo"\r\nsecond line\r\n\r\nOK\r\n')
    else: mreply("\r\nERROR\r\n")

def pump(sec):
    global console, mbuf, in_text
    end = time.time() + sec
    while time.time() < end:
        try: console += a.recv(65536)
        except socket.timeout: pass
        try: d = b.recv(65536)
        except socket.timeout: d = b""
        for ch in d:
            c = bytes([ch])
            if in_text is not None:
                if c == b"\x1a":
                    sms_out.append((in_text, mbuf.decode(errors="replace"))); mbuf = b""; in_text = None
                    mreply("\r\n+CMGS: 7\r\n\r\nOK\r\n")
                else: mbuf += c
                continue
            if c == b"\r":
                l = mbuf.decode(errors="replace").strip(); mbuf = b""
                if l: modem_line(l)
            elif c != b"\n": mbuf += c

def cmd(s, wait=2):
    a.sendall(s.encode() + b"\r"); pump(wait)
def pub(t, m, wait=2.5):
    subprocess.run(["mosquitto_pub", "-h", "127.0.0.1", "-t", "roboos/" + NAME + "/" + t, "-m", m]); pump(wait)

pump(6)
cmd("modem number add +421900111222")
cmd("modem on", 6)
cmd("mqtt broker 10.0.2.2", 3)
pump(25)
sublog.flush()
txt = open("/tmp/mm_sub.log").read()
NAME = next((l.split("/")[1] for l in txt.splitlines() if l.startswith("roboos/") and l.split()[0].endswith("/status")), "rpi3")
print("board topic:", NAME)
pub("set/sms", "+421900111222 hello from mqtt")                              # list + plain
pub("set/sms", '{"to":"+421900111222","text":"json \\"quoted\\"\\nline2"}')    # JSON
pub("set/sms", "+421999000111 spam")                                         # not in the list
pub("set/call", "+421900111222")
pub("set/hangup", "x")
pub("set/at", "AT+GMR")                                                      # off by default
cmd("modem set mqtt_at on", 2)
pub("set/at", "AT+GMR")
pub("set/at", "ATD123")                                                      # allowed (user enabled) - just to see it run
pub("set/call", '{"to":"+421999000111","seconds":0}')                        # calls go to any number by default
cmd("modem set mqtt_any_call off", 2)
pub("set/call", '{"to":"+421999000222"}')                                    # refused (list only)
cmd("modem set mqtt_any_call on", 2)
pub("set/hangup", "x")
mreply('\r\nRING\r\n\r\n+CLIP: "+421900111222",145,"",0,"",0\r\n'); pump(2)
mreply('\r\nRING\r\n\r\n+CLIP: "+421900111222",145,"",0,"",0\r\n'); pump(1)
pub("set/answer", "x")
mreply("\r\nNO CARRIER\r\n"); pump(2)
mreply('\r\nRING\r\n'); pump(4)                                                # hidden number
mreply("\r\nNO CARRIER\r\n"); pump(2)
cmd("modem set mqtt_in_any off", 2)
mark = len(open("/tmp/mm_sub.log").read()) if False else 0
mreply('\r\nRING\r\n\r\n+CLIP: "+421666555444",145,"",0,"",0\r\n'); pump(2)       # stranger: not reported, cannot be answered
pub("set/answer", "x")
mreply("\r\nNO CARRIER\r\n"); pump(2)
ata_before = log.count("ATA")
cmd("modem set mqtt_in_any on", 2)
cmd("modem number add +421900333444 answer 2", 2)                              # 0.167 per-number auto answer
mreply('\r\nRING\r\n\r\n+CLIP: "+421900111222",145,"",0,"",0\r\n'); pump(4)       # listed, no auto answer
ata_plain = log.count("ATA")
mreply("\r\nNO CARRIER\r\n"); pump(2)
mreply('\r\nRING\r\n\r\n+CLIP: "+421900333444",145,"",0,"",0\r\n'); pump(1)
ata_early = log.count("ATA")
mreply('\r\nRING\r\n\r\n+CLIP: "+421900333444",145,"",0,"",0\r\n'); pump(3)
ata_auto = log.count("ATA")
mreply("\r\nNO CARRIER\r\n"); pump(2)
cmd("modem number answer +421900333444 off", 2)
mreply('\r\nRING\r\n\r\n+CLIP: "+421900333444",145,"",0,"",0\r\n'); pump(4)
ata_off = log.count("ATA")
mreply("\r\nNO CARRIER\r\n"); pump(2)
mreply('\r\n+CMTI: "SM",5\r\n'); pump(4)
cmd("modem", 2)
sublog.flush()
q.kill(); sub.kill(); mos.kill()
mq = open("/tmp/mm_sub.log").read()
msgs = [l.split(" ", 1) for l in mq.splitlines() if " " in l]
def topics(suffix): return [m[1] for m in msgs if m[0] == f"roboos/{NAME}/{suffix}"]
def js(suffix): 
    r = []
    for x in topics(suffix):
        try: r.append(json.loads(x))
        except Exception: pass
    return r
calls_json = js("modem/call")
checks = [
    ("plain set/sms sent to the listed number", ("+421900111222", "hello from mqtt") in sms_out),
    ("JSON set/sms with quotes + newline", any(n == "+421900111222" and t == 'json "quoted"\nline2' for n, t in sms_out)),
    ("not in the list -> refused, nothing sent", not any(n == "+421999000111" for n, t in sms_out) and any((not r["ok"]) and "list" in r.get("error", "") for r in js("modem/sms/result"))),
    ("sms/result ok:true", any(r["ok"] for r in js("modem/sms/result"))),
    ("set/call dialed", "+421900111222" in calls),
    ("call state dialing", any(c["state"] == "dialing" and c["direction"] == "out" for c in calls_json)),
    ("set/hangup sent CHUP + ATH + idle", "AT+CHUP" in log and "ATH" in log and any(c["state"] == "idle" and c.get("reason") == "hangup" for c in calls_json)),
    ("set/at off by default", any((not r["ok"]) and "mqtt_at" in r.get("error", "") for r in js("modem/at"))),
    ("set/at answer (2 lines)", any(r["ok"] and r["answer"] == "Version line\nsecond line" for r in js("modem/at"))),
    ("set/call any number with seconds 0", "+421999000111" in calls),
    ("any_call off -> refused", "+421999000222" not in calls and any((not r["ok"]) and "mqtt_any_call" in r.get("error", "") for r in js("modem/call/result"))),
    ("incoming call: ringing + number + known", any(c["state"] == "ringing" and c["number"] == "+421900111222" and c["known"] and c["direction"] == "in" for c in calls_json)),
    ("in_any off: stranger not reported, answer refused", not any(c["number"] == "+421666555444" for c in calls_json) and any((not r["ok"]) and "mqtt_in_any" in r.get("error", "") for r in js("modem/call/result")) and ata_before == 1),
    ("set/answer -> ATA -> active", "ATA" in log and any(c["state"] == "active" and c.get("reason") == "answered" for c in calls_json)),
    ("NO CARRIER -> idle", any(c["state"] == "idle" and c.get("reason") == "ended" for c in calls_json)),
    ("hidden number ring -> ringing, no number, then missed", any(c["state"] == "ringing" and c["number"] == "" for c in calls_json) and any(c.get("reason") == "missed" for c in calls_json)),
    ("auto answer: listed number without it is not answered", ata_plain == ata_before),
    ("auto answer: not before its 2 s, then ATA + 'auto answered'", ata_early == ata_before and ata_auto == ata_before + 1 and any(c["state"] == "active" and c.get("reason") == "auto answered" for c in calls_json)),
    ("auto answer off again -> not answered", ata_off == ata_auto),
    ("incoming SMS event (two lines, from, unknown)", any(r["from"] == "+421777000111" and r["text"] == 'Hello "Robo"\nsecond line' and not r["known"] and r["event_type"] == "received" for r in js("modem/sms"))),
    ("status JSON (operator, dBm)", any(r.get("operator") == "Orange SK" and r.get("signal_dbm") == -73 and r.get("registered") for r in js("modem"))),
    ("HA discovery: signal sensor + buttons", f"modem_signal/config" in mq and "modem_hangup/config" in mq and "/set/answer" in mq),
]
bad = 0
for n, ok in checks:
    print(("OK   " if ok else "FAIL ") + n); bad += not ok
print("sms:", sms_out); print("calls:", calls); print("log:", [l for l in log if l not in ("AT+CSQ", "AT+CREG?", "AT+COPS?")][-25:])
if bad: print(mq[-3000:]); print(console.decode(errors="replace")[-1500:])
sys.exit(1 if bad else 0)
