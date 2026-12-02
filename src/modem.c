/*
 * GSM / LTE modem for the alarm (0.144): SIM800L (2G) or SIMCom A7670 / SIM7600 (LTE) on the mini UART
 * (GPIO14 = Pi TX -> modem RX, pin 8; GPIO15 = Pi RX <- modem TX, pin 10), 9600 baud, standard AT commands
 * (3GPP 27.005 / 27.007) that both families understand:
 *   ATE0  AT+CMEE=2  ATI  AT+CPIN?  AT+CMGF=1  AT+CSCS="GSM"  AT+CNMI=2,1,0,0,0  AT+CLIP=1  AT+COPS=3,0
 *   AT+CSQ  AT+CREG?  AT+COPS?  AT+CMGS="<n>" (> text Ctrl+Z)  +CMTI -> AT+CMGR=<i> + AT+CMGD=<i>  ATD<n>;  ATH
 * SIM800 finds the speed by itself (auto-baud); a modem that does not answer at 9600 is tried at 115200 and
 * set to 9600 with AT+IPR=9600 + AT&W (A7670 / SIM7600 start at 115200).
 *
 * Why 9600: the mini UART has an 8-byte receive FIFO; at 9600 that is 8 ms, long enough for core 1, which empties
 * it into a ring (modem_rx_pump from io_poll_all). Core 0 (modem_poll from con_trygetc) does the AT dialogue as a
 * state machine - it never waits, so the alarm keeps running while an SMS goes out (up to a minute).
 *
 * What it does: SMS to the numbers in /MODEM.TXT on alarm / arm / disarm (each can be off), calls them one by one
 * in an alarm (stopped by a disarm), and takes SMS commands from those numbers only: ARM <code>, HOME <code>,
 * DISARM <code>, STATUS, HELP (answered by SMS). The modem's own power (3.4-4.4 V, 2 A peaks) must NOT come from the Pi.
 */
#include "kernel.h"
#include "sd.h"

#define MAXNUM 5

static void scopy(char *d, const char *s, int max) { int i = 0; for (; s && s[i] && i < max - 1; i++) d[i] = s[i]; d[i] = 0; }
static const char *strrchr_(const char *s, char c) { const char *r = 0; for (; *s; s++) if (*s == c) r = s; return r; }
#define strrchr strrchr_
#define RXSZ 2048

static int on, ready, loaded;
static char nums[MAXNUM][20];
static int nn;
static char pin[12];
static int sms_alarm = 1, sms_arm = 1, sms_disarm = 1, do_call = 1, cmds = 1;

/* status */
static char model[40], oper[28], lasterr[48];
static int csq = 99, reg = -1, sim = 0, baud = 9600, probes, misses;
static u32 sent_ok, sent_fail, got_in, calls;

/* core 1 -> core 0 ring */
static u8 rx[RXSZ];
static volatile int rxh, rxt;

void modem_rx_pump(void)
{
    if (!on) return;
    for (int i = 0; i < 64; i++) {
        int c = uart_modem_getc();
        if (c < 0) break;
        int h = rxh, n = (h + 1) % RXSZ;
        if (n == rxt) break;                              /* full: drop */
        rx[h] = (u8)c;
        __atomic_store_n(&rxh, n, __ATOMIC_RELEASE);
    }
}

static int rx_get(void)
{
    if (!io_core_active()) modem_rx_pump();
    if (rxt == __atomic_load_n(&rxh, __ATOMIC_ACQUIRE)) return -1;
    int c = rx[rxt];
    __atomic_store_n(&rxt, (rxt + 1) % RXSZ, __ATOMIC_RELEASE);
    return c;
}

static void tx(const char *s) { for (; *s; s++) uart_modem_putc((u8)*s); }

/* ---------------- jobs ---------------- */

enum { J_AT, J_SMS, J_DIAL, J_READ };
enum { P_NONE, P_PROBE, P_ATI, P_CPIN, P_CSQ, P_CREG, P_COPS, P_READ, P_RAW, P_IPR, P_CEREG, P_GPSPWR, P_GPS, P_LAST };
/* 0.158 LTE modules (owner's A7670E): the packet side registers on its own (+CEREG) - on an LTE-only cell +CREG can
 * stay 0 / 2 while the module is on the network. reg = the better of the two; a modem without CEREG (SIM800) is asked once. */
static int creg = -1, ereg = -1, no_cereg;

/* 0.158 GPS / GNSS of the LTE module: AT+CGNSSPWR=1 (A7670; older SIM7600: AT+CGPS=1), then every 5 s AT+CGNSSINFO
 * (AT+CGPSINFO). The answer is found by its N|S and E|W fields, so both layouts work:
 *   +CGNSSINFO: 3,14,,00,00,4827.123456,N,01706.123456,E,021226,101500.00,150.0,0.0,,1.2,0.9,0.8,08
 *   +CGPSINFO: 4827.123456,N,01706.123456,E,021226,101500.0,150.0,0.0,
 * latitude / longitude come as ddmm.mmmmmm (or plain degrees on some firmware: told by the digits before the point). */
static int gps_on, gps_state, gps_old, gps_bad;           /* state 0 = not powered yet, 1 = running; old = the CGPS commands */
static volatile u8 gk;
static int g_fix, g_sats, g_alt_dm, g_kmh10;              /* under gk: core 1 (MQTT, web) reads */
static long g_lat, g_lon;                                 /* micro degrees */
static u64 g_fix_us, g_unix, g_set_us;
static u32 g_fixes;
static volatile int g_mq;                                 /* a new position for MQTT */
static u64 next_gps;
static void GL(void) { while (__atomic_test_and_set(&gk, __ATOMIC_ACQUIRE)) ; }
static void GU(void) { __atomic_clear(&gk, __ATOMIC_RELEASE); }
struct job { u8 type, purpose; char a[24]; char text[164]; int ms; };
#define NJ 16
static struct job jq[NJ];
static int jh, jt;
static int jlk;
static void jlock(void) { while (__atomic_test_and_set(&jlk, __ATOMIC_ACQUIRE)) ; }
static void junlock(void) { __atomic_clear(&jlk, __ATOMIC_RELEASE); }

