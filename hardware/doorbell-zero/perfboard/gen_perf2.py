#!/usr/bin/env python3
"""Perfboard v2: orthogonal wires in lanes, lane / channel order found by random search to minimise crossings -> perfboard2.svg"""
import random, itertools
P = 30; X0, Y0 = 190, 70
COLS = "ABCDEFGHIJ"
def px(c): return X0 + c * P
def py(r): return Y0 + (r - 1) * P
# pins
def pinpos(n): k = (n + 1) // 2; return (0 if n % 2 == 0 else 1, 25 - k)
MIC = {"SCK":4, "WS":5, "SD":6, "L/R":7, "VDD":8, "GND":9}          # row 10, cols E..J (order = assumption)
AMP = {"LRC":3, "BCLK":4, "DIN":5, "GAIN":6, "SD":7, "GND":8, "Vin":9}  # row 13, cols D..J
LOW = {"LED1":4, "LED2":5, "BTN":7}                                   # pads row 22
W = [  # name, colour, source pin, [(kind, x, y)]  kind m=mic(stub up) a=amp(stub down) l=lower(stub down)
 ("BCLK  GPIO18 (pin 12)", "#1e66ff", 12, [("m",MIC["SCK"],10),("a",AMP["BCLK"],13)]),
 ("LRCLK GPIO19 (pin 35)", "#2ecc40", 35, [("m",MIC["WS"],10),("a",AMP["LRC"],13)]),
 ("mic data GPIO20 (pin 38)", "#e6c200", 38, [("m",MIC["SD"],10)]),
 ("amp data GPIO21 (pin 40)", "#9c27b0", 40, [("a",AMP["DIN"],13)]),
 ("3V3 (pin 17)", "#e53935", 17, [("m",MIC["VDD"],10)]),
 ("5V (pin 2)", "#fb8c00", 2, [("a",AMP["Vin"],13)]),
 ("big button GPIO22 (pin 15)", "#795548", 15, [("l",LOW["BTN"],22)]),
 ("LED1 GPIO27 (pin 13)", "#00bcd4", 13, [("l",LOW["LED1"],22)]),
 ("LED2 GPIO4 (pin 7)", "#ff69b4", 7, [("l",LOW["LED2"],22)]),
]
UP = [10.45 + 0.19 * i for i in range(12)]; LO = [21.25 + 0.2 * i for i in range(3)]
LANES = [1.15 + 0.115 * i for i in range(len(W))]
def segs(order, ys):
    out = []
    for i, (nm, col, pin, tg) in enumerate(W):
        sx, sy = pinpos(pin); lx = LANES[order[i]]; yc = ys[i]
        s = [((sx, sy), (lx, sy)), ((lx, sy), (lx, yc))]
        xs = [lx] + [t[1] for t in tg]
        s.append(((min(xs), yc), (max(xs), yc)))
        for k, x, y in tg: s.append(((x, yc), (x, y)))
        out.append(s)
    return out
def inter(a, b):
    (x1,y1),(x2,y2) = a; (x3,y3),(x4,y4) = b
    def ccw(p,q,r): return (q[0]-p[0])*(r[1]-p[1]) - (q[1]-p[1])*(r[0]-p[0])
    A,B,C,D = (x1,y1),(x2,y2),(x3,y3),(x4,y4)
    d1,d2,d3,d4 = ccw(C,D,A),ccw(C,D,B),ccw(A,B,C),ccw(A,B,D)
    if ((d1>1e-9 and d2<-1e-9) or (d1<-1e-9 and d2>1e-9)) and ((d3>1e-9 and d4<-1e-9) or (d3<-1e-9 and d4>1e-9)): return 1
    return 0
def cost(order, ys):
    S = segs(order, ys); c = 0
    for i in range(len(S)):
        for j in range(i+1, len(S)):
            for a in S[i]:
                for b in S[j]: c += inter(a, b)
    return c
