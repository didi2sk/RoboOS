#!/usr/bin/env python3
"""Perfboard (3x7 cm, 10 x 26 holes, 2.54 mm) layout for the Pi Zero 2 W doorbell: writes perfboard.svg"""
P = 26                      # pitch in px
X0, Y0 = 210, 60             # hole A1
COLS = "ABCDEFGHIJ"
def hx(c): return X0 + (COLS.index(c) if isinstance(c, str) else c) * P
def hy(r): return Y0 + (r - 1) * P
W, H = X0 + 10 * P + 560, Y0 + 27 * P + 40
o = []
a = o.append
a(f'<svg xmlns="http://www.w3.org/2000/svg" width="{W}" height="{H}" font-family="Arial,sans-serif">')
a(f'<rect width="{W}" height="{H}" fill="#fff"/>')
# board
a(f'<rect x="{X0-30}" y="{Y0-40}" width="{9*P+60}" height="{25*P+80}" rx="6" fill="#1c7a55" stroke="#0b3d2b" stroke-width="2"/>')
for c in range(10):                       # end strips
    for r in (0, 27):
        a(f'<rect x="{hx(c)-9}" y="{hy(r) if r==0 else hy(26)+P-9}" width="18" height="16" rx="7" fill="#cfd8dc" opacity=".7"/>' if False else '')
for r in range(1, 27):
    for c in range(10):
        a(f'<circle cx="{hx(c)}" cy="{hy(r)}" r="5" fill="#dfe6e9" stroke="#555" stroke-width=".6"/>')
for c in range(10):
    a(f'<text x="{hx(c)}" y="{Y0-46}" font-size="12" text-anchor="middle">{COLS[c]}</text>')
for r in range(1, 27):
    a(f'<text x="{X0-150}" y="{hy(r)+4}" font-size="10" text-anchor="end" fill="#333">{r}</text>')
a(f'<text x="{X0-150}" y="{Y0-46}" font-size="11" text-anchor="end">row</text>')
a(f'<text x="{hx(4.5)}" y="{Y0-62}" font-size="11" text-anchor="middle" fill="#333">top = camera-connector end of the Zero</text>')
a(f'<text x="{hx(4.5)}" y="{hy(26)+58}" font-size="11" text-anchor="middle" fill="#333">bottom = SD-card end of the Zero</text>')

COL = dict(v33="#e53935", v5="#fb8c00", gnd="#111", bclk="#1e66ff", lr="#2ecc40", mic="#e6c200", dout="#9c27b0",
           led="#00bcd4", btn="#795548", rad="#ff69b4")
use = {  # pin to (label, colour)
 1:("3V3","v33"), 17:("3V3","v33"), 2:("5V","v5"), 4:("5V","v5"), 6:("GND","gnd"), 9:("GND","gnd"), 12:("GPIO18 BCLK","bclk"),
 14:("GND","gnd"), 16:("GPIO23 LED1","led"), 18:("GPIO24 LED2","led"), 20:("GND","gnd"), 29:("GPIO5 BTN2","btn"),
 30:("GND","gnd"), 31:("GPIO6 BTN1","btn"), 34:("GND","gnd"), 35:("GPIO19 LRCLK","lr"), 37:("GPIO26 radar","rad"),
 38:("GPIO20 mic","mic"), 39:("GND","gnd"), 40:("GPIO21 amp","dout")}
# socket: pair k to row 25-k ; even pin = col A, odd = col B
a(f'<rect x="{hx(0)-13}" y="{hy(5)-13}" width="{P+26}" height="{19*P+26}" rx="3" fill="none" stroke="#fff" stroke-width="2" stroke-dasharray="5 3"/>')
def pinpos(n):
    k = (n + 1) // 2
    return ("A" if n % 2 == 0 else "B", 25 - k)
for n in range(1, 41):
    c, r = pinpos(n)
    lab, key = use.get(n, (None, None))
    fill = COL[key] if key else "#9aa"
    a(f'<circle cx="{hx(c)}" cy="{hy(r)}" r="7" fill="{fill}" stroke="#fff" stroke-width="1"/>')
    if key:
        a(f'<text x="{hx("J")+22}" y="{hy(r)+4}" font-size="0"></text>')
