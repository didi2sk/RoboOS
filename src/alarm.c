/*
 * alarm.c - the burglar alarm in the kernel (0.120; before, only the SDK demo sdk/examples/alarm.c).
 *
 * Zones = contacts / PIR outputs on GPIO pins (internal pull-up, contact to GND; nc = normally closed, a door
 * contact: open = HIGH = triggered; no = normally open, a PIR relay: closed = LOW = triggered). Zone types:
 *   instant   alarm at once while armed (window)
 *   delay     starts the entry time while armed (the door you come in by); ignored in the exit time
 *   interior  like instant, but ignored in the exit / entry time (the hall PIR on the way to the keypad)
 *             and bypassed when armed "home" (you are inside)
 *   24h       alarm at any time, also disarmed (tamper, panic button) - on the opening edge
 * States: disarmed, exit (arming), armed away / home, entry (pending), alarm (triggered). After the siren
 * time the alarm re-arms by itself (zones still open are skipped until they close); the cause is kept as the
 * "alarm memory" until the next disarm. The armed state is kept in /ALARM.ST, so a power cut does not disarm.
 *
 * On an alarm: N photos 1 s apart (camera_take: /CAM/<date>/ and the first one to MQTT <base>/camera), then
 * a video clip of N seconds (camera_clip_start: MJPEG AVI in /CAM/<date>/), MQTT <base>/alarm/event JSON.
 * The entry time can take a photo too (who comes in). Sound on the jack: beeps in exit / entry time, the
 * last 10 s spoken, voice files from /ALARM (ARMING ARMED ENTRY ALARM DISARMED WRONG NOARM, 1..10), the
 * siren as a rising / falling tone; siren relay / LED on GPIO pins.
 *
 * Settings: /ALARM.TXT (the demo's format + state/photo/photos/video/entry_photo/mqtt); event log: /ALARM.LOG
 * (the last 48 lines, rewritten 2 s after a change). Control: shell 'alarm', the web page /alarm + JSON API
 * GET|POST /api/alarm (webapi.c, core 1), Home Assistant alarm_control_panel over MQTT (set/alarm).
 *
 * Cores: the state machine is in memory under the spinlock `ak`; arm / disarm can run on core 1 (web, MQTT:
 * the code check and the state change are memory only, the siren pin is a GPIO write); everything that needs
 * FAT, the sound or the camera is left in `fx` / queues for core 0 (alarm_poll from con_trygetc).
 */
#include "kernel.h"
#include "sd.h"
#include "bearssl.h"

static char remote[NET_NAME_MAX];                         /* 0.134: this board is a TERMINAL of that master ("" = no) */

#define MAXZ 16
enum { Z_INSTANT, Z_DELAY, Z_INTERIOR, Z_24H };
enum { DISARMED, EXIT_TIME, ARMED, ENTRY_TIME, ALARM };
static const char *const state_name[] = { "disarmed", "exit", "armed", "entry", "alarm" };
static const char *const type_name[] = { "instant", "delay", "interior", "24h" };

struct zone {
    int pin, type, nc;
    char name[24];
    int open, raw, opened, skip;            /* skip = open when re-armed: ignored until it closes */
    u64 raw_since;
};

/* settings */
static int on, exit_s = 30, entry_s = 20, siren_s = 180, siren_pin = 24, armed_pin = 23, sound = 1, volume = 80;
static int photo = 1, photos = 3, video_s = 10, entry_photo = 1, use_mqtt = 1;
static char code[16] = "1234";
static char voice[48] = "/ALARM";
static struct zone zones[MAXZ];
static int nz, loaded;
#define MAXCARD 16
static struct { char uid[24], name[24]; } cards[MAXCARD];
static int ncards;

/* state */
static volatile int state = DISARMED, amode;              /* amode 0 away, 1 home */
static u64 state_t;                                       /* timer_us when the state began */
static int siren_on, cause = -1, memory = -1, wrong;
static u64 locked_until;
static char cause_name[24], memory_name[24], last_photo[64], last_video[64];
static int ak;                                            /* spinlock */
static void lock(void)   { while (__atomic_test_and_set(&ak, __ATOMIC_ACQUIRE)) ; }
static void unlock(void) { __atomic_clear(&ak, __ATOMIC_RELEASE); }

/* work for core 0 */
#define FX_SAVE_ST   1                                    /* write /ALARM.ST */
#define FX_STOP_SND  2
#define FX_ALARM     4                                    /* photos + video + MQTT event */
#define FX_ENTRY     8                                    /* entry photo */
#define FX_SIREN_TST 16
static volatile int fx;
static char sayq[4][12];                                  /* voice files to play */
static volatile int sq_h, sq_t;

/* MQTT (core 1 sends) */
static volatile int mq_dirty = 1;
static char evq[4][200];
static volatile int eq_h, eq_t;

/* event log */
#define NLOG 48
static struct { char t[20]; char e[76]; } lg[NLOG];
static int lg_n, lg_h;                                    /* count, next slot */
static volatile int lg_dirty;
static u64 lg_save_at;

/* web config waiting for core 0 */
static char pend[6144];
static volatile int pend_on;

static void scopy(char *d, const char *s, int max) { int i = 0; for (; s[i] && i < max - 1; i++) d[i] = s[i]; d[i] = 0; }
static int to_int(const char *s, int *v) { int x = 0, k = 0; while (s[k] >= '0' && s[k] <= '9') { x = x * 10 + (s[k] - '0'); k++; } if (!k || s[k]) return -1; *v = x; return 0; }
static int is_space(char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; }

static void say(const char *name)                         /* any core: queue a voice file */
{
    int h = sq_h;
    if ((h + 1) % 4 == sq_t) return;
    scopy(sayq[h], name, sizeof(sayq[h]));
    __atomic_store_n(&sq_h, (h + 1) % 4, __ATOMIC_RELEASE);
}

/* one line in the log + on the console; caller holds the lock (or none needed on core 0 before core 1) */
static void event(const char *a, const char *b)
{
    char t[24];
    u64 now = clock_now();
    if (now) clock_format(t, now, 0);
    else { u32 s = (u32)(timer_us() / 1000000); int n = 0; t[n++] = '+';
           char d[12]; int k = 0; do d[k++] = (char)('0' + s % 10); while ((s /= 10)); while (k) t[n++] = d[--k];
           t[n++] = 's'; t[n] = 0; }
    char e[76]; int n = 0;
    for (const char *s = a; *s && n < 75; s++) e[n++] = *s;
    if (b && *b && n < 74) { e[n++] = ' '; for (const char *s = b; *s && n < 75; s++) e[n++] = *s; }
    e[n] = 0;
    scopy(lg[lg_h].t, t, sizeof(lg[lg_h].t));
    scopy(lg[lg_h].e, e, sizeof(lg[lg_h].e));
    lg_h = (lg_h + 1) % NLOG;
    if (lg_n < NLOG) lg_n++;
    lg_dirty = 1;
    con_color(state == ALARM ? COL_RED : state == DISARMED ? COL_GREEN : COL_YELLOW);
    kprintf("\n[ALARM %s] %s\n", t, e);
    con_color(COL_DEFAULT);
    mq_dirty = 1;
    display_poke();
}

static void mqtt_event(const char *ev, const char *zone, const char *file)   /* queue <base>/alarm/event */
{
    int h = eq_h;
    if ((h + 1) % 4 == eq_t) return;
    char *b = evq[h]; int n = 0;
    #define EA(s) do { const char *s_ = (s); while (*s_ && n < 196) { if (*s_ == '"' || *s_ == '\\') b[n++] = '\\'; b[n++] = *s_++; } } while (0)
    #define ER(s) do { const char *s_ = (s); while (*s_ && n < 196) b[n++] = *s_++; } while (0)
    ER("{\"event_type\":\""); EA(ev); ER("\"");
    if (zone && *zone) { ER(",\"zone\":\""); EA(zone); ER("\""); }
    if (file && *file) { ER(",\"photo\":\""); EA(file); ER("\""); }
    ER("}");
    b[n] = 0;
    #undef EA
    #undef ER
    __atomic_store_n(&eq_h, (h + 1) % 4, __ATOMIC_RELEASE);
}

/* ---------------- settings ---------------- */

static int cfg_text(char *b, int max, int with_code)
{
    int n = 0;
    #define P(s) do { const char *s_ = (s); while (*s_ && n < max - 1) b[n++] = *s_++; } while (0)
    #define PI(v) do { char d_[12]; int k_ = 0, x_ = (v); if (x_ < 0) { P("none"); break; } do d_[k_++] = (char)('0' + x_ % 10); while ((x_ /= 10)); while (k_ && n < max - 1) b[n++] = d_[--k_]; } while (0)
    P("# RoboOS alarm (shell 'alarm', web page /alarm)\r\n");
    P("state "); P(on ? "on" : "off"); P("\r\n");
    if (with_code == 1) { P("code "); P(code); P("\r\n"); }   /* 1 = the file, -2 = admin web (cards, no code), 0 = view */
    P("exit "); PI(exit_s); P("\r\nentry "); PI(entry_s); P("\r\nsiren "); PI(siren_s);
    P("\r\nsiren_pin "); PI(siren_pin); P("\r\narmed_pin "); PI(armed_pin);
    P("\r\nsound "); P(sound ? "on" : "off"); P("\r\nvolume "); PI(volume);
    P("\r\nvoice "); P(voice[0] ? voice : "none");
    P("\r\nphoto "); P(photo ? "on" : "off"); P("\r\nphotos "); PI(photos); P("\r\nvideo "); PI(video_s);
    P("\r\nentry_photo "); P(entry_photo ? "on" : "off"); P("\r\nmqtt "); P(use_mqtt ? "on" : "off");
    if (remote[0]) { P("\r\nremote "); P(remote); }
    P("\r\n# zone <gpio> <instant|delay|interior|24h> <nc|no> <name>\r\n");
    for (int i = 0; i < nz; i++) {
        P("zone "); PI(zones[i].pin); P(" "); P(type_name[zones[i].type]); P(zones[i].nc ? " nc " : " no "); P(zones[i].name); P("\r\n");
    }
    { char a[160]; access_text(a, sizeof(a)); if (a[0]) { P("# keypad gpio <4 rows> <3-4 cols> | keypad i2c [addr] [swap] | rfid rc522 [rst] | rfid wiegand <d0> <d1>\r\n"); P(a); } }
    if (with_code > 0 || with_code == -2) for (int i = 0; i < ncards; i++) { P("card "); P(cards[i].uid); P(" "); P(cards[i].name); P("\r\n"); }
    b[n] = 0;
    #undef P
    #undef PI
    return n;
}

static int pin_ok(int p) { return p >= 2 && p <= 27; }

