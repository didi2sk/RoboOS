#!/usr/bin/env python3
"""Assembly drawing for hand soldering: build/assembly.html (+ build/assembly.pdf via assembly.sh).

Page 1: the board from the top, every part as its courtyard outline with reference + value, pads,
polarity marks (diode cathode K, electrolytic +, LED cathode, IC pin 1, transistor pins).
Page 2: the parts list with check boxes (from parts.csv). Slovak, like suciastky.txt.
Usage: python3 assembly.py   (needs KiCad 7's pcbnew module)
"""
import csv
import html
import math
import os

import pcbnew

HERE = os.path.dirname(os.path.abspath(__file__))
B = pcbnew.LoadBoard(os.path.join(HERE, "iot-shield-tht.kicad_pcb"))
mm = pcbnew.ToMM

COLORS = {  # fill, stroke by reference prefix
    "R": ("#fff3c4", "#b08a00"), "C": ("#d6e9ff", "#2a64b0"), "D": ("#ffd6d6", "#b02a2a"),
    "U": ("#e4e4e4", "#555555"), "Q": ("#ead6ff", "#6a2ab0"), "K": ("#ffe2c2", "#b0602a"),
    "J": ("#d8f5d8", "#2a8a2a"), "F": ("#ffd6f0", "#a02a80"), "SW": ("#f0f0d0", "#707020"),
    "H": ("#ffffff", "#999999"),
}
NAMES = {"R": "odpory", "C": "kondenzátory", "D": "diódy / LED", "U": "IO / optočleny / menič",
         "Q": "tranzistory", "K": "relé", "J": "konektory / svorky", "F": "poistka", "SW": "tlačidlo"}

# pin names shown on the pads (pad number -> text)
PINS = {
    "BC337": {"1": "C", "2": "B", "3": "E"},
    "IRLZ44N": {"1": "G", "2": "D", "3": "S"},
    "R-78B5.0-2.0": {"1": "IN", "2": "G", "3": "5V"},
}


def prefix(ref):
    p = "".join(ch for ch in ref if ch.isalpha())
    return p if p in COLORS else p[:1]


def poly_points(sps):
    out = []
    for i in range(sps.OutlineCount()):
        o = sps.Outline(i)
        out.append([(mm(o.CPoint(k).x), mm(o.CPoint(k).y)) for k in range(o.PointCount())])
    return out


bb = B.GetBoardEdgesBoundingBox()
X0, Y0, W, H = mm(bb.GetX()), mm(bb.GetY()), mm(bb.GetWidth()), mm(bb.GetHeight())
PADM = 3.0
svg = []
svg.append(f'<svg xmlns="http://www.w3.org/2000/svg" viewBox="{X0-PADM} {Y0-PADM} {W+2*PADM} {H+2*PADM}" '
           f'style="display:block;margin:0 auto;width:auto;height:150mm;max-width:100%;font-family:DejaVu Sans,Arial,sans-serif">')

# board outline + mounting holes
for d in B.GetDrawings():
    if d.GetLayer() != pcbnew.Edge_Cuts or not isinstance(d, pcbnew.PCB_SHAPE):
        continue
    t = d.GetShape()
    if t == pcbnew.SHAPE_T_SEGMENT:
        s, e = d.GetStart(), d.GetEnd()
        svg.append(f'<line x1="{mm(s.x)}" y1="{mm(s.y)}" x2="{mm(e.x)}" y2="{mm(e.y)}" stroke="#000" stroke-width="0.3"/>')
    elif t == pcbnew.SHAPE_T_RECT:
        s, e = d.GetStart(), d.GetEnd()
        svg.append(f'<rect x="{mm(min(s.x, e.x))}" y="{mm(min(s.y, e.y))}" width="{abs(mm(e.x - s.x))}" '
                   f'height="{abs(mm(e.y - s.y))}" fill="none" stroke="#000" stroke-width="0.3"/>')
    elif t == pcbnew.SHAPE_T_CIRCLE:
        c = d.GetCenter()
        svg.append(f'<circle cx="{mm(c.x)}" cy="{mm(c.y)}" r="{mm(d.GetRadius())}" fill="none" stroke="#000" stroke-width="0.3"/>')
    elif t == pcbnew.SHAPE_T_ARC:
        pts = [d.GetStart(), d.GetArcMid(), d.GetEnd()]
        svg.append('<polyline points="' + " ".join(f"{mm(p.x)},{mm(p.y)}" for p in pts) +
                   '" fill="none" stroke="#000" stroke-width="0.3"/>')
svg.insert(1, f'<rect x="{X0}" y="{Y0}" width="{W}" height="{H}" fill="#f7fbf7"/>')

