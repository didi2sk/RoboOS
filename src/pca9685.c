/*
 * pca9685.c - PCA9685 16-channel 12-bit PWM / servo board on the I2C bus (v0.178).
 *
 * The blue "PCA9685 16 channel servo driver" board: I2C address 0x40 (A0-A5 solder jumpers), 25 MHz oscillator, one
 * frequency for all channels (24-1500 Hz; servos want 50 Hz, LEDs / MOSFETs can use 1000 Hz), servo power on the V+ screw
 * terminal (5-6 V, NOT from the Pi), VCC = 3.3 V logic.
 * A channel is either PWM (duty 0-100 %, e.g. an LED strip behind a MOSFET) or a servo (pulse width in microseconds,
 * umin..umax = the angle range 0..180 degrees, default 500..2500). A servo channel can be "released" (no pulse).
 * /PCA.TXT: state on|off / addr 0x40 / hz 50 / ch <n> pwm|servo <value> <umin> <umax> <name>
 *   value = duty in 0.1 % (pwm) or the pulse in us (servo, 0 = released).
 * The channels come back as they were after a reboot (servos move to the saved position at start - on purpose,
 * 'pca restore off' to start released).
 * Core 0 (shell, con_trygetc poll) does the I2C work; the web page / MQTT (core 1) only change the table under a spinlock.
 */
#ifndef PCA_HOST_TEST
#include "kernel.h"
#include "sd.h"
#endif

#define NCH 16

struct pch { u8 servo; u16 val; u16 umin, umax; char name[16]; };      /* val: pwm 0..1000 (0.1 %), servo us (0 = released) */
static struct pch C[NCH];
static int en, addr = 0x40, hz = 50, restore = 1, present, loaded;
static volatile u32 hw_dirty;               /* channels to write; bit 16 = frequency / init */
static volatile u8 lk;
static u64 save_at, check_at;
static int cfg_dirty;
static volatile int mq_dirty;
static void L(void) { while (__atomic_test_and_set(&lk, __ATOMIC_ACQUIRE)) ; }
static void U(void) { __atomic_clear(&lk, __ATOMIC_RELEASE); }

static void defaults(void)
{
    for (int i = 0; i < NCH; i++) { C[i].servo = 0; C[i].val = 0; C[i].umin = 500; C[i].umax = 2500; C[i].name[0] = 0; }
}

/* ---------------- hardware ---------------- */

static int wr(u8 reg, const u8 *d, int n) { return i2c_write_reg((u8)addr, reg, d, n); }

/* the 12-bit on/off ticks of a channel */
static void ticks(int n, int *on, int *off)
{
    const struct pch *c = &C[n];
    if (c->servo) {
        if (!c->val) { *on = 0; *off = -1; return; }                      /* released */
        u64 t = (u64)c->val * (u64)hz * 4096u / 1000000u;
        if (t < 1) t = 1;
        if (t > 4095) t = 4095;
        *on = (n * 256) & 4095;                                           /* staggered edges = no current spike */
        *off = (*on + (int)t) & 4095;
    } else {
        if (c->val >= 1000) { *on = -1; *off = 0; return; }               /* full on */
        if (c->val == 0) { *on = 0; *off = -1; return; }                  /* full off */
        int t = (int)((u32)c->val * 4096u / 1000u);
        *on = 0; *off = t;
    }
}

static int write_ch(int n)
{
    int on, off;
    u8 b[4];
    ticks(n, &on, &off);
    if (on < 0) { b[0] = 0; b[1] = 0x10; b[2] = 0; b[3] = 0; }            /* full on */
    else if (off < 0) { b[0] = 0; b[1] = 0; b[2] = 0; b[3] = 0x10; }      /* full off */
    else { b[0] = (u8)on; b[1] = (u8)(on >> 8); b[2] = (u8)off; b[3] = (u8)(off >> 8); }
    return wr((u8)(0x06 + 4 * n), b, 4);
}

static int prescale(void)
{
    int p = (int)((25000000u + 2048u * (u32)hz) / (4096u * (u32)hz)) - 1;
    return p < 3 ? 3 : p > 255 ? 255 : p;
}

static int hw_init(void)
{
    u8 v;
    if (i2c_probe((u8)addr)) { present = 0; return -1; }
    v = 0x30; wr(0x00, &v, 1);                       /* sleep, auto increment */
    v = (u8)prescale(); wr(0xFE, &v, 1);
    v = 0x04; wr(0x01, &v, 1);                       /* totem-pole outputs */
    v = 0x20; wr(0x00, &v, 1);                       /* wake up */
    delay_us(1000);
    v = 0xA0; wr(0x00, &v, 1);                       /* restart + auto increment */
    present = 1;
    L(); hw_dirty |= 0xFFFF; U();
    return 0;
}

