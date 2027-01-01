#!/usr/bin/env python3
"""QEMU test of the Ambilight (src/ambient.c): the board sends WLED DNRGB packets to 10.0.2.2:21324
(= this script's UDP socket on the host), the camera picture is `cam test on` (made-up colour bars).
usage: tools/qemu_ambient_test.py [kernel8.img] [sd.img]
Checks: packet format (4, timeout, first LED hi/lo, RGB), > 489 LEDs split, rate <= fps, colours follow the picture,
silence after `ambient off`, `ambient test` (each side in its own colour, running LED)."""
import os, socket, subprocess, sys, threading, time
kernel = sys.argv[1] if len(sys.argv) > 1 else "kernel8.img"
sd = sys.argv[2] if len(sys.argv) > 2 else "/tmp/blank.img"
if not os.path.exists(sd):
    open(sd, "wb").write(b"\0" * (4 << 20))
pk = []                                  # (time, bytes)
marks = {}
u = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
u.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
u.bind(("127.0.0.1", 21324))
def listen():
    while True:
        d, _ = u.recvfrom(4096)
        t = time.time()
        if d.startswith(b"MARK"): marks[d[4:5].decode()] = t
        else: pk.append((t, d))
threading.Thread(target=listen, daemon=True).start()
def mark(c): return "@sh:python3 -c \"import socket;socket.socket(2,2).sendto(b'MARK%s',('127.0.0.1',21324))\"" % c
cmds = ["cam test on", "ambient set blc 0", "ambient set exposure 16", "ambient set gain 15.9", "ambient ip 10.0.2.2", "ambient on", "~8", mark("A"),
        "ambient leds 300 100 100 0", "~5", mark("B"),
        "ambient off", "~2", mark("C"), "~4", mark("D"),
        "ambient leds 10 5 5 5", "ambient test", "~14", mark("E"), "ambient", "~1"]
here = os.path.dirname(os.path.abspath(__file__))
r = subprocess.run([sys.executable, os.path.join(here, "qemu_net_test.py"), kernel, sd] + cmds, capture_output=True, text=True, timeout=240)
log = r.stdout
ok = True
def check(c, msg):
    global ok
    print(("OK   " if c else "FAIL ") + msg)
    ok = ok and c