# footprints: bottom side first (dashed), then top
fps = sorted(B.GetFootprints(), key=lambda f: (not f.IsFlipped(), f.GetReference()))
labels = []
for f in fps:
    ref, val = f.GetReference(), f.GetValue()
    pre = prefix(ref)
    fill, stroke = COLORS.get(pre, ("#ffffff", "#666666"))
    flipped = f.IsFlipped()
    cy = f.GetCourtyard(pcbnew.B_CrtYd if flipped else pcbnew.F_CrtYd)
    outlines = poly_points(cy) if cy.OutlineCount() else []
    dash = ' stroke-dasharray="1.2,0.8"' if flipped else ""
    if pre == "H":
        for p in f.Pads():
            c = p.GetPosition()
            svg.append(f'<circle cx="{mm(c.x)}" cy="{mm(c.y)}" r="{mm(p.GetDrillSize().x)/2}" fill="#fff" stroke="#999" stroke-width="0.2"/>')
        continue
    for o in outlines:
        svg.append('<polygon points="' + " ".join(f"{x:.2f},{y:.2f}" for x, y in o) +
                   f'" fill="{"none" if flipped else fill}" stroke="{stroke}" stroke-width="0.25"{dash}/>')
    pins = PINS.get(val.split()[0], {})
    for p in f.Pads():
        c = p.GetPosition()
        num = p.GetNumber()
        sz = p.GetSize()
        r = max(0.45, min(mm(sz.x), mm(sz.y)) / 2 * 0.8)
        if flipped:
            continue
        sq = num == "1" and pre in ("U", "J", "K")
        if sq:
            svg.append(f'<rect x="{mm(c.x)-r}" y="{mm(c.y)-r}" width="{2*r}" height="{2*r}" fill="#c8a040" stroke="#000" stroke-width="0.12"/>')
        else:
            svg.append(f'<circle cx="{mm(c.x)}" cy="{mm(c.y)}" r="{r}" fill="#d8b050" stroke="#7a5a10" stroke-width="0.1"/>')
        mark = None
        if pre == "D" and num == "1":
            mark = ("K", "#b00000")                       # diode / LED cathode (stripe / short leg)
        elif pre == "C" and val.lower().find("u") >= 0 and num == "1" and "100n" not in val:
            mark = ("+", "#0040c0")                       # electrolytic plus
        elif num in pins:
            svg.append(f'<text x="{mm(c.x)}" y="{mm(c.y)-r-0.35}" font-size="1.25" font-weight="bold" '
                       f'text-anchor="middle" fill="#000" stroke="#fff" stroke-width="0.25" paint-order="stroke">{html.escape(pins[num])}</text>')
        if mark:
            svg.append(f'<text x="{mm(c.x)}" y="{mm(c.y)+0.55}" font-size="1.5" font-weight="bold" '
                       f'text-anchor="middle" fill="{mark[1]}" stroke="#fff" stroke-width="0.25" paint-order="stroke">{html.escape(mark[0])}</text>')
    # label in the middle of the courtyard
    xs = [x for o in outlines for x, _ in o]
    ys = [y for o in outlines for _, y in o]
    if xs:
        cx, cy_, bw, bh = (min(xs) + max(xs)) / 2, (min(ys) + max(ys)) / 2, max(xs) - min(xs), max(ys) - min(ys)
    else:
        c = f.GetPosition()
        cx, cy_, bw, bh = mm(c.x), mm(c.y), 4, 4
    if pins and not flipped:
        cy_ += bh * 0.22                                  # below the pin letters
    labels.append((ref, val, cx, cy_, bw, bh, flipped))

def short(val):
    v = val.replace(" (power)", "").replace(" (GPIO23)", "").replace("RPi 40-pin socket", "Pi 2x20")
    return v if len(v) <= 14 else v[:13] + "…"

for ref, val, cx, cy, bw, bh, flipped in labels:
    vertical = bh > bw * 1.6 and bw < 6
    fs = max(1.3, min(2.6, (bh if vertical else bw) / 6))
    rot = f' transform="rotate(-90 {cx:.2f} {cy:.2f})"' if vertical else ""
    txt = ref + (" (ZOSPODU)" if flipped else "")
    svg.append(f'<text x="{cx:.2f}" y="{cy - fs*0.15:.2f}" font-size="{fs:.2f}" font-weight="bold" text-anchor="middle" '
               f'fill="#000" stroke="#fff" stroke-width="{fs*0.18:.2f}" paint-order="stroke"{rot}>{html.escape(txt)}</text>')
    if not flipped and not ref.startswith("J1"):
        svg.append(f'<text x="{cx:.2f}" y="{cy + fs*0.95:.2f}" font-size="{fs*0.8:.2f}" text-anchor="middle" '
                   f'fill="#333" stroke="#fff" stroke-width="{fs*0.15:.2f}" paint-order="stroke"{rot}>{html.escape(short(val))}</text>')
svg.append("</svg>")

# ---------------- page 2: parts list ----------------
rows = list(csv.DictReader(open(os.path.join(HERE, "parts.csv"), encoding="utf-8")))
order = ["R", "C", "D", "U", "Q", "K", "F", "SW", "J"]
groups = {k: [] for k in order}
for r in rows:
    pre = prefix(r["Refs"].split()[0])
    groups.setdefault(pre, []).append(r)
