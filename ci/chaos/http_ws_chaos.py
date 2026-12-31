#!/usr/bin/env python3
"""Black-box robustness run against a running opcua-server hub API (HTTP + WebSocket).

http_ws_chaos.py HOST:PORT TOKEN PID [seconds]
Malformed HTTP, oversized and slow requests, mutated JSON to every API route, WebSocket garbage. After each
phase it checks that the process is alive and /healthz answers. Exit 1 when the server died or stopped answering.
"""
import base64, json, os, random, socket, struct, sys, time

HOST, PORT = sys.argv[1].split(":")[0], int(sys.argv[1].split(":")[1])
TOKEN, PID = sys.argv[2], int(sys.argv[3])
SECOND = "chaos-second"  # another operator token of chaos.json
DURATION = float(sys.argv[4]) if len(sys.argv) > 4 else 120
rnd = random.Random(int(os.environ.get("SEED", "1")))
stats = {}


def alive():
    try:
        os.kill(PID, 0)
    except OSError:
        return False
    return True


def raw(data, read=True, timeout=3.0):
    s = socket.create_connection((HOST, PORT), timeout=timeout)
    try:
        s.sendall(data)
        if not read:
            return b""
        out = b""
        while True:
            try:
                b = s.recv(65536)
            except (socket.timeout, ConnectionResetError):
                break
            if not b:
                break
            out += b
            if len(out) > 4 << 20:
                break
        return out
    finally:
        s.close()


def req(method, path, body=None, headers=None, auth=True):
    h = {"Host": f"{HOST}:{PORT}", "Connection": "close"}
    if auth:
        h["Authorization"] = f"Bearer {TOKEN}"
    if body is not None:
        if not isinstance(body, bytes):
            body = body.encode() if isinstance(body, str) else json.dumps(body).encode()
        h["Content-Type"] = "application/json"
        h["Content-Length"] = str(len(body))
    h.update(headers or {})
    head = f"{method} {path} HTTP/1.1\r\n" + "".join(f"{k}: {v}\r\n" for k, v in h.items()) + "\r\n"
    try:
        r = raw(head.encode("utf-8", "surrogateescape") + (body or b""))
    except OSError as e:
        stats["conn_err"] = stats.get("conn_err", 0) + 1
        return 0, b""
    try:
        code = int(r.split(b" ", 2)[1])
    except (IndexError, ValueError):
        code = 0
    stats[code] = stats.get(code, 0) + 1
    return code, r.split(b"\r\n\r\n", 1)[-1]


def check(phase):
    ok = alive()
    code = 0
    for _ in range(10):
        code, _ = req("GET", "/healthz", auth=False)
        if code == 200:
            break
        time.sleep(0.5)
    print(f"[{phase}] alive={ok} healthz={code} stats={dict(sorted(stats.items(), key=str))}", flush=True)
    stats.clear()
    if not ok or code != 200:
        print(f"SERVER FAILED after phase {phase}", flush=True)
        sys.exit(1)


# ---------------------------------------------------------------- values for mutation
NASTY_STR = ["", "a" * 70000, "\x00", "%00", "../../etc/passwd", "ns=1;s=", "nsu=;i=", "i=99999999999999999999",
             "‮😀", "{{}}", "${HOME}", "${X:-${Y:-${Z}}}", "/", "#", "+", "spBv1.0/#", "%s%n%x",
             "\\", "\"", "'", "\r\n\r\n", "hr:65535:string:255", "coil:99999999", "opc.tcp://[::1", "http://"]
NASTY_NUM = [0, -1, 1e308, -1e308, 2**63, -2**63 - 1, 2**64, 0.5, 1e-320, 4294967296, -0.0]


def nasty():
    k = rnd.random()
    if k < 0.35:
        return rnd.choice(NASTY_STR)
    if k < 0.6:
        return rnd.choice(NASTY_NUM)
    if k < 0.7:
        return rnd.choice([True, False, None])
    if k < 0.8:
        return [nasty() for _ in range(rnd.randint(0, 4))]
    if k < 0.9:
        return {rnd.choice(["id", "kind", "value", "config", "x", ""]): nasty() for _ in range(rnd.randint(0, 3))}
    return "".join(chr(rnd.randint(1, 0x2FF)) for _ in range(rnd.randint(1, 40)))


