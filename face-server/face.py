#!/usr/bin/env python3
"""Robo Face - face recognition for the RoboOS doorbell.

On a ring (MQTT trigger topic, the web button or POST /api/recognize) it takes a few
frames from that camera (a RoboOS board /api/camera.jpg with the API token, any http(s)
snapshot URL with user:pass, or an RTSP stream), finds faces with YuNet,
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
    base = env("MQTT_BASE", "roboface").strip("/")
    discovery = env("HA_DISCOVERY", "homeassistant").strip("/")   # empty = off
    web_port = int(env_f("WEB_PORT", 8080))
    web_password = env("WEB_PASSWORD")
    cooldown = env_f("COOLDOWN", 5.0)               # triggers closer than this are ignored
    live_gap = env_f("LIVE_MIN_GAP", 0.4)           # live view: at most one camera frame per this
    rtsp_idle = env_f("RTSP_IDLE", 20.0)             # an RTSP stream is closed after this many s unused
    photo_wait = env_f("PHOTO_WAIT", 8.0)           # a ring waits this long (from the trigger) for the doorbell's photo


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
# cameras

os.environ.setdefault("OPENCV_FFMPEG_CAPTURE_OPTIONS", "rtsp_transport;tcp|stimeout;5000000")
CAM_ID = re.compile(r"^[a-z0-9_-]{1,24}$")


def mask_url(url: str) -> str:
    """The URL without a password (user:pass@ -> user:***@) - safe to show on the page."""
    return re.sub(r"//([^/:@]+):[^/@]*@", r"//\1:***@", url)


def http_open(url: str, token: str = "", data: bytes | None = None, timeout: float = 15):
    """Open an http(s) URL like a camera: Bearer token (RoboOS) or user:pass@ in the URL (basic or digest),
    the certificate not checked (CAMERA_VERIFY=1 does). data = POST body."""
    u = urllib.parse.urlsplit(url)
    if u.scheme not in ("http", "https"):
        raise RuntimeError("camera: the URL must start with http:// or https://")
    handlers: list = []
    if u.scheme == "https" and not Cfg.camera_verify:
        ctx = ssl.create_default_context()
        ctx.check_hostname = False
        ctx.verify_mode = ssl.CERT_NONE
        handlers.append(urllib.request.HTTPSHandler(context=ctx))
    if u.username is not None:
        host = u.hostname + (f":{u.port}" if u.port else "")
        url = urllib.parse.urlunsplit((u.scheme, host, u.path, u.query, ""))
        pm = urllib.request.HTTPPasswordMgrWithDefaultRealm()
        pm.add_password(None, url, urllib.parse.unquote(u.username), urllib.parse.unquote(u.password or ""))
        handlers += [urllib.request.HTTPBasicAuthHandler(pm), urllib.request.HTTPDigestAuthHandler(pm)]
    req = urllib.request.Request(url, data=data, headers={"User-Agent": "robo-face"})
    if data is not None:
        req.add_header("Content-Type", "application/json")
    if token:
        req.add_header("Authorization", "Bearer " + token)
    return urllib.request.build_opener(*handlers).open(req, timeout=timeout)


def fetch_frame(url: str, token: str = "") -> np.ndarray:
    """One JPEG / PNG snapshot over http(s) (see http_open)."""
    try:
        with http_open(url, token) as r:
            data = r.read(30 << 20)
    except urllib.error.HTTPError as e:
        raise RuntimeError(f"camera: HTTP {e.code} {e.reason}") from None
    except (urllib.error.URLError, OSError, ValueError) as e:
        raise RuntimeError(f"camera: {getattr(e, 'reason', e)}") from None
    img = cv2.imdecode(np.frombuffer(data, np.uint8), cv2.IMREAD_COLOR)
    if img is None:
        raise RuntimeError(f"camera: not a picture ({len(data)} bytes)")
    return img


class StreamReader:
    """RTSP (or any stream OpenCV/ffmpeg opens): a thread keeps only the newest frame while somebody
    asks for frames, and closes the stream RTSP_IDLE seconds after the last request."""

    def __init__(self, url: str):
        self.url = url
        self.cv = threading.Condition()
        self.frame: np.ndarray | None = None
        self.at = 0.0
        self.used = time.time()
        self.error = ""
        self.alive = True
        threading.Thread(target=self._run, name="stream", daemon=True).start()

    def _run(self) -> None:
        try:
            while time.time() - self.used < Cfg.rtsp_idle:
                cap = cv2.VideoCapture(self.url, cv2.CAP_FFMPEG)
                if not cap.isOpened():
                    self.error = "camera: cannot open the stream"
                    time.sleep(3)
                    continue
                try:
                    while time.time() - self.used < Cfg.rtsp_idle:
                        ok, img = cap.read()
                        if not ok or img is None:
                            self.error = "camera: the stream stopped"
                            break
                        with self.cv:
                            self.frame, self.at, self.error = img, time.time(), ""
                            self.cv.notify_all()
                finally:
                    cap.release()
                time.sleep(1)
        finally:
            self.alive = False

    def get(self, timeout: float = 12.0) -> np.ndarray:
        """A frame at most 1 s old (waits for the stream to open)."""
        self.used = t0 = time.time()
        with self.cv:
            while self.frame is None or time.time() - self.at > 1.0:
                left = timeout - (time.time() - t0)
                if left <= 0 or not self.alive:
                    raise RuntimeError(self.error or "camera: no frame from the stream")
                self.cv.wait(min(left, 0.5))
            return self.frame


class Camera:
    def __init__(self, cid: str, url: str, token: str = "", triggers=(), name: str = "", source: str = "web",
                 photo_topic: str = ""):
        if not CAM_ID.match(cid):
            raise ValueError("camera id: 1-24 of a-z 0-9 _ -")
        scheme = urllib.parse.urlsplit(url).scheme
        if scheme not in ("http", "https", "rtsp", "rtsps"):
            raise ValueError("camera URL: http(s):// snapshot or rtsp:// stream")
        self.id, self.url, self.token, self.source = cid, url, token, source
        self.name = " ".join(str(name).split())[:40] or cid
        self.triggers = [t.strip() for t in triggers if t.strip()]
        self.photo_topic = photo_topic.strip()            # MQTT topic where the doorbell sends ITS photo of a ring
        if any(c in self.photo_topic for c in "+#"):
            raise ValueError("photo topic: one exact topic (no + or #)")
        self.photo_cv = threading.Condition()
        self.photo_at = 0.0                               # when the last doorbell photo arrived
        self.photo: np.ndarray | None = None
        self.stream = scheme.startswith("rtsp")
        self.reader: StreamReader | None = None
        self.rlock = threading.Lock()
        self.busy = threading.Lock()                      # one recognition per camera at a time
        self.last_trigger = 0.0
        self.last_error = ""
        self.live_lock = threading.Lock()
        self.live_at = 0.0
        self.live_jpg = b""
        self.live_info = ""

    def grab(self) -> np.ndarray:
        if not self.stream:
            return fetch_frame(self.url, self.token)
        with self.rlock:
            if self.reader is None or not self.reader.alive:
                self.reader = StreamReader(self.url)
            r = self.reader
        return r.get()

    def public(self) -> dict:
        return {"id": self.id, "name": self.name, "url": mask_url(self.url), "token": bool(self.token),
                "triggers": self.triggers, "source": self.source, "busy": self.busy.locked(),
                "error": self.last_error, "photo_topic": self.photo_topic,
                "photo_age": int(time.time() - self.photo_at) if self.photo_at else None,
                "board": self.board_url() is not None}

    def saved(self) -> dict:
        return {"id": self.id, "name": self.name, "url": self.url, "token": self.token, "triggers": self.triggers,
                "photo_topic": self.photo_topic}

    def got_photo(self, img: np.ndarray) -> None:
        with self.photo_cv:
            self.photo, self.photo_at = img, time.time()
            self.photo_cv.notify_all()

    def wait_photo(self, since: float, until: float) -> np.ndarray | None:
        """The doorbell's photo that arrived after `since` (the trigger), waiting at most until `until`."""
        with self.photo_cv:
            while self.photo_at < since:
                left = until - time.time()
                if left <= 0:
                    return None
                self.photo_cv.wait(left)
            return self.photo

    def board_url(self) -> str | None:
        """A RoboOS board (URL .../api/camera.jpg or .mjpg) -> its /api/doorbell, else None."""
        u = urllib.parse.urlsplit(self.url)
        if u.scheme in ("http", "https") and re.search(r"/api/camera\.(jpg|mjpg)$", u.path):
            return urllib.parse.urlunsplit((u.scheme, u.netloc, u.path.rsplit("/", 1)[0] + "/doorbell", "", ""))
        return None


