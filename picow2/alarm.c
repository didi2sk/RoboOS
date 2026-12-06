/* burglar alarm + doorbell + two switchable outputs (simplified from RoboOS alarm.c) */
#include <stdio.h>
#include <string.h>
#include "pico/stdlib.h"
#include "robopico.h"

const uint8_t ZONE_PIN[NZONES] = { 10, 11, 12, 13 };
const uint8_t OUT_PIN[NOUT] = { 20, 21 };

static alstate_t st = AL_DISARMED;
static bool home_mode;
static uint32_t st_since;
static bool zopen[NZONES], zraw[NZONES], zskip[NZONES];
static uint32_t zchg[NZONES];
static int wrong; static uint32_t lock_until;
static char last_ev[96];
static uint32_t siren_off_at, chime_off_at, bell_hold, bell_count;
static bool bell_was_up = true; static uint32_t bell_chg;
static int memory_zone = -1;

const char *alarm_last_event(void) { return last_ev; }
alstate_t alarm_state(void) { return st; }
bool alarm_home(void) { return home_mode; }
bool zone_open(int z) { return z >= 0 && z < NZONES && zopen[z]; }
uint32_t doorbell_count(void) { return bell_count; }

const char *alarm_state_name(void) {
    switch (st) {
    case AL_DISARMED: return "disarmed";
    case AL_EXIT: return "exit";
    case AL_ARMED: return home_mode ? "armed_home" : "armed_away";
    case AL_ENTRY: return "entry";
    default: return "alarm";
    }
}
/* Home Assistant alarm_control_panel states */
const char *alarm_ha_state(void) {
    switch (st) {
    case AL_DISARMED: return "disarmed";
    case AL_EXIT: return "arming";
    case AL_ARMED: return home_mode ? "armed_home" : "armed_away";
    case AL_ENTRY: return "pending";
    default: return "triggered";
    }
}

static void event(const char *type, const char *text) {
    char who[24] = "", js[240], esc[120];
    (void)who;
    char tb[24]; clock_text(tb, sizeof tb);
    if (tb[0]) snprintf(last_ev, sizeof last_ev, "%s: %s", tb, text);
    else snprintf(last_ev, sizeof last_ev, "%lu s: %s", (unsigned long)(ms_now() / 1000), text);
    json_esc(esc, sizeof esc, text);
    snprintf(js, sizeof js, "{\"event_type\":\"%s\",\"text\":\"%s\",\"state\":\"%s\",\"time\":\"%s\"}", type, esc, alarm_state_name(), tb);
    mqtt_event("alarm/event", js, false);
    log_line("[ALARM] %s", text);
    if (cfg.phone[0] && cfg.modem_on && (!strcmp(type, "alarm") || !strcmp(type, "armed") || !strcmp(type, "disarmed"))) {
        char hm[8], sms[120]; clock_hhmm(hm, sizeof hm);
        snprintf(sms, sizeof sms, "%s %s: %s", cfg.name, hm, text);
        modem_sms(cfg.phone, sms);
    }
}

static void set_state(alstate_t s) { st = s; st_since = ms_now(); }

static void siren(bool on) { gpio_put(PIN_SIREN, on); if (!on) siren_off_at = 0; }

static void trigger(int zone, const char *why) {
    if (st == AL_ALARM) return;
    set_state(AL_ALARM);
    memory_zone = zone;
    siren(true); siren_off_at = ms_now() + (uint32_t)cfg.siren_s * 1000u;
    char t[80];
    if (zone >= 0) snprintf(t, sizeof t, "ALARM zone %d (%s)", zone + 1, why); else snprintf(t, sizeof t, "ALARM (%s)", why);
    event("alarm", t);
}

static bool zone_active(int z) {
    if (cfg.zone_type[z] == 0) return false;
    return true;
}

static void arm_now(void) {
    set_state(AL_ARMED);
    for (int z = 0; z < NZONES; z++) zskip[z] = zopen[z];   /* open non-instant zones are ignored until closed */
    event("armed", home_mode ? "armed (home)" : "armed (away)");
}

bool alarm_cmd(const char *cmd, const char *code, const char *who, char *msg, size_t max) {
    uint32_t now = ms_now();
    if (!strcmp(cmd, "panic")) { trigger(-1, "panic"); if (msg) snprintf(msg, max, "panic"); return true; }
    if (now < lock_until) { if (msg) snprintf(msg, max, "locked for %lu s", (unsigned long)((lock_until - now) / 1000 + 1)); return false; }
    if (!code || strcmp(code, cfg.code) != 0) {
        char t[60]; snprintf(t, sizeof t, "wrong code (%s)", who ? who : "?");
        if (++wrong >= 5) { wrong = 0; lock_until = now + 60000u; strcat(t, " - locked 60 s"); }
        event("wrong_code", t);
        if (msg) snprintf(msg, max, "wrong code");
        return false;
    }
    wrong = 0;
    if (!strcmp(cmd, "disarm")) {
        siren(false); set_state(AL_DISARMED); home_mode = false;
        event("disarmed", "disarmed"); if (msg) snprintf(msg, max, "disarmed"); return true;
    }
    if (!strcmp(cmd, "arm") || !strcmp(cmd, "home")) {
        if (st != AL_DISARMED) { if (msg) snprintf(msg, max, "not disarmed"); return false; }
        for (int z = 0; z < NZONES; z++)
            if (zone_active(z) && zopen[z] && cfg.zone_type[z] == 1) {
                if (msg) snprintf(msg, max, "zone %d is open", z + 1);
                return false;
            }
        home_mode = !strcmp(cmd, "home");
        memory_zone = -1;
        if (cfg.exit_s == 0) arm_now(); else { set_state(AL_EXIT); event("exit", "exit time started"); }
        if (msg) snprintf(msg, max, "arming");
        return true;
    }
    if (msg) snprintf(msg, max, "unknown command");
    return false;
}

