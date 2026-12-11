#!/usr/bin/env python3
"""One-sided routing: Freerouting only on B.Cu (F.Cu blocked by a keepout while routing), GND = copper pour
on the bottom side. usage: route.py freerouting.jar [passes]"""
import os, sys, json, subprocess, shutil
D = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, D)
import pcbnew
from pcbnew import FromMM, VECTOR2I
import gen
from route_ses import import_ses

jar = sys.argv[1]
passes = sys.argv[2] if len(sys.argv) > 2 else "40"
TW, CL = float(os.environ.get("TW", "0.3")), float(os.environ.get("CL", "0.25"))

pro = {"board": {"design_settings": {"defaults": {"board_outline_line_width": 0.1, "copper_line_width": 0.2},
        "rules": {"min_clearance": CL, "min_track_width": 0.2, "min_through_hole_diameter": 0.3, "min_copper_edge_clearance": 0.3,
                  "min_hole_to_hole": 0.5, "min_hole_clearance": 0.25, "min_via_diameter": 0.6},
        "track_widths": [0.0, 0.3, 0.5, 0.8, 1.0], "via_dimensions": [{"diameter": 0.0, "drill": 0.0}]}},
       "net_settings": {"classes": [
           {"name": "Default", "clearance": CL, "track_width": TW, "via_diameter": 0.8, "via_drill": 0.4, "microvia_diameter": 0.3,
            "microvia_drill": 0.1, "diff_pair_width": 0.2, "diff_pair_gap": 0.25, "diff_pair_via_gap": 0.25, "wire_width": 6,
            "bus_width": 12, "line_style": 0, "pcb_color": "rgba(0, 0, 0, 0.000)", "schematic_color": "rgba(0, 0, 0, 0.000)"},
           {"name": "Power", "clearance": CL, "track_width": 1.0, "via_diameter": 0.8, "via_drill": 0.4, "microvia_diameter": 0.3,
            "microvia_drill": 0.1, "diff_pair_width": 0.2, "diff_pair_gap": 0.25, "diff_pair_via_gap": 0.25, "wire_width": 6,
            "bus_width": 12, "line_style": 0, "pcb_color": "rgba(0, 0, 0, 0.000)", "schematic_color": "rgba(0, 0, 0, 0.000)"}],
           "meta": {"version": 3},
           "netclass_patterns": [{"netclass": "Power", "pattern": n} for n in ("+5V", "+5V_PI", "SPK+", "SPK-")]},
       "meta": {"filename": "doorbell-zero.kicad_pro", "version": 1}, "sheets": [], "text_variables": {}}
json.dump(pro, open(os.path.join(D, "doorbell-zero.kicad_pro"), "w"), indent=2)

board, nets, fps = gen.build()
gnd_pads = []
for f in fps.values():
    for p in f.Pads():
        if p.GetNetname() == "GND":
            gnd_pads.append(p); p.SetNetCode(0)
ko = pcbnew.ZONE(board)
ko.SetLayer(pcbnew.F_Cu); ko.SetIsRuleArea(True)
ko.SetDoNotAllowTracks(True); ko.SetDoNotAllowVias(True); ko.SetDoNotAllowCopperPour(True); ko.SetDoNotAllowPads(False)
ol = ko.Outline(); ol.NewOutline()
for x, y in ((0, 0), (gen.W, 0), (gen.W, gen.H), (0, gen.H)):
    ol.Append(FromMM(gen.OX + x), FromMM(gen.OY + y))
if os.environ.get('KEEPOUT'): board.Add(ko)
tmp = os.path.join(D, "build", "pre.kicad_pcb")
pcbnew.SaveBoard(tmp, board)
board = pcbnew.LoadBoard(tmp)
dsn, ses = os.path.join(D, "build", "board.dsn"), os.path.join(D, "build", "board.ses")
assert pcbnew.ExportSpecctraDSN(board, dsn)
cmd = ["java", "-jar", jar, "-de", dsn, "-do", ses, "-mp", passes, "-mt", "1", "-da"]
if not os.environ.get("DISPLAY") and shutil.which("xvfb-run"):
    cmd = ["xvfb-run", "-a"] + cmd
if os.path.exists(ses): os.remove(ses)
r = subprocess.run(cmd, capture_output=True, text=True, timeout=1800)
print(r.stdout[-800:], r.stderr[-500:])
assert os.path.exists(ses), "no SES"
import_ses(board, ses)
# GND back on the pads + the pour on the bottom
gnd = pcbnew.NETINFO_ITEM(board, "GND"); board.Add(gnd)
for z0 in list(board.Zones()):
    board.Remove(z0)
for f in board.GetFootprints():
    for p in f.Pads():
        if p.GetNumber() and f.GetReference() in gen.parts and gen.parts[f.GetReference()][2].get(p.GetNumber()) == "GND":
            p.SetNet(gnd)
z = pcbnew.ZONE(board)
z.SetLayer(pcbnew.B_Cu); z.SetNet(gnd)
z.SetLocalClearance(FromMM(0.4)); z.SetMinThickness(FromMM(0.3))
z.SetPadConnection(pcbnew.ZONE_CONNECTION_THERMAL); z.SetThermalReliefGap(FromMM(0.3)); z.SetThermalReliefSpokeWidth(FromMM(0.6))
ol = z.Outline(); ol.NewOutline()
for x, y in ((0.4, 0.4), (gen.W - 0.4, 0.4), (gen.W - 0.4, gen.H - 0.4), (0.4, gen.H - 0.4)):
    ol.Append(FromMM(gen.OX + x), FromMM(gen.OY + y))
board.Add(z)
board.BuildConnectivity()
pcbnew.ZONE_FILLER(board).Fill(board.Zones())
import silk
silk.add(board)
out = os.path.join(D, "doorbell-zero.kicad_pcb")
pcbnew.SaveBoard(out, board)
board = pcbnew.LoadBoard(out)
board.BuildConnectivity()
pcbnew.ZONE_FILLER(board).Fill(board.Zones())
pcbnew.SaveBoard(out, board)
rep = os.path.join(D, "build", "drc.txt")
pcbnew.WriteDRCReport(board, rep, pcbnew.EDA_UNITS_MILLIMETRES, True)
print(open(rep).read()[-3500:])
