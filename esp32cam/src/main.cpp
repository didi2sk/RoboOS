// RoboCam - doorbell camera for the AI Thinker ESP32-CAM, same MQTT topics / API as RoboOS (roboos/<name>/...)
//  - button on GPIO13 (to GND): photo -> MQTT roboos/<name>/camera (retained JPEG), then roboos/<name>/doorbell {"event_type":"ring"}
//  - GET /api/camera.jpg (Authorization: Bearer <token>)  - same path as the RoboOS board, works with face-server
//  - POST /api/doorbell (Bearer) = test ring, GET /api/status
//  - MQTT set/camera = take a photo, set/doorbell = ring; Home Assistant discovery (camera, doorbell event, 2 buttons)
//  - first start / button held at boot / WiFi not found for 60 s: setup access point "RoboCam-setup" (http://192.168.4.1)
#include <Arduino.h>
#include <WiFi.h>
#include <WebServer.h>
#include <Preferences.h>
#include <PubSubClient.h>
#include "esp_camera.h"

#define VERSION "0.1"
#define PIN_BUTTON 13      // to GND, internal pull-up
#define PIN_FLASH 4        // the white LED of the board
#define PIN_STATUS 33      // red LED, active low

struct Cfg { String ssid, psk, name, token, mqttHost, mqttUser, mqttPass; int mqttPort; bool flash; };
static Cfg cfg;
static Preferences prefs;
static WiFiClient net;
static PubSubClient mqtt(net);
static WebServer web(80);
static String base, nodeId;
static bool wantPhoto, wantRing, camOk, discoverySent;
static uint32_t ringHold, btnChg, nextMqtt, rings;
static bool btnWas = true;

static void loadCfg() {
  prefs.begin("robocam", true);
  cfg.ssid = prefs.getString("ssid", ""); cfg.psk = prefs.getString("psk", "");
  cfg.name = prefs.getString("name", "robocam"); cfg.token = prefs.getString("token", "");
  cfg.mqttHost = prefs.getString("mhost", ""); cfg.mqttPort = prefs.getInt("mport", 1883);
  cfg.mqttUser = prefs.getString("muser", ""); cfg.mqttPass = prefs.getString("mpass", "");
  cfg.flash = prefs.getBool("flash", false);
  prefs.end();
  nodeId = cfg.name; nodeId.replace("-", "_"); nodeId.replace(" ", "_");
  base = "roboos/" + cfg.name;
}

static bool initCamera() {
  camera_config_t c = {};
  c.ledc_channel = LEDC_CHANNEL_0; c.ledc_timer = LEDC_TIMER_0;
  c.pin_d0 = 5; c.pin_d1 = 18; c.pin_d2 = 19; c.pin_d3 = 21; c.pin_d4 = 36; c.pin_d5 = 39; c.pin_d6 = 34; c.pin_d7 = 35;
  c.pin_xclk = 0; c.pin_pclk = 22; c.pin_vsync = 25; c.pin_href = 23;
  c.pin_sccb_sda = 26; c.pin_sccb_scl = 27; c.pin_pwdn = 32; c.pin_reset = -1;
  c.xclk_freq_hz = 20000000; c.pixel_format = PIXFORMAT_JPEG;
  if (psramFound()) { c.frame_size = FRAMESIZE_SVGA; c.jpeg_quality = 12; c.fb_count = 2; c.fb_location = CAMERA_FB_IN_PSRAM; c.grab_mode = CAMERA_GRAB_LATEST; }
  else { c.frame_size = FRAMESIZE_VGA; c.jpeg_quality = 15; c.fb_count = 1; c.fb_location = CAMERA_FB_IN_DRAM; }
  esp_err_t e = esp_camera_init(&c);
  if (e != ESP_OK) { Serial.printf("camera init failed 0x%x\n", e); return false; }
  return true;
}

