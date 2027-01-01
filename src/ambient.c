/*
 * ambient.c - Ambilight for a TV from the CSI camera, colours to WLED over UDP (v0.195).
 *
 * The camera (camera.c, 640x480 mode, FIXED exposure / gain / white balance while this runs) looks at the TV.
 * Eight calibration points (4 corners + 4 edge middles) give the picture's place in the frame; the maths
 * (ambient_math.c, tested on the PC by tools/test_ambient.c) picks a few pixels for every zone around the
 * picture, averages them in linear light, smooths them in time and turns them into LED colours.
 * Only ~1000 pixels are read per frame (straight from the raw Bayer data), so everything fits into
 * core 0's camera_poll with well under a millisecond - no worker core is needed.
 * Core 1 (ip_poll) sends the newest colours as WLED "DNRGB" UDP packets (port 21324), at most `fps` per second,
 * nothing queued. With nothing to show (off, camera error, no network) it sends nothing and WLED returns to
 * its normal effect after the timeout in the packet.
 * Settings: /AMBIENT.TXT. Core 1 (web / MQTT) edits the settings as plain ints, core 0 rebuilds the maps.
 */
#include "kernel.h"
#include "sd.h"
#include "ambient_math.h"
#include "lwip/udp.h"

static struct am_cfg C;
static struct am_map M;
static struct am_state ST;
static struct am_lb LB;
static int map_w, map_h, map_ok, map_dirty = 1;

static int on, testing;
static u32 ip_a;                                   /* WLED address (lwIP order) */
static int ip_set, port = 21324, timeout_s = 2, fps = 30;
static int expo10 = 83, gain10 = 40, wbr = 160, wbb = 150, blc = 64, cam_mode;   /* exposure ms x10, gain x10, white balance %, black level (10 bit), 1 = 1296 mode */
static int lb_on, lb_delay = 3000, lb_thr = 24;
static int wb_learn;
static int cfg_dirty;
static u64 save_at;

static unsigned char leds[AM_MAXLED * 3];         /* newest colours (core 0 writes, core 1 reads: seqlock) */
static int leds_n;
static volatile u32 seq;
static volatile u64 frame_at;                      /* timer_us of the newest colour set */
static unsigned char tleds[AM_MAXLED * 3];         /* `ambient test` */
static int tleds_n;

static u64 last_proc, calc_us, bars_at;
static u32 frames, fps_x10, pk_sent, pk_err;
static int cam_ok;
static const char *cam_err = "";
static int last_bars;
static int zone_y[4];                               /* mean level of the four sides (status) */
static unsigned char zcol[AM_MAXZ][3];              /* zone colours of the last frame (web preview) */
static volatile u64 web_at;                         /* a page looked: keep the camera running for the preview */
static volatile int test_req, test_stop, busy;

/* ---------------- settings ---------------- */

static int num(const char *s, int *v)
{
    int neg = 0, n = 0, d = 0;
    if (*s == '-') { neg = 1; s++; }
    while (*s >= '0' && *s <= '9') { n = n * 10 + (*s++ - '0'); d = 1; if (n > 1000000) return -1; }
    if (*s || !d) return -1;
    *v = neg ? -n : n;
    return 0;
}

static int rng(const char *s, int lo, int hi, int *v)
{
    int x;
    if (num(s, &x) || x < lo || x > hi) return -1;
    *v = x;
    return 0;
}

static int d10(const char *s, int lo, int hi, int *v)    /* "8.3" -> 83 */
{
    int w = 0, f = 0, d = 0;
    while (*s >= '0' && *s <= '9') { w = w * 10 + (*s++ - '0'); d = 1; if (w > 1000) return -1; }
    if (*s == '.') { s++; if (*s >= '0' && *s <= '9') f = *s++ - '0'; while (*s >= '0' && *s <= '9') s++; }
    if (*s || !d) return -1;
    w = w * 10 + f;
    if (w < lo || w > hi) return -1;
    *v = w;
    return 0;
}

static void defaults(void)
{
    am_defaults(&C);
    on = 0; ip_set = 0; port = 21324; timeout_s = 2; fps = 30;
    expo10 = 83; gain10 = 40; wbr = 160; wbb = 150; blc = 64; cam_mode = 0;
    lb_on = 0; lb_delay = 3000; lb_thr = 24;
}

static void change(void) { map_dirty = 1; cfg_dirty = 1; save_at = timer_us() + 2000000; }