/* parse a settings text into the globals; err = the first problem (0 = none). Zones are replaced. */
static void parse(char *p, int keep_code, char *err, int emax)
{
    struct zone nzs[MAXZ];
    int nn = 0, nc = 0;
    static struct { char uid[24], name[24]; } ncs[MAXCARD];
    char *off1[2] = { "keypad", "off" }, *off2[2] = { "rfid", "off" }, *off3[2] = { "knob", "off" };
    access_set(2, off1); access_set(2, off2); access_set(2, off3);             /* the readers come from the text too */
    remote[0] = 0;
    if (err) err[0] = 0;
    while (*p) {
        char *w[5]; int k = 0;
        char *line = p;
        while (*p && *p != '\n') p++;
        if (*p) *p++ = 0;
        char *q = line;
        while (*q && k < 5) {
            while (is_space(*q)) *q++ = 0;
            if (!*q || *q == '#') break;
            w[k++] = q;
            if (k == 5) break;
            while (*q && !is_space(*q)) q++;
        }
        if (!k) continue;
        if (k == 5) { char *e = w[4] + strlen(w[4]); while (e > w[4] && is_space(e[-1])) *--e = 0; }
        for (int i = 1; i < k && i < 4; i++) { char *e = w[i]; while (*e && !is_space(*e)) e++; *e = 0; }
        int v = 0, num = k > 1 && !to_int(w[1], &v), none = k > 1 && !strcmp(w[1], "none");
        const char *x = w[0];
        #define BAD(m) do { if (err && !err[0]) { scopy(err, m, emax); int l_ = (int)strlen(err); scopy(err + l_, x, emax - l_); } } while (0)
        if (!strcmp(x, "state") && k > 1) on = !strcmp(w[1], "on");
        else if (!strcmp(x, "code") && k > 1) { if (!keep_code && strlen(w[1]) >= 4) scopy(code, w[1], sizeof(code)); else if (!keep_code) BAD("code: at least 4 characters - "); }
        else if (!strcmp(x, "exit") && num && v <= 600) exit_s = v;
        else if (!strcmp(x, "entry") && num && v <= 600) entry_s = v;
        else if (!strcmp(x, "siren") && num && v <= 3600) siren_s = v;
        else if (!strcmp(x, "siren_pin") && (none || (num && pin_ok(v)))) siren_pin = none ? -1 : v;
        else if (!strcmp(x, "armed_pin") && (none || (num && pin_ok(v)))) armed_pin = none ? -1 : v;
        else if ((!strcmp(x, "sound") || !strcmp(x, "beep")) && k > 1) sound = !strcmp(w[1], "on");
        else if (!strcmp(x, "volume") && num && v <= 100) volume = v;
        else if (!strcmp(x, "voice") && k > 1) scopy(voice, none ? "" : w[1], sizeof(voice));
        else if (!strcmp(x, "photo") && k > 1) photo = !strcmp(w[1], "on");
        else if (!strcmp(x, "photos") && num && v >= 1 && v <= 10) photos = v;
        else if (!strcmp(x, "video") && num && v <= 120) video_s = v;
        else if (!strcmp(x, "entry_photo") && k > 1) entry_photo = !strcmp(w[1], "on");
        else if (!strcmp(x, "mqtt") && k > 1) use_mqtt = !strcmp(w[1], "on");
        else if (!strcmp(x, "port")) ;                    /* the demo program's TCP port - not used here */
        else if (!strcmp(x, "remote") && k > 1) scopy(remote, none || !strcmp(w[1], "off") ? "" : w[1], sizeof(remote));
        else if (!strcmp(x, "keypad") || !strcmp(x, "rfid") || !strcmp(x, "knob")) {
            char *ww[12]; int kk = 0;
            for (int i = 0; i < k && i < 4; i++) ww[kk++] = w[i];
            if (k == 5) for (char *q2 = w[4]; *q2 && kk < 12; ) {   /* the rest of the line: more words */
                while (is_space(*q2)) *q2++ = 0;
                if (!*q2) break;
                ww[kk++] = q2;
                while (*q2 && !is_space(*q2)) q2++;
            }
            if (access_set(kk, ww)) BAD("keypad / rfid: see 'alarm help' - ");
        }
        else if (!strcmp(x, "card") && k >= 2) {
            int l = (int)strlen(w[1]), okh = l >= 4 && l <= 20;
            for (int i = 0; i < l; i++) { char c = w[1][i]; if (c >= 'A' && c <= 'F') w[1][i] = (char)(c + 32); else if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) okh = 0; }
            if (!okh) { BAD("card: the number in hex - "); continue; }
            if (nc >= MAXCARD) { BAD("too many cards (16) - "); continue; }
            scopy(ncs[nc].uid, w[1], sizeof(ncs[nc].uid));
            char nm[48] = "";
            if (k >= 3) { scopy(nm, w[2], sizeof(nm)); for (int i = 3; i < k; i++) { int l2 = (int)strlen(nm); if (l2 < 46) { nm[l2] = ' '; scopy(nm + l2 + 1, w[i], (int)sizeof(nm) - l2 - 1); } } }
            scopy(ncs[nc].name, nm[0] ? nm : "card", sizeof(ncs[nc].name));
            for (char *c = ncs[nc].name; *c; c++) if ((u8)*c < 32 || (u8)*c > 126 || *c == '"' || *c == '\\') *c = '_';
            nc++;
        }
        else if (!strcmp(x, "zone") && k >= 4) {
            int pin;
            if (to_int(w[1], &pin) || !pin_ok(pin)) { BAD("zone: GPIO 2-27 - "); continue; }
            if (nn >= MAXZ) { BAD("too many zones (16) - "); continue; }
            int dup = 0; for (int i = 0; i < nn; i++) if (nzs[i].pin == pin) dup = 1;
            if (dup) { BAD("zone: the same GPIO twice - "); continue; }
            struct zone *z = &nzs[nn];
            memset(z, 0, sizeof(*z));
            z->pin = pin;
            z->type = !strcmp(w[2], "delay") ? Z_DELAY : !strcmp(w[2], "24h") ? Z_24H : !strcmp(w[2], "interior") ? Z_INTERIOR : Z_INSTANT;
            z->nc = strcmp(w[3], "no") != 0;
            scopy(z->name, k == 5 && w[4][0] ? w[4] : "zone", sizeof(z->name));
            for (char *c = z->name; *c; c++) if ((u8)*c < 32 || (u8)*c > 126 || *c == '"' || *c == '\\') *c = '_';
            nn++;
        } else BAD("not understood: ");
        #undef BAD
    }
    for (int i = 0; i < nn; i++) {
        /* keep the debounced state of a zone that stays on the same pin */
        for (int j = 0; j < nz; j++) if (zones[j].pin == nzs[i].pin && zones[j].nc == nzs[i].nc) {
            nzs[i].open = zones[j].open; nzs[i].raw = zones[j].raw; nzs[i].raw_since = zones[j].raw_since; nzs[i].skip = zones[j].skip; }
    }
    memcpy(zones, nzs, sizeof(nzs));
    nz = nn;
    for (int i = 0; i < nc; i++) memcpy(&cards[i], &ncs[i], sizeof(cards[i]));
    ncards = nc;
    if (siren_pin >= 0 && siren_pin == armed_pin) armed_pin = -1;
}

/* 0.131: a zone whose pin the keypad / card reader / siren / LED uses is not watched (the keypad pushed onto
 * header pins 23-37 takes GPIO 5 = IN4 of 'alarm shield') */
static int zone_off(const struct zone *z) { return access_uses_pin(z->pin) || z->pin == siren_pin || z->pin == armed_pin; }

/* print the pin clashes (after a settings change and in 'alarm') */
static void conflicts(void)
{
    for (int i = 0; i < nz; i++) {
        const struct zone *z = &zones[i];
        if (!zone_off(z)) continue;
        con_color(COL_YELLOW);
        kprintf("  !! zone '%s' on GPIO%d: that pin is used by the %s - the zone is NOT watched (move it: alarm zone del %d)\n",
                z->name, z->pin, access_uses_pin(z->pin) ? "keypad / card reader" : "siren / LED", z->pin);
        con_color(COL_DEFAULT);
    }
    int out[2] = { siren_pin, armed_pin };
    for (int i = 0; i < 2; i++)
        if (out[i] >= 0 && access_uses_pin(out[i])) {
            con_color(COL_YELLOW);
            kprintf("  !! the %s output is on GPIO%d, which the keypad / knob reads (change %s in the settings or the keypad pins)\n",
                    i ? "LED" : "siren", out[i], i ? "armed_pin" : "siren_pin");
            con_color(COL_DEFAULT);
        }
    for (int p = 0; p < 28; p++) {                        /* 0.153: the lock's relay / button / door contact */
        if (!lock_uses_pin(p)) continue;
        const char *w = access_uses_pin(p) ? "the keypad / card reader" : p == siren_pin ? "the siren" : p == armed_pin ? "the alarm LED" : p == doorbell_pin() ? "the doorbell button" : 0;
        for (int i = 0; i < nz && !w; i++) if (zones[i].pin == p) w = "an alarm zone";
        if (!w) continue;
        con_color(COL_YELLOW);
        kprintf("  !! GPIO%d is used by the door lock AND by %s - change one of them ('lock', 'alarm set', 'doorbell')\n", p, w);
        con_color(COL_DEFAULT);
    }
    int db = doorbell_pin();
    if (db >= 0 && access_uses_pin(db)) {
        con_color(COL_YELLOW);
        kprintf("  !! the doorbell button is on GPIO%d, which the keypad uses - its keys would ring ('doorbell off' or 'doorbell pin <n>')\n", db);
        con_color(COL_DEFAULT);
    }
}

static void setup_pins(void)
{
    if (siren_pin >= 0) { gpio_func(siren_pin, 1); gpio_set(siren_pin, siren_on); }
    if (armed_pin >= 0) { gpio_func(armed_pin, 1); gpio_set(armed_pin, 0); }
    for (int i = 0; i < nz; i++) {
        struct zone *z = &zones[i];
        if (zone_off(z)) { z->open = z->raw = z->opened = 0; continue; }
        gpio_func(z->pin, 0);
        gpio_pull(z->pin, 2);
    }
    delay_us(2000);
    for (int i = 0; i < nz; i++) {
        struct zone *z = &zones[i];
        if (zone_off(z)) continue;
        int lv = gpio_get(z->pin);
        int t = z->nc ? lv : !lv;
        if (!z->raw_since) { z->raw = z->open = t; z->raw_since = timer_us(); }
    }
    access_setup();
}

static int save_cfg(void)
{
    static char b[2048];
    int n = cfg_text(b, sizeof(b), 1);
    return !fat_mounted() || fat_write_file("/ALARM.TXT", b, (u32)n);
}

static void save_state(void)
{
    const char *s = (state == DISARMED || !on) ? "off\r\n" : amode ? "home\r\n" : "away\r\n";
    if (fat_mounted()) fat_write_file("/ALARM.ST", s, (u32)strlen(s));
}

static void load(void)
{
    loaded = 1;
    static char b[2048];
    struct fat_file f;
    if (!fat_mounted() || fat_open("/ALARM.TXT", &f)) return;
    int n = fat_read(&f, b, sizeof(b) - 1);
    if (n <= 0) return;
    b[n] = 0;
    char e[80];
    parse(b, 0, e, sizeof(e));
    if (e[0]) kprintf("/ALARM.TXT: %s\n", e);
}

static void log_load(void)
{
    static char b[NLOG * 100];
    struct fat_file f;
    if (!fat_mounted() || fat_open("/ALARM.LOG", &f)) return;
    int n = fat_read(&f, b, sizeof(b) - 1);
    if (n <= 0) return;
    b[n] = 0;
    for (char *p = b; *p; ) {
        char *l = p;
        while (*p && *p != '\n') p++;
        if (*p) *p++ = 0;
        int ll = (int)strlen(l);
        while (ll && (l[ll - 1] == '\r')) l[--ll] = 0;
        if (ll < 21 || l[19] != ' ') continue;            /* "YYYY-MM-DD HH:MM:SS text" */
        l[19] = 0;
        scopy(lg[lg_h].t, l, sizeof(lg[lg_h].t));
        scopy(lg[lg_h].e, l + 20, sizeof(lg[lg_h].e));
        lg_h = (lg_h + 1) % NLOG;
        if (lg_n < NLOG) lg_n++;
    }
}

static void log_save(void)
{
    static char b[NLOG * 100];
    int n = 0;
    lock();
    for (int i = 0; i < lg_n; i++) {
        int j = (lg_h - lg_n + i + NLOG) % NLOG;
        const char *t = lg[j].t;
        char tb[20]; int tl = (int)strlen(t);
        if (tl != 19) { scopy(tb, "0000-00-00 00:00:00", 20); t = tb; }   /* no clock: keep the line shape */
        for (const char *s = t; *s; s++) b[n++] = *s;
        b[n++] = ' ';
        for (const char *s = lg[j].e; *s; s++) b[n++] = *s;
        b[n++] = '\r'; b[n++] = '\n';
    }
    lg_dirty = 0;
    unlock();
    if (fat_mounted()) fat_write_file("/ALARM.LOG", b, (u32)n);
}

/* ---------------- state changes (any core, under the lock) ---------------- */

static void siren(int s)
{
    if (siren_on == s) return;
    siren_on = s;
    if (siren_pin >= 0) gpio_set(siren_pin, s);
    if (!s) fx |= FX_STOP_SND;
}

static void set_state(int s) { state = s; state_t = timer_us(); mq_dirty = 1; }

static int act_user = 1;                                  /* 0.146: Contact ID user: 1 = the code, 11.. = cards */
static void start_alarm(int zi, const char *why)
{
    pco_event(1, zi < 0 ? 120 : zones[zi].type == Z_24H ? 133 : 130, zi < 0 ? 0 : zi + 1);
    cause = zi;
    scopy(cause_name, zi >= 0 ? zones[zi].name : why, sizeof(cause_name));
    scopy(memory_name, cause_name, sizeof(memory_name));
    memory = 1;
    set_state(ALARM);
    siren(1);
    event("ALARM!", cause_name);
    say("ALARM");
    { char m[64] = "ALARM: "; scopy(m + 7, cause_name, (int)sizeof(m) - 7); modem_event(1, m); notify_event(1, m); }   /* 0.144 */
    fx |= FX_ALARM;
}

static int code_ok(const char *c)                        /* the same time for a right and a wrong code */
{
    int a = (int)strlen(c), b = (int)strlen(code), d = a ^ b;
    for (int i = 0; i < b; i++) d |= (i < a ? c[i] : 0) ^ code[i];
    return d == 0;
}

static const char card_ok[] = "\001card";              /* act(): a known card instead of the code */

/* what: 1 arm, 2 disarm, 3 panic; mode 0 away / 1 home; 1 = done, 0 = refused (msg says why) */
static int act(int what, int mode, const char *c, const char *who, char *msg, int mmax)
{
    lock();
    int r = 0;
    if (!on) { scopy(msg, "the alarm is off ('alarm on' / the web page)", mmax); goto out; }
    if (what == 3) {
        if (state == ALARM) { scopy(msg, "already in alarm", mmax); goto out; }
        start_alarm(-1, "panic");
        event("panic from", who);
        scopy(msg, "ALARM (panic)", mmax); r = 1; goto out;
    }
    if (c != card_ok && locked_until && timer_us() < locked_until) { scopy(msg, "code blocked for a while (too many wrong codes)", mmax); goto out; }
    if (c != card_ok && !code_ok(c ? c : "")) {
        scopy(msg, "wrong code", mmax);
        event("wrong code from", who);
        say("WRONG");
        if (++wrong >= 5) { locked_until = timer_us() + 60000000ULL; wrong = 0; event("code blocked for 60 s", ""); pco_event(1, 461, 0); }
        goto out;
    }
    wrong = 0;
    if (what == 1) {
        if (state != DISARMED) { scopy(msg, "already armed", mmax); goto out; }
        for (int i = 0; i < nz; i++) {
            struct zone *z = &zones[i];
            if (!z->open || z->type != Z_INSTANT) continue;   /* delay / interior: the way out; 24h: always watched anyway */
            scopy(msg, "cannot arm, open: ", mmax);
            int l = (int)strlen(msg); scopy(msg + l, z->name, mmax - l);
            event(msg, "");
            say("NOARM");
            goto out;
        }
        amode = mode ? 1 : 0;
        pco_event(3, amode ? 441 : 401, act_user);
        for (int i = 0; i < nz; i++) zones[i].skip = 0;
        memory = -1; memory_name[0] = 0; cause = -1;
        set_state(exit_s > 0 ? EXIT_TIME : ARMED);
        event(exit_s > 0 ? (amode ? "arming (home), exit time, by" : "arming, exit time, by") : (amode ? "ARMED (home) by" : "ARMED by"), who);
        say(exit_s > 0 ? "ARMING" : "ARMED");
        { char m[64]; scopy(m, amode ? "armed (home) by " : "armed by ", sizeof(m)); int l = (int)strlen(m); scopy(m + l, who, (int)sizeof(m) - l); modem_event(2, m); notify_event(2, m); }
        scopy(msg, exit_s > 0 ? "exit time started" : "armed", mmax);
        fx |= FX_SAVE_ST;
        r = 1;
    } else {
        if (state == DISARMED && !siren_on) { scopy(msg, "already disarmed", mmax); r = 1; goto out; }
        if (state == ALARM) pco_event(1, 406, act_user);   /* cancel */
        pco_event(1, amode ? 441 : 401, act_user);
        siren(0);
        set_state(DISARMED);
        cause = -1;
        event("DISARMED by", who);
        say("DISARMED");
        { char m[64] = "disarmed by "; scopy(m + 12, who, (int)sizeof(m) - 12); modem_event(3, m); notify_event(3, m); }
        scopy(msg, memory_name[0] ? "disarmed - there WAS an alarm: " : "disarmed", mmax);
        if (memory_name[0]) { int l = (int)strlen(msg); scopy(msg + l, memory_name, mmax - l); }
        fx |= FX_SAVE_ST;
        r = 1;
    }
out:
    unlock();
    return r;
}