trs = []
for k in order:
    if not groups.get(k):
        continue
    trs.append(f'<tr class="g"><td colspan="5"><span class="sw" style="background:{COLORS[k][0]};border-color:{COLORS[k][1]}"></span>{NAMES.get(k, k)}</td></tr>')
    for r in groups[k]:
        trs.append("<tr><td class='cb'>&#9744;</td><td class='q'>%s&times;</td><td><b>%s</b></td><td>%s</td><td class='n'>%s</td></tr>" % (
            html.escape(r["Qty"]), html.escape(r["Value"]), html.escape(r["Refs"]), html.escape(r["Note"])))

page = f"""<!doctype html><html><head><meta charset="utf-8"><title>IoT shield THT - osadenie</title>
<style>
@page {{ size: A4 landscape; margin: 9mm; }}
body {{ font-family: DejaVu Sans, Arial, sans-serif; margin: 0; color: #111; }}
h1 {{ font-size: 15pt; margin: 0 0 2mm; }}
.sub {{ font-size: 8.5pt; color: #444; margin-bottom: 2mm; }}
.page {{ page-break-after: always; }}
.legend {{ font-size: 8pt; display: flex; flex-wrap: wrap; gap: 3mm 6mm; margin-top: 2mm; }}
.sw {{ display: inline-block; width: 3.5mm; height: 3.5mm; border: 0.3mm solid; vertical-align: middle; margin-right: 1.5mm; }}
table {{ border-collapse: collapse; width: 100%; font-size: 8.3pt; }}
td {{ border-bottom: 0.2mm solid #ccc; padding: 0.8mm 1.5mm; vertical-align: top; }}
tr.g td {{ background: #f0f0f0; font-weight: bold; border-bottom: 0.3mm solid #888; padding-top: 1.6mm; }}
td.cb {{ font-size: 11pt; width: 5mm; }} td.q {{ width: 9mm; text-align: right; }} td.n {{ color: #555; font-size: 7.5pt; }}
.notes {{ font-size: 8.3pt; margin-top: 3mm; columns: 2; column-gap: 8mm; }}
.notes li {{ margin-bottom: 1mm; }}
</style></head><body>
<div class="page">
<h1>RoboOS IoT shield THT - výkres osadenia (pohľad zhora)</h1>
<div class="sub">Obrysy súčiastok s označením a hodnotou podľa návrhu dosky. <b>K</b> = katóda (pásik diódy, kratšia nožička / plochá strana LED),
<b>+</b> = plus elektrolytu, štvorcová ploška = pin 1 (optočleny, menič, konektory, relé), tranzistory: C B E / G D S, menič: IN G 5V.
Diódy sú osadené nastojato: telo stojí na druhej plôške, pásik (katóda) je HORE a jeho ohnutý vývod ide do plôšky <b>K</b>. Čiarkovane = J1 zo spodnej strany.</div>
{''.join(svg)}
<div class="legend">""" + "".join(
    f'<span><span class="sw" style="background:{COLORS[k][0]};border-color:{COLORS[k][1]}"></span>{NAMES[k]}</span>' for k in order) + f"""</div>
</div>
<div class="page">
<h1>Zoznam súčiastok na jednu dosku</h1>
<table>{''.join(trs)}</table>
<ul class="notes">
<li>Poradie: odpory a 1N4148 &rarr; ostatné diódy &rarr; C50, LED, tlačidlo &rarr; optočleny / pätice, BC337 &rarr; elektrolyty, poistka, zásuvky J10 J11 &rarr; svorky, relé, menič, MOSFETy &rarr; nakoniec J1 ZOSPODU.</li>
<li>Relé len 5 V verzia (SRD-05VDC-SL-C), kontakty max 24 V / 5 A - nie 230 V.</li>
<li>Menič U1 musí vedieť 2 A (R-78B5.0-2.0, TSR 2-2450, K7805-2000R3), nie obyčajná 7805.</li>
<li>Q3 Q4: IRLZ44N alebo IRLB4030 / IRLB8721 / IRL540N (rovnaké vývody G D S).</li>
<li>D2: P6KE30CA, alebo P4KE30CA / P6KE33CA; jednosmerná P6KE30A pásikom (katódou) na plôšku K.</li>
<li>Pred prvým zapnutím: bez Pi pripoj 12-24 V na J2, zmeraj 5,0 V na J1 (piny 2/4 proti 6). Potom Pi; v RoboOS <code>alarm shield</code> a <code>i2c scan</code> (0x48, 0x68).</li>
</ul>
</div>
</body></html>"""
os.makedirs(os.path.join(HERE, "build"), exist_ok=True)
open(os.path.join(HERE, "build", "assembly.html"), "w", encoding="utf-8").write(page)
print("build/assembly.html:", len(fps), "footprints")
