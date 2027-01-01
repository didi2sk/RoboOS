/* Console - output to UART and HDMI at once, plus a small printf */
#include "kernel.h"
#include "usb.h"
#include <stdarg.h>

static const char *ansi[] = {
    "\033[0m", "\033[1;32m", "\033[1;36m", "\033[1;33m", "\033[1;31m", "\033[0;37m", "\033[1;37m"
};
static const u32 rgb[] = {
    0xC0C0C0, 0x55FF55, 0x55FFFF, 0xFFFF55, 0xFF5555, 0x808080, 0xFFFFFF
};

/* all output holds the console lock: core 1 prints too (USB, network messages) */
/* ai.c: copy what is printed (text only, no colours) into a buffer while a command runs */
static char *cap_buf;
static int cap_len, cap_max;
void con_capture(char *buf, int max) { cap_len = 0; cap_max = max; cap_buf = buf; }
int  con_capture_end(void) { int n = cap_len; if (cap_buf) cap_buf[n] = 0; cap_buf = 0; return n; }

/* 0.152 web terminal: a copy of everything sent to the UART (text + escape sequences) in a ring
 * that /api/term reads (core 1), and keys typed in the browser that con_trygetc hands out (core 0) */
#define TERM_RING 32768                           /* power of two */
static char tring[TERM_RING];
static u32 tpos;                                  /* bytes ever written (only under the console lock) */
static void uout(char c) { uart_putc(c); tring[tpos & (TERM_RING - 1)] = c; tpos++; }

int term_read(char *dst, int max, long from, u32 *next)
{
    con_lock();
    u32 end = tpos, start;
    u32 have = end < TERM_RING ? end : TERM_RING;
    if (from < 0) {                               /* first look: the last ~4 KB, from a line start */
        start = end - (have < 4000 ? have : 4000);
        if (start != end - have) {
            u32 k = start;
            while (k < end && tring[k & (TERM_RING - 1)] != '\n') k++;
            if (k < end) start = k + 1;
        }
    } else {
        start = (u32)from;
        if (end - start > have) start = end - have;   /* fell out of the ring (or a reboot): oldest kept */
    }
    int n = (int)(end - start);
    if (n > max) n = max;
    for (int i = 0; i < n; i++) dst[i] = tring[(start + i) & (TERM_RING - 1)];
    *next = start + n;
    con_unlock();
    return n;
}

static char wkeys[1024];                          /* browser keys: core 1 puts, core 0 takes */
static u32 wk_h, wk_t;

int term_keys(const char *s, int n)
{
    u32 h = __atomic_load_n(&wk_h, __ATOMIC_RELAXED), t = __atomic_load_n(&wk_t, __ATOMIC_ACQUIRE);
    int k = 0;
    for (; k < n && h - t < sizeof(wkeys); k++, h++) wkeys[h % sizeof(wkeys)] = s[k];
    __atomic_store_n(&wk_h, h, __ATOMIC_RELEASE);
    return k;
}

static int term_key(void)
{
    u32 t = __atomic_load_n(&wk_t, __ATOMIC_RELAXED);
    if (t == __atomic_load_n(&wk_h, __ATOMIC_ACQUIRE)) return -1;
    int c = (u8)wkeys[t % sizeof(wkeys)];
    __atomic_store_n(&wk_t, t + 1, __ATOMIC_RELEASE);
    return c;
}

void con_putc(char c)
{
    if (cap_buf && cap_len < cap_max - 1 && c != 7) cap_buf[cap_len++] = c;
    display_con_putc(c);                        /* 'display console on': a copy on the I2C display */
    if (c == 7) { uart_putc(7); if (smp_core() == 0) sound_tone(880, 80); return; }   /* BEL = a short beep */
    con_lock();
    if (c == '\n') uout('\r');
    uout(c);
    fb_putc(c);
    con_unlock();
}

void con_puts(const char *s)
{
    con_lock();
    while (*s) con_putc(*s++);
    con_unlock();
}

void con_color(int c)
{
    const char *s = ansi[c];
    con_lock();
    while (*s) uout(*s++);
    fb_setcolor(rgb[c]);
    con_unlock();
}

