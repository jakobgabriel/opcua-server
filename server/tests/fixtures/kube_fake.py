#!/usr/bin/env python3
"""A fake Kubernetes API server and kubelet for the edge deployment tests.

    kube_fake.py <port> <workdir> <server binary> <token> <first edge port>

API: the requests the registry makes (server-side apply PATCH, GET, LIST with label
selectors, DELETE) for configmaps, secrets, persistentvolumeclaims, pods (core v1) and
deployments (apps/v1), plus POST to create (the test creates Secrets). Requests need
`Authorization: Bearer <token>`; apply needs `Content-Type: application/apply-patch+yaml`
and `fieldManager`. Errors are Status objects.

Kubelet: for each Deployment, one pod. It runs the server binary with the pod's
ConfigMap (config.json) and the environment from its secretKeyRefs, with the OPC UA
port, the API port and the data directory replaced (two ports per pod from <first edge
port>). An image containing "bad" never starts (ImagePullBackOff); a missing Secret gives
CreateContainerConfigError; a process that exits is restarted and shows CrashLoopBackOff
meanwhile. Deleting a Deployment stops its pod; a changed template replaces it.

Test controls (no token): POST /fake/forbid/<plural> makes writes to it answer 403,
DELETE /fake/forbid/<plural> lifts that; GET /fake/pods lists {name: {pid, ua_port, http_port}}.
"""
import base64
import itertools
import json
import os
import shutil
import signal
import socket
import subprocess
import sys
import threading
import time
import uuid
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import parse_qs, unquote, urlparse

PORT, WORKDIR, SERVER, TOKEN, EDGE_PORT = (int(sys.argv[1]), sys.argv[2], sys.argv[3], sys.argv[4],
                                           int(sys.argv[5]))
LOCK = threading.RLock()
STORE = {}   # (plural, ns, name) -> object
FORBID = set()
RV = itertools.count(1)
KINDS = {"configmaps": ("v1", "ConfigMap"), "secrets": ("v1", "Secret"),
         "persistentvolumeclaims": ("v1", "PersistentVolumeClaim"), "pods": ("v1", "Pod"),
         "deployments": ("apps/v1", "Deployment")}


def status(code, reason, message):
    return code, {"kind": "Status", "apiVersion": "v1", "status": "Failure", "message": message,
                  "reason": reason, "code": code}


def matches(obj, selector):
    labels = obj.get("metadata", {}).get("labels", {}) or {}
    for term in filter(None, selector.split(",")):
        k, _, v = term.partition("=")
        if labels.get(k) != v:
            return False
    return True


def route(path):
    """(plural, namespace, name) of /api/v1/namespaces/<ns>/<plural>[/<name>] or the apps/v1 one."""
    parts = [unquote(p) for p in path.strip("/").split("/")]
    if parts[:2] == ["api", "v1"]:
        rest = parts[2:]
    elif parts[:3] == ["apis", "apps", "v1"]:
        rest = parts[3:]
    else:
        return None
    if len(rest) < 3 or rest[0] != "namespaces" or rest[2] not in KINDS:
        return None
    group = "apps/v1" if parts[0] == "apis" else "v1"
    if KINDS[rest[2]][0] != group:
        return None
    return rest[2], rest[1], rest[3] if len(rest) > 3 else None


