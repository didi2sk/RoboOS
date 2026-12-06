/* wall clock: unix base + uptime, set by lwIP SNTP; local time with a fixed zone offset + EU summer time rule */
#include <stdio.h>
#include <string.h>
#include "pico/stdlib.h"
#include "pico/cyw43_arch.h"
#include "lwip/apps/sntp.h"
#include "robopico.h"

static uint32_t base_unix, base_ms; static bool synced; static uint32_t synced_at;

void clock_set(uint32_t sec) {
    base_unix = sec; base_ms = ms_now(); synced = sec > 1700000000u; synced_at = ms_now();
    if (synced) log_line("clock: set by NTP");
}
bool clock_synced(void) { return synced; }
uint32_t clock_now(void) { return synced ? base_unix + (ms_now() - base_ms) / 1000u : 0; }

static int64_t days_from_civil(int y, int m, int d) {
    y -= m <= 2;
    int64_t era = (y >= 0 ? y : y - 399) / 400;
    unsigned yoe = (unsigned)(y - era * 400);
    unsigned doy = (153u * (unsigned)(m + (m > 2 ? -3 : 9)) + 2) / 5 + (unsigned)d - 1;
    unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + (int64_t)doe - 719468;
}
static void civil_from_days(int64_t z, int *y, int *m, int *d) {
    z += 719468;
    int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    unsigned doe = (unsigned)(z - era * 146097);
    unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    int64_t yy = (int64_t)yoe + era * 400;
    unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    unsigned mp = (5 * doy + 2) / 153;
    *d = (int)(doy - (153 * mp + 2) / 5 + 1);
    *m = (int)(mp < 10 ? mp + 3 : mp - 9);
    *y = (int)(yy + (*m <= 2));
}
/* last Sunday of month m at 01:00 UTC */
static int64_t last_sunday(int y, int m) {
    int64_t last = days_from_civil(y, m, 31);          /* both March and October have 31 days */
    int wd = (int)((last + 4) % 7);                    /* 0 = Sunday */
    return (last - wd) * 86400 + 3600;
}
static bool eu_summer(uint32_t t) {
    int y, m, d; civil_from_days((int64_t)t / 86400, &y, &m, &d);
    return (int64_t)t >= last_sunday(y, 3) && (int64_t)t < last_sunday(y, 10);
}
uint32_t clock_local(void) {
    uint32_t t = clock_now();
    if (!t) return 0;
    int32_t off = cfg.tz_min * 60;
    if (cfg.dst && eu_summer(t)) off += 3600;
    return (uint32_t)((int64_t)t + off);
}
/* "2026-12-06 14:03:09", or "" when the time is unknown */
const char *clock_text(char *b, size_t max) {
    uint32_t t = clock_local();
    if (!t) { if (max) b[0] = 0; return b; }
    int y, m, d; civil_from_days((int64_t)t / 86400, &y, &m, &d);
    uint32_t s = t % 86400;
    snprintf(b, max, "%04d-%02d-%02d %02u:%02u:%02u", y, m, d, (unsigned)(s / 3600), (unsigned)(s / 60 % 60), (unsigned)(s % 60));
    return b;
}
const char *clock_hhmm(char *b, size_t max) {
    uint32_t t = clock_local();
    if (!t) { if (max) b[0] = 0; return b; }
    uint32_t s = t % 86400;
    snprintf(b, max, "%02u:%02u", (unsigned)(s / 3600), (unsigned)(s / 60 % 60));
    return b;
}

static bool started; static uint32_t last_host_ver;
void clock_poll(void) {
    if (started || !wifi_up() || !cfg.ntp_host[0]) return;
    started = true;
    cyw43_arch_lwip_begin();
    sntp_setoperatingmode(SNTP_OPMODE_POLL);
    sntp_setservername(0, cfg.ntp_host);
    sntp_init();
    cyw43_arch_lwip_end();
    log_line("clock: asking %s", cfg.ntp_host);
    (void)last_host_ver; (void)synced_at;
}
