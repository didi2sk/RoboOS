import os
import pcbnew
from sexp import parse, find, first


def import_ses(board, path):
    """tracks and vias from a Freerouting session file (pcbnew.ImportSpecctraSES needs the editor in KiCad 7)"""
    t = parse(open(path).read())
    routes = first(t, "routes")
    res = first(routes, "resolution")
    div = {"um": 1000.0, "mil": 1 / 0.0254, "mm": 1.0}[str(res[1])] * float(res[2])   # file units per mm
    pt = lambda x, y: pcbnew.VECTOR2I(pcbnew.FromMM(float(x) / div), pcbnew.FromMM(-float(y) / div))
    vias = {}
    lib = first(routes, "library_out")
    for ps in find(lib or [], "padstack"):
        import re
        m = re.search(r"_(\d+):(\d+)_um", ps[1])
        if m:
            vias[ps[1]] = (int(m.group(1)) / 1000.0, int(m.group(2)) / 1000.0)
    layers = {"F.Cu": pcbnew.F_Cu, "B.Cu": pcbnew.B_Cu}
    nets = board.GetNetsByName()
    old = [x for x in board.GetTracks()]
    for x in old:
        board.Remove(x)
    nt = nv = 0
    for net in find(first(routes, "network_out"), "net"):
        ni = nets[net[1]]
        for w in find(net, "wire"):
            path = first(w, "path")
            layer, width, xy = layers[str(path[1])], float(path[2]) / div, path[3:]
            for i in range(0, len(xy) - 2, 2):
                tr = pcbnew.PCB_TRACK(board)
                tr.SetStart(pt(xy[i], xy[i + 1])); tr.SetEnd(pt(xy[i + 2], xy[i + 3]))
                tr.SetWidth(pcbnew.FromMM(width)); tr.SetLayer(layer); tr.SetNet(ni)
                board.Add(tr); nt += 1
        for v in find(net, "via"):
            d, dr = vias.get(v[1], (0.6, 0.3))
            via = pcbnew.PCB_VIA(board)
            via.SetPosition(pt(v[2], v[3])); via.SetWidth(pcbnew.FromMM(d)); via.SetDrill(pcbnew.FromMM(dr))
            via.SetLayerPair(pcbnew.F_Cu, pcbnew.B_Cu); via.SetNet(ni)
            board.Add(via); nv += 1
    print("SES imported:", nt, "track segments,", nv, "vias")