class Api(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, *a):
        pass

    def reply(self, code, body):
        data = json.dumps(body).encode()
        self.send_response(code)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        self.wfile.write(data)

    def body(self):
        n = int(self.headers.get("Content-Length") or 0)
        return self.rfile.read(n) if n else b""

    def handle_any(self, method):
        u = urlparse(self.path)
        q = parse_qs(u.query)
        if u.path.startswith("/fake/"):
            return self.control(method, u.path)
        data = self.body()
        if self.headers.get("Authorization") != "Bearer " + TOKEN:
            return self.reply(*status(401, "Unauthorized", "Unauthorized"))
        r = route(u.path)
        if not r:
            return self.reply(*status(404, "NotFound", "no such resource " + u.path))
        plural, ns, name = r
        api, kind = KINDS[plural]
        with LOCK:
            if method in ("PATCH", "POST", "DELETE") and plural in FORBID:
                return self.reply(*status(403, "Forbidden",
                                          f'{plural} is forbidden: User "system:serviceaccount:{ns}:central" '
                                          f'cannot {method.lower()} resource "{plural}"'))
            if method == "GET" and name is None:
                sel = q.get("labelSelector", [""])[0]
                items = [o for (p, n, _), o in sorted(STORE.items()) if p == plural and n == ns and matches(o, sel)]
                return self.reply(200, {"kind": kind + "List", "apiVersion": api, "metadata": {"resourceVersion": str(next(RV))},
                                        "items": items})
            if method == "GET":
                o = STORE.get((plural, ns, name))
                return self.reply(200, o) if o else self.reply(*status(404, "NotFound", f'{plural} "{name}" not found'))
            if method == "DELETE":
                o = STORE.pop((plural, ns, name), None)
                if not o:
                    return self.reply(*status(404, "NotFound", f'{plural} "{name}" not found'))
                return self.reply(200, {"kind": "Status", "apiVersion": "v1", "status": "Success"})
            try:
                obj = json.loads(data)
            except ValueError:
                return self.reply(*status(400, "BadRequest", "the body is not JSON"))
            if method == "PATCH":
                if self.headers.get("Content-Type") != "application/apply-patch+yaml":
                    return self.reply(*status(415, "UnsupportedMediaType", "only server-side apply"))
                if not q.get("fieldManager"):
                    return self.reply(*status(422, "Invalid", "fieldManager is required for apply"))
            elif method == "POST":
                name = obj.get("metadata", {}).get("name")
                if (plural, ns, name) in STORE:
                    return self.reply(*status(409, "AlreadyExists", f'{plural} "{name}" already exists'))
            else:
                return self.reply(*status(405, "MethodNotAllowed", method))
            meta = obj.get("metadata", {})
            if obj.get("kind") != kind or obj.get("apiVersion") != api or meta.get("name") != name or \
                    meta.get("namespace", ns) != ns:
                return self.reply(*status(422, "Invalid", f"kind, apiVersion, name or namespace do not match {u.path}"))
            old = STORE.get((plural, ns, name))
            meta = dict(meta, namespace=ns, resourceVersion=str(next(RV)),
                        uid=(old or {}).get("metadata", {}).get("uid") or str(uuid.uuid4()))
            obj["metadata"] = meta
            if old and "status" in old:
                obj["status"] = old["status"]
            if plural == "deployments":
                obj.setdefault("status", {})
                if not old or old.get("spec") != obj.get("spec"):
                    meta["generation"] = (old or {}).get("metadata", {}).get("generation", 0) + 1
                else:
                    meta["generation"] = old["metadata"].get("generation", 1)
            STORE[(plural, ns, name)] = obj
            return self.reply(201 if not old else 200, obj)

    def control(self, method, path):
        parts = path.strip("/").split("/")
        if parts[1:2] == ["forbid"] and len(parts) == 3:
            with LOCK:
                (FORBID.add if method == "POST" else FORBID.discard)(parts[2])
            return self.reply(200, {"forbidden": sorted(FORBID)})
        if parts[1:2] == ["pods"]:
            with LOCK:
                return self.reply(200, {k: {"pid": p.proc.pid if p.proc else None, "ua_port": p.ua, "http_port": p.http,
                                            "deployment": p.deploy} for k, p in PODS.items()})
        return self.reply(404, {})

    def do_GET(self):
        self.handle_any("GET")

    def do_PATCH(self):
        self.handle_any("PATCH")

    def do_POST(self):
        self.handle_any("POST")

    def do_DELETE(self):
        self.handle_any("DELETE")


# ------------------------------------------------------------------ kubelet

PODS = {}  # pod name -> Pod
PORTS = itertools.count(EDGE_PORT, 2)


class Pod:
    def __init__(self, ns, deploy, spec_json):
        self.ns, self.deploy, self.spec_json = ns, deploy, spec_json
        self.name = f"{deploy}-{uuid.uuid4().hex[:5]}"
        self.ua = next(PORTS)
        self.http = self.ua + 1
        self.proc = None
        self.restarts = 0
        self.next_start = 0
        self.dir = os.path.join(WORKDIR, "pods", self.name)
        os.makedirs(self.dir, exist_ok=True)

    def stop(self):
        if self.proc and self.proc.poll() is None:
            self.proc.send_signal(signal.SIGTERM)
            try:
                self.proc.wait(5)
            except subprocess.TimeoutExpired:
                self.proc.kill()
                self.proc.wait()
        self.proc = None


def port_open(port):
    s = socket.socket()
    s.settimeout(0.2)
    try:
        s.connect(("127.0.0.1", port))
        return True
    except OSError:
        return False
    finally:
        s.close()


def secret_value(ns, ref):
    sec = STORE.get(("secrets", ns, ref.get("name")))
    if not sec:
        return None
    if ref.get("key") in (sec.get("stringData") or {}):
        return sec["stringData"][ref["key"]]
    v = (sec.get("data") or {}).get(ref.get("key"))
    return base64.b64decode(v).decode() if v is not None else None


