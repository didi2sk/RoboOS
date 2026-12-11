"""Tiny one-layer grid router (A*, 8 directions) for the one-sided doorbell board.
Everything is in board mm. Copper clearance CL, per-net track width. GND is not routed (copper pour)."""
import heapq, math, random, time
import numpy as np
from scipy.ndimage import distance_transform_edt

G = 0.1


class Router:
    def __init__(self, W, H, pads, holes, CL=0.2, widths=None, default_w=0.3, skip=("GND",)):
        self.W, self.H, self.CL = W, H, CL
        self.nx, self.ny = int(round(W / G)) + 1, int(round(H / G)) + 1
        self.pads, self.holes = pads, holes          # pads: (net, x, y, r)   holes: (x, y, r)
        self.widths, self.dw, self.skip = widths or {}, default_w, set(skip)
        yy, xx = np.mgrid[0:self.ny, 0:self.nx]
        self.xx, self.yy = xx * G, yy * G

    def pad_mask(self, x, y, hw, hh, circ):
        if circ:
            return self.disc(x, y, hw)
        m = np.zeros((self.ny, self.nx), bool)
        m[(abs(self.xx - x) <= hw) & (abs(self.yy - y) <= hh)] = True
        return m

    def disc(self, x, y, r):
        x0, x1 = max(0, int((x - r) / G) - 1), min(self.nx, int((x + r) / G) + 2)
        y0, y1 = max(0, int((y - r) / G) - 1), min(self.ny, int((y + r) / G) + 2)
        m = np.zeros((self.ny, self.nx), bool)
        m[y0:y1, x0:x1] = ((self.xx[y0:y1, x0:x1] - x) ** 2 + (self.yy[y0:y1, x0:x1] - y) ** 2) <= r * r
        return m

    def seg_mask(self, x1, y1, x2, y2, r):
        m = np.zeros((self.ny, self.nx), bool)
        n = max(1, int(math.hypot(x2 - x1, y2 - y1) / (G / 2)))
        for i in range(n + 1):
            t = i / n
            x, y = x1 + (x2 - x1) * t, y1 + (y2 - y1) * t
            cx, cy = int(round(x / G)), int(round(y / G))
            k = int(r / G) + 1
            ys, xs = slice(max(0, cy - k), min(self.ny, cy + k + 1)), slice(max(0, cx - k), min(self.nx, cx + k + 1))
            m[ys, xs] |= ((self.xx[ys, xs] - x) ** 2 + (self.yy[ys, xs] - y) ** 2) <= r * r
        return m

    def run(self, order=None, budget=120):
        nets = {}
        for net, x, y, hw, hh, circ in self.pads:
            if net and net not in self.skip:
                nets.setdefault(net, []).append((x, y, hw, hh, circ))
        nets = {n: p for n, p in nets.items() if len(p) > 1}
        copper = {}                                           # net -> mask of its copper
        for net, x, y, hw, hh, circ in self.pads:
            key = net or "~"
            copper.setdefault(key, np.zeros((self.ny, self.nx), bool))
            copper[key] |= self.pad_mask(x, y, hw, hh, circ)
        hole = np.zeros((self.ny, self.nx), bool)
        for x, y, r in self.holes:
            hole |= self.disc(x, y, r)
        edge = np.zeros((self.ny, self.nx), bool)
        m = 0.3
        edge[(self.xx < m) | (self.xx > self.W - m) | (self.yy < m) | (self.yy > self.H - m)] = True
        fixed = hole | edge
        names = order or sorted(nets, key=lambda n: self.span(nets[n]))
        tracks, failed = {}, []
        t0 = time.time()
        for net in names:
            w = self.widths.get(net, self.dw)
            others = fixed.copy()
            for k, mk in copper.items():
                if k != net:
                    others |= mk
            dist = distance_transform_edt(~others) * G
            free = dist >= (self.CL + w / 2 - 0.005)
            own = copper.get(net, np.zeros_like(free))
            free |= own
            segs = self.connect(net, nets[net], free, own, w)
            if segs is None:
                failed.append(net)
                continue
            tracks[net] = [(a, b, c, d, w) for a, b, c, d in segs]
            for a, b, c, d in segs:
                copper[net] |= self.seg_mask(a, b, c, d, w / 2)
            if time.time() - t0 > budget:
                failed += [n for n in names if n not in tracks and n not in failed]
                break
        return tracks, failed

    @staticmethod
    def span(p):
        xs, ys = [q[0] for q in p], [q[1] for q in p]
        return (max(xs) - min(xs)) + (max(ys) - min(ys))

    def connect(self, net, pads, free, own, w):
        tree = {0}
        goal = self.pad_mask(*pads[0][:4], pads[0][4])
        segs = []
        left = list(range(1, len(pads)))
        while left:
            # next pad nearest to the tree
            def d(i):
                return min(math.hypot(pads[i][0] - pads[j][0], pads[i][1] - pads[j][1]) for j in tree)
            i = min(left, key=d)
            left.remove(i)
            path = self.astar(pads[i][:2], goal, free)
            if path is None:
                return None
            tree.add(i)
            goal = goal | self.pad_mask(*pads[i][:4], pads[i][4])
            ps = self.simplify(path)
            for a, b in zip(ps, ps[1:]):
                segs.append((a[0], a[1], b[0], b[1]))
                goal = goal | self.seg_mask(a[0], a[1], b[0], b[1], w / 2)
        return segs

    DIRS = [(1, 0, 1.0), (-1, 0, 1.0), (0, 1, 1.0), (0, -1, 1.0),
            (1, 1, 1.4142), (1, -1, 1.4142), (-1, 1, 1.4142), (-1, -1, 1.4142)]

    def astar(self, start, goal, free):
        sx, sy = int(round(start[0] / G)), int(round(start[1] / G))
        gys, gxs = np.nonzero(goal & free)
        if len(gxs) == 0:
            return None
        # heuristic target: a few sample goal cells
        step = max(1, len(gxs) // 40)
        T = list(zip(gxs[::step], gys[::step]))
        nx, ny = self.nx, self.ny
        fr = free
        gl = goal

        def h(x, y):
            best = 1e9
            for tx, ty in T:
                dx, dy = abs(tx - x), abs(ty - y)
                v = (dx + dy) + (1.4142 - 2) * min(dx, dy)
                if v < best: best = v
            return best

        INF = 1e18
        gscore = {}
        start_k = (sx, sy, -1)
        gscore[start_k] = 0.0
        pq = [(h(sx, sy), 0.0, sx, sy, -1)]
        came = {}
        n = 0
        while pq:
            f, g, x, y, d = heapq.heappop(pq)
            if gscore.get((x, y, d), INF) < g - 1e-9:
                continue
            if gl[y, x] and (x, y) != (sx, sy):
                # rebuild
                path = [(x, y)]
                k = (x, y, d)
                while k in came:
                    k = came[k]
                    path.append((k[0], k[1]))
                path.reverse()
                return [(a * G, b * G) for a, b in path]
            n += 1
            if n > 400000:
                return None
            for di, (dx, dy, c) in enumerate(self.DIRS):
                X, Y = x + dx, y + dy
                if 0 <= X < nx and 0 <= Y < ny and fr[Y, X]:
                    if dx and dy and not (fr[y, X] and fr[Y, x]):
                        continue
                    ng = g + c + (0.35 if d != -1 and d != di else 0.0)
                    k = (X, Y, di)
                    if ng < gscore.get(k, INF):
                        gscore[k] = ng
                        came[k] = (x, y, d)
                        heapq.heappush(pq, (ng + h(X, Y), ng, X, Y, di))
        return None

    @staticmethod
    def simplify(path):
        out = [path[0]]
        for i in range(1, len(path) - 1):
            a, b, c = out[-1], path[i], path[i + 1]
            if abs((b[0] - a[0]) * (c[1] - b[1]) - (b[1] - a[1]) * (c[0] - b[0])) > 1e-6:
                out.append(b)
        out.append(path[-1])
        return out
