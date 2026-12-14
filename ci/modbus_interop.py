"""Interop check: the gateway's own Modbus client, through the modbus connector and the REST API,
against pymodbus, a Modbus implementation independent of ours and of libmodbus (the e2e suite's
peer), over TCP and over RTU on a pair of ptys. Reads of every table and type, register bits,
writes with functions 5, 6, 16 and 22, the methods (17, 22, 23, 43/14, raw requests) and auto
requests in flight.

    python3 -m venv /tmp/mbvenv && /tmp/mbvenv/bin/pip install "pymodbus>=3.6,<4" pyserial
    /tmp/mbvenv/bin/python ci/modbus_interop.py <path/to/opcua-server> <workdir>

Ports 15020 (Modbus), 18480 (REST) and 48490 (OPC UA) must be free.
"""
import json, os, select, subprocess, sys, threading, time, tty, urllib.request, urllib.error, base64

from pymodbus import ModbusDeviceIdentification, FramerType
from pymodbus.datastore import ModbusDeviceContext, ModbusSequentialDataBlock, ModbusServerContext
from pymodbus.server import StartTcpServer, StartSerialServer

SERVER, WORK = sys.argv[1], sys.argv[2]
TCP_PORT, HTTP, UA = 15020, 18480, 48490
TOKEN = "interop-token"
results = []


def check(ok, what):
    results.append(ok)
    print(("ok   " if ok else "FAIL ") + what, flush=True)


def device():
    hr = ModbusSequentialDataBlock(1, [1000 + i for i in range(300)])  # protocol address 0 = 1000
    co = ModbusSequentialDataBlock(1, [i % 3 == 0 for i in range(300)])
    di = ModbusSequentialDataBlock(1, [i % 2 == 0 for i in range(300)])
    ir = ModbusSequentialDataBlock(1, [7000 + i for i in range(300)])
    return ModbusServerContext(devices=ModbusDeviceContext(hr=hr, co=co, di=di, ir=ir), single=True), hr


def identity():
    return ModbusDeviceIdentification(info_name={
        "VendorName": "Interop Vendor", "ProductCode": "IV-1", "MajorMinorRevision": "3.2",
        "VendorUrl": "https://example.invalid", "ProductName": "Interop Device",
        "ModelName": "Model X", "UserApplicationName": "app"})


tcp_ctx, tcp_hr = device()
rtu_ctx, rtu_hr = device()
threading.Thread(target=lambda: StartTcpServer(tcp_ctx, identity=identity(), address=("127.0.0.1", TCP_PORT)),
                 daemon=True).start()

# RTU: pymodbus on one pty, the gateway on another, bytes relayed between their masters
m1, s1 = os.openpty()
m2, s2 = os.openpty()
for fd in (s1, s2):
    tty.setraw(fd)
dev_path, gw_path = os.ttyname(s1), os.ttyname(s2)


def relay():
    while True:
        r, _, _ = select.select([m1, m2], [], [])
        for fd in r:
            try:
                data = os.read(fd, 4096)
            except OSError:
                return
            os.write(m2 if fd == m1 else m1, data)


threading.Thread(target=relay, daemon=True).start()
threading.Thread(target=lambda: StartSerialServer(rtu_ctx, identity=identity(), framer=FramerType.RTU, port=dev_path,
                                                  baudrate=115200), daemon=True).start()
time.sleep(1.5)

cfg = {
    "endpoint": {"port": UA}, "security": {"policies": ["None"]}, "auth": {"anonymous": True},
    "demo": {"methods": False, "events": False},
    "hub": {"listen": "127.0.0.1:%d" % HTTP, "auth": {"tokens": [{"name": "a", "role": "admin", "token": TOKEN}]},
            "connectors": [
                {"id": "tcp", "kind": "modbus", "config": {"host": "127.0.0.1", "port": TCP_PORT, "timeout_ms": 500,
                                                           "max_in_flight": "auto", "allow_raw_requests": True}},
                {"id": "rtu", "kind": "modbus", "config": {"mode": "rtu", "device": gw_path, "baud": 115200,
                                                           "timeout_ms": 500, "allow_raw_requests": True}}]}}
