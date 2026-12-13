#!/usr/bin/env python3
"""Perfboard v3 with the real INMP441 pinout (two rows of 3 pins). usage: gen_perf3.py A|B -> perfboard3<A|B>.svg
A: top row SD VDD GND, bottom row SCK WS L/R (left->right).  B: the module turned by 180 deg: top L/R WS SCK, bottom GND VDD SD."""
import random, math, sys
V = sys.argv[1] if len(sys.argv) > 1 else "A"
P = 30; X0, Y0 = 190, 70
COLS = "ABCDEFGHIJ"
def px(c): return X0 + c * P
def py(r): return Y0 + (r - 1) * P
def pinpos(n): k = (n + 1) // 2; return (0 if n % 2 == 0 else 1, 25 - k)
if V == "A": MIC = {"SD":(5,4), "VDD":(6,4), "GND":(7,4), "SCK":(5,7), "WS":(6,7), "L/R":(7,7)}
else:        MIC = {"L/R":(5,4), "WS":(6,4), "SCK":(7,4), "GND":(5,7), "VDD":(6,7), "SD":(7,7)}
AMP = {"LRC":3, "BCLK":4, "DIN":5, "GAIN":6, "SD":7, "GND":8, "Vin":9}
LOW = {"LED1":4, "LED2":5, "BTN":7}
def T(kind, nm):
    if kind == "m": return MIC[nm]
    if kind == "a": return (AMP[nm], 13)
    return (LOW[nm], 22)
W = [
 ("BCLK  GPIO18 (pin 12)", "#1e66ff", 12, [("m","SCK"),("a","BCLK")]),
 ("LRCLK GPIO19 (pin 35)", "#2ecc40", 35, [("m","WS"),("a","LRC")]),
 ("mic data GPIO20 (pin 38)", "#e6c200", 38, [("m","SD")]),
 ("amp data GPIO21 (pin 40)", "#9c27b0", 40, [("a","DIN")]),
 ("3V3 (pin 17)", "#e53935", 17, [("m","VDD")]),
 ("5V (pin 2)", "#fb8c00", 2, [("a","Vin")]),
 ("big button GPIO22 (pin 15)", "#795548", 15, [("l","BTN")]),
 ("LED1 GPIO27 (pin 13)", "#00bcd4", 13, [("l","LED1")]),
 ("LED2 GPIO4 (pin 7)", "#ff69b4", 7, [("l","LED2")]),
]
POOLS = {"t":[0.45+0.2*i for i in range(8)], "m":[8.95+0.2*i for i in range(19)], "l":[21.25+0.2*i for i in range(3)]}
LANES = [1.12 + 0.13 * i for i in range(len(W))]
def pool_of(kind, y): return "t" if y < 5 else ("l" if kind == "l" else "m")
def groups(i):
    g = {}
    for k, nm in W[i][3]:
        x, y = T(k, nm); g.setdefault(pool_of(k, y), []).append((x, y))
    return g
GR = [groups(i) for i in range(len(W))]
GX1 = 9.55
if V == "A":
    GND = [[((7,4),(GX1,4))], [((7,7),(GX1,7))], [((GX1,4),(GX1,26))]]
else:
    GND = [[((5,4),(5,7))], [((5,7),(5,8.3)),((5,8.3),(GX1,8.3))], [((GX1,8.3),(GX1,26))]]
GND += [[((AMP["GND"],13.45),(GX1,13.45)),((AMP["GND"],13),(AMP["GND"],13.45))]]
GNDS = [s for g in GND for s in g]
def segs(order, ys):
    out = []
    for i, (nm, col, pin, tg) in enumerate(W):
        sx, sy = pinpos(pin); lx = LANES[order[i]]; s = [((sx, sy), (lx, sy))]
        yl = [sy]
        for pk, tl in GR[i].items():
            yc = ys[(i, pk)]; yl.append(yc)
            xs = [lx] + [t[0] for t in tl]; s.append(((min(xs), yc), (max(xs), yc)))
            for x, y in tl: s.append(((x, yc), (x, y)))
        s.append(((lx, min(yl)), (lx, max(yl))))
        out.append(s)
    return out
def inter(a, b):
    A,B = a; C,D = b
    def ccw(p,q,r): return (q[0]-p[0])*(r[1]-p[1]) - (q[1]-p[1])*(r[0]-p[0])
    d1,d2,d3,d4 = ccw(C,D,A),ccw(C,D,B),ccw(A,B,C),ccw(A,B,D)
    return int(((d1>1e-9 and d2<-1e-9) or (d1<-1e-9 and d2>1e-9)) and ((d3>1e-9 and d4<-1e-9) or (d3<-1e-9 and d4>1e-9)))