/* one setting by name; 0 ok, -1 bad value, -2 unknown name. Used by the shell, the web page (core 1) and MQTT. */
int ambient_set(const char *k, const char *v)
{
    int x;
    if (!strcmp(k, "fps")) { if (rng(v, 1, 60, &x)) return -1; fps = x; }
    else if (!strcmp(k, "timeout")) { if (rng(v, 1, 255, &x)) return -1; timeout_s = x; }
    else if (!strcmp(k, "port")) { if (rng(v, 1, 65535, &x)) return -1; port = x; }
    else if (!strcmp(k, "exposure")) { if (d10(v, 1, 160, &x)) return -1; expo10 = x; camera_ambient_push(); }
    else if (!strcmp(k, "gain")) { if (d10(v, 10, 159, &x)) return -1; gain10 = x; camera_ambient_push(); }
    else if (!strcmp(k, "wbr")) { if (rng(v, 20, 400, &x)) return -1; wbr = x; }
    else if (!strcmp(k, "wbb")) { if (rng(v, 20, 400, &x)) return -1; wbb = x; }
    else if (!strcmp(k, "blc")) { if (rng(v, 0, 200, &x)) return -1; blc = x; }
    else if (!strcmp(k, "mode")) { if (!strcmp(v, "640")) x = 0; else if (!strcmp(v, "1296")) x = 1; else return -1; cam_mode = x; }
    else if (!strcmp(k, "sat")) { if (rng(v, 0, 300, &x)) return -1; C.sat = x; }
    else if (!strcmp(k, "bri")) { if (rng(v, 0, 200, &x)) return -1; C.bri = x; }
    else if (!strcmp(k, "r")) { if (rng(v, 0, 200, &x)) return -1; C.cr = x; }
    else if (!strcmp(k, "g")) { if (rng(v, 0, 200, &x)) return -1; C.cg = x; }
    else if (!strcmp(k, "b")) { if (rng(v, 0, 200, &x)) return -1; C.cb = x; }
    else if (!strcmp(k, "smooth")) { if (rng(v, 0, 100, &x)) return -1; C.smooth = x; }
    else if (!strcmp(k, "black")) { if (rng(v, 0, 60, &x)) return -1; C.black = x; }
    else if (!strcmp(k, "depth")) { if (rng(v, 1, 40, &x)) return -1; C.depth = x; }
    else if (!strcmp(k, "offset")) { if (rng(v, -1000, 1000, &x)) return -1; C.offset = x; }
    else if (!strcmp(k, "letterbox")) { if (!strcmp(v, "on")) lb_on = 1; else if (!strcmp(v, "off")) { lb_on = 0; LB.cur = LB.cand = 0; C.lb_top = C.lb_bot = 0; } else return -1; }
    else if (!strcmp(k, "lb_delay")) { if (rng(v, 0, 60000, &x)) return -1; lb_delay = x; }
    else if (!strcmp(k, "lb_thr")) { if (rng(v, 1, 200, &x)) return -1; lb_thr = x; }
    else return -2;
    change();
    return 0;
}

void ambient_point(int i, int x, int y)                   /* calibration point i (0-7) in 0.01 % of the frame */
{
    if (i < 0 || i > 7) return;
    C.pt[i][0] = x < 0 ? 0 : x > 10000 ? 10000 : x;
    C.pt[i][1] = y < 0 ? 0 : y > 10000 ? 10000 : y;
    change();
}

int ambient_leds_set(int t, int l, int r, int b)
{
    if (t < 0 || l < 0 || r < 0 || b < 0 || t + l + r + b > AM_MAXLED) return -1;
    C.nt = t; C.nl = l; C.nr = r; C.nb = b;
    change();
    return 0;
}

int ambient_zones_set(int t, int l, int r, int b)
{
    if (t < 0 || l < 0 || r < 0 || b < 0 || t + l + r + b > AM_MAXZ) return -1;
    C.zt = t; C.zl = l; C.zr = r; C.zb = b;
    change();
    return 0;
}

void ambient_start_set(int corner, int ccw) { C.start = corner & 3; C.ccw = ccw ? 1 : 0; change(); }

int ambient_ip_set(const char *s)
{
    ip_addr_t a;
    if (!ip4addr_aton(s, ip_2_ip4(&a))) return -1;
    ip_a = ip4_addr_get_u32(ip_2_ip4(&a));
    ip_set = 1;
    change();
    return 0;
}

void ambient_power(int v)
{
    on = v ? 1 : 0;
    if (on) { ST.first = 0; frames = 0; }
    cfg_dirty = 1; save_at = timer_us() + 1000000;
}
int ambient_is_on(void) { return on; }
void ambient_wb_learn(void) { wb_learn = 1; }

/* ---------------- file ---------------- */

static void put_s(char *b, int *n, const char *s) { while (*s) b[(*n)++] = *s++; }
static void put_i(char *b, int *n, int v)
{
    char t[12]; int k = 0;
    if (v < 0) { b[(*n)++] = '-'; v = -v; }
    do { t[k++] = (char)('0' + v % 10); v /= 10; } while (v);
    while (k) b[(*n)++] = t[--k];
}
static void put_d10(char *b, int *n, int v) { put_i(b, n, v / 10); b[(*n)++] = '.'; b[(*n)++] = (char)('0' + v % 10); }
static void put_kv(char *b, int *n, const char *k, int v) { put_s(b, n, k); b[(*n)++] = ' '; put_i(b, n, v); b[(*n)++] = '\n'; }

