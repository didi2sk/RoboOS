#define _GNU_SOURCE
/* HTTP server on lwIP raw TCP: status page + JSON API (Bearer token, like RoboOS webapi.c) */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "pico/stdlib.h"
#include "pico/cyw43_arch.h"
#include "lwip/tcp.h"
#include "robopico.h"

#define NCONN 6
#define RQ_MAX 1500
#define RS_MAX 5200
typedef struct { struct tcp_pcb *pcb; char rq[RQ_MAX]; int n; bool done, used; } conn_t;
static conn_t conns[NCONN];
static char rs[RS_MAX];

static void conn_close(conn_t *c) {
    if (!c->used) return;
    struct tcp_pcb *p = c->pcb; c->used = false; c->pcb = NULL;
    if (p) {
        tcp_arg(p, NULL); tcp_recv(p, NULL); tcp_sent(p, NULL); tcp_err(p, NULL); tcp_poll(p, NULL, 0);
        if (tcp_close(p) != ERR_OK) tcp_abort(p);
    }
}

static err_t sent_cb(void *arg, struct tcp_pcb *p, u16_t len) {
    conn_t *c = arg;
    if (c && c->done && tcp_sndbuf(p) == TCP_SND_BUF) conn_close(c);
    return ERR_OK;
}
static err_t poll_cb(void *arg, struct tcp_pcb *p) { conn_t *c = arg; if (c) conn_close(c); return ERR_OK; }   /* idle ~5 s */
static void err_cb(void *arg, err_t e) { conn_t *c = arg; if (c) { c->pcb = NULL; c->used = false; } }

static void send_resp(conn_t *c, int code, const char *ctype, const char *body) {
    static char hdr[200];
    const char *txt = code == 200 ? "OK" : code == 202 ? "Accepted" : code == 400 ? "Bad Request" : code == 401 ? "Unauthorized" :
                      code == 403 ? "Forbidden" : code == 404 ? "Not Found" : code == 409 ? "Conflict" : "Error";
    size_t bl = strlen(body);
    int hl = snprintf(hdr, sizeof hdr, "HTTP/1.1 %d %s\r\nContent-Type: %s\r\nContent-Length: %u\r\nCache-Control: no-store\r\nConnection: close\r\n\r\n", code, txt, ctype, (unsigned)bl);
    c->done = true;
    if (c->pcb && tcp_sndbuf(c->pcb) >= (u16_t)(hl + bl)) {
        tcp_write(c->pcb, hdr, (u16_t)hl, TCP_WRITE_FLAG_COPY | TCP_WRITE_FLAG_MORE);
        tcp_write(c->pcb, body, (u16_t)bl, TCP_WRITE_FLAG_COPY);
        tcp_output(c->pcb);
    } else conn_close(c);
}
static void jerr(conn_t *c, int code, const char *msg) {
    char e[100]; json_esc(e, sizeof e, msg);
    snprintf(rs, sizeof rs, "{\"ok\":false,\"error\":\"%s\"}", e);
    send_resp(c, code, "application/json", rs);
}
static void jok(conn_t *c, const char *msg) {
    char e[100]; json_esc(e, sizeof e, msg);
    snprintf(rs, sizeof rs, "{\"ok\":true,\"message\":\"%s\"}", e);
    send_resp(c, 200, "application/json", rs);
}

static void status_json(void) {
    const sens_t *s = sensors_get();
    rs[0] = 0;
    char tb[24]; clock_text(tb, sizeof tb);
    safe_cat(rs, RS_MAX, "{\"time\":\"%s\",\"unix\":%lu,\"name\":\"%s\",\"version\":\"" VERSION "\",\"uptime\":%lu,\"wifi\":{\"up\":%s,\"ip\":\"%s\",\"rssi\":%d},\"mqtt\":%s,",
             tb, (unsigned long)clock_now(), cfg.name, (unsigned long)(ms_now() / 1000), wifi_up() ? "true" : "false", ip_text(), wifi_rssi(), mqtt_up() ? "true" : "false");
    safe_cat(rs, RS_MAX, "\"alarm\":{\"state\":\"%s\",\"zones\":[", alarm_state_name());
    for (int z = 0; z < NZONES; z++) safe_cat(rs, RS_MAX, "%s%s", z ? "," : "", zone_open(z) ? "true" : "false");
    char ev[160]; json_esc(ev, sizeof ev, alarm_last_event());
    safe_cat(rs, RS_MAX, "],\"last_event\":\"%s\"},\"doorbells\":%lu,\"outputs\":[", ev, (unsigned long)doorbell_count());
    for (int o = 0; o < NOUT; o++) safe_cat(rs, RS_MAX, "%s%d", o ? "," : "", out_get(o));
    safe_cat(rs, RS_MAX, "],\"sensors\":{");
    bool f = true;
    if (s->temp_ok) { safe_cat(rs, RS_MAX, "\"temp\":%.2f", (double)s->temp); f = false; }
    if (s->hum_ok) { safe_cat(rs, RS_MAX, "%s\"hum\":%.1f", f ? "" : ",", (double)s->hum); f = false; }
    if (s->press_ok) safe_cat(rs, RS_MAX, "%s\"press\":%.1f", f ? "" : ",", (double)s->press);
    safe_cat(rs, RS_MAX, "},\"modem\":{\"on\":%s,\"ready\":%s,\"registered\":%s,\"operator\":\"%s\",\"signal_dbm\":%d,\"call\":\"%s\"}}",
             cfg.modem_on ? "true" : "false", modem_ready() ? "true" : "false", modem_registered() ? "true" : "false", modem_operator(), modem_signal_dbm(), modem_call_state());
}

