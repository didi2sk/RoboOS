#!/usr/bin/env python3
"""RoboOS doorbell board for a Pi Zero 2 W - ONE-SIDED (copper on the bottom only), through-hole parts only,
made at home (laser / CNC 3018). Builds doorbell-zero.kicad_pcb with the KiCad 7 pcbnew API.
Parts: 2x20 socket for the Zero, INMP441 microphone header, MAX98357A amplifier socket, speaker terminal,
power terminal, 2 doorbell buttons (on board + terminal), 3 LEDs, radar + I2C headers."""
import os, sys, math
import pcbnew
from pcbnew import VECTOR2I, FromMM, ToMM

D = os.path.dirname(os.path.abspath(__file__))
FPLIB = "/usr/share/kicad/footprints/"
OX, OY = 100.0, 100.0
W, H = 65.0, 74.0

FP_R = "Resistor_THT:R_Axial_DIN0207_L6.3mm_D2.5mm_P2.54mm_Vertical"
FP_C = "Capacitor_THT:C_Disc_D3.0mm_W1.6mm_P2.50mm"
FP_LED = "LED_THT:LED_D3.0mm"
FP_TB5 = "TerminalBlock_Phoenix:TerminalBlock_Phoenix_MKDS-1,5-2-5.08_1x02_P5.08mm_Horizontal"
FP_TB35 = "TerminalBlock_Phoenix:TerminalBlock_Phoenix_PT-1,5-2-3.5-H_1x02_P3.50mm_Horizontal"
FP_H = "Connector_PinHeader_2.54mm:PinHeader_1x%02d_P2.54mm_Vertical"
FP_SW = "Button_Switch_THT:SW_PUSH_6mm"
FP_HOLE = "MountingHole:MountingHole_2.7mm_M2.5"
FP_HOLE3 = "MountingHole:MountingHole_3.2mm_M3"

# ref: (footprint, value, {pad: net}, placement)   placement: (x, y, rot) of pad 1 / origin, or ("header",), ("edge", x)
parts = {}
def P(ref, fp, value, pins, pl): parts[ref] = (fp, value, pins, pl)

# --- Pi Zero socket: only the used pins carry a net (unused pins: pad only, no copper track) ---
hdr = {"1": "+3V3", "3": "SDA", "5": "SCL", "2": "+5V_PI", "4": "+5V_PI",
       "12": "BCLK", "35": "LRCLK", "38": "MIC_SD", "40": "AMP_DIN",
       "16": "GPIO23", "18": "GPIO24", "29": "GPIO5", "31": "GPIO6", "37": "GPIO26"}
for p in ("6", "9", "14", "20", "25", "30", "34", "39"):
    hdr[p] = "GND"
P("J1", "Connector_PinHeader_2.54mm:PinHeader_2x20_P2.54mm_Vertical", "Pi Zero 2 W 2x20 FEMALE socket", hdr, ("header",))
# --- MAX98357A module: pins as printed on the Adafruit board, left to right: LRC BCLK DIN GAIN SD GND VIN ---
P("J2", FP_H % 7 if False else "Connector_PinSocket_2.54mm:PinSocket_1x07_P2.54mm_Vertical", "MAX98357A module",
  {"1": "LRCLK", "2": "BCLK", "3": "AMP_DIN", "6": "GND", "7": "+5V"}, (7.0, 36.0, 90))
P("J6", FP_H % 2, "OUT+ OUT- from the module", {"1": "SPK+", "2": "SPK-"}, (27.0, 36.0, 90))
P("J5", FP_TB5, "SPEAKER", {"1": "SPK+", "2": "SPK-"}, ("edge", 22.0))
# --- INMP441: six wires (the module's pin order differs between boards) ---
P("J3", FP_H % 6, "INMP441: 3V3 GND L/R WS SCK SD", {"1": "+3V3", "2": "GND", "3": "GND", "4": "LRCLK", "5": "BCLK", "6": "MIC_SD"},
  (33.0, 36.0, 90))