/* 0.144: an SMS from a listed number (modem.c, core 0): ARM / HOME / DISARM <code>, STATUS, HELP; reply = the answer */
int alarm_sms_cmd(const char *text, const char *from, char *reply, int max)
{
    char w[4][24]; int k = 0;
    for (const char *p = text; *p && k < 4; ) {
        while (*p == ' ') p++;
        if (!*p) break;
        int n = 0;
        while (*p && *p != ' ' && n < 23) { char c = *p++; w[k][n++] = c >= 'a' && c <= 'z' ? (char)(c - 32) : c; }
        while (*p && *p != ' ') p++;
        w[k++][n] = 0;
    }
    char who[40] = "SMS "; scopy(who + 4, from, (int)sizeof(who) - 4);
    char msg[80] = "";
    /* 0.188 words: ARM / ZAPNI / AKTIVUJ (+ DOMA = home), HOME, DISARM / VYPNI / DEAKTIVUJ, STATUS / STAV; the word ALARM may follow
     * ("ZAPNI ALARM 1234", "VYPNI 1234", "ZAPNI DOMA 1234"); the code is the next word */
    int verb = 0, home = 0, j = 1;                         /* 1 arm, 2 disarm, 3 status */
    if (k >= 1) {
        const char *v = w[0];
        if (!strcmp(v, "ARM") || !strcmp(v, "ZAPNI") || !strcmp(v, "AKTIVUJ") || !strcmp(v, "ZABEZPEC")) verb = 1;
        else if (!strcmp(v, "HOME") || !strcmp(v, "DOMA")) { verb = 1; home = 1; }
        else if (!strcmp(v, "DISARM") || !strcmp(v, "VYPNI") || !strcmp(v, "DEAKTIVUJ") || !strcmp(v, "ODOMKNI")) verb = 2;
        else if (!strcmp(v, "STATUS") || !strcmp(v, "STAV")) verb = 3;
        while (k > j && (!strcmp(w[j], "ALARM") || !strcmp(w[j], "DOMA") || !strcmp(w[j], "HOME") || !strcmp(w[j], "DOMOV"))) {
            if (verb == 1 && strcmp(w[j], "ALARM")) home = 1;
            j++;
        }
    }
    if ((verb == 1 || verb == 2) && k > j) {
        char code_in[24]; int n = 0;                       /* the code as typed (digits) */
        for (int i = 0; w[j][i] && n < 23; i++) code_in[n++] = w[j][i]; code_in[n] = 0;
        act(verb == 2 ? 2 : 1, home, code_in, who, msg, sizeof(msg));
    } else if (verb == 3) msg[0] = 0;
    else {
        scopy(reply, "RoboOS: ARM <code>, HOME <code>, DISARM <code>, STATUS, GPS (also ZAPNI / DOMA / VYPNI / STAV)", max);
        return 0;
    }
    /* answer: what happened + the state now (+ open zones) */
    int n = 0;
    #define A(s) do { const char *s_ = (s); while (*s_ && n < max - 1) reply[n++] = *s_++; } while (0)
    if (msg[0]) { A(msg); A(". "); }
    A("Now: "); A(alarm_state_text());
    int any = 0;
    lock();
    for (int i = 0; i < nz; i++) if (zones[i].open && !zone_off(&zones[i])) { A(any ? ", " : ". Open: "); A(zones[i].name); any = 1; }
    unlock();
    #undef A
    reply[n] = 0;
    return 1;
}

/* ---------------- keypad + cards (0.121, core 0) ---------------- */

static int key_remote;                                    /* key_in from a terminal: no beep on the master */
static const char *key_src = "";                          /* 0.153: the terminal's name ("" = this board's keypad) */
static char kbuf[16];                                     /* the code being typed */
static int klen;
static u64 kat, kmsg_until, learn_until;
static char kmsg[40];
static int cfg_dirty;

static void kmsg_set(const char *m) { scopy(kmsg, m, sizeof(kmsg)); kmsg_until = timer_us() + 4000000; display_poke(); }

static void key_in(char k, const char *who)
{
    u64 t = timer_us();
    if (klen && t - kat > 10000000) klen = 0;             /* 10 s without a key: start again */
    kat = t;
    if (sound && !key_remote && !sound_is_exclusive()) sound_tone(1800, 40);
    char msg[80];
    int r = -1;
    if (k >= '0' && k <= '9') {
        if (klen < 15) kbuf[klen++] = k;
        kbuf[klen] = 0;
        char st[20]; int i = 0; for (; i < klen && i < 15; i++) st[i] = '*'; st[i] = 0;
        kprintf("\r[KEYPAD] code: %s ", st);          /* 0.133: stars on the console too (one line, rewritten) */
        display_poke();
        return;
    }
    if (k == '<') {                                       /* 0.145: knob BACK = delete the last digit */
        if (klen) klen--;
        kbuf[klen] = 0;
        char st[20]; int i = 0; for (; i < klen && i < 15; i++) st[i] = '*'; st[i] = 0;
        kprintf("\r[KEYPAD] code: %s  ", st);
        display_poke();
        return;
    }
    if (k == '*' || k == 'C') { klen = 0; kmsg_set("cleared"); kprintf("\n[KEYPAD] cleared\n"); return; }
    if (!klen) { kmsg_set(k == '#' ? "type the code, then #" : "type the code first"); kprintf("\n[KEYPAD] %s\n", kmsg); return; }
    kbuf[klen] = 0;
    if (k == '#' && lock_is_on()) {                       /* 0.153: a door user's code opens the door (lock.c) */
        int dis = 0; char lw[24] = "";
        int lr = lock_code(kbuf, key_src, msg, sizeof(msg), &dis, lw, sizeof(lw));
        if (lr == 0 && !on) { lock_unknown("wrong code", key_src); scopy(msg, "wrong code", sizeof(msg)); lr = -1; }
        if (lr) {
            for (int i = 0; i < 16; i++) kbuf[i] = 0;
            klen = 0;
            if (lr == 1 && dis && on && state != DISARMED) { char m2[80]; act_user = 2; act(2, 0, card_ok, lw, m2, sizeof(m2)); act_user = 1; }
            kprintf("\n");
            kmsg_set(msg);
            return;
        }
    }
    if (k == '#') r = act(state == DISARMED ? 1 : 2, 0, kbuf, who, msg, sizeof(msg));
    else if (k == 'A') r = act(1, 0, kbuf, who, msg, sizeof(msg));
    else if (k == 'B') r = act(1, 1, kbuf, who, msg, sizeof(msg));
    else if (k == 'D') r = act(2, 0, kbuf, who, msg, sizeof(msg));
    for (int i = 0; i < 16; i++) kbuf[i] = 0;
    klen = 0;
    if (r >= 0) kmsg_set(msg);
}

static void card_in(const char *uid0, const char *src)
{
    char msg[80], who[48], uid[24];
    int ul = 0;
    for (; uid0[ul] && ul < 23; ul++) { char c = uid0[ul]; uid[ul] = c >= 'A' && c <= 'F' ? (char)(c + 32) : c; }
    uid[ul] = 0;
    int k = -1;
    for (int i = 0; i < ncards; i++) if (!strcmp(cards[i].uid, uid)) k = i;
    if (lock_is_on()) {                                   /* 0.153: a door user's card opens the door (lock.c) */
        int dis = 0; char lw[24] = "";
        int lr = lock_card(uid, src, msg, sizeof(msg), &dis, lw, sizeof(lw));
        if (lr == 0 && !on) { { char uw[40] = "unknown card "; scopy(uw + 13, uid, (int)sizeof(uw) - 13); lock_unknown(uw, src); } scopy(msg, "unknown card", sizeof(msg)); lr = -1; }
        if (lr) {
            if (lr == 1 && dis && on && state != DISARMED) { char m2[80]; act_user = 2; act(2, 0, card_ok, lw, m2, sizeof(m2)); act_user = 1; }
            kmsg_set(msg);
            return;
        }
    }
    if (learn_until && timer_us() < learn_until) {
        learn_until = 0;
        if (k >= 0) { kmsg_set("card already known"); kprintf("\n[ALARM] card %s is already known (%s)\n", uid, cards[k].name); return; }
        if (ncards >= MAXCARD) { kmsg_set("too many cards"); return; }
        lock();
        scopy(cards[ncards].uid, uid, sizeof(cards[0].uid));
        char nm[24] = "card "; int l = 5; int v = ncards + 1; if (v >= 10) nm[l++] = (char)('0' + v / 10); nm[l++] = (char)('0' + v % 10); nm[l] = 0;
        scopy(cards[ncards].name, nm, sizeof(cards[0].name));
        ncards++;
        event("card learned:", uid);
        unlock();
        cfg_dirty = 1;
        kmsg_set("card learned");
        if (sound) sound_tone(2400, 300);
        return;
    }
    if (k < 0) {
        lock();
        scopy(who, "unknown card ", sizeof(who)); int l = (int)strlen(who); scopy(who + l, uid, (int)sizeof(who) - l);
        event(who, src);
        say("WRONG");
        if (++wrong >= 5) { locked_until = timer_us() + 60000000ULL; wrong = 0; event("code blocked for 60 s", ""); }
        unlock();
        kmsg_set("unknown card");
        return;
    }
    scopy(who, cards[k].name, sizeof(who));
    act_user = 11 + k;
    act(state == DISARMED ? 1 : 2, 0, card_ok, who, msg, sizeof(msg));
    act_user = 1;
    kmsg_set(msg);
}

static void readers(void)
{
    char key, uid[24];
    for (int i = 0; i < 4; i++) {
        int e = access_poll(&key, uid, sizeof(uid));
        if (!e) break;
        if (e == 1) { doorbell_touch(key); key_in(key, "keypad"); }   /* 0.157: the pad may also be the bell */
        else card_in(uid, "");
    }
    if (cfg_dirty) { cfg_dirty = 0; if (save_cfg()) kprintf("[ALARM] /ALARM.TXT not saved (no SD card?)\n"); }
}

int alarm_is_on(void) { return on || remote[0] || lock_is_on(); }
const char *alarm_state_text(void)                        /* 0.128: the home page */
{
    if (!on) return "off";
    return state == DISARMED ? "disarmed" : state == EXIT_TIME ? "arming" : state == ENTRY_TIME ? "entry time" :
           state == ALARM ? "ALARM" : amode ? "armed (home)" : "armed";
}

/* the display's alarm screen (display.c, core 0): up to 4 rows of `cols` characters */
static int term_display(char l[4][40], int cols);

static int local_display(char l[4][40], int cols);

int alarm_display(char l[4][40], int cols)
{
    for (int i = 0; i < 4; i++) l[i][0] = 0;
    if (remote[0]) return term_display(l, cols);
    return local_display(l, cols);
}