def mutate(v, depth=0):
    if depth > 8 or rnd.random() < 0.15:
        return nasty()
    if isinstance(v, dict):
        v = dict(v)
        for k in list(v):
            r = rnd.random()
            if r < 0.1:
                del v[k]
            elif r < 0.5:
                v[k] = mutate(v[k], depth + 1)
        if rnd.random() < 0.2:
            v[rnd.choice(["extra", "$delete", "$replace", "quality", "timestamp", "datatype"])] = nasty()
        return v
    if isinstance(v, list):
        v = [mutate(x, depth + 1) for x in v]
        if rnd.random() < 0.2:
            v.append(nasty())
        return v
    return nasty() if rnd.random() < 0.5 else v


def deep(n):
    return "[" * n + "]" * n


# ---------------------------------------------------------------- phases

# The PLC services of the s7 and modbus kinds (methods), with plausible and hostile arguments: the
# devices behind these connectors answer wrong, so every service meets a broken reply.
PLC_CONNECTORS = ["s7bad", "mb", "mbpipe", "mbauto"]
PLC_METHODS = ["get_clock", "read_szl", "szl_list", "list_blocks", "block_info", "upload_block", "db_get",
               "get_protection", "get_cp_info", "set_session_password", "clear_session_password", "set_clock",
               "plc_stop", "plc_hot_start", "plc_cold_start", "copy_ram_to_rom", "compress", "download_block",
               "delete_block", "db_fill", "exchange", "read_device_identification", "report_server_id",
               "mask_write_register", "read_write_registers", "in_flight", "raw_request", "nope"]
PLC_ARGS = [{}, [], {"type": "DB", "number": 1}, {"type": "OB", "number": 65535, "full": True}, {"db": 1},
            {"db": 70000}, {"id": 0x11, "index": 0}, {"id": -1}, {"time": "now"}, {"time": "2089-12-31T23:59:59.999"},
            {"time": "1989-02-30T00:00:00"}, {"timeout_ms": 100}, {"data": "AAAA"}, {"data": "/w==" * 200},
            {"pdu": "MgEAAAAAAA4AAAQBEgoQAgABAAGEAAAA"}, {"pdu": "not base64"}, {"password": "x" * 9},
            {"category": "extended"}, {"category": 7}, ["hr/1", 65535, 0], ["ir/1", 1, 1], ["hr/1.3", 1, 1],
            {"read": "hr/0", "count": 125, "write": "hr/1", "values": [1] * 121},
            {"read": "hr/0", "count": 126, "write": "hr/1", "values": []},
            {"function": 8, "data": "AAASNA=="}, {"function": 43, "data": "DgEA"}, {"function": 3}, {"function": 128},
            {"function": 17, "unit": 0}, {"unit": 300}]


def plc_call():
    return {"method": rnd.choice(PLC_METHODS), "args": rnd.choice(PLC_ARGS)}


# Scripts for the method ExecuteScript, called over the built-in connector local (scripts.allow_gateway)
SCRIPTS = ["while (true) {}", "let a = []; for (;;) a.push(a, 'x'.repeat(1e6))", "function f() { return f() + 1 } f()",
           "for (const n of opc.browse('i=85')) for (const m of opc.browse(n.nodeId)) log(m, opc.readValue(m.nodeId))",
           "const s = opc.namespace('urn:opcua-server:hub'); opc.browse(`ns=${s};s=x`)", "opc.browse('i=84').map(n => opc.browse(n.nodeId).length)",
           "opc.browse('i=2253').map(n => { try { return opc.readValue(n.nodeId) } catch (e) { return e.status } })",
           "opc.write(opc.tag(args.tag), args.value); opc.read(opc.tag(args.tag))", "for (let i = 0; i < 1e4; i++) opc.write(opc.tag(args.tag), i)",
           "opc.call('i=2253', 'i=11492', 1)", "opc.call(opc.tag('scripting:Scripting'), opc.tag('scripting:ExecuteScript'), 'log(1)', '')",
           "JSON.parse('['.repeat(1e5))", "[3, 1, 2].sort(() => { throw args })", "args"]
