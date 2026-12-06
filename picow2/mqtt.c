/* MQTT client (lwIP apps/mqtt) + Home Assistant discovery. Topic base: roboos/<name> (same as RoboOS) */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include "pico/stdlib.h"
#include "pico/cyw43_arch.h"
#include "lwip/apps/mqtt.h"
#include "lwip/dns.h"
#include "robopico.h"

static mqtt_client_t *cl;
static bool connected, connecting, dns_wait;
static ip_addr_t broker;
static bool have_ip;
static uint32_t next_try, next_state, next_disc;
static int disc_step;
static char base[48], node[28];
static char cur_topic[96], cur_data[200]; static size_t cur_len;
static const char *last_alarm; static uint8_t last_zone; static uint8_t last_out;

bool mqtt_up(void) { return connected; }

static void mk_names(void) {
    snprintf(base, sizeof base, "roboos/%s", cfg.name);
    size_t n = 0;
    for (const char *p = cfg.name; *p && n + 1 < sizeof node; p++) node[n++] = isalnum((unsigned char)*p) ? *p : '_';
    node[n] = 0;
}

static bool pub(const char *sub, const char *payload, bool retain) {
    if (!connected) return false;
    char t[96]; snprintf(t, sizeof t, "%s/%s", base, sub);
    cyw43_arch_lwip_begin();
    err_t e = mqtt_publish(cl, t, payload, (u16_t)strlen(payload), 0, retain, NULL, NULL);
    cyw43_arch_lwip_end();
    return e == ERR_OK;
}
void mqtt_event(const char *sub, const char *json, bool retain) { pub(sub, json, retain); }

static void on_command(const char *topic, char *data) {
    const char *s = strstr(topic, "/set/");
    if (!s) return;
    s += 5;
    char msg[64];
    if (!strncmp(s, "out/", 4)) {
        int n = atoi(s + 4) - 1;
        int v = !strcasecmp(data, "on") || !strcmp(data, "1") ? 1 : !strcasecmp(data, "toggle") ? 2 : 0;
        out_set(n, v);
    } else if (!strcmp(s, "alarm")) {            /* HA: "DISARM 1234" / "ARM_AWAY 1234" / "ARM_HOME 1234" / "TRIGGER" */
        char cmd[16] = "", code[16] = "";
        sscanf(data, "%15s %15s", cmd, code);
        for (char *p = cmd; *p; p++) *p = (char)tolower((unsigned char)*p);
        if (!strcmp(cmd, "arm_away")) strcpy(cmd, "arm");
        else if (!strcmp(cmd, "arm_home")) strcpy(cmd, "home");
        else if (!strcmp(cmd, "trigger")) strcpy(cmd, "panic");
        alarm_cmd(cmd, code, "MQTT", msg, sizeof msg);
    } else if (!strcmp(s, "sms")) {              /* "number text" or JSON {"to":..,"text":..} */
        char to[24], text[160];
        if (json_get(data, "to", to, sizeof to) && json_get(data, "text", text, sizeof text)) modem_sms(to, text);
        else { char *sp = strchr(data, ' '); if (sp) { *sp = 0; modem_sms(data, sp + 1); } }
    } else if (!strcmp(s, "call")) {
        char to[24];
        if (json_get(data, "to", to, sizeof to)) modem_call(to); else modem_call(data);
    } else if (!strcmp(s, "hangup")) modem_hangup();
    else if (!strcmp(s, "answer")) modem_answer();
    else if (!strcmp(s, "doorbell")) doorbell_ring();
}

static void inpub_cb(void *arg, const char *topic, u32_t tot_len) {
    snprintf(cur_topic, sizeof cur_topic, "%s", topic); cur_len = 0;
}
static void data_cb(void *arg, const u8_t *data, u16_t len, u8_t flags) {
    for (u16_t i = 0; i < len && cur_len + 1 < sizeof cur_data; i++) cur_data[cur_len++] = (char)data[i];
    if (flags & MQTT_DATA_FLAG_LAST) { cur_data[cur_len] = 0; on_command(cur_topic, cur_data); cur_len = 0; }
}

static void sub_cb(void *arg, err_t e) { if (e != ERR_OK) log_line("mqtt: subscribe failed %d", e); }

static void conn_cb(mqtt_client_t *c, void *arg, mqtt_connection_status_t st) {
    connecting = false;
    if (st == MQTT_CONNECT_ACCEPTED) {
        connected = true; disc_step = 0; next_disc = ms_now() + 300; next_state = ms_now() + 1000;
        last_alarm = NULL; last_zone = 0xFF; last_out = 0xFF;
        char t[96]; snprintf(t, sizeof t, "%s/set/#", base);
        mqtt_subscribe(c, t, 0, sub_cb, NULL);
        pub("status", "online", true);
        log_line("mqtt: connected to %s", cfg.mqtt_host);
    } else {
        connected = false; next_try = ms_now() + (st == MQTT_CONNECT_REFUSED_USERNAME_PASS || st == MQTT_CONNECT_REFUSED_NOT_AUTHORIZED_ ? 60000 : 10000);
        log_line("mqtt: connection ended (%d)", (int)st);
    }
}

