#!/usr/bin/env python3
"""Robo Face - face recognition for the RoboOS doorbell.

On a ring (MQTT trigger topic, the web button or POST /api/recognize) it takes a few
JPEG frames from the board (/api/camera.jpg with the API token), finds faces with YuNet,
turns each face into a 128-value fingerprint with SFace and compares it with the people
you taught it. The answer goes to MQTT (Home Assistant discovery: sensor + camera +
button) and to the web page, where you also teach it (photos, or faces from past rings).

Models (OpenCV Zoo): YuNet face_detection_yunet_2023mar (MIT),
SFace face_recognition_sface_2021dec (Apache-2.0). Needs opencv-python-headless,
numpy, paho-mqtt. All settings come from environment variables (see README.md).
"""
from __future__ import annotations

import base64
import hmac
import json
import logging
import os
import queue
import re
import shutil
import ssl
import threading
import time
import unicodedata
import urllib.parse
import urllib.request
import uuid
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

import cv2
import numpy as np

log = logging.getLogger("face")


def env(name: str, default: str = "") -> str:
    return os.environ.get(name, default).strip()


def env_f(name: str, default: float) -> float:
    try:
        return float(env(name, str(default)))
    except ValueError:
        return default


class Cfg:
    data = Path(env("DATA_DIR", "/data"))
    models = Path(env("MODEL_DIR", "/models"))
    camera_url = env("CAMERA_URL")                  # https://<board>/api/camera.jpg
    camera_token = env("CAMERA_TOKEN")
    camera_verify = env("CAMERA_VERIFY", "0") == "1"   # the board's certificate is self-signed
    frames = int(env_f("FRAMES", 4))                # frames per ring
    frame_gap = env_f("FRAME_GAP", 0.5)             # seconds between frames
    delay = env_f("DELAY", 0.0)                     # wait after the trigger
    threshold = env_f("THRESHOLD", 0.40)            # SFace cosine; OpenCV suggests 0.363
    min_face = int(env_f("MIN_FACE", 40))           # px, smaller faces are ignored
    det_conf = env_f("DET_CONF", 0.8)
    keep_events = int(env_f("KEEP_EVENTS", 200))
    mqtt_host = env("MQTT_HOST")
    mqtt_port = int(env_f("MQTT_PORT", 1883))
    mqtt_user = env("MQTT_USER")
    mqtt_pass = env("MQTT_PASS")
    triggers = [t.strip() for t in env("TRIGGER_TOPICS", "door/gong").split(",") if t.strip()]
    base = env("MQTT_BASE", "roboface").strip("/")
    discovery = env("HA_DISCOVERY", "homeassistant").strip("/")   # empty = off
    web_port = int(env_f("WEB_PORT", 8080))
    web_password = env("WEB_PASSWORD")
    cooldown = env_f("COOLDOWN", 5.0)               # triggers closer than this are ignored
    live_gap = env_f("LIVE_MIN_GAP", 0.4)           # live view: at most one camera frame per this


# ---------------------------------------------------------------------------------------
# models

class Engine:
    """YuNet + SFace. cv2 objects are not thread safe -> one lock around them."""

    def __init__(self, models: Path):
        self.lock = threading.Lock()
        self.det = cv2.FaceDetectorYN.create(str(models / "face_detection_yunet_2023mar.onnx"),
                                             "", (320, 320), Cfg.det_conf, 0.3, 50)
        self.rec = cv2.FaceRecognizerSF.create(str(models / "face_recognition_sface_2021dec.onnx"), "")

    def faces(self, img: np.ndarray, keep_small: bool = False) -> list[dict]:
        """All faces >= min_face: box, score, aligned 112x112 crop, normalised feature.
        keep_small: also the smaller ones, marked "small" (no feature) - for the live view."""
        h, w = img.shape[:2]
        out = []
        with self.lock:
            self.det.setInputSize((w, h))
            _, found = self.det.detect(img)
            if found is None:
                return out
            for f in found:
                if not np.isfinite(f).all():
                    continue
                if min(f[2], f[3]) < Cfg.min_face:
                    if keep_small:
                        out.append({"box": [int(v) for v in f[:4]], "det": float(f[14]), "small": True,
                                    "name": None, "score": 0.0})
                    continue
                crop = self.rec.alignCrop(img, f)
                feat = self.rec.feature(crop).reshape(-1).astype(np.float32)
                feat /= max(float(np.linalg.norm(feat)), 1e-6)
                out.append({"box": [int(v) for v in f[:4]], "det": float(f[14]),
                            "crop": crop, "feat": feat})
        out.sort(key=lambda d: -d["box"][2] * d["box"][3])      # biggest face first
        return out