SCRIPTING = "nsu=urn:opcua-server:hub;s=scripting:"


def script_call(tags):
    code = rnd.choice(SCRIPTS)
    for _ in range(rnd.choice([0, 0, 1, 3, 10])):  # characters lost, doubled, exchanged
        i = rnd.randrange(len(code) or 1)
        code = code[:i] + rnd.choice(["", code[i:i + 1] * 2, rnd.choice("(){}[]`$;,.=>'\"\\0é\x00")]) + code[i + 1:]
    arguments = json.dumps(mutate({"tag": rnd.choice(tags or ["x"]), "value": 1})) if rnd.random() < 0.9 else rnd.choice(NASTY_STR)
    call = {"object": SCRIPTING + "Scripting", "method": SCRIPTING + "ExecuteScript", "args": {"Code": code, "Arguments": arguments}}
    return mutate(call) if rnd.random() < 0.1 else call


def phase_http_garbage(until):
    cases = [
        b"\x00\x01\x02\x03" * 100, b"GET\r\n\r\n", b"GET / HTTP/1.1\r\n", b" / HTTP/1.1\r\n\r\n",
        b"GET /api/v1/tags HTTP/9.9\r\n\r\n", b"GET " + b"/a" * 50000 + b" HTTP/1.1\r\n\r\n",
        b"GET / HTTP/1.1\r\n" + b"X: " + b"y" * (1 << 20) + b"\r\n\r\n",
        b"GET / HTTP/1.1\r\n" + b"".join(b"H%d: v\r\n" % i for i in range(5000)) + b"\r\n",
        b"POST /api/v1/tags HTTP/1.1\r\nContent-Length: -5\r\n\r\n",
        b"POST /api/v1/tags HTTP/1.1\r\nContent-Length: 99999999999999999999\r\n\r\n{}",
        b"POST /api/v1/tags HTTP/1.1\r\nContent-Length: 1000000000\r\n\r\n{}",
        b"POST /api/v1/tags HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\nffffffffffffffff\r\nx\r\n0\r\n\r\n",
        b"POST /api/v1/tags HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\nzz\r\n",
        b"POST /api/v1/tags HTTP/1.1\r\nContent-Length: 2\r\nContent-Length: 50\r\n\r\n{}",
        b"GET /api/v1/tags?%%%%%%=%ZZ&a=%00&&&= HTTP/1.1\r\n\r\n", b"GET /api/v1/tags/%2e%2e%2f%2e%2e HTTP/1.1\r\n\r\n",
        b"GET /api/v1/tags HTTP/1.1\r\nAuthorization: Bearer\r\n\r\n",
        b"GET /api/v1/tags HTTP/1.1\r\nAuthorization: Basic " + base64.b64encode(b":" * 300) + b"\r\n\r\n",
        b"GET /api/v1/tags HTTP/1.1\r\nAuthorization: " + b"B" * 70000 + b"\r\n\r\n",
        b"GET /healthz HTTP/1.1\r\n\r\n" * 200,  # pipelining
    ]
    while time.time() < until:
        c = rnd.choice(cases)
        if rnd.random() < 0.3:  # random byte flips
            c = bytearray(c[:4096])
            for _ in range(rnd.randint(1, 10)):
                c[rnd.randrange(len(c))] = rnd.randrange(256)
            c = bytes(c)
        try:
            raw(c, timeout=1.0)
        except OSError:
            stats["conn_err"] = stats.get("conn_err", 0) + 1


def phase_slow():
    socks = []
    for i in range(300):  # many idle and half-sent connections
        try:
            s = socket.create_connection((HOST, PORT), timeout=2)
            if i % 2:
                s.sendall(b"POST /api/v1/tags HTTP/1.1\r\nContent-Length: 100000\r\n\r\n{\"a\":")
            socks.append(s)
        except OSError:
            stats["conn_err"] = stats.get("conn_err", 0) + 1
    code, _ = req("GET", "/healthz", auth=False)  # must still answer while those are open
    stats["healthz_under_load"] = code
    for s in socks:
        s.close()


