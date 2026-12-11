import pcbnew
from pcbnew import FromMM, VECTOR2I
import gen

def add(board):
    def t(s, x, y, size=1.0, bottom=True, rot=0):
        o = pcbnew.PCB_TEXT(board)
        o.SetText(s); o.SetPosition(gen.mm(x, y)); o.SetTextAngleDegrees(rot)
        o.SetLayer(pcbnew.F_SilkS); o.SetTextSize(VECTOR2I(FromMM(size), FromMM(size))); o.SetTextThickness(FromMM(0.15))
        board.Add(o)
    t("RoboOS doorbell Zero 2 W v0.1", 32.5, 31.0, 1.0)
    t("LRC BCLK DIN GAIN SD GND VIN", 15.0, 32.8, 0.8)
    t("3V3 GND L/R WS SCK SD", 38.0, 32.8, 0.8)
