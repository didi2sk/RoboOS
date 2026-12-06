/* settings in the last flash sector of the Pico 2 W (4 KB), plain struct with a magic + checksum */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "pico/stdlib.h"
#include "pico/flash.h"
#include "hardware/flash.h"
#include "hardware/sync.h"
#include "robopico.h"

#define MAGIC 0x52504F32u
#define CFG_OFFSET (PICO_FLASH_SIZE_BYTES - FLASH_SECTOR_SIZE)

config_t cfg;
static uint8_t page[FLASH_SECTOR_SIZE] __attribute__((aligned(4)));

#ifndef DEFAULT_SSID
#define DEFAULT_SSID ""
#endif
#ifndef DEFAULT_PSK
#define DEFAULT_PSK ""
#endif

void config_defaults(void) {
    memset(&cfg, 0, sizeof cfg);
    cfg.magic = MAGIC;
    strcpy(cfg.ssid, DEFAULT_SSID); strcpy(cfg.psk, DEFAULT_PSK);
    strcpy(cfg.name, "picow2");
    cfg.mqtt_port = 1883;
    strcpy(cfg.code, "1234");
    cfg.modem_baud = 115200;
    cfg.zone_type[0] = 2; cfg.zone_type[1] = 1;    /* GP10 delay (door), GP11 instant */
    cfg.zone_nc = 0x0F;
    cfg.exit_s = 30; cfg.entry_s = 20; cfg.siren_s = 60;
    cfg.doorbell_on = 1;
    strcpy(cfg.ntp_host, "pool.ntp.org"); cfg.tz_min = 60; cfg.dst = 1; cfg.tls = 1;
}

static uint32_t sum(const void *p, size_t n) {
    const uint8_t *b = p; uint32_t s = 5381;
    for (size_t i = 0; i < n; i++) s = s * 33 + b[i];
    return s;
}

void config_load(void) {
    const uint8_t *flash = (const uint8_t *)(XIP_BASE + CFG_OFFSET);
    uint32_t stored; memcpy(&stored, flash + sizeof(config_t), 4);
    config_t tmp; memcpy(&tmp, flash, sizeof tmp);
    if (tmp.magic == MAGIC && stored == sum(&tmp, sizeof tmp)) cfg = tmp;
    else config_defaults();
}

static void do_write(void *param) {
    flash_range_erase(CFG_OFFSET, FLASH_SECTOR_SIZE);
    flash_range_program(CFG_OFFSET, page, FLASH_SECTOR_SIZE);
}

bool config_save(void) {
    memset(page, 0xFF, sizeof page);
    memcpy(page, &cfg, sizeof cfg);
    uint32_t s = sum(&cfg, sizeof cfg);
    memcpy(page + sizeof cfg, &s, 4);
    return flash_safe_execute((void (*)(void *))do_write, NULL, 1000) == PICO_OK;
}

static bool cp(char *dst, size_t max, const char *v) {
    if (strlen(v) >= max) return false;
    strcpy(dst, v); return true;
}

