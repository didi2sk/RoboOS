/*
 * hue.c - Philips Hue bridge emulation, so that Alexa (Echo) finds the board's outputs as lights (v0.162).
 *
 * Alexa discovers a "Hue bridge" with SSDP (UDP multicast 239.255.255.250:1900), reads /description.xml and then talks the
 * Hue API v1 on port 80 (the same web server as the board's own page; ip.c hands the Hue paths to hue_http()):
 *   POST /api                                 -> a user name (no link button needed)
 *   GET  /api/<user>[/lights[/N]|/groups|/config...]
 *   PUT  /api/<user>/lights/N/state           {"on":true,"bri":127}
 *   PUT  /api/<user>/groups/0/action          all lights
 * A light = one GPIO output: on/off (relay, MOSFET, optionally inverted) or dimmable (hardware PWM, GPIO12/13/18/19 -
 * the shield's OUT3 = GPIO12). /HUE.TXT:
 *   state on|off / bridge <name> / restore on|off / light <gpio> <dim|onoff> <inv|-> <on|off> <bri 1-254> <name>
 * The Hue paths need NO login (Alexa cannot send one): that is why it is off until 'hue on'.
 * hue_http() and hue_poll1() run on core 1 (lwIP / web), the shell and file work on core 0.
 */
#include "kernel.h"
#include "sd.h"
#include "lwip/udp.h"
#include "lwip/igmp.h"
#include "lwip/netif.h"
#include "lwip/ip_addr.h"

#define HMAX 8

struct hl { int gpio; char name[24]; u8 dim, inv, on, bri; };      /* gpio < 0 = free slot */
static struct hl L[HMAX];
static volatile int en;
static int restore = 1, dirty, loaded;
static int btn_pin = -1, btn_id;                     /* 0.163: a push button on a GPIO (to GND): short press = toggle, long = dim */
/* what Alexa did last (shown by `hue`, for photos when she does not find the board) */
static struct { char ms_ip[16], rq_ip[16], rq_path[56], rq_m[5]; u64 ms_at, rq_at; int ms_n, rq_n; } dg;
static u64 save_at;
static char bridge[24];
static volatile u8 lk;
static void LK(void) { while (__atomic_test_and_set(&lk, __ATOMIC_ACQUIRE)) ; }
static void UK(void) { __atomic_clear(&lk, __ATOMIC_RELEASE); }

/* ---------------- small writer ---------------- */

struct W { char *b; int n, max; };
static void wc(struct W *w, char c) { if (w->n < w->max - 1) w->b[w->n++] = c; w->b[w->n] = 0; }
static void ws(struct W *w, const char *s) { while (*s) wc(w, *s++); }
static void wi(struct W *w, long v)
{
    char t[24]; int k = 0;
    if (v < 0) { wc(w, '-'); v = -v; }
    do { t[k++] = (char)('0' + v % 10); v /= 10; } while (v);
    while (k) wc(w, t[--k]);
}
static void wq(struct W *w, const char *s)
{
    wc(w, '"');
    for (; *s; s++) { if (*s == '"' || *s == '\\') wc(w, '\\'); if ((u8)*s >= 32) wc(w, *s); }
    wc(w, '"');
}
static void wh(struct W *w, u8 v) { wc(w, "0123456789abcdef"[v >> 4]); wc(w, "0123456789abcdef"[v & 15]); }
static void whu(struct W *w, u8 v) { wc(w, "0123456789ABCDEF"[v >> 4]); wc(w, "0123456789ABCDEF"[v & 15]); }

static void cat(char *d, const char *s, int max)
{
    int k = 0;
    while (d[k]) k++;
    while (*s && k < max - 1) d[k++] = *s++;
    d[k] = 0;
}

static void clean_name(char *d, const char *s)
{
    int k = 0;
    while (*s == ' ') s++;
    for (; *s && k < 23; s++) d[k++] = ((u8)*s < 32 || *s == '"' || *s == '\\' || (u8)*s > 126) ? '_' : *s;
    while (k && d[k - 1] == ' ') k--;
    d[k] = 0;
}

static const char *bridge_name(void) { return bridge[0] ? bridge : "RoboOS"; }

/* ---------------- the outputs ---------------- */

/* on / level of one light to the pin (any core; PWM goes through pwm_request, core 0 does the register work) */
static const char *apply(const struct hl *l)
{
    if (l->gpio < 0) return 0;
    if (l->dim) {
        int pct = l->on ? (l->bri * 100 + 126) / 254 : 0;
        if (l->on && pct < 1) pct = 1;
        return pwm_request(l->gpio, pct, 0);
    }
    gpio_func(l->gpio, 1);
    gpio_set(l->gpio, l->on ^ l->inv);
    return 0;
}

static void touch(void) { dirty = 1; save_at = timer_us() + 2000000; }

/* ---------------- /HUE.TXT ---------------- */

static int num(const char **p)
{
    int v = 0;
    while (**p == ' ') (*p)++;
    while (**p >= '0' && **p <= '9') v = v * 10 + (*(*p)++ - '0');
    return v;
}