# --- power ---
P("J4", FP_TB5, "5V IN", {"1": "+5V", "2": "GND"}, ("edge", 4.0))
P("JP1", FP_H % 2, "Pi 5V jumper", {"1": "+5V", "2": "+5V_PI"}, (50.0, 52.0, 0))
P("C1", "Capacitor_THT:CP_Radial_D8.0mm_P3.50mm", "470u 10V", {"1": "+5V", "2": "GND"}, (61.0, 60.0, 90))
P("C2", FP_C, "100n", {"1": "+5V", "2": "GND"}, (27.0, 41.5, 0))
# --- buttons: on board + terminal in parallel, 220R + 100n against long wires ---
P("SW1", FP_SW, "doorbell button 1", {"1": "BTN1", "4": "GND"}, (35.0, 47.0, 0))
P("SW2", FP_SW, "button 2", {"1": "BTN2", "4": "GND"}, (35.0, 56.0, 0))
P("J7", FP_TB35, "BUTTON 1", {"1": "BTN1", "2": "GND"}, ("edge", 33.0))
P("J8", FP_TB35, "BUTTON 2", {"1": "BTN2", "2": "GND"}, ("edge", 42.0))
P("R3", FP_R, "220", {"1": "GPIO6", "2": "BTN1"}, (20.0, 47.0, 0))
P("R4", FP_R, "220", {"1": "GPIO5", "2": "BTN2"}, (20.0, 56.0, 0))
P("C3", FP_C, "100n", {"1": "BTN1", "2": "GND"}, (26.0, 47.0, 0))
P("C4", FP_C, "100n", {"1": "BTN2", "2": "GND"}, (26.0, 56.0, 0))
# --- LEDs: D1 power, D2 = GPIO23 (doorbell led), D3 = GPIO24, J9 = external LED on GPIO23 ---
P("R1", FP_R, "1k", {"1": "+3V3", "2": "PWR_LED"}, (9.0, 47.0, 0))
P("D1", FP_LED, "red 3mm power", {"1": "GND", "2": "PWR_LED"}, (9.0, 53.0, 0))
P("R2", FP_R, "330", {"1": "GPIO23", "2": "LED1"}, (14.0, 47.0, 0))
P("D2", FP_LED, "green 3mm GPIO23", {"1": "GND", "2": "LED1"}, (14.0, 53.0, 0))
P("R5", FP_R, "330", {"1": "GPIO24", "2": "LED2"}, (14.0, 60.0, 0))
P("D3", FP_LED, "yellow 3mm GPIO24", {"1": "GND", "2": "LED2"}, (19.0, 60.0, 0))
P("J9", FP_TB35, "LED", {"1": "LED1", "2": "GND"}, ("edge", 51.0))
# --- spare headers ---
P("J10", FP_H % 3, "RADAR 5V OUT GND", {"1": "+5V", "2": "GPIO26", "3": "GND"}, (50.0, 36.0, 90))
P("J11", FP_H % 4, "I2C 3V3 SDA SCL GND", {"1": "+3V3", "2": "SDA", "3": "SCL", "4": "GND"}, (50.0, 42.0, 90))
# --- holes: Zero (58 x 23) and the box (M3) ---
for i, (x, y) in enumerate(((3.5, 3.5), (61.5, 3.5), (3.5, 26.5), (61.5, 26.5))):
    P("H%d" % (i + 1), FP_HOLE, "M2.5 Zero", {}, (x, y, 0))
for i, (x, y) in enumerate(((3.5, H - 3.5), (W - 3.5, H - 3.5))):
    P("H%d" % (i + 5), FP_HOLE3, "M3 box", {}, (x, y, 0))
exec(open(os.path.join(D, "place_override.py")).read()) if os.path.exists(os.path.join(D, "place_override.py")) else None

NET_W = {"+5V": 1.0, "+5V_PI": 1.0, "SPK+": 0.8, "SPK-": 0.8}

def mm(x, y): return VECTOR2I(FromMM(OX + x), FromMM(OY + y))

def pad_pos(fp, num):
    for p in fp.Pads():
        if p.GetNumber() == num:
            return ToMM(p.GetPosition().x) - OX, ToMM(p.GetPosition().y) - OY