static void do_connect(void) {
    static char will_t[96];
    snprintf(will_t, sizeof will_t, "%s/status", base);
    struct mqtt_connect_client_info_t ci;
    memset(&ci, 0, sizeof ci);
    ci.client_id = node; ci.keep_alive = 60;
    ci.client_user = cfg.mqtt_user[0] ? cfg.mqtt_user : NULL;
    ci.client_pass = cfg.mqtt_user[0] ? cfg.mqtt_pass : NULL;
    ci.will_topic = will_t; ci.will_msg = "offline"; ci.will_qos = 0; ci.will_retain = 1;
    connecting = true;
    cyw43_arch_lwip_begin();
    err_t e = mqtt_client_connect(cl, &broker, cfg.mqtt_port, conn_cb, NULL, &ci);
    cyw43_arch_lwip_end();
    if (e != ERR_OK) { connecting = false; next_try = ms_now() + 10000; log_line("mqtt: connect error %d", e); }
}

static void dns_cb(const char *name, const ip_addr_t *ip, void *arg) {
    dns_wait = false;
    if (ip) { broker = *ip; have_ip = true; } else { have_ip = false; next_try = ms_now() + 15000; log_line("mqtt: cannot resolve %s", cfg.mqtt_host); }
}

void mqtt_start(void) {
    mk_names();
    cl = mqtt_client_new();
    if (cl) mqtt_set_inpub_callback(cl, inpub_cb, data_cb, NULL);
}

/* one discovery message */
static bool discovery(int k) {
    char t[140], p[760], dev[160];
    snprintf(dev, sizeof dev, "\"dev\":{\"ids\":[\"robopico_%s\"],\"name\":\"%s\",\"mf\":\"RoboPico\",\"mdl\":\"Pico 2 W\",\"sw\":\"" VERSION "\"}", node, cfg.name);
    const char *comp = "sensor";
    char key[16];
    p[0] = 0;
    const char *av = "\"avty_t\":\"%s/status\"";
    char avs[80]; snprintf(avs, sizeof avs, av, base);
    if (k == 0 || k == 1 || k == 2 || k == 3) {
        static const char *ks[] = { "temp", "hum", "press", "rssi" };
        static const char *nm[] = { "Temperature", "Humidity", "Pressure", "WiFi signal" };
        static const char *un[] = { "\\u00b0C", "%", "hPa", "dBm" };
        static const char *dc[] = { "temperature", "humidity", "pressure", "signal_strength" };
        snprintf(key, sizeof key, "%s", ks[k]);
        snprintf(p, sizeof p, "{\"name\":\"%s\",\"uniq_id\":\"%s_%s\",\"stat_t\":\"%s/state\",\"val_tpl\":\"{{ value_json.%s }}\",\"unit_of_meas\":\"%s\",\"dev_cla\":\"%s\",\"stat_cla\":\"measurement\",%s,%s}",
                 nm[k], node, key, base, ks[k], un[k], dc[k], avs, dev);
    } else if (k == 4) {
        comp = "alarm_control_panel"; strcpy(key, "alarm");
        snprintf(p, sizeof p, "{\"name\":\"Alarm\",\"uniq_id\":\"%s_alarm\",\"stat_t\":\"%s/alarm\",\"cmd_t\":\"%s/set/alarm\",\"cmd_tpl\":\"{{ action }} {{ code }}\",\"code\":\"REMOTE_CODE\",\"sup_feat\":[\"arm_away\",\"arm_home\",\"trigger\"],\"code_arm_required\":true,%s,%s}",
                 node, base, base, avs, dev);
    } else if (k >= 5 && k < 5 + NZONES) {
        int z = k - 5; comp = "binary_sensor"; snprintf(key, sizeof key, "zone%d", z + 1);
        if (cfg.zone_type[z] == 0) { snprintf(p, sizeof p, "%s", ""); }
        else snprintf(p, sizeof p, "{\"name\":\"Zone %d\",\"uniq_id\":\"%s_zone%d\",\"stat_t\":\"%s/alarm/zone/%d\",\"dev_cla\":\"door\",%s,%s}", z + 1, node, z + 1, base, z + 1, avs, dev);
    } else if (k >= 5 + NZONES && k < 5 + NZONES + NOUT) {
        int o = k - 5 - NZONES; comp = "switch"; snprintf(key, sizeof key, "out%d", o + 1);
        snprintf(p, sizeof p, "{\"name\":\"Output %d\",\"uniq_id\":\"%s_out%d\",\"stat_t\":\"%s/out/%d\",\"cmd_t\":\"%s/set/out/%d\",%s,%s}", o + 1, node, o + 1, base, o + 1, base, o + 1, avs, dev);
    } else if (k == 5 + NZONES + NOUT) {
        comp = "event"; strcpy(key, "doorbell");
        snprintf(p, sizeof p, "{\"name\":\"Doorbell\",\"uniq_id\":\"%s_doorbell\",\"stat_t\":\"%s/doorbell\",\"dev_cla\":\"doorbell\",\"event_types\":[\"ring\"],%s,%s}", node, base, avs, dev);
    } else return true;       /* done */
    snprintf(t, sizeof t, "homeassistant/%s/%s/%s/config", comp, node, key);
    cyw43_arch_lwip_begin();
    err_t e = mqtt_publish(cl, t, p, (u16_t)strlen(p), 0, 1, NULL, NULL);
    cyw43_arch_lwip_end();
    return e == ERR_OK;
}

