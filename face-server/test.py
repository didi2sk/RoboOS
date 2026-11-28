#!/usr/bin/env python3
"""End-to-end test of face.py without a board: a fake camera (HTTPS, self-signed, Bearer token)
and a local mosquitto. Usage:

  python3 test.py <model dir> <picture dir>

<picture dir> must hold person_a1.jpg, person_a2.jpg (same person), person_b.jpg (another
person, alone) and other.jpg (a third person). Needs openssl + mosquitto + mosquitto_sub on PATH.
"""
import json
import os
import socket
import ssl
import subprocess
import sys
import tempfile
import threading
import time
import urllib.error
import urllib.request
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

HERE = Path(__file__).resolve().parent
MODELS, PICS = Path(sys.argv[1]).resolve(), Path(sys.argv[2]).resolve()
TMP = Path(tempfile.mkdtemp(prefix="facetest"))
WEB, CAM, MQ = 18480, 18481, 18483
TOKEN = "secret123"
fails = 0


def check(what, ok, extra=""):
    global fails
    print(("OK   " if ok else "FAIL ") + what + (f"  [{extra}]" if extra else ""))
    fails += 0 if ok else 1


class Cam(BaseHTTPRequestHandler):
    picture = "person_a2.jpg"
    hits = 0

    def log_message(self, *a):
        pass

    def do_GET(self):
        if self.headers.get("Authorization") != "Bearer " + TOKEN:
            self.send_response(401); self.end_headers(); return
        Cam.hits += 1
        b = (PICS / Cam.picture).read_bytes()
        self.send_response(200)
        self.send_header("Content-Type", "image/jpeg")
        self.send_header("Content-Length", str(len(b)))
        self.end_headers()
        self.wfile.write(b)


def wait_port(p, t=30):
    end = time.time() + t
    while time.time() < end:
        try:
            socket.create_connection(("127.0.0.1", p), 0.5).close()
            return True
        except OSError:
            time.sleep(0.2)
    return False


def http(method, path, body=None, ctype="application/json", auth=None):
    req = urllib.request.Request(f"http://127.0.0.1:{WEB}{path}", data=body, method=method)
    if body is not None:
        req.add_header("Content-Type", ctype)
    if auth:
        req.add_header("Authorization", auth)
    try:
        with urllib.request.urlopen(req, timeout=60) as r:
            data = r.read()
            return r.status, (json.loads(data) if r.headers.get_content_type() == "application/json" else data)
    except urllib.error.HTTPError as e:
        data = e.read()
        try:
            return e.code, json.loads(data)
        except ValueError:
            return e.code, data


