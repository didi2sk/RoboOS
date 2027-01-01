/*
 * PC test of src/ambient_math.c (Ambilight maths). Build + run:
 *   cc -O1 -Wall -o /tmp/test_ambient tools/test_ambient.c -lm && /tmp/test_ambient
 * A TV picture is rendered through a known perspective (+ lens distortion), the 8 calibration points are
 * taken from the same transformation, and the zone colours must match what the TV shows there.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "../src/ambient_math.c"

static int fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("FAIL line %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

#define FW 320
#define FH 240
static unsigned short frame[FW * FH * 3];
static double dist_k;                                    /* barrel distortion */

/* TV picture (u, v in 0-1) -> frame pixel */
static void tv2frame(double u, double v, double *x, double *y)
{
    double g = 0.15 * u + 0.3 * v + 1;
    double px = (200 * u + 30 * v + 50) / g, py = (10 * u + 150 * v + 40) / g;
    if (dist_k != 0) {                                    /* radial distortion around the frame centre */
        double dx = (px - FW / 2) / (FW / 2), dy = (py - FH / 2) / (FH / 2), r2 = dx * dx + dy * dy;
        px = FW / 2 + dx * (1 + dist_k * r2) * (FW / 2); py = FH / 2 + dy * (1 + dist_k * r2) * (FH / 2);
    }
    *x = px; *y = py;
}

/* TV shows R = u, G = v, B = constant (linear 10 bit) */
static void fetch(void *ctx, int x, int y, int *rgb)
{
    const unsigned short *q = (const unsigned short *)ctx + (y * FW + x) * 3;
    rgb[0] = q[0]; rgb[1] = q[1]; rgb[2] = q[2];
}

static void render(void)
{
    memset(frame, 0, sizeof frame);
    for (int iv = 0; iv < 1600; iv++)
        for (int iu = 0; iu < 2400; iu++) {
            double u = iu / 2399.0, v = iv / 1599.0, x, y;
            tv2frame(u, v, &x, &y);
            int X = (int)(x + 0.5), Y = (int)(y + 0.5);
            if (X < 0 || Y < 0 || X >= FW || Y >= FH) continue;
            unsigned short *q = frame + (Y * FW + X) * 3;
            q[0] = (unsigned short)(u * 1023); q[1] = (unsigned short)(v * 1023); q[2] = 512;
        }
    /* close the holes the forward splat may leave (3x3 max filter on zero pixels) */
    static unsigned short t[FW * FH * 3];
    memcpy(t, frame, sizeof t);
    for (int y = 1; y < FH - 1; y++) for (int x = 1; x < FW - 1; x++) {
        if (frame[(y * FW + x) * 3 + 2]) continue;
        for (int dy = -1; dy <= 1; dy++) for (int dx = -1; dx <= 1; dx++) {
            unsigned short *n = frame + ((y + dy) * FW + x + dx) * 3;
            if (n[2]) { memcpy(t + (y * FW + x) * 3, n, 6); dy = 2; break; }
        }
    }
    memcpy(frame, t, sizeof t);
}

static void calib(struct am_cfg *c)
{
    static const double uv[8][2] = { {0,0},{.5,0},{1,0},{1,.5},{1,1},{.5,1},{0,1},{0,.5} };
    for (int i = 0; i < 8; i++) {
        double x, y; tv2frame(uv[i][0], uv[i][1], &x, &y);
        c->pt[i][0] = (int)(x / (FW - 1) * 10000 + 0.5); c->pt[i][1] = (int)(y / (FH - 1) * 10000 + 0.5);
    }
}

static void zone_test(const char *name, double tol)
{
    struct am_cfg c; am_defaults(&c); calib(&c);
    c.zb = 12; c.depth = 8;
    static struct am_map m; CHECK(am_build(&m, &c, FW, FH) == 0, "build");
    render();
    int zc[AM_MAXZ][3]; am_sample(&m, fetch, frame, zc);
    double worst = 0;
    for (int side = 0; side < 4; side++)
        for (int z = 0; z < m.zn[side]; z++) {
            int id = m.zbase[side] + z, n = m.zn[side];
            double f = (z + 0.5) / n, eu, ev;               /* expected TV position of the zone centre */
            double d = c.depth / 200.0;
            if (side == 0) { eu = f; ev = d; } else if (side == 3) { eu = f; ev = 1 - d; }
            else if (side == 1) { eu = d; ev = f; } else { eu = 1 - d; ev = f; }
            double er = fabs(zc[id][0] / 16.0 / 1023 - eu), eg = fabs(zc[id][1] / 16.0 / 1023 - ev);
            if (er > worst) worst = er;
            if (eg > worst) worst = eg;
            CHECK(er < tol && eg < tol, "%s side %d zone %d: R %.3f G %.3f, expected u %.3f v %.3f", name, side, z, zc[id][0] / 16.0 / 1023, zc[id][1] / 16.0 / 1023, eu, ev);
        }
    printf("%s: worst zone position error %.3f of the picture\n", name, worst);
}

