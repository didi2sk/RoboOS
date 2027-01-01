/*
 * MQTT 3.1.1 client (QoS 0) on lwIP raw TCP - the IoT side of RoboOS.
 *
 * /MQTT.TXT (read on core 0 at boot, written by the 'mqtt' command):
 *   broker 192.168.0.10      host name or address ("off" = no MQTT)
 *   port 1883
 *   user name / pass secret  (optional)
 *   topic roboos/rpi3-3456   base topic (default roboos/<board name>)
 *   interval 60              seconds between sensor messages
 *   discovery on             Home Assistant MQTT discovery
 *
 * Topics (all under the base):
 *   status        "online" / "offline" (retained; offline is the last will)
 *   state         JSON every interval: cpu, temp, hum, press, a0-a3, uptime, ip, time
 *   gpio/<n>      the level after a change (retained)
 *   set/gpio/<n>  <- 1 / 0 / on / off / toggle: the pin becomes an output
 *   set/publish   <- send state now
 *   cmd/...       <- kept for programs (mqttReceive, BASIC MQTTRECV), inbox of 8
 *   camera        a JPEG photo (retained; Home Assistant MQTT camera), 0.105
 *   set/camera    <- take a photo and send it to camera
 *   set/sms       <- 0.164 modem: "+421... text" or {"to":..,"text":..}; set/call <number>; set/hangup; set/answer; set/at AT...
 *                    out: modem (status), modem/call, modem/sms, modem/sms/result, modem/at
 *   set/doorbell  <- simulated doorbell press (0.151; Home Assistant button "Ring (test)")
 *   doorbell      {"event_type":"ring"} when the doorbell button is pressed (Home Assistant event)
 *   radar         ON / OFF from the door radar (retained; Home Assistant binary sensor)
 * Runs on the I/O core (core 1); core 0 calls in with the io lock held.
 */
#include "kernel.h"
#include "sd.h"
#include "lwip/tcp.h"
#include "lwip/dns.h"
#include "lwip/ip_addr.h"

static char broker[64], user[48], pass[64], base[64];
static int port = 1883, interval = 60, discovery = 1, cfg_loaded;

enum { M_OFF, M_WAIT, M_DNS, M_CONNECTING, M_CONNACK, M_UP };
static const char *const mname[] = { "off", "waiting to retry", "looking up the name", "connecting", "logging in", "connected" };
static int st = M_OFF;
static struct tcp_pcb *pcb;
static ip_addr_t baddr;
static u64 retry_at, next_state, last_tx, last_rx;
static u16 pkt_id;
static u32 sent, received;
static const char *why = "";
static u8 rxb[1536];
static int rxn;

#define KEEPALIVE 60

/* 0.179: 'mqtt broker local' = no TCP, the board's client talks to the built-in broker (broker.c) inside the kernel */
void broker_inject(const char *t, const char *p, int pn, int retain);
int  broker_on(void);
static int is_local(void) { return !strcmp(broker, "local"); }

/* ---------------- packets ---------------- */

static u8 txb[1536];
static int txn;

static void b_byte(u8 v) { if (txn < (int)sizeof(txb)) txb[txn++] = v; }
static void b_u16(u16 v) { b_byte((u8)(v >> 8)); b_byte((u8)v); }
static void b_str(const char *s) { int n = (int)strlen(s); b_u16((u16)n); for (int i = 0; i < n; i++) b_byte((u8)s[i]); }
static void b_raw(const char *s, int n) { for (int i = 0; i < n; i++) b_byte((u8)s[i]); }

/* type byte + remaining length in front of txb[5..txn) */
static int finish(u8 type)
{
    int len = txn - 5, k = 0;
    u8 h[5];
    h[k++] = type;
    do { u8 d = (u8)(len % 128); len /= 128; if (len) d |= 0x80; h[k++] = d; } while (len && k < 5);
    int start = 5 - k;
    memcpy(txb + start, h, (size_t)k);
    return start;
}

static int send_packet(u8 type)
{
    if (!pcb) return -1;
    int s = finish(type), n = txn - s;
    if (n > (int)tcp_sndbuf(pcb)) return -2;
    if (tcp_write(pcb, txb + s, (u16)n, TCP_WRITE_FLAG_COPY) != ERR_OK) return -3;
    tcp_output(pcb);
    last_tx = timer_us();
    return 0;
}

static void topic(char *out, int max, const char *sub)
{
    int n = 0;
    for (const char *s = base; *s && n < max - 2; s++) out[n++] = *s;
    out[n++] = '/';
    for (const char *s = sub; *s && n < max - 1; s++) out[n++] = *s;
    out[n] = 0;
}

/* 0.105: one big PUBLISH (a JPEG) sent in pieces as the TCP send buffer empties; nothing else goes out meanwhile */
static const u8 *big_p;
static u32 big_len, big_off;
static int big_on, big_hlen, big_hoff;
static u8 big_h[140];
static volatile int rediscover;

static void big_pump(void)
{
    while (big_on && pcb) {
        const u8 *src; u32 n;
        if (big_hoff < big_hlen) { src = big_h + big_hoff; n = (u32)(big_hlen - big_hoff); }
        else { src = big_p + big_off; n = big_len - big_off; }
        if (!n) { big_on = 0; sent++; break; }
        u32 room = tcp_sndbuf(pcb);
        if (!room || tcp_sndqueuelen(pcb) >= TCP_SND_QUEUELEN - 1) break;
        if (n > room) n = room;
        if (n > TCP_MSS) n = TCP_MSS;
        if (tcp_write(pcb, src, (u16)n, TCP_WRITE_FLAG_COPY) != ERR_OK) break;
        if (big_hoff < big_hlen) big_hoff += (int)n; else big_off += n;
        last_tx = timer_us();
    }
    if (pcb) tcp_output(pcb);
}

static err_t m_sent(void *arg, struct tcp_pcb *tp, u16_t len)
{
    (void)arg; (void)tp; (void)len;
    if (big_on) big_pump();
    return ERR_OK;
}

static int publish_raw(const char *t, const char *payload, int plen, int retain)
{
    if (st != M_UP) return -1;
    if (is_local()) { broker_inject(t, payload, plen, retain); sent++; return 0; }
    if (big_on) return -4;                                /* a photo is going out */
    txn = 5;
    b_str(t);
    b_raw(payload, plen);
    int r = send_packet((u8)(0x30 | (retain ? 1 : 0)));
    if (!r) sent++;
    return r;
}

