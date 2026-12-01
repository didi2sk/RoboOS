/*
 * lock.c - door access control (0.153): users with a code and / or a card, a relay for the lock, a log.
 *
 * Readers are the alarm's (access.c: keypad, RC522, Wiegand, knob - `alarm keypad|rfid|knob ...`), also on
 * other boards (a terminal: `alarm remote <controller>`); alarm.c hands every finished code (digits + #) and
 * every card to lock_code() / lock_card() FIRST. A known user -> the door opens (and, with the right `alarm`,
 * an armed alarm is disarmed with it); unknown -> the alarm treats it as before (its own code / cards).
 * So one board can be everything (keypad + NFC + lock + alarm + doorbell), or a terminal at the door sends
 * the codes to the controller inside, which decides and switches the relay (`where local`, the safe way: the
 * lock wire never leaves the house) or tells the terminal to switch its own relay (`where terminal|both`,
 * message "ALM O <s> <r>" - authenticated like all terminal traffic).
 *
 * /LOCK.TXT:  state on|off, relay <gpio> (default 25 = K2 of the THT shield / OUT2), active high|low,
 *   type strike|magnet (strike: relay ON for `open` seconds; magnet: relay ON all the time, OFF to open),
 *   open <s> (1-60, default 5), where local|terminal|both, button <gpio>|off (exit button to GND),
 *   sensor <gpio>|off + sensor_type nc|no (door contact: "door open", forced open, held open after `held` s),
 *   beep on|off, mqtt on|off, and the users:  user <name> [code <digits>] [card <uid>] [alarm] [off]
 * /LOCK.LOG: the last LOGN lines (rewritten 2 s after a change), also in RAM for the web page.
 *
 * Cores: codes / cards / the exit button / the relay timing on core 0 (lock_poll from con_trygetc, alarm_poll);
 * web + MQTT on core 1 only queue (open_req, user changes under the spinlock, cfg_dirty) - FAT is core 0 only.
 */
#include "kernel.h"
#include "sd.h"

#define MAXU 32
#define LOGN 100
#define LOGW 72

struct user { char name[20], code[12], card[22]; u8 alarm, off; };
static struct user users[MAXU];
static int nu;
static int on, relay = 25, act_high = 1, magnet, open_s = 5, where, button = -1, sensor = -1, sensor_no, held_s = 30;
static int beep = 1, use_mqtt = 1, loaded;
static volatile u8 lk;
static void L(void) { while (__atomic_test_and_set(&lk, __ATOMIC_ACQUIRE)) ; }
static void U(void) { __atomic_clear(&lk, __ATOMIC_RELEASE); }

static char logs[LOGN][LOGW];
static int lg_n, lg_head;                                 /* lg_head = where the next line goes */
static volatile int lg_dirty, cfg_dirty;
static u64 lg_save_at;

static u64 open_until, held_at, wrong_until, learn_until;
static int is_open, door_open = -1, door_cnt, forced, held_said, wrong, busy;
static char learn_name[20], last_who[24], last_when[24];
static u32 opens;
static int bcnt, bwas = 1;

/* open asked from another core (web, MQTT, the terminal's "O" message) */
static volatile int open_req;                             /* 1 = open the local relay */
static char req_who[32];
static volatile int rem_secs, rem_relay;                  /* terminal: the controller said "open" */

/* MQTT: state changes + events, taken by core 1 */
static volatile int mq_state_dirty = 1, mq_door_dirty = 1;
static struct { char type[10], who[24]; } mq_ev[4];
static volatile int mq_h, mq_t;

static void scopy(char *d, const char *s, int max) { int i = 0; for (; s[i] && i < max - 1; i++) d[i] = s[i]; d[i] = 0; }
static int eqi(const char *a, const char *b)
{
    for (; *a && *b; a++, b++) { char x = *a, y = *b; if (x >= 'A' && x <= 'Z') x += 32; if (y >= 'A' && y <= 'Z') y += 32; if (x != y) return 0; }
    return !*a && !*b;
}
static int same_ct(const char *a, const char *b)          /* constant time for equal lengths */
{
    int la = (int)strlen(a), lb = (int)strlen(b), d = la ^ lb;
    for (int i = 0; i < la && i < lb; i++) d |= a[i] ^ b[i];
    return d == 0;
}

int lock_is_on(void) { return on; }
int lock_uses_pin(int p) { return on && p >= 0 && (p == relay || p == button || p == sensor); }