// one fresh JPEG (the first frames after idle are badly exposed, so a few are thrown away); caller returns it
static camera_fb_t *grab() {
  if (!camOk) return nullptr;
  if (cfg.flash) { digitalWrite(PIN_FLASH, HIGH); delay(120); }
  for (int i = 0; i < 3; i++) { camera_fb_t *t = esp_camera_fb_get(); if (t) esp_camera_fb_return(t); delay(60); }
  camera_fb_t *fb = esp_camera_fb_get();
  if (cfg.flash) digitalWrite(PIN_FLASH, LOW);
  return fb;
}

static bool pubPhoto(camera_fb_t *fb) {
  if (!mqtt.connected() || !fb) return false;
  String t = base + "/camera";
  if (!mqtt.beginPublish(t.c_str(), fb->len, true)) return false;
  size_t off = 0;
  while (off < fb->len) {
    size_t n = fb->len - off; if (n > 1024) n = 1024;
    if (mqtt.write(fb->buf + off, n) != n) { mqtt.endPublish(); return false; }
    off += n;
    mqtt.loop();
  }
  return mqtt.endPublish();
}

static void takePhoto() {
  camera_fb_t *fb = grab();
  if (!fb) { Serial.println("photo failed"); return; }
  bool ok = pubPhoto(fb);
  Serial.printf("photo %u bytes, mqtt %s\n", (unsigned)fb->len, ok ? "ok" : "not sent");
  esp_camera_fb_return(fb);
}

static void ring() {           // photo FIRST (so a notification triggered by the event already has the new picture), then the event
  rings++;
  takePhoto();
  String t = base + "/doorbell";
  mqtt.publish(t.c_str(), "{\"event_type\":\"ring\"}");
  Serial.printf("ring %u\n", (unsigned)rings);
}

static void discovery() {
  String dev = "\"dev\":{\"ids\":[\"robocam_" + nodeId + "\"],\"name\":\"" + cfg.name + "\",\"mf\":\"RoboPico\",\"mdl\":\"ESP32-CAM\",\"sw\":\"" VERSION "\"}";
  String av = "\"avty_t\":\"" + base + "/status\"";
  struct { const char *comp, *key, *body; } items[4];
  String cam = "{\"name\":\"Camera\",\"uniq_id\":\"" + nodeId + "_camera\",\"topic\":\"" + base + "/camera\"," + av + "," + dev + "}";
  String evt = "{\"name\":\"Doorbell\",\"uniq_id\":\"" + nodeId + "_doorbell\",\"stat_t\":\"" + base + "/doorbell\",\"dev_cla\":\"doorbell\",\"event_types\":[\"ring\"]," + av + "," + dev + "}";
  String b1 = "{\"name\":\"Take photo\",\"uniq_id\":\"" + nodeId + "_photo\",\"cmd_t\":\"" + base + "/set/camera\",\"payload_press\":\"photo\"," + av + "," + dev + "}";
  String b2 = "{\"name\":\"Ring (test)\",\"uniq_id\":\"" + nodeId + "_ring\",\"cmd_t\":\"" + base + "/set/doorbell\",\"payload_press\":\"ring\"," + av + "," + dev + "}";
  items[0] = {"camera", "camera", cam.c_str()}; items[1] = {"event", "doorbell", evt.c_str()};
  items[2] = {"button", "photo", b1.c_str()}; items[3] = {"button", "ring", b2.c_str()};
  for (auto &it : items) {
    String t = String("homeassistant/") + it.comp + "/" + nodeId + "/" + it.key + "/config";
    mqtt.publish(t.c_str(), it.body, true);
    mqtt.loop();
  }
}

static void onMsg(char *topic, byte *payload, unsigned int len) {
  String t = topic;
  if (t.endsWith("/set/camera")) wantPhoto = true;
  else if (t.endsWith("/set/doorbell")) wantRing = true;
}