static int publish(const char *sub, const char *payload, int retain)
{
    char t[128];
    topic(t, sizeof(t), sub);
    return publish_raw(t, payload, (int)strlen(payload), retain);
}

/* ---------------- JSON state ---------------- */

static char js[1024];
static int jn;
static void ja(const char *s) { while (*s && jn < (int)sizeof(js) - 1) js[jn++] = *s++; js[jn] = 0; }
static void jnum(long v) { char d[24]; int k = 0; if (v < 0) { ja("-"); v = -v; } do d[k++] = (char)('0' + v % 10); while (v /= 10); while (k) { char c[2] = { d[--k], 0 }; ja(c); } }
static void jfix(long v100) { if (v100 < 0) { ja("-"); v100 = -v100; } jnum(v100 / 100); ja("."); char c[3] = { (char)('0' + v100 % 100 / 10), (char)('0' + v100 % 10), 0 }; ja(c); }

static void publish_state(void)
{
    struct sensor_values v;
    sensors_read(&v);
    jn = 0;
    ja("{");
    if (v.have & SV_CPU) { ja("\"cpu\":"); jfix(v.cpu_mc / 10); ja(","); }
    if (v.have & SV_TEMP) { ja("\"temp\":"); jfix(v.temp_c100); ja(","); }
    if (v.have & SV_HUM) { ja("\"hum\":"); jfix(v.hum_c100); ja(","); }
    if (v.have & SV_PRESS) { ja("\"press\":"); jfix(v.press_pa); ja(","); }          /* hPa with 2 decimals */
    if (v.have & SV_AIN)
        for (int i = 0; i < 4; i++) { char k[8] = "\"a0\":"; k[2] = (char)('0' + i); ja(k); jnum(v.ain_mv[i]); ja(","); }
    { struct motion_values m;
      if (motion_get(&m) == 0) { ja("\"pitch\":"); jfix(m.pitch_d10 * 10); ja(",\"roll\":"); jfix(m.roll_d10 * 10);
                                 ja(",\"shakes\":"); jnum((long)m.shakes); ja(","); } }
    { struct thermal_values th;
      if (thermal_get(&th) == 0) { ja("\"ir_max\":"); jfix(th.max_c100); ja(",\"ir_min\":"); jfix(th.min_c100);
                                   ja(",\"presence\":"); jnum(th.present); ja(","); } }
    ja("\"uptime\":"); jnum((long)(timer_us() / 1000000));
    ja(",\"ip\":\""); ja(ip_address_str()); ja("\"");
    u64 now = clock_now();
    if (now) { char tb[32]; clock_format(tb, now, 1); ja(",\"time\":\""); ja(tb); ja("\""); }
    ja("}");
    publish("state", js, 0);
}

/* Home Assistant: one retained config message per value, so it shows up by itself */
static void ha_one(const char *key, const char *name, const char *unit, const char *cls)
{
    char t[128], node[40];
    int n = 0;
    for (const char *s = net_name(); *s && n < 39; s++) node[n++] = (*s == '-' || *s == '.') ? '_' : *s;
    node[n] = 0;
    jn = 0;
    ja("homeassistant/sensor/"); ja(node); ja("/"); ja(key); ja("/config");
    memcpy(t, js, (size_t)jn + 1);
    jn = 0;
    ja("{\"name\":\""); ja(name); ja("\",\"state_topic\":\""); ja(base); ja("/state\",\"value_template\":\"{{ value_json.");
    ja(key); ja(" }}\",\"unit_of_measurement\":\""); ja(unit); ja("\",");
    if (cls) { ja("\"device_class\":\""); ja(cls); ja("\",\"state_class\":\"measurement\","); }
    ja("\"unique_id\":\""); ja(node); ja("_"); ja(key); ja("\",\"availability_topic\":\""); ja(base);
    ja("/status\",\"device\":{\"identifiers\":[\""); ja(node); ja("\"],\"name\":\""); ja(net_name());
    ja("\",\"model\":\""); ja(board_name()); ja("\",\"manufacturer\":\"RoboOS\",\"sw_version\":\""); ja(os_version()); ja("\"}}");
    publish_raw(t, js, jn, 1);
}

/* a Bluetooth thermometer (bt.c): <base>/ble/<mac>, and on its first message Home Assistant config */
static void ble_publish(const struct ble_th *b)
{
    char mac[13], sub[24] = "ble/", t[128], node[40];
    const char *h = "0123456789abcdef";
    for (int i = 0; i < 6; i++) { mac[2 * i] = h[b->mac[i] >> 4]; mac[2 * i + 1] = h[b->mac[i] & 15]; }
    mac[12] = 0;
    memcpy(sub + 4, mac, 13);
    jn = 0;
    ja("{\"temp\":"); jfix(b->temp); ja(",\"hum\":"); jfix(b->hum); ja(",\"batt\":"); jnum(b->batt);
    ja(",\"rssi\":"); jnum(b->rssi); ja(",\"name\":\""); ja(b->name); ja("\"}");
    publish(sub, js, 0);
    if (!b->first || !discovery) return;
    int n = 0;
    for (const char *s = net_name(); *s && n < 39; s++) node[n++] = (*s == '-' || *s == '.') ? '_' : *s;
    node[n] = 0;
    static const char *const key[3] = { "temp", "hum", "batt" }, *const unit[3] = { "\\u00b0C", "%", "%" },
                      *const cls[3] = { "temperature", "humidity", "battery" };
    for (int k = 0; k < 3; k++) {
        char st[96];
        topic(st, sizeof(st), sub);
        jn = 0;
        ja("homeassistant/sensor/ble_"); ja(mac); ja("/"); ja(key[k]); ja("/config");
        memcpy(t, js, (size_t)jn + 1);
        jn = 0;
        ja("{\"name\":\""); ja(cls[k]); ja("\",\"state_topic\":\""); ja(st); ja("\",\"value_template\":\"{{ value_json.");
        ja(key[k]); ja(" }}\",\"unit_of_measurement\":\""); ja(unit[k]); ja("\",\"device_class\":\""); ja(cls[k]);
        ja("\",\"state_class\":\"measurement\",\"unique_id\":\"ble_"); ja(mac); ja("_"); ja(key[k]);
        ja("\",\"device\":{\"identifiers\":[\"ble_"); ja(mac); ja("\"],\"name\":\""); ja(b->name[0] ? b->name : mac);
        ja("\",\"model\":\"BLE thermometer (ATC/pvvx)\",\"via_device\":\""); ja(node); ja("\"}}");
        publish_raw(t, js, jn, 1);
    }
}

