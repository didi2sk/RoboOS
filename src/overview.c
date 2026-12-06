/* overview.c - 0.168 the /status page: what is switched on. One list of modules with ON / OFF and a short detail,
 * built from the small state functions every module already has (no new state, nothing is changed here).
 * Called on core 1 from ip.c http_try; every function used here is safe to call from core 1. */
#include "kernel.h"

static char *bp; static int bmax, bn;
static void B(const char *s) { while (*s && bn < bmax - 1) bp[bn++] = *s++; bp[bn] = 0; }
static void Be(const char *s)                     /* HTML-escaped */
{
    for (; s && *s && bn < bmax - 8; s++) {
        if (*s == '<') B("&lt;"); else if (*s == '>') B("&gt;"); else if (*s == '&') B("&amp;"); else if (*s == '"') B("&quot;");
        else if ((u8)*s >= 32 && (u8)*s < 127) { bp[bn++] = *s; bp[bn] = 0; }
    }
}
enum { S_OFF, S_ON, S_WARN };
static int n_on, n_off, n_warn;
static void row(const char *name, int st, const char *detail, const char *href)
{
    if (st == S_ON) n_on++; else if (st == S_WARN) n_warn++; else n_off++;
    B("<tr><td>");
    if (href) { B("<a href=\""); B(href); B("\">"); Be(name); B("</a>"); } else Be(name);
    B("</td><td><span class=\"p "); B(st == S_ON ? "on\">ON" : st == S_WARN ? "wn\">CHECK" : "of\">OFF"); B("</span></td><td>"); Be(detail); B("</td></tr>");
}
static void head(const char *t) { B("<tr class=\"h\"><th colspan=\"3\">"); B(t); B("</th></tr>"); }
static void num(char *o, int max, u32 v) { char d[12]; int k = 0, n = 0; do d[k++] = (char)('0' + v % 10); while ((v /= 10)); while (k && n < max - 1) o[n++] = d[--k]; o[n] = 0; }