class Cameras:
    """Cameras from the stack (CAMERAS, or the old CAMERA_URL = camera 'door') + the ones added on the
    web page (DATA_DIR/cameras.json). Stack cameras can only be changed in the stack."""

    def __init__(self, path: Path):
        self.path = path
        self.lock = threading.RLock()
        self.cams: dict[str, Camera] = {}
        if env("CAMERA_URL"):
            self._add(Camera("door", env("CAMERA_URL"), env("CAMERA_TOKEN"),
                             env("TRIGGER_TOPICS", "door/gong").split(","), env("CAMERA_NAME", "Door"), "stack",
                             env("PHOTO_TOPIC")))
        # CAMERAS="garden|https://board2/api/camera.jpg|token|garden/gong|Garden|roboos/board2/camera;gate|rtsp://u:p@cam/stream1||gate/bell"
        for item in env("CAMERAS").replace("\n", ";").split(";"):
            if item.strip():
                f = [x.strip() for x in item.split("|")] + ["", "", "", "", ""]
                try:
                    self._add(Camera(f[0], f[1], f[2], f[3].split(","), f[4] or f[0], "stack", f[5]))
                except ValueError as e:
                    log.error("CAMERAS %s: %s", f[0], e)
        try:
            for c in json.loads(path.read_text()):
                if c.get("id") not in self.cams:
                    self._add(Camera(c["id"], c["url"], c.get("token", ""), c.get("triggers", []), c.get("name", ""), "web",
                                     c.get("photo_topic", "")))
        except FileNotFoundError:
            pass
        except (ValueError, KeyError, TypeError) as e:
            log.error("%s: %s", path, e)

    def _add(self, cam: Camera) -> None:
        self.cams[cam.id] = cam

    def _save(self) -> None:
        tmp = self.path.with_suffix(".tmp")
        tmp.write_text(json.dumps([c.saved() for c in self.cams.values() if c.source == "web"], indent=1))
        os.replace(tmp, self.path)

    def get(self, cid: str | None) -> Camera:
        with self.lock:
            if not cid:
                if not self.cams:
                    raise RuntimeError("no camera set up (add one on the page or CAMERA_URL in the stack)")
                return next(iter(self.cams.values()))
            if cid not in self.cams:
                raise KeyError("no such camera")
            return self.cams[cid]

    def all(self) -> list[Camera]:
        with self.lock:
            return list(self.cams.values())

    def put(self, d: dict) -> Camera:
        with self.lock:
            cid = str(d.get("id", "")).strip().lower()
            old = self.cams.get(cid)
            if old and old.source != "web":
                raise ValueError("this camera comes from the stack - change it there")
            token = d["token"] if isinstance(d.get("token"), str) and d["token"] != "" else (old.token if old else "")
            if d.get("token") is False:
                token = ""
            url = str(d.get("url", "")).strip()
            if "***@" in url:                                # the page shows the password as ***
                m = re.search(r"//[^/:@]*:([^/@]*)@", old.url) if old else None
                if not m:
                    raise ValueError("type the password into the URL again")
                url = re.sub(r"(//[^/:@]*:)\*\*\*@", lambda x: x.group(1) + m.group(1) + "@", url, count=1)
            trig = d.get("triggers", [])
            if isinstance(trig, str):
                trig = trig.split(",")
            cam = Camera(cid, url, token, trig, d.get("name", ""), "web", str(d.get("photo_topic", "")))
            self.cams[cid] = cam
            self._save()
            return cam

    def delete(self, cid: str) -> None:
        with self.lock:
            cam = self.get(cid)
            if cam.source != "web":
                raise ValueError("this camera comes from the stack - remove it there")
            del self.cams[cid]
            self._save()

    def for_topic(self, topic: str) -> list[Camera]:
        import paho.mqtt.client as mqtt
        return [c for c in self.all() if any(mqtt.topic_matches_sub(t, topic) for t in c.triggers)]

    def triggers(self) -> set[str]:
        return {t for c in self.all() for t in c.triggers}

    def photo_topics(self) -> set[str]:
        return {c.photo_topic for c in self.all() if c.photo_topic}

    def for_photo(self, topic: str) -> list[Camera]:
        return [c for c in self.all() if c.photo_topic == topic]