static void page(conn_t *c) {
    const sens_t *s = sensors_get();
    rs[0] = 0;
    safe_cat(rs, RS_MAX, "<!doctype html><meta charset=utf-8><meta name=viewport content='width=device-width,initial-scale=1'><title>%s</title>"
        "<style>body{font:15px system-ui;margin:0;background:#101418;color:#e6e6e6}main{max-width:640px;margin:auto;padding:12px}"
        "h1{font-size:20px}.t{display:flex;flex-wrap:wrap;gap:8px}.c{background:#1c232b;border-radius:8px;padding:10px 14px;min-width:120px}"
        ".c b{display:block;font-size:19px}button{background:#2b6cb0;color:#fff;border:0;border-radius:6px;padding:8px 12px;margin:3px;font-size:14px}"
        ".r{background:#c53030}.o{color:#f6ad55}</style><main><h1>%s <small>Pico 2 W v" VERSION "</small></h1><div class=t>", cfg.name, cfg.name);
    { char tb[24]; clock_text(tb, sizeof tb); if (tb[0]) safe_cat(rs, RS_MAX, "<div class=c>Time<b>%s</b></div>", tb + 11); }
    safe_cat(rs, RS_MAX, "<div class=c>Alarm<b>%s</b></div><div class=c>WiFi<b>%d dBm</b></div><div class=c>MQTT<b>%s</b></div>", alarm_state_name(), wifi_rssi(), mqtt_up() ? "connected" : "off");
    if (s->temp_ok) safe_cat(rs, RS_MAX, "<div class=c>Temperature<b>%.1f &deg;C</b></div>", (double)s->temp);
    if (s->hum_ok) safe_cat(rs, RS_MAX, "<div class=c>Humidity<b>%.0f %%</b></div>", (double)s->hum);
    if (s->press_ok) safe_cat(rs, RS_MAX, "<div class=c>Pressure<b>%.0f hPa</b></div>", (double)s->press);
    if (cfg.modem_on) safe_cat(rs, RS_MAX, "<div class=c>Modem<b>%s</b>%s %d dBm</div>", modem_ready() ? (modem_registered() ? "registered" : "no network") : "starting", modem_operator(), modem_signal_dbm());
    safe_cat(rs, RS_MAX, "</div><h3>Zones</h3><div class=t>");
    static const char *tn[] = { "off", "instant", "delay", "24h", "interior" };
    for (int z = 0; z < NZONES; z++) if (cfg.zone_type[z]) safe_cat(rs, RS_MAX, "<div class=c>Zone %d (%s)<b%s>%s</b></div>", z + 1, tn[cfg.zone_type[z]], zone_open(z) ? " class=o" : "", zone_open(z) ? "OPEN" : "closed");
    safe_cat(rs, RS_MAX, "</div><h3>Control</h3><button onclick=a('arm')>Arm away</button><button onclick=a('home')>Arm home</button><button onclick=a('disarm')>Disarm</button><button class=r onclick=a('panic')>Panic</button><br>"
        "<button onclick=o(1)>Output 1 (%s)</button><button onclick=o(2)>Output 2 (%s)</button><button onclick=r()>Ring (test)</button><p id=m></p>"
        "<script>const T=()=>localStorage.t||(localStorage.t=prompt('API token'));"
        "async function p(u,b){const x=await fetch(u,{method:'POST',headers:{Authorization:'Bearer '+T()},body:JSON.stringify(b)});"
        "const j=await x.json().catch(()=>({}));if(x.status==401||x.status==403)localStorage.removeItem('t');"
        "document.getElementById('m').textContent=j.message||j.error||x.status;setTimeout(()=>location.reload(),1200)}"
        "function a(c){p('/api/alarm',{cmd:c,code:c=='panic'?'':prompt('Code')})}"
        "function o(n){p('/api/out',{out:n,value:'toggle'})}function r(){p('/api/doorbell',{})}"
        "setTimeout(()=>location.reload(),10000)</script></main>", out_get(0) ? "on" : "off", out_get(1) ? "on" : "off");
    send_resp(c, 200, "text/html; charset=utf-8", rs);
}