/* 0.105: the camera, a "take photo" button and the doorbell event for Home Assistant */
static void ha_dev(const char *node)
{
    ja(",\"availability_topic\":\""); ja(base);
    ja("/status\",\"device\":{\"identifiers\":[\""); ja(node); ja("\"],\"name\":\""); ja(net_name());
    ja("\",\"model\":\""); ja(board_name()); ja("\",\"manufacturer\":\"RoboOS\",\"sw_version\":\""); ja(os_version()); ja("\"}}");
}
static void ha_camera(void)
{
    char t[128], node[40];
    int n = 0;
    for (const char *s = net_name(); *s && n < 39; s++) node[n++] = (*s == '-' || *s == '.') ? '_' : *s;
    node[n] = 0;
    int cam = camera_present() || doorbell_enabled(), bell = doorbell_enabled();
    static const char *const comp[5] = { "camera", "button", "event", "binary_sensor", "button" };
    cam |= doorbell_radar() != 0;
    for (int k = 0; k < 5; k++) {
        int want = k < 2 ? cam : k == 2 || k == 4 ? bell : doorbell_radar() != 0;
        jn = 0;
        ja("homeassistant/"); ja(comp[k]); ja("/"); ja(node); ja(k == 0 ? "/camera" : k == 1 ? "/photo" : k == 2 ? "/doorbell" : k == 3 ? "/radar" : "/ring"); ja("/config");
        memcpy(t, js, (size_t)jn + 1);
        jn = 0;
        if (want) {
            if (k == 0) { ja("{\"name\":\"Camera\",\"topic\":\""); ja(base); ja("/camera\",\"unique_id\":\""); ja(node); ja("_camera\""); }
            if (k == 1) { ja("{\"name\":\"Take photo\",\"command_topic\":\""); ja(base); ja("/set/camera\",\"icon\":\"mdi:camera\",\"unique_id\":\""); ja(node); ja("_photo\""); }
            if (k == 4) { ja("{\"name\":\"Ring (test)\",\"command_topic\":\""); ja(base); ja("/set/doorbell\",\"icon\":\"mdi:doorbell\",\"unique_id\":\""); ja(node); ja("_ring\""); }
            if (k == 3) { ja("{\"name\":\"Someone at the door\",\"state_topic\":\""); ja(base); ja("/radar\",\"device_class\":\"occupancy\",\"unique_id\":\""); ja(node); ja("_radar\""); }
            if (k == 2) { ja("{\"name\":\"Doorbell\",\"state_topic\":\""); ja(base); ja("/doorbell\",\"event_types\":[\"ring\"],\"device_class\":\"doorbell\",\"unique_id\":\""); ja(node); ja("_doorbell\""); }
            ha_dev(node);
        }
        publish_raw(t, js, jn, 1);                        /* empty = remove it from Home Assistant */
    }
}

/* 0.120: the alarm - alarm_control_panel (arm away / home, disarm, trigger with the code), an event entity
 * (alarm / entry, with the photo name) and one binary_sensor per zone (door / window / motion / tamper) */
static int ha_al;                                         /* 0 idle, 1.. the next discovery message */
static void ha_alarm(void) { ha_al = 1; }

/* 0.153: the door lock - a lock entity (UNLOCK = open for a few seconds), an event entity (granted / denied /
 * button / forced / held, with who) and the door contact */
static void ha_lock(void)
{
    char t[128], node[40];
    int n = 0;
    for (const char *s = net_name(); *s && n < 39; s++) node[n++] = (*s == '-' || *s == '.') ? '_' : *s;
    node[n] = 0;
    static const char *const comp[3] = { "lock", "event", "binary_sensor" };
    for (int k = 0; k < 3; k++) {
        int want = k < 2 ? lock_enabled() : lock_enabled() && lock_has_sensor();
        jn = 0;
        ja("homeassistant/"); ja(comp[k]); ja("/"); ja(node); ja(k == 0 ? "/lock" : k == 1 ? "/lock_event" : "/lock_door"); ja("/config");
        memcpy(t, js, (size_t)jn + 1);
        jn = 0;
        if (want) {
            if (k == 0) { ja("{\"name\":\"Door lock\",\"state_topic\":\""); ja(base); ja("/lock\",\"command_topic\":\""); ja(base);
                          ja("/set/lock\",\"payload_unlock\":\"UNLOCK\",\"payload_lock\":\"LOCK\",\"unique_id\":\""); ja(node); ja("_lock\""); }
            if (k == 1) { ja("{\"name\":\"Door access\",\"state_topic\":\""); ja(base);
                          ja("/lock/event\",\"event_types\":[\"granted\",\"denied\",\"button\",\"forced\",\"held\"],\"icon\":\"mdi:door\",\"unique_id\":\""); ja(node); ja("_lock_event\""); }
            if (k == 2) { ja("{\"name\":\"Door\",\"state_topic\":\""); ja(base); ja("/lock/door\",\"device_class\":\"door\",\"unique_id\":\""); ja(node); ja("_lock_door\""); }
            ha_dev(node);
        }
        publish_raw(t, js, jn, 1);
    }
    lock_mqtt_resend();
}
/* 0.155: PWM outputs as dimmable lights (the pin's label from the pins page is the name) */
static void ha_pwm(void)
{
    static const int pp[4] = { 12, 13, 18, 19 };
    char t[128], node[40], ps[4];
    int n = 0;
    for (const char *s = net_name(); *s && n < 39; s++) node[n++] = (*s == '-' || *s == '.') ? '_' : *s;
    node[n] = 0;
    for (int k = 0; k < 4; k++) {
        ps[0] = (char)('0' + pp[k] / 10); ps[1] = (char)('0' + pp[k] % 10); ps[2] = 0;
        jn = 0;
        ja("homeassistant/light/"); ja(node); ja("/pwm"); ja(ps); ja("/config");
        memcpy(t, js, (size_t)jn + 1);
        jn = 0;
        if (pwm_configured(pp[k])) {
            const char *lb = pins_label(pp[k]);
            ja("{\"name\":\""); if (lb[0]) ja(lb); else { ja("PWM GPIO"); ja(ps); }
            ja("\",\"command_topic\":\""); ja(base); ja("/set/pwm/"); ja(ps);
            ja("\",\"payload_on\":\"ON\",\"payload_off\":\"OFF\",\"state_topic\":\""); ja(base); ja("/pwm/"); ja(ps);
            ja("/state\",\"brightness_command_topic\":\""); ja(base); ja("/set/pwm/"); ja(ps);
            ja("\",\"brightness_state_topic\":\""); ja(base); ja("/pwm/"); ja(ps);
            ja("\",\"brightness_scale\":100,\"on_command_type\":\"brightness\",\"unique_id\":\""); ja(node); ja("_pwm"); ja(ps); ja("\"");
            ha_dev(node);
        }
        publish_raw(t, js, jn, 1);
    }
    pwm_mqtt_resend();
}