static int ip_text(char *b, int *n)
{
    u32 a = ip_a;
    for (int i = 0; i < 4; i++) { put_i(b, n, (int)((a >> (8 * i)) & 255)); if (i < 3) b[(*n)++] = '.'; }
    return 0;
}

static int cfg_text(char *b)
{
    int n = 0;
    put_s(b, &n, "state "); put_s(b, &n, on ? "on\n" : "off\n");
    if (ip_set) { put_s(b, &n, "ip "); ip_text(b, &n); b[n++] = '\n'; }
    put_kv(b, &n, "port", port); put_kv(b, &n, "timeout", timeout_s); put_kv(b, &n, "fps", fps);
    put_s(b, &n, "leds "); put_i(b, &n, C.nt); b[n++] = ' '; put_i(b, &n, C.nl); b[n++] = ' '; put_i(b, &n, C.nr); b[n++] = ' '; put_i(b, &n, C.nb); b[n++] = '\n';
    put_s(b, &n, "zones "); put_i(b, &n, C.zt); b[n++] = ' '; put_i(b, &n, C.zl); b[n++] = ' '; put_i(b, &n, C.zr); b[n++] = ' '; put_i(b, &n, C.zb); b[n++] = '\n';
    put_s(b, &n, "start "); put_i(b, &n, C.start); put_s(b, &n, C.ccw ? " ccw\n" : " cw\n");
    put_kv(b, &n, "offset", C.offset); put_kv(b, &n, "depth", C.depth);
    for (int i = 0; i < 8; i++) { put_s(b, &n, "point "); put_i(b, &n, i); b[n++] = ' '; put_i(b, &n, C.pt[i][0]); b[n++] = ' '; put_i(b, &n, C.pt[i][1]); b[n++] = '\n'; }
    put_s(b, &n, "exposure "); put_d10(b, &n, expo10); b[n++] = '\n';
    put_s(b, &n, "gain "); put_d10(b, &n, gain10); b[n++] = '\n';
    put_kv(b, &n, "wbr", wbr); put_kv(b, &n, "wbb", wbb); put_kv(b, &n, "blc", blc);
    put_s(b, &n, "mode "); put_s(b, &n, cam_mode ? "1296\n" : "640\n");
    put_kv(b, &n, "sat", C.sat); put_kv(b, &n, "bri", C.bri); put_kv(b, &n, "r", C.cr); put_kv(b, &n, "g", C.cg); put_kv(b, &n, "b", C.cb);
    put_kv(b, &n, "smooth", C.smooth); put_kv(b, &n, "black", C.black);
    put_s(b, &n, "letterbox "); put_s(b, &n, lb_on ? "on\n" : "off\n");
    put_kv(b, &n, "lb_delay", lb_delay); put_kv(b, &n, "lb_thr", lb_thr);
    b[n] = 0;
    return n;
}

static void save(void)
{
    char b[1200]; int n = cfg_text(b);
    if (!fat_mounted() || fat_write_file("/AMBIENT.TXT", b, (u32)n)) kprintf("(ambient: not saved - no SD card or write error)\n");
}

static void load(void)
{
    struct fat_file f; char b[1400];
    if (!fat_mounted() || fat_open("/AMBIENT.TXT", &f) || f.is_dir) return;
    int n = fat_read(&f, b, sizeof(b) - 1);
    if (n <= 0) return;
    b[n] = 0;
    for (char *l = b; *l; ) {
        char *e = l; while (*e && *e != '\n' && *e != '\r') e++;
        char sv = *e; *e = 0;
        char *w[6]; int nw = 0;
        for (char *p = l; *p && nw < 6; ) {
            while (*p == ' ' || *p == '\t') *p++ = 0;
            if (!*p) break;
            w[nw++] = p;
            while (*p && *p != ' ' && *p != '\t') p++;
        }
        int a, bb, c, d;
        if (nw >= 2) {
            if (!strcmp(w[0], "state")) on = !strcmp(w[1], "on");
            else if (!strcmp(w[0], "ip")) ambient_ip_set(w[1]);
            else if (!strcmp(w[0], "leds") && nw >= 5 && !num(w[1], &a) && !num(w[2], &bb) && !num(w[3], &c) && !num(w[4], &d)) ambient_leds_set(a, bb, c, d);
            else if (!strcmp(w[0], "zones") && nw >= 5 && !num(w[1], &a) && !num(w[2], &bb) && !num(w[3], &c) && !num(w[4], &d)) ambient_zones_set(a, bb, c, d);
            else if (!strcmp(w[0], "start") && nw >= 3 && !num(w[1], &a)) ambient_start_set(a, !strcmp(w[2], "ccw"));
            else if (!strcmp(w[0], "point") && nw >= 4 && !num(w[1], &a) && !num(w[2], &bb) && !num(w[3], &c)) ambient_point(a, bb, c);
            else ambient_set(w[0], w[1]);
        }
        *e = sv; l = *e ? e + 1 : e; while (*l == '\n' || *l == '\r') l++;
    }
    cfg_dirty = 0; save_at = 0;
}