random.seed(7); best = None
import math
for rs in range(40):
    order = list(range(len(W))); random.shuffle(order)
    ys = random.sample(UP, 6) + random.sample(LO, 3)
    c = cost(order, ys); T = 3.0
    for it in range(4000):
        o2 = order[:]; y2 = ys[:]
        m = random.random()
        if m < .4:
            i, j = random.sample(range(len(W)), 2); o2[i], o2[j] = o2[j], o2[i]
        else:
            i = random.randrange(len(W)); pool = UP if i < 6 else LO
            free = [v for v in pool if v not in (y2[:6] if i < 6 else y2[6:])]
            if free: y2[i] = random.choice(free)
        c2 = cost(o2, y2)
        if c2 <= c or random.random() < math.exp((c - c2) / T): order, ys, c = o2, y2, c2
        T = max(.05, T * .999)
        if best is None or c < best[0]: best = (c, order[:], ys[:])
    if best[0] == 0: break
print("crossings:", best[0])
_, order, ys = best
S = segs(order, ys)
o = []; a = o.append
Wd, Ht = X0 + 10*P + 520, Y0 + 27*P + 50
a(f'<svg xmlns="http://www.w3.org/2000/svg" width="{Wd}" height="{Ht}" font-family="Arial,sans-serif"><rect width="{Wd}" height="{Ht}" fill="#fff"/>')
a(f'<rect x="{px(0)-34}" y="{py(1)-42}" width="{9*P+68}" height="{25*P+84}" rx="6" fill="#1c7a55" stroke="#0b3d2b" stroke-width="2"/>')
for r in range(1, 27):
    for c in range(10): a(f'<circle cx="{px(c)}" cy="{py(r)}" r="5" fill="#dfe6e9" stroke="#555" stroke-width=".6"/>')
for c in range(10): a(f'<text x="{px(c)}" y="{py(1)-50}" font-size="12" text-anchor="middle">{COLS[c]}</text>')
for r in range(1, 27): a(f'<text x="{px(0)-150}" y="{py(r)+4}" font-size="10" text-anchor="end">{r}</text>')
# socket
a(f'<rect x="{px(0)-14}" y="{py(5)-14}" width="{P+28}" height="{19*P+28}" rx="3" fill="none" stroke="#fff" stroke-width="2" stroke-dasharray="5 3"/>')
used = {12:"GPIO18",35:"GPIO19",38:"GPIO20",40:"GPIO21",17:"3V3",2:"5V",15:"GPIO22",13:"GPIO27",7:"GPIO4",6:"GND"}
for n in range(1, 41):
    c, r = pinpos(n); f = "#9aa"
    if n in used: f = "#ffd54f"
    a(f'<circle cx="{px(c)}" cy="{py(r)}" r="7.5" fill="{f}" stroke="#fff"/>')
    a(f'<text x="{px(c)}" y="{py(r)+3}" font-size="7" text-anchor="middle" fill="#000">{n}</text>')
for n, t in used.items():
    c, r = pinpos(n)
    if c == 0: a(f'<text x="{px(0)-40}" y="{py(r)+4}" font-size="10" text-anchor="end">{t}</text>')
# mic
mx = (px(3)+px(9))/2; my = (py(3)+py(9))/2
a(f'<circle cx="{mx}" cy="{my}" r="{3.3*P}" fill="#c9a24a" stroke="#6b4f00" stroke-width="2" opacity=".85"/><text x="{mx}" y="{my}" font-size="13" text-anchor="middle">INMP441 (soldered)</text>')
for nm, c in MIC.items():
    a(f'<rect x="{px(c)-6}" y="{py(10)-6}" width="12" height="12" fill="#e6c200" stroke="#000"/><text x="{px(c)}" y="{py(10)-10}" font-size="8" text-anchor="middle" fill="#000">{nm}</text>')
# amp
a(f'<rect x="{px(3)-14}" y="{py(13)-12}" width="{6*P+28}" height="{8*P+16}" fill="#1565c0" stroke="#fff" opacity=".9"/><text x="{px(6)}" y="{py(17)}" font-size="12" text-anchor="middle" fill="#fff">MAX98357A</text><text x="{px(6)}" y="{py(17)+15}" font-size="9" text-anchor="middle" fill="#fff">speaker -> its screw terminal</text>')
for nm, c in AMP.items():
    a(f'<rect x="{px(c)-6}" y="{py(13)-6}" width="12" height="12" fill="#ffd54f" stroke="#000"/><text x="{px(c)}" y="{py(13)+19}" font-size="8" text-anchor="middle" fill="#fff">{nm}</text>')
