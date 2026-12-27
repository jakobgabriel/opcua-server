# syntax=docker/dockerfile:1.7
ARG OPEN62541_TAG=v1.4.6
ARG ALPINE_VERSION=3.20

FROM alpine:${ALPINE_VERSION} AS builder
ARG OPEN62541_TAG

RUN apk add --no-cache \
    build-base cmake ninja git python3 \
    mbedtls-dev mbedtls-static openssl-dev \
    avahi-dev libxml2-dev \
    libwebsockets-dev curl-dev \
    linux-headers bash

WORKDIR /src
RUN git clone --depth 1 --branch ${OPEN62541_TAG} https://github.com/open62541/open62541.git \
 && cd open62541 \
 && git submodule update --init --recursive

WORKDIR /src/open62541/build
RUN cmake .. -G Ninja \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_INSTALL_PREFIX=/opt/open62541 \
    -DBUILD_SHARED_LIBS=ON \
    -DUA_NAMESPACE_ZERO=FULL \
    -DUA_ENABLE_SUBSCRIPTIONS=ON \
    -DUA_ENABLE_SUBSCRIPTIONS_EVENTS=ON \
    -DUA_ENABLE_SUBSCRIPTIONS_ALARMS_CONDITIONS=ON \
    -DUA_ENABLE_METHODCALLS=ON \
    -DUA_MULTITHREADING=100 \
    -DUA_ENABLE_HISTORIZING=ON \
    -DUA_ENABLE_ENCRYPTION=MBEDTLS \
    -DUA_ENABLE_PUBSUB=ON \
    -DUA_ENABLE_PUBSUB_MQTT=ON \
    -DUA_ENABLE_PUBSUB_ETH_UADP=ON \
    -DUA_ENABLE_DISCOVERY=ON \
    -DUA_ENABLE_DISCOVERY_MULTICAST=ON \
    -DUA_ENABLE_JSON_ENCODING=ON \
    -DUA_ENABLE_XML_ENCODING=ON \
    -DUA_ENABLE_DIAGNOSTICS=ON \
    -DUA_ENABLE_DA=ON \
    -DUA_ENABLE_NODESETLOADER=ON \
    -DUA_ENABLE_PARSING=ON \
 && ninja \
 && ninja install

COPY server /src/server
COPY config/schema /src/config/schema
# Which connector modules (server/connectors) the image has: all, none, or a list such as s7,modbus
ARG CONNECTORS=all
WORKDIR /src/server/build
RUN cmake .. -G Ninja \
    -DOPCUA_CONNECTORS="${CONNECTORS}" \
    -DCMAKE_BUILD_TYPE=Release \
    -DOPCUA_SERVER_TESTS=OFF \
    -DOPCUA_SERVER_EXAMPLES=OFF \
    -DCMAKE_PREFIX_PATH=/opt/open62541 \
    -DCMAKE_INSTALL_PREFIX=/opt \
 && ninja \
 && ninja install \
 && strip /opt/bin/opcua-server /opt/bin/opcua-healthprobe

# Tests and C client examples (ci/e2e.sh): docker build --target test -t opcua-server:e2e-tests .
FROM builder AS test
# snap7 (LGPL-3.0): the e2e suite runs a snap7 server as an independent S7 PLC; only this stage has it
COPY ci/build-snap7.sh /src/ci/
RUN bash /src/ci/build-snap7.sh /opt/snap7
# libmodbus (LGPL-2.1) and libmosquitto (EPL-2.0): the e2e suite runs a Modbus server and an MQTT client
# of theirs as independent peers; mosquitto is the broker
RUN apk add --no-cache mosquitto mosquitto-dev openssl py3-pip libmodbus-dev \
 && python3 -m venv /opt/s7plus-venv \
 && /opt/s7plus-venv/bin/pip install --no-cache-dir s7commplus==0.9.0