/* 0.195: the Ambilight as a dimmable light (on / off and brightness of the colours sent to WLED) */
static void ha_ambient(void)
{
    char t[128], node[40];
    int n = 0;
    for (const char *s = net_name(); *s && n < 39; s++) node[n++] = (*s == '-' || *s == '.') ? '_' : *s;
    node[n] = 0;
    jn = 0;
    ja("homeassistant/light/"); ja(node); ja("/ambient/config");
    memcpy(t, js, (size_t)jn + 1);
    jn = 0;
    ja("{\"name\":\"Ambilight\",\"command_topic\":\""); ja(base); ja("/set/ambient\",\"payload_on\":\"ON\",\"payload_off\":\"OFF\",\"state_topic\":\""); ja(base);
    ja("/ambient/state\",\"brightness_command_topic\":\""); ja(base); ja("/set/ambient/brightness\",\"brightness_state_topic\":\""); ja(base);
    ja("/ambient/brightness\",\"brightness_scale\":100,\"on_command_type\":\"first\",\"unique_id\":\""); ja(node); ja("_ambient\"");
    ha_dev(node);
    publish_raw(t, js, jn, 1);
    ambient_mqtt_resend();
}

/* 0.158: the LTE modem's GPS as a device tracker (latitude / longitude from the attributes of <base>/gps) */
static void ha_gps(void)
{
    char t[128], node[40];
    int n = 0;
    for (const char *s = net_name(); *s && n < 39; s++) node[n++] = (*s == '-' || *s == '.') ? '_' : *s;
    node[n] = 0;
    jn = 0;
    ja("homeassistant/device_tracker/"); ja(node); ja("/gps/config");
    memcpy(t, js, (size_t)jn + 1);
    jn = 0;
    if (modem_gps_on()) {
        ja("{\"name\":\"Position\",\"json_attributes_topic\":\""); ja(base); ja("/gps\",\"source_type\":\"gps\",\"icon\":\"mdi:crosshairs-gps\",\"unique_id\":\""); ja(node); ja("_gps\"");
        ha_dev(node);
    }
    publish_raw(t, js, jn, 1);
    modem_gps_resend();
}

/* 0.164 the modem in Home Assistant: signal, operator, call state, SMS event, answer / hang up buttons */
static void ha_modem(void)
{
    static const struct { const char *comp, *key, *name; } ent[] = {
        { "sensor", "modem_signal", "Modem signal" }, { "sensor", "modem_operator", "Modem operator" },
        { "sensor", "modem_call", "Modem call" }, { "event", "modem_sms", "Modem SMS" },
        { "button", "modem_answer", "Modem answer call" }, { "button", "modem_hangup", "Modem hang up" } };
    char t[128], node[40];
    int n = 0, on = modem_mqtt_on();
    for (const char *s = net_name(); *s && n < 39; s++) node[n++] = (*s == '-' || *s == '.') ? '_' : *s;
    node[n] = 0;
    for (int k = 0; k < 6; k++) {
        jn = 0;
        ja("homeassistant/"); ja(ent[k].comp); ja("/"); ja(node); ja("/"); ja(ent[k].key); ja("/config");
        memcpy(t, js, (size_t)jn + 1);
        jn = 0;
        if (on) {
            ja("{\"name\":\""); ja(ent[k].name); ja("\",\"unique_id\":\""); ja(node); ja("_"); ja(ent[k].key); ja("\",");
            if (k == 0) { ja("\"state_topic\":\""); ja(base); ja("/modem\",\"value_template\":\"{{ value_json.signal_dbm }}\",\"unit_of_measurement\":\"dBm\",\"device_class\":\"signal_strength\",\"state_class\":\"measurement\""); }
            if (k == 1) { ja("\"state_topic\":\""); ja(base); ja("/modem\",\"value_template\":\"{{ value_json.operator }}\",\"icon\":\"mdi:sim\",\"json_attributes_topic\":\""); ja(base); ja("/modem\""); }
            if (k == 2) { ja("\"state_topic\":\""); ja(base); ja("/modem/call\",\"value_template\":\"{{ value_json.state }}\",\"icon\":\"mdi:phone\",\"json_attributes_topic\":\""); ja(base); ja("/modem/call\""); }
            if (k == 3) { ja("\"state_topic\":\""); ja(base); ja("/modem/sms\",\"event_types\":[\"received\"],\"icon\":\"mdi:message-text\""); }
            if (k == 4) { ja("\"command_topic\":\""); ja(base); ja("/set/answer\",\"payload_press\":\"1\",\"icon\":\"mdi:phone-in-talk\""); }
            if (k == 5) { ja("\"command_topic\":\""); ja(base); ja("/set/hangup\",\"payload_press\":\"1\",\"icon\":\"mdi:phone-hangup\""); }
            ha_dev(node);
        }
        publish_raw(t, js, jn, 1);
    }
    modem_mqtt_resend();
}