def templates():
    t = {}
    for coll in ("connectors", "tags", "routes", "bridges", "nodesets", "method-bindings"):
        code, b = req("GET", f"/api/v1/{coll}")
        try:
            d = json.loads(b)
            items = d if isinstance(d, list) else d.get("items", d.get(coll, []))
        except ValueError:
            items = []
        t[coll] = items if isinstance(items, list) else []
    return t


def ids(t, coll, key):
    return [x.get(key) for x in t.get(coll, []) if isinstance(x, dict) and isinstance(x.get(key), str)]


EDGE = {"id": "fz", "uns_path": "A/B", "group_id": "G1", "connector": {"kind": "modbus", "config": {"host": "127.0.0.1", "port": 1}},
        "points": [{"name": "P", "address": "hr/0"}, {"name": "S", "address": "hr/1", "writable": True}]}


# connectors with a write policy, and an address of each
PLC_WRITES = [("mb", "hr/1"), ("s7bad", "DB1.DBW4"), ("adsbad", "GVL.setpoint"), ("finsbad", "D10"), ("cipbad", "Setpoint"),
              ("melsecbad", "D10"), ("keyencebad", "DM10"), ("panasonicbad", "DT10"), ("saiabad", "R10"), ("bacnetbad", "av:1"), ("pcccbad", "N7:5"), ("s7pbad", "DB1.x")]


def policy_change():
    """The mb connector with another write policy: applied live, its bridges' writable points change."""
    cfg = next((c.get("config", {}) for c in templates()["connectors"] if c.get("id") == "mb"), {})
    cfg["write_policy"] = {"mode": rnd.choice(["open", "allowlist", "read_only"]), "allow": rnd.sample(["hr/*", "coil/?", "call:*", "*"], 2),
                           "deny": [rnd.choice(NASTY_STR[:12]) or "x"], "verify": rnd.random() < 0.5,
                           "limits": {rnd.choice(["*", "hr/1"]): {"max": rnd.choice([5, 1e400, -1]), "values": [1, "a", None]},
                                      "hr/*": {"four_eyes": rnd.random() < 0.5}}, "confirm_within_s": rnd.choice([5, 60, 60, "x"])}
    return {"kind": "modbus", "config": cfg}


def four_eyes():
    """Writes that wait for a second token: confirmed, rejected, confirmed twice or left to expire, while
    their connector changes or goes away and somebody freezes the writes."""
    policy = {"mode": "open", "confirm_within_s": 5, "limits": {"hr/*": {"four_eyes": True}}}
    spec = {"id": "eyes", "kind": "modbus", "config": {"host": "127.0.0.1", "port": 15020, "write_policy": policy}}
    if req("PUT", "/api/v1/connectors/eyes", {k: v for k, v in spec.items() if k != "id"})[0] == 404:
        req("POST", "/api/v1/connectors", spec)
        time.sleep(0.3)  # let it connect
    if rnd.random() < 0.7:
        req("POST", "/api/v1/writes/unfreeze")
    for _ in range(rnd.randint(1, 30)):
        code, answer = req("POST", "/api/v1/connectors/eyes/write", {"address": f"hr/{rnd.randint(1, 9)}", "value": rnd.randint(0, 99)})
        stats[f"hold_{code}"] = stats.get(f"hold_{code}", 0) + 1
        if code != 202:
            continue
        url = f"/api/v1/writes/holds/{json.loads(answer)['hold_id']}"
        if rnd.random() < 0.05:
            req("DELETE", "/api/v1/connectors/eyes")
        for _ in range(rnd.randint(0, 2)):
            if rnd.random() < 0.2:
                req("POST", f"{url}/reject", mutate({"reason": "chaos"}))
            else:
                who = rnd.choice([TOKEN, SECOND, SECOND])
                k = f"confirm_{req('POST', f'{url}/confirm', headers={'Authorization': f'Bearer {who}'})[0]}"
                stats[k] = stats.get(k, 0) + 1