static void mqttTick() {
  if (cfg.mqttHost.length() == 0 || WiFi.status() != WL_CONNECTED) return;
  if (mqtt.connected()) { mqtt.loop(); return; }
  if (millis() < nextMqtt) return;
  nextMqtt = millis() + 10000;
  mqtt.setServer(cfg.mqttHost.c_str(), cfg.mqttPort);
  mqtt.setBufferSize(1024);
  mqtt.setCallback(onMsg);
  String st = base + "/status";
  bool ok = cfg.mqttUser.length()
      ? mqtt.connect(nodeId.c_str(), cfg.mqttUser.c_str(), cfg.mqttPass.c_str(), st.c_str(), 0, true, "offline")
      : mqtt.connect(nodeId.c_str(), nullptr, nullptr, st.c_str(), 0, true, "offline");
  if (!ok) { Serial.printf("mqtt connect failed (%d)\n", mqtt.state()); return; }
  mqtt.publish(st.c_str(), "online", true);
  String sub = base + "/set/#";
  mqtt.subscribe(sub.c_str());
  discovery();
  Serial.println("mqtt connected");
}

// ---- web ----
static bool authOk() {
  if (cfg.token.length() < 8) { web.send(403, "application/json", "{\"ok\":false,\"error\":\"API closed: set a token of at least 8 characters in the setup page\"}"); return false; }
  String a = web.header("Authorization");
  String want = "Bearer " + cfg.token;
  uint8_t diff = a.length() != want.length();
  for (size_t i = 0; i < want.length(); i++) diff |= (uint8_t)want[i] ^ (uint8_t)(i < a.length() ? a[i] : 0);
  if (diff) { web.send(401, "application/json", "{\"ok\":false,\"error\":\"Authorization: Bearer <token> needed\"}"); return false; }
  return true;
}

static void startWeb() {
  const char *hdrs[] = {"Authorization"};
  web.collectHeaders(hdrs, 1);
  web.on("/", HTTP_GET, []() {
    String s = "<!doctype html><meta charset=utf-8><meta name=viewport content='width=device-width'><title>" + cfg.name + "</title><h2>" + cfg.name +
               " (RoboCam " VERSION ")</h2><p>WiFi " + String(WiFi.RSSI()) + " dBm, MQTT " + (mqtt.connected() ? "connected" : "off") + ", rings " + String(rings) +
               "</p><p>Photo: <code>GET /api/camera.jpg</code> with <code>Authorization: Bearer &lt;token&gt;</code></p>";
    web.send(200, "text/html", s);
  });
  web.on("/api/status", HTTP_GET, []() {
    if (!authOk()) return;
    String s = "{\"name\":\"" + cfg.name + "\",\"version\":\"" VERSION "\",\"camera\":" + (camOk ? "true" : "false") + ",\"mqtt\":" + (mqtt.connected() ? "true" : "false") +
               ",\"rssi\":" + String(WiFi.RSSI()) + ",\"rings\":" + String(rings) + ",\"uptime\":" + String(millis() / 1000) + "}";
    web.send(200, "application/json", s);
  });
  web.on("/api/camera.jpg", HTTP_GET, []() {
    if (!authOk()) return;
    camera_fb_t *fb = grab();
    if (!fb) { web.send(503, "application/json", "{\"ok\":false,\"error\":\"no camera frame\"}"); return; }
    web.setContentLength(fb->len);
    web.sendHeader("Cache-Control", "no-store");
    web.send(200, "image/jpeg", "");
    web.client().write(fb->buf, fb->len);
    esp_camera_fb_return(fb);
  });
  web.on("/api/doorbell", HTTP_POST, []() {
    if (!authOk()) return;
    wantRing = true;                       // done in loop(): the photo takes a moment
    web.send(200, "application/json", "{\"ok\":true,\"message\":\"ring\"}");
  });
  web.onNotFound([]() { web.send(404, "application/json", "{\"ok\":false,\"error\":\"not found\"}"); });
  web.begin();
}