void hue_boot(void)
{
    struct fat_file f;
    static char b[1536];
    for (int i = 0; i < HMAX; i++) L[i].gpio = -1;
    loaded = 1;
    if (!fat_mounted() || fat_open("/HUE.TXT", &f) || f.is_dir) return;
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
        else if (!strncmp(p, "bridge ", 7)) clean_name(bridge, p + 7);
        else if (!strncmp(p, "button ", 7)) { const char *q = p + 7; int g = num(&q); int id = num(&q); if (g >= 2 && g <= 27) { btn_pin = g; btn_id = id > HMAX ? 0 : id; } }
        else if (!strncmp(p, "light ", 6)) {
            const char *q = p + 6;
            int g = num(&q), dim, inv, on, bri;
            while (*q == ' ') q++;
            dim = !strncmp(q, "dim", 3);
            while (*q && *q != ' ') q++;
            while (*q == ' ') q++;
            inv = !strncmp(q, "inv", 3);
            while (*q && *q != ' ') q++;
            while (*q == ' ') q++;
            on = !strncmp(q, "on", 2);
            while (*q && *q != ' ') q++;
            bri = num(&q);
            while (*q == ' ') q++;
            for (int i = 0; i < HMAX; i++) if (L[i].gpio < 0 && g >= 2 && g <= 27) {
                L[i].gpio = g; L[i].dim = (u8)dim; L[i].inv = (u8)inv;
                L[i].on = (u8)(restore && on); L[i].bri = (u8)(bri < 1 ? 254 : bri > 254 ? 254 : bri);
                clean_name(L[i].name, q);
                if (!L[i].name[0]) { L[i].name[0] = 'L'; L[i].name[1] = (char)('1' + i); L[i].name[2] = 0; }
                break;
            }
        }
        p = nx;
    }
    if (en) for (int i = 0; i < HMAX; i++) apply(&L[i]);        /* the lights come back as they were (or off) */
    if (btn_pin >= 0) { gpio_func(btn_pin, 0); gpio_pull(btn_pin, 2); }
}

static void save(void)
{
    static char b[1536];
    struct W w = { b, 0, sizeof(b) };
    LK();
    ws(&w, en ? "state on\r\n" : "state off\r\n");
    ws(&w, restore ? "restore on\r\n" : "restore off\r\n");
    if (bridge[0]) { ws(&w, "bridge "); ws(&w, bridge); ws(&w, "\r\n"); }
    if (btn_pin >= 0) { ws(&w, "button "); wi(&w, btn_pin); wc(&w, ' '); wi(&w, btn_id); ws(&w, "\r\n"); }
    for (int i = 0; i < HMAX; i++) if (L[i].gpio >= 0) {
        ws(&w, "light "); wi(&w, L[i].gpio);
        ws(&w, L[i].dim ? " dim " : " onoff "); ws(&w, L[i].inv ? "inv " : "- ");
        ws(&w, L[i].on ? "on " : "off "); wi(&w, L[i].bri); wc(&w, ' '); ws(&w, L[i].name); ws(&w, "\r\n");
    }
    UK();
    if (fat_mounted()) fat_write_file("/HUE.TXT", b, (u32)w.n);
}

static const char *light_cmd(const char *cmd, int id, int gpio, const char *name, int dim, int inv, int en_v, int rest_v, int on_v, int bri_v, int force)
{ return hue_cmd(cmd, id, gpio, name, dim, inv, en_v, rest_v, on_v, bri_v, force); }

/* the push button: 10 ms scan, 3 equal samples; short press = toggle (id 0 = all lights), held > 0.6 s on a dimmable light = ramp up / down */
static void button_poll(void)
{
    static u64 next, down_at, ramp_at;
    static int cnt, pressed, ramped, dir = 1;
    if (btn_pin < 0) return;
    u64 t = timer_us();
    if (t < next) return;
    next = t + 10000;
    int lvl = gpio_get(btn_pin) == 0;
    if (lvl != pressed) {
        if (++cnt < 3) return;
        cnt = 0; pressed = lvl;
        if (pressed) { down_at = t; ramped = 0; ramp_at = 0; return; }
        if (ramped) { dir = -dir; return; }                        /* the next hold goes the other way */
        if (!en) return;
        if (btn_id > 0) {
            if (L[btn_id - 1].gpio >= 0) light_cmd("light", btn_id, 0, 0, 0, 0, -1, -1, L[btn_id - 1].on ? 0 : 1, -1, 0);
        } else {
            int any = 0;
            for (int i = 0; i < HMAX; i++) if (L[i].gpio >= 0 && L[i].on) any = 1;
            for (int i = 0; i < HMAX; i++) if (L[i].gpio >= 0) light_cmd("light", i + 1, 0, 0, 0, 0, -1, -1, any ? 0 : 1, -1, 0);
        }
        return;
    }
    cnt = 0;
    if (pressed && en && btn_id > 0 && L[btn_id - 1].gpio >= 0 && L[btn_id - 1].dim && t - down_at > 600000 && t >= ramp_at) {
        ramp_at = t + 60000;
        int b = L[btn_id - 1].on ? L[btn_id - 1].bri : 1;
        b += dir * 8;
        if (b >= 254) { b = 254; dir = -1; } else if (b <= 1) { b = 1; dir = 1; }
        light_cmd("light", btn_id, 0, 0, 0, 0, -1, -1, 1, b, 0);
        ramped = 1;
    }
}

/* core 0, con_trygetc */
void hue_poll(void)
{
    button_poll();
    if (dirty && timer_us() >= save_at && !io_held()) { dirty = 0; save(); }
}

int hue_enabled(void) { return en; }

const char *hue_pin_use(int g)
{
    static char b[40];
    if (g == btn_pin) return "Hue button";
    for (int i = 0; i < HMAX; i++) if (L[i].gpio == g) {
        struct W w = { b, 0, sizeof(b) };
        ws(&w, "Hue light: "); ws(&w, L[i].name);
        return b;
    }
    return 0;
}