# ---------------------------------------------------------------------------------------
# people + events on disk

NAME_RE = re.compile(r"^[\w .-]{1,40}$", re.UNICODE)


def clean_name(name: str) -> str:
    name = " ".join(str(name).split())
    if not NAME_RE.match(name) or name in (".", "..") or name.lower() in ("unknown", "none"):
        raise ValueError("name: 1-40 letters, digits, spaces, . - _")
    return name


def ascii_text(s: str) -> str:
    return unicodedata.normalize("NFKD", s).encode("ascii", "ignore").decode() or "?"


def jpeg(img: np.ndarray, q: int = 85) -> bytes:
    ok, buf = cv2.imencode(".jpg", img, [cv2.IMWRITE_JPEG_QUALITY, q])
    if not ok:
        raise RuntimeError("jpeg encode failed")
    return buf.tobytes()


class Store:
    def __init__(self, root: Path):
        self.lock = threading.RLock()
        self.people_dir = root / "people"
        self.events_dir = root / "events"
        self.people_dir.mkdir(parents=True, exist_ok=True)
        self.events_dir.mkdir(parents=True, exist_ok=True)
        self.people: dict[str, dict[str, np.ndarray]] = {}
        for d in sorted(self.people_dir.iterdir()):
            if d.is_dir():
                self.people[d.name] = {f.stem: np.load(f) for f in sorted(d.glob("*.npy"))}
        self.events: list[dict] = []
        for d in sorted(self.events_dir.iterdir()):
            try:
                self.events.append(json.loads((d / "event.json").read_text()))
            except (OSError, ValueError):
                shutil.rmtree(d, ignore_errors=True)
        self.events.sort(key=lambda e: e["time"])

    # people
    def add_person(self, name: str) -> str:
        name = clean_name(name)
        with self.lock:
            (self.people_dir / name).mkdir(exist_ok=True)
            self.people.setdefault(name, {})
        return name

    def add_sample(self, name: str, crop: np.ndarray, feat: np.ndarray) -> str:
        name = self.add_person(name)
        sid = time.strftime("%Y%m%d-%H%M%S-") + uuid.uuid4().hex[:6]
        with self.lock:
            d = self.people_dir / name
            (d / f"{sid}.jpg").write_bytes(jpeg(crop, 92))
            np.save(d / f"{sid}.npy", feat)
            self.people[name][sid] = feat
        return sid

    def del_sample(self, name: str, sid: str) -> None:
        with self.lock:
            if name not in self.people or sid not in self.people[name]:
                raise KeyError("no such sample")
            del self.people[name][sid]
            for ext in ("jpg", "npy"):
                (self.people_dir / name / f"{sid}.{ext}").unlink(missing_ok=True)

    def del_person(self, name: str) -> None:
        with self.lock:
            if name not in self.people:
                raise KeyError("no such person")
            del self.people[name]
            shutil.rmtree(self.people_dir / name, ignore_errors=True)

    def match(self, feat: np.ndarray) -> tuple[str | None, float]:
        """Best person by the best cosine similarity of any of their samples."""
        best, score = None, -1.0
        with self.lock:
            for name, samples in self.people.items():
                if samples:
                    s = float(np.max(np.stack(list(samples.values())) @ feat))
                    if s > score:
                        best, score = name, s
        if best is None or score < Cfg.threshold:
            return None, score
        return best, score

    # events
    def add_event(self, ev: dict, frame: np.ndarray, faces: list[dict]) -> None:
        with self.lock:
            d = self.events_dir / ev["id"]
            d.mkdir()
            (d / "frame.jpg").write_bytes(jpeg(frame))
            for i, f in enumerate(faces):
                (d / f"face{i}.jpg").write_bytes(jpeg(f["crop"], 92))
                np.save(d / f"face{i}.npy", f["feat"])
            (d / "event.json").write_text(json.dumps(ev))
            self.events.append(ev)
            while len(self.events) > Cfg.keep_events:
                old = self.events.pop(0)
                shutil.rmtree(self.events_dir / old["id"], ignore_errors=True)

    def event(self, eid: str) -> dict:
        with self.lock:
            for e in self.events:
                if e["id"] == eid:
                    return e
        raise KeyError("no such event")

    def del_event(self, eid: str) -> None:
        with self.lock:
            e = self.event(eid)
            self.events.remove(e)
            shutil.rmtree(self.events_dir / eid, ignore_errors=True)

    def assign(self, eid: str, i: int, name: str) -> str:
        with self.lock:
            e = self.event(eid)
            d = self.events_dir / eid
            if not 0 <= i < len(e["faces"]):
                raise KeyError("no such face")
            crop = cv2.imread(str(d / f"face{i}.jpg"))
            feat = np.load(d / f"face{i}.npy")
            sid = self.add_sample(name, crop, feat)
            e["faces"][i]["taught"] = clean_name(name)
            (d / "event.json").write_text(json.dumps(e))
            return sid


