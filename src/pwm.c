/*
 * 0.155 pwm: hardware PWM outputs (dimming a LED strip, a fan, a small motor through a MOSFET).
 *
 * The SoC has ONE PWM block with two channels: channel 0 = GPIO12 (ALT0) or GPIO18 (ALT5), channel 1 = GPIO13 (ALT0)
 * or GPIO19 (ALT5). On the IoT shield GPIO12 = OUT3 (MOSFET Q3). Mark-space mode, clock 9.6 MHz (the tone clock of
 * sound.c: 19.2 MHz crystal / 2), range = 9.6 MHz / frequency, data = range x percent / 100; 0 % and 100 % stay in
 * PWM mode (constant low / high), `free` gives the pin back as a plain output (low).
 *
 * The same block makes the sound on the jack / GPIO18-19 (sound.c tones, i2s.c WAV by DMA):
 *   - tones leave a dimmer channel alone (sound.c asks pwm_dim_ctl()) and sound only on the other channel
 *     (both channels dimming = no PWM tones; "sound out i2s" is not affected),
 *   - a WAV / video sound needs the whole block and another clock: pwm_dim_hold(1) switches the dimmer pins to
 *     plain on / off (>= 50 % = on) for that time, pwm_dim_hold(0) brings the PWM back,
 *   - pwm_poll (core 0) checks the registers every 100 ms and repairs them (self-healing).
 *
 * All register work is on core 0. Web / MQTT (core 1) only queue a request (pwm_request). /PWM.TXT:
 * `<gpio> <percent> <hz> <last percent>` per output, read by pwm_boot, written 2 s after a change.
 */
#include "kernel.h"
#include "sd.h"

#define PWM_BASE    (MMIO_BASE + 0x20C000)
#define PWM_CTL     (PWM_BASE + 0x00)
#define PWM_RNG(c)  (PWM_BASE + 0x10 + (c) * 0x10)
#define PWM_DAT(c)  (PWM_BASE + 0x14 + (c) * 0x10)
#define CTL_CH(c)   ((c) ? (1u << 8) | (1u << 15) : (1u << 0) | (1u << 7))    /* PWEN + MSEN */
#define CTL_ALL(c)  ((c) ? 0xFF00u : 0x00FFu)
#define CM_PWMCTL   (MMIO_BASE + 0x1010A0)
#define CM_PWMDIV   (MMIO_BASE + 0x1010A4)
#define PWM_CLOCK   9600000u

struct ch { int pin, pct, hz, last; };                  /* pin -1 = channel free */
static struct ch chn[2] = { { -1, 0, 1000, 100 }, { -1, 0, 1000, 100 } };
static struct { volatile int have; int pin, pct, hz; } rq[2];   /* core 1 -> core 0, one per channel */
static volatile u8 lk;
static volatile int held, mq_dirty[2];
static u64 save_at;
static void L(void) { while (__atomic_test_and_set(&lk, __ATOMIC_ACQUIRE)) ; }
static void U(void) { __atomic_clear(&lk, __ATOMIC_RELEASE); }

int pwm_capable(int pin) { return pin == 12 || pin == 13 || pin == 18 || pin == 19; }
static int ch_of(int pin) { return pin == 13 || pin == 19; }
static int fn_of(int pin) { return pin >= 18 ? 2 : 4; }                       /* ALT5 / ALT0 */

/* for sound.c: the PWM_CTL bits that belong to dimmer channels (0 = none) */
u32 pwm_dim_ctl(void)
{
    if (held) return 0;
    return (chn[0].pin >= 0 ? CTL_CH(0) : 0) | (chn[1].pin >= 0 ? CTL_CH(1) : 0);
}

int pwm_get(int pin, int *pct, int *hz)
{
    if (!pwm_capable(pin)) return 0;
    const struct ch *c = &chn[ch_of(pin)];
    if (c->pin != pin) return 0;
    if (pct) *pct = c->pct;
    if (hz) *hz = c->hz;
    return 1;
}

const char *pwm_pin_use(int p) { return pwm_capable(p) && chn[ch_of(p)].pin == p ? "PWM output" : 0; }

static int clock_ok(void)
{
    u32 c = mmio_read(CM_PWMCTL), d = mmio_read(CM_PWMDIV);
    return (c & 0xF) == 1 && (c & 0x10) && ((d >> 12) & 0xFFF) == 2;        /* crystal, enabled, / 2 */
}

