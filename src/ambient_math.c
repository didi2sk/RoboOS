/* v0.195 Ambilight maths - see ambient_math.h */
#include "ambient_math.h"

static int iabs(int v) { return v < 0 ? -v : v; }
static int clampi(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }

static unsigned long long isqrt64(unsigned long long v)
{
    unsigned long long r = 0, b = 1ULL << 62;
    while (b > v) b >>= 2;
    while (b) { if (v >= r + b) { v -= r + b; r = (r >> 1) + b; } else r >>= 1; b >>= 2; }
    return r;
}

void am_defaults(struct am_cfg *c)
{
    static const int p[8][2] = { {1500,1500},{5000,1200},{8500,1500},{8800,5000},{8500,8500},{5000,8800},{1500,8500},{1200,5000} };
    for (int i = 0; i < 8; i++) { c->pt[i][0] = p[i][0]; c->pt[i][1] = p[i][1]; }
    c->zt = 32; c->zl = 18; c->zr = 18; c->zb = 0;
    c->depth = 8;
    c->nt = 43; c->nl = 25; c->nr = 25; c->nb = 0;         /* 65" TV, 30 LEDs/m: 1.45 m x 0.83 m */
    c->start = 3; c->ccw = 0; c->offset = 0;               /* bottom left corner, clockwise */
    c->sat = 110; c->bri = 100; c->cr = c->cg = c->cb = 100;
    c->smooth = 50; c->black = 12;
    c->lb_top = c->lb_bot = 0;
}

/* ---- the picture patch ---- */

/* A point of the picture edge A - M - B at u (0-1024). M is the clicked middle point: its projection on the chord
 * AB sits at the fraction sm, and it is at u = 0.5 of the picture. Along the chord the position follows the
 * perspective (u -> s with M fixed at u = 0.5); across it the edge bends like a parabola through A, M, B. */
static void edge(const int A[2], const int M[2], const int B[2], int u, long long *ox, long long *oy)
{
    long long bx = B[0] - A[0], by = B[1] - A[1], mx = M[0] - A[0], my = M[1] - A[1];
    long long len2 = bx * bx + by * by;
    long long sm = len2 ? (mx * bx + my * by) * 1024 / len2 : 512;          /* Q10 */
    sm = sm < 80 ? 80 : sm > 944 ? 944 : sm;
    long long k = sm * 1024 / (1024 - sm);                                   /* Q10: AM / MB along the chord */
    long long den = (long long)(1024 - u) * 1024 + (long long)u * k;
    long long s = den < 1 ? 1024 : (long long)u * k * 1024 / den;           /* Q10 fraction along the chord */
    long long shape = s * (1024 - s) / 1024 * 1024 / (sm * (1024 - sm) / 1024);   /* Q10, 1024 at s = sm */
    long long dx = mx - bx * sm / 1024, dy = my - by * sm / 1024;           /* M's distance from the chord */
    *ox = A[0] + bx * s / 1024 + dx * shape / 1024;
    *oy = A[1] + by * s / 1024 + dy * shape / 1024;
}

/* a picture point (u, v in 0-1024) -> frame position in 0.01 % */
static void patch(const struct am_cfg *c, int u, int v, int *ox, int *oy)
{
    const int (*p)[2] = c->pt;
    long long top[2], bot[2], lef[2], rig[2], r[2];
    edge(p[0], p[1], p[2], u, &top[0], &top[1]);
    edge(p[6], p[5], p[4], u, &bot[0], &bot[1]);
    edge(p[0], p[7], p[6], v, &lef[0], &lef[1]);
    edge(p[2], p[3], p[4], v, &rig[0], &rig[1]);
    for (int k = 0; k < 2; k++) {
        long long t = ((1024 - v) * top[k] + (long long)v * bot[k] + (1024 - u) * lef[k] + (long long)u * rig[k]) / 1024;
        long long corner = ((long long)(1024 - u) * (1024 - v) * p[0][k] + (long long)u * (1024 - v) * p[2][k] +
                            (long long)(1024 - u) * v * p[6][k] + (long long)u * v * p[4][k]) >> 20;
        r[k] = t - corner;
    }
    *ox = (int)r[0]; *oy = (int)r[1];
}

static void to_px(const struct am_map *m, int x, int y, unsigned short *px, unsigned short *py)
{
    int X = (int)(((long long)clampi(x, 0, 10000) * (m->w - 1) + 5000) / 10000);
    int Y = (int)(((long long)clampi(y, 0, 10000) * (m->h - 1) + 5000) / 10000);
    *px = (unsigned short)X; *py = (unsigned short)Y;
}

/* ---- map: sample pixels of every zone and the LED -> zone table ---- */