void ambient_boot(void)
{
    defaults();
    load();
    if (on) kprintf("Ambilight: on (%d LEDs, WLED %s)\n", C.nt + C.nl + C.nr + C.nb, ip_set ? "set" : "address missing - 'ambient ip <address>'");
}

/* ---------------- camera side (core 0) ---------------- */

int ambient_cam_wanted(void) { return on || (web_at && timer_us() - web_at < 10000000ULL); }
void ambient_cam_params(int *mode, int *e, int *g, int *r, int *b) { *mode = cam_mode; *e = expo10; *g = gain10; *r = wbr; *b = wbb; }
int ambient_cam_due(u64 now) { return now - last_proc >= 1000000ULL / (u32)(fps > 0 ? fps : 30); }
void ambient_cam_status(int ok, const char *err) { cam_ok = ok; cam_err = err ? err : ""; if (!ok) frames = 0; }

struct rawctx { const u16 *f; int W, H, off[4], blc; };

/* a pixel of the small frame (one 2x2 Bayer square per pixel): the mean of 2x2 squares = 4x4 sensor pixels */
static void fetch(void *ctx, int x, int y, int *rgb)
{
    const struct rawctx *c = ctx;
    int sx = x * 2, sy = y * 2;
    if (sx > c->W - 4) sx = c->W - 4;
    if (sy > c->H - 4) sy = c->H - 4;
    if (sx < 0) sx = 0;
    if (sy < 0) sy = 0;
    int b = 0, g = 0, r = 0;
    for (int j = 0; j < 4; j += 2) for (int i = 0; i < 4; i += 2) {
        const u16 *q = c->f + (sy + j) * c->W + sx + i;
        b += q[c->off[0]]; g += q[c->off[1]] + q[c->off[2]]; r += q[c->off[3]];
    }
    int k = c->blc;
    b = b / 4 - k; g = g / 8 - k; r = r / 4 - k;
    rgb[0] = r < 0 ? 0 : r > 1023 ? 1023 : r;
    rgb[1] = g < 0 ? 0 : g > 1023 ? 1023 : g;
    rgb[2] = b < 0 ? 0 : b > 1023 ? 1023 : b;
}

void ambient_cam_frame(const u16 *raw, int w, int h, const int off[4])
{
    u64 t0 = timer_us();
    struct rawctx cx = { raw, w, h, { off[0], off[1], off[2], off[3] }, blc };
    int sw = w / 2, sh = h / 2;
    if (map_dirty || !map_ok || sw != map_w || sh != map_h) {
        map_dirty = 0;
        map_ok = am_build(&M, &C, sw, sh) == 0;
        map_w = sw; map_h = sh;
    }
    if (!map_ok) return;
    if (lb_on && t0 >= bars_at) {                       /* black bars of films: look twice a second */
        bars_at = t0 + 500000;
        last_bars = am_detect_bars(&C, fetch, &cx, sw, sh, lb_thr);
        int was = LB.cur;
        int cur = am_lb_update(&LB, last_bars, (u32)(t0 / 1000), (u32)lb_delay);
        if (cur != was) { C.lb_top = C.lb_bot = cur; map_dirty = 1; }
    }
    int zc[AM_MAXZ][3];
    unsigned char zr[AM_MAXZ][3];
    am_sample(&M, fetch, &cx, zc);
    if (wb_learn) {                                     /* white balance from a grey / white picture on the TV */
        long long sr = 0, sg = 0, sb = 0;
        for (int z = 0; z < M.nz; z++) { sr += zc[z][0]; sg += zc[z][1]; sb += zc[z][2]; }
        if (sr > 1000 && sb > 1000 && sg > 1000) {
            wbr = (int)(sg * 100 / sr); wbb = (int)(sg * 100 / sb);
            if (wbr < 20) wbr = 20; if (wbr > 400) wbr = 400;
            if (wbb < 20) wbb = 20; if (wbb > 400) wbb = 400;
            wb_learn = 0; camera_ambient_push(); change();
        }
    }
    for (int z = 0; z < M.nz; z++) {
        int r = zc[z][0] * wbr / 100, b = zc[z][2] * wbb / 100;
        zc[z][0] = r > 16383 ? 16383 : r; zc[z][2] = b > 16383 ? 16383 : b;
    }
    am_step(&ST, &C, &M, zc, zr);
    memcpy(zcol, zr, (size_t)M.nz * 3);
    for (int s = 0; s < 4; s++) {                       /* mean level per side (status) */
        int sum = 0;
        for (int z = 0; z < M.zn[s]; z++) sum += (zr[M.zbase[s] + z][0] + zr[M.zbase[s] + z][1] + zr[M.zbase[s] + z][2]) / 3;
        zone_y[s] = M.zn[s] ? sum / M.zn[s] : 0;
    }
    static unsigned char tmp[AM_MAXLED * 3];
    am_leds(&M, zr, tmp);
    __atomic_add_fetch(&seq, 1, __ATOMIC_ACQ_REL);      /* odd = being written */
    memcpy(leds, tmp, (size_t)M.nleds * 3);
    leds_n = M.nleds;
    __atomic_add_fetch(&seq, 1, __ATOMIC_ACQ_REL);
    u64 now = timer_us();
    frame_at = now;
    calc_us = now - t0;
    if (last_proc) { u32 d = (u32)(now - last_proc); if (d) fps_x10 = (fps_x10 * 7 + 10000000u / d) / 8; }
    last_proc = now;
    frames++;
}

