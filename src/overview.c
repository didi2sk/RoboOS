/* overview.c - 0.168 the /status page: what is switched on. One list of modules with ON / OFF and a short detail,
 * built from the small state functions every module already has (no new state, nothing is changed here).
 * Called on core 1 from ip.c http_try; every function used here is safe to call from core 1. */
#include "kernel.h"
#include "navbar.h"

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
static void row(const char *name, int st, const char *detail, const char *href);
static void rowk(const char *name, int st, const char *detail, const char *href, const char *key, const char *ask)
{
    row(name, st, detail, href);
    if (!key) return;
    bn -= 14;                                       /* back before the empty cell + "</tr>" */
    B("<td><button onclick=\"sw('"); B(key); B("',"); B(st == S_ON ? "0" : "1");
    if (ask) { B(",'"); B(ask); B("'"); }
    B(")\">"); B(st == S_ON ? "turn off" : "turn on"); B("</button></td></tr>");
}
static void row(const char *name, int st, const char *detail, const char *href)
{
    if (st == S_ON) n_on++; else if (st == S_WARN) n_warn++; else n_off++;
    B("<tr><td>");
    if (href) { B("<a href=\""); B(href); B("\">"); Be(name); B("</a>"); } else Be(name);
    B("</td><td><span class=\"p "); B(st == S_ON ? "on\">ON" : st == S_WARN ? "wn\">CHECK" : "of\">OFF"); B("</span></td><td>"); Be(detail); B("</td><td></td></tr>");
}
static void head(const char *t) { B("<tr class=\"h\"><th colspan=\"4\">"); B(t); B("</th></tr>"); }
static void num(char *o, int max, u32 v) { char d[12]; int k = 0, n = 0; do d[k++] = (char)('0' + v % 10); while ((v /= 10)); while (k && n < max - 1) o[n++] = d[--k]; o[n] = 0; }

/* ---- the buttons: core 1 queues one request, core 0 runs the shell command at the prompt ---- */
static const struct { const char *key, *on, *off; } SW[] = {
    { "wifi", "wifi on", "wifi off" }, { "bt", "bt on", "bt off" }, { "modem", "modem on", "modem off" }, { "gps", "gps on", "gps off" },
    { "hue", "hue on", "hue off" }, { "dcf", "dcf on", "dcf off" }, { "doorbell", "doorbell on", "doorbell off" }, { "intercom", "intercom on", "intercom off" }, { "pca", "pca on", "pca off" }, { "ambient", "ambient on", "ambient off" }, { "broker", "broker on", "broker off" },
};
static volatile u8 swlk;
static volatile int sw_idx = -1, sw_on;
static u64 sw_at;
int switch_request(const char *name, int on)
{
    int k = -1;
    for (int i = 0; i < (int)(sizeof(SW) / sizeof(SW[0])); i++) if (!strcmp(SW[i].key, name)) k = i;
    if (k < 0) return -1;
    while (__atomic_test_and_set(&swlk, __ATOMIC_ACQUIRE)) ;
    int r = 0;
    if (sw_idx >= 0 && timer_us() - sw_at < 60000000ULL) r = -2;
    else { sw_idx = k; sw_on = on ? 1 : 0; sw_at = timer_us(); }
    __atomic_clear(&swlk, __ATOMIC_RELEASE);
    return r;
}
void switch_poll(void)                              /* core 0, con_trygetc */
{
    if (sw_idx < 0 || io_held()) return;
    if (timer_us() - sw_at > 60000000ULL) { sw_idx = -1; return; }      /* the shell was busy for a minute: give up */
    int k = sw_idx, on = sw_on;
    if (shell_prompt_run(on ? SW[k].on : SW[k].off, "WEB")) sw_idx = -1;
}