/* ---------------- changes from the shell / the web page ---------------- */

static int find_gpio(int g) { for (int i = 0; i < HMAX; i++) if (L[i].gpio == g) return i; return -1; }

/* sentinel -1 = leave as it is. Returns 0 or a text. */
const char *hue_cmd(const char *cmd, int id, int gpio, const char *name, int dim, int inv, int en_v, int rest_v, int on_v, int bri_v, int force)
{
    static char msg[96];
    if (!loaded) return "not ready";
    if (!strcmp(cmd, "set")) {
        if (name && name[0]) { LK(); clean_name(bridge, name); UK(); }
        if (rest_v >= 0) restore = rest_v;
        if (en_v >= 0) {
            en = en_v;
            if (en) { LK(); struct hl c[HMAX]; for (int i = 0; i < HMAX; i++) c[i] = L[i]; UK(); for (int i = 0; i < HMAX; i++) apply(&c[i]); }
        }
        touch();
        return 0;
    }
    if (!strcmp(cmd, "button")) {                          /* gpio 0 = off; id 0 = all lights */
        if (gpio == 0) { btn_pin = -1; touch(); return 0; }
        if (gpio < 2 || gpio > 27) return "GPIO 2-27";
        if (find_gpio(gpio) >= 0) return "this GPIO is already a light";
        if (id < 0 || id > HMAX || (id > 0 && L[id - 1].gpio < 0)) return "no such light";
        if (!force && gpio != btn_pin && pins_use(gpio, msg, sizeof(msg))) return msg;
        btn_pin = gpio; btn_id = id;
        gpio_func(gpio, 0); gpio_pull(gpio, 2);
        touch();
        return 0;
    }
    if (!strcmp(cmd, "add")) {
        if (gpio < 2 || gpio > 27) return "GPIO 2-27";
        if (find_gpio(gpio) >= 0) return "this GPIO is already a light";
        if (dim && !pwm_capable(gpio)) return "dimming needs hardware PWM: GPIO12, 13, 18 or 19";
        if (!force && pins_use(gpio, msg, sizeof(msg))) return msg;       /* "in use: ..." text from pins.c */
        int s = -1;
        LK();
        for (int i = 0; i < HMAX; i++) if (L[i].gpio < 0) { s = i; break; }
        if (s >= 0) {
            L[s].gpio = gpio; L[s].dim = (u8)(dim > 0); L[s].inv = (u8)(inv > 0); L[s].on = 0; L[s].bri = 254;
            clean_name(L[s].name, name ? name : "");
            if (!L[s].name[0]) { L[s].name[0] = 'L'; L[s].name[1] = (char)('1' + s); L[s].name[2] = 0; }
        }
        UK();
        if (s < 0) return "8 lights at most";
        const char *e = apply(&L[s]);
        touch();
        return e;
    }
    if (!strcmp(cmd, "del")) {
        int s = id >= 1 && id <= HMAX ? id - 1 : -1;
        if (s < 0 || L[s].gpio < 0) return "no such light";
        struct hl o = L[s];
        LK(); L[s].gpio = -1; UK();
        if (o.dim) pwm_request(o.gpio, -3, 0); else { gpio_set(o.gpio, 0); }
        touch();
        return 0;
    }
    if (!strcmp(cmd, "light")) {                           /* test / switch from the page: on_v, bri_v */
        int s = id >= 1 && id <= HMAX ? id - 1 : -1;
        if (s < 0 || L[s].gpio < 0) return "no such light";
        LK();
        if (on_v >= 0) L[s].on = (u8)on_v;
        if (bri_v >= 1) L[s].bri = (u8)(bri_v > 254 ? 254 : bri_v);
        struct hl c = L[s];
        UK();
        touch();
        return apply(&c);
    }
    return "unknown command";
}

/* GET /api/hue (page, admin): settings + lights */
int hue_cfg_json(char *o, int max)
{
    struct W w = { o, 0, max };
    LK();
    ws(&w, "{\"enabled\":"); ws(&w, en ? "true" : "false");
    ws(&w, ",\"restore\":"); ws(&w, restore ? "true" : "false");
    ws(&w, ",\"bridge\":"); wq(&w, bridge_name());
    ws(&w, ",\"address\":"); wq(&w, ip_address_str());
    ws(&w, ",\"lights\":[");
    int first = 1;
    for (int i = 0; i < HMAX; i++) if (L[i].gpio >= 0) {
        if (!first) wc(&w, ','); first = 0;
        ws(&w, "{\"id\":"); wi(&w, i + 1); ws(&w, ",\"gpio\":"); wi(&w, L[i].gpio);
        ws(&w, ",\"name\":"); wq(&w, L[i].name);
        ws(&w, ",\"dim\":"); ws(&w, L[i].dim ? "true" : "false");
        ws(&w, ",\"inv\":"); ws(&w, L[i].inv ? "true" : "false");
        ws(&w, ",\"on\":"); ws(&w, L[i].on ? "true" : "false");
        ws(&w, ",\"bri\":"); wi(&w, L[i].bri);
        ws(&w, ",\"pwm\":"); ws(&w, pwm_capable(L[i].gpio) ? "true" : "false");
        wc(&w, '}');
    }
    UK();
    ws(&w, "]}\n");
    return w.n;
}

/* ---------------- Hue API v1 ---------------- */