static int push(int type, int purpose, const char *a, const char *text, int ms)
{
    jlock();
    int n = (jh + 1) % NJ, r = -1;
    if (n != jt) {
        struct job *j = &jq[jh];
        memset(j, 0, sizeof(*j));
        j->type = (u8)type; j->purpose = (u8)purpose; j->ms = ms;
        if (a) scopy(j->a, a, sizeof(j->a));
        if (text) scopy(j->text, text, sizeof(j->text));
        jh = n; r = 0;
    }
    junlock();
    return r;
}
static int at(const char *c, int purpose, int ms) { return push(J_AT, purpose, c, 0, ms); }

/* the job being run */
static struct job cur;
static int busy, phase;                                   /* phase: J_SMS 1 = waiting for '>', 2 = for OK */
static u64 deadline;
static char rbuf[4][140];                                 /* lines collected for the current job */
static int rn;
static char rd_from[24];

/* calls in an alarm */
static int call_idx = -1;
static u64 call_next, hang_at;

/* ---------------- config ---------------- */

static int digits_tail_same(const char *a, const char *b)   /* the last 9 digits are the same (+421 / 0 prefixes) */
{
    char x[24], y[24]; int nx = 0, ny = 0;
    for (; *a && nx < 23; a++) if (*a >= '0' && *a <= '9') x[nx++] = *a;
    for (; *b && ny < 23; b++) if (*b >= '0' && *b <= '9') y[ny++] = *b;
    if (nx < 6 || ny < 6) return 0;
    int k = nx < ny ? nx : ny; if (k > 9) k = 9;
    for (int i = 1; i <= k; i++) if (x[nx - i] != y[ny - i]) return 0;
    return 1;
}

static int is_space(char c) { return c == ' ' || c == '\t' || c == '\r'; }

static void load(void)
{
    loaded = 1;
    struct fat_file f;
    static char b[1024];
    if (!fat_mounted() || fat_open("/MODEM.TXT", &f) || f.is_dir) return;
    int n = fat_read(&f, b, sizeof(b) - 1);
    if (n <= 0) return;
    b[n] = 0;
    nn = 0;
    for (char *p = b; *p; ) {
        char *l = p; while (*p && *p != '\n') p++; if (*p) *p++ = 0;
        while (is_space(*l)) l++;
        char *v = l; while (*v && !is_space(*v)) v++;
        if (*v) { *v++ = 0; while (is_space(*v)) v++; }
        char *e = v + strlen(v); while (e > v && is_space(e[-1])) *--e = 0;
        int yes = !strcmp(v, "on") || !strcmp(v, "1");
        if (!strcmp(l, "state")) on = yes;
        else if (!strcmp(l, "number") && *v && nn < MAXNUM) scopy(nums[nn++], v, sizeof(nums[0]));
        else if (!strcmp(l, "pin")) scopy(pin, strcmp(v, "none") ? v : "", sizeof(pin));
        else if (!strcmp(l, "sms_alarm")) sms_alarm = yes;
        else if (!strcmp(l, "sms_arm")) sms_arm = yes;
        else if (!strcmp(l, "sms_disarm")) sms_disarm = yes;
        else if (!strcmp(l, "call")) do_call = yes;
        else if (!strcmp(l, "commands")) cmds = yes;
        else if (!strcmp(l, "gps")) gps_on = yes;
    }
}

static int save(void)
{
    static char b[1024];
    int n = 0;
    #define P(s) do { const char *s_ = (s); while (*s_ && n < (int)sizeof(b) - 1) b[n++] = *s_++; } while (0)
    #define ONOFF(k, v) do { P(k); P((v) ? " on\r\n" : " off\r\n"); } while (0)
    P("# RoboOS GSM/LTE modem (shell 'modem'): SIM800L / A7670 / SIM7600 on GPIO14/15 (pins 8/10)\r\n");
    ONOFF("state", on);
    for (int i = 0; i < nn; i++) { P("number "); P(nums[i]); P("\r\n"); }
    P("pin "); P(pin[0] ? pin : "none"); P("\r\n");
    ONOFF("sms_alarm", sms_alarm); ONOFF("sms_arm", sms_arm); ONOFF("sms_disarm", sms_disarm);
    ONOFF("call", do_call); ONOFF("commands", cmds); ONOFF("gps", gps_on);
    #undef P
    #undef ONOFF
    b[n] = 0;
    return fat_mounted() ? fat_write_file("/MODEM.TXT", b, (u32)n) : -1;
}

/* ---------------- start / stop ---------------- */

static void start(void)
{
    jlock(); jh = jt = 0; junlock();
    busy = 0; ready = 0; probes = 0; misses = 0; baud = 9600; creg = ereg = -1; no_cereg = 0;
    gps_state = 0; gps_old = 0; gps_bad = 0; next_gps = 0;
    model[0] = oper[0] = lasterr[0] = 0; csq = 99; reg = -1; sim = 0;
    rxh = rxt = 0;
    uart_modem_open(9600);
    at("AT", P_PROBE, 600);
}

static void stop(void)
{
    if (!uart_modem_owned()) return;
    uart_modem_close();
    ready = 0;
}

void modem_boot(void)
{
    load();
    if (!on) return;
    kprintf("modem: on GPIO14/15 (pins 8 TX / 10 RX), 9600 baud - the serial console is off now ('modem off' gives it back)\n");
    start();
}