int status_page(char *dst, int max)
{
    bp = dst; bmax = max; bn = 0; n_on = n_off = n_warn = 0;
    char d[200], t[24];
    static char rows[7000];                         /* the table first, the totals go above it */
    char *keep = bp; int keepn = bmax; (void)keepn;
    bp = rows; bmax = (int)sizeof(rows); bn = 0; rows[0] = 0;

    head("Network");
    row("Ethernet cable", link_eth_up() ? S_ON : S_OFF, link_eth_up() ? "cable connected" : "no cable", 0);
    if (wifi_joined()) { d[0] = 0; const char *s = wifi_ssid(); int n = 0; while (s && s[n] && n < 60) { d[n] = s[n]; n++; } d[n] = 0; rowk("WiFi", S_ON, d, 0, "wifi", "If you are using the board over WiFi you will lose the connection."); }
    else if (wifi_joining()) rowk("WiFi", S_WARN, "joining the network...", 0, "wifi", "If you are using the board over WiFi you will lose the connection.");
    else rowk("WiFi", S_OFF, wifi_up() ? "chip up, no network joined" : "not started", 0, "wifi", 0);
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
    { int hue = hue_enabled(); rowk("Alexa lights (Hue)", hue ? S_ON : S_OFF, hue ? "pretends to be a Hue bridge" : "'hue on'", "/hue", "hue", 0); }
    { char nb[60]; int nok = notify_info(nb, sizeof(nb)); row("Telegram / e-mail", nok ? S_ON : S_OFF, nb, 0); }
    { char pb[100]; broker_info(pb, sizeof(pb)); rowk("MQTT broker (built in)", broker_on() ? S_ON : S_OFF, broker_on() ? pb : "'broker on'", 0, "broker", 0); }
    { char ab[80]; ambient_info(ab, sizeof(ab)); rowk("Ambilight (TV to WLED)", !ambient_is_on() ? S_OFF : camera_ambient_running() ? S_ON : S_WARN, ab, "/ambient", "ambient", 0); }
    { char pb[100]; pca_info(pb, sizeof(pb)); rowk("Servo / PWM board (PCA9685)", !pca_enabled() ? S_OFF : pca_present() ? S_ON : S_WARN, pca_enabled() ? pb : "'pca on'", "/pca", "pca", 0); }
    { char pb[200]; int pi = pco_info(pb, sizeof(pb)); row("Monitoring centre (PCO)", pi ? S_ON : S_OFF, pi ? pb : "off", 0); }

    head("Radios and phone");
    rowk("Bluetooth", bt_is_on() ? S_ON : S_OFF, bt_is_on() ? "running (keyboard, thermometers, phone)" : "'bt on'", 0, "bt", 0);
    { char mb[160]; int mi = modem_info(mb, sizeof(mb)); rowk("GSM / LTE modem", mi ? S_ON : S_OFF, mb, 0, "modem", "The modem takes the serial console (GPIO14/15). HDMI and the keyboard stay."); }
    rowk("GPS", modem_gps_on() ? S_ON : S_OFF, modem_gps_on() ? "on (needs the modem)" : "'gps on'", 0, "gps", 0);
    row("FM radio (RDA5807M)", radio_present() ? (radio_on() ? S_ON : S_WARN) : S_OFF, radio_present() ? (radio_on() ? "playing" : "found, switched off") : "not found", 0);
    rowk("DCF77 time receiver", dcf_is_on() ? S_ON : S_OFF, dcf_is_on() ? "listening" : "off", 0, "dcf", 0);

    head("Security");
    row("Alarm", alarm_is_on() ? S_ON : S_OFF, alarm_is_on() ? alarm_state_text() : "off", "/alarm");
    row("Door access (lock)", lock_is_on() ? S_ON : S_OFF, lock_is_on() ? "on" : "off", "/lock");
    rowk("Doorbell", doorbell_enabled() ? S_ON : S_OFF, doorbell_enabled() ? "button / radar watched" : "off", 0, "doorbell", 0);
    rowk("Door intercom", intercom_enabled() ? S_ON : S_OFF, intercom_enabled() ? "microphone + speaker over the web" : "off", intercom_enabled() ? "/door" : 0, "intercom", 0);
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
    B("<!doctype html><html><head><meta charset=\"utf-8\"><title>"); Be(net_name()); B(" - what is on</title>"
      "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\"><style>"
      "body{font-family:system-ui,sans-serif;background:#101418;color:#d0d0d0;margin:0;padding:16px}.w{max-width:900px;margin:0 auto}"
      "h1{color:#55ffff;font-size:1.5em;margin:0}.sub{color:#889;margin:4px 0 14px}a{color:#7cf;text-decoration:none}a:hover{text-decoration:underline}"
      "table{width:100%;border-collapse:collapse;background:#182028;border:1px solid #2a3440;border-radius:10px;overflow:hidden}"
      "td,th{padding:8px 12px;border-bottom:1px solid #222c36;text-align:left;vertical-align:top}td:nth-child(2){width:70px}td:nth-child(3){color:#9aa;word-break:break-word}td:last-child{width:84px;text-align:right}button{background:#24303a;color:#e0e0e0;border:1px solid #456;border-radius:6px;padding:4px 10px;cursor:pointer}button:hover{background:#2f3f4c}#m{color:#ffb060;min-height:1.2em;margin:8px 0}"
      "tr.h th{background:#1c2632;color:#9cf;font-size:.8em;text-transform:uppercase;letter-spacing:.06em}"
      ".p{display:inline-block;min-width:52px;text-align:center;border-radius:12px;padding:2px 8px;font-size:.78em;font-weight:700}"
      ".on{background:#134d2a;color:#7dffa8}.of{background:#2a323b;color:#8a95a0}.wn{background:#5a3a0c;color:#ffc060}"
      "</style></head><body>" NAVBAR "<div class=\"w\"><h1>What is switched on &middot; "); Be(net_name());
    B("</h1><p class=\"sub\">"); Be(board_name()); B(" &middot; version "); Be(os_version()); B(" &middot; <b>");
    num(t, sizeof(t), (u32)n_on); B(t); B(" on</b>, ");
    num(t, sizeof(t), (u32)n_off); B(t); B(" off");
    if (n_warn) { B(", <b style=\"color:#ffc060\">"); num(t, sizeof(t), (u32)n_warn); B(t); B(" to check</b>"); }
    B(" &middot; refreshes every 5 s</p><div id=\"m\"></div><table>");
    for (int i = 0; i < rn && bn < max - 80; i++) bp[bn++] = rows[i];
    bp[bn] = 0;
    B("</table></div><script>const m=document.getElementById('m');try{m.textContent=sessionStorage.getItem('sw')||'';sessionStorage.removeItem('sw')}catch(e){}\n"
      "async function sw(k,on,ask){if(ask&&!confirm(ask))return;const t=localStorage.getItem('roboos_token')||'';\n"
      " try{const r=await fetch('/api/switch',{method:'POST',headers:t?{'Authorization':'Bearer '+t}:{},body:JSON.stringify({name:k,on:!!on})});\n"
      "  let j={};try{j=await r.json()}catch(e){}\n"
      "  if(r.status==401||r.status==403||r.status==429){let a=prompt((j.error||'an admin login or the API token is needed')+'\\nAPI token:');if(a){localStorage.setItem('roboos_token',a.trim());return sw(k,on,0)}return}\n"
      "  sessionStorage.setItem('sw',(j.message||j.error||('HTTP '+r.status))+' ('+k+' '+(on?'on':'off')+')');}catch(e){}\n"
      " setTimeout(()=>location.reload(),2500)}\n"
      "setInterval(()=>location.reload(),5000);</script></body></html>\n");
    return bn;
}