# labels of used pins at the left side (outer) / inline
for n,(lab,key) in use.items():
    c, r = pinpos(n)
    if c == "A":
        a(f'<text x="{X0-36}" y="{hy(r)+4}" font-size="9" text-anchor="end" fill="#222">{n} {lab}</text>')
    else:
        a(f'<text x="{hx(1)+11}" y="{hy(r)-6}" font-size="8.5" fill="#fff">{n} {lab}</text>')
# GND rail column C rows 5..25
a(f'<line x1="{hx("C")}" y1="{hy(5)}" x2="{hx("C")}" y2="{hy(25)}" stroke="#111" stroke-width="5" stroke-linecap="round"/>')
for r in (5, 20): a(f'<line x1="{hx("B")}" y1="{hy(r)}" x2="{hx("C")}" y2="{hy(r)}" stroke="#111" stroke-width="5"/>')
a(f'<text x="{hx("C")+7}" y="{hy(25)+14}" font-size="10" fill="#fff">GND rail</text>')
# mic (approx. from the photo)
mx, my = (hx("D")+hx("J"))/2, (hy(3)+hy(9))/2
a(f'<circle cx="{mx}" cy="{my}" r="{3.3*P}" fill="#c9a24a" stroke="#6b4f00" stroke-width="2" opacity=".85"/>')
a(f'<text x="{mx}" y="{my+4}" font-size="13" text-anchor="middle" fill="#222">INMP441 (already soldered)</text>')
micpins = ["SCK","WS","SD","L/R","VDD","GND"]
mcols = "EFGHIJ"
for i, nme in enumerate(micpins):
    a(f'<rect x="{hx(mcols[i])-6}" y="{hy(10)-6}" width="12" height="12" fill="#e6c200" stroke="#000"/>')
    a(f'<text x="{hx(mcols[i])}" y="{hy(10)+19}" font-size="8" text-anchor="middle" fill="#fff">{nme}</text>')
# amp
a(f'<rect x="{hx("D")-12}" y="{hy(13)-10}" width="{6*P+24}" height="{8*P+14}" fill="#1565c0" stroke="#fff" opacity=".9"/>')
a(f'<text x="{hx(6.5)}" y="{hy(17)}" font-size="12" text-anchor="middle" fill="#fff">MAX98357A module</text>')
a(f'<text x="{hx(6.5)}" y="{hy(17)+15}" font-size="9" text-anchor="middle" fill="#fff">speaker on its own screw terminal</text>')
amppins = ["LRC","BCLK","DIN","GAIN","SD","GND","Vin"]
for i, nme in enumerate(amppins):
    cc = hx(3+i)
    a(f'<rect x="{cc-6}" y="{hy(13)-6}" width="12" height="12" fill="#ffd54f" stroke="#000"/>')
    a(f'<text x="{cc}" y="{hy(13)+19}" font-size="8" text-anchor="middle" fill="#fff">{nme}</text>')
a(f'<text x="{hx(6.5)}" y="{hy(12)-2}" font-size="9" text-anchor="middle" fill="#111">470 uF across Vin / GND (row 12)</text>')
# lower area parts
def box(cx, cy, w, h, t, f):
    a(f'<rect x="{cx-w/2}" y="{cy-h/2}" width="{w}" height="{h}" rx="3" fill="{f}" stroke="#000" stroke-width="1"/>')
    a(f'<text x="{cx}" y="{cy+3.5}" font-size="9" text-anchor="middle" fill="#000">{t}</text>')