COPY examples/client /src/examples/client
# repository files the tests validate or load: shipped configs and overlays,
# bridge examples, the JSON examples in the docs, and the example nodesets
COPY config /src/config
COPY deploy/kubernetes /src/deploy/kubernetes
COPY examples/bridges /src/examples/bridges
COPY compose/conf.d /src/compose/conf.d
COPY docs /src/docs
COPY nodesets /src/nodesets
WORKDIR /src/server/build-test
RUN cmake .. -G Ninja \
    -DCMAKE_BUILD_TYPE=Release \
    -DOPCUA_SERVER_TESTS=ON \
    -DOPCUA_SERVER_EXAMPLES=ON \
    -DCMAKE_PREFIX_PATH=/opt/open62541 \
 && ninja
ENV LD_LIBRARY_PATH=/opt/open62541/lib \
    MOSQUITTO=/usr/sbin/mosquitto \
    OPCUA_SNAP7_LIB=/opt/snap7/lib/libsnap7.so.1 \
    S7PLUS_PYTHON=/opt/s7plus-venv/bin/python
CMD ["ctest", "--output-on-failure"]

FROM alpine:${ALPINE_VERSION} AS runtime

RUN apk add --no-cache \
    mbedtls openssl avahi-libs libxml2 \
    libwebsockets libcurl libstdc++ \
    netcat-openbsd ca-certificates tini bash

# Fixed numeric ids so Kubernetes can enforce runAsNonRoot (USER must be numeric).
RUN addgroup -S -g 10001 opcua \
 && adduser -S -u 10001 -G opcua -H -h /var/lib/opcua-server opcua

COPY --from=builder /opt/open62541/lib/libopen62541.so* /usr/local/lib/
COPY --from=builder /opt/bin/opcua-server /usr/local/bin/opcua-server
COPY --from=builder /opt/bin/opcua-healthprobe /usr/local/bin/opcua-healthprobe

COPY docker/entrypoint.sh /usr/local/bin/entrypoint.sh
COPY docker/healthcheck.sh /usr/local/bin/healthcheck.sh
COPY docker/generate-cert.sh /usr/local/bin/generate-cert.sh
# A checkout on Windows can give the scripts CRLF line endings ("exec … entrypoint.sh failed: No such
# file or directory"): strip them, whatever the checkout did.
RUN sed -i 's/\r$//' /usr/local/bin/entrypoint.sh /usr/local/bin/healthcheck.sh /usr/local/bin/generate-cert.sh \
 && chmod +x /usr/local/bin/entrypoint.sh /usr/local/bin/healthcheck.sh /usr/local/bin/generate-cert.sh \
 && ldconfig /usr/local/lib 2>/dev/null || true

COPY config/default.json /etc/opcua-server/config.json

RUN mkdir -p \
        /var/lib/opcua-server/pki/trusted \
        /var/lib/opcua-server/pki/issuer \
        /var/lib/opcua-server/pki/crl \
        /var/lib/opcua-server/pki/own \
        /var/lib/opcua-server/nodesets \
        /var/lib/opcua-server/hub \
 && chown -R opcua:opcua /var/lib/opcua-server /etc/opcua-server

# MALLOC_ARENA_MAX: two malloc arenas instead of one per thread. The work happens on a few
# threads; with more arenas, memory freed after bursts (e.g. thousands of Sparkplug BIRTHs) stays
# spread over them: about 30% more resident memory at 100,000 tags (ci/load-fleet.sh).
ENV OPCUA_CONFIG=/etc/opcua-server/config.json \
    OPCUA_PORT=4840 \
    LD_LIBRARY_PATH=/usr/local/lib \
    MALLOC_ARENA_MAX=2

EXPOSE 4840/tcp 4840/udp 5353/udp 8080/tcp

USER 10001:10001

HEALTHCHECK --interval=10s --timeout=3s --start-period=5s --retries=3 \
    CMD /usr/local/bin/healthcheck.sh

ENTRYPOINT ["/sbin/tini", "--", "/usr/local/bin/entrypoint.sh"]
CMD ["/usr/local/bin/opcua-server"]
