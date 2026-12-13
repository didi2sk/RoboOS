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
static int nans[MAXNUM];                                  /* 0.167 per number: 0 = no auto answer, N = answer an incoming call after N s of ringing */
static int ans_max = 300;                                 /* an auto-answered call is hung up after this many s (0 = until the caller hangs up) */
static u64 ans_end;
static int ans_done, ans_auto;
static char pin[12];
static int sms_alarm = 1, sms_arm = 1, sms_disarm = 1, do_call = 1, cmds = 1;
/* 0.164 MQTT side of the modem: topics set/sms set/call set/hangup set/answer set/at in, modem modem/sms modem/call modem/at out */
static int mq_on = 1, mq_sms = 1, mq_call = 1, mq_at, mq_any_sms, mq_any_call = 1, mq_in_any = 1;   /* 0.165: calls may go to any number, SMS only to the list */

/* status */
static char model[40], oper[28], lasterr[48];
static int csq = 99, reg = -1, sim = 0, baud = 9600, probes, misses;
static u32 sent_ok, sent_fail, got_in, calls;

/* core 1 -> core 0 ring */
static u8 rx[RXSZ];
static volatile int rxh, rxt;
static volatile unsigned rx_drops;

void modem_rx_pump(void)
{
    if (!on) return;
    for (int i = 0; i < 64; i++) {
        int c = uart_modem_getc();
        if (c < 0) break;
        int h = rxh, n = (h + 1) % RXSZ;
        if (n == rxt) { rx_drops++; break; }              /* full: drop */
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

void modem_hangup_now(void);
static void tx(const char *s) { for (; *s; s++) uart_modem_putc((u8)*s); }

/* ---------------- jobs ---------------- */

enum { J_AT, J_SMS, J_DIAL, J_READ, J_DATA };
enum { P_NONE, P_PROBE, P_ATI, P_CPIN, P_CSQ, P_CREG, P_COPS, P_READ, P_RAW, P_IPR, P_CEREG, P_GPSPWR, P_GPS, P_MQAT, P_ANS, P_HUP, P_MQDIAL, P_DBAUD, P_DBACK, P_LAST };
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
/* 0.170 data over PPP (ATD*99#): the netdev policy (core 1) asks with modem_data_want(); core 0 dials from modem_poll when
 * the AT queue is idle. dm: 0 command mode, 1 dialing, 2 data mode (core 1 owns the ring and runs PPP), 3 leaving
 * (guard time, +++, ATH). Any queued AT job (SMS, call, GPS ask, status) ends the data session first - the AT port
 * is the same wire - and the netdev side dials again when the queue is empty. */
static char apn[40] = "internet", apn_user[24], apn_pass[24];
static u32 dbaud = 115200;                              /* 0.172: the UART speed while a data call is up (command mode stays at 9600) */
static int probe_esc;                                   /* 0.175: 1/2 = leaving a data mode the modem may still be in (a reboot during a call), then go on probing */
static int dfast;                                       /* the UART and the modem are at dbaud now */
static volatile int dm, dwant, dend;
static u64 dm_at, dm_hold;
static int dm_step;
static u32 dm_dials, dm_fail;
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
/* 0.191: SIMCom LTE modules (A7670E) end a VOICE call only with AT+CHUP (ATH is for data calls), the SIM800 takes both */
static void hangup_cmds(void) { at("AT+CHUP", P_HUP, 5000); at("ATH", P_HUP, 5000); }

/* the job being run */
static struct job cur;
static int busy, phase;                                   /* phase: J_SMS 1 = waiting for '>', 2 = for OK */
static u64 deadline;
static char rbuf[4][140];                                 /* lines collected for the current job */
static int rn;
static char rd_from[24], rd_when[24];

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

static void inbox_load(void);
static void load(void)
{
    loaded = 1;
    inbox_load();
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
        else if (!strcmp(l, "number") && *v && nn < MAXNUM) {          /* number +421... [answer N] */
            int k = 0; char *w = v; while (*w && !is_space(*w)) w++;
            char *rest = w; if (*rest) { *rest++ = 0; while (is_space(*rest)) rest++; }
            if (!strncmp(rest, "answer", 6)) { char *q = rest + 6; while (is_space(*q)) q++; k = 0; while (*q >= '0' && *q <= '9') k = k * 10 + (*q++ - '0'); if (k < 1) k = 3; if (k > 30) k = 30; }
            nans[nn] = k;
            scopy(nums[nn++], v, sizeof(nums[0]));
        }
        else if (!strcmp(l, "answer_max")) { int k = 0; for (const char *q = v; *q >= '0' && *q <= '9'; q++) k = k * 10 + (*q - '0'); ans_max = k > 3600 ? 3600 : k; }
        else if (!strcmp(l, "pin")) scopy(pin, strcmp(v, "none") ? v : "", sizeof(pin));
        else if (!strcmp(l, "sms_alarm")) sms_alarm = yes;
        else if (!strcmp(l, "sms_arm")) sms_arm = yes;
        else if (!strcmp(l, "sms_disarm")) sms_disarm = yes;
        else if (!strcmp(l, "call")) do_call = yes;
        else if (!strcmp(l, "commands")) cmds = yes;
        else if (!strcmp(l, "gps")) gps_on = yes;
        else if (!strcmp(l, "apn") && *v) scopy(apn, v, sizeof(apn));
        else if (!strcmp(l, "speed")) { u32 k = 0; for (const char *q = v; *q >= '0' && *q <= '9'; q++) k = k * 10 + (u32)(*q - '0'); if (k == 9600 || k == 115200 || k == 230400 || k == 460800 || k == 921600) dbaud = k; }
        else if (!strcmp(l, "apn_user")) scopy(apn_user, strcmp(v, "none") ? v : "", sizeof(apn_user));
        else if (!strcmp(l, "apn_pass")) scopy(apn_pass, strcmp(v, "none") ? v : "", sizeof(apn_pass));
        else if (!strcmp(l, "mqtt")) mq_on = yes;
        else if (!strcmp(l, "mqtt_sms")) mq_sms = yes;
        else if (!strcmp(l, "mqtt_call")) mq_call = yes;
        else if (!strcmp(l, "mqtt_at")) mq_at = yes;
        else if (!strcmp(l, "mqtt_any")) { if (yes) mq_any_sms = mq_any_call = 1; }   /* 0.166: 0.164 saved "off" for everyone - that must not close calls */
        else if (!strcmp(l, "mqtt_any_sms")) mq_any_sms = yes;
        else if (!strcmp(l, "mqtt_any_call")) mq_any_call = yes;
        else if (!strcmp(l, "mqtt_in_any")) mq_in_any = yes;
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
    for (int i = 0; i < nn; i++) {
        P("number "); P(nums[i]);
        if (nans[i]) { char d[8]; int k = nans[i], m = 0; if (k >= 10) d[m++] = '0' + k / 10; d[m++] = '0' + k % 10; d[m] = 0; P(" answer "); P(d); }
        P("\r\n");
    }
    { char d[8]; int k = ans_max, m = 0; char r[8]; int rn = 0; do { r[rn++] = '0' + k % 10; k /= 10; } while (k); while (rn) d[m++] = r[--rn]; d[m] = 0; P("answer_max "); P(d); P("\r\n"); }
    P("pin "); P(pin[0] ? pin : "none"); P("\r\n");
    P("apn "); P(apn); P("\r\n");
    { char d[12]; u32 k = dbaud; int m = 0; char t[12]; int tn = 0; do { t[tn++] = (char)('0' + k % 10); k /= 10; } while (k); while (tn) d[m++] = t[--tn]; d[m] = 0; P("speed "); P(d); P("\r\n"); }
    P("apn_user "); P(apn_user[0] ? apn_user : "none"); P("\r\n");
    P("apn_pass "); P(apn_pass[0] ? apn_pass : "none"); P("\r\n");
    ONOFF("sms_alarm", sms_alarm); ONOFF("sms_arm", sms_arm); ONOFF("sms_disarm", sms_disarm);
    ONOFF("call", do_call); ONOFF("commands", cmds); ONOFF("gps", gps_on);
    ONOFF("mqtt", mq_on); ONOFF("mqtt_sms", mq_sms); ONOFF("mqtt_call", mq_call); ONOFF("mqtt_at", mq_at); ONOFF("mqtt_any_sms", mq_any_sms); ONOFF("mqtt_any_call", mq_any_call); ONOFF("mqtt_in_any", mq_in_any);
    #undef P
    #undef ONOFF
    b[n] = 0;
    return fat_mounted() ? fat_write_file("/MODEM.TXT", b, (u32)n) : -1;
}

/* ---------------- start / stop ---------------- */

static void start(void)
{
    jlock(); jh = jt = 0; junlock();
    busy = 0; ready = 0; probes = 0; misses = 0; probe_esc = 0; baud = 9600; creg = ereg = -1; no_cereg = 0;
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
    dm = 0; dend = 0; dwant = 0; dfast = 0; probe_esc = 0;
}

void modem_boot(void)
{
    load();
    if (!on) return;
    kprintf("modem: on GPIO14/15 (pins 8 TX / 10 RX), 9600 baud - the serial console is off now ('modem off' gives it back)\n");
    start();
}

/* ---- 0.170 data call API (netdev.c, core 1) ---- */
void modem_data_want(int w) { dwant = w; }
int  modem_data_state(void) { return dm; }
int  modem_data_pending(void) { return jh != jt; }                          /* an AT job is waiting: the line is needed */
void modem_data_close(void) { dend = 1; }                                  /* PPP is closed: leave data mode (core 0 does the +++) */
const char *modem_apn_user(void) { return apn_user; }
const char *modem_apn_pass(void) { return apn_pass; }
int  modem_data_ready(void) { return on && ready; }
int  ppp_hw_read(void) { modem_rx_pump(); return rx_get(); }   /* 0.172: drain the 8-byte FIFO while a packet is parsed */
void ppp_hw_write(const unsigned char *b, int n)
{
    for (int i = 0; i < n; i++) { uart_modem_putc(b[i]); if ((i & 3) == 3) modem_rx_pump(); }   /* the 8-byte RX FIFO must not overflow meanwhile */
    modem_rx_pump();
}
unsigned long long ppp_hw_us(void) { return timer_us(); }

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

/* ---------------- 0.164 MQTT: events out (core 0 makes them, core 1 publishes), commands in (core 1) ---------------- */

struct mev { char sub[20]; u8 retain; char pl[440]; };
#define NEV 8
static struct mev evq[NEV];
static int evh, evt;
static volatile u8 evlk;
static int cs, cs_in, cs_known;                           /* call state: 0 idle 1 ringing 2 dialing 3 active */
static char cs_num[24];
static u64 ring_last, ring_pub_at, cs_since;
static int mq_hang_s = 60;
static volatile int st_resend;

static void ELK(void) { while (__atomic_test_and_set(&evlk, __ATOMIC_ACQUIRE)) ; }
static void EUN(void) { __atomic_clear(&evlk, __ATOMIC_RELEASE); }

struct jb { char *o; int n, max; };
static void jb_s(struct jb *j, const char *s) { while (*s && j->n < j->max - 1) j->o[j->n++] = *s++; j->o[j->n] = 0; }
static void jb_e(struct jb *j, const char *s)             /* a JSON string body (ASCII only, \n kept) */
{
    for (; *s && j->n < j->max - 8; s++) {
        unsigned char c = (unsigned char)*s;
        if (c == '"' || c == '\\') { j->o[j->n++] = '\\'; j->o[j->n++] = (char)c; }
        else if (c == '\n') { j->o[j->n++] = '\\'; j->o[j->n++] = 'n'; }
        else if (c >= 32 && c < 127) j->o[j->n++] = (char)c;
        else if (c != '\r') j->o[j->n++] = '?';
    }
    j->o[j->n] = 0;
}
static void jb_n(struct jb *j, long v) { char d[16]; int k = 0; if (v < 0) { jb_s(j, "-"); v = -v; } do d[k++] = (char)('0' + v % 10); while ((v /= 10)); char t[2] = { 0, 0 }; while (k) { t[0] = d[--k]; jb_s(j, t); } }
static void jb_kv(struct jb *j, const char *k, const char *v, int first)
{
    if (!first) jb_s(j, ",");
    jb_s(j, "\""); jb_s(j, k); jb_s(j, "\":\""); jb_e(j, v); jb_s(j, "\"");
}

static void mev_push(const char *sub, const char *pl, int retain)
{
    ELK();
    int n = (evh + 1) % NEV;
    if (n == evt) evt = (evt + 1) % NEV;                  /* full: the oldest goes */
    scopy(evq[evh].sub, sub, sizeof(evq[0].sub));
    scopy(evq[evh].pl, pl, sizeof(evq[0].pl));
    evq[evh].retain = (u8)retain;
    evh = n;
    EUN();
}

/* core 1 (mqtt.c): the next message for <base>/<sub> */
int modem_mqtt_next(char *sub, int smax, char *pl, int pmax, int *retain)
{
    int r = 0;
    ELK();
    if (evt != evh) {
        scopy(sub, evq[evt].sub, smax); scopy(pl, evq[evt].pl, pmax); *retain = evq[evt].retain;
        evt = (evt + 1) % NEV; r = 1;
    }
    EUN();
    return r;
}
int modem_mqtt_on(void) { if (!loaded) return 0; return on && mq_on; }
void modem_mqtt_resend(void) { st_resend = 1; }

static void now_text(char *t, int max)
{
    t[0] = 0;
    u64 n = clock_now();
    if (n && max > 24) clock_format(t, n, 1);
}

static const char *cs_name(void) { return cs == 1 ? "ringing" : cs == 2 ? "dialing" : cs == 3 ? "active" : "idle"; }

static int known_number(const char *a) { for (int i = 0; i < nn; i++) if (digits_tail_same(nums[i], a)) return 1; return 0; }

static int num_slot(const char *a) { for (int i = 0; i < nn; i++) if (digits_tail_same(nums[i], a)) return i; return -1; }

static void call_event(const char *reason)
{
    if (!mq_on) return;
    if (!mq_in_any && cs_in && !cs_known && cs != 2) return;   /* incoming calls from strangers are not reported */
    char b[300]; struct jb j = { b, 0, sizeof(b) };
    jb_s(&j, "{"); jb_kv(&j, "state", cs_name(), 1);
    jb_kv(&j, "direction", cs ? (cs_in ? "in" : "out") : "", 0);
    jb_kv(&j, "number", cs_num, 0);
    jb_s(&j, ",\"known\":"); jb_s(&j, cs_known ? "true" : "false");
    if (reason && reason[0]) jb_kv(&j, "reason", reason, 0);
    char tt[32]; now_text(tt, sizeof(tt)); if (tt[0]) jb_kv(&j, "time", tt, 0);
    jb_s(&j, "}");
    mev_push("modem/call", b, 1);
}

static void call_set(int state, int incoming, const char *num, const char *reason)
{
    int was = cs;
    cs = state; cs_since = timer_us();
    if (incoming >= 0) cs_in = incoming;
    if (num) { scopy(cs_num, num, sizeof(cs_num)); cs_known = known_number(num); }
    if (state == 0) { ans_done = 0; ans_end = 0; ans_auto = 0; }
    if (state == 0 && was == 0) return;
    call_event(reason);
    if (state == 0) { cs_num[0] = 0; cs_known = 0; }
}

static void status_event(void)
{
    if (!mq_on) return;
    char b[400]; struct jb j = { b, 0, sizeof(b) };
    jb_s(&j, "{\"ready\":"); jb_s(&j, ready ? "true" : "false");
    jb_kv(&j, "operator", oper, 0);
    jb_s(&j, ",\"csq\":"); jb_n(&j, csq);
    jb_s(&j, ",\"signal_dbm\":"); if (csq < 99) jb_n(&j, -113 + 2 * csq); else jb_s(&j, "null");
    jb_s(&j, ",\"registered\":"); jb_s(&j, (reg == 1 || reg == 5) ? "true" : "false");
    jb_kv(&j, "network", (ereg == 1 || ereg == 5) ? "LTE" : (reg == 1 || reg == 5) ? "GSM" : "", 0);
    jb_s(&j, ",\"roaming\":"); jb_s(&j, reg == 5 ? "true" : "false");
    jb_kv(&j, "model", model, 0);
    jb_s(&j, ",\"sms_sent\":"); jb_n(&j, (long)sent_ok);
    jb_s(&j, ",\"sms_failed\":"); jb_n(&j, (long)sent_fail);
    jb_s(&j, ",\"sms_received\":"); jb_n(&j, (long)got_in);
    jb_s(&j, ",\"calls\":"); jb_n(&j, (long)calls);
    jb_kv(&j, "error", lasterr, 0);
    jb_s(&j, "}");
    mev_push("modem", b, 1);
}

static void sms_event(const char *from, const char *text, int known)
{
    if (!mq_on) return;
    static char b[440]; struct jb j = { b, 0, sizeof(b) };
    jb_s(&j, "{\"event_type\":\"received\""); jb_kv(&j, "from", from, 0);
    jb_s(&j, ",\"known\":"); jb_s(&j, known ? "true" : "false");
    char tt[32]; now_text(tt, sizeof(tt)); if (tt[0]) jb_kv(&j, "time", tt, 0);
    jb_kv(&j, "text", text, 0);
    jb_s(&j, "}");
    mev_push("modem/sms", b, 0);
}

static void result_event(const char *sub, const char *what, const char *to, int ok, const char *err)
{
    if (!mq_on) return;
    char b[300]; struct jb j = { b, 0, sizeof(b) };
    jb_s(&j, "{"); jb_kv(&j, what, to, 1);
    jb_s(&j, ",\"ok\":"); jb_s(&j, ok ? "true" : "false");
    if (err && err[0]) jb_kv(&j, "error", err, 0);
    jb_s(&j, "}");
    mev_push(sub, b, 0);
}

static char atbuf[360];                                   /* the lines of a set/at command */
static int atn;
static char atcmd[100];

static int has_brace(const char *p, int pl) { for (int i = 0; i < pl; i++) if (p[i] == '{') return 1; return 0; }

/* a value of a JSON object in a payload: "key":"text" (or a bare number); 1 = found */
static int jget(const char *p, int pl, const char *key, char *out, int max)
{
    int kl = (int)strlen(key);
    for (int i = 0; i + kl + 2 < pl; i++) {
        if (p[i] != '"' || strncmp(p + i + 1, key, (size_t)kl) || p[i + 1 + kl] != '"') continue;
        int k = i + kl + 2;
        while (k < pl && (p[k] == ' ' || p[k] == ':')) k++;
        int n = 0;
        if (k < pl && p[k] == '"') {
            for (k++; k < pl && p[k] != '"' && n < max - 1; k++) {
                if (p[k] == '\\' && k + 1 < pl) { k++; out[n++] = p[k] == 'n' ? '\n' : p[k] == 'r' ? '\r' : p[k] == 't' ? ' ' : p[k]; }
                else out[n++] = p[k];
            }
        } else {
            for (; k < pl && p[k] != ',' && p[k] != '}' && p[k] != ' ' && n < max - 1; k++) out[n++] = p[k];
        }
        out[n] = 0;
        return 1;
    }
    return 0;
}

static int clean_number(const char *s, char *out, int max)   /* digits and a leading +, 4..19 of them; 1 = ok */
{
    int n = 0;
    while (*s == ' ') s++;
    for (; *s && *s != ' ' && n < max - 1; s++) {
        if ((*s >= '0' && *s <= '9') || (*s == '+' && n == 0)) out[n++] = *s;
        else return 0;
    }
    out[n] = 0;
    return n >= 3 && n <= 19;
}

/* ---------------- 0.188 SMS inbox (the web page /sms, GET/POST /api/sms, 'modem inbox') ----------------
 * Every received text (also from strangers - they are only not obeyed) and every text sent from the web / shell is kept in a
 * ring of 24 and written to /SMS.LOG 2 s after a change (core 0, modem_poll): one line per text,
 * "<i|o><unread 0|1>|<time>|<number>|<text>", a newline in the text is 0x1F. The SIM copy is deleted after reading as before. */
#define NSMS 24
struct smsrec { u8 dir, unread; u32 seq; char when[24]; char who[24]; char text[200]; };
static struct smsrec ibx[NSMS];
static int ib_n;                                          /* stored, oldest first in ibx[0..ib_n-1] */
static u32 ib_seq;
static volatile u8 ib_dirty;
static u64 ib_save_at;
static volatile int ibk;
static void IL(void) { while (__atomic_test_and_set(&ibk, __ATOMIC_ACQUIRE)) ; }
static void IU(void) { __atomic_clear(&ibk, __ATOMIC_RELEASE); }

static void inbox_add(int dir, const char *who, const char *text, const char *when_fallback)
{
    char tt[32]; now_text(tt, sizeof(tt));
    if (!tt[0] && when_fallback) scopy(tt, when_fallback, sizeof(tt));
    IL();
    if (ib_n == NSMS) { memmove(&ibx[0], &ibx[1], sizeof(ibx[0]) * (NSMS - 1)); ib_n--; }
    struct smsrec *r = &ibx[ib_n++];
    memset(r, 0, sizeof(*r));
    r->dir = (u8)dir; r->unread = (u8)(dir == 0); r->seq = ++ib_seq;
    scopy(r->when, tt, sizeof(r->when)); scopy(r->who, who, sizeof(r->who)); scopy(r->text, text, sizeof(r->text));
    ib_dirty = 1; ib_save_at = timer_us() + 2000000ULL;
    IU();
}

static void inbox_save(void)
{
    static char b[NSMS * 260 + 16];
    int n = 0;
    IL();
    for (int i = 0; i < ib_n; i++) {
        const struct smsrec *r = &ibx[i];
        if (n > (int)sizeof(b) - 270) break;
        b[n++] = r->dir ? 'o' : 'i'; b[n++] = r->unread ? '1' : '0'; b[n++] = '|';
        for (const char *q = r->when; *q; q++) b[n++] = *q == '|' ? '/' : *q;
        b[n++] = '|';
        for (const char *q = r->who; *q; q++) b[n++] = *q == '|' ? '?' : *q;
        b[n++] = '|';
        for (const char *q = r->text; *q; q++) b[n++] = *q == '\n' ? 0x1F : *q == '\r' ? ' ' : *q;
        b[n++] = '\n';
    }
    ib_dirty = 0;
    IU();
    if (fat_mounted()) fat_write_file("/SMS.LOG", b, (u32)n);
}

static void inbox_load(void)
{
    static char b[NSMS * 260 + 16];
    struct fat_file f;
    if (!fat_mounted() || fat_open("/SMS.LOG", &f) || f.is_dir) return;
    int n = fat_read(&f, b, sizeof(b) - 1);
    if (n <= 0) return;
    b[n] = 0;
    IL();
    ib_n = 0;
    for (char *p = b; *p && ib_n < NSMS; ) {
        char *l = p; while (*p && *p != '\n') p++; if (*p) *p++ = 0;
        if ((l[0] != 'i' && l[0] != 'o') || l[2] != '|') continue;
        char *w = l + 3, *q = strchr(w, '|'); if (!q) continue; *q++ = 0;
        char *who = q; q = strchr(who, '|'); if (!q) continue; *q++ = 0;
        struct smsrec *r = &ibx[ib_n++];
        memset(r, 0, sizeof(*r));
        r->dir = l[0] == 'o'; r->unread = l[1] == '1'; r->seq = ++ib_seq;
        scopy(r->when, w, sizeof(r->when)); scopy(r->who, who, sizeof(r->who));
        int k = 0; for (; *q && k < (int)sizeof(r->text) - 1; q++) r->text[k++] = *q == 0x1F ? '\n' : *q;
    }
    IU();
}

/* the JSON for GET /api/sms: newest first, as many as fit (ip.c answers in a 4 KB buffer) */
int modem_sms_json(char *o, int max)
{
    struct jb j = { o, 0, max };
    int unread = 0;
    IL();
    for (int i = 0; i < ib_n; i++) if (ibx[i].unread) unread++;
    jb_s(&j, "{\"modem\":"); jb_s(&j, on ? "true" : "false");
    jb_s(&j, ",\"stored\":"); jb_n(&j, ib_n); jb_s(&j, ",\"unread\":"); jb_n(&j, unread);
    jb_s(&j, ",\"received\":"); jb_n(&j, (long)got_in);
    jb_s(&j, ",\"messages\":[");
    int first = 1;
    for (int i = ib_n - 1; i >= 0 && j.n < max - 420; i--) {
        const struct smsrec *r = &ibx[i];
        if (!first) jb_s(&j, ",");
        first = 0;
        jb_s(&j, "{\"id\":"); jb_n(&j, (long)r->seq);
        jb_s(&j, ",\"dir\":\""); jb_s(&j, r->dir ? "out" : "in"); jb_s(&j, "\"");
        jb_s(&j, ",\"new\":"); jb_s(&j, r->unread ? "true" : "false");
        jb_s(&j, ",\"known\":"); jb_s(&j, known_number(r->who) ? "true" : "false");
        jb_kv(&j, "time", r->when, 0); jb_kv(&j, "number", r->who, 0); jb_kv(&j, "text", r->text, 0);
        jb_s(&j, "}");
    }
    IU();
    jb_s(&j, "]}");
    return j.n;
}

/* web / shell actions (any core): send, read (mark all read), delete id, clear. Returns an error text or 0. */
const char *modem_sms_action(const char *cmd, const char *to, const char *text, long id)
{
    if (!strcmp(cmd, "send")) {
        char num[24], t[164];
        if (!on) return "the modem is off ('modem on')";
        if (!clean_number(to, num, sizeof(num)) || !text[0]) return "need a number (digits, optional leading +) and a text";
        int n = 0;
        for (const char *p = text; *p && n < 160; p++) t[n++] = ((*p >= 32 && *p < 127) || *p == '\n') ? *p : '?';
        t[n] = 0;
        if (push(J_SMS, P_NONE, num, t, 60000)) return "the modem queue is full, try again in a moment";
        inbox_add(1, num, t, 0);
        return 0;
    }
    if (!strcmp(cmd, "read")) { IL(); for (int i = 0; i < ib_n; i++) ibx[i].unread = 0; ib_dirty = 1; ib_save_at = timer_us() + 2000000ULL; IU(); return 0; }
    if (!strcmp(cmd, "clear")) { IL(); ib_n = 0; ib_dirty = 1; ib_save_at = timer_us() + 2000000ULL; IU(); return 0; }
    if (!strcmp(cmd, "delete")) {
        const char *e = "no such message";
        IL();
        for (int i = 0; i < ib_n; i++) if ((long)ibx[i].seq == id) {
            memmove(&ibx[i], &ibx[i + 1], sizeof(ibx[0]) * (size_t)(ib_n - i - 1)); ib_n--;
            ib_dirty = 1; ib_save_at = timer_us() + 2000000ULL; e = 0; break;
        }
        IU();
        return e;
    }
    return "unknown command (send, read, delete, clear)";
}

/* core 1 (mqtt.c): set/sms set/call set/hangup set/answer set/at; the payload is plain or JSON.
 *   set/sms     "+421900123456 text..."  or {"to":"+421...","text":"..."}
 *   set/call    "+421900123456"          or {"to":"+421...","seconds":60}   (seconds 0 = until hangup)
 *   set/hangup  anything     set/answer  anything
 *   set/at      "AT+CSQ"                 or {"cmd":"AT+CSQ"}   (only with 'modem set mqtt_at on')                   */
void modem_mqtt_cmd(const char *what, const char *p, int pl)
{
    if (!on || !mq_on) return;
    static char a[40], t[200];
    if (!strcmp(what, "hangup")) {
        modem_hangup_now();
        return;
    }
    if (!strcmp(what, "answer")) {
        if (!mq_in_any && !(cs == 1 && cs_known)) { result_event("modem/call/result", "action", "answer", 0, "caller not in the list ('modem set mqtt_in_any on')"); return; }
        at("ATA", P_ANS, 10000);
        return;
    }
    if (!strcmp(what, "sms")) {
        a[0] = t[0] = 0;
        if (pl > 0 && has_brace(p, pl)) {
            char to[40];
            if (!jget(p, pl, "to", to, sizeof(to)) && !jget(p, pl, "number", to, sizeof(to))) to[0] = 0;
            jget(p, pl, "text", t, sizeof(t));
            scopy(a, to, sizeof(a));
        } else {
            int i = 0, n = 0;
            while (i < pl && p[i] == ' ') i++;
            while (i < pl && p[i] != ' ' && n < (int)sizeof(a) - 1) a[n++] = p[i++];
            a[n] = 0;
            while (i < pl && p[i] == ' ') i++;
            n = 0;
            while (i < pl && n < (int)sizeof(t) - 1) t[n++] = p[i++];
            t[n] = 0;
        }
        char num[24];
        if (!mq_sms) { result_event("modem/sms/result", "to", a, 0, "set/sms is off ('modem set mqtt_sms on')"); return; }
        if (!clean_number(a, num, sizeof(num)) || !t[0]) { result_event("modem/sms/result", "to", a, 0, "need a number and a text"); return; }
        if (!mq_any_sms && !known_number(num)) { result_event("modem/sms/result", "to", num, 0, "number not in the list ('modem number add' or 'modem set mqtt_any_sms on')"); return; }
        if (strlen(t) > 160) t[160] = 0;
        if (push(J_SMS, P_NONE, num, t, 60000)) result_event("modem/sms/result", "to", num, 0, "queue full");
        return;
    }
    if (!strcmp(what, "call")) {
        char to[40]; int secs = mq_hang_s;
        to[0] = 0;
        if (pl > 0 && has_brace(p, pl)) {
            char sv[12];
            if (!jget(p, pl, "to", to, sizeof(to)) && !jget(p, pl, "number", to, sizeof(to))) to[0] = 0;
            if (jget(p, pl, "seconds", sv, sizeof(sv))) { secs = 0; for (const char *q = sv; *q >= '0' && *q <= '9'; q++) secs = secs * 10 + (*q - '0'); if (secs > 3600) secs = 3600; }
        } else {
            int n = 0; for (int i = 0; i < pl && n < (int)sizeof(to) - 1; i++) to[n++] = p[i];
            to[n] = 0;
        }
        char num[24];
        if (!mq_call) { result_event("modem/call/result", "to", to, 0, "set/call is off ('modem set mqtt_call on')"); return; }
        if (!clean_number(to, num, sizeof(num))) { result_event("modem/call/result", "to", to, 0, "need a phone number"); return; }
        if (!mq_any_call && !known_number(num)) { result_event("modem/call/result", "to", num, 0, "number not in the list ('modem number add' or 'modem set mqtt_any_call on')"); return; }
        mq_hang_s = secs;
        call_idx = -1;
        if (push(J_DIAL, P_MQDIAL, num, 0, 20000)) result_event("modem/call/result", "to", num, 0, "queue full");
        return;
    }
    if (!strcmp(what, "at")) {
        char c[120]; c[0] = 0;
        if (pl > 0 && has_brace(p, pl)) jget(p, pl, "cmd", c, sizeof(c)); else { int n = 0; for (int i = 0; i < pl && n < (int)sizeof(c) - 1; i++) c[n++] = p[i]; c[n] = 0; }
        for (int i = 0; c[i]; ) { if (c[i] == '\r' || c[i] == '\n') c[i] = 0; else i++; }
        if (!mq_at) { result_event("modem/at", "command", c, 0, "set/at is off ('modem set mqtt_at on')"); return; }
        if ((c[0] | 32) != 'a' || (c[1] | 32) != 't') { result_event("modem/at", "command", c, 0, "a command starts with AT"); return; }
        if (push(J_AT, P_MQAT, "AT", c, 12000)) result_event("modem/at", "command", c, 0, "queue full");
        return;
    }
}

/* ---------------- what the modem says ---------------- */

static void sms_in(const char *from, const char *text);

static void job_end(int ok)
{
    busy = 0;
    if (cur.type == J_DATA) {
        if (!ok) {
            dm = 0; dm_fail++; dm_hold = timer_us() + 20000000ULL;
            kprintf("\n[MODEM] data call failed: %s\n", lasterr[0] ? lasterr : "no answer");
            at("ATH", P_HUP, 5000);
        }
        return;
    }
    if (cur.type == J_SMS) {
        if (ok) sent_ok++; else sent_fail++;
        if (!ok) kprintf("\n[MODEM] SMS to %s NOT sent: %s\n", cur.a, lasterr[0] ? lasterr : "no answer");
        result_event("modem/sms/result", "to", cur.a, ok, ok ? 0 : (lasterr[0] ? lasterr : "no answer"));
        return;
    }
    if (cur.type == J_DIAL) {
        if (ok) {
            u64 hs = cur.purpose == P_MQDIAL ? (u64)mq_hang_s * 1000000ULL : 25000000ULL;   /* 0 = until set/hangup */
            hang_at = hs ? timer_us() + hs : 0;
            calls++;
            call_set(2, 0, cur.a, 0);
        } else {
            call_next = timer_us() + 3000000;
            call_set(0, 0, cur.a, lasterr[0] ? lasterr : "no answer");
        }
        return;
    }
    if (!ok) {
        if (cur.purpose == P_PROBE) {                     /* nobody at 9600: try 115200 once */
            ++probes;
            if (probes == 3 || probes == 6 || (probes == 9 && dbaud != 115200 && dbaud != 9600)) {
                /* 0.175: maybe the modem is still in PPP data mode (the board rebooted during a data call): it ignores AT
                 * commands there. Leave it with guard time + "+++" + ATH at this speed, then probe on (next speed). */
                probe_esc = probes == 3 ? 1 : probes == 6 ? 2 : 3;
                dm = 3; dm_step = 0; dm_at = timer_us() + 1100000;
                return;
            }
            at("AT", P_PROBE, 600);
        } else if (cur.purpose == P_DBAUD) {
            kprintf("\n[MODEM] speed switch to %u baud failed - the data call stays at 9600\n", (unsigned)dbaud);
            lasterr[0] = 0;
        } else if (cur.purpose == P_DBACK) {
            uart_modem_baud(9600); dfast = 0; lasterr[0] = 0;
            kprintf("\n[MODEM] no answer after the data call - starting again\n");
            start();
        } else if (cur.purpose == P_CSQ || cur.purpose == P_CREG) {
            if (++misses >= 3) { kprintf("\n[MODEM] no answer - starting again\n"); misses = 0; start(); }
        } else if (cur.purpose == P_CEREG) { no_cereg = 1; ereg = -1; lasterr[0] = 0;   /* a 2G modem: no such command */
        } else if (cur.purpose == P_GPSPWR) {
            if (!gps_old) { gps_old = 1; next_gps = 0; }   /* no CGNSSPWR: the SIM7600 way */
            else { gps_bad = 1; kprintf("\n[MODEM] this modem has no GPS (no AT+CGNSSPWR / AT+CGPS)\n"); }
            lasterr[0] = 0;
        } else if (cur.purpose == P_GPS) { lasterr[0] = 0;
        } else if (cur.purpose == P_RAW) kprintf("[MODEM] %s\n", lasterr[0] ? lasterr : "no answer");
        else if (cur.purpose == P_MQAT) {
            char b[500]; struct jb j = { b, 0, sizeof(b) };
            jb_s(&j, "{"); jb_kv(&j, "command", atcmd, 1); jb_s(&j, ",\"ok\":false"); jb_kv(&j, "error", lasterr[0] ? lasterr : "no answer", 0);
            jb_kv(&j, "answer", atbuf, 0); jb_s(&j, "}");
            mev_push("modem/at", b, 0);
        } else if (cur.purpose == P_ANS) { lasterr[0] = 0; result_event("modem/call/result", "action", "answer", 0, "no call to answer");
        } else if (cur.purpose == P_HUP) lasterr[0] = 0;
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
    case P_DBAUD: uart_modem_baud(dbaud); dfast = 1; break;   /* the modem changed speed after its OK */
    case P_DBACK: uart_modem_baud(9600); dfast = 0; break;
    case P_GPSPWR: gps_state = 1; break;
    case P_GPS:
        for (int i = 0; i < rn; i++) if (!strncmp(rbuf[i], "+CGNSSINFO:", 11) || !strncmp(rbuf[i], "+CGPSINFO:", 10)) gps_line(strchr(rbuf[i], ':') + 1);
        break;
    case P_ATI:
        for (int i = 0; i < rn; i++) {                      /* 0.183: "Model: A7670E-..." beats "Manufacturer: SIMCOM INCORPORATED" */
            if (!strncmp(rbuf[i], "Model:", 6)) {
                const char *q = rbuf[i] + 6;
                while (*q == ' ') q++;
                if (*q) { scopy(model, q, sizeof(model)); break; }
            }
        }
        if (!model[0])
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
        if (rd_from[0] && rn > 1) {
            static char all[440]; int an = 0;                 /* the whole body: lines 1.. joined with a newline */
            for (int i = 1; i < rn; i++) { if (i > 1 && an < 438) all[an++] = '\n'; for (const char *q = rbuf[i]; *q && an < 438; q++) all[an++] = *q; }
            all[an] = 0;
            sms_event(rd_from, all, known_number(rd_from));
            inbox_add(0, rd_from, all, rd_when);
            sms_in(rd_from, rbuf[1]);
        }
        break;
    case P_RAW:
        kprintf("OK\n");
        break;
    case P_MQAT: {
        char b[500]; struct jb j = { b, 0, sizeof(b) };
        jb_s(&j, "{"); jb_kv(&j, "command", atcmd, 1); jb_s(&j, ",\"ok\":true"); jb_kv(&j, "answer", atbuf, 0); jb_s(&j, "}");
        mev_push("modem/at", b, 0);
        break; }
    case P_ANS: call_set(3, -1, 0, ans_auto ? "auto answered" : "answered");
        if (ans_auto && ans_max) ans_end = timer_us() + (u64)ans_max * 1000000ULL;
        break;
    case P_HUP: call_set(0, -1, 0, "hangup"); break;
    }
}

static void line(const char *l)
{
    if (!l[0]) return;
    if (busy && cur.type == J_DATA && !strncmp(l, "CONNECT", 7)) { __atomic_store_n(&dm, 2, __ATOMIC_RELEASE); job_end(1); return; }   /* PPP starts: the line is the data path now (bytes already in the ring are PPP) */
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
    if (!strcmp(l, "RING")) {                             /* 0.164 an incoming call: the number follows in +CLIP */
        ring_last = timer_us();
        if (cs != 1) { cs = 1; cs_in = 1; cs_num[0] = 0; cs_known = 0; cs_since = ring_last; ring_pub_at = ring_last + 1500000; }
    } else if (!strncmp(l, "+CLIP:", 6)) {                /* +CLIP: "+421900123456",145,"",0,"",0 */
        char nb[24]; int n = 0; const char *q = strchr(l, '"');
        if (q) for (q++; *q && *q != '"' && n < 23; q++) nb[n++] = *q;
        nb[n] = 0;
        ring_last = timer_us();
        if (cs != 1) { cs = 1; cs_in = 1; cs_since = ring_last; cs_num[0] = 0; }
        if (nb[0] && strcmp(nb, cs_num)) { scopy(cs_num, nb, sizeof(cs_num)); cs_known = known_number(nb); ring_pub_at = 0; call_event(0);
                                           kprintf("\n[MODEM] incoming call from %s%s\n", nb, cs_known ? "" : " (not in the list)"); }
    } else if (!strncmp(l, "VOICE CALL: BEGIN", 17)) { if (cs != 3) call_set(3, -1, 0, "connected");
    } else if (!strncmp(l, "VOICE CALL: END", 15) || !strncmp(l, "MISSED_CALL", 11)) {
        if (cs) call_set(0, -1, 0, !strncmp(l, "MISSED", 6) ? "missed" : "ended");
    } else if ((!strcmp(l, "NO CARRIER") || !strcmp(l, "BUSY") || !strcmp(l, "NO ANSWER")) && cs && !(busy && cur.type == J_DIAL)) {
        call_set(0, -1, 0, !strcmp(l, "NO CARRIER") ? (cs == 1 ? "missed" : "ended") : l);
        return;
    }
    if (!strcmp(l, "RING") || !strncmp(l, "+CLIP:", 6) || !strcmp(l, "Call Ready") || !strcmp(l, "SMS Ready")
        || (!strncmp(l, "+CPIN: READY", 12) && !busy)) return;
    if (!busy) return;
    if (cur.purpose == P_RAW && strcmp(l, "OK")) kprintf("%s\n", l);
    if (cur.purpose == P_MQAT && strcmp(l, "OK") && strcmp(l, "ERROR")) {       /* collected for modem/at */
        if (atn && atn < (int)sizeof(atbuf) - 1) atbuf[atn++] = '\n';
        for (const char *q = l; *q && atn < (int)sizeof(atbuf) - 1; q++) atbuf[atn++] = *q;
        atbuf[atn] = 0;
    }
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
        rd_when[0] = 0;                                   /* the 4th quoted field: the network's time stamp "26/11/27,10:00:00+04" */
        { const char *p = l; int qn = 0;
          while (*p && qn < 7) { if (*p == '"') qn++; p++; if (qn == 6) break; }
          if (qn == 6) { int n = 0; for (; *p && *p != '"' && n < 23; p++) rd_when[n++] = *p; rd_when[n] = 0; } }
    }
    if (rn < 4) scopy(rbuf[rn++], l, sizeof(rbuf[0]));
}


/* ---------------- 0.189 web control of the modem (page /modem, GET/POST /api/modem) ----------------
 * GET = a JSON status. POST = a validated action; core 1 only builds a shell line from checked fields and queues it (4 slots),
 * core 0 runs it from modem_poll with shell_prompt_run (only at the shell prompt, 60 s) - the same commands as on the keyboard,
 * so saving (/MODEM.TXT, /LINK.TXT) and the rules stay in one place. */
extern int link_lte_mode(void);
#define NWQ 4
static char wq[NWQ][112];
static u64 wq_at[NWQ];
static volatile int wqk;
static int wq_n;

static int safe_word(const char *s, int maxlen, int pass)
{
    int n = 0;
    for (; *s; s++, n++) {
        unsigned char c = (unsigned char)*s;
        if (n >= maxlen || c <= 32 || c >= 127 || c == '"' || c == '\'' || c == '\\' || c == '#' || c == ';') return 0;
        if (!pass && !((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '.' || c == '-' || c == '_' || c == '@' || c == ':')) return 0;
    }
    return 1;
}

static int wq_push(const char *line)
{
    while (__atomic_test_and_set(&wqk, __ATOMIC_ACQUIRE)) ;
    int r = -1;
    if (wq_n < NWQ) { scopy(wq[wq_n], line, sizeof(wq[0])); wq_at[wq_n] = timer_us(); wq_n++; r = 0; }
    __atomic_clear(&wqk, __ATOMIC_RELEASE);
    return r;
}

static void wq_poll(void)                                 /* core 0 */
{
    static int running;                                   /* 0.191: the command may poll the keyboard / modem itself -> never re-enter */
    if (!wq_n || running || io_held()) return;
    running = 1;
    while (__atomic_test_and_set(&wqk, __ATOMIC_ACQUIRE)) ;
    char line[112]; int have = 0;
    while (wq_n && timer_us() - wq_at[0] > 60000000ULL) { for (int i = 1; i < wq_n; i++) { scopy(wq[i - 1], wq[i], sizeof(wq[0])); wq_at[i - 1] = wq_at[i]; } wq_n--; }
    if (wq_n) {                                           /* taken out BEFORE it runs */
        scopy(line, wq[0], sizeof(line)); have = 1;
        for (int i = 1; i < wq_n; i++) { scopy(wq[i - 1], wq[i], sizeof(wq[0])); wq_at[i - 1] = wq_at[i]; }
        wq_n--;
    }
    __atomic_clear(&wqk, __ATOMIC_RELEASE);
    if (have && !shell_prompt_run(line, "WEB")) wq_push(line);   /* a program is running: try again later */
    running = 0;
}

static void catn(char *d, int max, const char *s) { int n = (int)strlen(d); for (; *s && n < max - 1; s++) d[n++] = *s; d[n] = 0; }
static void numstr(char *d, int max, long v) { char t[16]; int k = 0; if (v < 0) v = 0; do t[k++] = (char)('0' + v % 10); while ((v /= 10)); char o[16]; int n = 0; while (k) o[n++] = t[--k]; o[n] = 0; catn(d, max, o); }

const char *modem_web_action(const char *cmd, const char *a1, const char *a2, const char *a3, long n)
{
    char num[24], line[112];
    line[0] = 0;
    if (!strcmp(cmd, "number_add") || !strcmp(cmd, "number_del") || !strcmp(cmd, "number_answer") || !strcmp(cmd, "call")) {
        char raw[28]; int rn2 = 0;                          /* spaces, dashes and brackets are allowed in what the page sends */
        for (const char *q = a1; *q && rn2 < 26; q++) if (*q != ' ' && *q != '-' && *q != '(' && *q != ')') raw[rn2++] = *q;
        raw[rn2] = 0;
        if (!clean_number(raw, num, sizeof(num))) return "need a number (digits, optional leading +, 4-19 of them)";
        if (!strcmp(cmd, "call")) {
            if (!on) return "the modem is off";
            catn(line, sizeof(line), "modem call "); catn(line, sizeof(line), num);
        } else if (!strcmp(cmd, "number_add")) {
            if (nn >= MAXNUM && num_slot(num) < 0) return "the list is full (5 numbers)";
            if (num_slot(num) >= 0) return "the number is already in the list";
            catn(line, sizeof(line), "modem number add "); catn(line, sizeof(line), num);
            if (n > 0) { catn(line, sizeof(line), " answer "); numstr(line, sizeof(line), n > 30 ? 30 : n); }
        } else if (!strcmp(cmd, "number_del")) {
            if (num_slot(num) < 0) return "the number is not in the list";
            catn(line, sizeof(line), "modem number del "); catn(line, sizeof(line), num);
        } else {
            if (num_slot(num) < 0) return "the number is not in the list";
            catn(line, sizeof(line), "modem number answer "); catn(line, sizeof(line), num);
            if (n > 0) { catn(line, sizeof(line), " "); numstr(line, sizeof(line), n > 30 ? 30 : n); } else catn(line, sizeof(line), " off");
        }
    } else if (!strcmp(cmd, "hangup")) { catn(line, sizeof(line), "modem hangup");
    } else if (!strcmp(cmd, "answer")) { catn(line, sizeof(line), "modem at ATA");
    } else if (!strcmp(cmd, "set")) {
        static const char *keys[] = { "sms_alarm", "sms_arm", "sms_disarm", "call", "commands", 0 };
        int ok = 0; for (int i = 0; keys[i]; i++) if (!strcmp(keys[i], a1)) ok = 1;
        if (!ok) return "key: sms_alarm, sms_arm, sms_disarm, call, commands";
        catn(line, sizeof(line), "modem set "); catn(line, sizeof(line), a1); catn(line, sizeof(line), n ? " on" : " off");
    } else if (!strcmp(cmd, "apn")) {
        if (!a1[0] || !safe_word(a1, 39, 0)) return "APN: letters, digits . - _ (up to 39)";
        if (!safe_word(a2, 23, 0)) return "user: letters, digits . - _ @ :";
        if (!safe_word(a3, 23, 1)) return "password: printable characters without space, quotes, backslash, # and ;";
        catn(line, sizeof(line), "modem apn "); catn(line, sizeof(line), a1);
        catn(line, sizeof(line), " "); catn(line, sizeof(line), a2[0] ? a2 : "none");
        catn(line, sizeof(line), " "); catn(line, sizeof(line), a3[0] ? a3 : "none");
    } else if (!strcmp(cmd, "lte")) {
        if (strcmp(a1, "off") && strcmp(a1, "auto") && strcmp(a1, "on")) return "mode: off, auto, on";
        catn(line, sizeof(line), "net lte "); catn(line, sizeof(line), a1);
    } else return "unknown command";
    return wq_push(line) ? "too many requests, wait a moment" : 0;
}

/* GET /api/modem: everything the page shows (the APN password is never sent) */
int modem_web_json(char *o, int max)
{
    struct jb j = { o, 0, max };
    char ib[160]; modem_info(ib, sizeof(ib));
    static const char *dn[] = { "not dialed", "dialing", "connected", "leaving data mode" };
    static const char *pn[] = { "idle", "LCP", "login", "IPCP", "UP" };
    jb_s(&j, "{\"on\":"); jb_s(&j, on ? "true" : "false");
    jb_s(&j, ",\"ready\":"); jb_s(&j, ready ? "true" : "false");
    jb_kv(&j, "info", ib, 0); jb_kv(&j, "model", model, 0); jb_kv(&j, "operator", oper, 0);
    jb_s(&j, ",\"sim\":\""); jb_s(&j, sim == 1 ? "ready" : sim == 2 ? "wants a PIN" : "unknown"); jb_s(&j, "\"");
    jb_s(&j, ",\"signal_dbm\":"); if (csq < 99) jb_n(&j, -113 + 2 * csq); else jb_s(&j, "null");
    jb_s(&j, ",\"reg\":"); jb_n(&j, reg); jb_s(&j, ",\"lte_reg\":"); jb_n(&j, ereg);
    jb_s(&j, ",\"sms_sent\":"); jb_n(&j, (long)sent_ok); jb_s(&j, ",\"sms_failed\":"); jb_n(&j, (long)sent_fail);
    jb_s(&j, ",\"sms_received\":"); jb_n(&j, (long)got_in); jb_s(&j, ",\"calls\":"); jb_n(&j, (long)calls);
    jb_kv(&j, "error", lasterr, 0);
    jb_s(&j, ",\"call\":{"); jb_kv(&j, "state", cs_name(), 1); jb_kv(&j, "number", cs_num, 0);
    jb_s(&j, ",\"known\":"); jb_s(&j, cs_known ? "true" : "false"); jb_s(&j, "}");
    jb_s(&j, ",\"numbers\":[");
    for (int i = 0; i < nn; i++) { if (i) jb_s(&j, ","); jb_s(&j, "{"); jb_kv(&j, "number", nums[i], 1); jb_s(&j, ",\"answer\":"); jb_n(&j, nans[i]); jb_s(&j, "}"); }
    jb_s(&j, "],\"max_numbers\":"); jb_n(&j, MAXNUM);
    jb_s(&j, ",\"sms_alarm\":"); jb_s(&j, sms_alarm ? "true" : "false");
    jb_s(&j, ",\"sms_arm\":"); jb_s(&j, sms_arm ? "true" : "false");
    jb_s(&j, ",\"sms_disarm\":"); jb_s(&j, sms_disarm ? "true" : "false");
    jb_s(&j, ",\"call_on_alarm\":"); jb_s(&j, do_call ? "true" : "false");
    jb_s(&j, ",\"commands\":"); jb_s(&j, cmds ? "true" : "false");
    jb_s(&j, ",\"data\":{");
    jb_s(&j, "\"mode\":\""); jb_s(&j, link_lte_mode() == 2 ? "on" : link_lte_mode() == 1 ? "auto" : "off"); jb_s(&j, "\"");
    jb_kv(&j, "apn", apn, 0); jb_kv(&j, "user", apn_user, 0);
    jb_s(&j, ",\"has_password\":"); jb_s(&j, apn_pass[0] ? "true" : "false");
    jb_kv(&j, "call", dn[dm & 3], 0); jb_kv(&j, "ppp", pn[ppp_state() % 5], 0);
    jb_s(&j, ",\"up\":"); jb_s(&j, link_lte_up() ? "true" : "false");
    unsigned char a[16];
    if (ppp_addr(a)) {
        char t[20];
        for (int k = 0; k < 3; k++) {
            t[0] = 0; for (int q = 0; q < 4; q++) { if (q) catn(t, sizeof(t), "."); numstr(t, sizeof(t), a[k * 4 + q]); }
            jb_kv(&j, k == 0 ? "ip" : k == 1 ? "peer" : "dns", t, 0);
        }
    }
    jb_kv(&j, "closed", link_lte_close_why(), 0);
    jb_s(&j, ",\"dials\":"); jb_n(&j, (long)dm_dials); jb_s(&j, ",\"failed\":"); jb_n(&j, (long)dm_fail);
    jb_s(&j, ",\"baud\":"); jb_n(&j, (long)dbaud);
    jb_s(&j, "}}");
    return j.n;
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
        inbox_add(1, from, reply, 0);
        push(J_SMS, P_NONE, from, reply, 60000);
        return;
    }
    int was_cmd = alarm_sms_cmd(text, from, reply, sizeof(reply));
    if (mq_on) {                                           /* 0.188 what was asked and what the board answered, to MQTT (codes masked) */
        char mt[100]; int n = 0, dg = 0;
        for (const char *q = text; *q && n < 98; q++) { dg = (*q >= '0' && *q <= '9') ? dg + 1 : 0; mt[n++] = dg >= 3 ? '*' : *q; }
        mt[n] = 0;
        static char b[440]; struct jb j = { b, 0, sizeof(b) };
        jb_s(&j, "{\"event_type\":\"command\""); jb_kv(&j, "from", from, 0);
        jb_kv(&j, "command", mt, 0); jb_s(&j, ",\"understood\":"); jb_s(&j, was_cmd ? "true" : "false");
        jb_kv(&j, "reply", reply, 0); jb_s(&j, "}");
        mev_push("modem/sms/command", b, 0);
    }
    inbox_add(1, from, reply, 0);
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
    } else if (cur.type == J_DATA) {
        tx("ATD*99#\r");
        deadline = timer_us() + 40000000ULL;
    } else if (cur.type == J_DIAL) {
        tx("ATD"); tx(cur.a); tx(";\r");
        deadline = timer_us() + 20000000;
    } else if (cur.type == J_AT && cur.text[0]) {         /* a long command (set/at, 'modem at') */
        if (cur.purpose == P_MQAT) { scopy(atcmd, cur.text, sizeof(atcmd)); atn = 0; atbuf[0] = 0; }
        tx(cur.text); tx("\r");
    } else {
        tx(cur.a); tx("\r");
    }
}

