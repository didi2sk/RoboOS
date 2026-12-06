/* I2C sensors on i2c0 (GP4 SDA / GP5 SCL): BME280 / BMP280 (0x76, 0x77) and AHT20 (0x38) */
#include <string.h>
#include "pico/stdlib.h"
#include "hardware/i2c.h"
#include "robopico.h"

#define I2C i2c0
static sens_t S;
static uint8_t bme_addr;
static bool is_bme280;
static uint16_t T1, P1; static int16_t T2, T3, P2, P3, P4, P5, P6, P7, P8, P9;
static uint8_t H1, H3; static int16_t H2, H4, H5; static int8_t H6;
static uint32_t last;

static bool rd(uint8_t a, uint8_t reg, uint8_t *buf, size_t n) {
    if (i2c_write_timeout_us(I2C, a, &reg, 1, true, 5000) != 1) return false;
    return i2c_read_timeout_us(I2C, a, buf, n, false, 10000) == (int)n;
}
static bool wr(uint8_t a, uint8_t reg, uint8_t v) {
    uint8_t b[2] = { reg, v };
    return i2c_write_timeout_us(I2C, a, b, 2, false, 5000) == 2;
}

static bool bme_setup(uint8_t a) {
    uint8_t id;
    if (!rd(a, 0xD0, &id, 1) || (id != 0x60 && id != 0x58)) return false;
    is_bme280 = id == 0x60;
    uint8_t c[26];
    if (!rd(a, 0x88, c, 24)) return false;
    T1 = c[0] | c[1] << 8; T2 = (int16_t)(c[2] | c[3] << 8); T3 = (int16_t)(c[4] | c[5] << 8);
    P1 = c[6] | c[7] << 8; P2 = (int16_t)(c[8] | c[9] << 8); P3 = (int16_t)(c[10] | c[11] << 8);
    P4 = (int16_t)(c[12] | c[13] << 8); P5 = (int16_t)(c[14] | c[15] << 8); P6 = (int16_t)(c[16] | c[17] << 8);
    P7 = (int16_t)(c[18] | c[19] << 8); P8 = (int16_t)(c[20] | c[21] << 8); P9 = (int16_t)(c[22] | c[23] << 8);
    if (is_bme280) {
        uint8_t h[7];
        if (!rd(a, 0xA1, &H1, 1) || !rd(a, 0xE1, h, 7)) return false;
        H2 = (int16_t)(h[0] | h[1] << 8); H3 = h[2];
        H4 = (int16_t)((h[3] << 4) | (h[4] & 0x0F));
        H5 = (int16_t)((h[5] << 4) | (h[4] >> 4));
        H6 = (int8_t)h[6];
        wr(a, 0xF2, 1);                 /* humidity x1 (must come before 0xF4) */
    }
    wr(a, 0xF5, 0xA0);                  /* standby 1 s, no filter */
    wr(a, 0xF4, 0x27);                  /* temp x1, press x1, normal mode */
    bme_addr = a;
    return true;
}

/* Bosch datasheet floating point compensation */
static void bme_read(void) {
    uint8_t d[8];
    if (!rd(bme_addr, 0xF7, d, is_bme280 ? 8 : 6)) { S.temp_ok = S.hum_ok = S.press_ok = false; return; }
    int32_t adc_p = (int32_t)(((uint32_t)d[0] << 12) | ((uint32_t)d[1] << 4) | (d[2] >> 4));
    int32_t adc_t = (int32_t)(((uint32_t)d[3] << 12) | ((uint32_t)d[4] << 4) | (d[5] >> 4));
    double v1 = (adc_t / 16384.0 - T1 / 1024.0) * T2;
    double v2 = (adc_t / 131072.0 - T1 / 8192.0) * (adc_t / 131072.0 - T1 / 8192.0) * T3;
    double tf = v1 + v2;
    double t = tf / 5120.0;
    S.temp = (float)t; S.temp_ok = true;
    v1 = tf / 2.0 - 64000.0;
    v2 = v1 * v1 * P6 / 32768.0; v2 = v2 + v1 * P5 * 2.0; v2 = v2 / 4.0 + P4 * 65536.0;
    v1 = (P3 * v1 * v1 / 524288.0 + P2 * v1) / 524288.0;
    v1 = (1.0 + v1 / 32768.0) * P1;
    if (v1 != 0.0) {
        double p = 1048576.0 - adc_p;
        p = (p - v2 / 4096.0) * 6250.0 / v1;
        v1 = P9 * p * p / 2147483648.0; v2 = p * P8 / 32768.0;
        p = p + (v1 + v2 + P7) / 16.0;
        S.press = (float)(p / 100.0); S.press_ok = p > 30000.0 && p < 110000.0;
    }
    if (is_bme280) {
        int32_t adc_h = (d[6] << 8) | d[7];
        double h = tf - 76800.0;
        h = (adc_h - (H4 * 64.0 + H5 / 16384.0 * h)) *
            (H2 / 65536.0 * (1.0 + H6 / 67108864.0 * h * (1.0 + H3 / 67108864.0 * h)));
        h = h * (1.0 - H1 * h / 524288.0);
        if (h > 100.0) h = 100.0;
        if (h < 0.0) h = 0.0;
        S.hum = (float)h; S.hum_ok = true;
    }
}

static uint8_t aht_state;   /* 0 idle, 1 measuring */
static uint32_t aht_at;
static void aht_poll(void) {
    if (aht_state == 0) {
        uint8_t m[3] = { 0xAC, 0x33, 0x00 };
        if (i2c_write_timeout_us(I2C, 0x38, m, 3, false, 5000) == 3) { aht_state = 1; aht_at = ms_now(); }
        else S.hum_ok = false;
    } else if (ms_now() - aht_at >= 90) {
        uint8_t d[7];
        aht_state = 0;
        if (i2c_read_timeout_us(I2C, 0x38, d, 7, false, 10000) != 7 || (d[0] & 0x80)) return;
        uint32_t rh = ((uint32_t)d[1] << 12) | ((uint32_t)d[2] << 4) | (d[3] >> 4);
        uint32_t tr = (((uint32_t)d[3] & 0x0F) << 16) | ((uint32_t)d[4] << 8) | d[5];
        S.hum = rh * 100.0f / 1048576.0f; S.hum_ok = true;
        if (!S.bme) { S.temp = tr * 200.0f / 1048576.0f - 50.0f; S.temp_ok = true; }
    }
}

void sensors_init(void) {
    i2c_init(I2C, 100 * 1000);
    gpio_set_function(PIN_SDA, GPIO_FUNC_I2C); gpio_set_function(PIN_SCL, GPIO_FUNC_I2C);
    gpio_pull_up(PIN_SDA); gpio_pull_up(PIN_SCL);
    S.bme = bme_setup(0x76) || bme_setup(0x77);
    uint8_t st;
    if (i2c_read_timeout_us(I2C, 0x38, &st, 1, false, 5000) == 1) {
        S.aht = true;
        if (!(st & 0x08)) { uint8_t ini[3] = { 0xBE, 0x08, 0x00 }; i2c_write_timeout_us(I2C, 0x38, ini, 3, false, 5000); sleep_ms(20); }
    }
    log_line("sensors: BME/BMP %s, AHT20 %s", S.bme ? "found" : "no", S.aht ? "found" : "no");
}

void sensors_poll(void) {
    if (S.aht) aht_poll();
    if (ms_now() - last < 2000) return;
    last = ms_now();
    if (S.bme) bme_read();
}

const sens_t *sensors_get(void) { return &S; }
