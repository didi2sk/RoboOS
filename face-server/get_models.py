#!/usr/bin/env python3
"""Downloads the two OpenCV Zoo models into the given folder and checks their sha256."""
import hashlib
import sys
import urllib.request
from pathlib import Path

ZOO = "https://media.githubusercontent.com/media/opencv/opencv_zoo/main/models/"
MODELS = {
    "face_detection_yunet_2023mar.onnx":   # YuNet, MIT
        ("face_detection_yunet/", "8f2383e4dd3cfbb4553ea8718107fc0423210dc964f9f4280604804ed2552fa4"),
    "face_recognition_sface_2021dec.onnx":  # SFace, Apache-2.0
        ("face_recognition_sface/", "0ba9fbfa01b5270c96627c4ef784da859931e02f04419c829e83484087c34e79"),
}

out = Path(sys.argv[1] if len(sys.argv) > 1 else "models")
out.mkdir(parents=True, exist_ok=True)
for name, (folder, sha) in MODELS.items():
    f = out / name
    if not (f.exists() and hashlib.sha256(f.read_bytes()).hexdigest() == sha):
        print("get", name, flush=True)
        for attempt in range(3):
            try:
                data = urllib.request.urlopen(ZOO + folder + name, timeout=120).read()
                break
            except OSError as e:
                if attempt == 2:
                    raise
                print("retry:", e)
        if hashlib.sha256(data).hexdigest() != sha:
            sys.exit(f"{name}: wrong sha256")
        f.write_bytes(data)
    print("ok ", name)