/* core 0: while in data mode (dm 2) or leaving it (dm 3) */
static void data_poll(void)
{
    u64 t = timer_us();
    if (dm == 2) {
        if (dend) { dend = 0; dm = 3; dm_step = 0; dm_at = t + 1100000; }      /* PPP is closed (core 1): guard time, +++, guard time */
        return;
    }
    if (t < dm_at) return;
    if (dm_step == 0) { rxt = rxh; tx("+++"); dm_step = 1; dm_at = t + 1100000; return; }
    rxt = rxh; ll = 0;
    dm = 0; dm_hold = t + 3000000ULL;
    busy = 0;
    at("ATH", P_NONE, 3000);                             /* 0.176: a job of its own, so its OK is not taken for the answer to the next command */
    if (probe_esc) {                                      /* start-up escape: carry on with the probes */
        int e = probe_esc; probe_esc = 0;
        if (e == 1) { baud = 115200; uart_modem_baud(115200); }
        else if (e == 2 && dbaud != 115200 && dbaud != 9600) { baud = dbaud; uart_modem_baud(dbaud); }
        else { baud = 9600; uart_modem_baud(9600); probes = 0; scopy(lasterr, "the modem does not answer (wires? power?)", sizeof(lasterr)); }
        at("AT", P_PROBE, 600);
        return;
    }
    if (dfast) at("AT+IPR=9600", P_DBACK, 3000);       /* back to the slow, safe speed for the AT dialogue */
    else at("AT", P_NONE, 1000);
}