static void init_cmds(void)                               /* after the first OK */
{
    at("ATE0", P_NONE, 1000);
    at("AT+CMEE=2", P_NONE, 1000);
    at("ATI", P_ATI, 1000);
    at("AT+CPIN?", P_CPIN, 5000);
}

static void after_sim(void)
{
    at("AT+CMGF=1", P_NONE, 2000);
    at("AT+CSCS=\"GSM\"", P_NONE, 2000);
    at("AT+CNMI=2,1,0,0,0", P_NONE, 2000);
    at("AT+CLIP=1", P_NONE, 2000);
    at("AT+COPS=3,0", P_NONE, 2000);
    at("AT+CMGD=1,4", P_NONE, 10000);                     /* old messages out (a stale DISARM must not run now) */
    at("AT+CSQ", P_CSQ, 2000);
    at("AT+CREG?", P_CREG, 2000);
    if (!no_cereg) at("AT+CEREG?", P_CEREG, 2000);
    at("AT+COPS?", P_COPS, 10000);
    ready = 1;
}

/* ---------------- GPS (0.158) ---------------- */

static void gps_show(void);

/* "4827.123456" (ddmm.mmmmmm) or "48.452058" (degrees) -> micro degrees */
static long gps_deg(const char *s, int ddmm)
{
    long ip = 0, fp = 0; int fd = 0;
    while (*s >= '0' && *s <= '9') ip = ip * 10 + (*s++ - '0');
    if (*s == '.') for (s++; *s >= '0' && *s <= '9' && fd < 6; s++, fd++) fp = fp * 10 + (*s - '0');
    while (fd++ < 6) fp *= 10;
    if (!ddmm) return ip * 1000000 + fp;
    return (ip / 100) * 1000000 + ((ip % 100) * 1000000 + fp) / 60;
}
static int gps_num10(const char *s)                      /* "150.4" -> 1504 */
{
    int v = 0, neg = *s == '-';
    if (neg) s++;
    while (*s >= '0' && *s <= '9' && v < 10000000) v = v * 10 + (*s++ - '0');
    v *= 10;
    if (*s == '.' && s[1] >= '0' && s[1] <= '9') v += s[1] - '0';
    return neg ? -v : v;
}
static u64 gps_unix(const char *d, const char *t)        /* ddmmyy + hhmmss -> Unix seconds, 0 = not usable */
{
    for (int i = 0; i < 6; i++) if (d[i] < '0' || d[i] > '9' || t[i] < '0' || t[i] > '9') return 0;
    int dd = (d[0] - '0') * 10 + d[1] - '0', mo = (d[2] - '0') * 10 + d[3] - '0', y = 2000 + (d[4] - '0') * 10 + d[5] - '0';
    int hh = (t[0] - '0') * 10 + t[1] - '0', mi = (t[2] - '0') * 10 + t[3] - '0', ss = (t[4] - '0') * 10 + t[5] - '0';
    if (y < 2024 || mo < 1 || mo > 12 || dd < 1 || dd > 31 || hh > 23 || mi > 59 || ss > 60) return 0;
    y -= mo <= 2;                                         /* days from civil (H. Hinnant) */
    long era = y / 400, yoe = y - era * 400, doy = (153 * (mo + (mo > 2 ? -3 : 9)) + 2) / 5 + dd - 1;
    long doe = yoe * 365 + yoe / 4 - yoe / 100 + doy, days = era * 146097 + doe - 719468;
    return (u64)days * 86400 + (u64)(hh * 3600 + mi * 60 + ss);
}

static void gps_line(const char *l)
{
    char b[140], *f[22];
    int nf = 0, n = 0;
    while (*l == ' ') l++;
    for (; l[n] && n < (int)sizeof(b) - 1; n++) b[n] = l[n];
    b[n] = 0;
    f[nf++] = b;
    for (char *p = b; *p && nf < 22; p++) if (*p == ',') { *p = 0; f[nf++] = p + 1; }
    int k = -1;
    for (int i = 0; i + 3 < nf; i++)
        if (f[i][0] >= '0' && f[i][0] <= '9' && (f[i + 1][0] == 'N' || f[i + 1][0] == 'S') && !f[i + 1][1] &&
            f[i + 2][0] >= '0' && f[i + 2][0] <= '9' && (f[i + 3][0] == 'E' || f[i + 3][0] == 'W') && !f[i + 3][1]) { k = i; break; }
    int sats = 0;
    if (k >= 4) for (int i = 1; i < k && i < 4; i++) { int v = 0; for (const char *s = f[i]; *s >= '0' && *s <= '9'; s++) v = v * 10 + (*s - '0'); sats += v; }
    if (k < 0) { GL(); g_fix = 0; if (sats) g_sats = sats; GU(); return; }   /* no fix yet: all fields empty */
    int id = 0; while (f[k][id] >= '0' && f[k][id] <= '9') id++;
    int ddmm = id >= 3;                                   /* 4827.1 = ddmm, 48.45 = degrees */
    long la = gps_deg(f[k], ddmm), lo = gps_deg(f[k + 2], ddmm);
    if (f[k + 1][0] == 'S') la = -la;
    if (f[k + 3][0] == 'W') lo = -lo;
    if (la > 90000000 || la < -90000000 || lo > 180000000 || lo < -180000000 || (!la && !lo)) return;
    u64 ux = k + 5 < nf ? gps_unix(f[k + 4], f[k + 5]) : 0;
    int alt = k + 6 < nf ? gps_num10(f[k + 6]) : 0;
    int kmh = k + 7 < nf ? gps_num10(f[k + 7]) * 1852 / 1000 : 0;   /* knots -> km/h */
    u64 t = timer_us();
    GL();
    long dla = la - g_lat, dlo = lo - g_lon;
    if (dla < 0) dla = -dla;
    if (dlo < 0) dlo = -dlo;
    int moved = !g_fix_us || dla > 200 || dlo > 300;      /* about 20 m */
    g_lat = la; g_lon = lo; g_alt_dm = alt; g_kmh10 = kmh; g_unix = ux; g_fix_us = t;
    if (sats) g_sats = sats;
    if (!g_fix) kprintf("\n[GPS] position found ('gps')\n");
    g_fix = 1; g_fixes++;
    static u64 mq_at;
    if (moved || t - mq_at > 60000000) { g_mq = 1; mq_at = t; }
    GU();
    /* the clock: GPS time when nothing better set it (NTP and DCF77 win), at most once an hour */
    int how = clock_how();
    if (ux && how != 1 && how != 4 && (!g_set_us || t - g_set_us > 3600000000ULL)) {
        u64 now = clock_now();
        if (!now || how != 5 || now + 2 < ux || now > ux + 2) { clock_set_time(ux, 5); g_set_us = t; }
    }
}

