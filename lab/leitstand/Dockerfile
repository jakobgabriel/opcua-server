# Node-RED of the laptop lab's Leitstand: the control room and the line dashboard (FlowFuse
# Dashboard 2.0). It talks only OPC UA, to the UNS on opcua-server. Build context: the repository root.
FROM nodered/node-red:5.0.10
RUN npm install --no-audit --no-fund --omit=dev node-opcua-client@2.196.0 @flowfuse/node-red-dashboard@1.39.0
COPY --chown=node-red:root lab/leitstand/settings.js lab/leitstand/flows.json lab/line.json /opt/lab/
COPY --chown=node-red:root lab/nodered/lib/uns.js /opt/lab/lib/uns.js
ENV OPCUA_URL=opc.tcp://opcua-server:4840 OPCUA_APP_NAME=lab-leitstand SIM_URL=http://nodered:1880 FLOWS=/opt/lab/flows.json
EXPOSE 1880
# The base image's check reads /data/settings.js; the lab's settings are in /opt/lab.
HEALTHCHECK --interval=30s --timeout=5s CMD node -e "require('http').get('http://127.0.0.1:1880/',r=>process.exit(r.statusCode<500?0:1)).on('error',()=>process.exit(1))"
CMD ["--settings", "/opt/lab/settings.js"]