void alarm_panic(const char *who) { (void)who; trigger(-1, "panic"); }

bool out_get(int n) { return n >= 0 && n < NOUT && gpio_get_out_level(OUT_PIN[n]); }
bool out_set(int n, int v) {
    if (n < 0 || n >= NOUT) return false;
    gpio_put(OUT_PIN[n], v == 2 ? !gpio_get_out_level(OUT_PIN[n]) : v != 0);
    return true;
}

void doorbell_ring(void) {
    bell_count++;
    gpio_put(PIN_CHIME, 1); chime_off_at = ms_now() + 1200;
    mqtt_event("doorbell", "{\"event_type\":\"ring\"}", false);
    if (cfg.phone[0] && cfg.modem_on) { char s[60]; snprintf(s, sizeof s, "%s: doorbell", cfg.name); modem_sms(cfg.phone, s); }
    log_line("[DOOR] ring %lu", (unsigned long)bell_count);
}

void alarm_init(void) {
    for (int z = 0; z < NZONES; z++) { gpio_init(ZONE_PIN[z]); gpio_set_dir(ZONE_PIN[z], GPIO_IN); gpio_pull_up(ZONE_PIN[z]); }
    for (int o = 0; o < NOUT; o++) { gpio_init(OUT_PIN[o]); gpio_set_dir(OUT_PIN[o], GPIO_OUT); gpio_put(OUT_PIN[o], 0); }
    int outs[] = { PIN_SIREN, PIN_LED_ARMED, PIN_CHIME };
    for (unsigned i = 0; i < 3; i++) { gpio_init(outs[i]); gpio_set_dir(outs[i], GPIO_OUT); gpio_put(outs[i], 0); }
    gpio_init(PIN_BELL_BTN); gpio_set_dir(PIN_BELL_BTN, GPIO_IN); gpio_pull_up(PIN_BELL_BTN);
    for (int z = 0; z < NZONES; z++) { zraw[z] = zopen[z] = false; }
    last_ev[0] = 0;
}

static bool read_zone(int z) {
    bool hi = gpio_get(ZONE_PIN[z]);
    return ((cfg.zone_nc >> z) & 1) ? hi : !hi;      /* nc: wire to GND, open = high; no: open = pulled low */
}

void alarm_poll(void) {
    uint32_t now = ms_now();
    /* zones with a 50 ms debounce */
    for (int z = 0; z < NZONES; z++) {
        bool r = zone_active(z) ? read_zone(z) : false;
        if (r != zraw[z]) { zraw[z] = r; zchg[z] = now; }
        if (r != zopen[z] && now - zchg[z] >= 50) {
            bool opened = r; zopen[z] = r;
            if (!opened) zskip[z] = false;
            else if (cfg.zone_type[z] == 3) trigger(z, "24h");
            else if (st == AL_ARMED && !zskip[z]) {
                if (cfg.zone_type[z] == 1) trigger(z, "instant");
                else if (cfg.zone_type[z] == 2) { set_state(AL_ENTRY); event("entry", "entry time started"); }
                else if (cfg.zone_type[z] == 4 && !home_mode) trigger(z, "interior");
            } else if (st == AL_ENTRY && !zskip[z] && cfg.zone_type[z] == 1) trigger(z, "instant");
        }
    }
    /* timers */
    if (st == AL_EXIT && now - st_since >= (uint32_t)cfg.exit_s * 1000u) arm_now();
    if (st == AL_ENTRY && now - st_since >= (uint32_t)cfg.entry_s * 1000u) trigger(memory_zone, "entry timeout");
    if (st == AL_ALARM && siren_off_at && (int32_t)(now - siren_off_at) >= 0) {
        siren(false);
        for (int z = 0; z < NZONES; z++) zskip[z] = zopen[z];
        set_state(AL_ARMED);
        event("rearmed", "siren stopped, armed again");
    }
    /* siren pattern: wail by toggling every 500 ms is fine for a plain buzzer; a horn just stays on */
    /* LED: on = armed, blink = exit / entry / alarm */
    bool led = st == AL_ARMED ? true : st == AL_DISARMED ? false : ((now / 250) & 1);
    gpio_put(PIN_LED_ARMED, led);
    /* doorbell button: 30 ms debounce, a press counts after a release, 5 s hold-off */
    bool up = gpio_get(PIN_BELL_BTN);
    if (up != bell_was_up && now - bell_chg >= 30) {
        bell_was_up = up; bell_chg = now;
        if (!up && cfg.doorbell_on && (int32_t)(now - bell_hold) >= 0) { bell_hold = now + 5000; doorbell_ring(); }
    }
    if (chime_off_at && (int32_t)(now - chime_off_at) >= 0) { gpio_put(PIN_CHIME, 0); chime_off_at = 0; }
}
