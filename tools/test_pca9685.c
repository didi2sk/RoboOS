/*
 * PC test of src/pca9685.c with a fake PCA9685 (registers over i2c_write_reg / i2c_read_reg / i2c_probe):
 * init sequence, prescale for 50 / 1000 Hz, servo ticks (1500 us at 50 Hz = 307), staggered edges, full on / off,
 * release, errors, config file round trip, chip reset noticed, board missing -> probe again.
 * build + run:  cc -O1 -w -o /tmp/test_pca tools/test_pca9685.c && /tmp/test_pca
 */
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include <stdlib.h>
#define PCA_HOST_TEST
typedef uint8_t u8; typedef uint16_t u16; typedef uint32_t u32; typedef uint64_t u64;
static u64 now_us = 1000000;
static u64 timer_us(void) { return now_us; }
static void delay_us(u64 us) { now_us += us; }
#define kprintf printf
static int io_held(void) { return 0; }
struct fat_file { int is_dir; int pos; };
static char card[2048]; static int card_n = -1;
static int fat_mounted(void) { return 1; }
static int fat_open(const char *p, struct fat_file *f) { f->is_dir = 0; f->pos = 0; return card_n < 0 ? -1 : 0; }
static int fat_read(struct fat_file *f, void *b, u32 n) { int k = card_n < (int)n ? card_n : (int)n; memcpy(b, card, k); return k; }
static int fat_write_file(const char *p, const void *d, u32 n) { memcpy(card, d, n); card_n = (int)n; return 0; }

static u8 reg[256]; static int chip = 1, writes;
static int i2c_probe(u8 a) { return chip && a == 0x40 ? 0 : -1; }
static int i2c_write_reg(u8 a, u8 r, const void *d, int n)
{
    if (!chip || a != 0x40) return -1;
    memcpy(reg + r, d, n); writes++;
    if (r == 0 && (reg[0] & 0x80)) reg[0] &= ~0x80;           /* restart clears itself */
    return 0;
}
static int i2c_read_reg(u8 a, u8 r, void *d, int n) { if (!chip || a != 0x40) return -1; memcpy(d, reg + r, n); return 0; }

#include "../src/pca9685.c"

static int fails;
#define CHECK(c, m) do { if (!(c)) { printf("FAIL: %s\n", m); fails++; } else printf("ok: %s\n", m); } while (0)
static int on_of(int n) { return reg[6 + 4 * n] | reg[7 + 4 * n] << 8; }
static int off_of(int n) { return reg[8 + 4 * n] | reg[9 + 4 * n] << 8; }
static void run(void) { for (int i = 0; i < 4; i++) { now_us += 3000000; pca_poll(); } }

int main(void)
{
    defaults();
    pca_global(1, -1, -1, -1);
    run();
    CHECK(pca_present(), "board found");
    CHECK(reg[0xFE] == 121, "prescale 50 Hz = 121");
    CHECK((reg[0] & 0x20) && !(reg[0] & 0x10), "auto increment on, awake");
    CHECK(reg[1] == 0x04, "totem pole");
    CHECK(!pca_set(0, "angle", 900), "servo 90 deg");
    run();
    CHECK(C[0].val == 1500, "90 deg = 1500 us (500-2500)");
    CHECK(off_of(0) - on_of(0) == 307, "1500 us at 50 Hz = 307 ticks");
    CHECK(!pca_set(3, "us", 1000), "1000 us on channel 3");
    run();
    CHECK(on_of(3) == 768 && off_of(3) == (768 + 204) % 4096, "ch 3 staggered edges (768, +204)");
    CHECK(!pca_set(5, "pct", 500), "pwm 50 %");
    run();
    CHECK(on_of(5) == 0 && off_of(5) == 2048, "50 % = 2048");
    pca_set(6, "pct", 1000); run();
    CHECK(reg[6 + 24 + 1] == 0x10 && off_of(6) == 0, "100 % = full on");
    pca_set(7, "pct", 0); run();
    CHECK(reg[6 + 28 + 3] == 0x10, "0 % = full off");
    pca_set(0, "off", 0); run();
    CHECK(reg[6 + 3] == 0x10, "servo released = full off");
    CHECK(pca_set(16, "pct", 1) != 0, "channel 16 refused");
    CHECK(pca_set(1, "angle", 1801) != 0, "angle 181 refused");
    CHECK(pca_set(1, "us", 50) != 0, "pulse 50 us refused");
    CHECK(pca_config(2, 1, 600, 2400, "pan") == 0, "range + name");
    pca_set(2, "angle", 0); run();
    CHECK(C[2].val == 600, "0 deg = 600 us");
    CHECK(pca_config(2, -1, 2000, 1000, 0) != 0, "bad range refused");
    CHECK(pca_global(-1, 1000, -1, -1) == 0, "1000 Hz");
    run();
    CHECK(reg[0xFE] == 5, "prescale 1000 Hz = 5");
    CHECK(pca_global(-1, 10, -1, -1) != 0, "10 Hz refused");
    /* config file */
    now_us += 5000000; pca_poll();
    CHECK(card_n > 0 && strstr(card, "ch 2 servo 600 600 2400 pan"), "file has the servo channel");
    CHECK(strstr(card, "hz 1000"), "file has hz");
    /* reboot */
    memset(C, 0, sizeof(C)); en = 0; hz = 50; present = 0; chip = 1; memset(reg, 0, sizeof(reg));
    pca_boot(); run();
    CHECK(en && hz == 1000 && C[2].servo && C[2].val == 600 && !strcmp(C[2].name, "pan"), "restored from the file");
    CHECK(reg[0xFE] == 5 && off_of(5) == 2048, "hardware written again after the boot");
    /* chip power-cycled */
    memset(reg, 0, sizeof(reg)); run(); run();
    CHECK((reg[0] & 0x20) && off_of(5) == 2048, "chip reset noticed and reconfigured");
    /* board unplugged then plugged */
    chip = 0; run(); CHECK(!pca_present(), "unplugged -> not present");
    chip = 1; memset(reg, 0, sizeof(reg)); run();
    CHECK(pca_present() && off_of(5) == 2048, "plugged again -> back");
    /* json + mqtt */
    char j[2048]; int n = pca_json(j, sizeof(j));
    CHECK(n > 100 && strstr(j, "\"hz\":1000") && strstr(j, "\"name\":\"pan\""), "json");
    pca_mqtt_cmd(9, "75", 2); run();
    CHECK(off_of(9) == 3072, "mqtt 75 -> 3072");
    pca_mqtt_cmd(4, "angle:90", 8); run();
    CHECK(C[4].servo && C[4].val == 1500, "mqtt angle:90");
    char s[32], p[16]; int got = 0;
    while (pca_mqtt_next(s, 32, p, 16)) got++;
    CHECK(got >= 3, "mqtt state topics produced");
    printf(fails ? "%d FAILED\n" : "all ok\n", fails);
    return fails != 0;
}