static int gps_put(char *o, int n, int max, long micro)  /* -17.106543 */
{
    char t[16]; int k = 0;
    if (micro < 0) { if (n < max - 1) o[n++] = '-'; micro = -micro; }
    long ip = micro / 1000000, fp = micro % 1000000;
    do t[k++] = (char)('0' + ip % 10); while ((ip /= 10));
    while (k && n < max - 1) o[n++] = t[--k];
    if (n < max - 1) o[n++] = '.';
    for (long d = 100000; d && n < max - 1; d /= 10) o[n++] = (char)('0' + fp / d % 10);
    o[n] = 0;
    return n;
}

/* any core: 1 = a fix not older than 60 s; lat / lon micro degrees */
int modem_gps(long *lat, long *lon, int *alt_dm, int *kmh10, int *sats, int *age_s)
{
    GL();
    int ok = g_fix && g_fix_us && timer_us() - g_fix_us < 60000000;
    if (lat) *lat = g_lat;
    if (lon) *lon = g_lon;
    if (alt_dm) *alt_dm = g_alt_dm;
    if (kmh10) *kmh10 = g_kmh10;
    if (sats) *sats = g_sats;
    if (age_s) *age_s = g_fix_us ? (int)((timer_us() - g_fix_us) / 1000000) : -1;
    GU();
    return ok;
}
int modem_gps_on(void) { return on && gps_on && !gps_bad; }

/* a link for an SMS: https://maps.google.com/?q=48.452058,17.106543 ; 0 = no position */
int modem_gps_link(char *o, int max)
{
    long la, lo;
    if (!modem_gps(&la, &lo, 0, 0, 0, 0) || max < 60) { if (max) o[0] = 0; return 0; }
    int n = 0;
    for (const char *s = "https://maps.google.com/?q="; *s; s++) o[n++] = *s;
    n = gps_put(o, n, max, la); o[n++] = ','; n = gps_put(o, n, max, lo);
    return n;
}

/* {"latitude":48.452058,"longitude":17.106543,"altitude":150.4,"speed":0.0,"satellites":14,"age":2,"fix":true} */
int modem_gps_json(char *o, int max)
{
    long la, lo; int alt, kmh, sats, age, n = 0;
    int ok = modem_gps(&la, &lo, &alt, &kmh, &sats, &age);
    #define GJ(s) do { const char *s_ = (s); while (*s_ && n < max - 1) o[n++] = *s_++; } while (0)
    #define GN(v) do { char t_[12]; int k_ = 0; long v_ = (v); if (v_ < 0) { GJ("-"); v_ = -v_; } do t_[k_++] = (char)('0' + v_ % 10); while ((v_ /= 10)); while (k_ && n < max - 1) o[n++] = t_[--k_]; } while (0)
    GJ("{\"fix\":"); GJ(ok ? "true" : "false");
    if (age >= 0) {
        GJ(",\"latitude\":"); n = gps_put(o, n, max, la); GJ(",\"longitude\":"); n = gps_put(o, n, max, lo);
        GJ(",\"altitude\":"); GN(alt / 10); GJ("."); GN((alt < 0 ? -alt : alt) % 10);
        GJ(",\"speed\":"); GN(kmh / 10); GJ("."); GN(kmh % 10);
        GJ(",\"age\":"); GN(age);
    }
    GJ(",\"satellites\":"); GN(sats); GJ(",\"gps_accuracy\":15}");
    #undef GJ
    #undef GN
    o[n] = 0;
    return n;
}

/* core 1 (mqtt.c): the next position to publish as <base>/gps */
int modem_gps_mqtt_next(char *sub, int smax, char *pl, int pmax, int *retain)
{
    if (!g_mq || smax < 4 || pmax < 160) return 0;
    g_mq = 0;
    sub[0] = 'g'; sub[1] = 'p'; sub[2] = 's'; sub[3] = 0;
    modem_gps_json(pl, pmax);
    *retain = 1;
    return 1;
}
void modem_gps_resend(void) { if (g_fix_us) g_mq = 1; }

/* ---------------- what the modem says ---------------- */

static void sms_in(const char *from, const char *text);

