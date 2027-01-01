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
sys.exit(0 if ok else 1)
