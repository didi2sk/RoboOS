/*
 * 0.159 power: is the 5 V supply good enough? (owner: the Pi seems to have a problem when it is fed through the
 * GPIO header - can we check it?)
 *
 * The board watches its own 5 V rail (Pi 3B: an APX803 supervisor, 3B+: the PMIC) and the firmware keeps flags:
 * mailbox tag 0x00030046 "get throttled". Bit 0 = under-voltage NOW (below about 4.63 V), bit 1 = CPU frequency
 * capped, bit 2 = throttled (hot); bits 16-18 = the same has happened since the flags were last cleared. Sending
 * 0xFFFF as the value clears the sticky bits (as Linux raspberrypi-hwmon does), so every dip is counted once.
 *
 * power_poll (core 0, con_trygetc, every 0.5 s): counts the under-voltage events, remembers the last one, prints a
 * yellow line (at most every 30 s). `power` shows it, `power watch` follows it live - e.g. while the modem sends.
 * There is no ADC for the 5 V rail: only "was it below the limit", not the voltage itself.
 */
#include "kernel.h"

static int supported = -1;                               /* -1 not asked yet */
static volatile int uv_now, hot_now, cap_now;
static volatile u32 uv_events, hot_events;
static u64 uv_last_us, warned_us, first_us;
static char uv_last_when[32];

static void sample(void)
{
    u32 v[1] = { 0xFFFF };
    if (!mbox_prop(0x00030046, v, 1)) { if (supported < 0) supported = 0; return; }
    u32 f = v[0];
    if (f & 0xFFF0FFF0) { supported = 0; return; }        /* only bits 0-3 and 16-19 exist: QEMU hands the 0xFFFF back */
    supported = 1;
    int was = uv_now;
    uv_now = f & 1; cap_now = (f >> 1) & 1; hot_now = (f >> 2) & 1;
    if (f & (1u << 18)) hot_events++;
    if ((f & (1u << 16)) || uv_now) {
        u64 t = timer_us();
        if ((f & (1u << 16)) || !was) uv_events++;
        if (!first_us) first_us = t ? t : 1;
        uv_last_us = t ? t : 1;
        u64 now = clock_now();
        if (now) clock_format(uv_last_when, now, 0); else uv_last_when[0] = 0;
        if (!warned_us || t - warned_us > 30000000) {
            warned_us = t ? t : 1;
            con_color(COL_YELLOW);
            kprintf("\n[POWER] under-voltage: the 5 V supply dropped below about 4.63 V (%u times so far) - 'power'\n", uv_events);
            con_color(COL_DEFAULT);
        }
    }
}

void power_poll(void)
{
    static u64 next;
    u64 t = timer_us();
    if (t < next || supported == 0) return;
    next = t + 500000;
    sample();
}

/* any core: for the status JSON / home page */
int power_undervoltage(u32 *events) { if (events) *events = uv_events; return supported == 1 ? uv_now : -1; }

void power_cmd(int argc, char **argv)
{
    sample();
    if (supported != 1) { kprintf("power: the firmware does not report the supply state here (QEMU, or an old firmware)\n"); return; }
    if (argc > 1 && !strcmp(argv[1], "watch")) {
        kprintf("watching the 5 V supply for 60 s (a key ends it) - now switch things on: relays, the modem ('modem sms ...'), WiFi traffic\n");
        u32 was = uv_events; int wn = -1;
        u64 end = timer_us() + 60000000ULL;
        while (timer_us() < end) {
            if (con_trygetc() >= 0) break;
            power_poll();
            if (uv_events != was || uv_now != wn) {
                kprintf("  %s   dips so far: %u\n", uv_now ? "LOW NOW (below ~4.63 V)" : "ok now", uv_events);
                was = uv_events; wn = uv_now;
            }
        }
        kprintf("watch over: %u dips in total\n", uv_events);
        return;
    }
    if (argc > 1) { kprintf("power         is the 5 V supply good enough (under-voltage events since the start)\npower watch   follow it live for 60 s\n"); return; }
    u32 cv[2] = { 1, 0 }, t[2] = { 0, 0 };
    int have_v = mbox_prop(0x00030003, cv, 2), have_t = mbox_prop(0x00030006, t, 2);
    kprintf("5 V supply: ");
    if (uv_now) { con_color(COL_RED); kprintf("TOO LOW right now (below about 4.63 V)"); con_color(COL_DEFAULT); }
    else if (uv_events) { con_color(COL_YELLOW); kprintf("ok now, but it dropped %u time%s since the start", uv_events, uv_events > 1 ? "s" : ""); con_color(COL_DEFAULT); }
    else { con_color(COL_GREEN); kprintf("ok - no under-voltage since the start"); con_color(COL_DEFAULT); }
    kprintf(" (running %u s)\n", (u32)(timer_us() / 1000000));
    if (uv_events) kprintf("  last dip %u s ago%s%s\n", (u32)((timer_us() - uv_last_us) / 1000000), uv_last_when[0] ? ", at " : "", uv_last_when);
    if (cap_now || hot_now || hot_events) kprintf("  CPU: %s%s%s\n", cap_now ? "frequency capped " : "", hot_now ? "throttled (hot) now " : "", hot_events ? "- was throttled since the start" : "");
    if (have_v) kprintf("  core voltage %u.%03u V", cv[1] / 1000000, cv[1] / 1000 % 1000);
    if (have_t) kprintf("%sCPU %u.%u C", have_v ? ", " : "  ", t[1] / 1000, t[1] / 100 % 10);
    if (have_v || have_t) kprintf("\n");
    if (uv_events || uv_now)
        kprintf("  a dip = the supply or its wires cannot give the current peaks: thicker / shorter wires, a stronger 5 V source,\n"
                "  the modem on its own supply. Dips cause SD card errors, WiFi drop-outs and restarts.\n");
    else kprintf("  'power watch' follows it live while you switch loads on (relays, modem, WiFi)\n");
}