void mqtt_tick(void) {
    uint32_t now = ms_now();
    if (!cl || !cfg.mqtt_host[0] || !wifi_up()) { connected = false; return; }
    if (!connected) {
        if (connecting || dns_wait || (int32_t)(now - next_try) < 0) return;
        if (!have_ip) {
            ip_addr_t a;
            cyw43_arch_lwip_begin();
            err_t e = ipaddr_aton(cfg.mqtt_host, &a) ? ERR_OK : dns_gethostbyname(cfg.mqtt_host, &a, dns_cb, NULL);
            cyw43_arch_lwip_end();
            if (e == ERR_OK) { broker = a; have_ip = true; }
            else if (e == ERR_INPROGRESS) { dns_wait = true; return; }
            else { next_try = now + 15000; return; }
        }
        do_connect();
        return;
    }
    cyw43_arch_lwip_begin(); bool up = mqtt_client_is_connected(cl); cyw43_arch_lwip_end();
    if (!up) { connected = false; have_ip = false; next_try = now + 5000; return; }
    if (disc_step <= 5 + NZONES + NOUT && (int32_t)(now - next_disc) >= 0) {
        if (discovery(disc_step)) disc_step++;
        next_disc = now + 150;
        return;
    }
    /* changes first */
    const char *a = alarm_ha_state();
    if (a != last_alarm) { if (pub("alarm", a, true)) last_alarm = a; return; }
    uint8_t zm = 0; for (int z = 0; z < NZONES; z++) if (zone_open(z)) zm |= (uint8_t)(1u << z);
    if (zm != last_zone) {
        for (int z = 0; z < NZONES; z++) if (last_zone == 0xFF || (((zm ^ last_zone) >> z) & 1))
            { char t[24]; snprintf(t, sizeof t, "alarm/zone/%d", z + 1); pub(t, (zm >> z) & 1 ? "ON" : "OFF", true); }
        last_zone = zm; return;
    }
    uint8_t om = 0; for (int o = 0; o < NOUT; o++) if (out_get(o)) om |= (uint8_t)(1u << o);
    if (om != last_out) {
        for (int o = 0; o < NOUT; o++) { char t[16]; snprintf(t, sizeof t, "out/%d", o + 1); pub(t, (om >> o) & 1 ? "ON" : "OFF", true); }
        last_out = om; return;
    }
    if ((int32_t)(now - next_state) >= 0) {
        next_state = now + 30000;
        const sens_t *s = sensors_get();
        char js[340] = "{";
        { char tb[24]; clock_text(tb, sizeof tb); if (tb[0]) safe_cat(js, sizeof js, "\"time\":\"%s\",", tb); }
        if (s->temp_ok) safe_cat(js, sizeof js, "\"temp\":%.2f,", (double)s->temp);
        if (s->hum_ok) safe_cat(js, sizeof js, "\"hum\":%.1f,", (double)s->hum);
        if (s->press_ok) safe_cat(js, sizeof js, "\"press\":%.1f,", (double)s->press);
        safe_cat(js, sizeof js, "\"rssi\":%d,\"uptime\":%lu,\"alarm\":\"%s\",\"doorbells\":%lu", wifi_rssi(), (unsigned long)(now / 1000), alarm_state_name(), (unsigned long)doorbell_count());
        if (cfg.modem_on) safe_cat(js, sizeof js, ",\"modem_dbm\":%d", modem_signal_dbm());
        safe_cat(js, sizeof js, "}");
        pub("state", js, false);
    }
}