static void job_end(int ok)
{
    busy = 0;
    if (cur.type == J_SMS) {
        if (ok) sent_ok++; else sent_fail++;
        if (!ok) kprintf("\n[MODEM] SMS to %s NOT sent: %s\n", cur.a, lasterr[0] ? lasterr : "no answer");
        return;
    }
    if (cur.type == J_DIAL) {
        if (ok) { hang_at = timer_us() + 25000000; calls++; }
        else call_next = timer_us() + 3000000;
        return;
    }
    if (!ok) {
        if (cur.purpose == P_PROBE) {                     /* nobody at 9600: try 115200 once */
            if (++probes == 3) { baud = 115200; uart_modem_baud(115200); }
            if (probes == 6) { baud = 9600; uart_modem_baud(9600); probes = 0;
                               scopy(lasterr, "the modem does not answer (wires? power?)", sizeof(lasterr)); }
            at("AT", P_PROBE, 600);
        } else if (cur.purpose == P_CSQ || cur.purpose == P_CREG) {
            if (++misses >= 3) { kprintf("\n[MODEM] no answer - starting again\n"); misses = 0; start(); }
        } else if (cur.purpose == P_CEREG) { no_cereg = 1; ereg = -1; lasterr[0] = 0;   /* a 2G modem: no such command */
        } else if (cur.purpose == P_GPSPWR) {
            if (!gps_old) { gps_old = 1; next_gps = 0; }   /* no CGNSSPWR: the SIM7600 way */
            else { gps_bad = 1; kprintf("\n[MODEM] this modem has no GPS (no AT+CGNSSPWR / AT+CGPS)\n"); }
            lasterr[0] = 0;
        } else if (cur.purpose == P_GPS) { lasterr[0] = 0;
        } else if (cur.purpose == P_RAW) kprintf("[MODEM] %s\n", lasterr[0] ? lasterr : "no answer");
        return;
    }
    misses = 0;
    switch (cur.purpose) {
    case P_PROBE:
        if (baud != 9600) {                               /* an LTE module at 115200: switch it to 9600 for good */
            at("AT+IPR=9600", P_IPR, 1000);
            return;
        }
        lasterr[0] = 0;
        init_cmds();
        break;
    case P_IPR:
        baud = 9600;
        uart_modem_baud(9600);                            /* the modem changes speed after the OK */
        at("AT+IPREX=9600", P_NONE, 1000);                /* SIMCom LTE (A7670 / SIM7600): this one is kept over a power cycle */
        at("AT&W", P_NONE, 1000);
        at("AT", P_PROBE, 600);
        break;
    case P_GPSPWR: gps_state = 1; break;
    case P_GPS:
        for (int i = 0; i < rn; i++) if (!strncmp(rbuf[i], "+CGNSSINFO:", 11) || !strncmp(rbuf[i], "+CGPSINFO:", 10)) gps_line(strchr(rbuf[i], ':') + 1);
        break;
    case P_ATI:
        for (int i = 0; i < rn; i++) if (rbuf[i][0] && strcmp(rbuf[i], "ATI")) { scopy(model, rbuf[i], sizeof(model)); break; }
        break;
    case P_CPIN:
        sim = 0;
        for (int i = 0; i < rn; i++) {
            if (strstr(rbuf[i], "READY")) sim = 1;
            else if (strstr(rbuf[i], "SIM PIN")) sim = 2;
        }
        if (sim == 2 && pin[0]) {
            char c[24] = "AT+CPIN=\""; int n = 9;
            for (const char *p = pin; *p && n < 20; p++) c[n++] = *p;
            c[n++] = '"'; c[n] = 0;
            at(c, P_NONE, 5000);
            at("AT+CPIN?", P_CPIN, 5000);
        } else if (sim == 1) after_sim();
        else scopy(lasterr, sim == 2 ? "the SIM wants a PIN ('modem pin <pin>')" : "no SIM card?", sizeof(lasterr));
        break;
    case P_CSQ:
        for (int i = 0; i < rn; i++) if (!strncmp(rbuf[i], "+CSQ:", 5)) {
            int v = 0; const char *p = rbuf[i] + 5; while (*p == ' ') p++;
            while (*p >= '0' && *p <= '9') v = v * 10 + (*p++ - '0');
            csq = v;
        }
        break;
    case P_CREG:
    case P_CEREG:
        for (int i = 0; i < rn; i++) if (!strncmp(rbuf[i], "+CREG:", 6) || !strncmp(rbuf[i], "+CEREG:", 7)) {
            const char *p = strchr(rbuf[i], ',');
            if (p) { if (rbuf[i][2] == 'E') ereg = p[1] - '0'; else creg = p[1] - '0'; }
        }
        reg = (creg == 1 || creg == 5) ? creg : (ereg == 1 || ereg == 5) ? ereg : creg >= 0 ? creg : ereg;
        break;
    case P_COPS:
        for (int i = 0; i < rn; i++) if (!strncmp(rbuf[i], "+COPS:", 6)) {
            const char *q = strchr(rbuf[i], '"');
            if (q) { int n = 0; for (q++; *q && *q != '"' && n < (int)sizeof(oper) - 1; q++) oper[n++] = *q; oper[n] = 0; }
            else oper[0] = 0;
        }
        break;
    case P_READ:
        if (rd_from[0] && rn > 1) sms_in(rd_from, rbuf[1]);
        break;
    case P_RAW:
        kprintf("OK\n");
        break;
    }
}

static void line(const char *l)
{
    if (!l[0]) return;
    /* unsolicited */
    if (!strncmp(l, "+CMTI:", 6)) {                       /* +CMTI: "SM",3 */
        const char *c = strrchr(l, ',');
        if (c) {
            char a[24] = "AT+CMGR="; int n = 8;
            for (c++; *c >= '0' && *c <= '9' && n < 20; c++) a[n++] = *c;
            a[n] = 0;
            push(J_READ, P_READ, a, 0, 5000);
        }
        return;
    }
    if (!strcmp(l, "RING") || !strncmp(l, "+CLIP:", 6) || !strcmp(l, "Call Ready") || !strcmp(l, "SMS Ready")
        || (!strncmp(l, "+CPIN: READY", 12) && !busy)) return;
    if (!busy) return;
    if (cur.purpose == P_RAW && strcmp(l, "OK")) kprintf("%s\n", l);
    if (!strcmp(l, "OK")) {
        if (cur.type == J_SMS && phase == 1) return;
        if (cur.type == J_READ) {                         /* read -> delete it from the SIM */
            char d[24] = "AT+CMGD="; scopy(d + 8, cur.a + 8, 16);
            job_end(1);
            at(d, P_NONE, 5000);
            return;
        }
        job_end(1);
        return;
    }
    if (!strcmp(l, "ERROR") || !strncmp(l, "+CMS ERROR", 10) || !strncmp(l, "+CME ERROR", 10)) {
        scopy(lasterr, l, sizeof(lasterr));
        job_end(0);
        return;
    }
    if (cur.type == J_DIAL && (!strcmp(l, "NO CARRIER") || !strcmp(l, "BUSY") || !strcmp(l, "NO ANSWER") || !strcmp(l, "NO DIALTONE"))) {
        scopy(lasterr, l, sizeof(lasterr));
        job_end(0);
        return;
    }
    if (cur.type == J_READ && !strncmp(l, "+CMGR:", 6)) {   /* +CMGR: "REC UNREAD","+421900...","","26/11/27,..." */
        rd_from[0] = 0;
        const char *q = strchr(l, ',');
        if (q && q[1] == '"') { int n = 0; for (q += 2; *q && *q != '"' && n < 23; q++) rd_from[n++] = *q; rd_from[n] = 0; }
    }
    if (rn < 4) scopy(rbuf[rn++], l, sizeof(rbuf[0]));
}

