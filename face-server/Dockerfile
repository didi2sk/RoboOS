FROM python:3.12-slim
RUN pip install --no-cache-dir opencv-python-headless==4.10.0.84 numpy==2.1.3 paho-mqtt==2.1.0 tzdata==2025.2
# OpenCV Zoo models: YuNet (MIT) + SFace (Apache-2.0), checked by sha256
COPY get_models.py /tmp/
RUN python3 /tmp/get_models.py /models
WORKDIR /app
COPY face.py page.html ./
ENV PYTHONUNBUFFERED=1 DATA_DIR=/data MODEL_DIR=/models
VOLUME /data
EXPOSE 8080
CMD ["python3", "face.py"]