def phase_api(until):
    t = templates()
    cids, tags = ids(t, "connectors", "id"), ids(t, "tags", "name")
    rids, bids = ids(t, "routes", "id"), ids(t, "bridges", "id")
    nids, mids = ids(t, "nodesets", "id"), ids(t, "method-bindings", "id")
    print(f"  templates: {len(cids)} connectors, {len(tags)} tags, {len(rids)} routes, {len(bids)} bridges", flush=True)

    def pick(lst):
        return rnd.choice(lst) if lst and rnd.random() < 0.8 else rnd.choice(NASTY_STR[:3] + ["x", "%2F", "a" * 300])

    def tmpl(coll):
        lst = t.get(coll) or [{}]
        return rnd.choice(lst)

    while time.time() < until:
        cid, tag = pick(cids), pick(tags)
        ops = [
            ("POST", "/api/v1/connectors", lambda: mutate(tmpl("connectors"))),
            ("PUT", f"/api/v1/connectors/{cid}", lambda: mutate(tmpl("connectors"))),
            ("PATCH", f"/api/v1/connectors/{cid}", lambda: mutate(tmpl("connectors"))),
            ("POST", f"/api/v1/connectors/{cid}/read", lambda: mutate({"nodes": ["ns=2;s=Demo.Sine"], "address": "x"})),
            ("POST", f"/api/v1/connectors/{cid}/write", lambda: mutate({"node": "ns=2;s=Demo.Setpoint", "value": 1, "datatype": "double"})),
            ("POST", f"/api/v1/connectors/{cid}/call", lambda: mutate({"object": "ns=2;s=Demo", "method": "ns=2;s=Demo.Add", "args": [1, 2]})),
            ("POST", f"/api/v1/connectors/{rnd.choice(PLC_CONNECTORS)}/call", lambda: mutate(plc_call())),
            ("POST", f"/api/v1/connectors/{rnd.choice(PLC_WRITES)[0]}/write", lambda: mutate({"address": rnd.choice(PLC_WRITES)[1], "value": rnd.randint(-5, 500)})),
            ("PUT", "/api/v1/connectors/mb", lambda: mutate(policy_change())),
            ("POST", "/api/v1/connectors/local/call", lambda: script_call(tags)),
            ("POST", "/api/v1/connectors/local/call", lambda: script_call(tags)),
            ("GET", "/api/v1/writes", None),
            ("POST", "/api/v1/writes/freeze", lambda: mutate({"reason": "chaos"})),
            ("POST", "/api/v1/writes/unfreeze", None),
            ("POST", "/api/v1/writes/unfreeze", None),
            ("GET", "/api/v1/writes/holds", None),
            ("POST", f"/api/v1/writes/holds/{rnd.choice(NASTY_STR[:12])}/confirm", None),
            ("POST", f"/api/v1/writes/holds/{rnd.choice(NASTY_STR[:12])}/reject", lambda: mutate({"reason": "chaos"})),
            ("GET", f"/api/v1/audit/writes?limit={rnd.choice(['5', '1000', '-1', 'x'])}&origin={rnd.choice(['api:*', '*', '%00', '*a' * 200])}&address={rnd.choice(['*', 'hr/?', 'x'])}&cursor={rnd.choice(['', '7', '99999999999999999999', '-1'])}", None),
            ("GET", f"/api/v1/connectors/{cid}/browse?node={rnd.choice(NASTY_STR[:12])}", None),
            ("GET", f"/api/v1/connectors/{cid}/node?node={rnd.choice(NASTY_STR[:12])}", None),
            ("GET", f"/api/v1/connectors/{cid}/history?node=x&start={rnd.choice(['', '-1', '1e400', 'now'])}&max={rnd.choice(['-1', '0', '99999999999'])}", None),
            ("GET", f"/api/v1/connectors/{cid}/events?max={rnd.choice(['-1', 'a', '100000000'])}", None),
            ("POST", f"/api/v1/connectors/{cid}/inbound/{rnd.choice(['a', 'a/b', '%00', 'x' * 500])}", lambda: nasty()),
            ("GET", f"/api/v1/connectors/{cid}/status", None),
            ("POST", "/api/v1/tags", lambda: mutate(tmpl("tags"))),
            ("PUT", f"/api/v1/tags/{tag}", lambda: mutate(tmpl("tags"))),
            ("PUT", f"/api/v1/tags/{tag}/value", lambda: mutate({"value": 1.5, "quality": "good", "timestamp": "2026-01-01T00:00:00Z"})),
            ("POST", "/api/v1/tags/values", lambda: mutate({"names": tags[:3]} if rnd.random() < 0.5 else {tag: 1})),
            ("GET", f"/api/v1/tags/{tag}/history?start={rnd.choice(['', '-99999999999999999', '2026-13-45'])}&max=5", None),
            ("GET", f"/api/v1/tags?filter={rnd.choice(NASTY_STR[:12])}&limit={rnd.choice(['-1', '0', 'x', '1e9'])}", None),
            ("POST", "/api/v1/routes", lambda: mutate(tmpl("routes"))),
            ("PUT", f"/api/v1/routes/{pick(rids)}", lambda: mutate(tmpl("routes"))),
            ("POST", "/api/v1/bridges", lambda: mutate(tmpl("bridges"))),
            ("PUT", f"/api/v1/bridges/{pick(bids)}", lambda: mutate(tmpl("bridges"))),
            ("POST", f"/api/v1/bridges/{pick(bids)}/resync", None),
            ("GET", f"/api/v1/bridges/{pick(bids)}/items", None),
            ("POST", "/api/v1/nodesets", lambda: mutate({"id": "fz", "xml": "<UANodeSet/>"})),
            ("GET", f"/api/v1/nodesets/{pick(nids)}/xml", None),
            ("POST", "/api/v1/method-bindings", lambda: mutate(tmpl("method-bindings") or {"id": "m", "method": "ns=2;s=X"})),
            ("POST", "/api/v1/tags", lambda: deep(rnd.choice([100, 1000, 100000]))),
            ("POST", "/api/v1/connectors", lambda: '{"id":"' + "\\u0000" * 10 + '","kind":"mqtt"}'),
            ("POST", "/api/v1/tags", lambda: '{"name":"a","name":"b","name":1}'),
            ("POST", "/api/v1/tags", lambda: "{" + ",".join(f'"k{i}":{i}' for i in range(20000)) + "}"),
            ("POST", "/api/v1/tags", lambda: bytes(rnd.randrange(256) for _ in range(rnd.randint(1, 500)))),
            ("GET", f"/api/v1/connector-kinds/{rnd.choice(['opcua', 'x', '%00', ''])}", None),
            ("POST", "/api/v1/edges", lambda: mutate(EDGE)),
            ("PUT", f"/api/v1/edges/{rnd.choice(['chaos-edge', 'fz', 'a' * 200, '%00'])}", lambda: mutate(EDGE)),
            ("PUT", "/api/v1/edges/fz/points", lambda: mutate(EDGE["points"])),
            ("GET", f"/api/v1/edges?limit={rnd.choice(['-1', '0', 'x', '5'])}", None),
            ("GET", f"/api/v1/edges/{rnd.choice(['chaos-edge', 'fz', '%2F'])}", None),
            ("GET", "/api/v1/fleet", None),
            ("GET", "/api/v1/edge", None),
            ("DELETE", "/api/v1/edges/fz", None),
            ("POST", f"/api/v1/edges/{rnd.choice(['chaos-edge', 'fz', '%00'])}/deploy",
             lambda: mutate({"secret": "chaos-edge", "node_selector": {"zone": "a"}})),
            ("DELETE", f"/api/v1/edges/{rnd.choice(['chaos-edge', 'fz'])}/deploy", None),
            ("GET", f"/api/v1/edges/{rnd.choice(['chaos-edge', 'fz', 'x' * 300])}/manifests", None),
        ]
        m, p, f = rnd.choice(ops)
        body = f() if f else None
        t0 = time.time()
        code, answer = req(m, p, body)
        if p.endswith("/local/call"):
            k = "script_" + ("ran" if b'"Ok":true' in answer else "failed" if b'"Ok":false' in answer else str(code))
            stats[k] = stats.get(k, 0) + 1
        if code == 0 or time.time() - t0 > 1:
            k = f"slow/0 {m} {p.split('?')[0][:50]} code={code} {time.time()-t0:.1f}s"
            stats[k] = stats.get(k, 0) + 1
        if rnd.random() < 0.03:
            four_eyes()
        if rnd.random() < 0.03:  # deletes, so creates do not just collide
            coll, lst = rnd.choice([("connectors", cids), ("tags", tags), ("routes", rids), ("bridges", bids)])
            req("DELETE", f"/api/v1/{coll}/{pick(lst)}")
        if rnd.random() < 0.02:
            t = templates()
            cids, tags = ids(t, "connectors", "id") or cids, ids(t, "tags", "name") or tags


