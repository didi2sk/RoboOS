/* RoboPico - small universal firmware for the Raspberry Pi Pico 2 W (shared declarations) */
#ifndef ROBOPICO_H
#define ROBOPICO_H
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#define VERSION "0.1"
#define NZONES 4
#define NOUT   2

typedef struct {
    uint32_t magic;
    char ssid[33], psk[65], name[24], token[33];
    char mqtt_host[48]; uint16_t mqtt_port; char mqtt_user[32], mqtt_pass[32];
    char phone[24];            /* the number that gets SMS and may send commands */
    char code[12];             /* alarm code */
    uint8_t modem_on; uint32_t modem_baud;
    uint8_t zone_type[NZONES]; /* 0 off, 1 instant, 2 delay, 3 24h, 4 interior */
    uint8_t zone_nc;           /* bit n = zone n is normally closed (to GND) */
    uint16_t exit_s, entry_s, siren_s;
    uint8_t doorbell_on;
    uint8_t tls;               /* HTTPS on port 443, port 80 only redirects */
    char ntp_host[40]; int16_t tz_min; uint8_t dst;   /* zone offset in minutes, EU summer time rule */
} config_t;
extern config_t cfg;

/* pins (Pico 2 W) */
#define PIN_SDA 4
#define PIN_SCL 5
#define PIN_MODEM_TX 8
#define PIN_MODEM_RX 9
extern const uint8_t ZONE_PIN[NZONES], OUT_PIN[NOUT];
#define PIN_SIREN 14
#define PIN_LED_ARMED 15
#define PIN_BELL_BTN 16
#define PIN_CHIME 17

/* config.c */
void config_load(void);
bool config_save(void);
void config_defaults(void);
bool config_set(const char *key, const char *val);   /* "ssid", "psk", ... */
void config_dump(void (*out)(const char *line));

/* util.c */
const char *json_get(const char *body, const char *key, char *out, size_t max);
size_t json_esc(char *dst, size_t max, const char *src);
uint32_t ms_now(void);
int safe_cat(char *dst, size_t max, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
bool token_ok(const char *given);

/* clock.c */
void clock_set(uint32_t unix_sec);
bool clock_synced(void);
uint32_t clock_now(void);                 /* unix UTC, 0 = unknown */
uint32_t clock_local(void);
const char *clock_text(char *b, size_t max);   /* "YYYY-MM-DD HH:MM:SS" or "" */
const char *clock_hhmm(char *b, size_t max);
void clock_poll(void);

/* sensors.c */
typedef struct { bool bme, aht; float temp, hum, press; bool temp_ok, hum_ok, press_ok; } sens_t;
void sensors_init(void);
void sensors_poll(void);
const sens_t *sensors_get(void);

/* alarm.c */
typedef enum { AL_DISARMED, AL_EXIT, AL_ARMED, AL_ENTRY, AL_ALARM } alstate_t;
void alarm_init(void);
void alarm_poll(void);
alstate_t alarm_state(void);
const char *alarm_state_name(void);
const char *alarm_ha_state(void);
bool alarm_home(void);
bool zone_open(int z);
bool alarm_cmd(const char *cmd, const char *code, const char *who, char *msg, size_t max);
void alarm_panic(const char *who);
bool out_get(int n);
bool out_set(int n, int v);   /* v 0/1, 2 toggle */
uint32_t doorbell_count(void);
void doorbell_ring(void);
const char *alarm_last_event(void);

/* modem.c */
void modem_init(void);
void modem_poll(void);
bool modem_sms(const char *num, const char *text);
bool modem_call(const char *num);
bool modem_hangup(void);
bool modem_answer(void);
bool modem_ready(void);
int  modem_signal_dbm(void);
const char *modem_operator(void);
const char *modem_call_state(void);
bool modem_registered(void);

/* mqtt.c */
void mqtt_start(void);
void mqtt_tick(void);
bool mqtt_up(void);
void mqtt_event(const char *subtopic, const char *json, bool retain);

/* cert.c */
struct altcp_tls_config;
struct altcp_tls_config *cert_server_config(bool renew);

/* web.c */
bool web_tls_active(void);
void web_start(void);

/* main.c */
void log_line(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
bool wifi_up(void);
const char *ip_text(void);
int wifi_rssi(void);
void reboot_later(uint32_t ms);
#endif
