/*
 * 0.154 pins: the 40-pin header for the web page /pins and the shell command `pins`.
 *
 * For every header pin: GPIO number, the function it has now (in / out / alt), its level, the last pull set by
 * RoboOS (the SoC cannot read pulls back), WHO uses it (alarm zone, siren, keypad, door lock, doorbell, display
 * HAT, I2C, serial line, sound ...) and the owner's own label.
 *
 * /PINS.TXT, one line per GPIO:   <gpio> <in|out|-> <up|down|none | 0|1> <label ...>
 *   17 out 1 Garden light        output, high after a boot
 *   27 in up Window              input with a pull-up
 *   22 - - Spare                 only a label
 * `-` = RoboOS does not touch the pin at boot. Applied in pins_boot() BEFORE the modules set up their own pins,
 * so a module that owns a pin wins.
 *
 * Web (core 1): GET /api/pins -> pins_web_json, POST /api/pins -> pins_web_set (changes the pin at once; the card
 * is written by core 0 in pins_poll). A pin a module uses is changed only with "force".
 */
#include "kernel.h"
#include "sd.h"

#define LAB 24
struct pcfg { signed char mode, pull, val, used; char label[LAB]; };   /* mode -1 = not kept */
static struct pcfg pc[28];
static volatile u8 lk;
static volatile int dirty;
static void L(void) { while (__atomic_test_and_set(&lk, __ATOMIC_ACQUIRE)) ; }
static void U(void) { __atomic_clear(&lk, __ATOMIC_RELEASE); }

/* header pin 1..40 -> GPIO, -1 3V3, -2 5V, -3 GND */
static const signed char hdr[40] = {
    -1, -2,  2, -2,  3, -3,  4, 14, -3, 15, 17, 18, 27, -3, 22, 23, -1, 24, 10, -3,
     9, 25, 11,  8, -3,  7,  0,  1,  5, -3,  6, 12, 13, -3, 19, 16, 26, 20, -3, 21 };
static const char *const altname[28] = {
    "ID_SD (HAT EEPROM)", "ID_SC (HAT EEPROM)", "I2C SDA", "I2C SCL", "1-Wire / GPCLK0", "", "", "SPI CE1", "SPI CE0", "SPI MISO",
    "SPI MOSI", "SPI SCLK", "PWM0", "PWM1", "UART TX", "UART RX", "", "", "PWM0 / I2S clock", "PWM1 / I2S frame",
    "I2S in", "I2S out", "", "", "", "", "", "" };

static const char *mode_text(int g)
{
    static const char *const n[8] = { "in", "out", "alt5", "alt4", "alt0", "alt1", "alt2", "alt3" };
    return n[gpio_mode(g) & 7];
}

/* who uses GPIO g: text in b, 1 = somebody */
int pins_use(int g, char *b, int max)
{
    const char *s;
    if (g < 0 || g > 27 || max < 48) return 0;
    b[0] = 0;
    if (alarm_pin_use(g, b, max)) return 1;
    if (!(s = hue_pin_use(g)) && !(s = access_pin_use(g)) && !(s = lock_pin_use(g)) && !(s = doorbell_pin_use(g)) && !(s = display_pin_use(g)) &&
        !(s = dcf_pin_use(g)) && !(s = camera_pin_use(g)) && !(s = sound_pin_use(g)) && !(s = pwm_pin_use(g))) {
        int m = gpio_mode(g);
        if (g <= 1) s = "HAT ID EEPROM (do not use)";
        else if ((g == 2 || g == 3) && m == 4) s = g == 2 ? "I2C SDA (sensors, displays)" : "I2C SCL (sensors, displays)";
        else if (g == 14 || g == 15) {
            if (uart_modem_owned()) s = g == 14 ? "GSM modem TX" : "GSM modem RX";
            else if (m == 4 || m == 2) s = g == 14 ? "serial console TX" : "serial console RX";
        }
        else if (g >= 8 && g <= 11 && m == 4) s = "SPI";
    }
    if (!s) return 0;
    int n = 0;
    while (*s && n < max - 1) b[n++] = *s++;
    b[n] = 0;
    return 1;
}

