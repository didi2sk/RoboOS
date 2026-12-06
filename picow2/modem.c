/* GSM / LTE modem (SIM800L, SIMCom A7670E ...) on uart1 (GP8 TX / GP9 RX): a non-blocking AT dialogue.
   SMS out/in, calls, status. Commands by SMS from the configured phone: ARM <code>, HOME <code>, DISARM <code>, STATUS */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include "pico/stdlib.h"
#include "hardware/uart.h"
#include "robopico.h"

#define UARTID uart1
enum { J_AT, J_SMS };
enum { P_NONE, P_CSQ, P_REG, P_COPS, P_CMTI_READ, P_RING_DONE, P_ANS, P_HUP, P_DIAL };
typedef struct { int kind, purpose; char cmd[48]; char text[160]; uint32_t tmo; } job_t;

static job_t q[10]; static int qh, qt;
static job_t cur; static bool busy; static int phase;        /* phase 1 = waiting for '>' (SMS) */
static uint32_t cur_at;
static char line[200]; static int ll;
static char answer[260];
static bool alive, init_done; static int init_step;
static uint32_t next_status, last_try, not_alive_since;
static int sig_dbm = -999; static char oper[24]; static bool reg;
static int call_st;                 /* 0 idle 1 ringing 2 dialing 3 active */
static char call_num[24]; static uint32_t ring_at;
static char sms_from[24], sms_text[160];
static int pending_read = -1, read_idx;

bool modem_ready(void) { return cfg.modem_on && alive && init_done; }
int modem_signal_dbm(void) { return sig_dbm; }
const char *modem_operator(void) { return oper; }
bool modem_registered(void) { return reg; }
const char *modem_call_state(void) { static const char *n[] = { "idle", "ringing", "dialing", "active" }; return n[call_st]; }

static bool push(int kind, int purpose, const char *cmd, const char *text, uint32_t tmo) {
    int nt = (qt + 1) % 10;
    if (nt == qh) return false;
    job_t *j = &q[qt];
    j->kind = kind; j->purpose = purpose; j->tmo = tmo;
    snprintf(j->cmd, sizeof j->cmd, "%s", cmd);
    snprintf(j->text, sizeof j->text, "%s", text ? text : "");
    qt = nt; return true;
}
static bool at(const char *cmd, int purpose, uint32_t tmo) { return push(J_AT, purpose, cmd, NULL, tmo); }

static bool num_ok(const char *n) {
    for (const char *p = n; *p; p++) if (!isdigit((unsigned char)*p) && !(p == n && *p == '+')) return false;
    return strlen(n) >= 5 && strlen(n) < 24;
}
static bool same_number(const char *a, const char *b) {     /* last 9 digits */
    size_t la = strlen(a), lb = strlen(b);
    if (!la || !lb) return false;
    size_t n = la < lb ? la : lb; if (n > 9) n = 9;
    return strncmp(a + la - n, b + lb - n, n) == 0;
}

bool modem_sms(const char *num, const char *text) {
    if (!modem_ready() || !num_ok(num)) return false;
    char c[48]; snprintf(c, sizeof c, "AT+CMGS=\"%s\"", num);
    return push(J_SMS, P_NONE, c, text, 60000);
}
bool modem_call(const char *num) {
    if (!modem_ready() || !num_ok(num)) return false;
    char c[48]; snprintf(c, sizeof c, "ATD%s;", num);
    snprintf(call_num, sizeof call_num, "%s", num);
    return at(c, P_DIAL, 30000);
}
bool modem_hangup(void) { return modem_ready() && at("ATH", P_HUP, 5000); }
bool modem_answer(void) { return modem_ready() && at("ATA", P_ANS, 10000); }

static void tx(const char *s) { uart_puts(UARTID, s); }

void modem_init(void) {
    if (!cfg.modem_on) return;
    uart_init(UARTID, cfg.modem_baud);
    gpio_set_function(PIN_MODEM_TX, GPIO_FUNC_UART); gpio_set_function(PIN_MODEM_RX, GPIO_FUNC_UART);
    uart_set_format(UARTID, 8, 1, UART_PARITY_NONE);
    uart_set_fifo_enabled(UARTID, true);
    log_line("modem: UART1 GP%d/GP%d at %lu baud", PIN_MODEM_TX, PIN_MODEM_RX, (unsigned long)cfg.modem_baud);
}