static void ha_alarm_step(void)
{
    char t[128], node[40], nm[24];
    int n = 0;
    for (const char *s = net_name(); *s && n < 39; s++) node[n++] = (*s == '-' || *s == '.') ? '_' : *s;
    node[n] = 0;
    int want = alarm_enabled();
    static u32 had, now;                                  /* zone pins announced before / now */
    static char names[28][24];
    static int types[28];
    if (ha_al <= 2) {
        int k = ha_al - 1;
        jn = 0; ja("homeassistant/"); ja(k ? "event/" : "alarm_control_panel/"); ja(node); ja(k ? "/alarm_event/config" : "/alarm/config");
        memcpy(t, js, (size_t)jn + 1);
        jn = 0;
        if (want && !k) {
            ja("{\"name\":\"Alarm\",\"state_topic\":\""); ja(base); ja("/alarm\",\"command_topic\":\""); ja(base);
            ja("/set/alarm\",\"command_template\":\"{\\\"action\\\":\\\"{{action}}\\\",\\\"code\\\":\\\"{{code}}\\\"}\",");
            ja("\"code\":\"REMOTE_CODE\",\"code_arm_required\":true,\"code_disarm_required\":true,\"code_trigger_required\":false,");
            ja("\"supported_features\":[\"arm_home\",\"arm_away\",\"trigger\"],\"json_attributes_topic\":\""); ja(base);
            ja("/alarm/attr\",\"unique_id\":\""); ja(node); ja("_alarm\"");
            ha_dev(node);
        } else if (want) {
            ja("{\"name\":\"Alarm event\",\"state_topic\":\""); ja(base); ja("/alarm/event\",\"event_types\":[\"alarm\",\"entry\"],\"icon\":\"mdi:shield-alert\",\"unique_id\":\""); ja(node); ja("_alarm_event\"");
            ha_dev(node);
        }
        publish_raw(t, js, jn, 1);
        if (++ha_al == 3) {                               /* the zones as they are now */
            now = 0;
            for (int i = 0; i < 16; i++) { int ty = 0, p = alarm_zone_info(i, &ty, nm, sizeof(nm)); if (p < 2 || p > 27) continue;
                                           now |= 1u << p; types[p] = ty; memcpy(names[p], nm, sizeof(nm)); }
        }
        return;
    }
    int p = ha_al - 1;                                    /* ha_al 3..28 = GPIO 2..27 */
    while (p <= 27 && !((now | had) & (1u << p))) p++;
    if (p > 27) { had = now; ha_al = 0; return; }
    ha_al = p + 2;
    char ps[3] = { 0 }; if (p >= 10) { ps[0] = (char)('0' + p / 10); ps[1] = (char)('0' + p % 10); } else ps[0] = (char)('0' + p);
    jn = 0; ja("homeassistant/binary_sensor/"); ja(node); ja("/alarm_zone"); ja(ps); ja("/config");
    memcpy(t, js, (size_t)jn + 1);
    jn = 0;
    if (now & (1u << p)) {
        static const char *const cls[4] = { "window", "door", "motion", "tamper" };
        ja("{\"name\":\""); ja(names[p]); ja("\",\"state_topic\":\""); ja(base); ja("/alarm/zone/"); ja(ps);
        ja("\",\"device_class\":\""); ja(cls[types[p] & 3]); ja("\",\"unique_id\":\""); ja(node); ja("_zone"); ja(ps); ja("\"");
        ha_dev(node);
    }
    publish_raw(t, js, jn, 1);
}

static void ha_discovery(void)
{
    int h = sensors_have();
    ha_camera();
    ha_alarm();
    ha_lock();
    ha_pwm();
    ha_ambient();
    ha_gps();
    ha_modem();
    alarm_mqtt_resend();
    ha_one("cpu", "CPU temperature", "\\u00b0C", "temperature");
    if (h & 1) ha_one("temp", "Temperature", "\\u00b0C", "temperature");
    if (h & 2) ha_one("hum", "Humidity", "%", "humidity");
    if (h & 1) ha_one("press", "Pressure", "hPa", "pressure");
    if (h & 4) { ha_one("a0", "A0", "mV", "voltage"); ha_one("a1", "A1", "mV", "voltage"); ha_one("a2", "A2", "mV", "voltage"); ha_one("a3", "A3", "mV", "voltage"); }
}

/* ---------------- inbox for programs (cmd/...) ---------------- */

#define INBOX 8
static struct { char topic[64]; char payload[128]; int plen; } inbox[INBOX];
static int ih, it;

static void incoming(const char *t, int tl, const char *p, int pl)
{
    char sub[96];
    int bl = (int)strlen(base);
    if (tl <= bl + 1 || memcmp_n(t, base, (size_t)bl) || t[bl] != '/') return;
    int sl = tl - bl - 1;
    if (sl > (int)sizeof(sub) - 1) sl = (int)sizeof(sub) - 1;
    memcpy(sub, t + bl + 1, (size_t)sl);
    sub[sl] = 0;
    received++;
    if (!strncmp(sub, "set/gpio/", 9)) {
        int pin = 0, k = 9;
        while (sub[k] >= '0' && sub[k] <= '9') pin = pin * 10 + (sub[k++] - '0');
        if (sub[k] || k == 9 || pin > 27) return;
        char v[8] = { 0 };
        int n = pl < 7 ? pl : 7;
        for (int i = 0; i < n; i++) v[i] = (char)(p[i] | 0x20);
        int on = !strcmp(v, "1") || !strcmp(v, "on") || !strcmp(v, "true") || !strcmp(v, "high");
        int off = !strcmp(v, "0") || !strcmp(v, "off") || !strcmp(v, "false") || !strcmp(v, "low");
        if (!strcmp(v, "toggle")) { gpio_func(pin, 1); gpio_set(pin, !gpio_get(pin)); }
        else if (on || off) { gpio_func(pin, 1); gpio_set(pin, on); }
        else return;
        char gt[16] = "gpio/";
        int gn = 5;
        if (pin >= 10) gt[gn++] = (char)('0' + pin / 10);
        gt[gn++] = (char)('0' + pin % 10);
        gt[gn] = 0;
        publish(gt, gpio_get(pin) ? "1" : "0", 1);
        return;
    }
    if (!strncmp(sub, "set/pwm/", 8)) {                   /* 0.155: 0-100 / ON / OFF */
        int pin = 0, k = 8;
        while (sub[k] >= '0' && sub[k] <= '9' && pin < 100) pin = pin * 10 + (sub[k++] - '0');
        if (!sub[k] && k > 8) pwm_mqtt_cmd(pin, p, pl);
        return;
    }
    if (!strcmp(sub, "set/ambient")) { ambient_mqtt_cmd(0, p, pl); return; }                 /* 0.195 Ambilight: ON / OFF */
    if (!strcmp(sub, "set/ambient/brightness")) { ambient_mqtt_cmd(1, p, pl); return; }    /* 0-100 */
    if (!strncmp(sub, "set/pca/", 8)) {                   /* 0.178: PCA9685 channel: 0-100 / ON / OFF / angle:90 / us:1500 */
        int ch = 0, k = 8;
        while (sub[k] >= '0' && sub[k] <= '9' && ch < 100) ch = ch * 10 + (sub[k++] - '0');
        if (!sub[k] && k > 8) pca_mqtt_cmd(ch, p, pl);
        return;
    }
    if (!strcmp(sub, "set/publish")) { publish_state(); return; }
    if (!strcmp(sub, "set/camera")) { camera_mqtt_request(); return; }
    if (!strcmp(sub, "set/doorbell")) { doorbell_ring_request(); return; }        /* 0.151: simulated press */
    if (!strcmp(sub, "set/lock")) { if ((pl >= 6 && !memcmp_n(p, "UNLOCK", 6)) || (pl >= 4 && !memcmp_n(p, "OPEN", 4))) lock_open_request("Home Assistant / MQTT"); return; }   /* 0.153 */
    if (!strcmp(sub, "set/alarm")) { alarm_mqtt_cmd(p, pl); return; }             /* Home Assistant alarm panel */            /* core 0 takes the photo */
    if (!strcmp(sub, "set/sms") || !strcmp(sub, "set/call") || !strcmp(sub, "set/hangup") || !strcmp(sub, "set/answer") || !strcmp(sub, "set/at")) {
        modem_mqtt_cmd(sub + 4, p, pl); return;            /* 0.164 the GSM / LTE modem */
    }
    if (!strcmp(sub, "set/radio")) { radio_net(p, pl); return; }                  /* 104.4 / up / down / off / vol 8 */
    if (!strcmp(sub, "set/display")) { display_net(-1, p, pl); return; }        /* the whole screen, \n = next row */
    if (!strncmp(sub, "set/display/", 12)) {                                     /* one row: set/display/<1..10> */
        int r = 0, k = 12;
        while (sub[k] >= '0' && sub[k] <= '9' && k < 14) r = r * 10 + (sub[k++] - '0');
        if (r >= 1 && r <= 10 && !sub[k] && k > 12) display_net(r - 1, p, pl);
        return;
    }
    if (!strncmp(sub, "cmd/", 4) || !strcmp(sub, "cmd")) {
        int nx = (ih + 1) % INBOX;
        if (nx == it) return;                             /* full: dropped */
        int n = 0;
        for (const char *s = sub; *s && n < 63; s++) inbox[ih].topic[n++] = *s;
        inbox[ih].topic[n] = 0;
        n = pl < 127 ? pl : 127;
        memcpy(inbox[ih].payload, p, (size_t)n);
        inbox[ih].payload[n] = 0;
        inbox[ih].plen = n;
        ih = nx;
    }
}