void con_clear(void)
{
    con_lock();
    const char *s = "\033[2J\033[H";
    while (*s) uout(*s++);
    fb_clear();
    con_unlock();
}

static void put_num(u64 v, int base, int width, char pad, int upper, int neg)
{
    char buf[24];
    const char *dig = upper ? "0123456789ABCDEF" : "0123456789abcdef";
    int n = 0;
    do { buf[n++] = dig[v % base]; v /= base; } while (v);
    if (neg) buf[n++] = '-';
    while (n < width) buf[n++] = pad;
    while (n) con_putc(buf[--n]);
}

void kprintf(const char *fmt, ...)
{
    va_list ap;
    con_lock();
    va_start(ap, fmt);
    for (; *fmt; fmt++) {
        if (*fmt != '%') { con_putc(*fmt); continue; }
        fmt++;
        char pad = ' ';
        int width = 0, lng = 0, left = 0;
        if (*fmt == '-') { left = 1; fmt++; }
        if (*fmt == '0') { pad = '0'; fmt++; }
        while (*fmt >= '0' && *fmt <= '9') width = width * 10 + (*fmt++ - '0');
        while (*fmt == 'l') { lng = 1; fmt++; }
        switch (*fmt) {
        case 'd': {
            long v = lng ? va_arg(ap, long) : va_arg(ap, int);
            put_num(v < 0 ? -v : v, 10, width, pad, 0, v < 0);
            break;
        }
        case 'u': put_num(lng ? va_arg(ap, u64) : va_arg(ap, u32), 10, width, pad, 0, 0); break;
        case 'x': put_num(lng ? va_arg(ap, u64) : va_arg(ap, u32), 16, width, pad, 0, 0); break;
        case 'X': put_num(lng ? va_arg(ap, u64) : va_arg(ap, u32), 16, width, pad, 1, 0); break;
        case 'p': con_puts("0x"); put_num(va_arg(ap, u64), 16, 8, '0', 0, 0); break;
        case 'c': con_putc((char)va_arg(ap, int)); break;
        case 's': {
            const char *s = va_arg(ap, const char *);
            int len = (int)strlen(s);
            if (!left) while (len < width--) con_putc(' ');
            con_puts(s);
            if (left) while (len < width--) con_putc(' ');
            break;
        }
        case '%': con_putc('%'); break;
        default:  con_putc('%'); con_putc(*fmt); break;
        }
    }
    va_end(ap);
    con_unlock();
}

/* ---------------- input: UART + USB keyboard ---------------- */
static char pend[256];                           /* keys typed while a command only looked for Ctrl+C */
static int pend_h, pend_t;

static int raw_trygetc(void)
{
    if (uart_has_char()) {
        char c = uart_getc();
        if (c) return (u8)c;                    /* 0 = noise on the line (framing error) */
    }
    if (!io_core_active()) {                    /* no I/O core: poll USB + network here */
        io_lock();
        io_poll_all();
        io_unlock();
    } else if (io_held()) {                     /* core 0 owns the USB now (usb test, net test) */
        kbd_poll();
        usb_hotplug();
    }
    sound_poll();
    api_sound_poll();                           /* a sound asked for over the JSON API */
    upload_poll();                              /* a file / kernel that came over the network: to the card */
    bt_boot_poll();                             /* Bluetooth at boot, once WiFi has joined */
    display_poll();                             /* I2C display: the status screen */
    radio_poll();                               /* FM radio: RDS, network commands */
    motion_poll();                              /* MPU-6050: shake detection */
    camera_poll();                              /* camera pictures for the web page (0.104) */
    doorbell_poll();
    alarm_poll();                               /* burglar alarm (0.120) */
    broker_poll0();                             /* 0.179: save the broker settings */
    pca_poll();                                 /* 0.178: PCA9685 channels */
    ambient_poll();                             /* 0.195: Ambilight settings file */
    hue_poll();                                 /* 0.162: save the Hue lights file */
    pwm_poll();                                 /* 0.155: PWM outputs (requests from the web / MQTT, repairs) */
    pins_poll();                                /* 0.154: writes /PINS.TXT after web changes */
    lock_poll();                                /* door access (0.153): relay, exit button, door contact */
    modem_poll();
    notify_poll();                              /* 0.193: Telegram / e-mail messages */
    power_poll();                               /* 0.159: under-voltage of the 5 V supply */
    intercom_poll();                            /* door intercom (0.148): I2S on / off */                               /* GSM/LTE modem (0.144) */
    update_web_poll();                          /* kernel update from the web page (0.122) */
    files_poll();                               /* web file manager: list / read / delete on the card (0.117) */                            /* doorbell button + door radar (0.105) */
    thermal_poll();                             /* AMG8833: presence */
    sensors_log_poll();                         /* sensor values -> /LOG/YYYYMMDD.CSV every N minutes */
    voice_poll();                               /* offline voice module: run the command for a heard id */
    switch_poll();                              /* 0.169: on / off buttons of the /status page */
    int wk = term_key();                        /* 0.152: typed in the web terminal */
    if (wk >= 0) return wk;
    return kbd_getc();
}