os.makedirs(WORK, exist_ok=True)
with open(os.path.join(WORK, "config.json"), "w") as f:
    json.dump(cfg, f)
log = open(os.path.join(WORK, "server.log"), "w")
srv = subprocess.Popen([SERVER, "--config", os.path.join(WORK, "config.json")], stdout=log, stderr=log)


def api(method, path, body=None):
    req = urllib.request.Request("http://127.0.0.1:%d/api/v1%s" % (HTTP, path), method=method,
                                 data=json.dumps(body).encode() if body is not None else None,
                                 headers={"Authorization": "Bearer " + TOKEN, "Content-Type": "application/json"})
    try:
        with urllib.request.urlopen(req, timeout=10) as r:
            return r.status, json.loads(r.read() or b"null")
    except urllib.error.HTTPError as e:
        return e.code, json.loads(e.read() or b"null")


def state(cid):
    try:
        st, c = api("GET", "/connectors/" + cid)
    except urllib.error.URLError:
        return None
    return c.get("state") if st == 200 else None


def call(cid, method, args=None):
    st, r = api("POST", "/connectors/%s/call" % cid, {"method": method, "args": args or {}})
    return st, (r or {}).get("outputs", r)


def read(cid, addrs):
    st, r = api("POST", "/connectors/%s/read" % cid, {"addresses": addrs})
    items = (r or {}).get("items", []) if st == 200 else []
    return [(i.get("quality"), i.get("value")) for i in items]