static void apply(int k)
{
    const struct ch *c = &chn[k];
    if (c->pin < 0 || held) return;
    sound_pwm_clock(!clock_ok());
    sound_pwm_mute(k);                                   /* the jack / buzzer pin of this channel would buzz */
    u32 range = PWM_CLOCK / (u32)c->hz;
    u32 data = (u32)((u64)range * (u32)c->pct / 100);
    mmio_write(PWM_RNG(k), range);
    mmio_write(PWM_DAT(k), data);
    mmio_write(PWM_CTL, (mmio_read(PWM_CTL) & ~CTL_ALL(k)) | CTL_CH(k));
    gpio_func(c->pin, fn_of(c->pin));
}

static void release(int k)
{
    struct ch *c = &chn[k];
    if (c->pin < 0) return;
    gpio_set(c->pin, 0); gpio_func(c->pin, 1); gpio_set(c->pin, 0);
    if (!held) mmio_write(PWM_CTL, mmio_read(PWM_CTL) & ~CTL_ALL(k));
    c->pin = -1; c->pct = 0;
}

/* i2s.c: a WAV / sound stream takes the whole PWM block (1) and gives it back (0) */
void pwm_dim_hold(int on)
{
    if (on) {
        for (int k = 0; k < 2; k++) if (chn[k].pin >= 0) {
            int v = chn[k].pct >= 50;
            gpio_set(chn[k].pin, v); gpio_func(chn[k].pin, 1); gpio_set(chn[k].pin, v);
        }
        held = 1;
    } else if (held) {
        held = 0;
        for (int k = 0; k < 2; k++) apply(k);
    }
}

/* core 0: pct 0-100, -1 = as it is, -2 = on (the last level), -3 = give the pin back; hz 0 = as it is.
   0 ok, else a text */
const char *pwm_set(int pin, int pct, int hz)
{
    if (!pwm_capable(pin)) return "hardware PWM is on GPIO12, 13, 18 and 19 only";
    int k = ch_of(pin);
    struct ch *c = &chn[k];
    if (pct == -3) { if (c->pin == pin) { release(k); mq_dirty[k] = 1; save_at = timer_us() + 2000000; } return 0; }
    if (pct > 100 || pct < -3) return "percent: 0-100";
    if (hz && (hz < 50 || hz > 20000)) return "frequency: 50-20000 Hz";
    if (c->pin >= 0 && c->pin != pin) return pin == 12 || pin == 18 ? "PWM channel 0 is on the other pin (GPIO12 / GPIO18 share it) - free that one first"
                                                                       : "PWM channel 1 is on the other pin (GPIO13 / GPIO19 share it) - free that one first";
    if (sound_pin_use(pin)) return "the pin is used by the sound output / I2S / intercom";
    L();
    if (c->pin < 0) { c->pin = pin; c->pct = 0; }
    if (hz) c->hz = hz;
    if (pct == -2) pct = c->last > 0 ? c->last : 100;
    if (pct >= 0) { c->pct = pct; if (pct > 0) c->last = pct; }
    U();
    apply(k);
    mq_dirty[k] = 1;
    save_at = timer_us() + 2000000;
    return 0;
}

/* any core (web, MQTT): checked here, done by pwm_poll on core 0 */
const char *pwm_request(int pin, int pct, int hz)
{
    if (!pwm_capable(pin)) return "hardware PWM is on GPIO12, 13, 18 and 19 only";
    if (pct > 100 || pct < -3) return "pwm: 0-100, \"on\", \"off\" or \"free\"";
    if (hz && (hz < 50 || hz > 20000)) return "hz: 50-20000";
    int k = ch_of(pin);
    if (pct != -3) {
        if (chn[k].pin >= 0 && chn[k].pin != pin) return "this PWM channel is on its other pin (12 / 18 and 13 / 19 share a channel)";
        if (sound_pin_use(pin)) return "the pin is used by the sound output / I2S / intercom";
    }
    L();
    if (rq[k].have && rq[k].pin == pin) {                 /* a slider: merge with what still waits */
        if (pct != -1) rq[k].pct = pct;
        if (hz) rq[k].hz = hz;
    } else { rq[k].pin = pin; rq[k].pct = pct; rq[k].hz = hz; }
    rq[k].have = 1;
    U();
    return 0;
}