/* ---------------- /PINS.TXT ---------------- */

static void apply(int g)
{
    const struct pcfg *c = &pc[g];
    if (c->mode < 0) return;
    if (c->mode == 1) { gpio_set(g, c->val); gpio_func(g, 1); gpio_set(g, c->val); }
    else { gpio_func(g, 0); if (c->pull >= 0) gpio_pull(g, c->pull); }
}

static int save(void)
{
    static char b[2048];
    int n = 0;
    #define P(s) do { const char *s_ = (s); while (*s_ && n < (int)sizeof(b) - 2) b[n++] = *s_++; } while (0)
    P("# RoboOS pins: <gpio> <in|out|-> <up|down|none or 0|1> <label>\r\n");
    L();
    for (int g = 2; g < 28; g++) {
        const struct pcfg *c = &pc[g];
        if (c->mode < 0 && !c->label[0]) continue;
        if (g >= 10) b[n++] = (char)('0' + g / 10);
        b[n++] = (char)('0' + g % 10);
        if (c->mode == 1) { P(" out "); P(c->val ? "1" : "0"); }
        else if (c->mode == 0) { P(" in "); P(c->pull == 2 ? "up" : c->pull == 1 ? "down" : "none"); }
        else P(" - -");
        if (c->label[0]) { P(" "); P(c->label); }
        P("\r\n");
    }
    U();
    #undef P
    if (!fat_mounted()) return -1;
    return fat_write_file("/PINS.TXT", b, (u32)n);
}

static void set_label(int g, const char *s)
{
    int n = 0;
    while (*s == ' ') s++;
    for (; *s && n < LAB - 1; s++) { char c = *s; if (c < 32 || c > 126 || c == '"' || c == '\\') c = '?'; pc[g].label[n++] = c; }
    while (n && pc[g].label[n - 1] == ' ') n--;
    pc[g].label[n] = 0;
}

/* kernel_main, after fat_mount, before the modules (core 0, core 1 not started) */
void pins_boot(void)
{
    static char b[2048];
    struct fat_file f;
    for (int g = 0; g < 28; g++) { pc[g].mode = -1; pc[g].pull = -1; }
    if (!fat_mounted() || fat_open("/PINS.TXT", &f) || f.is_dir) return;
    int n = fat_read(&f, b, sizeof(b) - 1), cnt = 0;
    if (n <= 0) return;
    b[n] = 0;
    for (char *l = b; *l; ) {
        char *e = l;
        while (*e && *e != '\n') e++;
        char *nx = *e ? e + 1 : e;
        while (e > l && (e[-1] == '\r' || e[-1] == ' ')) e--;
        *e = 0;
        while (*l == ' ') l++;
        if (*l >= '0' && *l <= '9') {
            int g = 0;
            while (*l >= '0' && *l <= '9' && g < 100) g = g * 10 + (*l++ - '0');
            char w[2][8]; 
            for (int k = 0; k < 2; k++) { int i = 0; while (*l == ' ') l++; while (*l && *l != ' ') { if (i < 7) w[k][i++] = *l; l++; } w[k][i] = 0; }
            if (g >= 2 && g <= 27) {
                struct pcfg *c = &pc[g];
                if (!strcmp(w[0], "out")) { c->mode = 1; c->val = w[1][0] == '1'; }
                else if (!strcmp(w[0], "in")) { c->mode = 0; c->pull = !strcmp(w[1], "up") ? 2 : !strcmp(w[1], "down") ? 1 : 0; }
                set_label(g, l);
                apply(g);
                cnt++;
            }
        }
        l = nx;
    }
    if (cnt) kprintf("Pins: %d from /PINS.TXT\n", cnt);
}

/* core 0, con_trygetc */
void pins_poll(void)
{
    static u64 at;
    if (!dirty) return;
    u64 t = timer_us();
    if (!at) { at = t + 1000000; return; }                 /* a second of quiet: a few clicks = one write */
    if (t < at) return;
    at = 0; dirty = 0;
    if (save()) kprintf("[PINS] /PINS.TXT not saved (no SD card?)\n");
}

const char *pins_label(int g) { return g >= 0 && g < 28 ? pc[g].label : ""; }