/* ---------------- config ---------------- */

static void save(void)
{
    static char b[1536];
    int n = 0;
    cfg_dirty = 0;
    #define PS(s) do { for (const char *q = (s); *q && n < (int)sizeof(b) - 2; q++) b[n++] = *q; } while (0)
    #define PI(v) do { char t[12]; int k = 0; u32 x = (u32)(v); do { t[k++] = (char)('0' + x % 10); x /= 10; } while (x); while (k) b[n++] = t[--k]; } while (0)
    L();
    PS(en ? "state on\r\n" : "state off\r\n");
    PS("addr "); PI(addr); PS("\r\nhz "); PI(hz); PS(restore ? "\r\nrestore on\r\n" : "\r\nrestore off\r\n");
    for (int i = 0; i < NCH && n < (int)sizeof(b) - 80; i++) {
        if (!C[i].servo && !C[i].val && C[i].umin == 500 && C[i].umax == 2500 && !C[i].name[0]) continue;
        PS("ch "); PI(i); PS(C[i].servo ? " servo " : " pwm "); PI(C[i].val); PS(" "); PI(C[i].umin); PS(" "); PI(C[i].umax);
        PS(" "); PS(C[i].name); PS("\r\n");
    }
    U();
    if (fat_mounted()) fat_write_file("/PCA.TXT", b, (u32)n);
}

static int num(const char **p)
{
    int v = 0;
    while (**p == ' ') (*p)++;
    while (**p >= '0' && **p <= '9') v = v * 10 + (*(*p)++ - '0');
    return v;
}

static void clean(char *d, const char *s)
{
    int n = 0;
    for (; *s && n < 15; s++) if ((u8)*s >= 32 && (u8)*s < 127 && *s != '"' && *s != '\\') d[n++] = *s;
    d[n] = 0;
}

void pca_boot(void)
{
    static char b[1536];
    struct fat_file f;
    defaults();
    loaded = 1;
    if (!fat_mounted() || fat_open("/PCA.TXT", &f) || f.is_dir) return;
    int n = fat_read(&f, b, sizeof(b) - 1);
    if (n <= 0) return;
    b[n] = 0;
    for (char *p = b; *p; ) {
        char *e = p;
        while (*e && *e != '\n') e++;
        char *nx = *e ? e + 1 : e;
        *e = 0;
        if (e > p && e[-1] == '\r') e[-1] = 0;
        if (!strncmp(p, "state ", 6)) en = !strncmp(p + 6, "on", 2);
        else if (!strncmp(p, "restore ", 8)) restore = !strncmp(p + 8, "on", 2);
        else if (!strncmp(p, "addr ", 5)) { const char *q = p + 5; int a = num(&q); if (a >= 0x08 && a < 0x78) addr = a; }
        else if (!strncmp(p, "hz ", 3)) { const char *q = p + 3; int h = num(&q); if (h >= 24 && h <= 1500) hz = h; }
        else if (!strncmp(p, "ch ", 3)) {
            const char *q = p + 3;
            int i = num(&q);
            while (*q == ' ') q++;
            int sv = !strncmp(q, "servo", 5);
            while (*q && *q != ' ') q++;
            int val = num(&q), lo = num(&q), hi = num(&q);
            while (*q == ' ') q++;
            if (i >= 0 && i < NCH) {
                C[i].servo = (u8)sv;
                C[i].val = (u16)(sv ? (val > 3000 ? 3000 : val) : (val > 1000 ? 1000 : val));
                if (lo >= 100 && hi > lo && hi <= 3000) { C[i].umin = (u16)lo; C[i].umax = (u16)hi; }
                clean(C[i].name, q);
                if (!restore) C[i].val = 0;
            }
        }
        p = nx;
    }
    if (en) hw_init();
}