static void samples_inside(void)
{
    struct am_cfg c; am_defaults(&c); calib(&c);
    struct am_map m; CHECK(am_build(&m, &c, FW, FH) == 0, "build");
    for (int i = 0; i < m.nz * AM_SAMP; i++) CHECK(m.sx[i] < FW && m.sy[i] < FH, "sample %d outside", i);
    /* corners: a tiny zone depth puts the samples next to the clicked corners */
    struct am_cfg t = c; t.zt = 1; t.zl = t.zr = t.zb = 0; t.depth = 1;
    am_build(&m, &t, FW, FH);
    printf("1 top zone, depth 1 %%: sample x %d..%d y %d..%d (corners at x %d..%d)\n", m.sx[0], m.sx[8], m.sy[0], m.sy[8], c.pt[0][0] * (FW - 1) / 10000, c.pt[2][0] * (FW - 1) / 10000);
}

/* LED map: which zone feeds which LED */
static void led_test(void)
{
    struct am_cfg c; am_defaults(&c);
    c.zt = 4; c.zl = 3; c.zr = 3; c.zb = 0; c.nt = 4; c.nl = 3; c.nr = 3; c.nb = 0; c.offset = 0;
    struct am_map m;
    c.start = 0; c.ccw = 0;                                  /* TL, clockwise: top L->R, then right T->B */
    CHECK(am_build(&m, &c, FW, FH) == 0 && m.nleds == 10, "leds 10");
    /* zone ids: top 0-3, left 4-6, right 7-9 */
    CHECK(m.la[0] == 0 && m.la[3] == 3, "top order %d %d", m.la[0], m.la[3]);
    CHECK(m.la[4] == 7 && m.la[6] == 9, "right order T->B %d %d", m.la[4], m.la[6]);
    CHECK(m.la[7] == 6 && m.la[9] == 4, "left side B->T %d %d", m.la[7], m.la[9]);
    c.start = 0; c.ccw = 1;                                  /* TL, counter-clockwise: left side first, going down */
    am_build(&m, &c, FW, FH);
    /* ccw from TL: left side T->B (3 LEDs), bottom (0), right side B->T, top R->L */
    CHECK(m.la[0] == 4 && m.la[2] == 6, "ccw left T->B %d %d", m.la[0], m.la[2]);
    CHECK(m.la[3] == 9 && m.la[5] == 7, "ccw right B->T %d %d", m.la[3], m.la[5]);
    CHECK(m.la[6] == 3 && m.la[9] == 0, "ccw top R->L %d %d", m.la[6], m.la[9]);
    c.start = 3; c.ccw = 0;                                  /* BL, clockwise: left side B->T first */
    am_build(&m, &c, FW, FH);
    CHECK(m.la[0] == 6 && m.la[2] == 4, "BL cw: left B->T %d %d", m.la[0], m.la[2]);
    CHECK(m.la[3] == 0 && m.la[6] == 3, "BL cw: then top %d %d", m.la[3], m.la[6]);
    c.start = 0; c.ccw = 0; c.offset = 2;                    /* the picture moves 2 LEDs along the strip */
    am_build(&m, &c, FW, FH);
    CHECK(m.la[2] == 0 && m.la[5] == 3, "offset 2: LED 2 shows what LED 0 showed (%d, %d)", m.la[2], m.la[5]);
    c.offset = -1; am_build(&m, &c, FW, FH);
    CHECK(m.ls[0] == 0 && m.ls[3] == 1, "side of the LEDs");
    CHECK(m.la[0] == 1 && m.la[9] == 0, "offset -1 (%d, %d)", m.la[0], m.la[9]);
    /* interpolation between zones: 8 LEDs on the top, 4 zones */
    c.offset = 0; c.nt = 8; c.nl = c.nr = 0; c.zl = c.zr = 0;
    am_build(&m, &c, FW, FH);
    CHECK(m.la[0] == 0 && m.lw[0] == 0, "LED 0 = zone 0 only (%d w %d)", m.la[0], m.lw[0]);
    CHECK(m.la[1] == 0 && m.lb[1] == 1 && m.lw[1] == 64, "LED 1 between zones 0 and 1 (w %d)", m.lw[1]);
    CHECK(m.la[7] == 3 && m.lb[7] == 3, "last LED = last zone");
    /* colours */
    unsigned char zr[AM_MAXZ][3] = {{0,0,0},{200,0,0},{0,0,0},{0,0,0}}, led[AM_MAXLED * 3];
    am_leds(&m, zr, led);
    CHECK(led[0] == 0 && led[3] > 20 && led[3] < 200 && led[6] > 100, "interpolated LEDs %d %d %d", led[0], led[3], led[6]);
    CHECK(am_build(&m, &c, FW, FH) == 0, "rebuild");
    struct am_cfg d = c; d.nt = 3; d.nb = 3; d.zb = 0; am_build(&m, &d, FW, FH);
    CHECK(m.ls[3] == 2 || m.ls[4] == 2 || m.ls[5] == 2, "sides without zones still have a side id");
    CHECK(m.la[3] == 255 || m.la[6] == 255 || m.la[5] == 255, "LEDs on a side without zones are dark");
    c.nt = 1000; c.nl = 100; CHECK(am_build(&m, &c, FW, FH) == -2, "too many LEDs refused");
    c.nt = 10; c.zt = 200; CHECK(am_build(&m, &c, FW, FH) == -2, "too many zones refused");
}