box(hx("E"), hy(23), 40, 22, "R1 330", "#e0c9a6"); box(hx("G"), hy(23), 40, 22, "LED1", "#ef9a9a")
box(hx("E"), hy(25), 40, 22, "R2 330", "#e0c9a6"); box(hx("G"), hy(25), 40, 22, "LED2", "#a5d6a7")
box(hx("I"), hy(22), 34, 20, "BTN1", "#bcaaa4"); box(hx("I"), hy(24), 34, 20, "BTN2", "#bcaaa4")
box(hx("J"), hy(26), 22, 18, "RAD", "#f8bbd0")
def wire(x1, y1, x2, y2, key, w=2.6):
    a(f'<line x1="{x1}" y1="{y1}" x2="{x2}" y2="{y2}" stroke="{COL[key]}" stroke-width="{w}" stroke-linecap="round" opacity=".95"/>')
mp = {n: (hx(mcols[i]), hy(10)) for i, n in enumerate(micpins)}
ap = {n: (hx(3+i), hy(13)) for i, n in enumerate(amppins)}
def hp(n): c, r = pinpos(n); return hx(c), hy(r)
# signals
wire(*hp(17), *mp["VDD"], "v33")
wire(*hp(2), *ap["Vin"], "v5", 3.2)
wire(*hp(12), *mp["SCK"], "bclk"); wire(*hp(12), *ap["BCLK"], "bclk")
wire(*hp(35), *mp["WS"], "lr"); wire(*hp(35), *ap["LRC"], "lr")
wire(*hp(38), *mp["SD"], "mic")
wire(*hp(40), *ap["DIN"], "dout")
for n in ("L/R", "GND"): wire(*mp[n], hx("C"), mp[n][1] + 0, "gnd", 1.6)
wire(*ap["GND"], hx("C"), ap["GND"][1] - 14, "gnd", 1.6)
wire(*hp(16), hx("E")-20, hy(23), "led"); wire(*hp(18), hx("E")-20, hy(25), "led")
wire(*hp(31), hx("I")-17, hy(22), "btn"); wire(*hp(29), hx("I")-17, hy(24), "btn")
wire(*hp(37), hx("J")-11, hy(26), "rad")
# legend
lx = hx("J") + 60
a(f'<text x="{lx}" y="{Y0-20}" font-size="15" font-weight="bold">RoboOS doorbell - Pi Zero 2 W perfboard</text>')
rows = [("v33","3V3 to mic VDD (pin 17, B16)"),("v5","5V to amp Vin, cap +, radar + (pin 2, A24)"),("gnd","GND rail = bare wire in column C"),
        ("bclk","GPIO18 BCLK (pin 12) to mic SCK + amp BCLK"),("lr","GPIO19 LRCLK (pin 35) to mic WS + amp LRC"),
        ("mic","GPIO20 (pin 38) from mic SD (data out)"),("dout","GPIO21 (pin 40) to amp DIN"),
        ("led","GPIO23 / GPIO24 -&gt; 330 ohm -&gt; LED -&gt; GND"),("btn","GPIO6 BTN1 / GPIO5 BTN2 to button to GND"),
        ("rad","GPIO26 (pin 37) from radar OUT (optional)")]
for i, (k, t) in enumerate(rows):
    y = Y0 + i * 24
    a(f'<line x1="{lx}" y1="{y}" x2="{lx+34}" y2="{y}" stroke="{COL[k]}" stroke-width="4"/>')
    a(f'<text x="{lx+42}" y="{y+4}" font-size="12">{t}</text>')
notes = ["Socket: 2x20 FEMALE on the UNDER side, soldered from the top (dashed box, cols A-B, rows 5-24).",
         "Outer column A = even pins (2,4..40), inner column B = odd pins; pin 1 at the bottom.",
         "Wires: thin insulated wire on top; GND rail bare tinned wire, soldered only at its pads.",
         "Mic module pin order differs between makers - wire by the printed NAME, not by hole.",
         "Mic and radar on 3V3 only for the mic (never 5 V). Amp Vin = 5 V.",
         "Mic position is estimated from the photo - move the labels, not the wires."]
for i, t in enumerate(notes):
    a(f'<text x="{lx}" y="{Y0 + 270 + i*18}" font-size="11" fill="#333">{t}</text>')
a('</svg>')
open("perfboard.svg", "w").write("\n".join(x for x in o if x))