static void handle_sms(void) {
    char e1[40], e2[200], js[330];
    json_esc(e1, sizeof e1, sms_from); json_esc(e2, sizeof e2, sms_text);
    bool known = cfg.phone[0] && same_number(cfg.phone, sms_from);
    snprintf(js, sizeof js, "{\"event_type\":\"received\",\"from\":\"%s\",\"text\":\"%s\",\"known\":%s}", e1, e2, known ? "true" : "false");
    mqtt_event("modem/sms", js, false);
    log_line("[SMS] from %s: %s", sms_from, sms_text);
    if (!known) return;
    char cmd[12] = "", code[16] = "";
    sscanf(sms_text, "%11s %15s", cmd, code);
    for (char *p = cmd; *p; p++) *p = (char)tolower((unsigned char)*p);
    char msg[64], reply[100];
    if (!strcmp(cmd, "arm") || !strcmp(cmd, "home") || !strcmp(cmd, "disarm")) {
        alarm_cmd(cmd, code, "SMS", msg, sizeof msg);
        snprintf(reply, sizeof reply, "%s: %s", cfg.name, msg);
        modem_sms(sms_from, reply);
    } else if (!strcmp(cmd, "status")) {
        snprintf(reply, sizeof reply, "%s: alarm %s", cfg.name, alarm_state_name());
        for (int z = 0; z < NZONES; z++) if (zone_open(z)) safe_cat(reply, sizeof reply, " Z%d open", z + 1);
        const sens_t *s = sensors_get();
        if (s->temp_ok) safe_cat(reply, sizeof reply, " %.1fC", (double)s->temp);
        modem_sms(sms_from, reply);
    }
}

static void finish(bool ok) {          /* the current job is done (OK / ERROR / timeout) */
    switch (cur.purpose) {
    case P_CSQ: {
        const char *p = strstr(answer, "+CSQ:");
        if (ok && p) { int v = atoi(p + 5); sig_dbm = (v == 99 || v < 0) ? -999 : -113 + 2 * v; }
        break; }
    case P_REG: {
        const char *p = strstr(answer, "REG:");      /* +CREG: / +CEREG: n,stat */
        if (ok && p) { const char *c = strchr(p, ','); if (c) { int s = atoi(c + 1); if (s == 1 || s == 5) reg = true; } }
        break; }
    case P_COPS: {
        const char *p = strchr(answer, '"');
        if (ok && p) { const char *e = strchr(p + 1, '"'); if (e) { size_t n = (size_t)(e - p - 1); if (n >= sizeof oper) n = sizeof oper - 1; memcpy(oper, p + 1, n); oper[n] = 0; } }
        break; }
    case P_CMTI_READ: {
        /* +CMGR: "REC UNREAD","+421...","","date"\r\ntext */
        char *p = strstr(answer, "+CMGR:");
        if (ok && p) {
            char *a = strchr(p, ','); 
            if (a) {
                char *b = strchr(a + 2, '"');
                if (a[1] == '"' && b) { size_t n = (size_t)(b - a - 2); if (n >= sizeof sms_from) n = sizeof sms_from - 1; memcpy(sms_from, a + 2, n); sms_from[n] = 0; }
                char *nl = strchr(p, '\n');
                if (nl) {
                    nl++;
                    size_t n = 0; char *t = nl;
                    while (*t && n + 1 < sizeof sms_text) {
                        if (*t == '\r') { t++; continue; }
                        if (*t == '\n' && (t[1] == '\r' || t[1] == '\n' || !t[1])) break;
                        sms_text[n++] = *t++;
                    }
                    while (n && sms_text[n - 1] == '\n') n--;
                    sms_text[n] = 0;
                    handle_sms();
                }
            }
        }
        char d[24]; snprintf(d, sizeof d, "AT+CMGD=%d", read_idx); at(d, P_NONE, 5000);
        break; }
    case P_DIAL: if (ok) { call_st = 2; ring_at = ms_now(); } else call_st = 0; break;
    case P_ANS: if (ok) call_st = 3; break;
    case P_HUP: call_st = 0; break;
    default: break;
    }
    if (!alive && !strcmp(cur.cmd, "AT")) { alive = ok; if (ok) log_line("modem: answers"); }
    if (cur.kind == J_SMS) log_line("[SMS] send %s", ok ? "ok" : "FAILED");
    if (cur.purpose == P_DIAL || cur.purpose == P_ANS || cur.purpose == P_HUP) {
        char js[80]; snprintf(js, sizeof js, "{\"state\":\"%s\"}", modem_call_state());
        mqtt_event("modem/call", js, true);
    }
    busy = false; answer[0] = 0;
}