static int local_display(char l[4][40], int cols)
{
    u64 t = timer_us();
    for (int i = 0; i < 4; i++) l[i][0] = 0;
    char b[48];
    if (!on) {
        if (!lock_is_on()) { scopy(l[0], "alarm off", 40); return 1; }
        int kd0;                                          /* 0.153: door access only */
        scopy(l[0], "DOOR", cols + 1);
        if (klen && t - kat < 10000000) { scopy(b, "Code: ", sizeof(b)); int n = 6; for (int i = 0; i < klen && n < 36; i++) b[n++] = '*'; b[n] = 0; }
        else if (access_knob(&kd0)) { scopy(b, "Code: [ ]", sizeof(b)); b[7] = (char)('0' + kd0); }
        else if (kmsg_until > t) scopy(b, kmsg, sizeof(b));
        else if (!lock_display(b, sizeof(b))) scopy(b, "code + # or a card", sizeof(b));
        scopy(l[1], b, cols + 1);
        u64 now0 = clock_now();
        if (now0) { char tb[32]; clock_format(tb, now0, 0); scopy(l[2], tb + 11, cols + 1); tb[10] = 0; scopy(l[3], tb, cols + 1); return 4; }
        return 2;
    }
    int left = (state == EXIT_TIME ? exit_s : entry_s) - (int)((t - state_t) / 1000000);
    if (left < 0) left = 0;
    if (state == EXIT_TIME || state == ENTRY_TIME) {
        scopy(b, state == EXIT_TIME ? "EXIT " : "ENTRY ", sizeof(b));
        int n = (int)strlen(b); if (left >= 100) b[n++] = (char)('0' + left / 100); if (left >= 10) b[n++] = (char)('0' + left / 10 % 10);
        b[n++] = (char)('0' + left % 10); b[n++] = ' '; b[n++] = 's'; b[n] = 0;
    } else scopy(b, state == DISARMED ? "DISARMED" : state == ALARM ? "!! ALARM !!" : amode ? "ARMED home" : "ARMED", sizeof(b));
    scopy(l[0], b, cols + 1);
    int kd;
    if (klen && t - kat < 10000000) { scopy(b, "Code: ", sizeof(b)); int n = 6; for (int i = 0; i < klen && n < 36; i++) b[n++] = '*'; b[n] = 0;
                                      if (access_knob(&kd)) { b[n++] = '['; b[n++] = (char)('0' + kd); b[n++] = ']'; b[n] = 0; } }
    else if (access_knob(&kd)) { scopy(b, "Code: [ ]", sizeof(b)); b[7] = (char)('0' + kd); }
    else if (kmsg_until > t) scopy(b, kmsg, sizeof(b));
    else if (state != ALARM && lock_display(b, sizeof(b))) ;
    else if ((state == ALARM || state == ENTRY_TIME) && cause_name[0]) scopy(b, cause_name, sizeof(b));
    else if (learn_until > t) scopy(b, "show the new card", sizeof(b));
    else {
        int o = 0, k = -1; for (int i = 0; i < nz; i++) if (zones[i].open && !zones[i].skip) { o++; if (k < 0) k = i; }
        if (o == 1) { scopy(b, zones[k].name, sizeof(b)); int n = (int)strlen(b); scopy(b + n, " open", (int)sizeof(b) - n); }
        else if (o) { scopy(b, "open zones: ", sizeof(b)); int n = (int)strlen(b); b[n++] = (char)('0' + o / 10 % 10); b[n++] = (char)('0' + o % 10); b[n] = 0; if (b[n - 2] == '0') { b[n - 2] = b[n - 1]; b[n - 1] = 0; } }
        else scopy(b, memory_name[0] ? "was: " : "all closed", sizeof(b));
        if (!o && memory_name[0]) { int n = (int)strlen(b); scopy(b + n, memory_name, (int)sizeof(b) - n); }
    }
    scopy(l[1], b, cols + 1);
    u64 now = clock_now();
    if (now) { char tb[32]; clock_format(tb, now, 0); scopy(l[2], tb + 11, cols + 1); tb[10] = 0; scopy(l[3], tb, cols + 1); return 4; }
    return 2;
}

/* ---------------- 0.134: terminals - another RoboOS board as the keypad + display ----------------
 * Same kernel; `alarm remote <master>` makes a board a terminal: its keypad / card reader go to the master as
 * RoboOS messages ("ALM K <key>", "ALM C <uid>", "ALM H" = hello every 20 s), the master answers with what its own
 * display shows ("ALM S line0|line1") on every change and every 5 s; the terminal shows it, beeps in the exit /
 * entry time and wails in an alarm. Messages = net.c raw Ethernet frames with ACK (no IP needed, names only). */
#define MAXTERM 6
static struct { char name[NET_NAME_MAX]; u64 seen, sent_at, quiet; char last[100]; int fails; } terms[MAXTERM];
static struct { char from[NET_NAME_MAX]; char text[40]; } rq[8];
static volatile int rqh, rqt;
static char rlines[2][40];
static volatile u64 rstate_at;
static int rlk;
static u64 hello_at, tpoll_at;
static int master_ok = -1;                                /* terminal: last send to the master worked */

static int name_same(const char *a, const char *b)
{
    for (; *a && *b; a++, b++) { char x = *a >= 'A' && *a <= 'Z' ? (char)(*a + 32) : *a, y = *b >= 'A' && *b <= 'Z' ? (char)(*b + 32) : *b; if (x != y) return 0; }
    return *a == *b;
}

/* Security: with an API token ('http token', the SAME on the master and its terminals) every message is
 * "ALM X <seq 16 hex> <data hex> <mac 16 hex>": data = the text XOR an HMAC-SHA256(token, "E" seq block) key stream,
 * mac = HMAC-SHA256(token, from | to | seq | data) cut to 8 bytes. seq = max(last + 1, unix time << 20), so a copied
 * frame is refused (each peer's last seq is kept; the first one after a restart must be within 5 minutes of our
 * clock when both clocks are set). Without a token on the receiving board plain "ALM K 1" is taken (old LAN-only way). */
static void hm(const char *k, const void *a, int al, const void *b, int bl, const void *c, int cl, u8 out[32])
{
    br_hmac_key_context kc; br_hmac_context hc;
    br_hmac_key_init(&kc, &br_sha256_vtable, k, strlen(k));
    br_hmac_init(&hc, &kc, 0);
    br_hmac_update(&hc, a, (size_t)al); if (bl) br_hmac_update(&hc, b, (size_t)bl); if (cl) br_hmac_update(&hc, c, (size_t)cl);
    br_hmac_out(&hc, out);
}
static const char hx[] = "0123456789abcdef";
static int unhex(const char *s, u8 *o, int n) { for (int i = 0; i < n; i++) { int v = 0; for (int j = 0; j < 2; j++) { char c = s[i * 2 + j]; v = v * 16 + (c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1000); } if (v < 0) return -1; o[i] = (u8)v; } return 0; }
static void crypt(const char *k, const char *seqh, u8 *d, int n)
{
    for (int b = 0; b * 32 < n; b++) {
        u8 ks[32]; char e[2] = { 'E', (char)('A' + b) };
        hm(k, e, 2, seqh, 16, 0, 0, ks);
        for (int i = b * 32; i < n && i < b * 32 + 32; i++) d[i] ^= ks[i - b * 32];
    }
}
static u64 seq_out;
static struct { char name[NET_NAME_MAX]; u64 seq; int stream; } peers[8];
static int bad_msgs;

/* text "K 1" -> what goes on the wire; 0 = ok */
static int alm_send(const char *to, const char *text, int post_ms)
{
    const char *k = api_token();
    char m[NET_TEXT_MAX + 1];
    if (!k[0]) { scopy(m, "ALM ", 5); scopy(m + 4, text, (int)sizeof(m) - 4); return post_ms ? net_post(to, m, post_ms) : net_send(to, m); }
    u64 now = clock_now() << 20;
    seq_out = now > seq_out ? now : seq_out + 1;
    char sh[17]; for (int i = 0; i < 16; i++) sh[i] = hx[(seq_out >> (60 - 4 * i)) & 15]; sh[16] = 0;
    u8 d[80]; int n = 0;
    for (; text[n] && n < 80; n++) d[n] = (u8)text[n];
    crypt(k, sh, d, n);
    int o = 0;
    scopy(m, "ALM X ", 7); o = 6;
    for (int i = 0; i < 16; i++) m[o++] = sh[i];
    m[o++] = ' ';
    char *dh = m + o;
    for (int i = 0; i < n; i++) { m[o++] = hx[d[i] >> 4]; m[o++] = hx[d[i] & 15]; }
    m[o] = 0;
    char ft[2 * NET_NAME_MAX + 2]; int fl = 0;
    for (const char *p = net_name(); *p; p++) ft[fl++] = *p >= 'A' && *p <= 'Z' ? (char)(*p + 32) : *p;
    ft[fl++] = '|';
    for (const char *p = to; *p; p++) ft[fl++] = *p >= 'A' && *p <= 'Z' ? (char)(*p + 32) : *p;
    u8 mac[32];
    hm(k, ft, fl, sh, 16, dh, 2 * n, mac);
    m[o++] = ' ';
    for (int i = 0; i < 8; i++) { m[o++] = hx[mac[i] >> 4]; m[o++] = hx[mac[i] & 15]; }
    m[o] = 0;
    return post_ms ? net_post(to, m, post_ms) : net_send(to, m);
}

static int name_same(const char *a, const char *b);

/* the wire text -> "ALM K 1" in out; 0 = take it */
static int alm_open(const char *from, const char *text, char *out, int omax)
{
    const char *k = api_token();
    if (text[4] != 'X' || text[5] != ' ') {
        if (k[0]) { bad_msgs++; return -1; }              /* we have a token: plain messages are refused */
        scopy(out, text, omax);
        return 0;
    }
    if (!k[0]) { bad_msgs++; return -1; }
    const char *sh = text + 6, *dh = text + 23, *mh = dh;
    if ((int)strlen(text) < 23 + 1 + 16 || text[22] != ' ') { bad_msgs++; return -1; }
    while (*mh && *mh != ' ') mh++;
    int dl = (int)(mh - dh);
    if (*mh != ' ' || strlen(mh + 1) != 16 || dl % 2 || dl > 160) { bad_msgs++; return -1; }
    char ft[2 * NET_NAME_MAX + 2]; int fl = 0;
    for (const char *p = from; *p && fl < NET_NAME_MAX; p++) ft[fl++] = *p >= 'A' && *p <= 'Z' ? (char)(*p + 32) : *p;
    ft[fl++] = '|';
    for (const char *p = net_name(); *p && fl < 2 * NET_NAME_MAX; p++) ft[fl++] = *p >= 'A' && *p <= 'Z' ? (char)(*p + 32) : *p;
    u8 mac[32], got[8];
    hm(k, ft, fl, sh, 16, dh, dl, mac);
    if (unhex(mh + 1, got, 8)) { bad_msgs++; return -1; }
    int diff = 0; for (int i = 0; i < 8; i++) diff |= mac[i] ^ got[i];
    if (diff) { bad_msgs++; return -1; }
    u8 sb[8]; if (unhex(sh, sb, 8)) { bad_msgs++; return -1; }
    u64 seq = 0; for (int i = 0; i < 8; i++) seq = seq << 8 | sb[i];
    u8 d[80]; int n = dl / 2;
    if (n < 1 || n > 80 || n + 5 > omax || unhex(dh, d, n)) { bad_msgs++; return -1; }
    crypt(k, sh, d, n);
    /* replay check per sender AND per stream (state lines vs keys / hellos): queued keys may still be on their way
     * while a newer state line goes out - and in a one-board test both streams come from the same name */
    int stream = d[0] == 'S' || d[0] == 'O';              /* controller -> terminal */
    int pi = -1, fr = -1;
    for (int i = 0; i < 8; i++) { if (peers[i].name[0] && peers[i].stream == stream && name_same(peers[i].name, from)) pi = i; if (!peers[i].name[0] && fr < 0) fr = i; }
    if (pi >= 0) { if (seq <= peers[pi].seq) { bad_msgs++; return -1; } }
    else {
        u64 now = clock_now(), st = seq >> 20;
        if (now && st && (st + 300 < now || st > now + 300)) { bad_msgs++; return -1; }
        pi = fr >= 0 ? fr : (int)(seq & 7);
        scopy(peers[pi].name, from, sizeof(peers[pi].name));
        peers[pi].stream = stream;
    }
    peers[pi].seq = seq;
    scopy(out, "ALM ", omax);
    for (int i = 0; i < n; i++) out[4 + i] = d[i] >= 32 && d[i] < 127 ? (char)d[i] : '.';
    out[4 + n] = 0;
    return 0;
}

/* core 1, from net.c (io lock held) */
void alarm_net_in(const char *from, const char *wire, int wlen)
{
    char tb[100];
    (void)wlen;
    if (!on && !remote[0] && !lock_is_on()) return;
    if (alm_open(from, wire, tb, sizeof(tb))) return;
    const char *text = tb;
    int len = (int)strlen(tb);
    if (len >= 6 && text[4] == 'S') {                     /* the master's display lines -> this terminal */
        if (!remote[0] || !name_same(from, remote)) return;
        while (__atomic_test_and_set(&rlk, __ATOMIC_ACQUIRE)) ;
        int li = 0, n = 0;
        rlines[0][0] = rlines[1][0] = 0;
        for (const char *p = text + 6; *p && li < 2; p++) {
            if (*p == '|') { rlines[li][n] = 0; li++; n = 0; continue; }
            if (n < 39) rlines[li][n++] = *p;
            rlines[li][n] = 0;
        }
        rstate_at = timer_us();
        __atomic_clear(&rlk, __ATOMIC_RELEASE);
        display_poke();
        return;
    }
    if (len >= 6 && text[4] == 'O') {                     /* 0.153: the controller opened the door: "O <secs> <relay>" */
        if (!remote[0] || !name_same(from, remote)) return;
        int secs = 0; const char *p = text + 6;
        while (*p >= '0' && *p <= '9') secs = secs * 10 + (*p++ - '0');
        while (*p == ' ') p++;
        lock_remote_open(secs, *p == '1');
        return;
    }
    if (text[4] != 'K' && text[4] != 'C' && text[4] != 'H' && text[4] != 'E') return;
    int h = rqh;
    if ((h + 1) % 8 == rqt) return;
    scopy(rq[h].from, from, sizeof(rq[h].from));
    scopy(rq[h].text, text, sizeof(rq[h].text));
    __atomic_store_n(&rqh, (h + 1) % 8, __ATOMIC_RELEASE);
}

/* 0.153 (lock.c, core 0): tell a terminal that the door is open - it beeps and, with relay, switches its own relay */
void alarm_term_open(const char *term, int secs, int relay)
{
    char m[16] = "O "; int n = 2;
    if (secs >= 10) m[n++] = (char)('0' + secs / 10 % 10);
    m[n++] = (char)('0' + secs % 10); m[n++] = ' '; m[n++] = relay ? '1' : '0'; m[n] = 0;
    alm_send(term, m, 0);
}

/* master, core 0: keys / cards / hellos from the terminals, then the display lines back to them */
static void master_send(int force);