def cost(order, ys):
    S = segs(order, ys) + [GNDS]; c = 0
    for i in range(len(S)):
        for j in range(i+1, len(S)):
            for a in S[i]:
                for b in S[j]: c += inter(a, b)
    return c
def rnd_ys():
    ys = {}; used = {k: set() for k in POOLS}
    for i in range(len(W)):
        for pk in GR[i]:
            v = random.choice([q for q in POOLS[pk] if q not in used[pk]]); used[pk].add(v); ys[(i, pk)] = v
    return ys
random.seed(3); best = None
for rs in range(30):
    order = list(range(len(W))); random.shuffle(order); ys = rnd_ys(); c = cost(order, ys); Tm = 3.0
    for it in range(3000):
        o2 = order[:]; y2 = dict(ys)
        if random.random() < .4:
            i, j = random.sample(range(len(W)), 2); o2[i], o2[j] = o2[j], o2[i]
        else:
            key = random.choice(list(y2)); pk = key[1]
            free = [q for q in POOLS[pk] if q not in [v for k, v in y2.items() if k[1] == pk]]
            if free: y2[key] = random.choice(free)
        c2 = cost(o2, y2)
        if c2 <= c or random.random() < math.exp((c - c2) / Tm): order, ys, c = o2, y2, c2
        Tm = max(.05, Tm * .998)
        if best is None or c < best[0]: best = (c, order[:], dict(ys))
    if best[0] == 0: break
print("variant", V, "crossings:", best[0])
_, order, ys = best; S = segs(order, ys)
o = []; a = o.append
Wd, Ht = X0 + 10*P + 520, Y0 + 27*P + 50
a(f'<svg xmlns="http://www.w3.org/2000/svg" width="{Wd}" height="{Ht}" font-family="Arial,sans-serif"><rect width="{Wd}" height="{Ht}" fill="#fff"/>')
a(f'<rect x="{px(0)-34}" y="{py(1)-42}" width="{9*P+68}" height="{25*P+84}" rx="6" fill="#1c7a55" stroke="#0b3d2b" stroke-width="2"/>')
for r in range(1, 27):
    for c in range(10): a(f'<circle cx="{px(c)}" cy="{py(r)}" r="5" fill="#dfe6e9" stroke="#555" stroke-width=".6"/>')
for c in range(10): a(f'<text x="{px(c)}" y="{py(1)-50}" font-size="12" text-anchor="middle">{COLS[c]}</text>')
for r in range(1, 27): a(f'<text x="{px(0)-150}" y="{py(r)+4}" font-size="10" text-anchor="end">{r}</text>')
a(f'<rect x="{px(0)-14}" y="{py(5)-14}" width="{P+28}" height="{19*P+28}" rx="3" fill="none" stroke="#fff" stroke-width="2" stroke-dasharray="5 3"/>')
used = {12:"GPIO18",35:"GPIO19",38:"GPIO20",40:"GPIO21",17:"3V3",2:"5V",15:"GPIO22",13:"GPIO27",7:"GPIO4",6:"GND"}
for n in range(1, 41):
    c, r = pinpos(n); a(f'<circle cx="{px(c)}" cy="{py(r)}" r="7.5" fill="{"#ffd54f" if n in used else "#9aa"}" stroke="#fff"/><text x="{px(c)}" y="{py(r)+3}" font-size="7" text-anchor="middle">{n}</text>')
for n, t in used.items():
    c, r = pinpos(n)
    if c == 0: a(f'<text x="{px(0)-40}" y="{py(r)+4}" font-size="10" text-anchor="end">{t}</text>')
mx, my = px(6), py(5.5)
a(f'<circle cx="{mx}" cy="{my}" r="{3.1*P}" fill="#c9a24a" stroke="#6b4f00" stroke-width="2" opacity=".55"/><text x="{mx}" y="{my+4}" font-size="12" text-anchor="middle">INMP441</text>')
for nm, (c, r) in MIC.items():
    a(f'<rect x="{px(c)-6}" y="{py(r)-6}" width="12" height="12" fill="#e6c200" stroke="#000"/><text x="{px(c)}" y="{py(r)+(-10 if r==4 else 20)}" font-size="9" text-anchor="middle" fill="#000" font-weight="bold">{nm}</text>')