/* for the web page: the zone colours of the last frame as 0xRRGGBB per LED (core 1 reads, no lock needed for a preview) */
int ambient_led_colours(unsigned char *out, int max)
{
    u32 s;
    int n;
    do {
        s = __atomic_load_n(&seq, __ATOMIC_ACQUIRE);
        n = leds_n < max ? leds_n : max;
        memcpy(out, leds, (size_t)n * 3);
    } while ((s & 1) || s != __atomic_load_n(&seq, __ATOMIC_ACQUIRE));
    return n;
}

/* ---------------- core 1: UDP to WLED ---------------- */

static struct udp_pcb *pcb;

void ambient_poll1(int net_up)
{
    if (!(on || testing)) return;
    if (!ip_set || !net_up) return;
    u64 now = timer_us();
    static u64 last_tx;
    static u32 last_seq;
    const unsigned char *src;
    static unsigned char snap[AM_MAXLED * 3];
    int n;
    if (testing) {
        if (now - last_tx < 50000) return;
        memcpy(snap, tleds, (size_t)tleds_n * 3); n = tleds_n;
    } else {
        if (!cam_ok || now - frame_at > 1500000ULL) return;        /* no fresh picture: stay silent, WLED times out */
        u32 s = __atomic_load_n(&seq, __ATOMIC_ACQUIRE);
        if (s & 1) return;
        if (s == last_seq && now - last_tx < 500000) return;        /* unchanged: one packet every 0.5 s keeps WLED in realtime mode */
        if (now - last_tx < 1000000ULL / (u32)(fps > 0 ? fps : 30)) return;
        n = leds_n;
        memcpy(snap, leds, (size_t)n * 3);
        if (s != __atomic_load_n(&seq, __ATOMIC_ACQUIRE)) return;   /* torn: next time */
        last_seq = s;
    }
    src = snap;
    if (n <= 0) return;
    if (!pcb) { pcb = udp_new(); if (!pcb) { pk_err++; return; } }
    last_tx = now;
    static unsigned char pk[1500];
    ip_addr_t a;
    ip_addr_set_ip4_u32(&a, ip_a);
    int next = 0, len;
    while ((len = am_dnrgb(pk, sizeof pk, timeout_s, src, n, &next)) > 0) {
        struct pbuf *p = pbuf_alloc(PBUF_TRANSPORT, (u16_t)len, PBUF_RAM);
        if (!p) { pk_err++; return; }
        memcpy(p->payload, pk, (size_t)len);
        if (udp_sendto(pcb, p, &a, (u16_t)port) == ERR_OK) pk_sent++; else pk_err++;
        pbuf_free(p);
    }
}

/* ---------------- core 0: saving + test ---------------- */

static void run_test(void);
void ambient_poll(void)
{
    if (cfg_dirty && save_at && timer_us() >= save_at) { cfg_dirty = 0; save_at = 0; save(); }
    if (test_req && !busy && !io_held()) { test_req = 0; busy = 1; run_test(); busy = 0; }
}

void ambient_test_request(int start) { if (start) test_req = 1; else { test_req = 0; test_stop = 1; } }

static void test_fill(unsigned char *d, int n, int side, int r, int g, int b)
{
    for (int i = 0; i < n; i++) {
        int lit = side < 0 ? 0 : M.ls[i] == side;
        d[i * 3] = (unsigned char)(lit ? r : 0); d[i * 3 + 1] = (unsigned char)(lit ? g : 0); d[i * 3 + 2] = (unsigned char)(lit ? b : 0);
    }
}

static int wait_ms(int ms)                              /* 1 = a key stops the test */
{
    u64 end = timer_us() + (u64)ms * 1000;
    while (timer_us() < end) { if (con_break() || test_stop) { test_stop = 0; return 1; } }
    return 0;
}