# ---------------------------------------------------------------------------------------
# recognition

class Service:
    def __init__(self):
        self.engine = Engine(Cfg.models)
        self.store = Store(Cfg.data)
        self.cams = Cameras(Cfg.data / "cameras.json")
        self.upload_lock = threading.Lock()
        self.last_error = ""
        self.mqtt = None

    def trigger(self, cam: Camera, why: str, ring: bool = False) -> bool:
        """Start a recognition on one camera (MQTT / button) in its own thread.
        A camera that is busy, or was triggered less than COOLDOWN s ago, ignores it."""
        now = time.time()
        if now - cam.last_trigger < Cfg.cooldown or cam.busy.locked():
            log.info("%s: trigger %s ignored (busy / cooldown)", cam.id, why)
            return False
        cam.last_trigger = now

        def job():
            if Cfg.delay > 0:
                time.sleep(Cfg.delay)
            try:
                self.recognize(cam, why, ring_at=now if ring else 0.0)
            except Exception as e:          # keep going
                log.exception("recognize failed")
                cam.last_error = str(e)
        threading.Thread(target=job, name=f"rec-{cam.id}", daemon=True).start()
        return True

    def recognize(self, cam: Camera | None, why: str, image: np.ndarray | None = None, ring_at: float = 0.0) -> dict:
        """Look at FRAMES frames of a camera (or the given image) and report who is there.
        ring_at = a ring triggered at that time: the doorbell's own MQTT photo (photo_topic) is used too."""
        with (cam.busy if cam else self.upload_lock):
            t0 = time.time()
            best = None                                  # (rank, frame, faces, source)
            errors = []

            def look(frame: np.ndarray, src: str) -> bool:
                """Rank one frame; True = sure enough, stop."""
                nonlocal best
                faces = self.engine.faces(frame)
                for f in faces:
                    f["name"], f["score"] = self.store.match(f["feat"])
                known = [f["score"] for f in faces if f["name"]]
                # rank: a known face beats an unknown one, then the better score / more faces
                rank = (1 if known else 0, max(known) if known else 0.0, len(faces),
                        max((f["box"][2] for f in faces), default=0))
                if best is None or rank > best[0]:
                    best = (rank, frame, faces, src)
                return bool(known) and max(known) >= Cfg.threshold + 0.1

            use_photo = bool(cam and ring_at and cam.photo_topic and image is None)
            sure = False
            n = 1 if image is not None else max(1, Cfg.frames)
            for k in range(n):
                if use_photo and cam.photo_at >= ring_at:  # the doorbell's photo is already here: look at it first
                    use_photo = False
                    if look(cam.photo, "doorbell photo"):
                        sure = True
                        break
                if k:
                    time.sleep(Cfg.frame_gap)
                try:
                    frame = image if image is not None else cam.grab()
                except RuntimeError as e:
                    errors.append(str(e))
                    continue
                if look(frame, "camera"):
                    sure = True
                    break                                # sure enough, stop early
            if use_photo and not sure:                   # wait for the doorbell's photo (taken AT the press)
                ph = cam.wait_photo(ring_at, ring_at + Cfg.photo_wait)
                if ph is not None:
                    look(ph, "doorbell photo")
                else:
                    log.info("%s: no doorbell photo on %s within %.0f s", cam.id, cam.photo_topic, Cfg.photo_wait)
            if best is None:
                err = errors[-1] if errors else "no frame"
                if cam:
                    cam.last_error = err
                res = {"time": time.strftime("%Y-%m-%d %H:%M:%S"), "trigger": why, "name": "error",
                       "camera": cam.id if cam else "", "error": err, "faces": [], "people": []}
                self.publish(res, None, cam)
                return res
            _, frame, faces, src = best
            names = [f["name"] for f in faces if f["name"]]
            top = max((f for f in faces if f["name"]), key=lambda f: f["score"], default=None)
            ev = {
                "id": time.strftime("%Y%m%d-%H%M%S-") + uuid.uuid4().hex[:6],
                "time": time.strftime("%Y-%m-%d %H:%M:%S"),
                "trigger": why,
                "camera": cam.id if cam else "",
                "camera_name": cam.name if cam else "upload",
                "name": top["name"] if top else ("unknown" if faces else "none"),
                "score": round(top["score"], 3) if top else (round(max(f["score"] for f in faces), 3) if faces else 0),
                "people": sorted(set(names)),
                "unknown": sum(1 for f in faces if not f["name"]),
                "faces": [{"box": f["box"], "name": f["name"] or "", "score": round(f["score"], 3)} for f in faces],
                "source": src,
                "ms": int((time.time() - t0) * 1000),
            }
            shown = self.draw(frame, faces)
            self.store.add_event(ev, shown, faces)
            if cam:
                cam.last_error = ""
            log.info("%s %s: %s (%.2f) faces %d in %d ms", ev["camera"] or "upload", why, ev["name"],
                     ev["score"], len(faces), ev["ms"])
            self.publish(ev, shown, cam)
            return ev

    def simulate_ring(self, cam: Camera) -> dict:
        """'Ring (test)': a RoboOS board rings for real (POST /api/doorbell: gong, photo, MQTT - and its trigger
        topic starts the recognition here); otherwise the trigger topic is published, or the ring runs here."""
        bu = cam.board_url()
        if bu:
            try:
                with http_open(bu, cam.token, b'{"cmd":"ring"}', timeout=10) as r:
                    r.read(4096)
                log.info("%s: simulated ring on the board %s", cam.id, mask_url(bu))
                if not cam.triggers or not (self.mqtt and self.mqtt.connected):   # nothing would start us
                    self.trigger(cam, "simulated ring", ring=True)
                return {"ok": True, "how": "board"}
            except urllib.error.HTTPError as e:
                if e.code in (401, 403):
                    raise RuntimeError(f"the board refused the ring: HTTP {e.code} (API token?)") from None
                if e.code != 404:                         # 404 = an older kernel without /api/doorbell
                    raise RuntimeError(f"the board: HTTP {e.code} {e.reason}") from None
            except (urllib.error.URLError, OSError) as e:
                raise RuntimeError(f"the board: {getattr(e, 'reason', e)}") from None
        if cam.triggers and self.mqtt and self.mqtt.connected and not any(c in cam.triggers[0] for c in "+#"):
            self.mqtt.c.publish(cam.triggers[0], "ring (test)")
            return {"ok": True, "how": "mqtt", "topic": cam.triggers[0]}
        cam.last_trigger = 0.0                           # a test press is not held back by the cooldown
        if not self.trigger(cam, "simulated ring", ring=True):
            raise RuntimeError("busy")
        return {"ok": True, "how": "here"}

    def live(self, cam: Camera) -> tuple[bytes, str]:
        """Live view for the web page: a fresh camera frame with the faces marked, plus a short
        text for the page (faces found, too small, upside down?). Shared by all viewers:
        a frame younger than LIVE_MIN_GAP is reused."""
        with cam.live_lock:
            if time.time() - cam.live_at < Cfg.live_gap and cam.live_jpg:
                return cam.live_jpg, cam.live_info
            frame = cam.grab()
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
            cam.live_jpg, cam.live_info, cam.live_at = jpeg(img, 75), info, time.time()
            return cam.live_jpg, info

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

    def publish(self, ev: dict, shown: np.ndarray | None, cam: Camera | None) -> None:
        if self.mqtt:
            self.mqtt.result(ev, shown, cam)