static void master_net(void)
{
    u64 t = timer_us();
    int got = 0;
    while (rqt != rqh) {
        char from[NET_NAME_MAX], text[40];
        scopy(from, rq[rqt].from, sizeof(from)); scopy(text, rq[rqt].text, sizeof(text));
        __atomic_store_n(&rqt, (rqt + 1) % 8, __ATOMIC_RELEASE);
        int k = -1, freei = -1;
        for (int i = 0; i < MAXTERM; i++) { if (terms[i].name[0] && name_same(terms[i].name, from)) k = i; if (!terms[i].name[0] && freei < 0) freei = i; }
        if (k < 0) {
            if (freei < 0) { u64 o = ~0ULL; for (int i = 0; i < MAXTERM; i++) if (terms[i].seen < o) { o = terms[i].seen; freei = i; } }
            k = freei;
            scopy(terms[k].name, from, sizeof(terms[k].name));
            terms[k].sent_at = terms[k].quiet = 0; terms[k].fails = 0; terms[k].last[0] = 0;
            kprintf("\n[ALARM] terminal %s connected\n", from);
        }
        terms[k].seen = t; terms[k].fails = 0;
        char who[48] = "keypad "; scopy(who + 7, from, (int)sizeof(who) - 7);
        key_src = from;
        if (text[4] == 'K' && text[6]) { key_remote = 1; key_in(text[6], who); key_remote = 0; }
        else if (text[4] == 'E' && text[6]) {             /* 0.139: a whole entry from a terminal: code + # / A / B / D */
            klen = 0; kbuf[0] = 0;
            key_remote = 1;
            for (const char *c = text + 6; *c; c++) key_in(*c, who);
            key_remote = 0;
        }
        else if (text[4] == 'C' && text[6]) card_in(text + 6, from);
        key_src = "";
        terms[k].last[0] = 0;                             /* answer at once */
        got = 1;
    }
    master_send(got);
}

/* the master's display lines to every terminal: on a change (at most every 200 ms, at once with force) + every 5 s */
static void master_send(int force)
{
    u64 t = timer_us();
    if (!force && t < tpoll_at) return;
    tpoll_at = t + 200000;
    char l[4][40], m[100] = "ALM S ";
    local_display(l, 20);
    int n = 6;
    for (const char *p = l[0]; *p && n < 60; p++) m[n++] = *p == '|' ? '/' : *p;
    m[n++] = '|';
    for (const char *p = l[1]; *p && n < 98; p++) m[n++] = *p == '|' ? '/' : *p;
    m[n] = 0;
    for (int i = 0; i < MAXTERM; i++) {
        if (!terms[i].name[0]) continue;
        if (t - terms[i].seen > 120000000ULL) { kprintf("\n[ALARM] terminal %s gone\n", terms[i].name); terms[i].name[0] = 0; continue; }
        if (t < terms[i].quiet) continue;
        if (!strcmp(terms[i].last, m) && t - terms[i].sent_at < 5000000) continue;
        int r = alm_send(terms[i].name, m + 4, 0);
        terms[i].sent_at = t;
        if (r == 0) { scopy(terms[i].last, m, sizeof(terms[i].last)); terms[i].fails = 0; }
        else if (++terms[i].fails >= 3) { terms[i].fails = 0; terms[i].quiet = t + 10000000; }   /* not answering: quiet for 10 s */
    }
}

/* 0.139: queued (net_post), the keypad is never blocked; whether the master answers comes from the counters */
static int t_ok0, t_fail0, t_qfull;
static void term_send(const char *txt)
{
    if (alm_send(remote, txt + 4, txt[4] == 'H' ? 2000 : 4000)) t_qfull++;
}
static void term_check(void)
{
    int ok, fail, q;
    net_post_stats(&ok, &fail, &q);
    int r = -1;
    if (fail != t_fail0) r = 0;
    if (ok != t_ok0) r = 1;                               /* the newest news wins */
    t_ok0 = ok; t_fail0 = fail;
    if (r >= 0 && r != master_ok) {
        master_ok = r;
        kprintf("\n[ALARM] master %s %s\n", remote, r ? "answers" : "does NOT answer");
        display_poke();
    }
}

static int t_left = -1, t_wail;
static u64 t_wail_at;

/* terminal, core 0 */
/* 0.139 (owner: the keypad keeps the code and sends it whole, then waits for the answer): digits stay HERE until
 * # / A / B / D, then ONE message "E <code><key>" goes to the master (repeated until its ACK, 4 s) and the display
 * shows "Sending..." until the master's new state arrives (or "NO CONNECTION" + a low beep). */
static char tcode[16];
static int tlen, t_sending, t_ok_at_send, t_fail_at_send, t_noans;
static u64 t_key_at, t_sent_at, t_err_until;

static void term_stars(void)
{
    char st[20]; int i = 0;
    for (; i < tlen && i < 15; i++) st[i] = '*';
    st[i] = 0;
    kprintf("\r[KEYPAD] code: %s   ", st);
    display_poke();
}

static void term_key(char k)
{
    u64 t = timer_us();
    if (sound && !sound_is_exclusive()) sound_tone(1800, 40);
    t_key_at = t;
    if (k >= '0' && k <= '9') { if (tlen < 15) tcode[tlen++] = k; tcode[tlen] = 0; term_stars(); return; }
    if (k == '<') { if (tlen) tlen--; tcode[tlen] = 0; term_stars(); return; }   /* 0.145: knob BACK */
    if (k == '*' || k == 'C') { tlen = 0; tcode[0] = 0; kprintf("\r[KEYPAD] cleared        \n"); display_poke(); return; }
    if (k != '#' && k != 'A' && k != 'B' && k != 'D') return;
    char m[40] = "ALM E ";
    int n = 6;
    for (int i = 0; i < tlen; i++) m[n++] = tcode[i];
    m[n++] = k; m[n] = 0;
    tlen = 0; tcode[0] = 0;
    int ok, fail, q;
    net_post_stats(&ok, &fail, &q);
    t_ok_at_send = ok; t_fail_at_send = fail;
    term_send(m);
    t_sending = 1; t_sent_at = t;
    kprintf("\r[KEYPAD] sending to %s...\n", remote);
    display_poke();
}

static void terminal_poll(void)
{
    u64 t = timer_us();
    term_check();
    if (t >= hello_at) { hello_at = t + 20000000; term_send("ALM H"); }
    char key, uid[24];
    for (int i = 0; i < 4; i++) {
        int e = access_poll(&key, uid, sizeof(uid));
        if (!e) break;
        if (e == 1) { doorbell_touch(key); term_key(key); }
        else { char m[40] = "ALM C "; scopy(m + 6, uid, (int)sizeof(m) - 6); term_send(m); t_sending = 1; t_sent_at = timer_us(); display_poke(); }
    }
    t = timer_us();                                       /* 0.140: term_key stamped later than the t above - t - t_key_at underflowed
                                                             (every digit "cleared (10 s)", # at once "NO CONNECTION") */
    if (tlen && t - t_key_at > 10000000) { tlen = 0; tcode[0] = 0; kprintf("\r[KEYPAD] cleared (10 s)  \n"); display_poke(); }
    if (t_sending) {                                      /* waiting for the master's answer */
        int ok, fail, q;
        net_post_stats(&ok, &fail, &q);
        if (rstate_at > t_sent_at && ok != t_ok_at_send) { t_sending = 0; display_poke(); }
        else if (fail != t_fail_at_send || t - t_sent_at > 6000000) {
            t_sending = 0; t_err_until = t + 4000000;
            t_noans = ok != t_ok_at_send && fail == t_fail_at_send;   /* it arrived, but no state came back */
            if (t_noans) kprintf("\r[KEYPAD] delivered to %s, but no answer came back\n", remote);
            else kprintf("\r[KEYPAD] NO CONNECTION to %s - the code was not delivered\n", remote);
            if (sound && !sound_is_exclusive()) sound_tone(300, 400);
            display_poke();
        }
    }
    /* sounds from the master's state: beeps in the exit / entry time, the siren tone in an alarm */
    char l0[40];
    while (__atomic_test_and_set(&rlk, __ATOMIC_ACQUIRE)) ;
    scopy(l0, rlines[0], sizeof(l0));
    __atomic_clear(&rlk, __ATOMIC_RELEASE);
    int fresh = rstate_at && t - rstate_at < 15000000;
    if (!sound || sound_is_exclusive() || !fresh) { if (t_wail) { sound_stop(); t_wail = 0; } return; }
    if (!strncmp(l0, "EXIT ", 5) || !strncmp(l0, "ENTRY ", 6)) {
        int s = 0; for (const char *p = l0; *p; p++) if (*p >= '0' && *p <= '9') s = s * 10 + (*p - '0');
        if (s != t_left) { t_left = s; sound_tone(l0[1] == 'N' ? 2500 : 2000, l0[1] == 'N' ? 150 : 80); }
    } else t_left = -1;
    if (!strncmp(l0, "!! ALARM", 8)) {
        u64 ms = t / 1000;
        if (!t_wail || ms - t_wail_at >= 20) { t_wail_at = ms; int ph = (int)(ms % 2000); sound_tone(ph < 1000 ? 600 + ph * 600 / 1000 : 1200 - (ph - 1000) * 600 / 1000, 0); t_wail = 1; }
    } else if (t_wail) { sound_stop(); t_wail = 0; }
}

static int term_display(char l[4][40], int cols)
{
    u64 t = timer_us();
    while (__atomic_test_and_set(&rlk, __ATOMIC_ACQUIRE)) ;
    int fresh = rstate_at && t - rstate_at < 15000000;
    if (fresh) { scopy(l[0], rlines[0], cols + 1); scopy(l[1], rlines[1], cols + 1); }
    __atomic_clear(&rlk, __ATOMIC_RELEASE);
    if (!fresh) { scopy(l[0], "no master", cols + 1); scopy(l[1], remote, cols + 1); }
    if (t_sending) scopy(l[1], "Sending...", cols + 1);
    else if (t < t_err_until) scopy(l[1], t_noans ? "NO ANSWER" : "NO CONNECTION", cols + 1);
    else { int kd, kn = access_knob(&kd);
        if (tlen || kn) { char c[28] = "Code: "; int i = 0; for (; i < tlen && i < 15; i++) c[6 + i] = '*'; i += 6;
            if (kn) { c[i++] = '['; c[i++] = (char)('0' + kd); c[i++] = ']'; }
            c[i] = 0; scopy(l[1], c, cols + 1); } }
    u64 now = clock_now();
    if (now) { char tb[32]; clock_format(tb, now, 0); scopy(l[2], tb + 11, cols + 1); tb[10] = 0; scopy(l[3], tb, cols + 1); return 4; }
    return 2;
}

static void show_net(void)
{
    u64 t = timer_us();
    if (remote[0]) {
        char l0[40], l1[40];
        while (__atomic_test_and_set(&rlk, __ATOMIC_ACQUIRE)) ;
        scopy(l0, rlines[0], sizeof(l0)); scopy(l1, rlines[1], sizeof(l1));
        int age = rstate_at ? (int)((t - rstate_at) / 1000000) : -1;
        __atomic_clear(&rlk, __ATOMIC_RELEASE);
        kprintf("alarm: keypad TERMINAL of %s (%s)\n", remote, master_ok == 1 ? "answers" : master_ok == 0 ? "does NOT answer" : "not tried yet");
        if (age >= 0 && age < 15) kprintf("  master shows: %s / %s\n", l0, l1); else kprintf("  no state from the master%s\n", age >= 0 ? " for a while" : " yet");
    }
    {
        for (int i = 0; i < MAXTERM; i++) if (terms[i].name[0]) {
            kprintf("  terminal %s, seen %d s ago%s\n", terms[i].name, (int)((t - terms[i].seen) / 1000000), terms[i].fails ? ", not answering" : "");
        }
    }
    if (!api_token()[0] && (remote[0] || terms[0].name[0] || terms[1].name[0])) kprintf("  terminal messages: NOT protected - set the same 'http token' on the master and the terminals\n");
    if (bad_msgs) kprintf("  refused terminal messages (wrong token / copied / plain): %d\n", bad_msgs);
    if (remote[0] || terms[0].name[0] || terms[1].name[0]) {
        int ok, fail, q;
        net_post_stats(&ok, &fail, &q);
        kprintf("  messages: %d delivered, %d not delivered, %d waiting%s; WiFi send refused (chip full) %d\n",
                ok, fail, q, t_qfull ? " (queue was full)" : "", wifi_tx_refused());
        kprintf("  links: cable %s, WiFi %s (messages go on every link that is up)\n", link_eth_up() ? "up" : "down", wifi_joined() ? "connected" : "not connected");
    }
}

/* ---------------- the loop (core 0) ---------------- */

static void read_zones(void)
{
    u64 t = timer_us();
    for (int i = 0; i < nz; i++) {
        struct zone *z = &zones[i];
        if (zone_off(z)) { z->open = 0; continue; }
        int lv = gpio_get(z->pin);
        int trig = z->nc ? lv : !lv;
        if (trig != z->raw) { z->raw = trig; z->raw_since = t; }
        if (z->open != z->raw && t - z->raw_since >= 50000) {
            z->open = z->raw;
            if (z->open) z->opened = 1; else z->skip = 0;
            lock();
            event(z->name, z->open ? "open" : "closed");
            unlock();
        }
    }
}