static void run_test(void)
{
    test_stop = 0;
    if (!ip_set) { kprintf("set the WLED address first: ambient ip <address>\n"); return; }
    if (am_build(&M, &C, 320, 240)) { kprintf("bad LED / zone numbers\n"); return; }
    int n = M.nleds;
    if (n <= 0) { kprintf("no LEDs: ambient leds <top> <left> <right> <bottom>\n"); return; }
    tleds_n = n;
    static const char *nm[4] = { "top", "right", "bottom", "left" };
    static const int col[4][3] = { {255,0,0}, {0,255,0}, {0,0,255}, {255,180,0} };
    kprintf("test: %d LEDs to WLED - each side in turn (top red, right green, bottom blue, left yellow), then a running white LED. Any key stops.\n", n);
    testing = 1;
    for (int s = 0; s < 4; s++) {
        int cnt = 0; for (int i = 0; i < n; i++) if (M.ls[i] == s) cnt++;
        test_fill(tleds, n, s, col[s][0], col[s][1], col[s][2]);
        kprintf("  %s: %d LEDs\n", nm[s], cnt);
        if (wait_ms(1500)) goto out;
    }
    for (int i = 0; i < n; i++) {
        test_fill(tleds, n, -1, 0, 0, 0);
        tleds[i * 3] = tleds[i * 3 + 1] = tleds[i * 3 + 2] = 255;
        if (wait_ms(40)) goto out;
    }
out:
    test_fill(tleds, n, -1, 0, 0, 0);
    wait_ms(300);                                       /* let the black frame go out */
    testing = 0;
    map_dirty = 1;
    kprintf("test done\n");
}

/* ---------------- web / status ---------------- */

static const char hexd[] = "0123456789abcdef";
static void put_hex3(char *b, int *n, const unsigned char *c) { for (int i = 0; i < 3; i++) { b[(*n)++] = hexd[c[i] >> 4]; b[(*n)++] = hexd[c[i] & 15]; } }
static void jkv(char *b, int *n, const char *k, int v) { b[(*n)++] = ','; b[(*n)++] = '"'; put_s(b, n, k); put_s(b, n, "\":"); put_i(b, n, v); }

void ambient_info(char *b, int max)                      /* one line for the /status page */
{
    int n = 0;
    if (!on) { put_s(b, &n, "'ambient on'"); b[n] = 0; return; }
    put_i(b, &n, (int)(fps_x10 / 10)); put_s(b, &n, " fps, ");
    put_s(b, &n, cam_ok ? "camera ok" : *cam_err ? cam_err : "camera starting");
    if (!ip_set) put_s(b, &n, ", WLED address missing");
    if (n > max - 1) n = max - 1;
    b[n] = 0;
}

int ambient_json(char *b, int max)
{
    web_at = timer_us();
    int n = 0;
    if (max < 2600) { b[0] = 0; return 0; }
    put_s(b, &n, "{\"on\":"); put_s(b, &n, on ? "true" : "false");
    put_s(b, &n, ",\"camera\":\""); put_s(b, &n, camera_ambient_running() ? (cam_ok ? "running" : "starting") : (*cam_err ? cam_err : "not running")); put_s(b, &n, "\"");
    put_s(b, &n, ",\"testing\":"); put_s(b, &n, testing ? "true" : "false");
    put_s(b, &n, ",\"ip\":\""); if (ip_set) ip_text(b, &n); put_s(b, &n, "\"");
    jkv(b, &n, "port", port); jkv(b, &n, "timeout", timeout_s); jkv(b, &n, "fps", fps);
    jkv(b, &n, "fps_now", (int)fps_x10); jkv(b, &n, "calc_us", (int)calc_us); jkv(b, &n, "sent", (int)pk_sent); jkv(b, &n, "errors", (int)pk_err);
    jkv(b, &n, "nt", C.nt); jkv(b, &n, "nl", C.nl); jkv(b, &n, "nr", C.nr); jkv(b, &n, "nb", C.nb);
    jkv(b, &n, "zt", C.zt); jkv(b, &n, "zl", C.zl); jkv(b, &n, "zr", C.zr); jkv(b, &n, "zb", C.zb);
    jkv(b, &n, "start", C.start); jkv(b, &n, "ccw", C.ccw); jkv(b, &n, "offset", C.offset); jkv(b, &n, "depth", C.depth);
    jkv(b, &n, "sat", C.sat); jkv(b, &n, "bri", C.bri); jkv(b, &n, "r", C.cr); jkv(b, &n, "g", C.cg); jkv(b, &n, "b", C.cb);
    jkv(b, &n, "smooth", C.smooth); jkv(b, &n, "black", C.black);
    jkv(b, &n, "letterbox", lb_on); jkv(b, &n, "lb_delay", lb_delay); jkv(b, &n, "lb_thr", lb_thr); jkv(b, &n, "bars", LB.cur);
    jkv(b, &n, "exposure10", expo10); jkv(b, &n, "gain10", gain10); jkv(b, &n, "wbr", wbr); jkv(b, &n, "wbb", wbb); jkv(b, &n, "blc", blc); jkv(b, &n, "mode", cam_mode);
    put_s(b, &n, ",\"pts\":[");
    for (int i = 0; i < 8; i++) { if (i) b[n++] = ','; put_i(b, &n, C.pt[i][0]); b[n++] = ','; put_i(b, &n, C.pt[i][1]); }
    b[n++] = ']';
    int nz = map_ok ? M.nz : 0;
    if (nz > 0 && n + nz * 20 + 400 < max) {            /* centre of every zone in the picture + its colour */
        put_s(b, &n, ",\"zpts\":[");
        for (int z = 0; z < nz; z++) {
            if (z) b[n++] = ',';
            put_i(b, &n, M.sx[z * AM_SAMP + 4] * 10000 / (map_w > 1 ? map_w - 1 : 1)); b[n++] = ',';
            put_i(b, &n, M.sy[z * AM_SAMP + 4] * 10000 / (map_h > 1 ? map_h - 1 : 1));
        }
        put_s(b, &n, "],\"zcol\":\"");
        for (int z = 0; z < nz; z++) put_hex3(b, &n, zcol[z]);
        b[n++] = '"';
    }
    static unsigned char lc[AM_MAXLED * 3];
    int nl = ambient_led_colours(lc, AM_MAXLED);
    if (nl > 0 && n + 100 * 6 + 60 < max) {             /* the strip, at most 100 samples */
        int step = (nl + 99) / 100, cnt = 0;
        put_s(b, &n, ",\"leds\":"); put_i(b, &n, nl); put_s(b, &n, ",\"lcol\":\"");
        for (int i = 0; i < nl && cnt < 100; i += step, cnt++) put_hex3(b, &n, lc + i * 3);
        b[n++] = '"';
    }
    b[n++] = '}'; b[n++] = '\n'; b[n] = 0;
    return n;
}