static void mac_hex(struct W *w, int upper_fffe)
{
    const u8 *m = link_mac();
    if (upper_fffe) { whu(w, m[0]); whu(w, m[1]); whu(w, m[2]); ws(w, "FFFE"); whu(w, m[3]); whu(w, m[4]); whu(w, m[5]); }
    else for (int i = 0; i < 6; i++) wh(w, m[i]);
}
static void uuid(struct W *w) { ws(w, "2f402f80-da50-11e1-9b23-"); mac_hex(w, 0); }

static void light_json(struct W *w, int i)
{
    const struct hl *l = &L[i];
    const u8 *m = link_mac();
    ws(w, "{\"state\":{\"on\":"); ws(w, l->on ? "true" : "false");
    if (l->dim) { ws(w, ",\"bri\":"); wi(w, l->bri); }
    ws(w, ",\"alert\":\"none\",\"reachable\":true},\"type\":");
    ws(w, l->dim ? "\"Dimmable light\"" : "\"On/Off plug-in unit\"");
    ws(w, ",\"name\":"); wq(w, l->name);
    ws(w, l->dim ? ",\"modelid\":\"LWB010\",\"manufacturername\":\"Philips\",\"productname\":\"Hue white lamp\""
                 : ",\"modelid\":\"LOM001\",\"manufacturername\":\"Philips\",\"productname\":\"Hue smart plug\"");
    ws(w, ",\"uniqueid\":\"00:17:88:01:"); wh(w, m[3]); wc(w, ':'); wh(w, m[4]); wc(w, ':'); wh(w, m[5]); wc(w, ':'); wh(w, (u8)(i + 1));
    ws(w, "-0b\",\"swversion\":\"1.46.13_r26312\"}");
}

static void lights_json(struct W *w)
{
    wc(w, '{');
    int first = 1;
    for (int i = 0; i < HMAX; i++) if (L[i].gpio >= 0) {
        if (!first) wc(w, ','); first = 0;
        wc(w, '"'); wi(w, i + 1); ws(w, "\":"); light_json(w, i);
    }
    wc(w, '}');
}

static void config_json(struct W *w)
{
    ws(w, "{\"name\":"); wq(w, bridge_name());
    ws(w, ",\"zigbeechannel\":15,\"bridgeid\":\""); mac_hex(w, 1);
    ws(w, "\",\"dhcp\":true,\"ipaddress\":"); wq(w, ip_address_str());
    ws(w, ",\"netmask\":\"255.255.255.0\",\"gateway\":\"0.0.0.0\",\"proxyaddress\":\"none\",\"proxyport\":0,\"UTC\":\"2020-01-01T00:00:00\","
          "\"localtime\":\"2020-01-01T00:00:00\",\"timezone\":\"Europe/Bratislava\",\"modelid\":\"BSB002\",\"datastoreversion\":\"70\","
          "\"swversion\":\"1935144040\",\"apiversion\":\"1.35.0\",\"mac\":\"");
    const u8 *m = link_mac();
    for (int i = 0; i < 6; i++) { wh(w, m[i]); if (i < 5) wc(w, ':'); }
    ws(w, "\",\"linkbutton\":true,\"portalservices\":false,\"factorynew\":false,\"replacesbridgeid\":null,"
          "\"starterkitid\":\"\",\"whitelist\":{\"robohue\":{\"name\":\"RoboOS\"}}}");
}

static void group0_json(struct W *w)
{
    int any = 0, br = 254;
    ws(w, "{\"name\":\"All lights\",\"lights\":[");
    int first = 1;
    for (int i = 0; i < HMAX; i++) if (L[i].gpio >= 0) {
        if (!first) wc(w, ','); first = 0;
        wc(w, '"'); wi(w, i + 1); wc(w, '"');
        if (L[i].on) { any = 1; br = L[i].bri; }
    }
    ws(w, "],\"type\":\"LightGroup\",\"state\":{\"all_on\":"); ws(w, any ? "true" : "false");
    ws(w, ",\"any_on\":"); ws(w, any ? "true" : "false");
    ws(w, "},\"action\":{\"on\":"); ws(w, any ? "true" : "false"); ws(w, ",\"bri\":"); wi(w, br); ws(w, "}}");
}

/* "on": true|false, "bri": n, "bri_inc": n in a PUT body; returns how many keys were understood */
static int parse_state(const char *b, int *on, int *bri, int *inc)
{
    int k = 0;
    *on = *bri = *inc = -9999;
    const char *p = strstr(b, "\"on\"");
    if (p) { p = strchr(p + 4, ':'); if (p) { p++; while (*p == ' ') p++; if (*p == 't') *on = 1; else if (*p == 'f') *on = 0; if (*on >= 0) k++; } }
    p = strstr(b, "\"bri\"");
    if (p) { p = strchr(p + 5, ':'); if (p) { p++; while (*p == ' ') p++; if (*p >= '0' && *p <= '9') { int v = 0; while (*p >= '0' && *p <= '9') v = v * 10 + (*p++ - '0'); *bri = v > 254 ? 254 : v; k++; } } }
    p = strstr(b, "\"bri_inc\"");
    if (p) { p = strchr(p + 9, ':'); if (p) { p++; while (*p == ' ') p++; int neg = *p == '-'; if (neg) p++;
        if (*p >= '0' && *p <= '9') { int v = 0; while (*p >= '0' && *p <= '9') v = v * 10 + (*p++ - '0'); *inc = neg ? -v : v; k++; } } }
    return k;
}