/* ---------------- web (core 1) ---------------- */

/* mode -1 keep / 0 in / 1 out; pull -1 keep / 0 none / 1 down / 2 up; val -1 keep / 0 / 1 / 2 toggle;
   keep -1 as is / 0 forget / 1 remember after a reboot; label 0 = as is. Returns 0 ok, else text in msg. */
int pins_web_set(int g, int mode, int pull, int val, int keep, const char *label, int force, char *msg, int mmax)
{
    char use[64];
    #define FAIL(s) do { const char *s_ = (s); int i_ = 0; for (; s_[i_] && i_ < mmax - 1; i_++) msg[i_] = s_[i_]; msg[i_] = 0; return -1; } while (0)
    if (g < 2 || g > 27) FAIL("GPIO 2-27 (0 and 1 belong to the HAT ID EEPROM)");
    int change = mode >= 0 || pull >= 0 || val >= 0;
    if (change && pwm_configured(g)) FAIL("a PWM output: use the slider, or 'PWM off' first");
    if (change && !force && pins_use(g, use, sizeof(use))) {
        int n = 0;
        for (const char *s = "in use: "; *s && n < mmax - 1; s++) msg[n++] = *s;
        for (const char *s = use; *s && n < mmax - 1; s++) msg[n++] = *s;
        msg[n] = 0;
        return -2;
    }
    if (val >= 0 && mode == 0) FAIL("an input cannot get a value");
    if (val >= 0) mode = 1;
    L();
    struct pcfg *c = &pc[g];
    if (label) set_label(g, label);
    if (mode == 1) {
        int v = val == 2 ? !gpio_get(g) : val >= 0 ? val : gpio_get(g);
        gpio_set(g, v); gpio_func(g, 1); gpio_set(g, v);
    } else if (mode == 0) gpio_func(g, 0);
    if (pull >= 0) gpio_pull(g, pull);
    if (keep == 0) c->mode = -1;
    if (keep == 1 || (keep < 0 && c->mode >= 0 && change)) {     /* remembered pins follow every change */
        int m = gpio_mode(g);
        if (m > 1) { U(); FAIL("only an input or an output can be remembered"); }
        c->mode = (signed char)m;
        c->val = (signed char)gpio_get(g);
        c->pull = (signed char)(gpio_pull_last(g) < 0 ? 0 : gpio_pull_last(g));
    }
    U();
    if (label || keep >= 0 || c->mode >= 0) dirty = 1;
    msg[0] = 0;
    return 0;
    #undef FAIL
}

int pins_web_json(char *b, int max)
{
    int n = 0;
    char use[64];
    #define J(s) do { const char *s_ = (s); while (*s_ && n < max - 2) b[n++] = *s_++; } while (0)
    #define JN(v) do { char t_[12]; int k_ = 0; long v_ = (v); if (v_ < 0) { J("-"); v_ = -v_; } do t_[k_++] = (char)('0' + v_ % 10); while ((v_ /= 10)); while (k_ && n < max - 2) b[n++] = t_[--k_]; } while (0)
    J("{\"ok\":true,\"board\":\""); J(board_name()); J("\",\"pins\":[");
    for (int i = 0; i < 40; i++) {
        int g = hdr[i];
        if (i) J(",");
        J("{\"n\":"); JN(i + 1);
        if (g < 0) { J(",\"p\":\""); J(g == -1 ? "3V3" : g == -2 ? "5V" : "GND"); J("\"}"); continue; }
        J(",\"g\":"); JN(g);
        J(",\"m\":\""); J(mode_text(g)); J("\",\"v\":"); JN(gpio_get(g));
        int pl = gpio_pull_last(g);
        if (pl >= 0) { J(",\"pull\":\""); J(pl == 2 ? "up" : pl == 1 ? "down" : "none"); J("\""); }
        if (altname[g][0]) { J(",\"alt\":\""); J(altname[g]); J("\""); }
        if (pins_use(g, use, sizeof(use))) { J(",\"use\":\""); J(use); J("\""); }
        if (pwm_capable(g)) { int pp, ph; J(",\"pwmcap\":true"); if (pwm_get(g, &pp, &ph)) { J(",\"pwm\":"); JN(pp); J(",\"hz\":"); JN(ph); } }
        L();
        if (pc[g].label[0]) { J(",\"label\":\""); J(pc[g].label); J("\""); }
        if (pc[g].mode >= 0) J(",\"keep\":true");
        U();
        J("}");
    }
    J("]}\n");
    #undef J
    #undef JN
    return n;
}