def ws_connect(path):
    s = socket.create_connection((HOST, PORT), timeout=3)
    key = base64.b64encode(os.urandom(16)).decode()
    s.sendall((f"GET {path} HTTP/1.1\r\nHost: {HOST}\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
               f"Sec-WebSocket-Key: {key}\r\nSec-WebSocket-Version: 13\r\nAuthorization: Bearer {TOKEN}\r\n\r\n").encode())
    resp = b""
    while b"\r\n\r\n" not in resp:
        b = s.recv(4096)
        if not b:
            break
        resp += b
    return s, resp


def frame(payload, opcode=1, fin=True, mask=True, length=None):
    b0 = (0x80 if fin else 0) | opcode
    n = len(payload) if length is None else length
    if n < 126:
        hdr = bytes([b0, (0x80 if mask else 0) | n])
    elif n < 65536:
        hdr = bytes([b0, (0x80 if mask else 0) | 126]) + struct.pack(">H", n)
    else:
        hdr = bytes([b0, (0x80 if mask else 0) | 127]) + struct.pack(">Q", n)
    if not mask:
        return hdr + payload
    k = os.urandom(4)
    return hdr + k + bytes(c ^ k[i % 4] for i, c in enumerate(payload))


def phase_ws(until):
    paths = ["/api/v1/ws", "/api/v1/stream"]
    while time.time() < until:
        try:
            s, resp = ws_connect(rnd.choice(paths))
        except OSError:
            stats["conn_err"] = stats.get("conn_err", 0) + 1
            continue
        stats["ws_" + (resp.split(b" ", 2)[1].decode(errors="replace") if b" " in resp else "?")] = \
            stats.get("ws_" + (resp.split(b" ", 2)[1].decode(errors="replace") if b" " in resp else "?"), 0) + 1
        try:
            for _ in range(rnd.randint(1, 20)):
                k = rnd.random()
                if k < 0.4:
                    msg = mutate(rnd.choice([{"op": "subscribe", "tags": ["*"]}, {"op": "write", "tag": "x", "value": 1},
                                             {"op": "read", "tags": ["a"]}, {"op": "unsubscribe", "tags": ["#"]},
                                             {"type": "subscribe", "id": 1, "topics": ["#"]}]))
                    s.sendall(frame(json.dumps(msg).encode()))
                elif k < 0.5:
                    s.sendall(frame(os.urandom(rnd.randint(0, 300)), opcode=rnd.choice([0, 1, 2, 3, 7, 8, 9, 10, 11, 15])))
                elif k < 0.6:
                    s.sendall(frame(b"x", length=rnd.choice([2**63 - 1, 2**40, 70000, 126])))
                elif k < 0.7:
                    s.sendall(frame(b"{\"op\":", fin=False) + frame(b"\"subscribe\"}", opcode=0))
                elif k < 0.8:
                    s.sendall(frame(b"\x03\xe8" + os.urandom(200), opcode=8))  # close with oversize reason
                elif k < 0.9:
                    s.sendall(frame(b"{}", mask=False))
                else:
                    s.sendall(os.urandom(rnd.randint(1, 100)))
                s.settimeout(0.05)
                try:
                    s.recv(65536)
                except (socket.timeout, OSError):
                    pass
        except OSError:
            pass
        finally:
            s.close()


def main():
    check("start")
    per = DURATION / 4
    phase_http_garbage(time.time() + per)
    check("http-garbage")
    phase_slow()
    check("slow-connections")
    phase_api(time.time() + per * 2)
    check("api-mutation")
    phase_ws(time.time() + per)
    check("websocket")
    print("CHAOS PASSED", flush=True)


main()