static void got_line(char *l) {
    if (!*l) return;
    if (busy) {
        if (strlen(answer) + strlen(l) + 2 < sizeof answer) { strcat(answer, l); strcat(answer, "\n"); }
        if (!strcmp(l, "OK") && (cur.kind == J_AT || phase == 2)) { finish(true); return; }
        if (!strncmp(l, "ERROR", 5) || !strncmp(l, "+CME ERROR", 10) || !strncmp(l, "+CMS ERROR", 10)) { finish(false); return; }
        if (!strcmp(l, "NO CARRIER") || !strcmp(l, "BUSY") || !strcmp(l, "NO ANSWER")) { call_st = 0; }
    }
    /* unsolicited */
    if (!strncmp(l, "+CMTI:", 6)) { const char *c = strchr(l, ','); if (c) pending_read = atoi(c + 1); }
    else if (!strncmp(l, "RING", 4)) { if (call_st != 3) { call_st = 1; ring_at = ms_now(); } }
    else if (!strncmp(l, "+CLIP:", 6)) {
        const char *a = strchr(l, '"');
        if (a) { const char *b = strchr(a + 1, '"'); if (b) { size_t n = (size_t)(b - a - 1); if (n >= sizeof call_num) n = sizeof call_num - 1; memcpy(call_num, a + 1, n); call_num[n] = 0; } }
        call_st = 1; ring_at = ms_now();
        char e[40], js[140]; json_esc(e, sizeof e, call_num);
        bool known = cfg.phone[0] && same_number(cfg.phone, call_num);
        snprintf(js, sizeof js, "{\"state\":\"ringing\",\"number\":\"%s\",\"known\":%s}", e, known ? "true" : "false");
        mqtt_event("modem/call", js, true);
        log_line("[CALL] incoming from %s", call_num);
    }
    else if (!strcmp(l, "NO CARRIER") || !strcmp(l, "BUSY") || !strcmp(l, "VOICE CALL: END") || !strncmp(l, "VOICE CALL: END", 15)) {
        if (call_st) { call_st = 0; mqtt_event("modem/call", "{\"state\":\"idle\"}", true); }
    }
}

static void start_job(void) {
    cur = q[qh]; qh = (qh + 1) % 10;
    busy = true; phase = 0; cur_at = ms_now(); answer[0] = 0;
    tx(cur.cmd); tx("\r");
}

static const char *INIT[] = { "ATE0", "AT+CMEE=2", "AT+CMGF=1", "AT+CSCS=\"GSM\"", "AT+CNMI=2,1,0,0,0", "AT+CLIP=1", "AT+COPS=3,0", "AT+CMGD=1,4" };

void modem_poll(void) {
    if (!cfg.modem_on) return;
    uint32_t now = ms_now();
    /* receive */
    while (uart_is_readable(UARTID)) {
        char c = (char)uart_getc(UARTID);
        if (c == '>' && busy && cur.kind == J_SMS && phase == 0 && ll == 0) {      /* SMS prompt "> " */
            phase = 1;
            tx(cur.text); uart_putc_raw(UARTID, 0x1A);
            phase = 2; cur_at = now;
            continue;
        }
        if (c == '\r') continue;
        if (c == '\n') { line[ll] = 0; got_line(line); ll = 0; continue; }
        if (ll + 1 < (int)sizeof line) line[ll++] = c;
    }
    /* timeout of the running job */
    if (busy && now - cur_at > cur.tmo) { log_line("modem: timeout on %s", cur.cmd); finish(false); }
    /* ringing without any RING for 7 s = missed */
    if (call_st == 1 && now - ring_at > 7000) { call_st = 0; mqtt_event("modem/call", "{\"state\":\"idle\",\"reason\":\"missed\"}", true); }
    if (busy) return;
    if (qh != qt) { start_job(); return; }

    if (!alive) {                            /* wait for the first answer to "AT" */
        if (now - last_try >= 1500) {
            last_try = now;
            if (not_alive_since == 0) not_alive_since = now;
            at("AT", P_NONE, 800);
            if (qh != qt) { start_job(); }
        }
        return;
    }
    if (!init_done) {
        if (init_step < (int)(sizeof INIT / sizeof INIT[0])) at(INIT[init_step++], P_NONE, 5000);
        else { init_done = true; next_status = now; log_line("modem: ready"); }
        return;
    }
    if (pending_read >= 0) { read_idx = pending_read; pending_read = -1; char c[24]; snprintf(c, sizeof c, "AT+CMGR=%d", read_idx); at(c, P_CMTI_READ, 5000); return; }
    if ((int32_t)(now - next_status) >= 0) {
        next_status = now + 30000;
        reg = false;
        at("AT+CSQ", P_CSQ, 3000); at("AT+CREG?", P_REG, 3000); at("AT+CEREG?", P_REG, 3000); at("AT+COPS?", P_COPS, 3000);
    }
}