/* core 0, con_trygetc */
void pca_poll(void)
{
    u64 t = timer_us();
    if (cfg_dirty && t >= save_at && !io_held()) save();
    if (!en || io_held()) return;
    if (!present) {
        if (t >= check_at) { check_at = t + 5000000; hw_init(); }          /* the board may be powered later */
        return;
    }
    u32 d;
    L(); d = hw_dirty; hw_dirty = 0; U();
    for (int i = 0; i < NCH; i++) if (d & (1u << i)) {
        if (write_ch(i)) { present = 0; L(); hw_dirty |= d; U(); return; }   /* the board went away: probe again */
    }
    if (t >= check_at) {                                                    /* every 2 s: still alive and configured? */
        u8 m1 = 0;
        check_at = t + 2000000;
        if (i2c_read_reg((u8)addr, 0x00, &m1, 1) || !(m1 & 0x20) || (m1 & 0x10)) { present = 0; check_at = 0; }
    }
}

/* ---------------- commands (any core) ---------------- */

/* what: "pct" 0-100 (tenths allowed via val10), "angle" 0-180, "us", "off". Returns 0 or an error text. */
const char *pca_set(int ch, const char *what, int val10)
{
    if (ch < 0 || ch >= NCH) return "channel 0-15";
    L();
    struct pch *c = &C[ch];
    const char *e = 0;
    if (!strcmp(what, "off")) c->val = 0;
    else if (!strcmp(what, "pct")) {
        if (val10 < 0 || val10 > 1000) e = "percent 0-100";
        else { c->servo = 0; c->val = (u16)val10; }
    } else if (!strcmp(what, "angle")) {
        if (val10 < 0 || val10 > 1800) e = "angle 0-180";
        else { c->servo = 1; c->val = (u16)(c->umin + (u32)(c->umax - c->umin) * (u32)val10 / 1800u); }
    } else if (!strcmp(what, "us")) {
        if (val10 < 100 || val10 > 3000) e = "pulse 100-3000 us";
        else { c->servo = 1; c->val = (u16)val10; }
    } else e = "unknown";
    if (!e) { hw_dirty |= 1u << ch; mq_dirty |= 1 << ch; cfg_dirty = 1; save_at = timer_us() + 2000000; }
    U();
    return e;
}

const char *pca_config(int ch, int servo, int umin, int umax, const char *name)
{
    if (ch < 0 || ch >= NCH) return "channel 0-15";
    if (umin >= 0 && (umin < 100 || umax <= umin || umax > 3000)) return "range: 100 <= min < max <= 3000 us";
    L();
    struct pch *c = &C[ch];
    if (servo >= 0 && servo != c->servo) { c->servo = (u8)servo; c->val = 0; }
    if (umin >= 0) { c->umin = (u16)umin; c->umax = (u16)umax; }
    if (name) clean(c->name, name);
    hw_dirty |= 1u << ch; cfg_dirty = 1; save_at = timer_us() + 2000000;
    U();
    return 0;
}

const char *pca_global(int enable, int newhz, int newaddr, int rest)
{
    if (newhz >= 0 && (newhz < 24 || newhz > 1500)) return "frequency 24-1500 Hz";
    if (newaddr >= 0 && (newaddr < 0x08 || newaddr > 0x77)) return "address 0x08-0x77";
    L();
    if (newhz >= 0 && newhz != hz) { hz = newhz; present = 0; check_at = 0; }
    if (newaddr >= 0 && newaddr != addr) { addr = newaddr; present = 0; check_at = 0; }
    if (rest >= 0) restore = rest;
    if (enable >= 0) { en = enable; if (en) { present = 0; check_at = 0; } }
    cfg_dirty = 1; save_at = timer_us() + 1000000;
    U();
    return 0;
}

int pca_enabled(void) { return en; }
int pca_present(void) { return en && present; }

int pca_info(char *o, int max)
{
    int n = 0, used = 0;
    for (int i = 0; i < NCH; i++) if (C[i].servo || C[i].val) used++;
    const char *s = "PCA9685 0x";
    for (; *s && n < max - 1; s++) o[n++] = *s;
    o[n++] = "0123456789abcdef"[(addr >> 4) & 15]; o[n++] = "0123456789abcdef"[addr & 15];
    const char *t = present ? ", answering, " : ", NOT answering, ";
    for (; *t && n < max - 24; t++) o[n++] = *t;
    char d[8]; int k = 0; do { d[k++] = (char)('0' + used % 10); used /= 10; } while (used);
    while (k) o[n++] = d[--k];
    const char *u = " channels active";
    for (; *u && n < max - 1; u++) o[n++] = *u;
    o[n] = 0;
    return n;
}

/* ---------------- JSON for the page / API ---------------- */

