# RoboCam - doorbell camera on the ESP32-CAM

A small firmware for the **AI Thinker ESP32-CAM** that does the doorbell job on its own (no Pico / RoboOS needed) and speaks the
same MQTT topics and API as RoboOS (`roboos/<name>/...`), so Home Assistant, Node-RED and `face-server` work with it unchanged.

**Status (v0.2: battery mode added): written but NOT compiled and NOT tested** (the ESP32 toolchain cannot be downloaded in the build sandbox). Expect small
compile fixes on the first build - send the error text.

## Battery mode (default): sleep until the button
`battery mode` is on by default (setup page checkbox). The board sleeps in **deep sleep**; the doorbell **button (GPIO13) or the reset button wakes it**:
it starts the camera, joins WiFi (the access point's channel is remembered in RTC memory, so no scan), connects to MQTT, takes the photo,
publishes it, sends the ring event, takes the extra photos if configured (**photos per press 1-5, pause between them**) and goes back to sleep.
A whole cycle is a few seconds, and it sleeps after 40 s at the latest. No web server and no remote commands in this mode (it is asleep);
Home Assistant gets the camera + doorbell event, without availability and without the buttons. Use the always-on mode (uncheck battery mode) for `GET /api/camera.jpg`, `set/camera` and the buttons.

Battery tips: the ESP32-CAM board itself draws a few mA in deep sleep (regulator + LED), so a bare board lasts weeks, not months, on a small cell. Power it
at the 5 V pin from a Li-ion cell with a boost converter that has a low idle current, or feed 3.3 V directly (3.3 V pin, a cell + LDO). WiFi + camera peak at
about 300-400 mA, so use a cell that can deliver 1 A. The board has no battery voltage measurement. If the button stays pressed it waits (up to 10 s) before sleeping.

## What it does (always-on mode)
- **Button** on GPIO13 (to GND): takes a photo and publishes it as a retained JPEG to `roboos/<name>/camera`, then sends
  `roboos/<name>/doorbell` `{"event_type":"ring"}` (photo first, so a notification built from the event already has the new picture). 5 s hold-off.
- **HTTP**: `GET /api/camera.jpg` (live photo), `POST /api/doorbell` (test ring), `GET /api/status`; all with `Authorization: Bearer <token>`
  (token of at least 8 characters, otherwise the API stays closed). Same paths as the RoboOS board, so `face-server` can read this camera
  and its "Ring (test)" button works.
- **MQTT in**: `set/camera` (take a photo), `set/doorbell` (ring). **Home Assistant discovery**: camera, doorbell event, buttons "Take photo" and "Ring (test)".
- Optional white flash LED (GPIO4) for the photo.

## Build and flash
```bash
pip install platformio
cd esp32cam && pio run -t upload          # ESP32-CAM needs a USB-serial adapter; GPIO0 to GND while flashing
```
(Arduino IDE: board "AI Thinker ESP32-CAM", library PubSubClient, rename `src/main.cpp` to a `.ino`.)

## Setup
First start (or hold the button while powering on, or WiFi not found for 60 s): the board opens the WiFi **RoboCam-setup**.
Connect to it and open `http://192.168.4.1`: name, WiFi, API token, MQTT broker (+ user / password), flash LED. Save - it restarts and joins your WiFi.
Empty password fields keep the old value.

## Wiring
| | |
|---|---|
| Doorbell button | GPIO13 to GND |
| 5 V supply | a solid 5 V / 1 A (the camera + WiFi browns out on a weak supply) |
| Flash LED / red LED | on the board (GPIO4 / GPIO33) |

Notes: the stream is not MJPEG (one photo per request). Plain HTTP and plain MQTT only - keep it on your LAN.