/* ---------------- connection ---------------- */

static void drop(const char *reason, int abort)
{
    if (pcb) {
        tcp_arg(pcb, 0); tcp_recv(pcb, 0); tcp_err(pcb, 0); tcp_sent(pcb, 0);
        if (abort) tcp_abort(pcb); else if (tcp_close(pcb) != ERR_OK) tcp_abort(pcb);
        pcb = 0;
    }
    if (st == M_UP) { con_color(COL_YELLOW); kprintf("\n[MQTT] disconnected: %s\n", reason); con_color(COL_DEFAULT); }
    big_on = 0;
    why = reason;
    st = broker[0] ? M_WAIT : M_OFF;
    retry_at = timer_us() + 10000000ULL;
    rxn = 0;
}

static void got_packet(u8 type, const u8 *p, int len)
{
    last_rx = timer_us();
    switch (type >> 4) {
    case 2:                                               /* CONNACK */
        if (len >= 2 && p[1] == 0) {
            st = M_UP;
            why = "";
            /* online, the subscriptions, Home Assistant, a first state */
            publish("status", "online", 1);
            char t[128];
            txn = 5;
            b_u16(++pkt_id);
            topic(t, sizeof(t), "set/#"); b_str(t); b_byte(0);
            topic(t, sizeof(t), "cmd/#"); b_str(t); b_byte(0);
            send_packet(0x82);
            if (discovery) ha_discovery();
            next_state = timer_us();
            con_color(COL_CYAN); kprintf("\n[MQTT] connected to %s, topic %s/...\n", broker, base); con_color(COL_DEFAULT);
        } else {
            static const char *const rc[] = { "", "bad protocol", "client id refused", "broker unavailable", "bad user name or password", "not authorized" };
            drop(len >= 2 && p[1] < 6 ? rc[p[1]] : "refused", 0);
            if (len >= 2 && (p[1] == 4 || p[1] == 5))
                retry_at = timer_us() + 60000000ULL;      /* wrong login: do not hammer the broker */
        }
        break;
    case 3: {                                             /* PUBLISH */
        if (len < 2) break;
        int tl = p[0] << 8 | p[1];
        int off = 2 + tl + (((type >> 1) & 3) ? 2 : 0);   /* QoS 1/2 carry a packet id */
        if (off > len) break;
        incoming((const char *)p + 2, tl, (const char *)p + off, len - off);
        break;
    }
    default:                                              /* SUBACK, PINGRESP, ... */
        break;
    }
}

static err_t m_recv(void *arg, struct tcp_pcb *tp, struct pbuf *pb, err_t err)
{
    (void)arg; (void)err;
    if (!pb) { drop("the broker closed the connection", 0); return ERR_OK; }
    int n = pb->tot_len;
    if (rxn + n > (int)sizeof(rxb)) { pbuf_free(pb); tcp_recved(tp, (u16)n); drop("message too long", 1); return ERR_ABRT; }
    pbuf_copy_partial(pb, rxb + rxn, (u16)n, 0);
    rxn += n;
    tcp_recved(tp, (u16)n);
    pbuf_free(pb);
    /* whole packets out of the buffer */
    for (;;) {
        if (rxn < 2) break;
        int len = 0, mul = 1, k = 1;
        while (k < rxn && k < 5) { len += (rxb[k] & 0x7F) * mul; mul *= 128; if (!(rxb[k++] & 0x80)) break; }
        if (k >= rxn && (rxb[k - 1] & 0x80)) break;
        if (k + len > rxn) break;
        got_packet(rxb[0], rxb + k, len);
        if (!pcb) return ERR_OK;
        memmove(rxb, rxb + k + len, (size_t)(rxn - k - len));
        rxn -= k + len;
    }
    return ERR_OK;
}

static void m_err(void *arg, err_t err)
{
    (void)arg; (void)err;
    pcb = 0;                                              /* lwIP freed it */
    drop("connection error", 0);
}

static err_t m_connected(void *arg, struct tcp_pcb *tp, err_t err)
{
    (void)arg; (void)tp;
    if (err != ERR_OK) { drop("cannot connect", 0); return ERR_OK; }
    char will[128], id[64];
    topic(will, sizeof(will), "status");
    int n = 0;
    const char *pre = "roboos-";
    while (*pre) id[n++] = *pre++;
    for (const char *s = net_name(); *s && n < 63; s++) id[n++] = *s;
    id[n] = 0;
    txn = 5;
    b_str("MQTT");
    b_byte(4);                                            /* 3.1.1 */
    b_byte((u8)(0x02 | 0x04 | 0x20 | (user[0] ? 0x80 : 0) | (pass[0] ? 0x40 : 0)));   /* clean, will (retained) */
    b_u16(KEEPALIVE);
    b_str(id);
    b_str(will);
    b_str("offline");
    if (user[0]) b_str(user);
    if (pass[0]) b_str(pass);
    st = M_CONNACK;
    last_rx = timer_us();
    if (send_packet(0x10)) drop("cannot send CONNECT", 1);
    return pcb ? ERR_OK : ERR_ABRT;
}

