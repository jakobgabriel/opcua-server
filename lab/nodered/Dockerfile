# Node-RED of the laptop lab: the extrusion line's machine simulations, the two Modbus TCP PLCs
# and the head PLC's program. Build context: the repository root (see lab/docker-compose.yml).
FROM nodered/node-red:5.0.10
# installed next to Node-RED (/usr/src/node-red), where lib/*.js find them
RUN npm install --no-audit --no-fund --omit=dev modbus-serial@8.0.25 node-opcua-client@2.196.0
# the lab's files live in /opt/lab, not in the /data volume: every rebuild runs the repository's flows
COPY --chown=node-red:root lab/nodered/settings.js lab/nodered/flows.json lab/line.json /opt/lab/
COPY --chown=node-red:root lab/nodered/lib /opt/lab/lib
ENV PLCSIM_URL=http://plcsim:8090 OPCUA_URL=opc.tcp://opcua-server:4840 OPCUA_APP_NAME=lab-line-simulation FLOWS=/opt/lab/flows.json
EXPOSE 1880 5020 5021
# The base image's check reads /data/settings.js; the lab's settings are in /opt/lab.
HEALTHCHECK --interval=30s --timeout=5s CMD node -e "require('http').get('http://127.0.0.1:1880/',r=>process.exit(r.statusCode<500?0:1)).on('error',()=>process.exit(1))"
CMD ["--settings", "/opt/lab/settings.js"]