/* ---------------- MQTT / Home Assistant (core 1 calls these from mqtt.c) ---------------- */

static int mq_on = -1, mq_bri = -1;                       /* last published */

void ambient_mqtt_resend(void) { mq_on = mq_bri = -1; }

/* <base>/set/ambient: ON / OFF / 1 / 0 ; <base>/set/ambient/brightness: 0-100 (percent of the picture's own brightness) */
void ambient_mqtt_cmd(int brightness, const char *p, int plen)
{
    char t[12]; int n = 0;
    while (n < plen && n < 11 && p[n] > ' ') { t[n] = p[n]; n++; }
    t[n] = 0;
    if (brightness) { ambient_set("bri", t); return; }
    if (!strcmp(t, "ON") || !strcmp(t, "on") || !strcmp(t, "1")) ambient_power(1);
    else if (!strcmp(t, "OFF") || !strcmp(t, "off") || !strcmp(t, "0")) ambient_power(0);
}

/* one changed value per call: <base>/ambient/state ON|OFF, <base>/ambient/brightness N (both retained) */
int ambient_mqtt_next(char *sub, int smax, char *pl, int pmax)
{
    if (smax < 24 || pmax < 8) return 0;
    int v = on ? 1 : 0, br = C.bri > 100 ? 100 : C.bri;
    const char *a;
    if (v != mq_on) { mq_on = v; a = "ambient/state"; int i = 0; while (a[i]) { sub[i] = a[i]; i++; } sub[i] = 0; const char *t = v ? "ON" : "OFF"; for (i = 0; t[i]; i++) pl[i] = t[i]; pl[i] = 0; return 1; }
    if (br != mq_bri) {
        mq_bri = br; a = "ambient/brightness"; int i = 0; while (a[i]) { sub[i] = a[i]; i++; } sub[i] = 0;
        int n = 0; put_i(pl, &n, br); pl[n] = 0; return 1;
    }
    return 0;
}

/* ---------------- shell ---------------- */