int am_build(struct am_map *m, const struct am_cfg *c, int w, int h)
{
    if (w < 2 || h < 2 || c->depth < 1 || c->depth > 40) return -1;
    int zn[4] = { c->zt, c->zl, c->zr, c->zb };          /* side order: top, left, right, bottom */
    int nled[4] = { c->nt, c->nr, c->nb, c->nl };        /* clockwise order: top, right, bottom, left */
    int nz = 0;
    for (int i = 0; i < 4; i++) { if (zn[i] < 0) return -1; nz += zn[i]; }
    int nl = c->nt + c->nl + c->nr + c->nb;
    if (c->nt < 0 || c->nl < 0 || c->nr < 0 || c->nb < 0) return -1;
    if (nz > AM_MAXZ || nl > AM_MAXLED) return -2;
    if (c->lb_top < 0 || c->lb_bot < 0 || c->lb_top + c->lb_bot > 800) return -1;
    m->w = w; m->h = h; m->nz = nz; m->nleds = nl;
    int base = 0;
    for (int i = 0; i < 4; i++) { m->zbase[i] = base; m->zn[i] = zn[i]; base += zn[i]; }

    /* letterbox: the picture rows between lb_top and 1000 - lb_bot per mille are used */
    int v0 = c->lb_top * 1024 / 1000, v1 = 1024 - c->lb_bot * 1024 / 1000;
    int dv = (v1 - v0) * c->depth / 100, du = 1024 * c->depth / 100;
    for (int side = 0; side < 4; side++) {
        for (int z = 0; z < zn[side]; z++) {
            int id = (m->zbase[side] + z) * AM_SAMP;
            for (int k = 0; k < AM_SAMP; k++) {
                int a = k % 3, d = k / 3;                  /* along the edge, into the picture */
                int along = ((z * 3 + a) * 2 + 1) * 1024 / (zn[side] * 6);      /* centres of 3 thirds of the zone */
                int x, y;
                if (side == 0)      patch(c, along, v0 + (d * 2 + 1) * dv / 6, &x, &y);
                else if (side == 3) patch(c, along, v1 - (d * 2 + 1) * dv / 6, &x, &y);
                else {
                    int u = side == 1 ? (d * 2 + 1) * du / 6 : 1024 - (d * 2 + 1) * du / 6;
                    int vv = v0 + (long long)(v1 - v0) * along / 1024;
                    patch(c, u, vv, &x, &y);
                }
                to_px(m, x, y, &m->sx[id + k], &m->sy[id + k]);
            }
        }
    }

    /* LEDs: perimeter clockwise from the top left corner = top (L->R), right (T->B), bottom (R->L), left (B->T);
     * the strip starts at corner `start` and runs cw or ccw; `offset` rotates it */
    static const int zside[4] = { 0, 2, 3, 1 };           /* clockwise side -> zone side */
    static const int rev[4] = { 0, 0, 1, 1 };             /* zones are stored L->R / T->B: reversed on bottom and left */
    int p = 0;
    static unsigned char la[AM_MAXLED], lb[AM_MAXLED], lw[AM_MAXLED], lsd[AM_MAXLED];
    for (int k = 0; k < 4 && nl > 0; k++) {
        int s = c->ccw ? ((c->start - 1 - k) % 4 + 4) % 4 : (c->start + k) % 4;
        int n = nled[s], zs = zside[s], nzone = zn[zs];
        for (int j = 0; j < n; j++, p++) {
            lsd[p] = (unsigned char)s;
            int jj = c->ccw ? n - 1 - j : j;               /* index in the clockwise direction */
            if (nzone <= 0) { la[p] = 255; lb[p] = 255; lw[p] = 0; continue; }
            int jn = rev[s] ? n - 1 - jj : jj;             /* zones are stored L->R / T->B: reversed on bottom and left */
            int zf = (jn * 2 + 1) * nzone * 128 / n - 128;  /* zone coordinate x256 of the LED centre */
            zf = clampi(zf, 0, (nzone - 1) * 256);
            int a = zf >> 8, b = a + 1 < nzone ? a + 1 : a;
            la[p] = (unsigned char)(m->zbase[zs] + a); lb[p] = (unsigned char)(m->zbase[zs] + b); lw[p] = (unsigned char)(zf & 255);
        }
    }
    int off = nl ? ((c->offset % nl) + nl) % nl : 0;
    for (int i = 0; i < nl; i++) {
        int q = ((i - off) % nl + nl) % nl;
        m->la[i] = la[q]; m->lb[i] = lb[q]; m->lw[i] = lw[q]; m->ls[i] = lsd[q];
    }
    return 0;
}

/* ---- per frame ---- */

void am_sample(const struct am_map *m, am_px_fn px, void *ctx, int zc[AM_MAXZ][3])
{
    for (int z = 0; z < m->nz; z++) {
        int s[3] = { 0, 0, 0 };
        for (int k = 0; k < AM_SAMP; k++) {
            int q[3];
            px(ctx, m->sx[z * AM_SAMP + k], m->sy[z * AM_SAMP + k], q);
            s[0] += q[0]; s[1] += q[1]; s[2] += q[2];
        }
        for (int c = 0; c < 3; c++) zc[z][c] = s[c] * 16 / AM_SAMP;     /* 0-16368 */
    }
}

static int luma(const int *c) { return (54 * c[0] + 183 * c[1] + 19 * c[2]) >> 8; }

int am_gamma(int lin16)
{
    lin16 = clampi(lin16, 0, 16383);
    unsigned long long v = (unsigned long long)lin16 * 65025 / 16383;
    return (int)isqrt64(v);
}