def between(a, b): return [(t, d) for t, d in pk if marks.get(a, 0) < t < marks.get(b, 1e18)]
def leds(d): return [tuple(d[4 + i * 3:7 + i * 3]) for i in range((len(d) - 4) // 3)]
if not marks.get("A"):
    print(log[-3000:]); print("FAIL no marks (board did not boot / host command failed)"); sys.exit(1)
first = [d for t, d in pk if t < marks["A"]]
check(len(first) > 20, "packets arrive (%d in the first phase)" % len(first))
hdr = [d for d in first if d[0] == 4 and d[1] == 2]
check(len(hdr) == len(first), "every packet starts 4, 2 (DNRGB, timeout 2 s)")
sizes = set(len(d) for d in first)
check(sizes == {4 + 93 * 3}, "93 LEDs (43+25+25 default) in one packet of %d bytes: %s" % (4 + 93 * 3, sizes))
check(all(d[2] == 0 and d[3] == 0 for d in first), "first LED index 0")
# colours: the fake picture has bars -> not all LEDs equal, not all black, the colours change over time
allc = [set(leds(d)) for d in first]
check(max(len(c) for c in allc) > 10, "LED colours differ along the strip (%d colours)" % max(len(c) for c in allc))
check(any(any(v > 30 for v in px) for c in allc for px in c), "LEDs are lit")
check(len(set(d for d in first)) > 3, "the picture moves (packets differ)")
ts = [t for t, d in pk if marks.get("A", 0) - 5 < t < marks["A"]]
rate = (len(ts) - 1) / (ts[-1] - ts[0]) if len(ts) > 2 else 0
check(0.8 < rate <= 31, "send rate %.1f packets/s (target 30, the QEMU camera is slower)" % rate)
big = between("A", "B")
late = [d for t, d in big if t > marks["A"] + 2.5]
idx = {}
for d in late: idx.setdefault(d[2] * 256 + d[3], []).append(len(d))
check(set(idx) == {0, 489}, "500 LEDs = packets at index 0 and 489 (%s)" % sorted(idx))
check(set(len(d) for d in late if d[2] * 256 + d[3] == 0) == {4 + 489 * 3} and set(len(d) for d in late if d[2] * 256 + d[3] == 489) == {4 + 11 * 3}, "sizes 489 + 11 LEDs")
quiet = between("C", "D")
check(len(quiet) == 0, "silent after 'ambient off' (%d packets in 4 s)" % len(quiet))
test = [d for t, d in pk if t > marks["D"] and t < marks["E"]]
# test: 25 LEDs (10 top, 5 left, 5 right, 5 bottom); start bottom left, cw
sides = []
for d in test:
    l = leds(d)
    if len(l) == 25:
        lit = tuple(i for i, px in enumerate(l) if px != (0, 0, 0))
        sides.append((lit, l))
check(len(sides) > 30, "test packets (%d) of 25 LEDs" % len(sides))
def only(color): return [s for s in sides if s[0] and all(s[1][i] == color for i in s[0])]
for name, col, n in (("top", (255, 0, 0), 10), ("right", (0, 255, 0), 5), ("bottom", (0, 0, 255), 5), ("left", (255, 180, 0), 5)):
    o = only(col)
    check(bool(o) and all(len(s[0]) == n for s in o), "test: %s side = %d LEDs in %s" % (name, n, col))
run = [s for s in sides if len(s[0]) == 1 and s[1][s[0][0]] == (255, 255, 255)]
seen = sorted(set(s[0][0] for s in run))
check(len(seen) >= 20, "running LED passes %d of 25 LEDs" % len(seen))
print(log[log.find("Ambilight:"):][:1800] if "Ambilight:" in log else "(no status in the log)")

# ---- phase 2: MQTT through the board's own broker (Home Assistant discovery, ON / OFF / brightness) ----
def mqtt_client():
    def rl(n):
        out = bytearray([(n & 127) | (128 if n > 127 else 0)])
        if n > 127: out.append(n >> 7)
        return bytes(out)
    cid = b"tester"
    body = b"\x00\x04MQTT\x04\x02\x00\x3c" + len(cid).to_bytes(2, "big") + cid
    for _ in range(60):                       # QEMU accepts the host side at once; the board's broker may not be up yet
        try:
            c = socket.create_connection(("127.0.0.1", 18830), timeout=3)
            c.sendall(b"\x10" + rl(len(body)) + body)
            c.settimeout(3)
            if c.recv(4)[:1] == b"\x20":
                c.sendall(b"\x82" + rl(6) + b"\x00\x01\x00\x01#\x00")
                return c
            c.close()
        except OSError: pass
        time.sleep(1)
    return None
def mq_pub(c, topic, payload):
    t = topic.encode(); body = len(t).to_bytes(2, "big") + t + payload.encode()
    c.sendall(b"\x30" + (bytes([len(body)]) if len(body) < 128 else bytes([(len(body) & 127) | 128, len(body) >> 7])) + body)
msgs = []
def mq_reader(c):
    buf = b""
    c.settimeout(1)
    while True:
        try: d = c.recv(4096)
        except socket.timeout: continue
        except OSError: return
        if not d: return
        buf += d
        while len(buf) >= 2:
            i = 1; n = 0; sh = 0
            while i < len(buf):
                b = buf[i]; n |= (b & 127) << sh; sh += 7; i += 1
                if not b & 128: break
            else: break
            if len(buf) < i + n: break
            pkt = buf[i:i + n]; typ = buf[0] >> 4; buf = buf[i + n:]
            if typ == 3:
                tl = int.from_bytes(pkt[:2], "big"); msgs.append((time.time(), pkt[2:2 + tl].decode(errors="replace"), pkt[2 + tl:].decode(errors="replace")))
def find(pat, since=0):
    return [m for m in msgs if pat in m[1] and m[0] >= since]
pk.clear(); msgs.clear()
cmds2 = ["cam test on", "ambient set blc 0", "ambient set exposure 16", "ambient set gain 15.9", "ambient ip 10.0.2.2", "broker on", "mqtt broker local", "~55"]
proc = subprocess.Popen([sys.executable, os.path.join(here, "qemu_net_test.py"), kernel, sd] + cmds2, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
cl = mqtt_client()
if not cl: check(False, "MQTT: could not connect to the board's broker")
else:
    threading.Thread(target=mq_reader, args=(cl,), daemon=True).start()
    for _ in range(40):
        if find("/ambient/config"): break
        time.sleep(1)
    if os.environ.get("DEBUG"): print("topics:", sorted(set(m[1] for m in msgs))[:40])
    cfg = find("homeassistant/light/") and [m for m in msgs if m[1].startswith("homeassistant/light/") and m[1].endswith("/ambient/config")]
    check(bool(cfg) and '"brightness_command_topic"' in cfg[0][2] and "set/ambient" in cfg[0][2], "MQTT: Home Assistant discovery of the Ambilight light")
    base = cfg[0][2].split('"command_topic":"')[1].split("/set/ambient")[0] if cfg else "roboos/x"
    st = [m for m in msgs if m[1] == base + "/ambient/state"]
    check(bool(st) and st[-1][2] == "OFF", "MQTT: state OFF published (retained)")
    t0 = time.time(); mq_pub(cl, base + "/set/ambient", "ON"); time.sleep(6)
    check(any(m[2] == "ON" for m in find("/ambient/state", t0)), "MQTT: set ON -> state ON")
    check(len([1 for t, d in pk if t > t0 + 2]) > 20, "MQTT: switching on makes the UDP packets flow (%d)" % len([1 for t, d in pk if t > t0 + 2]))
    t1 = time.time(); mq_pub(cl, base + "/set/ambient/brightness", "60"); time.sleep(3)
    check(any(m[2] == "60" for m in find("/ambient/brightness", t1)), "MQTT: brightness 60 -> state 60")
    t2 = time.time(); mq_pub(cl, base + "/set/ambient", "OFF"); time.sleep(4)
    check(any(m[2] == "OFF" for m in find("/ambient/state", t2)), "MQTT: set OFF -> state OFF")
    check(len([1 for t, d in pk if t > t2 + 2.5]) == 0, "MQTT: OFF stops the packets")
proc.terminate()
subprocess.run(["pkill", "-f", "qemu-system-aarch64"])
time.sleep(2)

# ---- phase 3: sharing the camera - a doorbell photo and the microscope pause the Ambilight, then it comes back ----
pk.clear(); marks.clear()
H = {"Authorization": "Bearer tok12345"}
cmds3 = ["cam test on", "ambient set blc 0", "ambient set exposure 16", "ambient set gain 15.9", "ambient ip 10.0.2.2", "http token tok12345", "http on", "doorbell on",
         "ambient on", "~6", mark("F"), "@sh:curl -s -X POST -H 'Authorization: Bearer tok12345' http://127.0.0.1:18080/api/doorbell", "~14", mark("G"),
         "microscope", "~6", mark("H"), "\x03", "~12", mark("I"), "ambient", "~1"]
cmds3 = [c.replace("\\x03", "\x03") for c in cmds3]
r = subprocess.run([sys.executable, os.path.join(here, "qemu_net_test.py"), kernel, sd] + cmds3, capture_output=True, text=True, timeout=240)
log = r.stdout
def gaps(a, b):
    ts = [t for t, d in pk if marks[a] < t < marks[b]]
    return max([y - x for x, y in zip(ts, ts[1:])] or [0]), len(ts)
if not all(k in marks for k in "FGHI"):
    check(False, "sharing test did not run (marks %s)" % sorted(marks))
else:
    g, n = gaps("F", "G")
    check(n > 20 and g > 0.7, "doorbell photo: the Ambilight paused (longest gap %.1f s) and came back (%d packets in the 14 s)" % (g, n))
    check(len([1 for t, d in pk if marks["G"] + 3 < t < marks["H"]]) == 0, "microscope running: no packets")
    check(len([1 for t, d in pk if marks["H"] + 6 < t < marks["I"]]) > 20, "after the microscope the Ambilight is back (%d packets)" % len([1 for t, d in pk if marks["H"] + 6 < t < marks["I"]]))
    check("camera: running" in log, "status after all of it: camera running")
sys.exit(0 if ok else 1)
