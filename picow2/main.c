/* RoboPico - small universal firmware for the Raspberry Pi Pico 2 W (RP2350 + CYW43439)
   WiFi, web page + JSON API + GPIO, MQTT + Home Assistant, I2C sensors, alarm + doorbell, GSM/LTE modem.
   Settings: USB serial console (`set ssid ...`, `set psk ...`, `save`, `reboot`) or POST /api/config. */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "pico/stdlib.h"
#include "pico/cyw43_arch.h"
#include "hardware/watchdog.h"
#include "lwip/netif.h"
#include "robopico.h"

static uint32_t reboot_at;
static uint32_t wifi_try_at, wifi_down_since;

void log_line(const char *fmt, ...) {
    char b[200]; va_list ap; va_start(ap, fmt); vsnprintf(b, sizeof b, fmt, ap); va_end(ap);
    printf("[%lu.%03lu] %s\n", (unsigned long)(ms_now() / 1000), (unsigned long)(ms_now() % 1000), b);
}
void reboot_later(uint32_t ms) { reboot_at = ms_now() + ms; if (!reboot_at) reboot_at = 1; }

bool wifi_up(void) { return cyw43_tcpip_link_status(&cyw43_state, CYW43_ITF_STA) == CYW43_LINK_UP; }
const char *ip_text(void) {
    static char t[20];
    if (!wifi_up() || !netif_default) return "";
    snprintf(t, sizeof t, "%s", ip4addr_ntoa(netif_ip4_addr(netif_default)));
    return t;
}
int wifi_rssi(void) {
    static int32_t r; static uint32_t at;
    if (!wifi_up()) return 0;
    if (ms_now() - at > 5000) { at = ms_now(); cyw43_wifi_get_rssi(&cyw43_state, &r); }
    return (int)r;
}

static void out_line(const char *l) { printf("%s\n", l); }

static void shell_line(char *l) {
    while (*l == ' ') l++;
    char *arg = strchr(l, ' ');
    if (arg) { *arg++ = 0; while (*arg == ' ') arg++; }
    if (!strcmp(l, "help")) {
        puts("show | status | set <key> <value> | save | reboot | defaults\n"
             "keys: name ssid psk token mqtt_host mqtt_port mqtt_user mqtt_pass phone code modem(on|off) modem_baud\n"
             "      tls(on|off) - HTTPS, `tls new` = new certificate (reboot)\n      ntp_host tz(minutes, 60 = CET) dst(on|off)\n"
             "      exit_s entry_s siren_s doorbell(on|off) zone1..zone4 (instant|delay|24h|interior|off [no])\n"
             "arm <code> | home <code> | disarm <code> | ring | sms <number> <text> | call <number> | hangup");
    } else if (!strcmp(l, "show")) config_dump(out_line);
    else if (!strcmp(l, "status")) {
        { char tb[24]; printf("time %s\n", clock_synced() ? clock_text(tb, sizeof tb) : "not set (no NTP yet)"); }
        printf("web %s | wifi %s %s rssi %d | mqtt %s | alarm %s | modem %s\n", web_tls_active() ? "HTTPS" : "HTTP", wifi_up() ? "up" : "down", ip_text(), wifi_rssi(), mqtt_up() ? "up" : "down",
               alarm_state_name(), cfg.modem_on ? (modem_ready() ? "ready" : "starting") : "off");
        const sens_t *s = sensors_get();
        if (s->temp_ok) printf("temp %.2f C", (double)s->temp);
        if (s->hum_ok) printf("  hum %.1f %%", (double)s->hum);
        if (s->press_ok) printf("  press %.1f hPa", (double)s->press);
        puts("");
    } else if (!strcmp(l, "set")) {
        char *v = arg ? strchr(arg, ' ') : NULL;
        if (!arg || !v) { puts("usage: set <key> <value>"); return; }
        *v++ = 0;
        puts(config_set(arg, v) ? "ok (use `save`, then `reboot` for WiFi/MQTT/modem changes)" : "bad key or value");
    } else if (!strcmp(l, "save")) puts(config_save() ? "saved" : "flash write failed");
    else if (!strcmp(l, "defaults")) { config_defaults(); puts("defaults loaded (not saved yet)"); }
    else if (!strcmp(l, "tls") && arg && !strcmp(arg, "new")) { puts(cert_server_config(true) ? "new certificate saved - reboot" : "failed"); }
    else if (!strcmp(l, "reboot")) reboot_later(200);
    else if (!strcmp(l, "arm") || !strcmp(l, "home") || !strcmp(l, "disarm")) { char m[64]; alarm_cmd(l, arg ? arg : "", "serial", m, sizeof m); puts(m); }
    else if (!strcmp(l, "ring")) doorbell_ring();
    else if (!strcmp(l, "sms")) {
        char *t = arg ? strchr(arg, ' ') : NULL;
        if (!t) { puts("usage: sms <number> <text>"); return; }
        *t++ = 0; puts(modem_sms(arg, t) ? "queued" : "modem not ready / bad number");
    } else if (!strcmp(l, "call")) puts(arg && modem_call(arg) ? "dialing" : "modem not ready / bad number");
    else if (!strcmp(l, "hangup")) puts(modem_hangup() ? "ok" : "modem not ready");
    else if (*l) puts("unknown command (help)");
}