/* > 489 LEDs in several DNRGB packets */
static void packet_test(void)
{
    static unsigned char led[1000 * 3], out[1500], back[1000 * 3];
    for (int i = 0; i < 3000; i++) led[i] = (unsigned char)(i * 7 + 3);
    int next = 0, n, packets = 0, sizes[4] = {0};
    while ((n = am_dnrgb(out, sizeof out, 2, led, 1000, &next)) > 0) {
        int first = out[2] * 256 + out[3], cnt = (n - 4) / 3;
        CHECK(out[0] == 4 && out[1] == 2, "header");
        CHECK(cnt <= 489, "packet %d has %d LEDs", packets, cnt);
        memcpy(back + first * 3, out + 4, cnt * 3);
        if (packets < 4) sizes[packets] = n;
        packets++;
    }
    CHECK(packets == 3 && sizes[0] == 4 + 489 * 3 && sizes[2] == 4 + 22 * 3, "3 packets 489 / 489 / 22: %d (%d %d %d)", packets, sizes[0], sizes[1], sizes[2]);
    CHECK(!memcmp(led, back, 3000), "LEDs reassembled");
    next = 0; CHECK(am_dnrgb(out, sizeof out, 300, led, 5, &next) == 4 + 15 && out[1] == 255, "timeout clamped, one small packet");
}

static void filter_test(void)
{
    struct am_cfg c; am_defaults(&c); c.zt = 2; c.zl = c.zr = c.zb = 0; c.nt = 2; c.nl = c.nr = c.nb = 0;
    c.sat = 100; c.smooth = 80; c.black = 12;
    struct am_map m; am_build(&m, &c, FW, FH);
    struct am_state st; memset(&st, 0, sizeof st);
    int zc[AM_MAXZ][3]; unsigned char zr[AM_MAXZ][3];
    /* dark noise stays off, no flicker */
    int lit = 0;
    for (int i = 0; i < 100; i++) {
        int n = 5 + (i * 37) % 30;                                   /* linear 16383 scale: dark level noise */
        zc[0][0] = zc[0][1] = zc[0][2] = n; zc[1][0] = zc[1][1] = zc[1][2] = n / 2;
        am_step(&st, &c, &m, zc, zr);
        if (zr[0][0] || zr[1][0]) lit++;
    }
    CHECK(lit == 0, "dark noise switched the LEDs on %d times", lit);
    /* bright scene appears: quick, then steady */
    for (int i = 0; i < 3; i++) { zc[0][0] = 12000; zc[0][1] = 6000; zc[0][2] = 2000; zc[1][0] = zc[1][1] = zc[1][2] = 8000; am_step(&st, &c, &m, zc, zr); }
    CHECK(zr[0][0] > 150 && zr[0][0] > zr[0][1] && zr[0][1] > zr[0][2], "scene cut followed at once: %d %d %d", zr[0][0], zr[0][1], zr[0][2]);
    int a = zr[1][0];
    for (int i = 0; i < 50; i++) am_step(&st, &c, &m, zc, zr);
    CHECK(abs(zr[1][0] - a) < 4, "steady colour stays steady");
    /* a slow fade is smoothed: one step changes little (no quick reaction for a small change) */
    int before = zr[1][0];
    zc[1][0] = zc[1][1] = zc[1][2] = 7000;
    am_step(&st, &c, &m, zc, zr);
    CHECK(zr[1][0] < before && before - zr[1][0] < 12, "slow change is smoothed (%d -> %d)", before, zr[1][0]);
    /* corrections */
    c.smooth = 0; c.cr = 50; c.sat = 0; c.bri = 100;
    zc[0][0] = 12000; zc[0][1] = 6000; zc[0][2] = 2000;
    am_step(&st, &c, &m, zc, zr);
    CHECK(zr[0][0] == zr[0][1] || abs(zr[0][0] - zr[0][1]) < 60, "saturation 0 = grey (R 50 %% of it) %d %d %d", zr[0][0], zr[0][1], zr[0][2]);
    CHECK(zr[0][1] == zr[0][2], "saturation 0: G = B");
    c.sat = 100; c.cr = 100; c.bri = 50;
    am_step(&st, &c, &m, zc, zr);
    int half = zr[0][0]; c.bri = 100; am_step(&st, &c, &m, zc, zr);
    CHECK(half < zr[0][0] && half > zr[0][0] / 2, "brightness 50 %% in linear light gives gamma 0.7 (%d vs %d)", half, zr[0][0]);
    CHECK(am_gamma(0) == 0 && am_gamma(16383) == 255, "gamma ends");
}

