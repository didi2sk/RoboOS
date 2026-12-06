# RoboPico - small universal firmware for the Raspberry Pi Pico 2 W

A small sibling of RoboOS for the **Pico 2 W** (RP2350 + CYW43439 WiFi). Pico SDK 2.1 in C + lwIP, one core, no OS.
It reuses RoboOS ideas and names (MQTT base `roboos/<name>`, Bearer-token JSON API, HA discovery), but it is **new code**,
not a port of the AArch64 kernel.

**Status: compiles cleanly (`robopico.uf2`, ~400 KB), NOT yet tested on a real board.**

## Features
- **WiFi** station with reconnect, hostname = device name.
- **HTTPS** (mbedTLS, TLS 1.2 ECDHE-ECDSA P-256 + AES-GCM) on port 443 with a self-signed certificate made on the board at first start (hardware RNG, kept in flash); port 80 only redirects to https. The browser warns about the certificate once (accept it; Chrome: type `thisisunsafe`). `set tls off` = plain HTTP on port 80, `tls new` = a new certificate.
- **Web page** `/` (status tiles, zones, arm / disarm / panic / output buttons) and **JSON API** `/api/*` (Bearer token, >= 8 characters, otherwise the API stays closed).
- **MQTT + Home Assistant discovery** (sensors, alarm_control_panel with code, zone binary sensors, 2 switches, doorbell event, WiFi signal).
- **I2C sensors** on GP4 (SDA) / GP5 (SCL): BME280 / BMP280 (0x76, 0x77), AHT20 (0x38).
- **Alarm**: 4 zones (instant / delay / 24h / interior, NC or NO), exit + entry delay, away / home, siren, armed LED, code with 5-try lockout, doorbell button with chime output.
- **NTP clock** (lwIP SNTP, hourly): local time on the page, in `/api/status` (`time`, `unix`), in MQTT `state`, alarm events and SMS. Zone `tz` in minutes (default 60) + EU summer time rule (`dst`), server `ntp_host` (default `pool.ntp.org`).
- **GSM / LTE modem** (SIM800L, SIMCom A7670E ...) on UART1 GP8 (TX) / GP9 (RX): SMS in / out, calls, signal + operator.
  SMS commands from the configured phone: `ARM <code>`, `HOME <code>`, `DISARM <code>`, `STATUS`; alarm and doorbell events go out as SMS.

## Pins
| Function | GPIO |
|---|---|
| I2C0 SDA / SCL | 4 / 5 |
| Modem UART1 TX / RX | 8 / 9 |
| Zones 1-4 (pull-up, wire to GND) | 10 / 11 / 12 / 13 |
| Siren / armed LED | 14 / 15 |
| Doorbell button (to GND) / chime | 16 / 17 |
| Switchable outputs 1 / 2 | 20 / 21 |

Zone default: zone 1 = delay (door), zone 2 = instant, NC (closed to GND = quiet); zones 3-4 are off.

## Build
```bash
git clone --depth 1 -b 2.1.1 https://github.com/raspberrypi/pico-sdk.git
git -C pico-sdk submodule update --init --depth 1 lib/lwip lib/cyw43-driver lib/tinyusb lib/mbedtls
export PICO_SDK_PATH=$PWD/pico-sdk
cmake -S picow2 -B build -G Ninja && cmake --build build      # -> build/robopico.uf2
```
Optional defaults: `-DDEFAULT_SSID=... -DDEFAULT_PSK=...` (compile-time, used until you `save` your own settings).
A prebuilt `robopico.uf2` is in this folder: hold BOOTSEL, plug in USB, copy the file to the `RP2350` drive.

## First setup (USB serial console, 115200, e.g. `screen /dev/ttyACM0`)
```
set ssid MyWifi
set psk MyPassword
set token some-long-secret
set mqtt_host 192.168.1.10
set phone +421900123456
set modem on
save
reboot
```
Time: `set ntp_host pool.ntp.org`, `set tz 60`, `set dst on` (defaults). Note: adding settings changes the saved layout, so a board that was already saved with an older build falls back to defaults once - re-enter the settings.
`show`, `status`, `help`, `arm <code>`, `disarm <code>`, `ring`, `sms <number> <text>`, `call <number>`, `defaults`. The default alarm code is `1234` - change it (`set code ...`).
Settings live in the last flash sector and can also be sent as JSON to `POST /api/config` (`{"ssid":"..","psk":"..","save":..}`, reboot afterwards).

## API (Authorization: Bearer <token>)
| Request | |
|---|---|
| `GET /api/status` | everything: wifi, mqtt, alarm + zones, sensors, outputs, modem |
| `POST /api/alarm` `{"cmd":"arm\|home\|disarm\|panic","code":"1234"}` | panic needs no code |
| `POST /api/out` `{"out":1,"value":1\|0\|"toggle"}` | switchable outputs |
| `POST /api/doorbell` | test ring |
| `POST /api/modem` `{"cmd":"sms","to":"+421..","text":".."}` / `call` / `hangup` / `answer` | |
| `GET/POST /api/config`, `POST /api/reboot` | |

## MQTT (base `roboos/<name>`)
Out: `status` (online / offline, retained), `state` (JSON every 30 s), `alarm` (HA state, retained), `alarm/zone/<n>`, `alarm/event`, `out/<n>`, `doorbell`, `modem/sms`, `modem/call`.
In: `set/alarm` (`DISARM 1234`, `ARM_AWAY 1234`, `ARM_HOME 1234`, `TRIGGER`), `set/out/<n>` (ON / OFF / TOGGLE), `set/sms` (`number text` or JSON `to`/`text`), `set/call`, `set/hangup`, `set/answer`, `set/doorbell`.

## TLS notes
- The first start with `tls on` generates the key (about a second); a TLS handshake needs a few hundred ms of CPU and about 30 KB of heap, so at most 4 connections are served at once.
- MQTT is still plain TCP (port 1883); the API token now travels over HTTPS only.
- The settings struct grew again (`tls`): a board saved with an older build falls back to defaults once.

## Safety notes
- Zone inputs are 3.3 V logic with pull-ups; do not connect 5 V or mains. Siren / chime / outputs are 3.3 V GPIO: use a transistor or relay board for anything bigger.
- A modem needs its own power supply (a SIM800L peaks at 2 A).
- Not done yet: camera, keypad / RFID readers, OTA update. Ideas for later.