static void event(const char *type, const char *text, const char *who)
{
    char tb[32] = "";
    u64 now = clock_now();
    if (now) clock_format(tb, now, 0);
    else { u32 up = (u32)(timer_us() / 1000000); char d[12]; int k = 0, n0 = 0; tb[n0++] = '+';   /* no clock yet: seconds since the start */
           do d[k++] = (char)('0' + up % 10); while ((up /= 10)); while (k) tb[n0++] = d[--k]; tb[n0++] = 's'; tb[n0] = 0; }
    L();
    char *o = logs[lg_head];
    int n = 0;
    for (const char *s = tb; *s && n < LOGW - 1; s++) o[n++] = *s;
    if (n < LOGW - 1) o[n++] = ' ';
    for (const char *s = text; *s && n < LOGW - 1; s++) o[n++] = *s;
    if (who && who[0]) { if (n < LOGW - 1) o[n++] = ' '; for (const char *s = who; *s && n < LOGW - 1; s++) o[n++] = *s >= 32 && *s < 127 ? *s : '?'; }
    o[n] = 0;
    lg_head = (lg_head + 1) % LOGN;
    if (lg_n < LOGN) lg_n++;
    int h = mq_h;
    if (type && (h + 1) % 4 != mq_t) { scopy(mq_ev[h].type, type, sizeof(mq_ev[h].type)); scopy(mq_ev[h].who, who ? who : "", sizeof(mq_ev[h].who)); __atomic_store_n(&mq_h, (h + 1) % 4, __ATOMIC_RELEASE); }
    U();
    lg_dirty = 1;
    kprintf("\n[LOCK] %s%s%s\n", text, who && who[0] ? " " : "", who ? who : "");
}

/* ---------------- settings ---------------- */

static int pin_ok(int p) { return p >= 0 && p <= 27 && p != 14 && p != 15; }
static int numv(const char *s, int *v) { u64 x; if (!parse_num(s, &x) || x > 100000) return 0; *v = (int)x; return 1; }

/* one settings line "key value..." (words); 0 ok, else the error text */
static const char *set_line(int k, char **w)
{
    const char *a = w[0], *b = k > 1 ? w[1] : "";
    int v = 0;
    if (!strcmp(a, "state")) on = !strcmp(b, "on");
    else if (!strcmp(a, "relay")) { if (!strcmp(b, "off")) relay = -1; else if (!numv(b, &v) || !pin_ok(v)) return "relay: a GPIO 0-27 or off"; else relay = v; }
    else if (!strcmp(a, "active")) act_high = strcmp(b, "low") != 0;
    else if (!strcmp(a, "type")) { if (strcmp(b, "strike") && strcmp(b, "magnet")) return "type: strike or magnet"; magnet = b[0] == 'm'; }
    else if (!strcmp(a, "open")) { if (!numv(b, &v) || v < 1 || v > 60) return "open: 1-60 seconds"; open_s = v; }
    else if (!strcmp(a, "where")) { if (!strcmp(b, "local")) where = 0; else if (!strcmp(b, "terminal")) where = 1; else if (!strcmp(b, "both")) where = 2; else return "where: local, terminal or both"; }
    else if (!strcmp(a, "button")) { if (!strcmp(b, "off")) button = -1; else if (!numv(b, &v) || !pin_ok(v)) return "button: a GPIO 0-27 or off"; else button = v; }
    else if (!strcmp(a, "sensor")) { if (!strcmp(b, "off")) sensor = -1; else if (!numv(b, &v) || !pin_ok(v)) return "sensor: a GPIO 0-27 or off"; else sensor = v; }
    else if (!strcmp(a, "sensor_type")) sensor_no = !strcmp(b, "no");
    else if (!strcmp(a, "held")) { if (!numv(b, &v) || v > 3600) return "held: 0-3600 seconds (0 = no warning)"; held_s = v; }
    else if (!strcmp(a, "beep")) beep = strcmp(b, "off") != 0;
    else if (!strcmp(a, "mqtt")) use_mqtt = strcmp(b, "off") != 0;
    else return "unknown setting: state relay active type open where button sensor sensor_type held beep mqtt";
    return 0;
}