def main():
    # fake camera over HTTPS with a self-signed certificate (like the board)
    subprocess.run(["openssl", "req", "-x509", "-newkey", "ec", "-pkeyopt", "ec_paramgen_curve:P-256",
                    "-nodes", "-days", "2", "-subj", "/CN=board", "-keyout", TMP / "k.pem",
                    "-out", TMP / "c.pem"], check=True, capture_output=True)
    cam = ThreadingHTTPServer(("127.0.0.1", CAM), Cam)
    ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    ctx.load_cert_chain(TMP / "c.pem", TMP / "k.pem")
    cam.socket = ctx.wrap_socket(cam.socket, server_side=True)
    threading.Thread(target=cam.serve_forever, daemon=True).start()

    (TMP / "mq.conf").write_text(f"listener {MQ} 127.0.0.1\nallow_anonymous true\n")
    mq = subprocess.Popen(["mosquitto", "-c", TMP / "mq.conf"], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    assert wait_port(MQ), "mosquitto did not start"
    sub = subprocess.Popen(["mosquitto_sub", "-p", str(MQ), "-t", "#", "-v"], stdout=open(TMP / "mqtt.log", "wb"))

    envv = dict(os.environ, DATA_DIR=str(TMP / "data"), MODEL_DIR=str(MODELS),
                CAMERA_URL=f"https://127.0.0.1:{CAM}/api/camera.jpg", CAMERA_TOKEN=TOKEN,
                MQTT_HOST="127.0.0.1", MQTT_PORT=str(MQ), WEB_PORT=str(WEB), FRAMES="2", FRAME_GAP="0.2",
                COOLDOWN="1")
    app = subprocess.Popen([sys.executable, HERE / "face.py"], env=envv, stdout=open(TMP / "app.log", "wb"),
                           stderr=subprocess.STDOUT)
    try:
        check("web starts", wait_port(WEB))
        st, page = http("GET", "/")
        check("page", st == 200 and b"Robo Face" in page)
        time.sleep(1)
        st, s = http("GET", "/api/state")
        check("state empty + MQTT connected", st == 200 and s["people"] == [] and s["mqtt"], s)

        st, r = http("POST", "/api/recognize", (PICS / "person_a1.jpg").read_bytes(), "image/jpeg")
        check("upload before teaching = unknown", st == 200 and r["name"] == "unknown" and len(r["faces"]) == 1, r.get("name"))

        st, r = http("POST", "/api/people", json.dumps({"name": "Robo Škola"}).encode())
        check("add person with diacritics", st == 200 and r["name"] == "Robo Škola", r)
        st, r = http("POST", "/api/people/Robo%20%C5%A0kola/photo", (PICS / "person_a1.jpg").read_bytes(), "image/jpeg")
        check("photo sample", st == 200 and r["ok"], r)
        st, r = http("POST", "/api/people/Druhy/photo", (PICS / "person_b.jpg").read_bytes(), "image/jpeg")
        check("photo creates a person", st == 200, r)
        blank = subprocess.run([sys.executable, "-c", "import cv2,numpy,sys;sys.stdout.buffer.write(cv2.imencode('.jpg',numpy.zeros((200,200,3),numpy.uint8))[1].tobytes())"],
                               capture_output=True).stdout
        st, r = http("POST", "/api/people/Druhy/photo", blank, "image/jpeg")
        check("no face -> 422", st == 422, r)
        st, r = http("POST", "/api/people", json.dumps({"name": "../x"}).encode())
        check("bad name refused", st == 400, r)

        # camera trigger via the web: same person, different photo
        st, r = http("POST", "/api/recognize")
        check("camera frame (HTTPS + token) -> Robo Skola", st == 200 and r["name"] == "Robo Škola", f"{r.get('name')} {r.get('score')}")
        check("early stop after a sure match", Cam.hits == 1 or r["score"] < 0.5, Cam.hits)
        Cam.picture = "other.jpg"
        st, r = http("POST", "/api/recognize")
        check("third person -> unknown", st == 200 and r["name"] == "unknown", f"{r.get('name')} {r.get('score')}")
        Cam.picture = "person_b.jpg"

        # MQTT trigger
        subprocess.run(["mosquitto_pub", "-p", str(MQ), "-t", "door/gong", "-m", "motion_detected"], check=True)
        time.sleep(4)
        log = (TMP / "mqtt.log").read_bytes()
        check("door/gong -> roboface/name Druhy", b"roboface/name Druhy" in log)
        check("result JSON", b'roboface/result {"id"' in log)
        check("snapshot JPEG", b"roboface/snapshot \xff\xd8" in log)
        check("HA discovery sensor/camera/button", all(t in log for t in (
            b"homeassistant/sensor/robo_face/name/config", b"homeassistant/camera/robo_face/snapshot/config",
            b"homeassistant/button/robo_face/recognize/config")))
        check("status online", b"roboface/status online" in log)
        subprocess.run(["mosquitto_pub", "-p", str(MQ), "-t", "door/gong", "-m", "x"], check=True)
        subprocess.run(["mosquitto_pub", "-p", str(MQ), "-t", "door/gong", "-m", "x"], check=True)
        time.sleep(3)

        # teach from a ring, picture urls, delete
        st, s = http("GET", "/api/state")
        ev = next(e for e in s["events"] if e["name"] == "unknown")
        st, r = http("POST", f"/api/events/{ev['id']}/assign", json.dumps({"face": 0, "name": "Tretí"}).encode())
        check("teach a face from a ring", st == 200, r)
        st, r = http("POST", "/api/recognize", (PICS / "other.jpg").read_bytes(), "image/jpeg")
        check("now recognised", r["name"] == "Tretí", f"{r.get('name')} {r.get('score')}")
        st, s = http("GET", "/api/state")
        names = {p["name"]: len(p["samples"]) for p in s["people"]}
        check("people list", names == {"Druhy": 1, "Robo Škola": 1, "Tretí": 1}, names)
        check("cooldown kept repeated rings out", sum(1 for e in s["events"] if e["trigger"].startswith("mqtt")) <= 2,
              [e["trigger"] for e in s["events"]])
        h0 = Cam.hits
        st, img = http("GET", "/api/live.jpg")
        st2, img2 = http("GET", "/api/live.jpg")
        check("live view JPEG (two quick requests = one camera frame)", st == 200 and img[:2] == b"\xff\xd8" and img == img2 and Cam.hits == h0 + 1, Cam.hits - h0)
        st, img = http("GET", f"/img/events/{ev['id']}/frame.jpg")
        check("event picture", st == 200 and img[:2] == b"\xff\xd8")
        sid = s["people"][0]["samples"][0]
        st, img = http("GET", f"/img/people/Druhy/{sid}")
        check("sample picture", st == 200 and img[:2] == b"\xff\xd8")
        st, _ = http("GET", "/img/events/..%2F..%2Fetc/passwd")
        check("path traversal refused", st == 404, st)
        st, r = http("DELETE", f"/api/people/Druhy/{sid}")
        st2, r = http("DELETE", "/api/people/Druhy")
        st3, r = http("DELETE", f"/api/events/{ev['id']}")
        check("deletes", (st, st2, st3) == (200, 200, 200), (st, st2, st3))

        # restart: data survives
        app.terminate(); app.wait()
        app2 = subprocess.Popen([sys.executable, HERE / "face.py"], env=dict(envv, WEB_PASSWORD="pw"),
                                stdout=open(TMP / "app2.log", "wb"), stderr=subprocess.STDOUT)
        try:
            wait_port(WEB)
            st, _ = http("GET", "/api/state")
            check("password -> 401", st == 401, st)
            import base64
            st, s = http("GET", "/api/state", auth="Basic " + base64.b64encode(b"x:pw").decode())
            check("after restart: 2 people kept", st == 200 and len(s["people"]) == 2, [p["name"] for p in s["people"]])
        finally:
            app2.terminate(); app2.wait()
    finally:
        if app.poll() is None:
            app.terminate()
        sub.terminate(); mq.terminate()
        cam.shutdown()
    print("log:", TMP / "app.log")
    print("ALL OK" if not fails else f"{fails} FAILED")
    sys.exit(1 if fails else 0)


if __name__ == "__main__":
    main()