/* ---------------- incoming SMS commands ---------------- */

static void sms_in(const char *from, const char *text)
{
    got_in++;
    int known = 0;
    for (int i = 0; i < nn; i++) if (digits_tail_same(nums[i], from)) known = 1;
    kprintf("\n[MODEM] SMS from %s%s: %s\n", from, known ? "" : " (not in the list - ignored)", text);
    if (!known || !cmds) return;
    char reply[160];
    char w0[8]; int wn = 0;
    for (const char *p = text; *p == ' '; p++) text = p + 1;
    for (const char *p = text; *p && *p != ' ' && wn < 7; p++) w0[wn++] = *p >= 'a' && *p <= 'z' ? (char)(*p - 32) : *p;
    w0[wn] = 0;
    if (!strcmp(w0, "GPS") || !strcmp(w0, "WHERE") || !strcmp(w0, "POLOHA") || !strcmp(w0, "KDE")) {   /* 0.158 */
        if (!modem_gps_link(reply, sizeof(reply))) {
            int sats = 0; modem_gps(0, 0, 0, 0, &sats, 0);
            scopy(reply, !gps_on ? "RoboOS: GPS is off ('gps on')" : gps_bad ? "RoboOS: this modem has no GPS" : sats ? "RoboOS: no GPS position yet (satellites in view)" : "RoboOS: no GPS position yet (antenna? sky?)", sizeof(reply));
        }
        push(J_SMS, P_NONE, from, reply, 60000);
        return;
    }
    alarm_sms_cmd(text, from, reply, sizeof(reply));
    push(J_SMS, P_NONE, from, reply, 60000);
}

/* ---------------- the loop (core 0) ---------------- */

static char lb[160];
static int ll;
static u64 next_check;

static void start_job(void)
{
    jlock();
    if (jt == jh) { junlock(); return; }
    cur = jq[jt];
    jt = (jt + 1) % NJ;
    junlock();
    busy = 1; rn = 0; phase = 0;
    deadline = timer_us() + (u64)cur.ms * 1000;
    if (cur.type == J_SMS) {
        tx("AT+CMGS=\""); tx(cur.a); tx("\"\r");
        phase = 1;
        deadline = timer_us() + 5000000;
    } else if (cur.type == J_DIAL) {
        tx("ATD"); tx(cur.a); tx(";\r");
        deadline = timer_us() + 20000000;
    } else {
        tx(cur.a); tx("\r");
    }
}

void modem_poll(void)
{
    static int in;
    if (!loaded) load();
    if (!on || in) return;
    in = 1;
    int c;
    while ((c = rx_get()) >= 0) {
        if (c == '\r') continue;
        if (c == '\n') { lb[ll] = 0; line(lb); ll = 0; continue; }
        if (ll < (int)sizeof(lb) - 1) lb[ll++] = (char)c;
        if (busy && cur.type == J_SMS && phase == 1 && ll >= 1 && lb[0] == '>') {   /* the text prompt */
            ll = 0;
            char t[164]; int n = 0;
            for (const char *p = cur.text; *p && n < 160; p++) t[n++] = (*p >= 32 && *p < 127) ? *p : '?';
            t[n] = 0;
            tx(t);
            uart_modem_putc(0x1A);                        /* Ctrl+Z = send */
            phase = 2;
            deadline = timer_us() + 60000000;
        }
    }
    u64 t = timer_us();
    if (busy && t > deadline) {
        if (cur.type == J_SMS && phase == 1) uart_modem_putc(0x1B);   /* Esc: leave the text prompt */
        scopy(lasterr, "timeout", sizeof(lasterr));
        job_end(0);
    }
    if (!busy) start_job();
    if (ready && t >= next_check) {                       /* signal + network every 30 s */
        next_check = t + 30000000;
        at("AT+CSQ", P_CSQ, 2000);
        at("AT+CREG?", P_CREG, 2000);
        if (!no_cereg) at("AT+CEREG?", P_CEREG, 2000);
        at("AT+COPS?", P_COPS, 10000);
    }
    if (ready && gps_on && !gps_bad && t >= next_gps) {    /* 0.158: GPS - power it once, then ask every 5 s */
        next_gps = t + 5000000;
        if (!gps_state) at(gps_old ? "AT+CGPS=1" : "AT+CGNSSPWR=1", P_GPSPWR, 10000);
        else at(gps_old ? "AT+CGPSINFO" : "AT+CGNSSINFO", P_GPS, 3000);
    }
    /* calls in an alarm: one number after the other, 25 s each */
    if (hang_at && t >= hang_at) { hang_at = 0; at("ATH", P_NONE, 5000); call_next = t + 3000000; }
    if (call_idx >= 0 && !hang_at && t >= call_next && !busy) {
        if (call_idx >= nn) call_idx = -1;
        else { push(J_DIAL, P_NONE, nums[call_idx++], 0, 20000); call_next = ~0ULL; }
    }
    in = 0;
}