void am_step(struct am_state *st, const struct am_cfg *c, const struct am_map *m,
             int zc[AM_MAXZ][3], unsigned char zrgb[AM_MAXZ][3])
{
    int alpha = 256 - clampi(c->smooth, 0, 100) * 244 / 100;        /* 256 = no smoothing */
    int dsum = 0;
    if (st->first) for (int z = 0; z < m->nz; z++) dsum += iabs(luma(zc[z]) - luma(st->s[z]));
    int cut = st->first && m->nz && dsum / m->nz > 3500;             /* scene cut: follow at once */
    for (int z = 0; z < m->nz; z++) {
        int a = alpha;
        if (!st->first || cut) a = 256;
        else {
            int d = iabs(luma(zc[z]) - luma(st->s[z])) - 1500;       /* quick change of this zone: react faster */
            if (d > 0) { if (d > 6000) d = 6000; a += d * (256 - alpha) / 6000; }
        }
        for (int k = 0; k < 3; k++) st->s[z][k] += (zc[z][k] - st->s[z][k]) * a / 256;
        int sc[3] = { st->s[z][0], st->s[z][1], st->s[z][2] };
        int y = luma(sc), y8 = am_gamma(y);
        int thr = c->black;
        if (!st->first) st->on[z] = 0;
        if (thr <= 0) st->on[z] = 1;
        else if (st->on[z]) { if (y8 < thr) st->on[z] = 0; }
        else if (y8 > thr + thr / 2 + 1) st->on[z] = 1;
        if (!st->on[z]) { zrgb[z][0] = zrgb[z][1] = zrgb[z][2] = 0; continue; }
        int gain[3] = { c->cr, c->cg, c->cb };
        for (int k = 0; k < 3; k++) {
            int v = y + (sc[k] - y) * c->sat / 100;                  /* saturation around the luma, linear light */
            v = (int)((long long)v * c->bri / 100 * gain[k] / 100);
            zrgb[z][k] = (unsigned char)am_gamma(v);
        }
    }
    st->first = 1;
}

void am_leds(const struct am_map *m, unsigned char zrgb[AM_MAXZ][3], unsigned char *led)
{
    for (int i = 0; i < m->nleds; i++) {
        if (m->la[i] == 255) { led[i * 3] = led[i * 3 + 1] = led[i * 3 + 2] = 0; continue; }
        int w = m->lw[i];
        for (int k = 0; k < 3; k++)
            led[i * 3 + k] = (unsigned char)((zrgb[m->la[i]][k] * (256 - w) + zrgb[m->lb[i]][k] * w) >> 8);
    }
}

/* ---- letterbox ---- */

int am_detect_bars(const struct am_cfg *c, am_px_fn fn, void *ctx, int w, int h, int thr)
{
    struct am_cfg t = *c;
    struct am_map mm;                                      /* only the helpers of the patch are needed */
    mm.w = w; mm.h = h;
    int found[2] = { 0, 0 };
    for (int side = 0; side < 2; side++) {
        int bar = 0;
        for (int step = 0; step <= 40; step++) {           /* 0-40 % of the height, 1 % steps */
            long long sum = 0;
            for (int i = 0; i < 5; i++) {
                int u = (2 + i * 2) * 1024 / 12, v = side == 0 ? (step * 1024 / 100) : 1024 - step * 1024 / 100;
                int x, y; unsigned short px, py;
                patch(&t, u, v, &x, &y);
                to_px(&mm, x, y, &px, &py);
                int q[3];
                fn(ctx, px, py, q);
                sum += (54 * q[0] + 183 * q[1] + 19 * q[2]) >> 8;
            }
            if (sum / 5 > thr) break;
            bar = step + 1;
        }
        found[side] = bar * 10;
    }
    int b = found[0] < found[1] ? found[0] : found[1];      /* bars are symmetrical: the smaller one counts */
    return b >= 20 && b <= 400 ? b : 0;
}

int am_lb_update(struct am_lb *l, int found, unsigned int now_ms, unsigned int delay_ms)
{
    if (iabs(found - l->cand) > 15) { l->cand = found; l->since = now_ms; }
    else if (iabs(l->cand - l->cur) > 15 && now_ms - l->since >= delay_ms) l->cur = l->cand;
    return l->cur;
}

/* ---- WLED realtime UDP, DNRGB: 4, timeout s, first LED (hi, lo), RGB... ---- */

int am_dnrgb(unsigned char *out, int max, int timeout_s, const unsigned char *led, int nleds, int *next)
{
    int n = nleds - *next;
    if (n <= 0) return 0;
    int lim = (max - 4) / 3;
    if (lim > AM_DNRGB_MAX) lim = AM_DNRGB_MAX;
    if (lim <= 0) return 0;
    if (n > lim) n = lim;
    out[0] = 4; out[1] = (unsigned char)clampi(timeout_s, 1, 255);
    out[2] = (unsigned char)(*next >> 8); out[3] = (unsigned char)(*next & 255);
    for (int i = 0; i < n * 3; i++) out[4 + i] = led[*next * 3 + i];
    *next += n;
    return 4 + n * 3;
}