static void handle(conn_t *c, char *method, char *path, const char *auth, char *body) {
    bool post = !strcmp(method, "POST");
    if (!strcmp(method, "GET") && (!strcmp(path, "/") || !strcmp(path, "/index.html"))) { page(c); return; }
    if (strncmp(path, "/api/", 5)) { jerr(c, 404, "not found"); return; }
    if (strlen(cfg.token) < 8) { jerr(c, 403, "API is closed: set a token of at least 8 characters (serial: set token ...)"); return; }
    if (!auth || strncmp(auth, "Bearer ", 7) || !token_ok(auth + 7)) { jerr(c, 401, auth ? "wrong token" : "Authorization: Bearer <token> needed"); return; }
    char v[64], v2[170], msg[80];
    if (!post && (!strcmp(path, "/api/status") || !strcmp(path, "/api/alarm") || !strcmp(path, "/api/sensors"))) { status_json(); send_resp(c, 200, "application/json", rs); return; }
    if (!post && !strcmp(path, "/api/out")) { snprintf(rs, RS_MAX, "{\"outputs\":[%d,%d]}", out_get(0), out_get(1)); send_resp(c, 200, "application/json", rs); return; }
    if (!post && !strcmp(path, "/api/config")) {
        rs[0] = 0;
        safe_cat(rs, RS_MAX, "{\"name\":\"%s\",\"ssid\":\"%s\",\"ntp_host\":\"%s\",\"tz\":%d,\"dst\":%s,\"mqtt_host\":\"%s\",\"mqtt_port\":%u,\"phone\":\"%s\",\"modem\":%s,\"modem_baud\":%lu,\"exit_s\":%u,\"entry_s\":%u,\"siren_s\":%u,\"doorbell\":%s}",
                 cfg.name, cfg.ssid, cfg.ntp_host, cfg.tz_min, cfg.dst ? "true" : "false", cfg.mqtt_host, cfg.mqtt_port, cfg.phone, cfg.modem_on ? "true" : "false", (unsigned long)cfg.modem_baud, cfg.exit_s, cfg.entry_s, cfg.siren_s, cfg.doorbell_on ? "true" : "false");
        send_resp(c, 200, "application/json", rs); return;
    }
    if (!post) { jerr(c, 404, "not found"); return; }
    if (!strcmp(path, "/api/out")) {
        if (!json_get(body, "out", v, sizeof v)) { jerr(c, 400, "need out"); return; }
        int n = atoi(v) - 1, val = 2;
        if (json_get(body, "value", v2, sizeof v2)) val = !strcmp(v2, "toggle") ? 2 : (!strcmp(v2, "1") || !strcmp(v2, "true") || !strcmp(v2, "on"));
        if (!out_set(n, val)) { jerr(c, 400, "bad output"); return; }
        jok(c, out_get(n) ? "on" : "off"); return;
    }
    if (!strcmp(path, "/api/alarm")) {
        if (!json_get(body, "cmd", v, sizeof v)) { jerr(c, 400, "need cmd"); return; }
        if (!json_get(body, "code", v2, sizeof v2)) v2[0] = 0;
        bool ok = alarm_cmd(v, v2, "web", msg, sizeof msg);
        if (ok) jok(c, msg); else jerr(c, 409, msg);
        return;
    }
    if (!strcmp(path, "/api/doorbell")) { doorbell_ring(); jok(c, "ring"); return; }
    if (!strcmp(path, "/api/modem")) {
        if (!cfg.modem_on) { jerr(c, 409, "modem is off"); return; }
        if (!json_get(body, "cmd", v, sizeof v)) { jerr(c, 400, "need cmd"); return; }
        bool ok;
        if (!strcmp(v, "sms")) { if (!json_get(body, "to", v, sizeof v) || !json_get(body, "text", v2, sizeof v2)) { jerr(c, 400, "need to + text"); return; } ok = modem_sms(v, v2); }
        else if (!strcmp(v, "call")) { if (!json_get(body, "to", v, sizeof v)) { jerr(c, 400, "need to"); return; } ok = modem_call(v); }
        else if (!strcmp(v, "hangup")) ok = modem_hangup();
        else if (!strcmp(v, "answer")) ok = modem_answer();
        else { jerr(c, 400, "unknown cmd"); return; }
        if (ok) jok(c, "queued"); else jerr(c, 409, "modem not ready, queue full or bad number");
        return;
    }
    if (!strcmp(path, "/api/config")) {      /* {"ssid":"..","psk":"..", ..., "save":true} - changes need a reboot */
        static const char *keys[] = { "name", "ssid", "psk", "token", "mqtt_host", "mqtt_port", "mqtt_user", "mqtt_pass", "phone", "code", "modem", "modem_baud", "ntp_host", "tz", "dst", "exit_s", "entry_s", "siren_s", "doorbell", "zone1", "zone2", "zone3", "zone4" };
        int n = 0;
        for (unsigned i = 0; i < sizeof keys / sizeof *keys; i++)
            if (json_get(body, keys[i], v2, sizeof v2)) { if (!config_set(keys[i], v2)) { jerr(c, 400, keys[i]); return; } n++; }
        if (n && !config_save()) { jerr(c, 409, "flash write failed"); return; }
        snprintf(msg, sizeof msg, "%d saved - reboot to apply", n); jok(c, msg); return;
    }
    if (!strcmp(path, "/api/reboot")) { jok(c, "rebooting"); reboot_later(1500); return; }
    jerr(c, 404, "not found");
}