/* 0.190: hang up at ONCE. The ATH used to queue behind a running dial job (up to 20 s waiting for its answer), so the call
 * could not be stopped for a long time. Any dial still in the queue is dropped, a running dial job is replaced by ATH. */
static volatile int hup_now;
void modem_hangup_now(void) { call_idx = -1; hang_at = 0; hup_now = 1; }
static void hup_run(void)
{
    hup_now = 0;
    jlock();
    for (int i = jt; i != jh; i = (i + 1) % NJ) if (jq[i].type == J_DIAL) { jq[i].type = J_AT; jq[i].a[0] = 0; jq[i].purpose = P_NONE; jq[i].ms = 1; }
    junlock();
    if (busy && cur.type == J_DIAL) {
        cur.type = J_AT; cur.purpose = P_HUP; cur.ms = 5000; cur.text[0] = 0; scopy(cur.a, "AT+CHUP", sizeof(cur.a));
        rn = 0; phase = 0; deadline = timer_us() + 5000000;
        tx("AT+CHUP\r");
        at("ATH", P_HUP, 5000);
    } else hangup_cmds();
}

void modem_poll(void)
{
    static int in;
    if (!loaded) load();
    if (ib_dirty && timer_us() >= ib_save_at) inbox_save();
    wq_poll();
    if (!on || in) return;
    in = 1;
    if (hup_now && dm < 2) hup_run();
    if (dm >= 2) { data_poll(); in = 0; return; }
    int c;
    while ((c = rx_get()) >= 0) {
        if (c == '\r') continue;
        if (c == '\n') { lb[ll] = 0; line(lb); ll = 0; if (dm == 2) break; continue; }
        if (ll < (int)sizeof(lb) - 1) lb[ll++] = (char)c;
        if (busy && cur.type == J_SMS && phase == 1 && ll >= 1 && lb[0] == '>') {   /* the text prompt */
            ll = 0;
            char t[164]; int n = 0;
            for (const char *p = cur.text; *p && n < 160; p++) t[n++] = ((*p >= 32 && *p < 127) || *p == '\n') ? *p : '?';
            t[n] = 0;
            tx(t);
            uart_modem_putc(0x1A);                        /* Ctrl+Z = send */
            phase = 2;
            deadline = timer_us() + 60000000;
        }
    }
    if (dm == 2) { in = 0; return; }
    u64 t = timer_us();
    if (busy && t > deadline) {
        if (cur.type == J_SMS && phase == 1) uart_modem_putc(0x1B);   /* Esc: leave the text prompt */
        scopy(lasterr, "timeout", sizeof(lasterr));
        job_end(0);
    }
    if (!busy) start_job();
    if (ready && t >= next_check) {                       /* signal + network every 30 s */
        next_check = t + ((reg == 1 || reg == 5 || ereg == 1 || ereg == 5) ? 30000000 : 4000000);   /* 0.174: not registered yet (right after power-up) -> ask again in 4 s, not 30 */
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
    if (cs == 1 && ring_pub_at && t >= ring_pub_at) { ring_pub_at = 0; call_event(0); kprintf("\n[MODEM] incoming call (number hidden)\n"); }
    if (cs == 1 && t - ring_last > 7000000ULL) call_set(0, -1, 0, "missed");   /* the caller gave up */
    if (cs == 1 && cs_in && cs_known && !ans_done && ready) {                  /* 0.167 auto answer, per listed number */
        int k = num_slot(cs_num);
        if (k >= 0 && nans[k] && t - cs_since >= (u64)nans[k] * 1000000ULL) {
            ans_done = 1; ans_auto = 1;
            kprintf("\n[MODEM] answering %s\n", cs_num);
            at("ATA", P_ANS, 10000);
        }
    }
    if (ans_end && t >= ans_end) { ans_end = 0; hangup_cmds(); }
    if (mq_on && ready) {                                  /* 0.164 modem/ status: on a change, every 2 minutes, after a reconnect */
        static u32 sig; static u64 st_at;
        u32 ns = (u32)(csq * 31 + reg * 7 + ereg * 3 + (oper[0] ? oper[0] + oper[1] * 256 : 0) + (lasterr[0] ? 1000 : 0) + ((u32)sent_ok + sent_fail + got_in + calls) * 4099);
        if (st_resend || ns != sig || t >= st_at) {
            if (st_resend) { st_resend = 0; if (cs) call_event(0); else { cs_num[0] = 0; call_event(0); } }
            sig = ns; st_at = t + 120000000ULL; status_event();
        }
    }
    /* calls in an alarm: one number after the other, 25 s each */
    if (hang_at && t >= hang_at) { hang_at = 0; hangup_cmds(); call_next = t + 3000000; }
    if (call_idx >= 0 && !hang_at && t >= call_next && !busy) {
        if (call_idx >= nn) call_idx = -1;
        else { push(J_DIAL, P_NONE, nums[call_idx++], 0, 20000); call_next = ~0ULL; }
    }
    if (dwant && ready && dm == 0 && !busy && jh == jt && cs == 0 && call_idx < 0 && t >= dm_hold &&
        (reg == 1 || reg == 5 || ereg == 1 || ereg == 5)) {              /* 0.170: dial the data call */
        char c[80]; int n = 0;
        const char *q = "AT+CGDCONT=1,\"IP\",\"";
        while (*q) c[n++] = *q++;
        for (q = apn; *q && n < 70; q++) c[n++] = *q;
        c[n++] = '"'; c[n] = 0;
        dm = 1; dm_dials++;
        if (dbaud != 9600 && !dfast) {                    /* 0.172: faster for the data call; the modem answers OK at the old speed first */
            char sp[24]; int k = 0; u32 v = dbaud; char t[12]; int tn = 0;
            for (const char *p2 = "AT+IPR="; *p2; ) sp[k++] = *p2++;
            do { t[tn++] = (char)('0' + v % 10); v /= 10; } while (v);
            while (tn) sp[k++] = t[--tn];
            sp[k] = 0;
            at(sp, P_DBAUD, 2000);
        }
        push(J_AT, P_NONE, 0, c, 5000);
        push(J_DATA, P_NONE, 0, 0, 40000);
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
    if (dm == 2) A(", data link (PPP)"); else if (dm == 1) A(", dialing data");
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
    { u8 lb2[12]; unsigned n = uart_modem_rx_count(), k = n < 12 ? n : 12;
      uart_modem_rx_last(lb2);
      kprintf("  UART now %u baud, %u bytes received from the modem since start%s", (unsigned)(dfast ? dbaud : baud), n, n ? ", last:" : " (nothing heard: power? wires? RX pin?)");
      for (unsigned i = 12 - k; i < 12 && n; i++) kprintf(" %02x", lb2[i]);
      if (n) { kprintf("  \""); for (unsigned i = 12 - k; i < 12; i++) kprintf("%c", lb2[i] >= 32 && lb2[i] < 127 ? lb2[i] : '.'); kprintf("\""); }
      kprintf("\n"); }
    kprintf("  data speed %u baud ('modem speed 9600|115200|230400|460800|921600'), UART overruns %u, ring drops %u\n", (unsigned)dbaud, uart_modem_overruns(), (unsigned)rx_drops);
    kprintf("  data (PPP, 'net lte'): APN '%s'%s%s, %u dials, %u failed, now %s\n", apn, apn_user[0] ? ", user " : "", apn_user, dm_dials, dm_fail,
            dm == 2 ? "connected" : dm == 1 ? "dialing" : dm == 3 ? "leaving data mode" : "not in use");
    kprintf("  numbers:");
    for (int i = 0; i < nn; i++) { kprintf(" %s", nums[i]); if (nans[i]) kprintf("(answers after %d s)", nans[i]); }
    kprintf("%s\n", nn ? "" : " none ('modem number add +421...')");
    kprintf("  auto answer: 'modem number answer <n> <s>|off'; an answered call is hung up after %d s%s\n", ans_max, ans_max ? "" : " (0 = never)");
    kprintf("  SMS on alarm %s, arm %s, disarm %s; call on alarm %s; SMS commands %s (ARM/HOME/DISARM <code>, STATUS, GPS)\n",
            sms_alarm ? "on" : "off", sms_arm ? "on" : "off", sms_disarm ? "on" : "off", do_call ? "on" : "off", cmds ? "on" : "off");
    kprintf("  MQTT %s: set/sms %s, set/call %s, set/at %s; SMS to %s, calls to %s, incoming calls from %s; call %s%s\n", mq_on ? "on" : "off", mq_sms ? "on" : "off", mq_call ? "on" : "off",
            mq_at ? "ON" : "off", mq_any_sms ? "ANY number" : "the list", mq_any_call ? "ANY number" : "the list", mq_in_any ? "ANY number" : "the list", cs_name(), cs_num[0] ? " " : "");
    if (cs_num[0]) kprintf("  call with %s\n", cs_num);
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
    } else if (!strcmp(a, "apn")) {
        if (argc > 2) {
            scopy(apn, argv[2], sizeof(apn));
            scopy(apn_user, argc > 3 && strcmp(argv[3], "none") ? argv[3] : "", sizeof(apn_user));
            scopy(apn_pass, argc > 4 && strcmp(argv[4], "none") ? argv[4] : "", sizeof(apn_pass));
            changed = 1;
        }
        kprintf("APN '%s'%s%s (data over LTE: 'net lte auto|on'; the operator's APN, e.g. internet)\n", apn, apn_user[0] ? ", user " : "", apn_user);
    } else if (!strcmp(a, "speed")) {
        if (argc > 2) {
            u32 k = 0; for (const char *q = argv[2]; *q >= '0' && *q <= '9'; q++) k = k * 10 + (u32)(*q - '0');
            if (k == 9600 || k == 115200 || k == 230400 || k == 460800 || k == 921600) { dbaud = k; changed = 1; }
            else { kprintf("speed: 9600, 115200, 230400, 460800 or 921600\n"); return; }
        }
        kprintf("data speed %u baud (command mode always 9600; higher = faster but the 8-byte UART FIFO may overrun: see the overrun count in 'modem')\n", (unsigned)dbaud);
    } else if (!strcmp(a, "number") && argc > 3) {
        if (!strcmp(argv[2], "add")) {
            if (nn >= MAXNUM) { kprintf("at most %d numbers\n", MAXNUM); return; }
            nans[nn] = 0;
            if (argc > 4 && !strcmp(argv[4], "answer")) { int s = argc > 5 ? 0 : 3; if (argc > 5) for (const char *q = argv[5]; *q >= '0' && *q <= '9'; q++) s = s * 10 + (*q - '0'); nans[nn] = s < 1 ? 3 : s > 30 ? 30 : s; }
            scopy(nums[nn++], argv[3], sizeof(nums[0]));
        } else if (!strcmp(argv[2], "del")) {
            int k = num_slot(argv[3]);
            if (k < 0) { kprintf("not in the list\n"); return; }
            for (int i = k; i < nn - 1; i++) { scopy(nums[i], nums[i + 1], sizeof(nums[0])); nans[i] = nans[i + 1]; }
            nn--;
        } else if (!strcmp(argv[2], "answer") && argc > 4) {         /* modem number answer <n> off|<seconds> */
            int k = num_slot(argv[3]);
            if (k < 0) { kprintf("not in the list ('modem number add <n>' first)\n"); return; }
            if (!strcmp(argv[4], "off")) nans[k] = 0;
            else { int s = 0; for (const char *q = argv[4]; *q >= '0' && *q <= '9'; q++) s = s * 10 + (*q - '0'); nans[k] = s < 1 ? 1 : s > 30 ? 30 : s; }
        } else { kprintf("modem number add <+421...> [answer [s]] | del <n> | answer <n> off|<s>\n"); return; }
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
        else if (!strcmp(argv[2], "mqtt")) mq_on = y;
        else if (!strcmp(argv[2], "mqtt_sms")) mq_sms = y;
        else if (!strcmp(argv[2], "mqtt_call")) mq_call = y;
        else if (!strcmp(argv[2], "mqtt_at")) mq_at = y;
        else if (!strcmp(argv[2], "mqtt_any")) mq_any_sms = mq_any_call = y;
        else if (!strcmp(argv[2], "mqtt_any_sms")) mq_any_sms = y;
        else if (!strcmp(argv[2], "mqtt_any_call")) mq_any_call = y;
        else if (!strcmp(argv[2], "mqtt_in_any")) mq_in_any = y;
        else if (!strcmp(argv[2], "answer_max")) { int k = 0; for (const char *q = argv[3]; *q >= '0' && *q <= '9'; q++) k = k * 10 + (*q - '0'); ans_max = k > 3600 ? 3600 : k; }
        else { kprintf("modem set answer_max <s>| sms_alarm|sms_arm|sms_disarm|call|commands|mqtt|mqtt_sms|mqtt_call|mqtt_at|mqtt_any|mqtt_any_sms|mqtt_any_call|mqtt_in_any on|off\n"); return; }
        if (!strncmp(argv[2], "mqtt", 4)) mqtt_rediscover();
        changed = 1;
    } else if (!strcmp(a, "inbox")) {                       /* 0.188 */
        if (argc > 2 && !strcmp(argv[2], "clear")) { modem_sms_action("clear", 0, 0, 0); kprintf("inbox cleared\n"); return; }
        if (argc > 4 && !strcmp(argv[2], "fake")) {         /* for tests: puts a received text into the inbox */
            char t[200]; int n = 0;
            for (int i = 4; i < argc && n < 190; i++) { for (const char *q = argv[i]; *q && n < 190; q++) t[n++] = *q; if (i + 1 < argc) t[n++] = ' '; }
            t[n] = 0; got_in++; inbox_add(0, argv[3], t, 0); kprintf("added\n"); return;
        }
        IL();
        if (!ib_n) kprintf("the inbox is empty (page /sms)\n");
        for (int i = ib_n - 1; i >= 0; i--)
            kprintf("%s%s %s %s: %s\n", ibx[i].dir ? "->" : "<-", ibx[i].unread ? " NEW" : "", ibx[i].when, ibx[i].who, ibx[i].text);
        IU();
        if (argc > 2 && !strcmp(argv[2], "read")) modem_sms_action("read", 0, 0, 0);
        return;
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
        modem_hangup_now();
        return;
    } else if (!strcmp(a, "at") && argc > 2) {
        if (!on) { kprintf("the modem is off ('modem on')\n"); return; }
        char c[100]; int n = 0;
        for (int i = 2; i < argc && n < 96; i++) { for (const char *s = argv[i]; *s && n < 96; s++) c[n++] = *s; if (i + 1 < argc) c[n++] = ' '; }
        c[n] = 0;
        push(J_AT, P_RAW, "AT", c, 10000);
        u64 end = timer_us() + 11000000;                  /* show the answer here */
        while (timer_us() < end) { modem_poll(); if (!busy && jt == jh) break; if (con_break()) break; }
        return;
    } else {
        kprintf("usage: modem                       status (signal, network, SIM, numbers)\n"
                "       modem on | off              the modem on GPIO14/15 (pins 8 TX, 10 RX) - takes the serial console\n"
                "       modem number add|del <n>    who gets the SMS / calls and may send commands (max %d)\n"
                "       modem number add <n> answer [s]   ... and its incoming calls are answered after s s of ringing (default 3)\n"
                "       modem number answer <n> <s>|off   auto answer of one listed number; 'modem set answer_max <s>' = hang up after s s\n"
                "       modem pin <pin>|none        the SIM PIN\n"
                "       modem set sms_alarm|sms_arm|sms_disarm|call|commands on|off\n"
                "       modem set mqtt|mqtt_sms|mqtt_call|mqtt_at|mqtt_any|mqtt_any_sms|mqtt_any_call|mqtt_in_any on|off   the MQTT topics (mqtt_at and mqtt_any_sms are off by default, mqtt_any_call is on)\n"
                "       modem sms <n> <text>        send an SMS (test)\n"
                "       modem call <n> | hangup     call (test)\n"
                "       modem at <command>          any AT command, the answer is printed\n"
                "  SMS commands from the listed numbers: ARM <code>, HOME <code>, DISARM <code>, STATUS, GPS, HELP\n", MAXNUM);
        return;
    }
    if (changed) kprintf(save() ? "(not saved: no SD card?)\n" : "(saved in /MODEM.TXT)\n");
    show();
}