# lower parts
for nm, c in (("LED1",4),("LED2",5)):
    a(f'<rect x="{px(c)-9}" y="{py(22)-9}" width="18" height="{P+18}" rx="4" fill="#e0c9a6" stroke="#000"/><text x="{px(c)}" y="{py(22)+20}" font-size="8" text-anchor="middle">330</text>')
    a(f'<circle cx="{px(c)}" cy="{py(24.5)}" r="11" fill="{"#ef9a9a" if c==4 else "#a5d6a7"}" stroke="#000"/><text x="{px(c)}" y="{py(24.5)+3}" font-size="7" text-anchor="middle">{nm}</text>')
a(f'<rect x="{px(7)-12}" y="{py(22)-12}" width="24" height="{3*P+24}" rx="4" fill="#bcaaa4" stroke="#000"/><text x="{px(7)}" y="{py(23.5)}" font-size="8" text-anchor="middle">BIG</text><text x="{px(7)}" y="{py(23.5)+10}" font-size="8" text-anchor="middle">BTN</text>')
# GND: pin 6 -> left margin -> row 26 -> right -> margin right -> up to mic GND ; amp GND joins
gx0, gx1 = -0.55, 9.55
g = [(pinpos(6)[0], pinpos(6)[1]), (gx0, 22), (gx0, 26), (gx1, 26), (gx1, 10), (MIC["GND"], 10)]
a('<polyline points="' + " ".join(f"{px(x)},{py(y)}" for x, y in g) + '" fill="none" stroke="#111" stroke-width="3.2" stroke-linejoin="round"/>')
a(f'<polyline points="{px(AMP["GND"])},{py(13)+14} {px(gx1)},{py(13)+14}" fill="none" stroke="#111" stroke-width="2.4"/>')
a(f'<polyline points="{px(MIC["L/R"])},{py(10)+12} {px(MIC["GND"])},{py(10)+12} {px(MIC["GND"])},{py(10)}" fill="none" stroke="#111" stroke-width="2" stroke-dasharray="4 2"/>')
for c in (4, 5): a(f'<line x1="{px(c)}" y1="{py(25)}" x2="{px(c)}" y2="{py(26)}" stroke="#111" stroke-width="2.4"/>')
a(f'<line x1="{px(7)}" y1="{py(25)}" x2="{px(7)}" y2="{py(26)}" stroke="#111" stroke-width="2.4"/>')
# wires
for (nm, col, pin, tg), s in zip(W, S):
    for (p, q) in s: a(f'<line x1="{px(p[0])}" y1="{py(p[1])}" x2="{px(q[0])}" y2="{py(q[1])}" stroke="{col}" stroke-width="2.4" stroke-linecap="round"/>')
lx = X0 + 10*P + 70
a(f'<text x="{lx}" y="{Y0-30}" font-size="15" font-weight="bold">Doorbell perfboard v2 (wires in lanes, {best[0]} crossings)</text>')
leg = [(c, n) for n, c, _, _ in W] + [("#111", "GND: pin 6 -> left edge -> bottom row 26 -> right edge -> mic GND / amp GND")]
for i, (c, t) in enumerate(leg):
    y = Y0 + i*24; a(f'<line x1="{lx}" y1="{y}" x2="{lx+34}" y2="{y}" stroke="{c}" stroke-width="4"/><text x="{lx+42}" y="{y+4}" font-size="12">{t}</text>')
notes = ["Big arcade button sits in the middle of the box lid; only 2 wires (signal + GND) go to the pads 'BIG BTN'.",
 "All signal wires: thin insulated wire laid on top (lane x between column B and D, then a short row, then a stub).",
 "GND wire is also insulated; it runs along the edges so it crosses nothing.",
 "Mic L/R is tied to GND with a short dashed wire (module pin order assumed - check the silk).",
 "Free GPIOs chosen near their destination: set button / LED pins in the doorbell settings (defaults were 6 / 23).",
 "Amp: 470 uF across Vin and GND. Mic 3V3 only."]
for i, t in enumerate(notes): a(f'<text x="{lx}" y="{Y0+260+i*18}" font-size="11" fill="#333">{t}</text>')
a('</svg>'); open("perfboard2.svg", "w").write("\n".join(o))