/* from alarm.c (any core): an event to report */
void modem_event(int kind, const char *text)
{
    if (!on || !nn) return;
    if ((kind == 1 && !sms_alarm) || (kind == 2 && !sms_arm) || (kind == 3 && !sms_disarm)) {
        if (kind == 3) { call_idx = -1; if (hang_at) hang_at = 1; }
        if (!(kind == 1 && do_call)) return;
    }
    char m[160]; int n = 0;
    const char *nm = net_name();
    for (const char *p = nm; *p && n < 20; p++) m[n++] = *p;
    u64 now = clock_now();
    if (now) { char tb[32]; clock_format(tb, now, 0); m[n++] = ' '; for (int i = 11; i < 16 && tb[i]; i++) m[n++] = tb[i]; }
    m[n++] = ':'; m[n++] = ' ';
    for (const char *p = text; *p && n < 159; p++) m[n++] = *p;
    m[n] = 0;
    if (kind == 1 && n < 100) { char lk[64]; if (modem_gps_link(lk, sizeof(lk))) { m[n++] = ' '; for (const char *p = lk; *p && n < 159; p++) m[n++] = *p; m[n] = 0; } }   /* 0.158: where */
    if ((kind == 1 && sms_alarm) || (kind == 2 && sms_arm) || (kind == 3 && sms_disarm) || kind == 4)
        for (int i = 0; i < nn; i++) push(J_SMS, P_NONE, nums[i], m, 60000);
    if (kind == 1 && do_call) { call_idx = 0; call_next = timer_us() + 2000000; }
    if (kind == 3) { call_idx = -1; if (hang_at) hang_at = 1; }   /* disarmed: stop calling, hang up now */
}

int modem_info(char *b, int max)
{
    if (!loaded) load();
    if (!on) { scopy(b, "off", max); return 0; }
    char t[160]; int n = 0;
    #define A(s) do { const char *s_ = (s); while (*s_ && n < (int)sizeof(t) - 1) t[n++] = *s_++; } while (0)
    A(ready ? "ready" : "starting");
    if (oper[0]) { A(", "); A(oper); }
    if (csq < 99) { char d[16]; int v = -113 + 2 * csq, k = 0; char r[8]; int x = -v;
        d[k++] = ','; d[k++] = ' '; d[k++] = '-'; int q = 0; do { r[q++] = (char)('0' + x % 10); x /= 10; } while (x);
        while (q) d[k++] = r[--q]; d[k] = 0; A(d); A(" dBm"); }
    if (ereg == 1 || ereg == 5) A(", LTE");
    if (reg == 1) A(", home network"); else if (reg == 5) A(", roaming"); else if (reg == 2) A(", searching");
    else if (reg == 3) A(", REFUSED by the network"); else if (reg == 0) A(", not registered");
    if (lasterr[0]) { A(" - "); A(lasterr); }
    t[n] = 0;
    #undef A
    scopy(b, t, max);
    return 1;
}

/* ---------------- shell ---------------- */

static void show(void)
{
    char b[160];
    modem_info(b, sizeof(b));
    kprintf("modem: %s\n", b);
    if (on) kprintf("  model %s, SIM %s, %u SMS sent, %u failed, %u received, %u calls\n", model[0] ? model : "?",
                    sim == 1 ? "ready" : sim == 2 ? "wants a PIN" : "?", sent_ok, sent_fail, got_in, calls);
    kprintf("  numbers:");
    for (int i = 0; i < nn; i++) kprintf(" %s", nums[i]);
    kprintf("%s\n", nn ? "" : " none ('modem number add +421...')");
    kprintf("  SMS on alarm %s, arm %s, disarm %s; call on alarm %s; SMS commands %s (ARM/HOME/DISARM <code>, STATUS, GPS)\n",
            sms_alarm ? "on" : "off", sms_arm ? "on" : "off", sms_disarm ? "on" : "off", do_call ? "on" : "off", cmds ? "on" : "off");
    if (on && gps_on) gps_show();
    else kprintf("  GPS of an LTE module: 'gps on'\n");
    if (!on) kprintf("  wiring: modem RX <- pin 8 (GPIO14), modem TX -> pin 10 (GPIO15), GND; the modem's own 3.7-4.2 V / 2 A supply\n");
}

static void gps_show(void)
{
    long la, lo; int alt, kmh, sats, age;
    int ok = modem_gps(&la, &lo, &alt, &kmh, &sats, &age);
    if (!on) { kprintf("GPS: the modem is off ('modem on')\n"); return; }
    if (!gps_on) { kprintf("GPS: off ('gps on' - needs an LTE module with GNSS, e.g. A7670E, and its GNSS antenna)\n"); return; }
    if (gps_bad) { kprintf("GPS: this modem has no GPS\n"); return; }
    if (age < 0) { kprintf("GPS: %s, no position yet, satellites %d (the first fix takes 1-5 minutes under open sky)\n", gps_state ? "searching" : "starting", sats); return; }
    char a[20], b[20];
    gps_put(a, 0, sizeof(a), la); gps_put(b, 0, sizeof(b), lo);
    kprintf("GPS: %s%s, %s  altitude %d m, speed %d.%d km/h, satellites %d, %d s ago, %u fixes\n", ok ? "" : "(old) ", a, b, alt / 10, kmh / 10, kmh % 10, sats, age, g_fixes);
    kprintf("     https://maps.google.com/?q=%s,%s\n", a, b);
    if (g_unix) { char tb[32]; clock_format(tb, g_unix + (u64)age, 1); kprintf("     GPS time %s%s\n", tb, clock_how() == 5 ? " (the clock is set from it)" : ""); }
}