int pca_json(char *o, int max)
{
    int n = 0;
    #define OS(s) do { for (const char *q = (s); *q && n < max - 1; q++) o[n++] = *q; } while (0)
    #define OI(v) do { char t[12]; int k = 0; u32 x = (u32)(v); do { t[k++] = (char)('0' + x % 10); x /= 10; } while (x); while (k && n < max - 1) o[n++] = t[--k]; } while (0)
    L();
    OS("{\"enabled\":"); OS(en ? "true" : "false");
    OS(",\"present\":"); OS(present ? "true" : "false");
    OS(",\"addr\":"); OI(addr); OS(",\"hz\":"); OI(hz);
    OS(",\"restore\":"); OS(restore ? "true" : "false");
    OS(",\"channels\":[");
    for (int i = 0; i < NCH && n < max - 150; i++) {
        if (i) OS(",");
        OS("{\"ch\":"); OI(i); OS(",\"servo\":"); OS(C[i].servo ? "true" : "false");
        OS(",\"value\":"); OI(C[i].val);
        OS(",\"min\":"); OI(C[i].umin); OS(",\"max\":"); OI(C[i].umax);
        if (C[i].servo) {
            OS(",\"angle10\":"); OI(C[i].val ? (u32)(C[i].val > C[i].umin ? (C[i].val - C[i].umin) * 1800u / (u32)(C[i].umax - C[i].umin) : 0) : 0);
            OS(",\"released\":"); OS(C[i].val ? "false" : "true");
        }
        OS(",\"name\":\""); OS(C[i].name); OS("\"}");
    }
    U();
    OS("]}\n");
    o[n] = 0;
    return n;
}

/* ---------------- MQTT: set/pca/<ch> = 0-100 | ON | OFF | angle:90 | us:1500 ---------------- */

void pca_mqtt_cmd(int ch, const char *p, int plen)
{
    char b[24];
    int n = plen < 23 ? plen : 23;
    for (int i = 0; i < n; i++) b[i] = p[i];
    b[n] = 0;
    if (!strcmp(b, "OFF") || !strcmp(b, "off")) { pca_set(ch, "off", 0); return; }
    if (!strcmp(b, "ON") || !strcmp(b, "on")) { pca_set(ch, "pct", 1000); return; }
    const char *what = "pct";
    const char *q = b;
    if (!strncmp(b, "angle:", 6)) { what = "angle"; q = b + 6; }
    else if (!strncmp(b, "us:", 3)) { what = "us"; q = b + 3; }
    int v = num(&q);
    if (what[0] == 'p') v *= 10; else if (what[0] == 'a') v *= 10;
    pca_set(ch, what, v);
}

/* the retained state of one channel after a change (core 1) */
int pca_mqtt_next(char *sub, int smax, char *pl, int pmax)
{
    int m = mq_dirty;
    if (!m || smax < 24 || pmax < 12) return 0;
    for (int i = 0; i < NCH; i++) if (m & (1 << i)) {
        __atomic_fetch_and(&mq_dirty, ~(1 << i), __ATOMIC_RELAXED);
        int k = 0;
        const char *s = "pca/";
        while (*s) sub[k++] = *s++;
        if (i >= 10) sub[k++] = (char)('0' + i / 10);
        sub[k++] = (char)('0' + i % 10);
        sub[k] = 0;
        int v = C[i].servo ? C[i].val : C[i].val / 10;
        int j = 0;
        char t[8]; int x = 0;
        if (!v) t[x++] = '0';
        while (v) { t[x++] = (char)('0' + v % 10); v /= 10; }
        while (x) pl[j++] = t[--x];
        pl[j] = 0;
        return 1;
    }
    return 0;
}

/* ---------------- shell ---------------- */

static int sn(const char *s, int *v)
{
    if (!*s) return 0;
    int x = 0;
    for (; *s; s++) { if (*s < '0' || *s > '9') return 0; x = x * 10 + (*s - '0'); if (x > 100000) return 0; }
    *v = x;
    return 1;
}

static void show(void)
{
    kprintf("PCA9685: %s, address 0x%x, %d Hz, %s\n", en ? "on" : "off", addr, hz, !en ? "-" : present ? "answering" : "NOT answering (wiring? V+ is only for the servos)");
    for (int i = 0; i < NCH; i++) {
        if (!C[i].servo && !C[i].val && !C[i].name[0]) continue;
        if (C[i].servo) {
            if (!C[i].val) kprintf("  %2d servo released   %s\n", i, C[i].name);
            else kprintf("  %2d servo %4d us (%d deg)  range %d-%d  %s\n", i, C[i].val,
                         C[i].val > C[i].umin ? (int)((C[i].val - C[i].umin) * 180u / (u32)(C[i].umax - C[i].umin)) : 0, C[i].umin, C[i].umax, C[i].name);
        } else kprintf("  %2d pwm   %d.%d %%   %s\n", i, C[i].val / 10, C[i].val % 10, C[i].name);
    }
}