try:
    for _ in range(100):
        if state("tcp") == "running" and state("rtu") == "running":
            break
        time.sleep(0.1)
    check(state("tcp") == "running", "TCP connector connects to pymodbus")
    check(state("rtu") == "running", "RTU connector opens its pty")

    for cid, hr in (("tcp", tcp_hr), ("rtu", rtu_hr)):
        v = read(cid, ["hr/0", "hr/1", "hr/10:uint32", "ir/5", "coil/3", "coil/4", "di/2", "di/3", "hr/0.3"])
        check(v[:2] == [("good", 1000), ("good", 1001)], "%s: holding registers (%s)" % (cid, v[:2]))
        check(v[2] == ("good", (1010 << 16) | 1011), "%s: uint32 over two registers (%s)" % (cid, v[2]))
        check(v[3] == ("good", 7005), "%s: input register (%s)" % (cid, v[3]))
        check(v[4:8] == [("good", True), ("good", False), ("good", True), ("good", False)],
              "%s: coils and discrete inputs (%s)" % (cid, v[4:8]))
        check(v[8] == ("good", True), "%s: register bit hr/0.3 of 1000 = 0x3E8 (%s)" % (cid, v[8]))
        many = read(cid, ["coil/%d" % i for i in range(0, 300, 1)])
        check(len(many) == 300 and all(q == "good" and val == (i % 3 == 0) for i, (q, val) in enumerate(many)),
              "%s: 300 coils in one batch, unpacked" % cid)

        st, _ = api("POST", "/connectors/%s/write" % cid, {"address": "hr/20:int16", "value": -2})
        check(st == 200 and read(cid, ["hr/20:int16"])[0] == ("good", -2), "%s: FC6 write" % cid)
        st, _ = api("POST", "/connectors/%s/write" % cid, {"address": "hr/22:float32", "value": 1.5})
        check(st == 200 and read(cid, ["hr/22:float32"])[0] == ("good", 1.5), "%s: FC16 write" % cid)
        st, _ = api("POST", "/connectors/%s/write" % cid, {"address": "coil/7", "value": True})
        check(st == 200 and read(cid, ["coil/7"])[0] == ("good", True), "%s: FC5 write" % cid)

        # register bits: function 22 against an independent implementation
        st, _ = api("POST", "/connectors/%s/write" % cid, {"address": "hr/30.0", "value": False})
        st2, _ = api("POST", "/connectors/%s/write" % cid, {"address": "hr/30.15", "value": True})
        got = read(cid, ["hr/30"])[0]
        check(st == 200 and st2 == 200 and got == ("good", (1030 & ~1) | 0x8000),
              "%s: register bits written with FC22 (%s, %s, %s)" % (cid, st, st2, got))
        st, o = call(cid, "mask_write_register", ["hr/31", 0xF2, 0x25])
        check(st == 200 and read(cid, ["hr/31"])[0] == ("good", (1031 & 0xF2) | (0x25 & ~0xF2 & 0xFFFF)),
              "%s: mask_write_register (%s %s)" % (cid, st, read(cid, ["hr/31"])))
        st, o = call(cid, "read_write_registers", {"read": "hr/40", "count": 3, "write": "hr/41", "values": [5]})
        check(st == 200 and o.get("values") in ([1040, 5, 1042], [1040, 1041, 1042]),
              "%s: read_write_registers (%s %s)" % (cid, st, o))
        check(read(cid, ["hr/41"])[0] == ("good", 5), "%s: ... the write happened" % cid)
        st, o = call(cid, "report_server_id")
        check(st == 200 and "data" in o, "%s: report_server_id (%s %s)" % (cid, st, o))
        for cat in ("basic", "regular"):
            st, o = call(cid, "read_device_identification", {"category": cat})
            objs = (o or {}).get("objects", {})
            want = {"VendorName": "Interop Vendor", "ProductCode": "IV-1", "MajorMinorRevision": "3.2"}
            if cat == "regular":
                want.update({"ProductName": "Interop Device", "ModelName": "Model X"})
            check(st == 200 and all(objs.get(k) == v for k, v in want.items()),
                  "%s: read_device_identification %s (%s %s)" % (cid, cat, st, o))
        st, o = call(cid, "raw_request", {"function": 8, "data": base64.b64encode(b"\x00\x00\x12\x34").decode()})
        check(st == 200 and o.get("reply") == base64.b64encode(b"\x00\x00\x12\x34").decode(),
              "%s: raw_request 8/0 (echo) (%s %s)" % (cid, st, o))
        st, o = call(cid, "raw_request", {"function": 11})
        check(st in (200, 502), "%s: raw_request 11 (comm event counter) (%s %s)" % (cid, st, o))
        v = read(cid, ["hr/299", "hr/300", "hr/400"])
        check(v[0] == ("good", 1299) and v[1][0] == "bad" and v[2][0] == "bad",
              "%s: exception in a batch fails only the bad address (%s)" % (cid, v))

    # auto in flight against a device that serves requests in turn
    body = {"addresses": ["hr/%d" % i for i in range(150, 270, 3)]}
    good = True
    for _ in range(60):
        st, r = api("POST", "/connectors/tcp/read", body)
        good = good and st == 200 and all(i.get("quality") == "good" and i.get("value") == 1150 + 3 * k
                                          for k, i in enumerate(r["items"]))
    st, o = call("tcp", "in_flight")
    check(good, "auto: 60 polls of 40 requests, every value from its own reply")
    print("     in_flight:", o)
    check(st == 200 and o.get("mode") == "auto" and o.get("level", 0) >= 2,
          "auto: pymodbus takes requests in flight (level %s, ceiling %s)" % (o.get("level"), o.get("ceiling")))
    t = time.monotonic()
    for _ in range(20):
        api("POST", "/connectors/tcp/read", body)
    print("     20 polls of 40 requests: %.1f ms each" % ((time.monotonic() - t) * 50))
finally:
    srv.terminate()
    srv.wait(5)
    log.close()

print("%d checks, %d failed" % (len(results), results.count(False)))
sys.exit(1 if False in results else 0)