static int save(void)
{
    char b[160];
    int n = 0;
    for (int k = 0; k < 2; k++) if (chn[k].pin >= 0) {
        int v[4] = { chn[k].pin, chn[k].pct, chn[k].hz, chn[k].last };
        for (int i = 0; i < 4; i++) {
            char t[8]; int tl = 0, x = v[i];
            do t[tl++] = (char)('0' + x % 10); while ((x /= 10));
            while (tl) b[n++] = t[--tl];
            b[n++] = i < 3 ? ' ' : '\r';
        }
        b[n++] = '\n';
    }
    if (!fat_mounted()) return -1;
    return fat_write_file("/PWM.TXT", b, (u32)n);
}

/* kernel_main (core 0, core 1 not started): /PWM.TXT */
void pwm_boot(void)
{
    char b[160];
    struct fat_file f;
    if (!fat_mounted() || fat_open("/PWM.TXT", &f) || f.is_dir) return;
    int n = fat_read(&f, b, sizeof(b) - 1), cnt = 0;
    if (n <= 0) return;
    b[n] = 0;
    sound_output_mode();                                  /* /SOUND.TXT first: are GPIO18/19 the sound's? */
    for (const char *s = b; *s; ) {
        int v[4] = { 0, 0, 1000, 100 }, i = 0;
        while (*s && *s != '\n' && i < 4) {
            while (*s == ' ') s++;
            if (*s < '0' || *s > '9') break;
            int x = 0;
            while (*s >= '0' && *s <= '9' && x < 100000) x = x * 10 + (*s++ - '0');
            v[i++] = x;
        }
        while (*s && *s != '\n') s++;
        if (*s) s++;
        if (i >= 2 && pwm_capable(v[0]) && v[1] <= 100 && v[2] >= 50 && v[2] <= 20000 && v[3] <= 100) {
            if (!pwm_set(v[0], v[1], v[2])) { if (v[3] > 0) chn[ch_of(v[0])].last = v[3]; cnt++; }
        }
    }
    save_at = 0;
    if (cnt) kprintf("PWM: %d output%s from /PWM.TXT\n", cnt, cnt > 1 ? "s" : "");
}

/* core 0, con_trygetc */
void pwm_poll(void)
{
    static u64 next;
    for (int k = 0; k < 2; k++) if (rq[k].have) {
        L();
        int pin = rq[k].pin, pct = rq[k].pct, hz = rq[k].hz;
        rq[k].have = 0;
        U();
        const char *e = pwm_set(pin, pct, hz);
        if (e) kprintf("[PWM] GPIO%d: %s\n", pin, e);
    }
    u64 t = timer_us();
    if (save_at && t >= save_at) { save_at = 0; if (save()) kprintf("[PWM] /PWM.TXT not saved (no SD card?)\n"); mqtt_rediscover(); }
    if (t < next) return;
    next = t + 100000;
    if (held || sound_is_exclusive()) return;
    static int tick;
    int ck = ++tick % 10 == 0 && !clock_ok();              /* the clock: once a second (QEMU has no clock manager) */
    for (int k = 0; k < 2; k++) {                          /* something else touched the block? put it back */
        const struct ch *c = &chn[k];
        if (c->pin < 0) continue;
        u32 range = PWM_CLOCK / (u32)c->hz;
        if (ck || (mmio_read(PWM_CTL) & CTL_ALL(k)) != CTL_CH(k) || mmio_read(PWM_RNG(k)) != range ||
            gpio_mode(c->pin) != fn_of(c->pin)) apply(k);
    }
}

/* ---------------- MQTT (core 1) ---------------- */

int pwm_configured(int pin) { return pwm_capable(pin) && chn[ch_of(pin)].pin == pin; }

/* one message per call: pwm/<pin>/state ON|OFF, then pwm/<pin> = percent (only above 0, so HA keeps the level) */
int pwm_mqtt_next(char *sub, int smax, char *pl, int pmax, int *retain)
{
    for (int k = 0; k < 2; k++) {
        int d = mq_dirty[k];
        if (!d || chn[k].pin < 0 || smax < 20 || pmax < 8) { if (d && chn[k].pin < 0) mq_dirty[k] = 0; continue; }
        int pin = chn[k].pin, pct = chn[k].pct, n = 0;
        for (const char *s = "pwm/"; *s; s++) sub[n++] = *s;
        sub[n++] = (char)('0' + pin / 10); sub[n++] = (char)('0' + pin % 10);
        *retain = 1;
        if (d == 1) {
            for (const char *s = "/state"; *s; s++) sub[n++] = *s;
            sub[n] = 0;
            pl[0] = 'O'; pl[1] = pct ? 'N' : 'F'; pl[2] = pct ? 0 : 'F'; pl[3] = 0;
            mq_dirty[k] = pct ? 2 : 0;
            return 1;
        }
        sub[n] = 0;
        n = 0;
        if (pct >= 100) pl[n++] = '1';
        if (pct >= 10) pl[n++] = (char)('0' + pct / 10 % 10);
        pl[n++] = (char)('0' + pct % 10);
        pl[n] = 0;
        mq_dirty[k] = 0;
        return 1;
    }
    return 0;
}
void pwm_mqtt_resend(void) { for (int k = 0; k < 2; k++) if (chn[k].pin >= 0) mq_dirty[k] = 1; }