int con_trygetc(void)
{
    if (pend_t != pend_h) { int c = (u8)pend[pend_t]; pend_t = (pend_t + 1) % (int)sizeof(pend); return c; }
    return raw_trygetc();
}

/* 1 = Ctrl+C was pressed; other keys stay for later (a long command does not eat what is typed meanwhile) */
int con_break(void)
{
    int c = raw_trygetc();
    if (c < 0) return 0;
    if (c == 3) return 1;
    int nx = (pend_h + 1) % (int)sizeof(pend);
    if (nx != pend_t) { pend[pend_h] = (char)c; pend_h = nx; }
    return 0;
}

int con_getc(void)
{
    int c;
    while ((c = con_trygetc()) < 0) ;
    return c;
}

/* keys: plain characters, or K_xxx for cursor keys ("ESC [ A", "ESC [ 3 ~", "ESC O H", ...) */
int con_getkey(void)
{
    for (;;) {
        int c = con_getc();
        if (c != 27) return c;
        c = con_getc();
        if (c != '[' && c != 'O') continue;
        c = con_getc();
        if ((c >= '0' && c <= '9') || c == ';') {
            int n = 0, first = -1;
            while ((c >= '0' && c <= '9') || c == ';') {
                if (c == ';') { if (first < 0) first = n; n = 0; }
                else n = n * 10 + (c - '0');
                c = con_getc();
            }
            if (first < 0) first = n;
            if (c != '~') continue;
            switch (first) {
            case 1: case 7: return K_HOME;
            case 4: case 8: return K_END;
            case 3: return K_DEL;
            case 5: return K_PGUP;
            case 6: return K_PGDN;
            }
            continue;
        }
        switch (c) {
        case 'A': return K_UP;
        case 'B': return K_DOWN;
        case 'C': return K_RIGHT;
        case 'D': return K_LEFT;
        case 'H': return K_HOME;
        case 'F': return K_END;
        }
    }
}

/* ---------------- cursor control (full-screen programs) ---------------- */
static void uart_puts(const char *s) { while (*s) uout(*s++); }
static void uart_num(int v)
{
    char t[8]; int k = 0;
    do { t[k++] = '0' + v % 10; v /= 10; } while (v);
    while (k) uout(t[--k]);
}

void con_goto(int x, int y)
{
    con_lock();
    uart_puts("\033["); uart_num(y + 1); uout(';'); uart_num(x + 1); uout('H');
    fb_goto(x, y);
    con_unlock();
}

void con_clreol(void)
{
    con_lock();
    uart_puts("\033[K");
    fb_clreol();
    con_unlock();
}

void con_size(int *cols, int *rows)
{
    if (fb_ready()) { *cols = fb_cols(); *rows = fb_rows(); }
    else            { *cols = 80; *rows = 24; }
}

/* change the resolution while running (core 1 may be printing: console lock) */
int screen_set(u32 w, u32 h)
{
    con_lock();
    int ok = fb_init(w, h);
    con_unlock();
    return ok;
}