def build():
    board = pcbnew.NewBoard(os.path.join(D, "doorbell-zero.kicad_pcb"))
    nets = {}
    for ref, (fp, value, pins, pl) in parts.items():
        for n in pins.values():
            if n not in nets:
                ni = pcbnew.NETINFO_ITEM(board, n); board.Add(ni); nets[n] = ni
    fps = {}
    for ref, (fpn, value, pins, pl) in parts.items():
        lib, name = fpn.split(":")
        fp = pcbnew.FootprintLoad(FPLIB + lib + ".pretty", name)
        fp.SetReference(ref); fp.SetValue(value)
        board.Add(fp); fps[ref] = fp
        for pad in fp.Pads():
            n = pins.get(pad.GetNumber())
            if n: pad.SetNet(nets[n])
            if pad.GetAttribute() == pcbnew.PAD_ATTRIB_PTH and pad.GetShape() == pcbnew.PAD_SHAPE_CIRCLE:
                pass
        if pl[0] == "header":
            fp.SetPosition(mm(0, 0))
            ok = False
            for r in (0, 90, 180, 270):
                fp.SetOrientationDegrees(r)
                a, b, c = pad_pos(fp, "1"), pad_pos(fp, "2"), pad_pos(fp, "3")
                if abs(b[0] - a[0]) < .01 and abs(b[1] - a[1] + 2.54) < .01 and abs(c[0] - a[0] - 2.54) < .01:
                    ok = True; break
            assert ok
            a = pad_pos(fp, "1")
            fp.Move(VECTOR2I(FromMM(8.37 - a[0]), FromMM(4.77 - a[1])))
        elif pl[0] == "edge":                      # terminal block on the bottom edge, wire opening to the outside
            fp.SetPosition(mm(0, 0))
            n = len(fp.Pads())
            ok = False
            for r in (0, 90, 180, 270):
                fp.SetOrientationDegrees(r)
                a, b = pad_pos(fp, "1"), pad_pos(fp, str(n))
                bb = fp.GetBoundingBox(False, False)
                if abs(a[1] - b[1]) < .01 and b[0] > a[0] and ToMM(bb.GetBottom()) - OY > a[1] + 3:
                    ok = True; break
            assert ok, ref
            a = pad_pos(fp, "1")
            fp.Move(VECTOR2I(FromMM(pl[1] - a[0]), FromMM(H - 5.0 - a[1])))
        else:
            x, y, r = pl
            fp.SetPosition(mm(x, y)); fp.SetOrientationDegrees(r)
        fp.Reference().SetTextSize(VECTOR2I(FromMM(0.8), FromMM(0.8)))
        fp.Reference().SetTextThickness(FromMM(0.12))
        # pads: 1.7 mm round for 2.54 pitch parts (room for one track between pads), drill as the library
        for pad in fp.Pads():
            if pad.GetAttribute() == pcbnew.PAD_ATTRIB_PTH:
                s = pad.GetSize()
                d = pad.GetDrillSize().x
                size = max(FromMM(1.6), d + FromMM(0.7))
                if pad.GetShape() in (pcbnew.PAD_SHAPE_RECT, pcbnew.PAD_SHAPE_OVAL):
                    pad.SetShape(pcbnew.PAD_SHAPE_CIRCLE)
                pad.SetSize(VECTOR2I(size, size))
                pad.SetLayerSet(pcbnew.LSET.AllCuMask() if False else pad.GetLayerSet())
    # outline with 3 mm rounded corners
    R = 3.0
    def seg(x1, y1, x2, y2):
        s = pcbnew.PCB_SHAPE(board); s.SetShape(pcbnew.SHAPE_T_SEGMENT)
        s.SetStart(mm(x1, y1)); s.SetEnd(mm(x2, y2)); s.SetLayer(pcbnew.Edge_Cuts); s.SetWidth(FromMM(0.1)); board.Add(s)
    def arc(cx, cy, sx, sy, ex, ey):
        s = pcbnew.PCB_SHAPE(board); s.SetShape(pcbnew.SHAPE_T_ARC)
        a0, a1 = math.atan2(sy - cy, sx - cx), math.atan2(ey - cy, ex - cx)
        if a1 < a0: a1 += 2 * math.pi
        am = (a0 + a1) / 2
        s.SetArcGeometry(mm(sx, sy), mm(cx + R * math.cos(am), cy + R * math.sin(am)), mm(ex, ey))
        s.SetLayer(pcbnew.Edge_Cuts); s.SetWidth(FromMM(0.1)); board.Add(s)
    seg(R, 0, W - R, 0); seg(W, R, W, H - R); seg(W - R, H, R, H); seg(0, H - R, 0, R)
    arc(W - R, R, W - R, 0, W, R); arc(W - R, H - R, W, H - R, W - R, H)
    arc(R, H - R, R, H, 0, H - R); arc(R, R, 0, R, R, 0)
    return board, nets, fps

if __name__ == "__main__":
    board, nets, fps = build()
    pcbnew.SaveBoard(os.path.join(D, "doorbell-zero.kicad_pcb"), board)
    print("saved", len(fps), "footprints")