static void run_states(void)
{
    u64 t = timer_us();
    lock();
    for (int i = 0; i < nz; i++) {
        struct zone *z = &zones[i];
        int fresh = z->opened;
        z->opened = 0;
        if (!z->open || z->skip) continue;
        if (z->type == Z_24H) { if (fresh && state != ALARM) start_alarm(i, 0); continue; }
        if (state == ARMED) {
            if (z->type == Z_INTERIOR && amode) continue;  /* home: you are inside */
            if (z->type == Z_DELAY) {
                cause = i;
                scopy(cause_name, z->name, sizeof(cause_name));
                set_state(ENTRY_TIME);
                event("entry time started:", z->name);
                say("ENTRY");
                fx |= FX_ENTRY;
                if (entry_s == 0) start_alarm(i, 0);
            } else start_alarm(i, 0);
            break;
        }
        if (state == ENTRY_TIME && z->type == Z_INSTANT) { start_alarm(i, 0); break; }
    }
    t = timer_us();                                       /* (start_alarm above set a newer state_t) */
    if (state == EXIT_TIME && t - state_t >= (u64)exit_s * 1000000) {
        set_state(ARMED);
        event(amode ? "ARMED (home)" : "ARMED", "");
        say("ARMED");
    } else if (state == ENTRY_TIME && t - state_t >= (u64)entry_s * 1000000) start_alarm(cause, "entry time over");
    else if (state == ALARM && siren_s > 0 && t - state_t >= (u64)siren_s * 1000000) {
        siren(0);
        for (int i = 0; i < nz; i++) zones[i].skip = zones[i].open;   /* a door left open does not re-trigger */
        if (cause >= 0) pco_event(3, zones[cause].type == Z_24H ? 133 : 130, cause + 1); else pco_event(3, 120, 0);
        set_state(ARMED);
        event("siren time over - armed again (alarm memory kept)", "");
    }
    unlock();
}

static void lights(void)
{
    if (armed_pin < 0) return;
    u64 ms = timer_us() / 1000;
    int s = state == DISARMED ? 0 : state == ARMED ? 1 : state == ALARM ? (int)((ms / 125) & 1) : (int)((ms / 500) & 1);
    static int last = -1;
    if (s != last) { gpio_set(armed_pin, s); last = s; }
}

static int voice_idle(void) { if (on) master_send(0); return 0; }   /* 0.137: terminals keep getting the state while a voice file plays */

static int play_voice(const char *name)
{
    if (!sound || !voice[0]) return -1;
    char p[72]; int n = 0;
    for (const char *s = voice; *s && n < 48; s++) p[n++] = *s;
    p[n++] = '/';
    for (const char *s = name; *s && n < 64; s++) p[n++] = *s;
    for (const char *s = ".WAV"; *s; s++) p[n++] = *s;
    p[n] = 0;
    struct fat_file f;
    if (fat_open(p, &f)) return -1;
    if (on) master_send(1);                               /* 0.137: the terminals see the new state BEFORE the voice (it blocks for seconds) */
    return sound_wav(p, voice_idle) < 0 ? -1 : 0;
}

static int last_left = -1, wailing;
static u64 last_wail;

static void sounds(void)
{
    while (sq_t != sq_h) {                                /* voice files */
        char nm[12]; scopy(nm, sayq[sq_t], sizeof(nm));
        __atomic_store_n(&sq_t, (sq_t + 1) % 4, __ATOMIC_RELEASE);
        if (sound && !sound_is_exclusive()) { wailing = 0; play_voice(nm); }
    }
    if (!sound || sound_is_exclusive()) return;
    if (state == EXIT_TIME || state == ENTRY_TIME) {      /* a beep a second, the last 10 spoken */
        int total = state == EXIT_TIME ? exit_s : entry_s;
        int left = total - (int)((timer_us() - state_t) / 1000000);
        if (left != last_left && left > 0) {
            last_left = left;
            char nm[4] = { 0 };
            if (left == 10) { nm[0] = '1'; nm[1] = '0'; } else nm[0] = (char)('0' + left);
            if (left > 10 || play_voice(nm)) sound_tone(state == ENTRY_TIME ? 2500 : 2000, state == ENTRY_TIME ? 150 : 80);
        }
    } else last_left = -1;
    if (siren_on && state == ALARM) {                     /* 600 -> 1200 -> 600 Hz every 2 s */
        u64 ms = timer_us() / 1000;
        if (wailing && ms - last_wail < 20) return;
        last_wail = ms;
        int ph = (int)(ms % 2000);
        sound_tone(ph < 1000 ? 600 + ph * 600 / 1000 : 1200 - (ph - 1000) * 600 / 1000, 0);
        wailing = 1;
    } else if (wailing) { sound_stop(); wailing = 0; }
}

static int ph_left, clip_pending, busy;
static u64 ph_next;

static void camera_work(void)
{
    if (ph_left && timer_us() >= ph_next) {
        int first = ph_left == photos;
        int send = first && use_mqtt && mqtt_connected();
        char nm[64] = "";
        int r = camera_take(photo, send, nm);
        ph_left--;
        ph_next = timer_us() + 1000000;
        lock();
        if (r == 0 && nm[0] && photo) { scopy(last_photo, nm, sizeof(last_photo)); event("photo", nm); }
        else if (r) { event("photo:", camera_take_error(r)); if (r == -1) ph_left = 0; }
        if (first && use_mqtt) mqtt_event("alarm", cause_name, r == 0 ? nm : "");
        unlock();
        if (!ph_left && clip_pending) {
            clip_pending = 0;
            int c = camera_clip_start(video_s, last_video);
            if (c) { lock(); event("video:", c == -4 ? "the camera is busy (microscope / cam live)" : "not started"); unlock(); }
        }
    }
}

/* core 0, from con_trygetc */
void alarm_poll(void)
{
    if (busy || io_held()) return;
    if (pend_on) {                                        /* settings from the web page */
        busy = 1;
        char e[80];
        lock();
        if (state != DISARMED && on) e[0] = 0, kprintf("\n[ALARM] web settings ignored: disarm first\n");
        else {
            parse(pend, 1, e, sizeof(e));
            event("settings changed from the web", e[0] ? e : "");
        }
        pend_on = 0;
        unlock();
        setup_pins();
        conflicts();
        if (save_cfg()) kprintf("[ALARM] /ALARM.TXT not saved (no SD card?)\n");
        sound_volume(volume);
        mq_dirty = 1;
        mqtt_rediscover();
        busy = 0;
    }
    static u64 term_at;
    if (remote[0] && timer_us() >= term_at) {             /* 0.134: this board is a terminal (its readers go to the master) */
        busy = 1; term_at = timer_us() + 10000; terminal_poll(); busy = 0;
    }
    static u64 next;
    u64 t = timer_us();
    if (!on) {                                            /* 0.153: door access without the alarm: readers + terminals */
        if (!lock_is_on() || remote[0] || t < next) return;
        next = t + 5000;
        busy = 1;
        if (access_active()) readers();
        master_net();
        busy = 0;
        return;
    }
    if (t < next) return;
    next = t + 5000;
    busy = 1;
    read_zones();
    run_states();
    lights();
    int f = __atomic_exchange_n(&fx, 0, __ATOMIC_ACQ_REL);
    if (f & FX_STOP_SND) { if (wailing) { sound_stop(); wailing = 0; } }
    if (f & FX_SAVE_ST) save_state();
    if (f & FX_ALARM) {
        save_state();
        if (photo || use_mqtt) { ph_left = photos; ph_next = timer_us(); }
        else if (use_mqtt) mqtt_event("alarm", cause_name, "");
        clip_pending = video_s > 0;
        if (!ph_left && clip_pending) { clip_pending = 0; camera_clip_start(video_s, last_video); }
    }
    if ((f & FX_ENTRY) && entry_photo) {
        char nm[64] = "";
        int r = camera_take(photo, use_mqtt && mqtt_connected(), nm);
        lock();
        if (r == 0 && nm[0]) { scopy(last_photo, nm, sizeof(last_photo)); event("entry photo", nm); }
        else if (r && r != -1) event("entry photo:", camera_take_error(r));
        if (use_mqtt) mqtt_event("entry", cause_name, r == 0 ? nm : "");
        unlock();
    }
    if (f & FX_SIREN_TST) {
        if (siren_pin >= 0) gpio_set(siren_pin, 1);
        if (sound) sound_tone(900, 0);
        delay_us(2000000);
        if (siren_pin >= 0) gpio_set(siren_pin, siren_on);
        sound_stop();
    }
    if (access_active() && !remote[0]) readers();
    master_net();
    camera_work();
    sounds();
    if (lg_dirty && !lg_save_at) lg_save_at = timer_us() + 2000000;
    if (lg_save_at && timer_us() >= lg_save_at) { lg_save_at = 0; log_save(); }
    busy = 0;
}

/* kernel_main, after fat_mount */
void alarm_boot(void)
{
    load();
    log_load();
    if (!on) { if (remote[0]) { access_setup(); kprintf("alarm: keypad terminal of %s\n", remote); } else if (lock_is_on()) access_setup(); return; }
    setup_pins();
    sound_volume(volume);
    struct fat_file f;
    char b[8] = "";
    if (fat_mounted() && !fat_open("/ALARM.ST", &f)) { int n = fat_read(&f, b, 7); if (n < 0) n = 0; b[n] = 0; }
    if (!strncmp(b, "away", 4) || !strncmp(b, "home", 4)) {
        amode = b[0] == 'h';
        for (int i = 0; i < nz; i++) zones[i].skip = zones[i].open;
        set_state(ARMED);
        event(amode ? "ARMED (home) again after a restart" : "ARMED again after a restart", "");
    } else event("started, disarmed", "");
    kprintf("alarm: %s, %d zone%s ('alarm' or the web page /alarm)\n", state == DISARMED ? "disarmed" : "ARMED", nz, nz == 1 ? "" : "s");
}

int alarm_enabled(void) { return on && use_mqtt; }

/* for the Home Assistant discovery (mqtt.c): zone i -> pin, type (0 instant 1 delay 2 interior 3 24h), name; -1 = none */
int alarm_zone_info(int i, int *type, char *name, int nmax)
{
    lock();
    int p = -1;
    if (on && use_mqtt && i >= 0 && i < nz) { p = zones[i].pin; *type = zones[i].type; scopy(name, zones[i].name, nmax); }
    unlock();
    return p;
}

/* ---------------- web / MQTT (core 1) ---------------- */

static int jn, jmax;
static char *jb;
static void J(const char *s) { while (*s && jn < jmax - 1) jb[jn++] = *s++; jb[jn] = 0; }
static void Js(const char *s)
{
    J("\"");
    for (; *s; s++) {
        char c[3] = { *s, 0, 0 };
        if (*s == '"' || *s == '\\') { c[0] = '\\'; c[1] = *s; }
        else if (*s == '\r') continue;
        else if (*s == '\n') { c[0] = '\\'; c[1] = 'n'; }
        else if ((u8)*s < 32) continue;
        J(c);
    }
    J("\"");
}
static void Jn(int v) { char d[12]; int k = 0; if (v < 0) { J("-"); v = -v; } do d[k++] = (char)('0' + v % 10); while ((v /= 10)); while (k) { char c[2] = { d[--k], 0 }; J(c); } }

static const char *ha_state(void)
{
    return !on ? "disarmed" : state == DISARMED ? "disarmed" : state == EXIT_TIME ? "arming" : state == ENTRY_TIME ? "pending" :
           state == ALARM ? "triggered" : amode ? "armed_home" : "armed_away";
}

/* the status (+ settings without the code + the log) as JSON; any core */
int alarm_web_json(char *b, int max, int admin)
{
    jb = b; jmax = max; jn = 0;
    lock();
    u64 t = timer_us();
    J("{\"ok\":true,\"on\":"); J(on ? "true" : "false");
    J(",\"state\":"); Js(state_name[state]);
    J(",\"ha\":"); Js(ha_state());
    J(",\"mode\":"); Js(amode ? "home" : "away");
    J(",\"siren\":"); J(siren_on ? "true" : "false");
    if (state == EXIT_TIME || state == ENTRY_TIME) {
        int left = (state == EXIT_TIME ? exit_s : entry_s) - (int)((t - state_t) / 1000000);
        J(",\"left\":"); Jn(left < 0 ? 0 : left);
    }
    if (cause_name[0] && (state == ALARM || state == ENTRY_TIME)) { J(",\"cause\":"); Js(cause_name); }
    if (memory_name[0]) { J(",\"memory\":"); Js(memory_name); }
    if (locked_until && t < locked_until) { J(",\"locked\":"); Jn((int)((locked_until - t) / 1000000)); }
    J(",\"last_photo\":"); Js(last_photo);
    J(",\"last_video\":"); Js(last_video);
    J(",\"zones\":[");
    for (int i = 0; i < nz; i++) {
        struct zone *z = &zones[i];
        if (i) J(",");
        J("{\"pin\":"); Jn(z->pin); J(",\"name\":"); Js(z->name); J(",\"type\":"); Js(type_name[z->type]);
        J(",\"nc\":"); J(z->nc ? "true" : "false"); J(",\"open\":"); J(z->open ? "true" : "false");
        if (z->skip) J(",\"skip\":true");
        if (zone_off(z)) J(",\"taken\":true");
        J("}");
    }
    J("],\"log\":[");
    for (int i = 0; i < lg_n && i < 28; i++) {            /* newest first (28 = the answer stays < 8 KB) */
        int j = (lg_h - 1 - i + 2 * NLOG) % NLOG;
        if (i) J(",");
        J("["); Js(lg[j].t); J(","); Js(lg[j].e); J("]");
    }
    J("],\"config\":");
    static char c[3072];
    cfg_text(c, sizeof(c), admin ? -2 : 0);            /* cards only for an admin (a UID is enough to copy a card) */
    Js(c);
    J("}\n");
    unlock();
    return jn;
}

/* web / MQTT commands: cmd arm | disarm | panic | test; 1 ok, 0 refused */
int alarm_web_cmd(const char *cmd, const char *mode, const char *c, const char *who, char *msg, int mmax)
{
    if (!strcmp(cmd, "arm")) return act(1, mode && !strcmp(mode, "home"), c, who, msg, mmax);
    if (!strcmp(cmd, "disarm")) return act(2, 0, c, who, msg, mmax);
    if (!strcmp(cmd, "panic")) return act(3, 0, c, who, msg, mmax);
    if (!strcmp(cmd, "learn")) {
        if (!access_active()) { scopy(msg, "no card reader set up", mmax); return 0; }
        if (on && state != DISARMED) { scopy(msg, "disarm first", mmax); return 0; }
        learn_until = timer_us() + 30000000ULL; display_poke();
        scopy(msg, "show the new card to the reader within 30 s", mmax); return 1;
    }
    if (!strcmp(cmd, "test")) {
        if (state != DISARMED) { scopy(msg, "disarm first", mmax); return 0; }
        fx |= FX_SIREN_TST; scopy(msg, "siren + tone for 2 s", mmax); return 1;
    }
    scopy(msg, "cmd: arm (mode away|home), disarm, panic, test, learn", mmax);
    return 0;
}