# ---------------------------------------------------------------------------------------
# camera

def fetch_frame(url: str | None = None) -> np.ndarray:
    url = url or Cfg.camera_url
    if not url:
        raise RuntimeError("CAMERA_URL is not set")
    req = urllib.request.Request(url, headers={"User-Agent": "robo-face"})
    if Cfg.camera_token:
        req.add_header("Authorization", "Bearer " + Cfg.camera_token)
    ctx = None
    if url.startswith("https:") and not Cfg.camera_verify:
        ctx = ssl.create_default_context()
        ctx.check_hostname = False
        ctx.verify_mode = ssl.CERT_NONE
    try:
        with urllib.request.urlopen(req, timeout=15, context=ctx) as r:
            data = r.read()
    except urllib.error.HTTPError as e:
        raise RuntimeError(f"camera: HTTP {e.code} {e.reason}") from None
    except (urllib.error.URLError, OSError) as e:
        raise RuntimeError(f"camera: {getattr(e, 'reason', e)}") from None
    img = cv2.imdecode(np.frombuffer(data, np.uint8), cv2.IMREAD_COLOR)
    if img is None:
        raise RuntimeError(f"camera: not a picture ({len(data)} bytes)")
    return img


# ---------------------------------------------------------------------------------------
# recognition

class Service:
    def __init__(self):
        self.engine = Engine(Cfg.models)
        self.store = Store(Cfg.data)
        self.busy = threading.Lock()
        self.last_trigger = 0.0
        self.last_error = ""
        self.last: dict | None = self.store.events[-1] if self.store.events else None
        self.mqtt = None
        self.jobs: queue.Queue = queue.Queue()
        self.live_lock = threading.Lock()
        self.live_at = 0.0
        self.live_jpg = b""
        self.live_info = ""
        threading.Thread(target=self._worker, name="recognize", daemon=True).start()

    def trigger(self, why: str) -> bool:
        """Queue a recognition (MQTT / button). Repeated triggers within COOLDOWN are dropped."""
        now = time.time()
        if now - self.last_trigger < Cfg.cooldown or self.busy.locked():
            log.info("trigger %s ignored (busy / cooldown)", why)
            return False
        self.last_trigger = now
        self.jobs.put(why)
        return True

    def _worker(self):
        while True:
            why = self.jobs.get()
            if Cfg.delay > 0:
                time.sleep(Cfg.delay)
            try:
                self.recognize(why)
            except Exception as e:          # keep the worker alive
                log.exception("recognize failed")
                self.last_error = str(e)

    def recognize(self, why: str, image: np.ndarray | None = None) -> dict:
        """Look at FRAMES frames (or the given image) and report who is there."""
        with self.busy:
            t0 = time.time()
            best = None                                  # (rank, frame, faces)
            errors = []
            n = 1 if image is not None else max(1, Cfg.frames)
            for k in range(n):
                if k:
                    time.sleep(Cfg.frame_gap)
                try:
                    frame = image if image is not None else fetch_frame()
                except RuntimeError as e:
                    errors.append(str(e))
                    continue
                faces = self.engine.faces(frame)
                for f in faces:
                    f["name"], f["score"] = self.store.match(f["feat"])
                known = [f["score"] for f in faces if f["name"]]
                # rank: a known face beats an unknown one, then the better score / more faces
                rank = (1 if known else 0, max(known) if known else 0.0, len(faces),
                        max((f["box"][2] for f in faces), default=0))
                if best is None or rank > best[0]:
                    best = (rank, frame, faces)
                if known and max(known) >= Cfg.threshold + 0.1:
                    break                                # sure enough, stop early
            if best is None:
                self.last_error = errors[-1] if errors else "no frame"
                res = {"time": time.strftime("%Y-%m-%d %H:%M:%S"), "trigger": why, "name": "error",
                       "error": self.last_error, "faces": []}
                self.publish(res, None)
                return res
            _, frame, faces = best
            names = [f["name"] for f in faces if f["name"]]
            top = max((f for f in faces if f["name"]), key=lambda f: f["score"], default=None)
            ev = {
                "id": time.strftime("%Y%m%d-%H%M%S-") + uuid.uuid4().hex[:6],
                "time": time.strftime("%Y-%m-%d %H:%M:%S"),
                "trigger": why,
                "name": top["name"] if top else ("unknown" if faces else "none"),
                "score": round(top["score"], 3) if top else (round(max(f["score"] for f in faces), 3) if faces else 0),
                "people": sorted(set(names)),
                "unknown": sum(1 for f in faces if not f["name"]),
                "faces": [{"box": f["box"], "name": f["name"] or "", "score": round(f["score"], 3)} for f in faces],
                "ms": int((time.time() - t0) * 1000),
            }
            shown = self.draw(frame, faces)
            self.store.add_event(ev, shown, faces)
            self.last, self.last_error = ev, ""
            log.info("%s: %s (%.2f) faces %d in %d ms", why, ev["name"], ev["score"], len(faces), ev["ms"])
            self.publish(ev, shown)
            return ev

    def live(self) -> tuple[bytes, str]:
        """Live view for the web page: a fresh camera frame with the faces marked, plus a short
        text for the page (faces found, too small, upside down?). Shared by all viewers:
        a frame younger than LIVE_MIN_GAP is reused."""
        with self.live_lock:
            if time.time() - self.live_at < Cfg.live_gap and self.live_jpg:
                return self.live_jpg, self.live_info
            frame = fetch_frame()
            faces = self.engine.faces(frame, keep_small=True)
            for f in faces:
                if not f.get("small"):
                    f["name"], f["score"] = self.store.match(f["feat"])
            big = [f for f in faces if not f.get("small")]
            small = [f for f in faces if f.get("small")]
            info = (f"{frame.shape[1]}x{frame.shape[0]}, faces: {len(big)}"
                    + (" (" + ", ".join(ascii_text(f["name"]) if f["name"] else "unknown" for f in big) + ")" if big else ""))
            if small:
                info += f"; {len(small)} too small (< {Cfg.min_face} px, come closer)"
            if not faces and self.engine.faces(cv2.rotate(frame, cv2.ROTATE_180), keep_small=True):
                info += "; a face is there UPSIDE DOWN - turn the picture over on the board (cam flip / web camera page)"
            img = self.draw(frame, faces)
            if img.shape[1] > 960:
                img = cv2.resize(img, (960, img.shape[0] * 960 // img.shape[1]), interpolation=cv2.INTER_AREA)
            self.live_jpg, self.live_info, self.live_at = jpeg(img, 75), info, time.time()
            return self.live_jpg, info

    @staticmethod
    def draw(frame: np.ndarray, faces: list[dict]) -> np.ndarray:
        img = frame.copy()
        th = max(1, img.shape[1] // 400)
        for f in faces:
            x, y, w, h = f["box"]
            col = (150, 150, 150) if f.get("small") else (60, 200, 60) if f["name"] else (40, 40, 230)
            cv2.rectangle(img, (x, y), (x + w, y + h), col, 2 * th)
            label = (f"small {min(w, h)}px" if f.get("small") else
                     f"{ascii_text(f['name'])} {f['score']:.2f}" if f["name"] else f"? {f['score']:.2f}")
            sc = 0.5 * th
            (tw, tht), _ = cv2.getTextSize(label, cv2.FONT_HERSHEY_SIMPLEX, sc, th)
            y0 = max(tht + 4, y - 4)
            cv2.rectangle(img, (x, y0 - tht - 4), (x + tw + 4, y0 + 2), col, -1)
            cv2.putText(img, label, (x + 2, y0 - 2), cv2.FONT_HERSHEY_SIMPLEX, sc, (255, 255, 255), th, cv2.LINE_AA)
        return img

    def publish(self, ev: dict, shown: np.ndarray | None) -> None:
        if self.mqtt:
            self.mqtt.result(ev, shown)


# ---------------------------------------------------------------------------------------
# MQTT + Home Assistant discovery

class Mqtt:
    def __init__(self, svc: Service):
        import paho.mqtt.client as mqtt
        self.svc = svc
        self.b = Cfg.base
        self.c = mqtt.Client(mqtt.CallbackAPIVersion.VERSION2, client_id=f"robo-face-{uuid.uuid4().hex[:6]}")
        if Cfg.mqtt_user:
            self.c.username_pw_set(Cfg.mqtt_user, Cfg.mqtt_pass or None)
        self.c.will_set(f"{self.b}/status", "offline", retain=True)
        self.c.on_connect = self.on_connect
        self.c.on_message = self.on_message
        self.c.on_disconnect = lambda *a: log.warning("MQTT disconnected")
        self.connected = False
        self.c.reconnect_delay_set(2, 60)
        self.c.connect_async(Cfg.mqtt_host, Cfg.mqtt_port, 60)
        self.c.loop_start()

    def on_connect(self, c, _u, _f, rc, _p=None):
        self.connected = not rc.is_failure
        if rc.is_failure:
            log.warning("MQTT connect failed: %s", rc)
            return
        log.info("MQTT connected to %s, triggers %s", Cfg.mqtt_host, Cfg.triggers)
        for t in Cfg.triggers + [f"{self.b}/cmd"]:
            c.subscribe(t)
        c.publish(f"{self.b}/status", "online", retain=True)
        self.discovery()
        if self.svc.last:
            c.publish(f"{self.b}/name", self.svc.last["name"], retain=True)

    def on_message(self, _c, _u, msg):
        if msg.topic == f"{self.b}/cmd":
            if msg.payload.decode(errors="replace").strip().lower() in ("", "recognize", "press"):
                self.svc.trigger("mqtt cmd")
            return
        self.svc.trigger(f"mqtt {msg.topic}")

    def result(self, ev: dict, shown: np.ndarray | None) -> None:
        self.c.publish(f"{self.b}/result", json.dumps(ev, ensure_ascii=False))
        self.c.publish(f"{self.b}/name", ev["name"], retain=True)
        if shown is not None:
            self.c.publish(f"{self.b}/snapshot", jpeg(shown, 80), retain=True)

    def discovery(self) -> None:
        if not Cfg.discovery:
            return
        dev = {"identifiers": ["robo_face"], "name": "Robo Face", "manufacturer": "RoboOS",
               "model": "face-server"}
        avail = {"availability_topic": f"{self.b}/status"}
        items = {
            "sensor/robo_face/name": {
                "name": "Person at the door", "unique_id": "robo_face_name", "icon": "mdi:face-recognition",
                "state_topic": f"{self.b}/name", "json_attributes_topic": f"{self.b}/result"},
            "camera/robo_face/snapshot": {
                "name": "Last face", "unique_id": "robo_face_snapshot", "topic": f"{self.b}/snapshot"},
            "button/robo_face/recognize": {
                "name": "Recognize now", "unique_id": "robo_face_recognize", "icon": "mdi:face-recognition",
                "command_topic": f"{self.b}/cmd", "payload_press": "recognize"},
        }
        for path, cfg in items.items():
            cfg.update(avail, device=dev)
            self.c.publish(f"{Cfg.discovery}/{path}/config", json.dumps(cfg), retain=True)


# ---------------------------------------------------------------------------------------
# web

PAGE = (Path(__file__).with_name("page.html")).read_text(encoding="utf-8")


class Web(BaseHTTPRequestHandler):
    svc: Service = None  # type: ignore[assignment]
    server_version = "RoboFace"

    def log_message(self, fmt, *args):
        log.debug("web: " + fmt, *args)

    # helpers
    def send(self, code: int, body: bytes, ctype: str, extra: dict | None = None) -> None:
        self.send_response(code)
        self.send_header("Content-Type", ctype)
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Cache-Control", "no-store")
        for k, v in (extra or {}).items():
            self.send_header(k, v)
        self.end_headers()
        if self.command != "HEAD":
            self.wfile.write(body)

    def json(self, obj, code: int = 200) -> None:
        self.send(code, json.dumps(obj, ensure_ascii=False).encode(), "application/json; charset=utf-8")

    def err(self, code: int, msg: str) -> None:
        self.json({"error": msg}, code)

    def body(self, limit: int = 20 << 20) -> bytes:
        n = int(self.headers.get("Content-Length") or 0)
        if n > limit:
            raise ValueError("too big")
        return self.rfile.read(n) if n else b""

    def authed(self) -> bool:
        if not Cfg.web_password:
            return True
        h = self.headers.get("Authorization", "")
        if h.startswith("Basic "):
            try:
                pw = base64.b64decode(h[6:]).decode().split(":", 1)[1]
                if hmac.compare_digest(pw.encode(), Cfg.web_password.encode()):
                    return True
            except (ValueError, IndexError):
                pass
        self.send(401, b"login needed", "text/plain", {"WWW-Authenticate": 'Basic realm="Robo Face"'})
        return False

    def parts(self) -> tuple[list[str], dict]:
        u = urllib.parse.urlsplit(self.path)
        return [urllib.parse.unquote(p) for p in u.path.split("/") if p], urllib.parse.parse_qs(u.query)

    def route(self, method: str) -> None:
        if not self.authed():
            return
        p, q = self.parts()
        s = self.svc
        st = s.store
        try:
            if method == "GET" and not p:
                return self.send(200, PAGE.encode(), "text/html; charset=utf-8")
            if method == "GET" and p == ["api", "state"]:
                with st.lock:
                    people = [{"name": n, "samples": sorted(v)} for n, v in sorted(st.people.items())]
                    events = list(reversed(st.events[-60:]))
                return self.json({"people": people, "events": events, "busy": s.busy.locked(),
                                  "error": s.last_error, "threshold": Cfg.threshold,
                                  "camera": bool(Cfg.camera_url),
                                  "mqtt": bool(s.mqtt and s.mqtt.connected), "triggers": Cfg.triggers})
            if p[:1] == ["img"] and method == "GET":
                if len(p) == 4 and p[1] == "people":
                    name, sid = clean_name(p[2]), p[3]
                    f = st.people_dir / name / f"{sid}.jpg"
                elif len(p) == 4 and p[1] == "events":
                    f = st.events_dir / p[2] / p[3]
                    if not re.fullmatch(r"(frame|face\d+)\.jpg", p[3]):
                        return self.err(404, "no such picture")
                else:
                    return self.err(404, "no such picture")
                if not re.fullmatch(r"[\w-]+(\.jpg)?", p[3]) or not f.is_file():
                    return self.err(404, "no such picture")
                if f.parent.parent.resolve() not in (st.people_dir.resolve(), st.events_dir.resolve()):
                    return self.err(404, "no such picture")
                return self.send(200, f.read_bytes(), "image/jpeg")
            if method == "POST" and p == ["api", "recognize"]:
                data = self.body()
                if data:
                    img = cv2.imdecode(np.frombuffer(data, np.uint8), cv2.IMREAD_COLOR)
                    if img is None:
                        return self.err(400, "not a picture")
                    return self.json(s.recognize("web upload", img))
                if q.get("url"):
                    return self.json(s.recognize("web url", fetch_frame(q["url"][0])))
                if s.busy.locked():
                    return self.err(409, "busy")
                return self.json(s.recognize("web"))
            if method == "POST" and p == ["api", "people"]:
                name = st.add_person(json.loads(self.body() or b"{}").get("name", ""))
                return self.json({"ok": True, "name": name})
            if len(p) >= 3 and p[:2] == ["api", "people"]:
                name = clean_name(p[2])
                if method == "DELETE" and len(p) == 3:
                    st.del_person(name)
                    return self.json({"ok": True})
                if method == "DELETE" and len(p) == 4:
                    st.del_sample(name, p[3])
                    return self.json({"ok": True})
                if method == "POST" and len(p) == 4 and p[3] in ("photo", "snap"):
                    img = (cv2.imdecode(np.frombuffer(self.body(), np.uint8), cv2.IMREAD_COLOR)
                           if p[3] == "photo" else fetch_frame())
                    if img is None:
                        return self.err(400, "not a picture")
                    faces = s.engine.faces(img)
                    if not faces:
                        return self.err(422, "no face found (or smaller than %d px)" % Cfg.min_face)
                    sid = st.add_sample(name, faces[0]["crop"], faces[0]["feat"])
                    return self.json({"ok": True, "sample": sid, "faces": len(faces)})
            if len(p) >= 3 and p[:2] == ["api", "events"]:
                if method == "DELETE" and len(p) == 3:
                    st.del_event(p[2])
                    return self.json({"ok": True})
                if method == "POST" and len(p) == 4 and p[3] == "assign":
                    b = json.loads(self.body() or b"{}")
                    sid = st.assign(p[2], int(b.get("face", 0)), b.get("name", ""))
                    return self.json({"ok": True, "sample": sid})
            if method == "GET" and p == ["api", "live.jpg"]:
                jpg, info = s.live()
                return self.send(200, jpg, "image/jpeg", {"X-Faces": info})
            if method == "GET" and p == ["healthz"]:
                return self.json({"ok": True})
            return self.err(404, "not found")
        except KeyError as e:
            return self.err(404, str(e.args[0]) if e.args else "not found")
        except (ValueError, RuntimeError) as e:
            return self.err(400, str(e))

    def do_GET(self):
        self.route("GET")

    def do_HEAD(self):
        self.route("GET")

    def do_POST(self):
        self.route("POST")

    def do_DELETE(self):
        self.route("DELETE")


def main() -> None:
    logging.basicConfig(level=logging.INFO, format="%(asctime)s %(levelname)s %(message)s")
    svc = Service()
    log.info("people: %s, events: %d, threshold %.2f",
             {n: len(v) for n, v in svc.store.people.items()}, len(svc.store.events), Cfg.threshold)
    if Cfg.mqtt_host:
        svc.mqtt = Mqtt(svc)
    else:
        log.warning("MQTT_HOST not set - only the web page triggers a recognition")
    if not Cfg.camera_url:
        log.warning("CAMERA_URL not set - only uploaded pictures can be recognised")
    Web.svc = svc
    srv = ThreadingHTTPServer(("0.0.0.0", Cfg.web_port), Web)
    log.info("web on port %d", Cfg.web_port)
    srv.serve_forever()


if __name__ == "__main__":
    main()