/* set/pwm/<pin>: ON / OFF / 0-100 / free */
void pwm_mqtt_cmd(int pin, const char *p, int plen)
{
    char v[8] = { 0 };
    int n = plen < 7 ? plen : 7, num = 0, isnum = n > 0;
    for (int i = 0; i < n; i++) { v[i] = (char)(p[i] | 0x20); if (p[i] < '0' || p[i] > '9') isnum = 0; else num = num * 10 + (p[i] - '0'); }
    if (isnum) pwm_request(pin, num > 100 ? 100 : num, 0);
    else if (!strcmp(v, "on")) pwm_request(pin, -2, 0);
    else if (!strcmp(v, "off")) pwm_request(pin, 0, 0);
    else if (!strcmp(v, "free")) pwm_request(pin, -3, 0);
}

/* ---------------- shell ---------------- */

static int num(const char *s, int *v)
{
    int x = 0;
    if (!*s) return 0;
    for (; *s; s++) { if (*s < '0' || *s > '9' || x > 100000) return 0; x = x * 10 + (*s - '0'); }
    *v = x;
    return 1;
}

void pwm_cmd(int argc, char **argv)
{
    int pin, pct = -1, hz = 0;
    if (argc >= 3 && num(argv[1], &pin)) {
        if (!strcmp(argv[2], "on")) pct = -2;
        else if (!strcmp(argv[2], "off")) pct = 0;
        else if (!strcmp(argv[2], "free")) pct = -3;
        else if (!num(argv[2], &pct) || pct > 100) { kprintf("pwm <gpio> <0-100|on|off|free> [Hz]\n"); return; }
        if (argc > 3 && !num(argv[3], &hz)) { kprintf("frequency: 50-20000 Hz\n"); return; }
        char use[64];
        if (pct != -3 && !pwm_configured(pin) && pins_use(pin, use, sizeof(use))) { kprintf("GPIO%d is in use: %s\n", pin, use); return; }
        const char *e = pwm_set(pin, pct, hz);
        if (e) { kprintf("%s\n", e); return; }
    } else if (argc > 1) {
        kprintf("pwm                          the PWM outputs\n"
                "pwm <gpio> <0-100> [Hz]      set the level (GPIO12, 13, 18, 19; the IoT shield's OUT3 = GPIO12)\n"
                "pwm <gpio> on | off          the last level again / 0 %%\n"
                "pwm <gpio> free              a plain pin again\n"
                "web page /pins has a slider; MQTT: set/pwm/<gpio> = 0-100, ON, OFF\n");
        return;
    }
    int any = 0;
    for (int k = 0; k < 2; k++) if (chn[k].pin >= 0) {
        kprintf("GPIO%d (channel %d): %d %%, %d Hz%s  [range %u data %u]\n", chn[k].pin, k, chn[k].pct, chn[k].hz,
                held ? "  (a sound has the PWM now: plain on / off)" : "", mmio_read(PWM_RNG(k)), mmio_read(PWM_DAT(k)));
        any = 1;
    }
    if (!any) kprintf("no PWM output. 'pwm 12 50' = GPIO12 (shield OUT3) at 50 %%; pins 12, 13, 18, 19\n");
    else kprintf("PWM_CTL %x, clock CTL %x DIV %x (%s). While dimming, jack tones play on the other channel only;\n"
                 "a WAV / video sound needs the whole PWM: the outputs are plain on / off (>= 50 %%) meanwhile.\n",
                 mmio_read(PWM_CTL), mmio_read(CM_PWMCTL) & 0xFFFFFF, mmio_read(CM_PWMDIV) & 0xFFFFFF, clock_ok() ? "9.6 MHz ok" : "NOT the 9.6 MHz tone clock");
}