/* core 1: new settings text from the web page; 0 queued, -1 busy, -2 armed */
int alarm_web_config(const char *text, int len)
{
    if (pend_on) return -1;
    if (on && state != DISARMED) return -2;
    if (len > (int)sizeof(pend) - 1) len = (int)sizeof(pend) - 1;
    memcpy(pend, text, (size_t)len);
    pend[len] = 0;
    __atomic_store_n(&pend_on, 1, __ATOMIC_RELEASE);
    return 0;
}

/* core 1, MQTT set/alarm: {"action":"ARM_AWAY","code":"1234"} (Home Assistant) or "DISARM 1234" */
void alarm_mqtt_cmd(const char *p, int pl)
{
    char a[16] = "", c[20] = "", buf[160];
    if (pl > (int)sizeof(buf) - 1) pl = (int)sizeof(buf) - 1;
    memcpy(buf, p, (size_t)pl); buf[pl] = 0;
    if (buf[0] == '{') {
        const char *keys[2] = { "\"action\"", "\"code\"" };
        char *outs[2] = { a, c }; int maxs[2] = { sizeof(a), sizeof(c) };
        for (int k = 0; k < 2; k++) {
            char *s = strstr(buf, keys[k]);
            if (!s) continue;
            s = strchr(s + strlen(keys[k]), ':');
            if (!s) continue;
            s++; while (*s == ' ') s++;
            if (*s == '"') s++;
            int n = 0; while (*s && *s != '"' && *s != ',' && *s != '}' && n < maxs[k] - 1) outs[k][n++] = *s++;
            outs[k][n] = 0;
        }
    } else {
        int n = 0; char *s = buf;
        while (*s && *s != ' ' && n < (int)sizeof(a) - 1) a[n++] = *s++;
        a[n] = 0; while (*s == ' ') s++;
        scopy(c, s, sizeof(c));
    }
    char msg[64];
    int r;
    if (!strcmp(a, "ARM_AWAY")) r = act(1, 0, c, "MQTT", msg, sizeof(msg));
    else if (!strcmp(a, "ARM_HOME")) r = act(1, 1, c, "MQTT", msg, sizeof(msg));
    else if (!strcmp(a, "DISARM")) r = act(2, 0, c, "MQTT", msg, sizeof(msg));
    else if (!strcmp(a, "TRIGGER")) r = act(3, 0, c, "MQTT", msg, sizeof(msg));
    else { kprintf("\n[ALARM] MQTT: unknown action '%s'\n", a); return; }
    if (!r) kprintf("\n[ALARM] MQTT %s: %s\n", a, msg);
    mq_dirty = 1;                                         /* HA shows the real state again */
}

void alarm_mqtt_resend(void) { mq_dirty = 1; }

/* core 1, mqtt_poll: the next message to publish (sub-topic, payload, retain); 0 = none */
int alarm_mqtt_next(char *sub, int smax, char *pl, int pmax, int *retain)
{
    if (!on || !use_mqtt) return 0;
    static int step, zstep;
    if (mq_dirty && step == 0) { mq_dirty = 0; step = 1; }
    if (step == 1) { step = 2; scopy(sub, "alarm", smax); scopy(pl, ha_state(), pmax); *retain = 1; return 1; }
    if (step == 2) {
        step = 3;
        scopy(sub, "alarm/attr", smax);
        jb = pl; jmax = pmax; jn = 0;
        lock();
        J("{\"state\":"); Js(state_name[state]);
        J(",\"cause\":"); Js(cause_name[0] && (state == ALARM || state == ENTRY_TIME) ? cause_name : "");
        J(",\"memory\":"); Js(memory_name);
        J(",\"last_photo\":"); Js(last_photo);
        J(",\"open\":[");
        int k = 0;
        for (int i = 0; i < nz; i++) if (zones[i].open) { if (k++) J(","); Js(zones[i].name); }
        J("]}");
        unlock();
        *retain = 1;
        zstep = 0;
        return 1;
    }
    if (step == 3) {                                      /* every zone: alarm/zone/<gpio> ON (open) / OFF */
        lock();
        if (zstep < nz) {
            char t[24] = "alarm/zone/"; int n = 11, p = zones[zstep].pin;
            if (p >= 10) t[n++] = (char)('0' + p / 10);
            t[n++] = (char)('0' + p % 10); t[n] = 0;
            scopy(sub, t, smax);
            scopy(pl, zones[zstep].open ? "ON" : "OFF", pmax);
            zstep++;
            unlock();
            *retain = 1;
            return 1;
        }
        unlock();
        step = 0;
    }
    if (eq_t != eq_h) {
        scopy(sub, "alarm/event", smax);
        scopy(pl, evq[eq_t], pmax);
        __atomic_store_n(&eq_t, (eq_t + 1) % 4, __ATOMIC_RELEASE);
        *retain = 0;
        return 1;
    }
    return 0;
}

/* ---------------- shell ---------------- */

static void show_net(void);

static void show(void)
{
    u64 t = timer_us();
    if (remote[0] && !on) { show_net(); access_info(); conflicts(); return; }
    con_color(state == ALARM ? COL_RED : state == DISARMED ? COL_GREEN : COL_YELLOW);
    kprintf("alarm %s: %s%s", on ? "ON" : "off", state_name[state], state == ARMED || state == EXIT_TIME ? (amode ? " (home)" : " (away)") : "");
    if (state == EXIT_TIME || state == ENTRY_TIME) {
        int left = (state == EXIT_TIME ? exit_s : entry_s) - (int)((t - state_t) / 1000000);
        kprintf(", %d s left", left < 0 ? 0 : left);
    }
    if (state == ALARM || state == ENTRY_TIME) kprintf(", cause: %s", cause_name);
    kprintf("%s\n", siren_on ? ", SIREN ON" : "");
    con_color(COL_DEFAULT);
    if (memory_name[0]) kprintf("  alarm memory: %s\n", memory_name);
    kprintf("  exit %d s, entry %d s, siren %d s on %s%d, LED %s%d, sound %s (volume %d, voice %s)\n", exit_s, entry_s, siren_s,
            siren_pin >= 0 ? "GPIO" : "", siren_pin, armed_pin >= 0 ? "GPIO" : "", armed_pin, sound ? "on" : "off", volume, voice[0] ? voice : "none");
    kprintf("  on alarm: %s%d photo%s, video %d s; entry photo %s; MQTT %s%s\n", photo ? "" : "(not saved) ", photos, photos == 1 ? "" : "s",
            video_s, entry_photo ? "on" : "off", use_mqtt ? "on" : "off", use_mqtt && !mqtt_connected() ? " (not connected now)" : "");
    for (int i = 0; i < nz; i++) {
        struct zone *z = &zones[i];
        kprintf("  zone GPIO%-2d %-8s %s  %-23s %s%s\n", z->pin, type_name[z->type], z->nc ? "nc" : "no", z->name,
                zone_off(z) ? "PIN TAKEN" : z->open ? "OPEN" : "ok", z->skip ? " (skipped until closed)" : "");
    }
    if (!nz) kprintf("  no zones yet: 'alarm zone <gpio> <instant|delay|interior|24h> <nc|no> <name>'\n");
    if (last_photo[0]) kprintf("  last photo %s\n", last_photo);
    if (last_video[0]) kprintf("  last video %s\n", last_video);
    access_info();
    conflicts();
    show_net();
    { char mb[160]; if (modem_info(mb, sizeof(mb))) kprintf("  modem: %s\n", mb); }
    { char pb[160]; if (pco_info(pb, sizeof(pb))) kprintf("  %s\n", pb); }
    if (ncards) { kprintf("  cards:"); for (int i = 0; i < ncards; i++) kprintf(" %s (%s)%s", cards[i].uid, cards[i].name, i + 1 < ncards ? "," : "\n"); }
}