int status_page(char *dst, int max)
{
    bp = dst; bmax = max; bn = 0; n_on = n_off = n_warn = 0;
    char d[200], t[24];
    static char rows[7000];                         /* the table first, the totals go above it */
    char *keep = bp; int keepn = bmax; (void)keepn;
    bp = rows; bmax = (int)sizeof(rows); bn = 0; rows[0] = 0;

    head("Network");
    row("Ethernet cable", link_eth_up() ? S_ON : S_OFF, link_eth_up() ? "cable connected" : "no cable", 0);
    if (wifi_joined()) { d[0] = 0; const char *s = wifi_ssid(); int n = 0; while (s && s[n] && n < 60) { d[n] = s[n]; n++; } d[n] = 0; row("WiFi", S_ON, d, 0); }
    else if (wifi_joining()) row("WiFi", S_WARN, "joining the network...", 0);
    else row("WiFi", S_OFF, wifi_up() ? "chip up, no network joined" : "not started", 0);
    row("IP address", ip_started() ? S_ON : S_OFF, ip_started() ? ip_address_str() : "no address yet", 0);
    row("Web page + JSON API (HTTP)", http_is_on() ? S_ON : S_OFF, http_is_on() ? "port 80" : "'http on' to start it", "/");
    row("HTTPS", https_on() ? S_ON : S_OFF, https_on() ? "port 443, own certificate" : "'http tls on'", 0);
    row("API token", api_token()[0] ? S_ON : S_OFF, api_token()[0] ? "set (scripts need it)" : "none - the API is closed", 0);
    { int u = users_count(); if (u) { num(t, sizeof(t), (u32)u); d[0] = 0; int n = 0; for (const char *q = t; *q; q++) d[n++] = *q; const char *x = u == 1 ? " user" : " users"; for (const char *q = x; *q; q++) d[n++] = *q; d[n] = 0; row("Web logins", S_ON, d, 0); }
      else row("Web logins", S_OFF, "no users - the page is open to the LAN", 0); }
    row("MQTT", mqtt_connected() ? S_ON : S_OFF, mqtt_connected() ? "connected to the broker" : "not connected ('mqtt' shows the settings)", 0);
    { u64 now = clock_now(); int h = clock_how();
      if (now) { char tb[32]; clock_format(tb, now, 0); row("Clock", S_ON, tb, 0); (void)h; }
      else row("Clock", S_WARN, "not set (NTP needs the network)", 0); }
    { int hue = hue_enabled(); row("Alexa lights (Hue)", hue ? S_ON : S_OFF, hue ? "pretends to be a Hue bridge" : "'hue on'", "/hue"); }
    { char pb[200]; int pi = pco_info(pb, sizeof(pb)); row("Monitoring centre (PCO)", pi ? S_ON : S_OFF, pi ? pb : "off", 0); }

    head("Radios and phone");
    row("Bluetooth", bt_is_on() ? S_ON : S_OFF, bt_is_on() ? "running (keyboard, thermometers, phone)" : "'bt on'", 0);
    { char mb[160]; int mi = modem_info(mb, sizeof(mb)); row("GSM / LTE modem", mi ? S_ON : S_OFF, mb, 0); }
    row("GPS", modem_gps_on() ? S_ON : S_OFF, modem_gps_on() ? "on (needs the modem)" : "'gps on'", 0);
    row("FM radio (RDA5807M)", radio_present() ? (radio_on() ? S_ON : S_WARN) : S_OFF, radio_present() ? (radio_on() ? "playing" : "found, switched off") : "not found", 0);
    row("DCF77 time receiver", dcf_is_on() ? S_ON : S_OFF, dcf_is_on() ? "listening" : "off", 0);

    head("Security");
    row("Alarm", alarm_is_on() ? S_ON : S_OFF, alarm_is_on() ? alarm_state_text() : "off", "/alarm");
    row("Door access (lock)", lock_is_on() ? S_ON : S_OFF, lock_is_on() ? "on" : "off", "/lock");
    row("Doorbell", doorbell_enabled() ? S_ON : S_OFF, doorbell_enabled() ? "button / radar watched" : "off", 0);
    row("Door intercom", intercom_enabled() ? S_ON : S_OFF, intercom_enabled() ? "microphone + speaker over the web" : "off", intercom_enabled() ? "/door" : 0);
    row("Keypad / card reader", access_active() ? S_ON : S_OFF, access_active() ? "set up" : "none", 0);
    row("Camera", camera_present() ? S_ON : S_OFF, camera_present() ? "found" : "not found", "/camera");

    head("Sensors and displays");
    { int sv = sensors_have();
      row("Temperature / pressure / humidity", (sv & 3) ? S_ON : S_OFF, (sv & 3) ? "BME / BMP / AHT found" : "none found", 0);
      row("AD converter (ADS1115)", (sv & 4) ? S_ON : S_OFF, (sv & 4) ? "found" : "none", 0);
      row("Battery clock (RTC)", (sv & 8) ? S_ON : S_OFF, (sv & 8) ? "found" : "none", 0); }
    row("Motion sensor (MPU)", motion_present() ? S_ON : S_OFF, motion_present() ? "found" : "none", 0);
    row("Heat camera (AMG8833)", thermal_present() ? S_ON : S_OFF, thermal_present() ? "found" : "none", 0);
    row("Display (OLED / LCD)", display_found() ? S_ON : S_OFF, display_found() ? "found" : "none", 0);
    row("Voice recognition", voice_found() ? S_ON : S_OFF, voice_found() ? "found" : "none", 0);

    head("Power");
    { u32 ev = 0; int uv = power_undervoltage(&ev);
      if (uv == 1) row("Supply voltage", S_WARN, "UNDER-VOLTAGE right now - weak power supply", 0);
      else if (uv == 0) { if (ev) { num(t, sizeof(t), ev); d[0] = 0; int n = 0; const char *a = "ok now, "; for (const char *q = a; *q; q++) d[n++] = *q; for (const char *q = t; *q; q++) d[n++] = *q; const char *b = " dips since boot"; for (const char *q = b; *q; q++) d[n++] = *q; d[n] = 0; row("Supply voltage", S_WARN, d, 0); }
                          else row("Supply voltage", S_ON, "ok", 0); }
      else row("Supply voltage", S_OFF, "the firmware does not report it", 0); }

    int rn = bn;
    bp = keep; bmax = max; bn = 0;
    B("<!doctype html><html><head><meta charset=\"utf-8\"><meta http-equiv=\"refresh\" content=\"5\"><title>"); Be(net_name()); B(" - what is on</title>"
      "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\"><style>"
      "body{font-family:system-ui,sans-serif;background:#101418;color:#d0d0d0;margin:0;padding:16px}.w{max-width:900px;margin:0 auto}"
      "h1{color:#55ffff;font-size:1.5em;margin:0}.sub{color:#889;margin:4px 0 14px}a{color:#7cf;text-decoration:none}a:hover{text-decoration:underline}"
      "table{width:100%;border-collapse:collapse;background:#182028;border:1px solid #2a3440;border-radius:10px;overflow:hidden}"
      "td,th{padding:8px 12px;border-bottom:1px solid #222c36;text-align:left;vertical-align:top}td:nth-child(2){width:70px}td:last-child{color:#9aa;word-break:break-word}"
      "tr.h th{background:#1c2632;color:#9cf;font-size:.8em;text-transform:uppercase;letter-spacing:.06em}"
      ".p{display:inline-block;min-width:52px;text-align:center;border-radius:12px;padding:2px 8px;font-size:.78em;font-weight:700}"
      ".on{background:#134d2a;color:#7dffa8}.of{background:#2a323b;color:#8a95a0}.wn{background:#5a3a0c;color:#ffc060}"
      "</style></head><body><div class=\"w\"><h1>What is switched on &middot; "); Be(net_name());
    B("</h1><p class=\"sub\">"); Be(board_name()); B(" &middot; version "); Be(os_version()); B(" &middot; <b>");
    num(t, sizeof(t), (u32)n_on); B(t); B(" on</b>, ");
    num(t, sizeof(t), (u32)n_off); B(t); B(" off");
    if (n_warn) { B(", <b style=\"color:#ffc060\">"); num(t, sizeof(t), (u32)n_warn); B(t); B(" to check</b>"); }
    B(" &middot; refreshes every 5 s &middot; <a href=\"/\">home</a></p><table>");
    for (int i = 0; i < rn && bn < max - 80; i++) bp[bn++] = rows[i];
    bp[bn] = 0;
    B("</table></div></body></html>\n");
    return bn;
}