/* key / value setter shared by the serial shell and the web API; returns false for an unknown key or a bad value */
bool config_set(const char *k, const char *v) {
    if (!strcmp(k, "ssid")) return cp(cfg.ssid, sizeof cfg.ssid, v);
    if (!strcmp(k, "psk")) return cp(cfg.psk, sizeof cfg.psk, v);
    if (!strcmp(k, "name")) return cp(cfg.name, sizeof cfg.name, v) && v[0];
    if (!strcmp(k, "token")) return cp(cfg.token, sizeof cfg.token, v);
    if (!strcmp(k, "mqtt_host")) return cp(cfg.mqtt_host, sizeof cfg.mqtt_host, v);
    if (!strcmp(k, "mqtt_port")) { cfg.mqtt_port = (uint16_t)atoi(v); return cfg.mqtt_port > 0; }
    if (!strcmp(k, "mqtt_user")) return cp(cfg.mqtt_user, sizeof cfg.mqtt_user, v);
    if (!strcmp(k, "mqtt_pass")) return cp(cfg.mqtt_pass, sizeof cfg.mqtt_pass, v);
    if (!strcmp(k, "phone")) return cp(cfg.phone, sizeof cfg.phone, v);
    if (!strcmp(k, "code")) { if (strlen(v) < 4) return false; return cp(cfg.code, sizeof cfg.code, v); }
    if (!strcmp(k, "modem")) { cfg.modem_on = (!strcmp(v, "on") || !strcmp(v, "1")); return true; }
    if (!strcmp(k, "modem_baud")) { int b = atoi(v); if (b != 9600 && b != 115200) return false; cfg.modem_baud = (uint32_t)b; return true; }
    if (!strcmp(k, "exit_s")) { cfg.exit_s = (uint16_t)atoi(v); return true; }
    if (!strcmp(k, "entry_s")) { cfg.entry_s = (uint16_t)atoi(v); return true; }
    if (!strcmp(k, "siren_s")) { cfg.siren_s = (uint16_t)atoi(v); return true; }
    if (!strcmp(k, "doorbell")) { cfg.doorbell_on = (!strcmp(v, "on") || !strcmp(v, "1")); return true; }
    if (!strcmp(k, "tls")) { cfg.tls = (!strcmp(v, "on") || !strcmp(v, "1")); return true; }
    if (!strcmp(k, "ntp_host")) return cp(cfg.ntp_host, sizeof cfg.ntp_host, v);
    if (!strcmp(k, "tz")) { int m = atoi(v); if (m < -720 || m > 840) return false; cfg.tz_min = (int16_t)m; return true; }
    if (!strcmp(k, "dst")) { cfg.dst = (!strcmp(v, "on") || !strcmp(v, "1")); return true; }
    if (!strncmp(k, "zone", 4) && k[4] >= '1' && k[4] <= '0' + NZONES && !k[5]) {   /* zone1 instant|delay|24h|off [no] */
        int z = k[4] - '1';
        char t[24]; strncpy(t, v, sizeof t - 1); t[sizeof t - 1] = 0;
        char *sp = strchr(t, ' '); bool no = false;
        if (sp) { *sp = 0; no = !strcmp(sp + 1, "no"); }
        if (!strcmp(t, "off")) cfg.zone_type[z] = 0;
        else if (!strcmp(t, "instant")) cfg.zone_type[z] = 1;
        else if (!strcmp(t, "delay")) cfg.zone_type[z] = 2;
        else if (!strcmp(t, "24h")) cfg.zone_type[z] = 3;
        else if (!strcmp(t, "interior")) cfg.zone_type[z] = 4;
        else return false;
        if (no) cfg.zone_nc &= (uint8_t)~(1u << z); else cfg.zone_nc |= (uint8_t)(1u << z);
        return true;
    }
    return false;
}

void config_dump(void (*out)(const char *)) {
    char l[120];
    snprintf(l, sizeof l, "name      %s", cfg.name); out(l);
    snprintf(l, sizeof l, "ssid      %s   psk %s", cfg.ssid, cfg.psk[0] ? "(set)" : "(none)"); out(l);
    snprintf(l, sizeof l, "token     %s", strlen(cfg.token) >= 8 ? "(set - API open)" : "(not set - API closed)"); out(l);
    snprintf(l, sizeof l, "mqtt      %s:%u user %s", cfg.mqtt_host[0] ? cfg.mqtt_host : "(off)", cfg.mqtt_port, cfg.mqtt_user); out(l);
    snprintf(l, sizeof l, "phone     %s   modem %s %lu baud", cfg.phone, cfg.modem_on ? "on" : "off", (unsigned long)cfg.modem_baud); out(l);
    snprintf(l, sizeof l, "alarm     exit %u s, entry %u s, siren %u s, doorbell %s", cfg.exit_s, cfg.entry_s, cfg.siren_s, cfg.doorbell_on ? "on" : "off"); out(l);
    snprintf(l, sizeof l, "https     %s (port 443; `tls new` makes a new certificate)", cfg.tls ? "on" : "off"); out(l);
    snprintf(l, sizeof l, "time      ntp %s, zone %+d min, EU summer time %s", cfg.ntp_host[0] ? cfg.ntp_host : "(off)", cfg.tz_min, cfg.dst ? "on" : "off"); out(l);
    static const char *tn[] = { "off", "instant", "delay", "24h", "interior" };
    for (int z = 0; z < NZONES; z++) {
        snprintf(l, sizeof l, "zone%d     GP%u %s %s", z + 1, ZONE_PIN[z], tn[cfg.zone_type[z]], (cfg.zone_nc >> z) & 1 ? "nc" : "no"); out(l);
    }
}