static void process(conn_t *c) {
    c->rq[c->n] = 0;
    char *he = strstr(c->rq, "\r\n\r\n");
    if (!he) return;
    int hl = (int)(he - c->rq) + 4;
    int cl = 0;
    char *p = strcasestr(c->rq, "\r\nContent-Length:");
    if (p && p < he) cl = atoi(p + 17);
    if (cl < 0 || hl + cl > RQ_MAX - 1) { jerr(c, 400, "request too big"); return; }
    if (c->n < hl + cl) return;                       /* wait for the rest of the body */
    char *body = c->rq + hl; body[cl] = 0;
    char *sp1 = strchr(c->rq, ' ');
    if (!sp1) { jerr(c, 400, "bad request"); return; }
    *sp1 = 0; char *path = sp1 + 1;
    char *sp2 = strchr(path, ' ');
    if (!sp2) { jerr(c, 400, "bad request"); return; }
    *sp2 = 0;
    char *q = strchr(path, '?'); if (q) *q = 0;
    const char *auth = NULL;
    char *a = strcasestr(sp2 + 1, "\r\nAuthorization:");
    if (a && a < he) {
        a += 16; while (*a == ' ') a++;
        char *e = strstr(a, "\r\n"); if (e) *e = 0;
        auth = a;
    }
    handle(c, c->rq, path, auth, body);
}

static err_t recv_cb(void *arg, struct tcp_pcb *p, struct pbuf *pb, err_t err) {
    conn_t *c = arg;
    if (!pb) { if (c) conn_close(c); return ERR_OK; }
    if (!c || c->done) { tcp_recved(p, pb->tot_len); pbuf_free(pb); return ERR_OK; }
    for (struct pbuf *q = pb; q; q = q->next) {
        if (c->n + q->len >= RQ_MAX) { tcp_recved(p, pb->tot_len); pbuf_free(pb); jerr(c, 400, "request too big"); return ERR_OK; }
        memcpy(c->rq + c->n, q->payload, q->len); c->n += q->len;
    }
    tcp_recved(p, pb->tot_len);
    pbuf_free(pb);
    process(c);
    return ERR_OK;
}

static err_t accept_cb(void *arg, struct tcp_pcb *p, err_t err) {
    if (err != ERR_OK || !p) return ERR_VAL;
    conn_t *c = NULL;
    for (int i = 0; i < NCONN; i++) if (!conns[i].used) { c = &conns[i]; break; }
    if (!c) {                                         /* all busy: drop the oldest connection that has not sent a full request */
        for (int i = 0; i < NCONN; i++) if (!conns[i].done) { conn_close(&conns[i]); c = &conns[i]; break; }
    }
    if (!c) return ERR_MEM;
    memset(c, 0, sizeof *c); c->used = true; c->pcb = p;
    tcp_arg(p, c); tcp_recv(p, recv_cb); tcp_sent(p, sent_cb); tcp_err(p, err_cb); tcp_poll(p, poll_cb, 10);
    return ERR_OK;
}

void web_start(void) {
    cyw43_arch_lwip_begin();
    struct tcp_pcb *l = tcp_new_ip_type(IPADDR_TYPE_V4);
    if (l && tcp_bind(l, IP_ANY_TYPE, 80) == ERR_OK) { l = tcp_listen_with_backlog(l, 4); tcp_accept(l, accept_cb); }
    else log_line("web: cannot listen on port 80");
    cyw43_arch_lwip_end();
}