static void set_light(int i, int on, int bri, int inc)
{
    struct hl c;
    LK();
    if (bri != -9999) { L[i].bri = (u8)(bri < 1 ? 1 : bri); if (on == -9999 && bri > 0 && L[i].dim) L[i].on = 1; }
    if (inc != -9999) { int v = (int)L[i].bri + inc; L[i].bri = (u8)(v < 1 ? 1 : v > 254 ? 254 : v); }
    if (on != -9999) L[i].on = (u8)on;
    if (bri == 0 && on == -9999) L[i].on = 0;
    c = L[i];
    UK();
    apply(&c);
    touch();
}

static void success(struct W *w, int *first, const char *what, int i, const char *key, int val, int is_bool)
{
    if (!*first) wc(w, ','); *first = 0;
    ws(w, "{\"success\":{\"/"); ws(w, what); wc(w, '/');
    if (what[0] == 'g') ws(w, "0/");
    if (i >= 0) { wi(w, i + 1); wc(w, '/'); }
    ws(w, key); ws(w, "\":");
    if (is_bool) ws(w, val ? "true" : "false"); else wi(w, val);
    ws(w, "}}");
}

static void answer_state(struct W *w, const char *what, int i, int on, int bri, int inc)
{
    int first = 1;
    wc(w, '[');
    if (on != -9999) success(w, &first, what, i, what[0] == 'l' ? "state/on" : "action/on", on, 1);
    if (bri != -9999) success(w, &first, what, i, what[0] == 'l' ? "state/bri" : "action/bri", bri, 0);
    if (inc != -9999) success(w, &first, what, i, what[0] == 'l' ? "state/bri_inc" : "action/bri_inc", inc, 0);
    wc(w, ']');
}

/* is it a Hue request? (ip.c asks before it looks at logins: the Hue paths are open on purpose) */
int hue_match(const char *method, const char *path)
{
    if (!en) return 0;
    if (!strcmp(path, "/description.xml")) return 1;
    if (strncmp(path, "/api", 4)) return 0;
    const char *p = path + 4;
    if (!*p || !strcmp(p, "/")) return !strcmp(method, "POST");          /* POST /api = create a user */
    if (*p != '/') return 0;
    p++;
    if (!strcmp(p, "config")) return 1;                                   /* GET /api/config (before a user exists) */
    const char *s = strchr(p, '/');
    if (!s) return !strncmp(p, "robohue", 7);                             /* GET /api/<user> */
    static const char *const seg[] = { "lights", "groups", "config", "scenes", "schedules", "rules", "sensors", "resourcelinks", "capabilities", 0 };
    s++;
    for (int i = 0; seg[i]; i++) {
        int l = (int)strlen(seg[i]);
        if (!strncmp(s, seg[i], (size_t)l) && (s[l] == 0 || s[l] == '/')) return 1;
    }
    return 0;
}

