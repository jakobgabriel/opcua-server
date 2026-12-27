# The PLCs of the laptop lab's extrusion line (lab/line.json): the repository's protocol emulators
# plus python-snap7 S7 servers. Build context: the repository root (see lab/docker-compose.yml).
FROM python:3.12-slim
RUN pip install --no-cache-dir python-snap7==3.8.0 s7commplus==0.9.0
WORKDIR /opt/plcsim
COPY server/connectors/ads/tests/ads_emulator.py server/connectors/cip/tests/cip_emulator.py \
     server/connectors/fins/tests/fins_emulator.py server/connectors/s7plus/tests/s7plus_emulator.py emulators/
COPY lab/plcsim/plcsim.py lab/plcsim/codec.py lab/line.json ./
ENV EMU_HOST=0.0.0.0 PYTHONUNBUFFERED=1 LINE_FILE=/opt/plcsim/line.json
EXPOSE 102/tcp 1020/tcp 1102/tcp 48898/tcp 9600/tcp 44818/tcp 44819/tcp 8090/tcp
HEALTHCHECK --interval=10s --timeout=3s CMD python -c "import urllib.request;urllib.request.urlopen('http://127.0.0.1:8090/healthz')"
CMD ["python", "plcsim.py", "/tmp/plcsim"]