static void letterbox_test(void)
{
    struct am_cfg c; am_defaults(&c); c.pt[0][0] = 0; c.pt[0][1] = 0; c.pt[1][0] = 5000; c.pt[1][1] = 0; c.pt[2][0] = 10000; c.pt[2][1] = 0;
    c.pt[3][0] = 10000; c.pt[3][1] = 5000; c.pt[4][0] = 10000; c.pt[4][1] = 10000; c.pt[5][0] = 5000; c.pt[5][1] = 10000;
    c.pt[6][0] = 0; c.pt[6][1] = 10000; c.pt[7][0] = 0; c.pt[7][1] = 5000;      /* TV fills the frame */
    for (int y = 0; y < FH; y++) for (int x = 0; x < FW; x++) {
        int bar = y < FH * 12 / 100 || y >= FH * 88 / 100;                      /* 12 % black bars */
        for (int k = 0; k < 3; k++) frame[(y * FW + x) * 3 + k] = bar ? 3 : 600;
    }
    int f = am_detect_bars(&c, fetch, frame, FW, FH, 30);
    CHECK(f >= 100 && f <= 150, "bars found: %d per mille (12 %% expected)", f);
    for (int i = 0; i < FW * FH * 3; i++) frame[i] = 600;
    CHECK(am_detect_bars(&c, fetch, frame, FW, FH, 30) == 0, "no bars in a bright picture");
    struct am_lb l = {0, 0, 0};
    CHECK(am_lb_update(&l, 120, 1000, 3000) == 0, "not at once");
    CHECK(am_lb_update(&l, 120, 3500, 3000) == 0, "still waiting");
    CHECK(am_lb_update(&l, 120, 4100, 3000) == 120, "after the delay");
    CHECK(am_lb_update(&l, 0, 4200, 3000) == 120 && am_lb_update(&l, 125, 4300, 3000) == 120, "a short dip does not switch it off");
    /* the zones use the picture between the bars */
    struct am_cfg z = c; z.zt = 4; z.zl = z.zr = z.zb = 0; z.lb_top = 120; z.lb_bot = 120; z.depth = 10;
    struct am_map m; am_build(&m, &z, FW, FH);
    int miny = FH, maxy = 0; for (int i = 0; i < 4 * AM_SAMP; i++) { if (m.sy[i] < miny) miny = m.sy[i]; if (m.sy[i] > maxy) maxy = m.sy[i]; }
    CHECK(miny >= FH * 12 / 100 - 1, "top samples start below the bar (y %d)", miny);
}

int main(void)
{
    dist_k = 0; zone_test("perspective", 0.03);
    dist_k = 0.12; zone_test("perspective + barrel", 0.045);
    dist_k = -0.10; zone_test("perspective + pincushion", 0.045);
    dist_k = 0;
    samples_inside(); led_test(); packet_test(); filter_test(); letterbox_test();
    printf(fails ? "%d FAILED\n" : "all OK\n", fails);
    return fails != 0;
}