static void status(void)
{
    char ipb[20]; int n = 0;
    if (ip_set) { ip_text(ipb, &n); } else { const char *x = "(not set)"; while (*x) ipb[n++] = *x++; }
    ipb[n] = 0;
    kprintf("Ambilight: %s, WLED %s:%d, timeout %d s, target %d fps\n", on ? "ON" : "off", ipb, port, timeout_s, fps);
    kprintf("  LEDs top %d left %d right %d bottom %d (%d), strip starts at %s %s, offset %d\n", C.nt, C.nl, C.nr, C.nb, C.nt + C.nl + C.nr + C.nb,
            C.start == 0 ? "top left" : C.start == 1 ? "top right" : C.start == 2 ? "bottom right" : "bottom left", C.ccw ? "ccw" : "cw", C.offset);
    kprintf("  zones top %d left %d right %d bottom %d, depth %d %%\n", C.zt, C.zl, C.zr, C.zb, C.depth);
    kprintf("  camera: %s%s%s; mode %s, exposure %d.%d ms, gain %d.%d, white balance R %d %% B %d %%, black level %d\n",
            camera_ambient_running() ? "running" : "not running", *cam_err ? " - " : "", cam_err, cam_mode ? "1296x972" : "640x480",
            expo10 / 10, expo10 % 10, gain10 / 10, gain10 % 10, wbr, wbb, blc);
    kprintf("  now: %u.%u frames/s, calculation %u us, packets sent %u, send errors %u%s\n", fps_x10 / 10, fps_x10 % 10, (u32)calc_us, pk_sent, pk_err,
            on && !cam_ok ? " (nothing is sent: no camera picture)" : "");
    kprintf("  colour: saturation %d %%, brightness %d %%, R %d %% G %d %% B %d %%, smoothing %d, black threshold %d\n", C.sat, C.bri, C.cr, C.cg, C.cb, C.smooth, C.black);
    kprintf("  letterbox %s (found %d per mille, used %d)\n", lb_on ? "on" : "off", last_bars, LB.cur);
    kprintf("  calibration points (0.01 %% of the picture, clockwise from the top left corner, middles between):\n   ");
    for (int i = 0; i < 8; i++) kprintf(" %d:%d,%d", i, C.pt[i][0], C.pt[i][1]);
    kprintf("\n  'ambient on|off', 'ip', 'leds', 'zones', 'start', 'test', 'cal', 'wb', 'set <key> <value>' (fps timeout port exposure gain wbr wbb blc mode sat bri r g b smooth black depth offset letterbox lb_delay lb_thr)\n");
}

void ambient_cmd(int argc, char **argv)
{
    const char *a = argc > 1 ? argv[1] : "";
    int x, y, z, w;
    if (!*a || !strcmp(a, "status")) { status(); return; }
    if (!strcmp(a, "on")) {
        if (!ip_set) kprintf("(the WLED address is not set yet: ambient ip <address>)\n");
        ambient_power(1); kprintf("Ambilight on\n"); return;
    }
    if (!strcmp(a, "off")) { ambient_power(0); kprintf("Ambilight off - WLED returns to normal after %d s\n", timeout_s); return; }
    if (!strcmp(a, "ip") && argc > 2) { if (ambient_ip_set(argv[2])) kprintf("bad address\n"); else kprintf("WLED address set\n"); return; }
    if (!strcmp(a, "leds") && argc > 5) {
        if (num(argv[2], &x) || num(argv[3], &y) || num(argv[4], &z) || num(argv[5], &w) || ambient_leds_set(x, y, z, w)) kprintf("ambient leds <top> <left> <right> <bottom> (total at most %d)\n", AM_MAXLED);
        else kprintf("LEDs set\n");
        return;
    }
    if (!strcmp(a, "zones") && argc > 5) {
        if (num(argv[2], &x) || num(argv[3], &y) || num(argv[4], &z) || num(argv[5], &w) || ambient_zones_set(x, y, z, w)) kprintf("ambient zones <top> <left> <right> <bottom> (total at most %d)\n", AM_MAXZ);
        else kprintf("zones set\n");
        return;
    }
    if (!strcmp(a, "start") && argc > 3) {
        int c = !strcmp(argv[2], "tl") ? 0 : !strcmp(argv[2], "tr") ? 1 : !strcmp(argv[2], "br") ? 2 : !strcmp(argv[2], "bl") ? 3 : -1;
        if (c < 0 && (num(argv[2], &c) || c < 0 || c > 3)) c = -1;
        if (c < 0 || (strcmp(argv[3], "cw") && strcmp(argv[3], "ccw"))) { kprintf("ambient start <tl|tr|br|bl> <cw|ccw> (the corner where the strip starts, and its direction seen from the front)\n"); return; }
        ambient_start_set(c, !strcmp(argv[3], "ccw")); kprintf("start set\n");
        return;
    }
    if (!strcmp(a, "cal") && argc > 4) {
        if (num(argv[2], &x) || num(argv[3], &y) || num(argv[4], &z) || x < 0 || x > 7) { kprintf("ambient cal <0-7> <x> <y> (0.01 %% of the picture; 0 TL, 1 top middle, 2 TR, 3 right middle, 4 BR, 5 bottom middle, 6 BL, 7 left middle)\n"); return; }
        ambient_point(x, y, z); kprintf("point %d set\n", x);
        return;
    }
    if (!strcmp(a, "wb")) { wb_learn = 1; kprintf("show a white or grey picture on the TV: the white balance is taken from the next frame\n"); return; }
    if (!strcmp(a, "test")) { if (busy) return; busy = 1; run_test(); busy = 0; return; }
    if (!strcmp(a, "set") && argc > 3) {
        int r = ambient_set(argv[2], argv[3]);
        kprintf(r == 0 ? "ok\n" : r == -1 ? "bad value\n" : "unknown key\n");
        return;
    }
    kprintf("ambient [status] | on | off | ip <address> | leds <t> <l> <r> <b> | zones <t> <l> <r> <b> | start <tl|tr|br|bl> <cw|ccw> | cal <n> <x> <y> | wb | test | set <key> <value>\n");
}