def start_pod(pod, d):
    """Start the pod's process, or return (reason, message) why it cannot start."""
    tmpl = d["spec"]["template"]
    c = tmpl["spec"]["containers"][0]
    if "bad" in c.get("image", ""):
        return "ImagePullBackOff", f'Back-off pulling image "{c["image"]}"'
    env = dict(os.environ)
    for e in c.get("env", []):
        ref = e.get("valueFrom", {}).get("secretKeyRef")
        if ref:
            v = secret_value(pod.ns, ref)
            if v is None:
                return "CreateContainerConfigError", f'secret "{ref.get("name")}" not found or has no key "{ref.get("key")}"'
            env[e["name"]] = v
        elif "value" in e:
            env[e["name"]] = e["value"]
    vols = {v["name"]: v for v in tmpl["spec"].get("volumes", [])}
    cm_name = vols.get("config", {}).get("configMap", {}).get("name")
    cm = STORE.get(("configmaps", pod.ns, cm_name))
    if not cm:
        return "CreateContainerConfigError", f'configmap "{cm_name}" not found'
    data_vol = vols.get("data", {})
    claim = data_vol.get("persistentVolumeClaim", {}).get("claimName")
    if claim:
        if ("persistentvolumeclaims", pod.ns, claim) not in STORE:
            return "ContainerCreating", f'persistentvolumeclaim "{claim}" not found'
        data_dir = os.path.join(WORKDIR, "pvc", claim)
    else:
        data_dir = os.path.join(pod.dir, "data")
    os.makedirs(data_dir, exist_ok=True)
    cfg = os.path.join(pod.dir, "config.json")
    with open(cfg, "w") as f:
        f.write(cm["data"]["config.json"])
    args = [cfg if a == "/etc/opcua-edge/config.json" else a for a in [SERVER] + c.get("args", [])]
    args += ["--set", f"endpoint.port={pod.ua}", "--set", f"hub.listen=127.0.0.1:{pod.http}",
             "--set", f"hub.state_file={data_dir}/state.json", "--set", f"hub.edge.config_file={data_dir}/edge-config.json",
             "--set", "discovery.mdns_enabled=false"]
    log = open(os.path.join(WORKDIR, f"pod-{pod.name}-{pod.restarts}.log"), "w")
    pod.proc = subprocess.Popen(args, env=env, stdout=log, stderr=subprocess.STDOUT)
    return None


def pod_object(pod, d, waiting, ready):
    tmpl = d["spec"]["template"]
    cs = {"name": "edge", "restartCount": pod.restarts, "ready": ready,
          "state": {"waiting": {"reason": waiting[0], "message": waiting[1]}} if waiting else {"running": {}}}
    return {"apiVersion": "v1", "kind": "Pod",
            "metadata": {"name": pod.name, "namespace": pod.ns, "labels": tmpl["metadata"].get("labels", {}),
                         "annotations": tmpl["metadata"].get("annotations", {}), "uid": pod.name},
            "spec": tmpl["spec"],
            "status": {"phase": "Running" if pod.proc and not waiting else "Pending", "containerStatuses": [cs]}}


def kubelet():
    waiting = {}
    while True:
        time.sleep(0.25)
        with LOCK:
            deps = {(ns, n): o for (p, ns, n), o in STORE.items() if p == "deployments"}
            # pods of deleted or changed deployments go
            for name, pod in list(PODS.items()):
                d = deps.get((pod.ns, pod.deploy))
                if not d or json.dumps(d["spec"]["template"], sort_keys=True) != pod.spec_json:
                    pod.stop()
                    STORE.pop(("pods", pod.ns, name), None)
                    del PODS[name]
                    shutil.rmtree(pod.dir, ignore_errors=True)
            for (ns, dname), d in deps.items():
                pod = next((p for p in PODS.values() if p.ns == ns and p.deploy == dname), None)
                if not pod:
                    pod = Pod(ns, dname, json.dumps(d["spec"]["template"], sort_keys=True))
                    PODS[pod.name] = pod
                w = None
                if pod.proc and pod.proc.poll() is not None:  # exited: crash loop
                    pod.proc = None
                    pod.restarts += 1
                    pod.next_start = time.time() + min(10, 0.5 * pod.restarts)
                if not pod.proc:
                    if time.time() < pod.next_start:
                        w = ("CrashLoopBackOff", f"back-off restarting failed container edge in pod {pod.name}")
                    else:
                        w = start_pod(pod, d)
                ready = bool(pod.proc and pod.proc.poll() is None and port_open(pod.ua))
                STORE[("pods", ns, pod.name)] = pod_object(pod, d, w, ready)
                d["status"] = {"observedGeneration": d["metadata"].get("generation", 1), "replicas": 1,
                               "readyReplicas": 1 if ready else 0, "updatedReplicas": 1,
                               "conditions": [{"type": "Progressing", "status": "True", "reason": "NewReplicaSetAvailable"}]}


def shutdown(*_):
    with LOCK:
        for p in PODS.values():
            p.stop()
    os._exit(0)


signal.signal(signal.SIGTERM, shutdown)
signal.signal(signal.SIGINT, shutdown)
threading.Thread(target=kubelet, daemon=True).start()
ThreadingHTTPServer(("127.0.0.1", PORT), Api).serve_forever()