static void shell_poll(void) {
    static char buf[160]; static int n;
    int c;
    while ((c = getchar_timeout_us(0)) != PICO_ERROR_TIMEOUT) {
        if (c == '\r' || c == '\n') { if (n) { buf[n] = 0; n = 0; shell_line(buf); } }
        else if (c == 8 || c == 127) { if (n) n--; }
        else if (n + 1 < (int)sizeof buf) buf[n++] = (char)c;
    }
}

static void wifi_poll(void) {
    uint32_t now = ms_now();
    if (!cfg.ssid[0]) return;
    int st = cyw43_tcpip_link_status(&cyw43_state, CYW43_ITF_STA);
    if (st == CYW43_LINK_UP) { wifi_down_since = 0; return; }
    if (!wifi_down_since) wifi_down_since = now;
    if (st == CYW43_LINK_JOIN || st == CYW43_LINK_NOIP) { if (now - wifi_down_since < 30000) return; }
    if ((int32_t)(now - wifi_try_at) < 0) return;
    wifi_try_at = now + 20000;
    log_line("wifi: joining %s", cfg.ssid);
    cyw43_arch_wifi_connect_async(cfg.ssid, cfg.psk, cfg.psk[0] ? CYW43_AUTH_WPA2_MIXED_PSK : CYW43_AUTH_OPEN);
    wifi_down_since = now;
}

int main(void) {
    stdio_init_all();
    config_load();
    if (cyw43_arch_init()) { for (;;) { sleep_ms(1000); puts("cyw43 init failed"); } }
    cyw43_arch_enable_sta_mode();
    char host[26]; snprintf(host, sizeof host, "%s", cfg.name);
    cyw43_arch_lwip_begin(); netif_set_hostname(&cyw43_state.netif[CYW43_ITF_STA], host); cyw43_arch_lwip_end();
    sleep_ms(1500);
    log_line("RoboPico " VERSION " (%s)  type `help`", cfg.name);
    sensors_init(); alarm_init(); modem_init(); web_start(); mqtt_start();
    if (!cfg.ssid[0]) log_line("no WiFi configured: use the serial console: set ssid ..., set psk ..., set token ..., save, reboot");
    watchdog_enable(8000, 1);
    uint32_t led_at = 0; bool led = false;
    for (;;) {
        watchdog_update();
        shell_poll();
        wifi_poll();
        cyw43_arch_lwip_begin();         /* callbacks of the web server / MQTT must not run while the polls touch shared state */
        alarm_poll(); modem_poll(); sensors_poll();
        cyw43_arch_lwip_end();
        mqtt_tick(); clock_poll();
        uint32_t now = ms_now();
        if (now - led_at >= (wifi_up() ? 1000u : 200u)) { led_at = now; led = !led; cyw43_arch_gpio_put(CYW43_WL_GPIO_LED_PIN, led); }
        if (reboot_at && (int32_t)(now - reboot_at) >= 0) { watchdog_reboot(0, 0, 0); for (;;) {} }
        cyw43_arch_poll();
        sleep_ms(2);
    }
}
