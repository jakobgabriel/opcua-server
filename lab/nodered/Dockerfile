# Node-RED of the laptop lab: the bottling-line model, a Modbus TCP server (the capper) and a
# Sparkplug B edge node (the mixer). Build context: the repository root (see lab/docker-compose.yml).
FROM nodered/node-red:4.1
# installed next to Node-RED (/usr/src/node-red), where it loads nodes from
RUN npm install --no-audit --no-fund --omit=dev modbus-serial@8.0.25 node-red-contrib-mqtt-sparkplug-plus@3.1.1
# the image seeds the nodered-data volume on its first start; `docker compose down -v` resets it
COPY --chown=node-red:root lab/nodered/settings.js lab/nodered/flows.json /data/
ENV MQTT_HOST=mosquitto PLCSIM_URL=http://plcsim:8090 MODBUS_PORT=5020
EXPOSE 1880 5020
