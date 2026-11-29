#!/usr/bin/env python3
"""End-to-end test of face.py without a board: a fake camera (HTTPS, self-signed, Bearer token)
and a local mosquitto. Usage:

  python3 test.py <model dir> <picture dir>

<picture dir> must hold person_a1.jpg, person_a2.jpg (same person), person_b.jpg (another
person, alone) and other.jpg (a third person). Needs openssl + mosquitto + mosquitto_sub on PATH.
"""
import base64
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
    rings = 0

    def do_POST(self):                                    # the board's simulated press: gong topic, then its photo
        if self.path != "/api/doorbell" or self.headers.get("Authorization") != "Bearer " + TOKEN:
            self.send_response(401 if self.path == "/api/doorbell" else 404); self.end_headers(); return
        self.rfile.read(int(self.headers.get("Content-Length", 0)))
        Cam.rings += 1
        self.send_response(202); self.send_header("Content-Length", "2"); self.end_headers(); self.wfile.write(b"{}")

        def board():
            subprocess.run(["mosquitto_pub", "-p", str(MQ), "-t", "door/gong", "-m", "motion_detected"])
            time.sleep(1.0)
            subprocess.run(["mosquitto_pub", "-p", str(MQ), "-t", "roboos/test/camera", "-r", "-f", str(PICS / "person_a1.jpg")])
        threading.Thread(target=board, daemon=True).start()

    def log_message(self, *a):
        pass

    def do_GET(self):
        if self.path.startswith("/basic"):                # an IP camera with a basic login
            if self.headers.get("Authorization") != "Basic " + base64.b64encode(b"admin:p@ss").decode():
                self.send_response(401); self.send_header("WWW-Authenticate", 'Basic realm="cam"'); self.end_headers(); return
            b = (PICS / "other.jpg").read_bytes()
            self.send_response(200); self.send_header("Content-Length", str(len(b))); self.end_headers(); self.wfile.write(b)
            return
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
                COOLDOWN="1", PHOTO_TOPIC="roboos/test/camera", PHOTO_WAIT="5")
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
        check("per-camera topics (door)", b"roboface/door/name Druhy" in log and b"homeassistant/sensor/robo_face_door/name/config" in log)

        # simulated ring: the board rings, the camera now sees a stranger, the doorbell's photo shows Robo Skola
        Cam.picture = "other.jpg"
        time.sleep(1.5)
        st, r = http("POST", "/api/cameras/door/ring")
        check("Ring (test) -> the board's /api/doorbell", st == 200 and r.get("how") == "board" and Cam.rings == 1, r)
        time.sleep(6)
        st, s = http("GET", "/api/state")
        e0 = s["events"][0]
        check("ring used the doorbell's MQTT photo", e0["name"] == "Robo Škola" and e0.get("source") == "doorbell photo",
              f"{e0['name']} {e0.get('source')} {e0['trigger']}")
        dc = next(c for c in s["cameras"] if c["id"] == "door")
        check("camera shows the photo topic + age", dc["photo_topic"] == "roboos/test/camera" and dc["photo_age"] is not None and dc["board"], dc)
        n0 = len(s["events"])
        time.sleep(1.5)
        subprocess.run(["mosquitto_pub", "-p", str(MQ), "-t", "door/gong", "-m", "x"], check=True)   # retained photo = old
        time.sleep(8)
        st, s = http("GET", "/api/state")
        e0 = s["events"][0]
        check("an old (retained) photo is not used", len(s["events"]) == n0 + 1 and e0["name"] == "unknown" and e0.get("source") == "camera",
              f"{e0['name']} {e0.get('source')}")
        Cam.picture = "person_b.jpg"

        # a second camera added on the web: http with user:password (basic login)
        cam2 = {"id": "garden", "name": "Garden gate", "url": f"https://admin:p%40ss@127.0.0.1:{CAM}/basic.jpg",
                "triggers": "garden/bell, gate/+"}
        st, r = http("POST", "/api/cameras", json.dumps(cam2).encode())
        check("add a camera", st == 200 and r["camera"]["url"].startswith("https://admin:***@"), r)
        st, r = http("POST", "/api/cameras", json.dumps({"id": "door", "url": "http://x/y.jpg"}).encode())
        check("stack camera cannot be changed on the web", st == 400, r)
        st, r = http("POST", "/api/cameras", json.dumps({"id": "Bad Id", "url": "http://x/y.jpg"}).encode())
        check("bad camera id refused", st == 400, r)
        st, img = http("GET", "/api/live.jpg?cam=garden")
        check("live view of the second camera (basic login)", st == 200 and img[:2] == b"\xff\xd8", st)
        time.sleep(1.5)
        subprocess.run(["mosquitto_pub", "-p", str(MQ), "-t", "gate/side", "-m", "1"], check=True)
        time.sleep(4)
        log = (TMP / "mqtt.log").read_bytes()
        check("wildcard trigger gate/+ -> garden camera", b"roboface/garden/name unknown" in log)
        check("HA entities of the new camera", b"homeassistant/sensor/robo_face_garden/name/config" in log)
        st, s = http("GET", "/api/state")
        gev = [e for e in s["events"] if e.get("camera") == "garden"]
        check("ring stored with its camera", len(gev) == 1 and gev[0]["camera_name"] == "Garden gate", len(gev))
        subprocess.run(["mosquitto_pub", "-p", str(MQ), "-t", "roboface/cmd", "-m", "recognize door"], check=True)
        time.sleep(3)
        st, s2 = http("GET", "/api/state")
        check("roboface/cmd recognize <camera>", len(s2["events"]) == len(s["events"]) + 1 and s2["events"][0]["camera"] == "door")
        cams = {c["id"]: c for c in s2["cameras"]}
        check("state lists both cameras, no password", set(cams) == {"door", "garden"} and "p@ss" not in json.dumps(s2), list(cams))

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
        check("cooldown kept repeated rings out", sum(1 for e in s["events"] if e["trigger"] == "mqtt door/gong") <= 4,   # 2 + the 2 ring tests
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
        # edit keeps the masked password, then delete removes the HA entities
        st, r = http("POST", "/api/cameras", json.dumps(dict(cams["garden"], name="Gate",
                     url=cams["garden"]["url"].replace("basic.jpg", "basic2.jpg"))).encode())
        st2, img = http("GET", "/api/live.jpg?cam=garden")
        saved = json.loads((TMP / "data" / "cameras.json").read_text())[0]["url"]
        check("edit with the masked URL keeps the password, takes the new path",
              st == 200 and st2 == 200 and saved.endswith(f"admin:p%40ss@127.0.0.1:{CAM}/basic2.jpg"), (st, st2, saved))

        # restart: data survives
        app.terminate(); app.wait()
        app2 = subprocess.Popen([sys.executable, HERE / "face.py"], env=dict(envv, WEB_PASSWORD="pw"),
                                stdout=open(TMP / "app2.log", "wb"), stderr=subprocess.STDOUT)
        try:
            wait_port(WEB)
            st, _ = http("GET", "/api/state")
            check("password -> 401", st == 401, st)
            st, s = http("GET", "/api/state", auth="Basic " + base64.b64encode(b"x:pw").decode())
            check("after restart: 2 people kept", st == 200 and len(s["people"]) == 2, [p["name"] for p in s["people"]])
            names = {c["id"]: c["name"] for c in s["cameras"]}
            check("after restart: web camera kept", names == {"door": "Door", "garden": "Gate"}, names)
            st, r = http("DELETE", "/api/cameras/garden", auth="Basic " + base64.b64encode(b"x:pw").decode())
            time.sleep(1)
            log = (TMP / "mqtt.log").read_bytes()
            check("delete a camera -> HA entities removed", st == 200 and b"homeassistant/sensor/robo_face_garden/name/config (null)" in log, st)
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