static int name_ok(const char *s)
{
    int n = 0;
    for (; s[n]; n++) { char c = s[n]; if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.')) return 0; }
    return n >= 1 && n < 20;
}
static int code_fmt(const char *s) { int n = 0; for (; s[n]; n++) if (s[n] < '0' || s[n] > '9') return 0; return n >= 4 && n <= 10; }
static int card_fmt(char *s)                              /* hex, lower-cased in place */
{
    int n = 0;
    for (; s[n]; n++) { char c = s[n]; if (c >= 'A' && c <= 'F') s[n] = c = (char)(c + 32); if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return 0; }
    return n >= 4 && n <= 20;
}
static int find(const char *name) { for (int i = 0; i < nu; i++) if (eqi(users[i].name, name)) return i; return -1; }

/* add / change a user (call with the lock held); fields: 0 = keep, "-" = clear; flags -1 = keep */
static const char *user_put(const char *name, const char *code, const char *card, int alarm, int off)
{
    if (!name_ok(name)) return "name: 1-19 letters, digits, _ - . (no spaces)";
    char cd[22] = "";
    if (card && strcmp(card, "-")) { scopy(cd, card, sizeof(cd)); if (!card_fmt(cd)) return "card: 4-20 hex digits"; }
    if (code && strcmp(code, "-") && !code_fmt(code)) return "code: 4-10 digits";
    int k = find(name);
    for (int i = 0; i < nu; i++) {
        if (i == k) continue;
        if (code && code[0] && strcmp(code, "-") && !strcmp(users[i].code, code)) return "this code belongs to another user";
        if (cd[0] && !strcmp(users[i].card, cd)) return "this card belongs to another user";
    }
    if (k < 0) {
        if (nu >= MAXU) return "too many users (32)";
        k = nu++;
        memset(&users[k], 0, sizeof(users[k]));
        scopy(users[k].name, name, sizeof(users[k].name));
    }
    if (code) scopy(users[k].code, strcmp(code, "-") ? code : "", sizeof(users[k].code));
    if (card) scopy(users[k].card, cd, sizeof(users[k].card));
    if (alarm >= 0) users[k].alarm = (u8)alarm;
    if (off >= 0) users[k].off = (u8)off;
    return 0;
}

static int words(char *line, char **w, int max)
{
    int k = 0;
    for (char *p = line; *p && k < max;) {
        while (*p == ' ' || *p == '\t') p++;
        if (!*p) break;
        w[k++] = p;
        while (*p && *p != ' ' && *p != '\t') p++;
        if (*p) *p++ = 0;
    }
    return k;
}

static void parse(char *p)
{
    nu = 0;
    while (*p) {
        char *e = p; while (*e && *e != '\n') e++;
        char line[160]; int n = (int)(e - p); if (n > 159) n = 159;
        memcpy(line, p, (size_t)n); line[n] = 0;
        while (n && (line[n - 1] == '\r' || line[n - 1] == ' ')) line[--n] = 0;
        p = *e ? e + 1 : e;
        char *w[10]; int k = words(line, w, 10);
        if (!k || w[0][0] == '#') continue;
        if (!strcmp(w[0], "user") && k > 1) {
            const char *code = 0, *card = 0; int al = 0, off = 0;
            for (int i = 2; i < k; i++) {
                if (!strcmp(w[i], "code") && i + 1 < k) code = w[++i];
                else if (!strcmp(w[i], "card") && i + 1 < k) card = w[++i];
                else if (!strcmp(w[i], "alarm")) al = 1;
                else if (!strcmp(w[i], "off")) off = 1;
            }
            user_put(w[1], code ? code : "-", card ? card : "-", al, off);
        } else set_line(k, w);
    }
}

static int cfg_text(char *b, int max)
{
    int n = 0;
    #define P(s) do { const char *s_ = (s); while (*s_ && n < max - 1) b[n++] = *s_++; } while (0)
    #define PN(v) do { char t_[8]; int k_ = 0, v_ = (v); if (v_ < 0) { P("off"); break; } do t_[k_++] = (char)('0' + v_ % 10); while ((v_ /= 10)); while (k_ && n < max - 1) b[n++] = t_[--k_]; } while (0)
    P("# RoboOS door access (lock)\r\nstate "); P(on ? "on" : "off");
    P("\r\nrelay "); PN(relay); P("\r\nactive "); P(act_high ? "high" : "low");
    P("\r\ntype "); P(magnet ? "magnet" : "strike"); P("\r\nopen "); PN(open_s);
    P("\r\nwhere "); P(where == 0 ? "local" : where == 1 ? "terminal" : "both");
    P("\r\nbutton "); PN(button); P("\r\nsensor "); PN(sensor); P("\r\nsensor_type "); P(sensor_no ? "no" : "nc");
    P("\r\nheld "); PN(held_s); P("\r\nbeep "); P(beep ? "on" : "off"); P("\r\nmqtt "); P(use_mqtt ? "on" : "off"); P("\r\n");
    for (int i = 0; i < nu; i++) {
        P("user "); P(users[i].name);
        if (users[i].code[0]) { P(" code "); P(users[i].code); }
        if (users[i].card[0]) { P(" card "); P(users[i].card); }
        if (users[i].alarm) P(" alarm");
        if (users[i].off) P(" off");
        P("\r\n");
    }
    #undef P
    #undef PN
    b[n] = 0;
    return n;
}

static int save(void)
{
    static char b[4096];
    L(); int n = cfg_text(b, sizeof(b)); U();
    if (!fat_mounted()) return -1;
    return fat_write_file("/LOCK.TXT", b, (u32)n);
}

static void log_save(void)
{
    static char b[LOGN * (LOGW + 2)];
    int n = 0;
    L();
    for (int i = 0; i < lg_n; i++) {
        const char *s = logs[(lg_head - lg_n + i + LOGN) % LOGN];
        while (*s) b[n++] = *s++;
        b[n++] = '\r'; b[n++] = '\n';
    }
    U();
    if (fat_mounted()) fat_write_file("/LOCK.LOG", b, (u32)n);
}

static void relay_set(int open)
{
    if (relay < 0) return;
    int energise = magnet ? !open : open;                 /* magnet: powered = locked */
    gpio_set(relay, energise ? act_high : !act_high);
}

static void setup_pins(void)
{
    if (!on) return;
    if (relay >= 0) { gpio_func(relay, 1); relay_set(0); }
    if (button >= 0) { gpio_func(button, 0); gpio_pull(button, 2); bcnt = 0; bwas = 1; }
    if (sensor >= 0) { gpio_func(sensor, 0); gpio_pull(sensor, 2); door_open = -1; door_cnt = 0; }
    is_open = 0; open_until = 0;
    mq_state_dirty = mq_door_dirty = 1;
}

/* kernel_main, after fat_mount (core 0, before core 1 starts) */
void lock_boot(void)
{
    static char b[4096];
    struct fat_file f;
    loaded = 1;
    if (fat_mounted() && !fat_open("/LOCK.TXT", &f)) {
        int n = fat_read(&f, b, sizeof(b) - 1);
        if (n > 0) { b[n] = 0; parse(b); }
    }
    if (fat_mounted() && !fat_open("/LOCK.LOG", &f)) {
        static char lb[LOGN * (LOGW + 2)];
        int n = fat_read(&f, lb, sizeof(lb) - 1);
        if (n > 0) {
            lb[n] = 0;
            for (char *p = lb; *p;) {
                char *e = p; while (*e && *e != '\n') e++;
                int l = (int)(e - p); while (l && (p[l - 1] == '\r' || p[l - 1] == ' ')) l--;
                if (l > 0) { if (l > LOGW - 1) l = LOGW - 1; memcpy(logs[lg_head], p, (size_t)l); logs[lg_head][l] = 0; lg_head = (lg_head + 1) % LOGN; if (lg_n < LOGN) lg_n++; }
                p = *e ? e + 1 : e;
            }
        }
    }
    if (!on) return;
    setup_pins();
    kprintf("lock: on, %d user%s, relay GPIO%d ('lock' or the web page /lock)\n", nu, nu == 1 ? "" : "s", relay);
}

/* ---------------- opening ---------------- */

static void do_open(void)
{
    open_until = timer_us() + (u64)open_s * 1000000;
    if (!is_open) { is_open = 1; relay_set(1); mq_state_dirty = 1; }
    opens++;
    if (beep && !sound_is_exclusive()) sound_tone(1300, 250);
    display_poke();
}

/* a grant on core 0: src = "" (this board's readers) or the terminal's name */
static void grant(const char *who, const char *how, const char *src)
{
    char t[64];
    scopy(t, "opened by", sizeof(t));
    scopy(last_who, who, sizeof(last_who));
    { char tb[32] = ""; u64 now = clock_now(); if (now) { clock_format(tb, now, 0); scopy(last_when, tb, sizeof(last_when)); } else last_when[0] = 0; }
    char w[48]; int n = 0;
    for (const char *s = who; *s && n < 30; s++) w[n++] = *s;
    w[n++] = ' '; w[n++] = '(';
    for (const char *s = how; *s && n < 44; s++) w[n++] = *s;
    if (src && src[0]) { w[n++] = ' '; for (const char *s = src; *s && n < 45; s++) w[n++] = *s; }
    w[n++] = ')'; w[n] = 0;
    event("granted", t, w);
    int remote_src = src && src[0];
    if (!remote_src || where != 1) do_open();             /* the relay here */
    if (remote_src) alarm_term_open(src, open_s, where != 0);   /* feedback on the terminal (+ its relay) */
}

static void denied(const char *what, const char *name, const char *src)
{
    char w[64];
    scopy(w, what, sizeof(w));
    if (name && name[0]) { int n = (int)strlen(w); scopy(w + n, " ", (int)sizeof(w) - n); scopy(w + n + 1, name, (int)sizeof(w) - n - 1); }
    if (src && src[0]) { int n = (int)strlen(w); scopy(w + n, " at ", (int)sizeof(w) - n); n = (int)strlen(w); scopy(w + n, src, (int)sizeof(w) - n); }
    event("denied", "DENIED:", w);
    if (++wrong >= 5) { wrong = 0; wrong_until = timer_us() + 60000000ULL; event("denied", "blocked for 60 s (5 wrong tries)", ""); }
    if (beep && !sound_is_exclusive()) sound_tone(300, 500);
}

/* alarm.c, core 0: a finished code. 1 = opened (*disarm: this user may also disarm the alarm), 0 = not a door
 * code (the alarm looks at it next), -1 = refused here (blocked / user off): msg says why */
int lock_code(const char *code, const char *src, char *msg, int mmax, int *disarm, char *who, int wmax)
{
    *disarm = 0;
    if (!on) return 0;
    if (wrong_until && timer_us() < wrong_until) { scopy(msg, "blocked for a while", mmax); return -1; }
    int k = -1;
    L();
    for (int i = 0; i < nu; i++) if (users[i].code[0] && same_ct(users[i].code, code)) k = i;
    struct user u; if (k >= 0) u = users[k];
    U();
    if (k < 0) return 0;
    if (u.off) { denied("user switched off:", u.name, src); scopy(msg, "user is switched off", mmax); return -1; }
    wrong = 0;
    grant(u.name, "code", src);
    *disarm = u.alarm;
    scopy(who, u.name, wmax);
    scopy(msg, "OPEN ", mmax); scopy(msg + 5, u.name, mmax - 5);
    return 1;
}

/* a card; 2 = it was the card being learned */
int lock_card(const char *uid, const char *src, char *msg, int mmax, int *disarm, char *who, int wmax)
{
    *disarm = 0;
    if (!on) return 0;
    if (learn_until && timer_us() < learn_until) {
        learn_until = 0;
        L();
        const char *e = user_put(learn_name, 0, uid, -1, -1);
        U();
        if (e) { scopy(msg, e, mmax); event(0, "card not learned:", e); return 2; }
        cfg_dirty = 1;
        event(0, "card learned for", learn_name);
        scopy(msg, "card learned", mmax);
        if (beep && !sound_is_exclusive()) sound_tone(2400, 300);
        return 2;
    }
    if (wrong_until && timer_us() < wrong_until) { scopy(msg, "blocked for a while", mmax); return -1; }
    int k = -1;
    L();
    for (int i = 0; i < nu; i++) if (users[i].card[0] && !strcmp(users[i].card, uid)) k = i;
    struct user u; if (k >= 0) u = users[k];
    U();
    if (k < 0) return 0;
    if (u.off) { denied("user switched off:", u.name, src); scopy(msg, "user is switched off", mmax); return -1; }
    wrong = 0;
    grant(u.name, "card", src);
    *disarm = u.alarm;
    scopy(who, u.name, wmax);
    scopy(msg, "OPEN ", mmax); scopy(msg + 5, u.name, mmax - 5);
    return 1;
}

/* alarm.c: nobody knew this code / card (only counted here when the alarm itself is off) */
void lock_unknown(const char *what, const char *src)
{
    if (on) denied(what, "", src);
}

/* any core: web / MQTT / shell */
void lock_open_request(const char *who)
{
    L(); scopy(req_who, who, sizeof(req_who)); U();
    __atomic_store_n(&open_req, 1, __ATOMIC_RELEASE);
}

/* core 1 (alarm.c, a terminal): the controller's "ALM O <secs> <relay>" */
void lock_remote_open(int secs, int with_relay)
{
    if (secs < 1) secs = 1;
    if (secs > 60) secs = 60;
    __atomic_store_n(&rem_relay, with_relay, __ATOMIC_RELEASE);
    __atomic_store_n(&rem_secs, secs, __ATOMIC_RELEASE);
}

/* core 0, con_trygetc */
void lock_poll(void)
{
    static u64 next;
    u64 t = timer_us();
    if (busy || t < next) return;
    next = t + 5000;
    int rs = __atomic_exchange_n(&rem_secs, 0, __ATOMIC_ACQ_REL);
    if (rs) {                                             /* a terminal: the controller opened */
        if (beep && !sound_is_exclusive()) sound_tone(1300, 250);
        if (on && rem_relay) { open_until = t + (u64)rs * 1000000; if (!is_open) { is_open = 1; relay_set(1); mq_state_dirty = 1; } opens++; }
    }
    if (!on) return;
    busy = 1;
    if (__atomic_exchange_n(&open_req, 0, __ATOMIC_ACQ_REL)) {
        char w[32]; L(); scopy(w, req_who, sizeof(w)); U();
        scopy(last_who, w, sizeof(last_who));
        { char tb[32] = ""; u64 now = clock_now(); if (now) { clock_format(tb, now, 0); scopy(last_when, tb, sizeof(last_when)); } }
        event("granted", "opened by", w);
        do_open();
    }
    if (is_open && t >= open_until) { is_open = 0; relay_set(0); mq_state_dirty = 1; display_poke(); }
    if (button >= 0 && !io_held()) {                      /* exit button: to GND, 30 ms debounce, once per press */
        int p = !gpio_get(button);
        if (p == bwas) bcnt = 0;
        else if (++bcnt >= 6) { bcnt = 0; bwas = p; if (p) { scopy(last_who, "exit button", sizeof(last_who)); event("button", "opened by", "the exit button"); do_open(); } }
    }
    if (sensor >= 0) {                                    /* door contact: nc = closed door pulls the pin low */
        int lvl = gpio_get(sensor);
        int op = sensor_no ? !lvl : lvl;
        if (op == door_open) door_cnt = 0;
        else if (++door_cnt >= 10) {                      /* 50 ms */
            door_cnt = 0;
            int first = door_open < 0;
            door_open = op; mq_door_dirty = 1;
            if (!first) {
                if (op) {
                    held_at = t; held_said = 0;
                    forced = !is_open && t > open_until + 10000000ULL;   /* nobody opened it in the last 10 s */
                    if (forced) { event("forced", "DOOR FORCED OPEN (no code, card or button)", ""); if (beep && !sound_is_exclusive()) sound_tone(300, 1000); }
                    else event(0, "door opened", "");
                } else event(0, "door closed", "");
            }
        }
        if (door_open == 1 && held_s && !held_said && t - held_at > (u64)held_s * 1000000) { held_said = 1; event("held", "door left open", ""); }
    }
    if (cfg_dirty) { cfg_dirty = 0; if (save()) kprintf("[LOCK] /LOCK.TXT not saved (no SD card?)\n"); mqtt_rediscover(); }
    if (lg_dirty && !lg_save_at) { lg_dirty = 0; lg_save_at = t + 2000000; }
    if (lg_save_at && t >= lg_save_at) { lg_save_at = 0; log_save(); }
    busy = 0;
}

/* the second row of the keypad display while the door is open / learning */
int lock_display(char *b, int max)
{
    u64 t = timer_us();
    if (!on) return 0;
    if (learn_until > t) { scopy(b, "show the new card", max); return 1; }
    if (is_open) { scopy(b, "OPEN ", max); scopy(b + 5, last_who, max - 5); return 1; }
    if (door_open == 1) { scopy(b, "door open", max); return 1; }
    return 0;
}

/* ---------------- web (any core) ---------------- */

static int jstr(char *b, int n, int max, const char *s)
{
    if (n < max - 1) b[n++] = '"';
    for (; *s && n < max - 8; s++) {
        if (*s == '"' || *s == '\\') { b[n++] = '\\'; b[n++] = *s; }
        else if ((u8)*s < 32 || (u8)*s > 126) b[n++] = '?';
        else b[n++] = *s;
    }
    if (n < max - 1) b[n++] = '"';
    return n;
}

int lock_web_json(char *b, int max, int admin)
{
    int n = 0;
    #define J(s) do { const char *s_ = (s); while (*s_ && n < max - 2) b[n++] = *s_++; } while (0)
    #define JN(v) do { char t_[12]; int k_ = 0; long v_ = (v); if (v_ < 0) { J("-"); v_ = -v_; } do t_[k_++] = (char)('0' + v_ % 10); while ((v_ /= 10)); while (k_ && n < max - 2) b[n++] = t_[--k_]; } while (0)
    u64 t = timer_us();
    L();
    J("{\"ok\":true,\"on\":"); J(on ? "true" : "false");
    J(",\"open\":"); J(is_open ? "true" : "false");
    J(",\"door\":"); J(sensor < 0 || door_open < 0 ? "null" : door_open ? "\"open\"" : "\"closed\"");
    J(",\"opens\":"); JN((long)opens);
    J(",\"last_who\":"); n = jstr(b, n, max, last_who); J(",\"last_when\":"); n = jstr(b, n, max, last_when);
    if (wrong_until > t) { J(",\"blocked\":"); JN((long)((wrong_until - t) / 1000000)); }
    if (learn_until > t) { J(",\"learning\":"); n = jstr(b, n, max, learn_name); }
    J(",\"relay\":"); JN(relay); J(",\"active\":\""); J(act_high ? "high" : "low"); J("\",\"type\":\""); J(magnet ? "magnet" : "strike");
    J("\",\"open_s\":"); JN(open_s); J(",\"where\":\""); J(where == 0 ? "local" : where == 1 ? "terminal" : "both");
    J("\",\"button\":"); JN(button); J(",\"sensor\":"); JN(sensor); J(",\"sensor_type\":\""); J(sensor_no ? "no" : "nc");
    J("\",\"held\":"); JN(held_s); J(",\"beep\":"); J(beep ? "true" : "false"); J(",\"mqtt\":"); J(use_mqtt ? "true" : "false");
    J(",\"readers\":"); J(access_active() ? "true" : "false");
    J(",\"users\":[");
    for (int i = 0; i < nu; i++) {
        if (i) J(",");
        J("{\"name\":"); n = jstr(b, n, max, users[i].name);
        J(",\"code\":"); J(users[i].code[0] ? "true" : "false");
        J(",\"card\":"); if (admin) n = jstr(b, n, max, users[i].card); else J(users[i].card[0] ? "true" : "false");
        J(",\"alarm\":"); J(users[i].alarm ? "true" : "false"); J(",\"off\":"); J(users[i].off ? "true" : "false"); J("}");
    }
    J("],\"log\":[");
    int cnt = lg_n < 40 ? lg_n : 40;                      /* newest first */
    for (int i = 0; i < cnt && n < max - 120; i++) {
        if (i) J(",");
        n = jstr(b, n, max, logs[(lg_head - 1 - i + 2 * LOGN) % LOGN]);
    }
    J("]}\n");
    U();
    #undef J
    #undef JN
    b[n] = 0;
    return n;
}

/* core 1: POST /api/lock. 1 = done, 0 = refused (msg) */
int lock_web_cmd(const char *cmd, const char *name, const char *code, const char *card, const char *key, const char *val,
                 int alarm, int off, const char *who, char *msg, int mmax)
{
    msg[0] = 0;
    if (!strcmp(cmd, "open")) {
        if (!on) { scopy(msg, "the lock is off ('lock on' or state = on)", mmax); return 0; }
        lock_open_request(who);
        scopy(msg, "opening", mmax);
        return 1;
    }
    if (!strcmp(cmd, "user")) {
        L();
        const char *e = user_put(name, code[0] ? code : 0, card[0] ? card : 0, alarm, off);
        U();
        if (e) { scopy(msg, e, mmax); return 0; }
        cfg_dirty = 1;
        scopy(msg, "user saved", mmax);
        return 1;
    }
    if (!strcmp(cmd, "del")) {
        L();
        int k = find(name);
        if (k >= 0) { for (int i = k; i < nu - 1; i++) users[i] = users[i + 1]; nu--; }
        U();
        if (k < 0) { scopy(msg, "no such user", mmax); return 0; }
        cfg_dirty = 1;
        scopy(msg, "user deleted", mmax);
        return 1;
    }
    if (!strcmp(cmd, "learn")) {
        if (!on) { scopy(msg, "the lock is off", mmax); return 0; }
        if (find(name) < 0) { scopy(msg, "no such user - add the user first", mmax); return 0; }
        if (!access_active()) { scopy(msg, "no card reader set up ('alarm rfid ...') - type the card number instead", mmax); return 0; }
        scopy(learn_name, name, sizeof(learn_name));
        learn_until = timer_us() + 30000000ULL;
        display_poke();
        scopy(msg, "show the card to the reader within 30 s", mmax);
        return 1;
    }
    if (!strcmp(cmd, "set")) {
        char k2[16], v2[24];
        scopy(k2, key, sizeof(k2)); scopy(v2, val, sizeof(v2));
        char *w[2] = { k2, v2 };
        int was_on = on, r0 = relay, a0 = act_high;
        L();
        const char *e = set_line(2, w);
        U();
        if (e) { scopy(msg, e, mmax); return 0; }
        if (was_on && r0 >= 0 && (!on || r0 != relay)) gpio_set(r0, !a0);   /* the old relay pin: released */
        setup_pins();
        if (on) access_setup();
        cfg_dirty = 1;
        scopy(msg, "saved", mmax);
        return 1;
    }
    scopy(msg, "cmd: open, user, del, learn, set", mmax);
    return 0;
}

/* ---------------- MQTT (core 1, one message per call) ---------------- */

int lock_enabled(void) { return on && use_mqtt; }
int lock_has_sensor(void) { return on && sensor >= 0; }
void lock_mqtt_resend(void) { mq_state_dirty = mq_door_dirty = 1; }

int lock_mqtt_next(char *sub, int smax, char *pl, int pmax, int *retain)
{
    if (!on || !use_mqtt) return 0;
    if (__atomic_exchange_n(&mq_state_dirty, 0, __ATOMIC_ACQ_REL)) {
        scopy(sub, "lock", smax); scopy(pl, is_open ? "UNLOCKED" : "LOCKED", pmax); *retain = 1;
        return 1;
    }
    if (sensor >= 0 && door_open >= 0 && __atomic_exchange_n(&mq_door_dirty, 0, __ATOMIC_ACQ_REL)) {
        scopy(sub, "lock/door", smax); scopy(pl, door_open ? "ON" : "OFF", pmax); *retain = 1;
        return 1;
    }
    if (mq_t != mq_h) {
        int t = mq_t, n = 0;
        scopy(sub, "lock/event", smax);
        #define A(s) do { const char *s_ = (s); while (*s_ && n < pmax - 2) pl[n++] = *s_++; } while (0)
        A("{\"event_type\":\""); A(mq_ev[t].type); A("\",\"who\":");
        n = jstr(pl, n, pmax, mq_ev[t].who);
        A("}");
        #undef A
        pl[n] = 0;
        *retain = 0;
        __atomic_store_n(&mq_t, (t + 1) % 4, __ATOMIC_RELEASE);
        return 1;
    }
    return 0;
}

/* ---------------- shell ---------------- */

static void status(void)
{
    kprintf("door access: %s", on ? "on" : "off ('lock on')");
    if (on) kprintf(", %s%s", is_open ? "OPEN" : "locked", sensor >= 0 ? (door_open == 1 ? ", door open" : door_open == 0 ? ", door closed" : "") : "");
    kprintf("\n  relay GPIO%d active %s, %s, opens for %d s, %s\n", relay, act_high ? "high" : "low",
            magnet ? "magnet (powered = locked)" : "strike (powered = open)", open_s,
            where == 0 ? "the relay is on this board" : where == 1 ? "the relay is on the terminal that asked" : "the relay here and on the terminal");
    if (button >= 0) kprintf("  exit button GPIO%d (to GND)\n", button); else kprintf("  exit button: none ('lock button <gpio>')\n");
    if (sensor >= 0) kprintf("  door contact GPIO%d (%s), 'left open' after %d s\n", sensor, sensor_no ? "no" : "nc", held_s);
    kprintf("  readers: %s\n", access_active() ? "set up (alarm keypad / rfid / knob)" : "none - set one with 'alarm keypad ...' / 'alarm rfid ...'");
    kprintf("  users: %d of %d", nu, MAXU);
    for (int i = 0; i < nu; i++) kprintf("%s%s%s%s%s", i ? ", " : "  ", users[i].name, users[i].code[0] ? " [code]" : "", users[i].card[0] ? " [card]" : "",
                                         users[i].off ? " (off)" : users[i].alarm ? " (+alarm)" : "");
    kprintf("\n  opened %u times%s%s%s%s\n", opens, last_who[0] ? ", last: " : "", last_who, last_when[0] ? " at " : "", last_when);
    if (wrong_until > timer_us()) kprintf("  blocked for %d s (wrong codes / cards)\n", (int)((wrong_until - timer_us()) / 1000000));
}

void lock_cmd(int argc, char **argv)
{
    const char *a = argc > 1 ? argv[1] : "";
    if (!loaded) lock_boot();
    if (!a[0]) { status(); return; }
    if (!strcmp(a, "log")) {
        int cnt = lg_n < 20 ? lg_n : 20;
        if (argc > 2 && !strcmp(argv[2], "all")) cnt = lg_n;
        for (int i = cnt - 1; i >= 0; i--) kprintf("%s\n", logs[(lg_head - 1 - i + 2 * LOGN) % LOGN]);
        if (!lg_n) kprintf("(empty)\n");
        return;
    }
    if (!strcmp(a, "open") && argc == 2) { if (!on) { kprintf("the lock is off ('lock on')\n"); return; } lock_open_request("the console"); return; }
    if (!strcmp(a, "on") || !strcmp(a, "off")) {
        if (on && a[1] == 'f' && relay >= 0) gpio_set(relay, !act_high);   /* released */
        on = a[1] == 'n';
        setup_pins();
        if (on) access_setup();
        if (save()) kprintf("(not saved: no SD card or write error)\n");
        mqtt_rediscover();
        status();
        return;
    }
    if (!strcmp(a, "user") && argc > 2) {
        const char *s = argv[2];
        if (!strcmp(s, "del") && argc > 3) {
            L(); int k = find(argv[3]); if (k >= 0) { for (int i = k; i < nu - 1; i++) users[i] = users[i + 1]; nu--; } U();
            if (k < 0) { kprintf("no such user\n"); return; }
        } else if (!strcmp(s, "learn") && argc > 3) {
            char m[80];
            lock_web_cmd("learn", argv[3], "", "", "", "", -1, -1, "console", m, sizeof(m));
            kprintf("%s\n", m);
            return;
        } else if ((!strcmp(s, "add") || !strcmp(s, "set")) && argc > 3) {
            const char *code = 0, *card = 0; int al = -1, off = -1;
            for (int i = 4; i < argc; i++) {
                if (!strcmp(argv[i], "code") && i + 1 < argc) code = argv[++i];
                else if (!strcmp(argv[i], "card") && i + 1 < argc) card = argv[++i];
                else if (!strcmp(argv[i], "alarm")) al = 1;
                else if (!strcmp(argv[i], "noalarm")) al = 0;
                else if (!strcmp(argv[i], "off")) off = 1;
                else if (!strcmp(argv[i], "on")) off = 0;
                else { kprintf("lock user add <name> [code <digits>] [card <hex>] [alarm|noalarm] [on|off]\n"); return; }
            }
            L(); const char *e = user_put(argv[3], code, card, al, off); U();
            if (e) { kprintf("%s\n", e); return; }
        } else { kprintf("lock user add <name> [code <digits>] [card <hex>] [alarm]  |  lock user learn <name>  |  lock user del <name>\n"); return; }
        if (save()) kprintf("(not saved: no SD card or write error)\n");
        status();
        return;
    }
    if (argc > 2) {                                       /* lock <setting> <value> */
        char m[80];
        if (!lock_web_cmd("set", "", "", "", a, argv[2], -1, -1, "console", m, sizeof(m))) { kprintf("%s\n", m); return; }
        if (save()) kprintf("(not saved: no SD card or write error)\n");
        cfg_dirty = 0;
        status();
        return;
    }
    kprintf("usage: lock                         status, users\n"
            "       lock on|off                  door access on this board (the controller)\n"
            "       lock open                    open the door now\n"
            "       lock user add <name> [code <4-10 digits>] [card <hex>] [alarm]   alarm = may also disarm the alarm\n"
            "       lock user learn <name>       the next card shown to the reader becomes this user's\n"
            "       lock user del <name>   |  lock user set <name> off|on\n"
            "       lock log [all]               who came and when\n"
            "       lock relay <gpio>|off  |  lock active high|low  |  lock type strike|magnet  |  lock open <seconds>\n"
            "       lock where local|terminal|both     which board switches the relay when a terminal asked\n"
            "       lock button <gpio>|off       exit button (to GND)   |  lock sensor <gpio>|off  |  lock sensor_type nc|no  |  lock held <s>\n"
            "       lock beep on|off  |  lock mqtt on|off\n"
            "readers: 'alarm keypad ...', 'alarm rfid ...', 'alarm knob ...'; a keypad board at the door: 'alarm remote <this board>'\n"
            "at the keypad: code + # opens; the web page: /lock\n");
}

/* 0.154 (pins page) */
const char *lock_pin_use(int p)
{
    if (!on || p < 0) return 0;
    return p == relay ? (magnet ? "door lock relay (magnet)" : "door lock relay") : p == button ? "exit button" : p == sensor ? "door contact" : 0;
}