/* the answer body goes to out; *xml = 1 for /description.xml. Returns its length. */
int hue_http(const char *method, const char *path, const char *body, const char *from, char *out, int max, int *xml)
{
    LK();
    for (int k = 0; k < 4; k++) dg.rq_m[k] = method[k]; dg.rq_m[4] = 0;
    { int k = 0; for (; path[k] && k < (int)sizeof(dg.rq_path) - 1; k++) dg.rq_path[k] = path[k]; dg.rq_path[k] = 0; }
    { int k = 0; for (; from[k] && k < (int)sizeof(dg.rq_ip) - 1; k++) dg.rq_ip[k] = from[k]; dg.rq_ip[k] = 0; }
    dg.rq_at = timer_us() / 1000000; dg.rq_n++;
    UK();
    struct W w = { out, 0, max };
    int put = !strcmp(method, "PUT") || !strcmp(method, "POST");
    *xml = 0;
    out[0] = 0;
    if (!strcmp(path, "/description.xml")) {
        *xml = 1;
        const char *ip = ip_address_str();
        ws(&w, "<?xml version=\"1.0\" encoding=\"UTF-8\" ?>\n<root xmlns=\"urn:schemas-upnp-org:device-1-0\"><specVersion><major>1</major><minor>0</minor></specVersion>"
               "<URLBase>http://"); ws(&w, ip);
        ws(&w, ":80/</URLBase><device><deviceType>urn:schemas-upnp-org:device:Basic:1</deviceType><friendlyName>");
        ws(&w, bridge_name()); ws(&w, " ("); ws(&w, ip);
        ws(&w, ")</friendlyName><manufacturer>Royal Philips Electronics</manufacturer><manufacturerURL>http://www.philips.com</manufacturerURL>"
               "<modelDescription>Philips hue Personal Wireless Lighting</modelDescription><modelName>Philips hue bridge 2012</modelName>"
               "<modelNumber>929000226503</modelNumber><modelURL>http://www.meethue.com</modelURL><serialNumber>"); mac_hex(&w, 0);
        ws(&w, "</serialNumber><UDN>uuid:"); uuid(&w);
        ws(&w, "</UDN><presentationURL>index.html</presentationURL></device></root>\n");
        return w.n;
    }
    const char *p = path + 4;                                             /* "/api..." */
    if (!*p || !strcmp(p, "/")) {                                         /* POST /api: a user name */
        ws(&w, "[{\"success\":{\"username\":\"robohue"); mac_hex(&w, 0); ws(&w, "\"}}]");
        return w.n;
    }
    p++;
    if (!strcmp(p, "config")) { config_json(&w); return w.n; }
    const char *rest = strchr(p, '/');
    if (!rest) {                                                          /* GET /api/<user>: everything */
        ws(&w, "{\"lights\":"); LK(); lights_json(&w); UK();
        ws(&w, ",\"groups\":{\"0\":"); LK(); group0_json(&w); UK();
        ws(&w, "},\"config\":"); config_json(&w);
        ws(&w, ",\"schedules\":{},\"scenes\":{},\"rules\":{},\"sensors\":{},\"resourcelinks\":{}}");
        return w.n;
    }
    rest++;
    if (!strcmp(rest, "lights") || !strcmp(rest, "lights/")) {
        if (put && !strcmp(method, "POST")) { ws(&w, "[{\"success\":{\"/lights\":\"Searching for new devices\"}}]"); return w.n; }
        LK(); lights_json(&w); UK();
        return w.n;
    }
    if (!strcmp(rest, "lights/new")) { ws(&w, "{\"lastscan\":\"none\"}"); return w.n; }
    if (!strncmp(rest, "lights/", 7)) {
        const char *q = rest + 7;
        int id = 0;
        while (*q >= '0' && *q <= '9') id = id * 10 + (*q++ - '0');
        int i = id - 1;
        if (i < 0 || i >= HMAX || L[i].gpio < 0) { ws(&w, "[{\"error\":{\"type\":3,\"address\":\"/lights/"); wi(&w, id); ws(&w, "\",\"description\":\"resource, /lights/"); wi(&w, id); ws(&w, ", not available\"}}]"); return w.n; }
        if (!*q) {
            if (!strcmp(method, "PUT")) { ws(&w, "[{\"success\":{\"/lights/"); wi(&w, id); ws(&w, "/name\":\"ok\"}}]"); return w.n; }
            LK(); light_json(&w, i); UK();
            return w.n;
        }
        if (!strcmp(q, "/state") && put) {
            int on, bri, inc;
            parse_state(body, &on, &bri, &inc);
            set_light(i, on, bri, inc);
            answer_state(&w, "lights", i, on, bri, inc);
            return w.n;
        }
        LK(); light_json(&w, i); UK();
        return w.n;
    }
    if (!strncmp(rest, "groups", 6)) {
        const char *q = rest + 6;
        if (!*q || !strcmp(q, "/")) { ws(&w, "{\"0\":"); LK(); group0_json(&w); UK(); ws(&w, "}"); return w.n; }
        if (!strncmp(q, "/0", 2)) {
            if (!strcmp(q, "/0/action") && put) {
                int on, bri, inc;
                parse_state(body, &on, &bri, &inc);
                for (int i = 0; i < HMAX; i++) if (L[i].gpio >= 0) set_light(i, on, bri, inc);
                answer_state(&w, "groups", -1, on, bri, inc);
                return w.n;
            }
            LK(); group0_json(&w); UK();
            return w.n;
        }
        ws(&w, "{}");
        return w.n;
    }
    ws(&w, "{}");                                                         /* scenes, schedules, rules, sensors, ... */
    return w.n;
}

/* ---------------- SSDP (UDP 239.255.255.250:1900), core 1 ---------------- */

static struct udp_pcb *ssdp;
static int joined;
static u64 notify_at;
static int ss_sent, ss_heard;

static void ssdp_reply(const ip_addr_t *to, u16_t port, const char *st, int kind)
{
    static char b[512];
    struct W w = { b, 0, sizeof(b) };
    ws(&w, "HTTP/1.1 200 OK\r\nHOST: 239.255.255.250:1900\r\nEXT:\r\nCACHE-CONTROL: max-age=100\r\nLOCATION: http://");
    ws(&w, ip_address_str());
    ws(&w, ":80/description.xml\r\nSERVER: Linux/3.14.0 UPnP/1.0 IpBridge/1.35.0\r\nhue-bridgeid: "); mac_hex(&w, 1);
    ws(&w, "\r\nST: "); ws(&w, st);
    ws(&w, "\r\nUSN: uuid:"); uuid(&w);
    if (kind) { ws(&w, "::"); ws(&w, st); }
    ws(&w, "\r\n\r\n");
    struct pbuf *p = pbuf_alloc(PBUF_TRANSPORT, (u16_t)w.n, PBUF_RAM);
    if (!p) return;
    pbuf_take(p, b, (u16_t)w.n);
    udp_sendto(ssdp, p, to, port);
    ss_sent++;
    pbuf_free(p);
}

static int has(const char *h, const char *n) { return strstr(h, n) != 0; }

static void ssdp_recv(void *arg, struct udp_pcb *pcb, struct pbuf *p, const ip_addr_t *addr, u16_t port)
{
    char b[400];
    (void)arg; (void)pcb;
    int n = p->tot_len > (u16_t)(sizeof(b) - 1) ? (int)sizeof(b) - 1 : p->tot_len;
    pbuf_copy_partial(p, b, (u16_t)n, 0);
    b[n] = 0;
    pbuf_free(p);
    ss_heard++;
    if (!en || strncmp(b, "M-SEARCH", 8)) return;
    LK(); ip4addr_ntoa_r(ip_2_ip4(addr), dg.ms_ip, sizeof(dg.ms_ip)); dg.ms_at = timer_us() / 1000000; dg.ms_n++; UK();
    if (has(b, "ssdp:all")) {
        ssdp_reply(addr, port, "upnp:rootdevice", 1);
        ssdp_reply(addr, port, "urn:schemas-upnp-org:device:basic:1", 1);
        ssdp_reply(addr, port, "uuid:2f402f80-da50-11e1-9b23", 0);
    } else if (has(b, "upnp:rootdevice")) ssdp_reply(addr, port, "upnp:rootdevice", 1);
    else if (has(b, "device:basic:1") || has(b, "device:Basic:1")) ssdp_reply(addr, port, "urn:schemas-upnp-org:device:basic:1", 1);
}