/* ---------------- shell ---------------- */

static void row(int i, int tw)
{
    char use[64], t[44];
    int g = hdr[i];
    if (g < 0) { kprintf("%2d %-14s", i + 1, g == -1 ? "3V3" : g == -2 ? "5V" : "GND"); for (int k = 0; k < tw; k++) kprintf(" "); return; }
    kprintf("%2d GPIO%-2d %-4s %d ", i + 1, g, mode_text(g), gpio_get(g));
    const char *s = pins_use(g, use, sizeof(use)) ? use : pc[g].label[0] ? pc[g].label : altname[g];
    int k = 0;
    for (; s[k] && k < tw; k++) t[k] = s[k];
    while (k < tw) t[k++] = ' ';
    t[k] = 0;
    kprintf("%s", t);
}

void pins_cmd(int argc, char **argv)
{
    if (argc >= 3 && !strcmp(argv[1], "label")) {
        int g = 0; const char *a = argv[2];
        while (*a >= '0' && *a <= '9' && g < 100) g = g * 10 + (*a++ - '0');
        if (*a || g < 2 || g > 27) { kprintf("pins label <gpio 2-27> [text]\n"); return; }
        char lb[LAB * 2]; int n = 0;
        for (int i = 3; i < argc; i++) { if (i > 3 && n < (int)sizeof(lb) - 1) lb[n++] = ' '; for (const char *s = argv[i]; *s && n < (int)sizeof(lb) - 1; s++) lb[n++] = *s; }
        lb[n] = 0;
        L(); set_label(g, lb); U();
        if (save()) kprintf("/PINS.TXT not saved (no SD card?)\n");
        return;
    }
    if (argc >= 3 && (!strcmp(argv[1], "keep") || !strcmp(argv[1], "forget"))) {
        int g = 0; const char *a = argv[2]; char msg[80];
        while (*a >= '0' && *a <= '9' && g < 100) g = g * 10 + (*a++ - '0');
        if (*a || pins_web_set(g, -1, -1, -1, argv[1][0] == 'k', 0, 1, msg, sizeof(msg))) { kprintf("%s\n", *a ? "pins keep|forget <gpio 2-27>" : msg); return; }
        dirty = 0;
        if (save()) kprintf("/PINS.TXT not saved (no SD card?)\n");
        else kprintf("GPIO%d: %s\n", g, argv[1][0] == 'k' ? "set like this after every boot" : "left alone at boot");
        return;
    }
    if (argc > 1) {
        kprintf("pins                      the 40-pin header: function, level, who uses each pin\n"
                "pins label <gpio> [text]  your own name for a pin\n"
                "pins keep <gpio>          set the pin like now (in / out, level, pull) after every boot\n"
                "pins forget <gpio>        do not touch it at boot\n"
                "change a pin: gpio <pin> in|out|hi|lo|toggle   -   web page: /pins\n");
        return;
    }
    int wide = 0, rows = 0;
    con_size(&wide, &rows);
    int tw = wide >= 90 ? (wide - 36) / 2 : wide - 18;
    if (tw > 40) tw = 40;
    if (tw < 10) tw = 10;
    for (int i = 0; i < 40; i += 2) {
        if (wide >= 90) { row(i, tw); kprintf(" | "); row(i + 1, tw); kprintf("\n"); }
        else { row(i, tw); kprintf("\n"); row(i + 1, tw); kprintf("\n"); }
    }
    kprintf("kept after a boot (/PINS.TXT):");
    int any = 0;
    for (int g = 2; g < 28; g++) if (pc[g].mode >= 0) { kprintf(" %d", g); any = 1; }
    kprintf("%s   web page: /pins\n", any ? "" : " none");
}