static void connect_to(const ip_addr_t *a)
{
    pcb = tcp_new();
    if (!pcb) { drop("no memory", 0); return; }
    tcp_arg(pcb, 0);
    tcp_recv(pcb, m_recv);
    tcp_sent(pcb, m_sent);
    tcp_err(pcb, m_err);
    st = M_CONNECTING;
    last_rx = timer_us();
    if (tcp_connect(pcb, a, (u16)port, m_connected) != ERR_OK) drop("cannot connect", 1);
}

static void m_dns(const char *name, const ip_addr_t *a, void *arg)
{
    (void)name; (void)arg;
    if (st != M_DNS) return;
    if (!a) { drop("broker name not found", 0); return; }
    ip_addr_copy(baddr, *a);
    connect_to(&baddr);
}

/* from ip_poll (core 1): connect, keep alive, send the state */
void mqtt_poll(int have_ip)
{
    u64 now = timer_us();
    if (st == M_OFF) return;
    if (!have_ip && !is_local()) { if (st != M_WAIT) drop("no network", 1); return; }
    switch (st) {
    case M_WAIT:
        if (now < retry_at) return;
        if (is_local()) {                                   /* the built-in broker: no socket */
            if (!broker_on()) return;
            st = M_UP; why = ""; last_rx = now;
            publish("status", "online", 1);
            if (discovery) ha_discovery();
            next_state = now;
            con_color(COL_CYAN); kprintf("\n[MQTT] using the built-in broker, topic %s/...\n", base); con_color(COL_DEFAULT);
            return;
        }
        st = M_DNS;
        last_rx = now;
        {
            err_t e = dns_gethostbyname(broker, &baddr, m_dns, 0);
            if (e == ERR_OK) connect_to(&baddr);
            else if (e != ERR_INPROGRESS) drop("broker name not found", 0);
        }
        return;
    case M_DNS: case M_CONNECTING: case M_CONNACK:
        if (now - last_rx > 15000000ULL) drop("no answer from the broker", 1);
        return;
    case M_UP:
        if (is_local()) { if (!broker_on()) { drop("the built-in broker was switched off", 0); return; } }
        else if (now - last_rx > (KEEPALIVE + KEEPALIVE / 2) * 1000000ULL) { drop("broker silent (keep-alive)", 1); return; }
        if (big_on) { big_pump(); return; }               /* the photo first */
        if (rediscover) { rediscover = 0; if (discovery) { ha_camera(); ha_alarm(); ha_lock(); ha_pwm(); ha_ambient(); ha_gps(); ha_modem(); } alarm_mqtt_resend(); lock_mqtt_resend(); pwm_mqtt_resend(); }
        if (pcb && now - last_tx > (KEEPALIVE / 2) * 1000000ULL) { txn = 5; send_packet(0xC0); }   /* PINGREQ */
        if (interval > 0 && now >= next_state) { publish_state(); next_state = now + (u64)interval * 1000000; }
        { struct ble_th b; if (bt_ble_next(&b)) ble_publish(&b); }   /* Bluetooth thermometers, one per poll */
        if (pcb ? tcp_sndbuf(pcb) > 1500 : is_local()) {                            /* the alarm: discovery, state, zones, events */
            if (ha_al) ha_alarm_step();
            else { static char ap[600]; char as[32]; int rt = 0;
                   if (alarm_mqtt_next(as, sizeof(as), ap, sizeof(ap), &rt)) publish(as, ap, rt);
                   else if (lock_mqtt_next(as, sizeof(as), ap, sizeof(ap), &rt)) publish(as, ap, rt);
                   else if (pwm_mqtt_next(as, sizeof(as), ap, sizeof(ap), &rt)) publish(as, ap, rt);
                   else if (pca_mqtt_next(as, sizeof(as), ap, sizeof(ap))) publish(as, ap, 1);
                   else if (ambient_mqtt_next(as, sizeof(as), ap, sizeof(ap))) publish(as, ap, 1);
                   else if (modem_gps_mqtt_next(as, sizeof(as), ap, sizeof(ap), &rt)) publish(as, ap, rt);
                   else if (modem_mqtt_next(as, sizeof(as), ap, sizeof(ap), &rt)) publish(as, ap, rt); }
        }
        return;
    }
}

/* ---------------- configuration ---------------- */

static void default_base(void)
{
    int n = 0;
    for (const char *s = "roboos/"; *s; s++) base[n++] = *s;
    for (const char *s = net_name(); *s && n < 63; s++) base[n++] = *s;
    base[n] = 0;
}

static void scopy(char *d, const char *s, int max) { int i = 0; for (; s[i] && i < max - 1; i++) d[i] = s[i]; d[i] = 0; }

/* core 0, at boot */
void mqtt_prepare(void)
{
    struct fat_file f;
    char b[512];
    cfg_loaded = 1;
    default_base();
    if (!fat_mounted() || fat_open("/MQTT.TXT", &f) || f.is_dir) return;
    int n = fat_read(&f, b, sizeof(b) - 1);
    if (n <= 0) return;
    b[n] = 0;
    for (char *l = b; l && *l; ) {
        char *e = strchr(l, '\n');
        if (e) *e = 0;
        int k = (int)strlen(l);
        while (k && (l[k - 1] == '\r' || l[k - 1] == ' ')) l[--k] = 0;
        char *v = strchr(l, ' ');
        if (v) { *v++ = 0; while (*v == ' ') v++; }
        if (v) {
            u64 num = 0;
            if (!strcmp(l, "broker")) scopy(broker, strcmp(v, "off") ? v : "", sizeof(broker));
            else if (!strcmp(l, "port") && parse_num(v, &num)) port = (int)num;
            else if (!strcmp(l, "user")) scopy(user, v, sizeof(user));
            else if (!strcmp(l, "pass")) scopy(pass, v, sizeof(pass));
            else if (!strcmp(l, "topic")) scopy(base, v, sizeof(base));
            else if (!strcmp(l, "interval") && parse_num(v, &num)) interval = (int)num;
            else if (!strcmp(l, "discovery")) discovery = !strcmp(v, "on");
        }
        l = e ? e + 1 : 0;
    }
    if (broker[0]) { st = M_WAIT; retry_at = 0; }
}