void alarm_cmd(int argc, char **argv)
{
    if (!loaded) load();
    const char *a = argc > 1 ? argv[1] : "";
    char msg[80];
    int armed = on && state != DISARMED;
    if (!*a) { show(); return; }
    if (remote[0] && ((!on && (!strcmp(a, "arm") || !strcmp(a, "home") || !strcmp(a, "disarm"))) || !strcmp(a, "key"))) {
        /* a terminal: the code goes to the master as keys (code + A / B / D) */
        char ks[40]; int n = 0;
        int kf = !strcmp(a, "key");
        for (int i = 2; i < argc; i++) for (const char *k = argv[i]; *k && n < 36; k++) ks[n++] = *k >= 'a' && *k <= 'd' ? (char)(*k - 32) : *k;
        if (!kf) { if (!n) { kprintf("alarm %s <code>\n", a); return; } ks[n++] = a[0] == 'a' ? 'A' : a[0] == 'h' ? 'B' : 'D'; }
        int bad = 0;
        for (int i = 0; i < n; i++) term_key(ks[i]);      /* 0.139: the same path as the keypad */
        kprintf(bad ? "the send queue is full (master %s not answering?)\n" : "queued for %s\n", remote);
        return;
    }
    if (!strcmp(a, "arm") || !strcmp(a, "home") || !strcmp(a, "disarm") || !strcmp(a, "panic")) {
        const char *c = argc > 2 ? argv[2] : "";
        int what = !strcmp(a, "disarm") ? 2 : !strcmp(a, "panic") ? 3 : 1;
        if (what != 3 && !*c) { kprintf("alarm %s <code>\n", a); return; }
        act(what, !strcmp(a, "home"), c, "keyboard", msg, sizeof(msg));
        kprintf("%s\n", msg);
        return;
    }
    if (!strcmp(a, "log")) {
        lock();
        for (int i = 0; i < lg_n; i++) { int j = (lg_h - lg_n + i + NLOG) % NLOG; kprintf("%s  %s\n", lg[j].t, lg[j].e); }
        unlock();
        if (!lg_n) kprintf("(no events yet)\n");
        return;
    }
    if (!strcmp(a, "keypad") && argc > 2 && !strcmp(argv[2], "test")) { access_keypad_test(); return; }   /* 0.132 */
    if (!strcmp(a, "key") && argc > 2) {                  /* type on the keypad from here (tests, remote keypads) */
        for (int i = 2; i < argc; i++) for (const char *k = argv[i]; *k; k++) key_in(*k >= 'a' && *k <= 'd' ? (char)(*k - 32) : *k, "keypad (alarm key)");
        kprintf("%s\n", kmsg_until > timer_us() ? kmsg : klen ? "(code typed, end it with #)" : "");
        return;
    }
    if (!strcmp(a, "swipe") && argc > 2) { card_in(argv[2], "(alarm swipe)"); kprintf("%s\n", kmsg); return; }
    if (!strcmp(a, "card") && argc == 2) {
        if (!ncards) kprintf("no cards ('alarm card learn' then show a card to the reader)\n");
        for (int i = 0; i < ncards; i++) kprintf("  %s  %s\n", cards[i].uid, cards[i].name);
        return;
    }
    if (!strcmp(a, "test")) {
        char m[64];
        alarm_web_cmd("test", 0, 0, "keyboard", m, sizeof(m));
        kprintf("%s\n", m);
        return;
    }
    int changed = 0;
    if (armed && (!strcmp(a, "off") || !strcmp(a, "zone") || !strcmp(a, "set") || !strcmp(a, "code") || !strcmp(a, "shield") ||
                  !strcmp(a, "card") || !strcmp(a, "keypad") || !strcmp(a, "rfid") || !strcmp(a, "knob"))) {
        kprintf("disarm first ('alarm disarm <code>')\n");
        return;
    }
    if (!strcmp(a, "shield")) {                           /* the IoT shield (both variants): IN1-4, relay K1 / OUT1, LED */
        static char b[2048];
        int n = cfg_text(b, sizeof(b), 1);
        char *z = strstr(b, "# zone");
        if (z) n = (int)(z - b);
        const char *add = "siren_pin 24\r\narmed_pin 23\r\nzone 17 delay nc IN1 door\r\nzone 27 instant nc IN2 window\r\n"
                          "zone 22 interior no IN3 PIR\r\nzone 5 24h nc IN4 tamper\r\n";
        for (const char *s2 = add; *s2 && n < (int)sizeof(b) - 1; s2++) b[n++] = *s2;
        b[n] = 0;
        char e[80];
        lock(); parse(b, 0, e, sizeof(e)); unlock();
        kprintf("IoT shield: IN1 GPIO17 door (delay), IN2 GPIO27 window, IN3 GPIO22 PIR (interior, normally open),\n"
                "IN4 GPIO5 tamper (24h); siren = relay K1 / OUT1 GPIO24, LED GPIO23. Rename / remove with 'alarm zone'.\n");
        changed = 1;
    } else if (!strcmp(a, "remote") && argc > 2) {
        scopy(remote, !strcmp(argv[2], "off") || !strcmp(argv[2], "none") ? "" : argv[2], sizeof(remote));
        if (remote[0] && on) kprintf("note: a terminal should have its own alarm off ('alarm off') - the master decides\n");
        if (remote[0] && name_same(remote, net_name()) && !net_looping()) kprintf("note: that is this board's own name\n");
        hello_at = 0; master_ok = -1; rstate_at = 0;
        changed = 1;
    } else if (!strcmp(a, "on") || !strcmp(a, "off")) {
        on = !strcmp(a, "on");
        if (!on) { siren(0); set_state(DISARMED); }
        changed = 1;
    } else if (!strcmp(a, "code") && argc > 3) {
        if (!code_ok(argv[2])) { kprintf("wrong old code\n"); return; }
        if (strlen(argv[3]) < 4 || strlen(argv[3]) > 15) { kprintf("the new code: 4-15 characters\n"); return; }
        scopy(code, argv[3], sizeof(code));
        changed = 1;
    } else if (!strcmp(a, "zone") && argc > 2) {
        static char b[2048];
        int n = cfg_text(b, sizeof(b), 1);
        int pin;
        if (!strcmp(argv[2], "del") && argc > 3 && !to_int(argv[3], &pin)) {
            int k = -1; for (int i = 0; i < nz; i++) if (zones[i].pin == pin) k = i;
            if (k < 0) { kprintf("no zone on GPIO%d\n", pin); return; }
            for (int i = k; i < nz - 1; i++) zones[i] = zones[i + 1];
            nz--;
            changed = 1;
        } else if (argc > 5) {
            char l[96] = "zone "; int m = 5;
            for (int i = 2; i < argc && m < 90; i++) { for (const char *s = argv[i]; *s && m < 90; s++) l[m++] = *s; if (i + 1 < argc) l[m++] = ' '; }
            l[m] = 0;
            if (to_int(argv[2], &pin) || !pin_ok(pin)) { kprintf("GPIO 2-27\n"); return; }
            if (strcmp(argv[3], "instant") && strcmp(argv[3], "delay") && strcmp(argv[3], "interior") && strcmp(argv[3], "24h")) { kprintf("type: instant, delay, interior or 24h\n"); return; }
            if (strcmp(argv[4], "nc") && strcmp(argv[4], "no")) { kprintf("nc (normally closed) or no (normally open)\n"); return; }
            /* the text without this pin's old zone + the new line */
            char *o = b, *w = b;
            while (*o) {
                char *ls = o; while (*o && *o != '\n') o++; if (*o) o++;
                int dropme = 0;
                if (!strncmp(ls, "zone ", 5)) { int p2; char t[4] = { 0 }; int q = 0; for (const char *s = ls + 5; *s >= '0' && *s <= '9' && q < 3; s++) t[q++] = *s; if (!to_int(t, &p2) && p2 == pin) dropme = 1; }
                if (!dropme) { while (ls < o) *w++ = *ls++; } else ls = o;
            }
            *w = 0; n = (int)(w - b);
            for (int i = 0; l[i] && n < (int)sizeof(b) - 3; i++) b[n++] = l[i];
            b[n++] = '\r'; b[n++] = '\n'; b[n] = 0;
            char e[80];
            lock(); parse(b, 0, e, sizeof(e)); unlock();
            if (e[0]) kprintf("%s\n", e);
            changed = 1;
        } else { kprintf("alarm zone <gpio> <instant|delay|interior|24h> <nc|no> <name>   /   alarm zone del <gpio>\n"); return; }
    } else if (!strcmp(a, "card") && argc > 2 && !strcmp(argv[2], "learn")) {
        if (!access_active()) { kprintf("no card reader set up ('alarm rfid rc522' / 'alarm rfid wiegand <d0> <d1>')\n"); return; }
        learn_until = timer_us() + 30000000ULL;
        display_poke();
        kprintf("show the new card to the reader within 30 s (it is saved by itself)\n");
        return;
    } else if (!strcmp(a, "card") && argc > 3 && (!strcmp(argv[2], "del") || !strcmp(argv[2], "add"))) {
        static char b[3072];
        int n = cfg_text(b, sizeof(b), 1), found = 0;
        if (argv[2][0] == 'd') {                          /* drop the line(s) of that card (number or name) */
            char *o = b, *w = b;
            while (*o) {
                char *ls = o; while (*o && *o != '\n') o++; if (*o) o++;
                int dropme = 0;
                if (!strncmp(ls, "card ", 5)) {
                    char u[24]; int q = 0; const char *p2 = ls + 5; while (*p2 && *p2 != ' ' && q < 23) u[q++] = *p2++; u[q] = 0;
                    char nm[64]; int r = 0; if (*p2 == ' ') p2++; while (*p2 && *p2 != '\r' && *p2 != '\n' && r < 63) nm[r++] = *p2++; nm[r] = 0;
                    char want[64]; int wl = 0;           /* the name may have spaces: join the words */
                    for (int i = 3; i < argc && wl < 62; i++) { for (const char *s2 = argv[i]; *s2 && wl < 62; s2++) want[wl++] = *s2; if (i + 1 < argc) want[wl++] = ' '; }
                    want[wl] = 0;
                    char low[64]; int i2 = 0; for (; want[i2]; i2++) low[i2] = want[i2] >= 'A' && want[i2] <= 'F' ? (char)(want[i2] + 32) : want[i2]; low[i2] = 0;
                    if (!strcmp(u, low) || !strcmp(nm, want)) dropme = found = 1;
                }
                if (!dropme) while (ls < o) *w++ = *ls++;
            }
            *w = 0; n = (int)(w - b);
            if (!found) { kprintf("no such card (see 'alarm card')\n"); return; }
        } else {
            char l[96] = "card "; int m = 5;
            for (int i = 3; i < argc && m < 90; i++) { for (const char *s2 = argv[i]; *s2 && m < 90; s2++) l[m++] = *s2; if (i + 1 < argc) l[m++] = ' '; }
            l[m] = 0;
            for (int i = 0; l[i] && n < (int)sizeof(b) - 3; i++) b[n++] = l[i];
            b[n++] = '\r'; b[n++] = '\n'; b[n] = 0;
        }
        char e[80];
        lock(); parse(b, 0, e, sizeof(e)); unlock();
        if (e[0]) kprintf("%s\n", e);
        changed = 1;
    } else if ((!strcmp(a, "keypad") || !strcmp(a, "rfid") || (!strcmp(a, "knob") && argc >= 2))) {
        char l[96]; int m = 0;
        for (int i = 1; i < argc && m < 90; i++) { for (const char *s2 = argv[i]; *s2 && m < 90; s2++) l[m++] = *s2; if (i + 1 < argc) l[m++] = ' '; }
        l[m] = 0;
        char *ww[12]; char cp[96]; int kk = 0; scopy(cp, l, sizeof(cp));
        for (char *q = cp; *q && kk < 12; ) { while (*q == ' ') *q++ = 0; if (!*q) break; ww[kk++] = q; while (*q && *q != ' ') q++; }
        if (access_set(kk, ww)) {
            kprintf("alarm keypad plug [reversed]  |  alarm keypad shield  |  alarm keypad gpio [<r1> .. <c4>] (a pin may be gnd)  |  alarm keypad i2c [addr] [swap]  |  alarm keypad touch [<scl> <sdo>] [grid]  |  alarm keypad off\n"
                    "alarm rfid rc522 [rst gpio]  |  alarm rfid wiegand <d0> <d1>  |  alarm rfid off\n"
                    "alarm knob [<tra> <trb> <push> <confirm> <back>] [reverse]  |  alarm knob off   (default pins 31 33 35 37 40)\n");
            char e2[80]; static char b2[3072]; cfg_text(b2, sizeof(b2), 1); lock(); parse(b2, 0, e2, sizeof(e2)); unlock();   /* undo */
            return;
        }
        static char b[3072];
        int n = cfg_text(b, sizeof(b), 1);
        char e[80];
        lock(); parse(b, 0, e, sizeof(e)); unlock();
        (void)n;
        changed = 1;
    } else if (!strcmp(a, "set") && argc > 3) {
        if (!strcmp(argv[2], "code") || !strcmp(argv[2], "zone") || !strcmp(argv[2], "state")) { kprintf("use 'alarm code <old> <new>', 'alarm zone', 'alarm on|off'\n"); return; }
        char l[96]; int m = 0;
        for (int i = 2; i < argc && m < 90; i++) { for (const char *s = argv[i]; *s && m < 90; s++) l[m++] = *s; if (i + 1 < argc) l[m++] = ' '; }
        l[m] = 0;
        char e[80];
        lock(); struct zone keep[MAXZ]; int kn = nz; memcpy(keep, zones, sizeof(keep));
        static char b[2048];
        int n = cfg_text(b, sizeof(b), 1);
        for (int i = 0; l[i] && n < (int)sizeof(b) - 3; i++) b[n++] = l[i];
        b[n++] = '\r'; b[n++] = '\n'; b[n] = 0;
        parse(b, 0, e, sizeof(e));
        if (nz != kn) { memcpy(zones, keep, sizeof(keep)); nz = kn; }
        unlock();
        if (e[0]) { kprintf("%s\n(keys: exit entry siren siren_pin armed_pin sound volume voice photo photos video entry_photo mqtt)\n", e); return; }
        changed = 1;
    } else {
        kprintf("usage: alarm                      status, zones\n"
                "       alarm on | off             the alarm on / off (off only when disarmed)\n"
                "       alarm arm <code>           arm (away): exit time, then armed\n"
                "       alarm home <code>          arm, but 'interior' zones are bypassed (you are inside)\n"
                "       alarm disarm <code>\n"
                "       alarm panic                alarm now\n"
                "       alarm zone <gpio> <instant|delay|interior|24h> <nc|no> <name>    add / change a zone\n"
                "       alarm zone del <gpio>\n"
                "       alarm set <key> <value>    exit entry siren (s), siren_pin armed_pin (GPIO|none), sound on|off,\n"
                "                                  volume, voice <folder>|none, photo on|off, photos 1-10, video <s>,\n"
                "                                  entry_photo on|off, mqtt on|off\n"
                "       alarm code <old> <new>     change the code (default 1234!)\n"
                "       alarm shield               zones + siren for the RoboOS IoT shield (IN1-IN4, relay K1, LED)\n"
                "       alarm keypad plug [reversed]   the keypad's 8-pin connector pushed onto header pins 23-37 (inner row)\n"
                "       alarm keypad shield        with the IoT shield: wires 1-8 -> pins 33 35 37 40 38 26 12 + any GND (39)\n"
                "       alarm keypad test          live: which key is seen, which lines are low (30 s)\n"
                "       alarm keypad gpio          4x4 keypad straight on the header: wires 1-8 -> pins 29 31 33 35 32 36 38 40\n"
                "                                  (GPIO 5 6 13 19 rows, 12 16 20 21 columns; not with the IoT shield)\n"
                "       alarm keypad gpio <r1> <r2> <r3> <r4> <c1> <c2> <c3> [c4]   other pins\n"
                "       alarm keypad i2c [addr] [swap]   keypad on a PCF8574 (default 0x20)   |  alarm keypad off\n"
                "       alarm keypad touch [<scl> <sdo>] [grid]   16-key touch pad TTP229 (not I2C!): SCL GPIO20 = pin 38, SDO GPIO21 = pin 40,\n"
                "                                  3.3 V; pads 1-9, 10 = 0, 11 = *, 12 = #, 13-16 = A-D ('grid' = 123A/456B/789C/*0#D)\n"
                "       alarm rfid rc522 [rst]     RC522 card reader on SPI0 (GPIO8-11)\n"
                "       alarm knob                 rotary knob + CONFIRM / BACK: GPIO 6 13 19 26 21 = pins 31 33 35 37 40\n"
                "                                  (turn = digit, push = add it, BACK = delete, CONFIRM = #); 'reverse' turns the other way\n"
                "       alarm rfid wiegand <d0> <d1>   Wiegand reader / keypad   |  alarm rfid off\n"
                "       alarm card                 the cards; alarm card learn (show a new card in 30 s),\n"
                "                                  alarm card add <hex> [name], alarm card del <hex|name>\n"
                "       alarm key 1234#            type on the keypad from here; alarm swipe <hex> = a card read\n"
                "       alarm remote <master>|off  this board = a keypad terminal of the master board (RoboOS name,\n"
                "                                  Ethernet/WiFi on the same LAN); set the same 'http token' on both\n"
                "  keypad: code + # = arm (disarmed) / disarm, code + A = arm away, B = arm home, D = disarm, * = clear\n"
                "       alarm test                 siren + tone for 2 s\n"
                "       alarm log                  the last 48 events (also /ALARM.LOG)\n"
                "  web page: http(s)://<board>/alarm   (token or login like /camera)\n");
        return;
    }
    if (changed) {
        setup_pins();
        sound_volume(volume);
        if (save_cfg()) kprintf("(not saved: no SD card or write error)\n");
        else kprintf("(saved in /ALARM.TXT)\n");
        lock(); event("settings changed from the keyboard", ""); unlock();
        conflicts();
        fx |= FX_SAVE_ST;
        mq_dirty = 1;
        mqtt_rediscover();
    }
    show();
}

/* 0.154 (pins page): what the alarm does with GPIO p; 0 = nothing */
int alarm_pin_use(int p, char *b, int max)
{
    static const char *const tn[4] = { "instant", "delay", "interior", "24h" };
    if (!on || p < 0 || max < 48) return 0;
    const char *s = p == siren_pin ? "alarm siren" : p == armed_pin ? "alarm LED" : 0;
    int n = 0;
    if (s) { while (*s) b[n++] = *s++; b[n] = 0; return 1; }
    for (int i = 0; i < nz; i++) if (zones[i].pin == p) {
        const struct zone *z = &zones[i];
        for (s = "alarm zone "; *s; s++) b[n++] = *s;
        for (int k = 0; k < 23 && z->name[k] && n < max - 20; k++) { char c = z->name[k]; b[n++] = (c < 32 || c > 126 || c == '"' || c == '\\') ? '?' : c; }
        b[n++] = ' '; b[n++] = '(';
        for (s = tn[z->type & 3]; *s; s++) b[n++] = *s;
        for (s = z->nc ? ", nc)" : ", no)"; *s; s++) b[n++] = *s;
        b[n] = 0;
        return 1;
    }
    return 0;
}