void gps_cmd(int argc, char **argv)
{
    if (!loaded) load();
    if (argc > 1 && (!strcmp(argv[1], "on") || !strcmp(argv[1], "off"))) {
        gps_on = argv[1][1] == 'n';
        if (!gps_on && on && gps_state) at(gps_old ? "AT+CGPS=0" : "AT+CGNSSPWR=0", P_NONE, 5000);
        gps_state = 0; gps_bad = 0; next_gps = 0;
        GL(); g_fix = 0; GU();
        kprintf(save() ? "(not saved: no SD card?)\n" : "(saved in /MODEM.TXT)\n");
        if (gps_on && !on) kprintf("the modem itself is off: 'modem on'\n");
    } else if (argc > 1) {
        kprintf("gps            the position (latitude, longitude, altitude, speed, satellites, map link)\n"
                "gps on | off   the GPS / GNSS receiver of the LTE modem (A7670E, SIM7600; needs 'modem on')\n"
                "also: SMS 'GPS' from a listed number -> a map link back; MQTT <base>/gps; GET /api/gps\n");
        return;
    }
    gps_show();
}

void modem_cmd(int argc, char **argv)
{
    if (!loaded) load();
    const char *a = argc > 1 ? argv[1] : "";
    int changed = 0;
    if (!*a) { show(); return; }
    if (!strcmp(a, "on") || !strcmp(a, "off")) {
        int w = a[1] == 'n';
        if (w && !on) { on = 1; start(); kprintf("modem on: the serial console is off now (HDMI + keyboard stay)\n"); }
        else if (!w && on) { on = 0; stop(); kprintf("modem off: the serial console is back\n"); }
        changed = 1;
    } else if (!strcmp(a, "number") && argc > 3) {
        if (!strcmp(argv[2], "add")) {
            if (nn >= MAXNUM) { kprintf("at most %d numbers\n", MAXNUM); return; }
            scopy(nums[nn++], argv[3], sizeof(nums[0]));
        } else if (!strcmp(argv[2], "del")) {
            int k = -1; for (int i = 0; i < nn; i++) if (digits_tail_same(nums[i], argv[3])) k = i;
            if (k < 0) { kprintf("not in the list\n"); return; }
            for (int i = k; i < nn - 1; i++) scopy(nums[i], nums[i + 1], sizeof(nums[0]));
            nn--;
        } else { kprintf("modem number add|del <+421...>\n"); return; }
        changed = 1;
    } else if (!strcmp(a, "pin") && argc > 2) {
        scopy(pin, strcmp(argv[2], "none") ? argv[2] : "", sizeof(pin));
        if (on) start();
        changed = 1;
    } else if (!strcmp(a, "set") && argc > 3) {
        int y = !strcmp(argv[3], "on");
        if (!strcmp(argv[2], "sms_alarm")) sms_alarm = y;
        else if (!strcmp(argv[2], "sms_arm")) sms_arm = y;
        else if (!strcmp(argv[2], "sms_disarm")) sms_disarm = y;
        else if (!strcmp(argv[2], "call")) do_call = y;
        else if (!strcmp(argv[2], "commands")) cmds = y;
        else { kprintf("modem set sms_alarm|sms_arm|sms_disarm|call|commands on|off\n"); return; }
        changed = 1;
    } else if (!strcmp(a, "sms") && argc > 3) {
        if (!on) { kprintf("the modem is off ('modem on')\n"); return; }
        char t[164]; int n = 0;
        for (int i = 3; i < argc && n < 160; i++) { for (const char *s = argv[i]; *s && n < 160; s++) t[n++] = *s; if (i + 1 < argc) t[n++] = ' '; }
        t[n] = 0;
        kprintf(push(J_SMS, P_NONE, argv[2], t, 60000) ? "the queue is full\n" : "queued (see 'modem' for sent / failed)\n");
        return;
    } else if (!strcmp(a, "call") && argc > 2) {
        if (!on) { kprintf("the modem is off ('modem on')\n"); return; }
        push(J_DIAL, P_NONE, argv[2], 0, 20000);
        kprintf("calling %s (hangs up after 25 s; 'modem hangup')\n", argv[2]);
        return;
    } else if (!strcmp(a, "hangup")) {
        call_idx = -1; hang_at = 0; at("ATH", P_NONE, 5000);
        return;
    } else if (!strcmp(a, "at") && argc > 2) {
        if (!on) { kprintf("the modem is off ('modem on')\n"); return; }
        char c[100]; int n = 0;
        for (int i = 2; i < argc && n < 96; i++) { for (const char *s = argv[i]; *s && n < 96; s++) c[n++] = *s; if (i + 1 < argc) c[n++] = ' '; }
        c[n] = 0;
        at(c, P_RAW, 10000);
        u64 end = timer_us() + 11000000;                  /* show the answer here */
        while (timer_us() < end) { modem_poll(); if (!busy && jt == jh) break; if (con_break()) break; }
        return;
    } else {
        kprintf("usage: modem                       status (signal, network, SIM, numbers)\n"
                "       modem on | off              the modem on GPIO14/15 (pins 8 TX, 10 RX) - takes the serial console\n"
                "       modem number add|del <n>    who gets the SMS / calls and may send commands (max %d)\n"
                "       modem pin <pin>|none        the SIM PIN\n"
                "       modem set sms_alarm|sms_arm|sms_disarm|call|commands on|off\n"
                "       modem sms <n> <text>        send an SMS (test)\n"
                "       modem call <n> | hangup     call (test)\n"
                "       modem at <command>          any AT command, the answer is printed\n"
                "  SMS commands from the listed numbers: ARM <code>, HOME <code>, DISARM <code>, STATUS, GPS, HELP\n", MAXNUM);
        return;
    }
    if (changed) kprintf(save() ? "(not saved: no SD card?)\n" : "(saved in /MODEM.TXT)\n");
    show();
}