void pca_cmd(int argc, char **argv)
{
    int ch, v;
    const char *e = 0;
    if (argc == 1) { show(); return; }
    if (!strcmp(argv[1], "on") || !strcmp(argv[1], "off")) {
        int on = argv[1][1] == 'n';
        pca_global(on, -1, -1, -1);
        if (on) { hw_init(); }
        show();
        return;
    }
    if (!strcmp(argv[1], "scan")) {
        for (int a = 0x40; a < 0x80; a++) if (!i2c_probe((u8)a)) kprintf("0x%x answers%s\n", a, a == 0x70 ? " (PCA9685 all-call address)" : "");
        return;
    }
    if (!strcmp(argv[1], "hz") && argc > 2 && sn(argv[2], &v)) { e = pca_global(-1, v, -1, -1); if (!e) hw_init(); }
    else if (!strcmp(argv[1], "addr") && argc > 2) {
        const char *s = argv[2];
        if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) { v = 0; for (s += 2; *s; s++) v = v * 16 + (*s <= '9' ? *s - '0' : (*s | 32) - 'a' + 10); }
        else if (!sn(s, &v)) v = -1;
        e = pca_global(-1, -1, v, -1);
        if (!e) hw_init();
    }
    else if (!strcmp(argv[1], "restore") && argc > 2) e = pca_global(-1, -1, -1, !strcmp(argv[2], "on"));
    else if (!strcmp(argv[1], "all") && argc > 2 && !strcmp(argv[2], "off")) { for (int i = 0; i < NCH; i++) pca_set(i, "off", 0); }
    else if (!strcmp(argv[1], "range") && argc > 4 && sn(argv[2], &ch)) { int lo, hi; if (sn(argv[3], &lo) && sn(argv[4], &hi)) e = pca_config(ch, -1, lo, hi, 0); else e = "pca range <ch> <min us> <max us>"; }
    else if (!strcmp(argv[1], "name") && argc > 3 && sn(argv[2], &ch)) e = pca_config(ch, -1, -1, -1, argv[3]);
    else if (!strcmp(argv[1], "servo") && argc > 2 && sn(argv[2], &ch)) {
        if (argc > 3 && !strcmp(argv[3], "off")) e = pca_set(ch, "off", 0);
        else if (argc > 3 && sn(argv[3], &v)) e = pca_set(ch, "angle", v * 10);
        else e = "pca servo <ch> <0-180|off>";
    }
    else if (!strcmp(argv[1], "us") && argc > 3 && sn(argv[2], &ch) && sn(argv[3], &v)) e = pca_set(ch, "us", v);
    else if (sn(argv[1], &ch) && argc > 2) {
        if (!strcmp(argv[2], "off")) e = pca_set(ch, "off", 0);
        else if (!strcmp(argv[2], "on")) e = pca_set(ch, "pct", 1000);
        else if (sn(argv[2], &v)) e = pca_set(ch, "pct", v * 10);
        else e = "pca <ch> <0-100|on|off>";
    }
    else {
        kprintf("pca                       the 16 channels\n"
                "pca on | off              switch the driver (probes the board, I2C 0x40)\n"
                "pca <ch> <0-100|on|off>   PWM duty of channel 0-15 (LED / MOSFET)\n"
                "pca servo <ch> <0-180>    servo angle (pca servo <ch> off = release)\n"
                "pca us <ch> <us>          servo pulse in microseconds\n"
                "pca range <ch> <min> <max> pulse for 0 and 180 degrees (default 500 2500)\n"
                "pca name <ch> <text>      label\n"
                "pca hz <24-1500>          frequency of all channels (servos 50)\n"
                "pca addr <0x40>           I2C address; pca scan = what answers on 0x40-0x77\n"
                "pca all off               all channels off; pca restore on|off\n"
                "web page /pca; MQTT set/pca/<ch> = 0-100, ON, OFF, angle:90, us:1500\n");
        return;
    }
    if (e) kprintf("%s\n", e);
    else if (argc > 1 && strcmp(argv[1], "scan")) { if (!en) kprintf("(the driver is off - 'pca on')\n"); }
}