/* the Ethernet / WiFi drivers let every multicast frame through, so the filter has nothing to do */
err_t hue_igmp_filter(struct netif *n, const ip4_addr_t *g, enum netif_mac_filter_action a) { (void)n; (void)g; (void)a; return ERR_OK; }

static void ssdp_notify(void)
{
    static const char *const st[3] = { "upnp:rootdevice", "urn:schemas-upnp-org:device:basic:1", "uuid:2f402f80-da50-11e1-9b23" };
    static char b[512];
    ip_addr_t grp;
    IP_ADDR4(&grp, 239, 255, 255, 250);
    for (int k = 0; k < 3; k++) {
        struct W w = { b, 0, sizeof(b) };
        ws(&w, "NOTIFY * HTTP/1.1\r\nHOST: 239.255.255.250:1900\r\nCACHE-CONTROL: max-age=100\r\nLOCATION: http://"); ws(&w, ip_address_str());
        ws(&w, ":80/description.xml\r\nSERVER: Linux/3.14.0 UPnP/1.0 IpBridge/1.35.0\r\nNTS: ssdp:alive\r\nhue-bridgeid: "); mac_hex(&w, 1);
        ws(&w, "\r\nNT: "); ws(&w, st[k]); ws(&w, "\r\nUSN: uuid:"); uuid(&w);
        if (k < 2) { ws(&w, "::"); ws(&w, st[k]); }
        ws(&w, "\r\n\r\n");
        struct pbuf *p = pbuf_alloc(PBUF_TRANSPORT, (u16_t)w.n, PBUF_RAM);
        if (!p) return;
        pbuf_take(p, b, (u16_t)w.n);
        udp_sendto(ssdp, p, &grp, 1900);
        pbuf_free(p);
    }
}

/* from ip_poll (core 1, io lock held): up = the interface has an address and a link */
void hue_poll1(int up)
{
    struct netif *nif = netif_default;
    if (!nif) return;
    if (!(en && up)) {
        if (ssdp) { udp_remove(ssdp); ssdp = 0; }
        if (joined) { ip4_addr_t g; IP4_ADDR(&g, 239, 255, 255, 250); igmp_leavegroup_netif(nif, &g); joined = 0; }
        return;
    }
    if (!ssdp) {
        ssdp = udp_new();
        if (!ssdp) return;
        if (udp_bind(ssdp, IP_ADDR_ANY, 1900) != ERR_OK) { udp_remove(ssdp); ssdp = 0; return; }
        udp_recv(ssdp, ssdp_recv, 0);
        notify_at = 0;
    }
    if (!joined) {
        ip4_addr_t g;
        IP4_ADDR(&g, 239, 255, 255, 250);
        if (igmp_joingroup_netif(nif, &g) == ERR_OK) joined = 1;
    }
    if (timer_us() >= notify_at) {                                        /* now and then: "I am here" */
        ssdp_notify();
        notify_at = timer_us() + (notify_at ? 90000000ull : 3000000ull);
    }
}

/* ---------------- shell ---------------- */

