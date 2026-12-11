#!/usr/bin/env python3
"""Routes doorbell-zero on the bottom copper only with grid_route.py (A*), GND pour, silk, DRC.
usage: route2.py [tries]"""
import os, sys, json, random, time
D = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, D)
import pcbnew
from pcbnew import FromMM, ToMM, VECTOR2I
import gen, grid_route, silk

tries = int(sys.argv[1]) if len(sys.argv) > 1 else 1
CL = float(os.environ.get("CL", "0.2"))
board, nets, fps = gen.build()
pads, holes = [], []
for ref, f in fps.items():
    for p in f.Pads():
        x, y = ToMM(p.GetPosition().x) - gen.OX, ToMM(p.GetPosition().y) - gen.OY
        if p.GetAttribute() == pcbnew.PAD_ATTRIB_NPTH:
            holes.append((x, y, ToMM(p.GetDrillSize().x) / 2 + 0.3))
        else:
            pads.append((p.GetNetname() or None, x, y, ToMM(p.GetSize().x) / 2))
widths = {n: 0.8 for n in ("+5V", "+5V_PI", "SPK+", "SPK-")}
widths.update({"+3V3": 0.4})
r = grid_route.Router(gen.W, gen.H, pads, holes, CL=CL, widths=widths)
best = None
names = sorted({p[0] for p in pads if p[0] and p[0] != "GND"})
rng = random.Random(1)
order = None
for t in range(tries):
    t0 = time.time()
    tracks, failed = r.run(order=order, budget=300)
    print("try", t, "failed:", failed, "%.0fs" % (time.time() - t0), flush=True)
    if best is None or len(failed) < len(best[1]):
        best = (tracks, failed)
    if not failed:
        break
    # failed nets first next time
    rest = [n for n in sorted(names, key=lambda n: r.span([(p[1], p[2], 0) for p in pads if p[0] == n])) if n not in failed]
    order = failed + rest
    if t > 0:
        rng.shuffle(rest); order = failed + rest
tracks, failed = best
for net, segs in tracks.items():
    for a, b, c, d, w in segs:
        tr = pcbnew.PCB_TRACK(board)
        tr.SetStart(gen.mm(a, b)); tr.SetEnd(gen.mm(c, d)); tr.SetWidth(FromMM(w))
        tr.SetLayer(pcbnew.B_Cu); tr.SetNet(nets[net]); board.Add(tr)
gnd = nets["GND"]
z = pcbnew.ZONE(board)
z.SetLayer(pcbnew.B_Cu); z.SetNet(gnd)
z.SetLocalClearance(FromMM(0.35)); z.SetMinThickness(FromMM(0.3))
z.SetPadConnection(pcbnew.ZONE_CONNECTION_THERMAL); z.SetThermalReliefGap(FromMM(0.3)); z.SetThermalReliefSpokeWidth(FromMM(0.6))
ol = z.Outline(); ol.NewOutline()
for x, y in ((0.4, 0.4), (gen.W - 0.4, 0.4), (gen.W - 0.4, gen.H - 0.4), (0.4, gen.H - 0.4)):
    ol.Append(FromMM(gen.OX + x), FromMM(gen.OY + y))
board.Add(z)
silk.add(board)
out = os.path.join(D, "doorbell-zero.kicad_pcb")
pcbnew.SaveBoard(out, board)
board = pcbnew.LoadBoard(out)
board.BuildConnectivity()
pcbnew.ZONE_FILLER(board).Fill(board.Zones())
pcbnew.SaveBoard(out, board)
json.dump({"failed": failed}, open(os.path.join(D, "build", "route.json"), "w"))
print("saved; failed nets:", failed)