a(f'<rect x="{px(3)-14}" y="{py(13)-12}" width="{6*P+28}" height="{8*P+16}" fill="#1565c0" stroke="#fff" opacity=".9"/><text x="{px(6)}" y="{py(17)}" font-size="12" text-anchor="middle" fill="#fff">MAX98357A</text><text x="{px(6)}" y="{py(17)+15}" font-size="9" text-anchor="middle" fill="#fff">speaker -> its screw terminal</text>')
for nm, c in AMP.items():
    a(f'<rect x="{px(c)-6}" y="{py(13)-6}" width="12" height="12" fill="#ffd54f" stroke="#000"/><text x="{px(c)}" y="{py(13)+19}" font-size="8" text-anchor="middle" fill="#fff">{nm}</text>')
for nm, c in (("LED1",4),("LED2",5)):
    a(f'<rect x="{px(c)-9}" y="{py(22)-9}" width="18" height="{P+18}" rx="4" fill="#e0c9a6" stroke="#000"/><text x="{px(c)}" y="{py(22)+20}" font-size="8" text-anchor="middle">330</text>')
    a(f'<circle cx="{px(c)}" cy="{py(24.5)}" r="11" fill="{"#ef9a9a" if c==4 else "#a5d6a7"}" stroke="#000"/><text x="{px(c)}" y="{py(24.5)+3}" font-size="7" text-anchor="middle">{nm}</text>')
a(f'<rect x="{px(7)-12}" y="{py(22)-12}" width="24" height="{3*P+24}" rx="4" fill="#bcaaa4" stroke="#000"/><text x="{px(7)}" y="{py(23.5)}" font-size="8" text-anchor="middle">BIG</text><text x="{px(7)}" y="{py(23.5)+10}" font-size="8" text-anchor="middle">BTN</text>')
gx0 = -0.55
g = [pinpos(6), (gx0, 22), (gx0, 26), (GX1, 26)]
a('<polyline points="' + " ".join(f"{px(x)},{py(y)}" for x, y in g) + '" fill="none" stroke="#111" stroke-width="3.2" stroke-linejoin="round"/>')
for (p, q) in GNDS: a(f'<line x1="{px(p[0])}" y1="{py(p[1])}" x2="{px(q[0])}" y2="{py(q[1])}" stroke="#111" stroke-width="3" stroke-linecap="round"/>')
for c in (4, 5, 7): a(f'<line x1="{px(c)}" y1="{py(25)}" x2="{px(c)}" y2="{py(26)}" stroke="#111" stroke-width="2.4"/>')
for (nm, col, pin, tg), s in zip(W, S):
    for (p, q) in s: a(f'<line x1="{px(p[0])}" y1="{py(p[1])}" x2="{px(q[0])}" y2="{py(q[1])}" stroke="{col}" stroke-width="2.4" stroke-linecap="round"/>')
lx = X0 + 10*P + 70
a(f'<text x="{lx}" y="{Y0-30}" font-size="15" font-weight="bold">Doorbell perfboard v3, variant {V} ({best[0]} crossings)</text>')
leg = [(c, n) for n, c, _, _ in W] + [("#111", "GND: pin 6 -> left edge -> bottom row -> right edge -> mic + amp GND, L/R")]
for i, (c, t) in enumerate(leg):
    y = Y0 + i*24; a(f'<line x1="{lx}" y1="{y}" x2="{lx+34}" y2="{y}" stroke="{c}" stroke-width="4"/><text x="{lx+42}" y="{y+4}" font-size="12">{t}</text>')
top = "SD VDD GND" if V == "A" else "L/R WS SCK"; bot = "SCK WS L/R" if V == "A" else "GND VDD SD"
notes = [f"Mic as seen here (chip side up): top row {top}, bottom row {bot} (left to right).",
 "If your mic is the other way round, use the other variant (A <-> B).",
 "Big arcade button sits in the lid; 2 wires go to the pads BIG BTN.",
 "All signal wires: thin insulated wire on top, in lanes between column B and D.",
 "GND wire runs along the edges. Amp: 470 uF across Vin and GND. Mic 3V3 only."]
for i, t in enumerate(notes): a(f'<text x="{lx}" y="{Y0+260+i*18}" font-size="11" fill="#333">{t}</text>')
a('</svg>'); open(f"perfboard3{V}.svg", "w").write("\n".join(o))