static void save(void)
{
    char b[400];
    int n = 0;
#define ADD(s) do { const char *q_ = (s); while (*q_ && n < 390) b[n++] = *q_++; } while (0)
    char num[12];
    ADD("broker "); ADD(broker[0] ? broker : "off"); ADD("\r\nport ");
    { int k = 0, v = port; char d[8]; do d[k++] = (char)('0' + v % 10); while (v /= 10); int j = 0; while (k) num[j++] = d[--k]; num[j] = 0; } ADD(num);
    if (user[0]) { ADD("\r\nuser "); ADD(user); }
    if (pass[0]) { ADD("\r\npass "); ADD(pass); }
    ADD("\r\ntopic "); ADD(base);
    ADD("\r\ninterval ");
    { int k = 0, v = interval; char d[8]; do d[k++] = (char)('0' + v % 10); while (v /= 10); int j = 0; while (k) num[j++] = d[--k]; num[j] = 0; } ADD(num);
    ADD("\r\ndiscovery "); ADD(discovery ? "on" : "off"); ADD("\r\n");
#undef ADD
    if (!fat_mounted() || fat_write_file("/MQTT.TXT", b, (u32)n)) kprintf("(not saved: no SD card or write error)\n");
}

/* ---------------- for programs, BASIC and the shell (core 0, io lock taken here) ---------------- */

int mqtt_connected(void) { return st == M_UP; }
int mqtt_is_local(void) { return st == M_UP && is_local(); }
void mqtt_local_in(const char *t, int tl, const char *p, int pl) { incoming(t, tl, p, pl); }

/* core 0: a JPEG to <base>/camera (retained). The buffer must stay until mqtt_photo_busy() is 0.
 * 0 = sending, -1 not connected, -2 the last photo is still going out */
int mqtt_send_photo(const u8 *jpg, u32 len)
{
    io_lock();
    if (st != M_UP || !pcb) { io_unlock(); return -1; }
    if (big_on) { io_unlock(); return -2; }
    char t[128];
    topic(t, sizeof(t), "camera");
    int tl = (int)strlen(t), k = 0;
    u32 rem = 2 + (u32)tl + len;
    big_h[k++] = 0x31;                                    /* PUBLISH, QoS 0, retained */
    do { u8 d = (u8)(rem % 128); rem /= 128; if (rem) d |= 0x80; big_h[k++] = d; } while (rem);
    big_h[k++] = (u8)(tl >> 8); big_h[k++] = (u8)tl;
    memcpy(big_h + k, t, (size_t)tl); k += tl;
    big_hlen = k; big_hoff = 0;
    big_p = jpg; big_len = len; big_off = 0;
    big_on = 1;
    big_pump();
    io_unlock();
    return 0;
}
int mqtt_photo_busy(void) { return big_on; }
void mqtt_rediscover(void) { rediscover = 1; }

/* topic: relative to the base, or absolute when it starts with '/' */
int mqtt_publish(const char *t, const char *payload, int len, int retain)
{
    char full[128];
    if (t[0] == '/') scopy(full, t + 1, sizeof(full));
    else topic(full, sizeof(full), t);
    io_lock();
    int r = publish_raw(full, payload, len, retain);
    io_unlock();
    return r;
}

/* the next message under cmd/: topic (after the base) and payload; payload length or -1 */
int mqtt_receive(char *t, int tmax, char *p, int pmax)
{
    io_lock();
    if (it == ih) { io_unlock(); return -1; }
    scopy(t, inbox[it].topic, tmax);
    int n = inbox[it].plen < pmax - 1 ? inbox[it].plen : pmax - 1;
    memcpy(p, inbox[it].payload, (size_t)n);
    p[n] = 0;
    it = (it + 1) % INBOX;
    io_unlock();
    return n;
}

void mqtt_cmd(int argc, char **argv)
{
    if (!cfg_loaded) mqtt_prepare();
    int changed = 0;
    io_lock();
    if (argc > 2 && !strcmp(argv[1], "broker")) {
        scopy(broker, argv[2], sizeof(broker));
        if (argc > 3) { u64 p; if (parse_num(argv[3], &p)) port = (int)p; }
        changed = 1;
    } else if (argc > 1 && !strcmp(argv[1], "off")) { broker[0] = 0; changed = 1; }
    else if (argc > 2 && !strcmp(argv[1], "user")) { scopy(user, argv[2], sizeof(user)); scopy(pass, argc > 3 ? argv[3] : "", sizeof(pass)); changed = 1; }
    else if (argc > 2 && !strcmp(argv[1], "topic")) { scopy(base, argv[2], sizeof(base)); changed = 1; }
    else if (argc > 2 && !strcmp(argv[1], "interval")) { u64 v; if (parse_num(argv[2], &v)) interval = (int)v; changed = 1; }
    else if (argc > 2 && !strcmp(argv[1], "discovery")) { discovery = !strcmp(argv[2], "on"); changed = 1; }
    else if (argc > 3 && !strcmp(argv[1], "pub")) {
        io_unlock();
        int r = mqtt_publish(argv[2], argv[3], (int)strlen(argv[3]), 0);
        kprintf("%s\n", r ? "not connected" : "sent");
        return;
    } else if (argc > 1 && !strcmp(argv[1], "state")) { if (st == M_UP) publish_state(); }
    else if (argc > 1) {
        io_unlock();
        kprintf("usage: mqtt [broker <host> [port] | broker local (the built-in broker) | user <name> <password> | topic <base> | interval <s>\n"
                "             | discovery on|off | off | pub <topic> <text> | state]\n");
        return;
    }
    if (changed) {
        if (pcb || st == M_UP) { if (st == M_UP) { txn = 5; send_packet(0xE0); } drop("settings changed", 0); }
        st = broker[0] ? M_WAIT : M_OFF;
        retry_at = 0;
    }
    io_unlock();
    if (changed) save();
    kprintf("MQTT: %s", broker[0] ? mname[st] : "off ('mqtt broker <host>')");
    if (broker[0]) kprintf(" - %s:%d, topic %s/...%s%s", broker, port, base, user[0] ? ", user " : "", user);
    kprintf("\n");
    if (broker[0]) kprintf("  every %d s to %s/state, Home Assistant discovery %s, %u sent, %u received%s%s\n",
                           interval, base, discovery ? "on" : "off", sent, received, why[0] ? ", last problem: " : "", why);
}
