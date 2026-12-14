# The PLCs of the laptop lab: the repository's protocol emulators plus a python-snap7 S7 server.
# Build context: the repository root (see lab/docker-compose.yml).
FROM python:3.12-slim
RUN pip install --no-cache-dir python-snap7==3.8.0 s7commplus==0.9.0
WORKDIR /opt/plcsim
COPY server/tests/fixtures/ads_emulator.py server/tests/fixtures/cip_emulator.py \
     server/tests/fixtures/fins_emulator.py server/tests/fixtures/s7plus_emulator.py emulators/
COPY lab/plcsim/plcsim.py .
ENV EMU_HOST=0.0.0.0 PYTHONUNBUFFERED=1
EXPOSE 102/tcp 1102/tcp 48898/tcp 9600/tcp 9600/udp 44818/tcp 8090/tcp
HEALTHCHECK --interval=10s --timeout=3s CMD python -c "import urllib.request;urllib.request.urlopen('http://127.0.0.1:8090/healthz')"
CMD ["python", "plcsim.py", "/tmp/plcsim"]
