#!/usr/bin/env python3
"""A Kubernetes API server that answers wrong: the deploy controller of the edge fleet talks to it.

Usage: kube_chaos.py PORT SECONDS

Every request gets one of: a plausible answer (lists with the fleet's objects, some of them mangled),
an error Status (403, 404, 409, 500), a body that is not JSON, a truncated body, a huge body, an
answer that never comes, a closed connection, or headers that lie about the length.
"""
import json
import random
import socket
import sys
import threading
import time

rnd = random.Random()
PORT, SECONDS = int(sys.argv[1]), int(sys.argv[2])
EDGE = "chaos-edge"


def mangle(v, depth=0):
    if depth > 6 or rnd.random() < 0.6:
        return v
    if isinstance(v, dict):
        v = {k: mangle(x, depth + 1) for k, x in v.items()}
        r = rnd.random()
        if r < 0.15 and v:
            v.pop(rnd.choice(list(v)))
        elif r < 0.3 and v:
            v[rnd.choice(list(v))] = rnd.choice([None, 1, -1, 1e308, "", "x" * 5000, [], {}, True])
        return v
    if isinstance(v, list):
        v = [mangle(x, depth + 1) for x in v]
        if rnd.random() < 0.2:
            v.append(rnd.choice([None, 7, "s", {}, []]))
        return v
    return rnd.choice([None, 0, -1, 2**63, "", "\u0000", "z" * 300, [], {}, v])


def meta(kind):
    return {"name": "opcua-edge-" + EDGE, "namespace": "chaos",
            "labels": {"app.kubernetes.io/managed-by": "opcua-server-fleet", "opcua-server.io/edge": "opcua-edge-" + EDGE},
            "annotations": {"opcua-server.io/edge-id": rnd.choice([EDGE, "other", "", "x" * 200])}}


def lst(path):
    items = []
    for i in range(rnd.choice([0, 1, 1, 2, 50])):
        m = meta(path)
        if i:
            m["name"] += f"-{i}"
        it = {"metadata": m}
        if "deployments" in path:
            it["spec"] = {"replicas": 1}
            it["status"] = {"readyReplicas": rnd.choice([0, 1]), "updatedReplicas": 1,
                            "conditions": [{"type": "Progressing", "status": "False",
                                            "reason": rnd.choice(["ProgressDeadlineExceeded", "NewReplicaSetAvailable"]),
                                            "message": "m"}]}
        elif "pods" in path:
            it["status"] = {"phase": rnd.choice(["Running", "Pending", "Failed", "Unknown"]),
                            "containerStatuses": [{"ready": rnd.random() < 0.5, "restartCount": rnd.randint(0, 99),
                                                   "state": rnd.choice([{"running": {}},
                                                                        {"waiting": {"reason": "CrashLoopBackOff", "message": "b"}},
                                                                        {"terminated": {"reason": "Error"}}])}]}
        if rnd.random() < 0.3:
            it["metadata"]["deletionTimestamp"] = "2026-01-01T00:00:00Z"
        items.append(it)
    return {"kind": "List", "items": items}


def send(c, code, body, ctype="application/json", length=None):
    if isinstance(body, str):
        body = body.encode()
    n = len(body) if length is None else length
    c.sendall(f"HTTP/1.1 {code} X\r\nContent-Type: {ctype}\r\nContent-Length: {n}\r\nConnection: close\r\n\r\n".encode() + body)


def handle(c):
    try:
        c.settimeout(5)
        data = b""
        while b"\r\n\r\n" not in data and len(data) < 1 << 20:
            d = c.recv(65536)
            if not d:
                return
            data += d
        head, _, rest = data.partition(b"\r\n\r\n")
        line = head.split(b"\r\n")[0].decode(errors="replace").split(" ")
        method, path = line[0], line[1] if len(line) > 1 else "/"
        clen = 0
        for h in head.split(b"\r\n")[1:]:
            if h.lower().startswith(b"content-length:"):
                clen = int(h.split(b":")[1])
        while len(rest) < clen:
            d = c.recv(65536)
            if not d:
                break
            rest += d
        r = rnd.random()
        if r < 0.35:   # plausible
            if method == "GET":
                send(c, 200, json.dumps(mangle(lst(path))))
            else:
                send(c, 200, rest or b"{}")
        elif r < 0.5:
            code = rnd.choice([403, 404, 409, 422, 500, 503])
            st = {"kind": "Status", "status": "Failure", "code": code,
                  "message": rnd.choice(["forbidden", "", "\u0000x", "m" * 20000, None, 5])}
            send(c, code, json.dumps(mangle(st)))
        elif r < 0.6:
            send(c, rnd.choice([200, 500]), bytes(rnd.randrange(256) for _ in range(rnd.randint(0, 2000))))
        elif r < 0.68:
            body = json.dumps(lst(path)).encode()
            send(c, 200, body[: rnd.randint(0, len(body))], length=len(body) + 100)
        elif r < 0.72:  # huge: over the client's 16 MiB cap
            n = rnd.choice([17, 24]) << 20
            c.sendall(f"HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: {n}\r\n\r\n".encode())
            chunk = b"[" * 65536
            for _ in range(n // len(chunk)):
                c.sendall(chunk)
        elif r < 0.78:  # never answers (the client times out)
            time.sleep(rnd.uniform(2, 6))
        elif r < 0.84:
            c.sendall(b"HTTP/1.1 200 OK\r\nContent-Length: 99999999999999999999\r\n\r\n{")
        elif r < 0.9:
            c.sendall(b"HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\nfffffffffffffff\r\n{\r\n")
        elif r < 0.95:
            send(c, 200, json.dumps(mangle({"kind": "List", "items": rnd.choice([None, 1, "x", [1, "a", None]])})))
        # else: close at once
    except OSError:
        pass
    finally:
        try:
            c.close()
        except OSError:
            pass


def main():
    s = socket.socket()
    s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    s.bind(("127.0.0.1", PORT))
    s.listen(64)
    s.settimeout(1)
    end = time.time() + SECONDS
    n = 0
    while time.time() < end:
        try:
            c, _ = s.accept()
        except socket.timeout:
            continue
        n += 1
        threading.Thread(target=handle, args=(c,), daemon=True).start()
    print(f"kube_chaos: {n} requests")


main()