# ---------------------------------------------------------------------------------------
# MQTT + Home Assistant discovery

class Mqtt:
    """roboface/<camera>/name|result|snapshot per camera, roboface/name|result|snapshot = the last
    of any camera; roboface/<camera>/cmd or roboface/cmd ("recognize [camera]") start one."""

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
        self.subs: set[str] = set()
        self.announced: set[str] = set()
        self.c.reconnect_delay_set(2, 60)
        self.c.connect_async(Cfg.mqtt_host, Cfg.mqtt_port, 60)
        self.c.loop_start()

    def on_connect(self, c, _u, _f, rc, _p=None):
        self.connected = not rc.is_failure
        if rc.is_failure:
            log.warning("MQTT connect failed: %s", rc)
            return
        log.info("MQTT connected to %s", Cfg.mqtt_host)
        self.subs = set()
        c.publish(f"{self.b}/status", "online", retain=True)
        self.refresh()

    def refresh(self) -> None:
        """(Re)subscribe the trigger topics and announce the cameras after a change."""
        if not self.connected:
            return
        want = self.svc.cams.triggers() | self.svc.cams.photo_topics() | {f"{self.b}/cmd", f"{self.b}/+/cmd"}
        for t in self.subs - want:
            self.c.unsubscribe(t)
        for t in want - self.subs:
            self.c.subscribe(t)
        self.subs = want
        log.info("MQTT triggers: %s", sorted(self.svc.cams.triggers()))
        self.discovery()

    def on_message(self, _c, _u, msg):
        cams = self.svc.cams
        pcams = cams.for_photo(msg.topic)
        if pcams:                                        # the doorbell's photo (retained = an old one: skipped)
            if not msg.retain:
                img = cv2.imdecode(np.frombuffer(msg.payload, np.uint8), cv2.IMREAD_COLOR)
                if img is None:
                    log.warning("MQTT %s: not a picture (%d bytes)", msg.topic, len(msg.payload))
                else:
                    for cam in pcams:
                        cam.got_photo(img)
            if msg.topic not in cams.triggers():
                return
        pay = msg.payload.decode(errors="replace").strip()
        parts = msg.topic.split("/")
        try:
            if msg.topic == f"{self.b}/cmd":
                w = pay.split()
                if w and w[0].lower() not in ("recognize", "press"):
                    return
                targets = [cams.get(w[1])] if len(w) > 1 else cams.all()
                for cam in targets:
                    self.svc.trigger(cam, "mqtt cmd")
                return
            if len(parts) == 3 and parts[0] == self.b and parts[2] == "cmd":
                self.svc.trigger(cams.get(parts[1]), "mqtt cmd")
                return
        except KeyError:
            log.warning("MQTT %s: no such camera", msg.topic)
            return
        for cam in cams.for_topic(msg.topic):
            self.svc.trigger(cam, f"mqtt {msg.topic}", ring=True)

    def result(self, ev: dict, shown: np.ndarray | None, cam: Camera | None) -> None:
        js = json.dumps(ev, ensure_ascii=False)
        snap = jpeg(shown, 80) if shown is not None else None
        for base in [self.b] + ([f"{self.b}/{cam.id}"] if cam else []):
            self.c.publish(f"{base}/result", js)
            self.c.publish(f"{base}/name", ev["name"], retain=True)
            if snap is not None:
                self.c.publish(f"{base}/snapshot", snap, retain=True)

    def discovery(self) -> None:
        if not Cfg.discovery:
            return
        dev = {"identifiers": ["robo_face"], "name": "Robo Face", "manufacturer": "RoboOS",
               "model": "face-server"}
        avail = {"availability_topic": f"{self.b}/status"}

        def items(base: str, uid: str, label: str, press: str) -> dict:
            return {
                f"sensor/{uid}/name": {
                    "name": f"{label}person", "unique_id": f"{uid}_name", "icon": "mdi:face-recognition",
                    "state_topic": f"{base}/name", "json_attributes_topic": f"{base}/result"},
                f"camera/{uid}/snapshot": {
                    "name": f"{label}face", "unique_id": f"{uid}_snapshot", "topic": f"{base}/snapshot"},
                f"button/{uid}/recognize": {
                    "name": f"{label}recognize", "unique_id": f"{uid}_recognize", "icon": "mdi:face-recognition",
                    "command_topic": f"{base}/cmd", "payload_press": press},
            }
        # the old single-camera entities (unique ids kept): the last result of any camera
        all_items = {"sensor/robo_face/name": {
                         "name": "Person at the door", "unique_id": "robo_face_name", "icon": "mdi:face-recognition",
                         "state_topic": f"{self.b}/name", "json_attributes_topic": f"{self.b}/result"},
                     "camera/robo_face/snapshot": {
                         "name": "Last face", "unique_id": "robo_face_snapshot", "topic": f"{self.b}/snapshot"},
                     "button/robo_face/recognize": {
                         "name": "Recognize now", "unique_id": "robo_face_recognize", "icon": "mdi:face-recognition",
                         "command_topic": f"{self.b}/cmd", "payload_press": "recognize"}}
        for cam in self.svc.cams.all():
            all_items.update(items(f"{self.b}/{cam.id}", f"robo_face_{cam.id.replace('-', '_')}",
                                   cam.name + " ", "recognize"))
        for path, cfg in all_items.items():
            cfg.update(avail, device=dev)
            self.c.publish(f"{Cfg.discovery}/{path}/config", json.dumps(cfg), retain=True)
        for path in self.announced - set(all_items):     # a removed camera: remove its entities
            self.c.publish(f"{Cfg.discovery}/{path}/config", "", retain=True)
        self.announced = set(all_items)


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
                cams = [c.public() for c in s.cams.all()]
                return self.json({"people": people, "events": events, "cameras": cams,
                                  "busy": any(c["busy"] for c in cams), "threshold": Cfg.threshold,
                                  "mqtt": bool(s.mqtt and s.mqtt.connected), "mqtt_host": Cfg.mqtt_host})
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
                    return self.json(s.recognize(None, "web upload", img))
                if q.get("url"):
                    return self.json(s.recognize(None, "web url", fetch_frame(q["url"][0])))
                cam = s.cams.get(q.get("cam", [""])[0])
                if cam.busy.locked():
                    return self.err(409, "busy")
                return self.json(s.recognize(cam, "web"))
            if method == "POST" and p == ["api", "cameras"]:
                cam = s.cams.put(json.loads(self.body() or b"{}"))
                if s.mqtt:
                    s.mqtt.refresh()
                return self.json({"ok": True, "camera": cam.public()})
            if method == "POST" and len(p) == 4 and p[:2] == ["api", "cameras"] and p[3] == "ring":
                return self.json(s.simulate_ring(s.cams.get(p[2])))
            if method == "DELETE" and len(p) == 3 and p[:2] == ["api", "cameras"]:
                s.cams.delete(p[2])
                if s.mqtt:
                    s.mqtt.refresh()
                return self.json({"ok": True})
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
                           if p[3] == "photo" else s.cams.get(q.get("cam", [""])[0]).grab())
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
                jpg, info = s.live(s.cams.get(q.get("cam", [""])[0]))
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
    cams = svc.cams.all()
    log.info("cameras: %s", ", ".join(f"{c.id} ({c.source}, {mask_url(c.url)}, triggers {c.triggers})" for c in cams) or "none")
    if not cams:
        log.warning("no camera - add one on the page, or CAMERA_URL / CAMERAS in the stack")
    Web.svc = svc
    srv = ThreadingHTTPServer(("0.0.0.0", Cfg.web_port), Web)
    log.info("web on port %d", Cfg.web_port)
    srv.serve_forever()


if __name__ == "__main__":
    main()