void hue_shell(int argc, char **argv)
{
    if (argc >= 2 && !strcmp(argv[1], "on")) { const char *e = hue_cmd("set", 0, 0, 0, 0, 0, 1, -1, -1, -1, 0); if (e) { kprintf("%s\n", e); return; }
        kprintf("Hue emulation ON - in the Alexa app: Devices > + > Add device > Light > Philips Hue > Other, or say 'Alexa, discover devices'\n"
                     "NOTE: the Hue paths on port 80 have no login (Alexa cannot send one) - anyone on your network can switch these lights.\n"); return; }
    if (argc >= 2 && !strcmp(argv[1], "off")) { hue_cmd("set", 0, 0, 0, 0, 0, 0, -1, -1, -1, 0); kprintf("Hue emulation off\n"); return; }
    if (argc >= 3 && !strcmp(argv[1], "name")) { char t[24] = ""; for (int i = 2; i < argc; i++) { if (i > 2) cat(t, " ", sizeof(t)); cat(t, argv[i], sizeof(t)); }
        hue_cmd("set", 0, 0, t, 0, 0, -1, -1, -1, -1, 0); kprintf("bridge name: %s\n", bridge_name()); return; }
    if (argc >= 3 && !strcmp(argv[1], "restore")) { hue_cmd("set", 0, 0, 0, 0, 0, -1, !strcmp(argv[2], "on"), -1, -1, 0); kprintf("restore: %s\n", restore ? "on" : "off"); return; }
    if (argc >= 4 && !strcmp(argv[1], "add")) {
        int g = 0, dim = 0, inv = 0, force = 0;
        for (const char *q = argv[2]; *q >= '0' && *q <= '9'; q++) g = g * 10 + (*q - '0');
        char t[24] = "";
        for (int i = 3; i < argc; i++) {
            if (!strcmp(argv[i], "dim")) dim = 1;
            else if (!strcmp(argv[i], "inv")) inv = 1;
            else if (!strcmp(argv[i], "force")) force = 1;
            else { if (t[0]) cat(t, " ", sizeof(t)); cat(t, argv[i], sizeof(t)); }
        }
        const char *e = hue_cmd("add", 0, g, t, dim, inv, -1, -1, -1, -1, force);
        kprintf(e ? "%s\n" : "added\n", e);
        return;
    }
    if (argc >= 3 && !strcmp(argv[1], "button")) {                          /* hue button <gpio> [<light n>|all] | off */
        int g = 0, id = 0, force = 0;
        if (strcmp(argv[2], "off")) for (const char *q = argv[2]; *q >= '0' && *q <= '9'; q++) g = g * 10 + (*q - '0');
        if (argc >= 4 && strcmp(argv[3], "all") && strcmp(argv[3], "force")) for (const char *q = argv[3]; *q >= '0' && *q <= '9'; q++) id = id * 10 + (*q - '0');
        for (int i = 3; i < argc; i++) if (!strcmp(argv[i], "force")) force = 1;
        const char *e = hue_cmd("button", id, g, 0, 0, 0, -1, -1, -1, -1, force);
        if (e) kprintf("%s\n", e);
        else if (g) kprintf("button on GPIO%d (to GND): short press toggles %s, hold dims a dimmable light\n", g, id ? "that light" : "all lights");
        else kprintf("button off\n");
        return;
    }
    if (argc >= 3 && !strcmp(argv[1], "del")) { int id = 0; for (const char *q = argv[2]; *q >= '0' && *q <= '9'; q++) id = id * 10 + (*q - '0');
        const char *e = hue_cmd("del", id, 0, 0, 0, 0, -1, -1, -1, -1, 0); kprintf(e ? "%s\n" : "deleted\n", e); return; }
    if (argc >= 2 && !strcmp(argv[1], "shield")) {                        /* the IoT shield: OUT1 24, OUT2 25 (relays or MOSFETs), OUT3 12 (PWM), OUT4 16 */
        static const struct { int g, d; const char *n; } s[] = { { 24, 0, "Output 1" }, { 25, 0, "Output 2" }, { 12, 1, "Dimmer" }, { 16, 0, "Output 4" } };
        for (int i = 0; i < 4; i++) { const char *e = hue_cmd("add", 0, s[i].g, s[i].n, s[i].d, 0, -1, -1, -1, -1, argc >= 3 && !strcmp(argv[2], "force")); if (e) kprintf("GPIO%d: %s\n", s[i].g, e); }
        return;
    }
    if (argc >= 3 && (!strcmp(argv[1], "test") || !strcmp(argv[1], "set"))) {   /* hue test <id> on|off|<1-100 %> */
        int id = 0, on = -1, bri = -1;
        for (const char *q = argv[2]; *q >= '0' && *q <= '9'; q++) id = id * 10 + (*q - '0');
        if (argc >= 4) {
            if (!strcmp(argv[3], "on")) on = 1; else if (!strcmp(argv[3], "off")) on = 0;
            else { int v = 0; for (const char *q = argv[3]; *q >= '0' && *q <= '9'; q++) v = v * 10 + (*q - '0'); bri = v * 254 / 100; on = v > 0; }
        } else on = L[id >= 1 && id <= HMAX ? id - 1 : 0].on ? 0 : 1;
        const char *e = hue_cmd("light", id, 0, 0, 0, 0, -1, -1, on, bri, 0);
        if (e) kprintf("%s\n", e);
        return;
    }
    kprintf("Hue bridge emulation (Alexa): %s, bridge name \"%s\", restore state at boot: %s\n", en ? "ON" : "off", bridge_name(), restore ? "yes" : "no");
    kprintf("  http://%s/hue = settings page; SSDP %s, multicast group %s, %d sent / %d heard\n", ip_address_str(),
            ssdp ? "listening" : "not started", joined ? "joined" : "not joined", ss_sent, ss_heard);
    {
        u32 now = (u32)(timer_us() / 1000000);
        if (dg.ms_n) kprintf("  last Alexa search (M-SEARCH): %s, %u s ago, %d in all\n", dg.ms_ip, now - (u32)dg.ms_at, dg.ms_n);
        else kprintf("  no M-SEARCH heard yet (Alexa has not searched, or multicast does not reach the board)\n");
        if (dg.rq_n) kprintf("  last Hue request: %s %s from %s, %u s ago, %d in all\n", dg.rq_m, dg.rq_path, dg.rq_ip, now - (u32)dg.rq_at, dg.rq_n);
        else kprintf("  no Hue request yet (Alexa has not opened /description.xml or /api)\n");
    }
    if (btn_pin >= 0) kprintf("  button: GPIO%d to GND -> %s\n", btn_pin, btn_id ? L[btn_id - 1].name : "all lights");
    int any = 0;
    for (int i = 0; i < HMAX; i++) if (L[i].gpio >= 0) {
        kprintf("  %d  GPIO%-2d  %-8s %s%s  %s\n", i + 1, L[i].gpio, L[i].dim ? "dimmable" : "on/off", L[i].on ? "ON " : "off", L[i].dim && L[i].on ? "" : "", L[i].name);
        any = 1;
    }
    if (!any) kprintf("  no lights yet: hue add <gpio> <name> [dim] [inv]  or  hue shield\n");
    kprintf("  hue on|off | add <gpio> <name> [dim] [inv] [force] | del <n> | test <n> on|off|<percent> | name <bridge> | restore on|off | shield | button <gpio> [n|all] | button off\n");
}