// ---- setup portal ----
static String field(const char *id, const char *label, const String &val, bool pw = false) {
  return String("<p>") + label + "<br><input name=" + id + " value='" + (pw ? "" : val) + "'" + (pw ? " type=password placeholder='(unchanged)'" : "") + " style='width:100%'></p>";
}
static void portal() {
  Serial.println("setup portal: WiFi RoboCam-setup, http://192.168.4.1");
  WiFi.mode(WIFI_AP); WiFi.softAP("RoboCam-setup");
  WebServer p(80);
  p.on("/", HTTP_GET, [&]() {
    String s = "<!doctype html><meta charset=utf-8><meta name=viewport content='width=device-width'><title>RoboCam setup</title><h2>RoboCam setup</h2><form method=post action=/save>";
    s += field("name", "Name (MQTT topic roboos/<name>)", cfg.name) + field("ssid", "WiFi name", cfg.ssid) + field("psk", "WiFi password", cfg.psk, true) +
         field("token", "API token (min 8 characters)", cfg.token, true) + field("mhost", "MQTT broker (empty = off)", cfg.mqttHost) +
         field("mport", "MQTT port", String(cfg.mqttPort)) + field("muser", "MQTT user", cfg.mqttUser) + field("mpass", "MQTT password", cfg.mqttPass, true) +
         "<p><label><input type=checkbox name=flash value=1 " + (cfg.flash ? "checked" : "") + "> use the white flash LED for photos</label></p><button>Save and restart</button></form>";
    p.send(200, "text/html", s);
  });
  p.on("/save", HTTP_POST, [&]() {
    prefs.begin("robocam", false);
    auto put = [&](const char *arg, const char *key, bool keepEmpty) { if (p.hasArg(arg) && (!keepEmpty || p.arg(arg).length())) prefs.putString(key, p.arg(arg)); };
    put("name", "name", true); put("ssid", "ssid", false); put("psk", "psk", true); put("token", "token", true);
    put("mhost", "mhost", false); put("muser", "muser", false); put("mpass", "mpass", true);
    if (p.hasArg("mport")) prefs.putInt("mport", p.arg("mport").toInt());
    prefs.putBool("flash", p.hasArg("flash"));
    prefs.end();
    p.send(200, "text/html", "<meta charset=utf-8><p>Saved, restarting...</p>");
    delay(800); ESP.restart();
  });
  p.begin();
  uint32_t until = millis() + 10UL * 60UL * 1000UL;       // give up after 10 minutes and try the saved WiFi again
  while (millis() < until) { p.handleClient(); delay(2); }
  ESP.restart();
}

void setup() {
  Serial.begin(115200);
  pinMode(PIN_BUTTON, INPUT_PULLUP); pinMode(PIN_FLASH, OUTPUT); digitalWrite(PIN_FLASH, LOW);
  pinMode(PIN_STATUS, OUTPUT); digitalWrite(PIN_STATUS, HIGH);
  loadCfg();
  Serial.printf("\nRoboCam " VERSION " (%s)\n", cfg.name.c_str());
  delay(300);
  if (cfg.ssid.length() == 0 || digitalRead(PIN_BUTTON) == LOW) portal();
  camOk = initCamera();
  WiFi.mode(WIFI_STA); WiFi.setHostname(cfg.name.c_str()); WiFi.setSleep(false);
  WiFi.begin(cfg.ssid.c_str(), cfg.psk.c_str());
  uint32_t t0 = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - t0 < 60000) { delay(250); digitalWrite(PIN_STATUS, !digitalRead(PIN_STATUS)); }
  if (WiFi.status() != WL_CONNECTED) portal();
  digitalWrite(PIN_STATUS, HIGH);
  Serial.printf("WiFi %s\n", WiFi.localIP().toString().c_str());
  startWeb();
}

void loop() {
  if (WiFi.status() != WL_CONNECTED) { WiFi.reconnect(); delay(2000); return; }
  web.handleClient();
  mqttTick();
  // button: 30 ms debounce, a press counts after a release, 5 s hold-off
  bool up = digitalRead(PIN_BUTTON);
  if (up != btnWas && millis() - btnChg >= 30) {
    btnWas = up; btnChg = millis();
    if (!up && (int32_t)(millis() - ringHold) >= 0) { ringHold = millis() + 5000; wantRing = true; }
  }
  if (wantRing) { wantRing = false; ring(); }
  if (wantPhoto) { wantPhoto = false; takePhoto(); }
  delay(2);
}
