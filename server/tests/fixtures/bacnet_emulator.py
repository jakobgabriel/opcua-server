"""A BACnet/IP device, for the bacnet end-to-end tests (test_e2e.c), the chaos run and the PLC
fault harness.

Python standard library only. It listens on UDP and answers Who-Is (with I-Am), ReadProperty,
ReadPropertyMultiple and WriteProperty, without segmentation: an answer longer than
--max-apdu is aborted with segmentation-not-supported, as a small device does.

usage: bacnet_emulator.py <port> <state dir> [--device <instance>] [--max-apdu <n>]
                          [--no-rpm] [--network <dnet> --mac <hex>] [--objects <n>]
It listens on 127.0.0.1, or on $EMU_HOST. With --network and --mac it plays a BACnet router
with the device behind it on that network: requests must carry DNET and DADR, answers carry
SNET and SADR. --no-rpm rejects ReadPropertyMultiple (unrecognized-service). --objects adds
that many analog-value objects (av:100 and up), for a long object-list.

Objects (device 1234 by default, "Emulated AHU"):
    analog-input:0..3     21.5, 22.0, 55.0, 1013.25 (read-only; units 62)
    analog-output:0       0.0                (commandable)
    analog-value:0..9     AV0 = 12.5, the rest 0.0 (commandable, relinquish-default 0.0)
    binary-input:0        active
    binary-output:0, binary-value:0..3   inactive (commandable)
    multi-state-value:0   2 of 3, state-text Off, Low, High (commandable)
    integer-value:0       -5;  characterstring-value:0  "Line 1"
Each has object-identifier, object-name, object-type, present-value, status-flags,
out-of-service and description; commandable ones a priority-array.

The test drives it through files in <state dir>:
    poke     "<object> <json value>" per line, e.g. "ai:0 23.5": the present value is set
             (bypassing the priority array), then the file is removed
    status   the device's system-status: 0 operational (default), 4 non-operational, ...
    fault    one object per line ("analog-input:1"): its status-flags report a fault
    mute     present: requests get no answer (the device hangs)
and writes, every 50 ms:
    mem.json   {"analog-value:0": 12.5, ..., "names": {"analog-value:0": "...", ...}}
    stats.json request counters, the largest ReadPropertyMultiple, the last write priority
"""

import json
import os
import socket
import struct
import sys
import threading
import time

TYPES = {"analog-input": 0, "analog-output": 1, "analog-value": 2, "binary-input": 3, "binary-output": 4,
         "binary-value": 5, "device": 8, "multi-state-input": 13, "multi-state-output": 14,
         "multi-state-value": 19, "integer-value": 45, "characterstring-value": 40,
         "ai": 0, "ao": 1, "av": 2, "bi": 3, "bo": 4, "bv": 5, "msi": 13, "mso": 14, "msv": 19}
NAMES = {0: "analog-input", 1: "analog-output", 2: "analog-value", 3: "binary-input", 4: "binary-output",
         5: "binary-value", 8: "device", 13: "multi-state-input", 14: "multi-state-output",
         19: "multi-state-value", 40: "characterstring-value", 45: "integer-value"}
P = {"object-identifier": 75, "object-name": 77, "object-type": 79, "present-value": 85, "status-flags": 111,
     "out-of-service": 81, "description": 28, "units": 117, "priority-array": 87, "relinquish-default": 104,
     "number-of-states": 74, "state-text": 110, "object-list": 76, "system-status": 112, "vendor-name": 121,
     "model-name": 70, "vendor-identifier": 120, "protocol-version": 98, "max-apdu-length-accepted": 62,
     "segmentation-supported": 107, "event-state": 36, "reliability": 103}
COMMANDABLE = {1, 2, 4, 5, 14, 19}
ARRAYS = {76, 87, 110}


class Err(Exception):
    def __init__(self, cls, code):
        super().__init__(f"{cls}/{code}")
        self.cls, self.code = cls, code


# ------------------------------------------------------------------ encoding
def tag(num, ctx, data):
    first = (num << 4 if num < 15 else 0xF0) | (8 if ctx else 0)
    ext = bytes([num]) if num >= 15 else b""
    n = len(data)
    if n < 5:
        return bytes([first | n]) + ext + data
    if n < 254:
        return bytes([first | 5]) + ext + bytes([n]) + data
    return bytes([first | 5]) + ext + bytes([254]) + struct.pack(">H", n) + data


def uint(v):
    n = 1
    while v >> (8 * n):
        n += 1
    return v.to_bytes(n, "big")


def enc(v):
    """an application-tagged value: (kind, python value)"""
    k, x = v
    if k == "null":
        return b"\x00"
    if k == "bool":
        return bytes([0x10 | int(bool(x))])
    if k == "unsigned":
        return tag(2, False, uint(x))
    if k == "signed":
        return tag(3, False, int(x).to_bytes(4, "big", signed=True))
    if k == "real":
        return tag(4, False, struct.pack(">f", x))
    if k == "str":
        return tag(7, False, b"\x00" + x.encode())
    if k == "bits":
        b = bytearray((len(x) + 7) // 8)
        for i, bit in enumerate(x):
            if bit:
                b[i // 8] |= 0x80 >> (i % 8)
        return tag(8, False, bytes([(8 - len(x) % 8) % 8]) + bytes(b))
    if k == "enum":
        return tag(9, False, uint(x))
    if k == "oid":
        return tag(12, False, struct.pack(">I", x[0] << 22 | x[1]))
    if k == "list":
        return b"".join(enc(e) for e in x)
    raise ValueError(k)


def ctx_uint(num, v):
    return tag(num, True, uint(v))


def ctx_oid(num, t, i):
    return tag(num, True, struct.pack(">I", t << 22 | i))


# ------------------------------------------------------------------ decoding
def read_tag(b, pos):
    if pos >= len(b):
        raise Err(5, 0)
    first = b[pos]
    num, ctx, lvt = first >> 4, bool(first & 8), first & 7
    pos += 1
    if num == 15:
        num = b[pos]
        pos += 1
    if ctx and lvt in (6, 7):
        return num, ctx, ("open" if lvt == 6 else "close"), pos, 0
    if not ctx and num == 1:
        return num, ctx, lvt, pos, 0
    n = lvt
    if lvt == 5:
        n = b[pos]
        pos += 1
        if n == 254:
            n = struct.unpack(">H", b[pos:pos + 2])[0]
            pos += 2
        elif n == 255:
            n = struct.unpack(">I", b[pos:pos + 4])[0]
            pos += 4
    if pos + n > len(b):
        raise Err(5, 0)
    return num, ctx, lvt, pos, n


def dec_app(b, pos):
    num, ctx, lvt, p, n = read_tag(b, pos)
    if ctx:
        raise Err(2, 9)
    c = b[p:p + n]
    if num == 0:
        return ("null", None), p + n
    if num == 1:
        return ("bool", bool(lvt)), p
    if num == 2:
        return ("unsigned", int.from_bytes(c, "big")), p + n
    if num == 3:
        return ("signed", int.from_bytes(c, "big", signed=True)), p + n
    if num == 4:
        return ("real", struct.unpack(">f", c)[0]), p + n
    if num == 5:
        return ("real", struct.unpack(">d", c)[0]), p + n
    if num == 7:
        return ("str", c[1:].decode("utf-8", "replace")), p + n
    if num == 9:
        return ("enum", int.from_bytes(c, "big")), p + n
    raise Err(2, 9)


def ctx_val(b, pos, num):
    """an optional context-tagged unsigned: (value or None, pos)"""
    if pos >= len(b):
        return None, pos
    n2, ctx, lvt, p, n = read_tag(b, pos)
    if not ctx or n2 != num or lvt in ("open", "close"):
        return None, pos
    return int.from_bytes(b[p:p + n], "big"), p + n


# ------------------------------------------------------------------ the device
class Device:
    def __init__(self, inst, extra):
        self.inst = inst
        self.lock = threading.Lock()
        self.status = 0
        self.faults = set()
        self.mute = False
        self.objects = {}
        self.stats = {"who_is": 0, "rp": 0, "rpm": 0, "wp": 0, "max_rpm": 0, "rejected": 0, "aborted": 0,
                      "last_priority": None, "routed": 0, "datagrams": 0}
        self.add(8, inst, "Emulated AHU", None)
        for i, v in enumerate([21.5, 22.0, 55.0, 1013.25]):
            self.add(0, i, f"Temperature {i}", ("real", v), units=62)
        self.add(1, 0, "Valve", ("real", 0.0))
        for i in range(10):
            self.add(2, i, f"Setpoint {i}", ("real", 12.5 if i == 0 else 0.0))
        for i in range(extra):
            self.add(2, 100 + i, f"Extra value {100 + i} with a long name to fill the object list", ("real", float(i)))
        self.add(3, 0, "Fan running", ("enum", 1))
        self.add(4, 0, "Fan command", ("enum", 0))
        for i in range(4):
            self.add(5, i, f"Flag {i}", ("enum", 0))
        self.add(19, 0, "Speed", ("unsigned", 2), states=["Off", "Low", "High"])
        self.add(45, 0, "Counter", ("signed", -5))
        self.add(40, 0, "Line", ("str", "Line 1"))

    def add(self, t, i, name, pv, units=None, states=None):
        o = {"name": name, "pv": pv, "oos": False, "desc": ""}
        if t in COMMANDABLE:
            o["prio"] = [None] * 16
            o["relinquish"] = pv
        if units is not None:
            o["units"] = units
        if states:
            o["states"] = states
        self.objects[(t, i)] = o

    def prop(self, t, i, p, idx):
        o = self.objects.get((t, i))
        if o is None:
            raise Err(1, 31)
        if idx is not None and p not in ARRAYS:
            raise Err(2, 50)
        if p == 75:
            v = ("oid", (t, i))
        elif p == 77:
            v = ("str", o["name"])
        elif p == 79:
            v = ("enum", t)
        elif p == 28:
            v = ("str", o["desc"])
        elif t == 8:
            v = self.device_prop(p, idx)
            if v is None:
                raise Err(2, 32)
        elif p == 85:
            v = o["pv"]
        elif p == 111:
            v = ("bits", [False, f"{NAMES[t]}:{i}" in self.faults, False, o["oos"]])
        elif p == 81:
            v = ("bool", o["oos"])
        elif p == 117 and "units" in o:
            v = ("enum", o["units"])
        elif p == 87 and "prio" in o:
            return self.array([e if e else ("null", None) for e in o["prio"]], idx)
        elif p == 104 and "prio" in o:
            v = o["relinquish"]
        elif p == 74 and "states" in o:
            v = ("unsigned", len(o["states"]))
        elif p == 110 and "states" in o:
            return self.array([("str", s) for s in o["states"]], idx)
        else:
            raise Err(2, 32)
        return v

    def array(self, items, idx):
        if idx is None:
            return ("list", items)
        if idx == 0:
            return ("unsigned", len(items))
        if idx > len(items):
            raise Err(2, 42)
        return items[idx - 1]

    def device_prop(self, p, idx):
        if p == 76:
            return self.array([("oid", k) for k in self.objects], idx)
        return {112: ("enum", self.status), 121: ("str", "opcua-server tests"), 70: ("str", "Emu-BAC 1"),
                120: ("unsigned", 999), 98: ("unsigned", 1), 62: ("unsigned", 1476), 107: ("enum", 3)}.get(p)

    def write(self, t, i, p, idx, v, prio):
        o = self.objects.get((t, i))
        if o is None:
            raise Err(1, 31)
        if idx is not None:
            raise Err(2, 50)
        if p == 77:
            if v[0] != "str":
                raise Err(2, 9)
            o["name"] = v[1]
        elif p == 28:
            if v[0] != "str":
                raise Err(2, 9)
            o["desc"] = v[1]
        elif p == 81:
            if v[0] != "bool":
                raise Err(2, 9)
            o["oos"] = v[1]
        elif p == 85:
            want = {0: "real", 1: "real", 2: "real", 3: "enum", 4: "enum", 5: "enum", 13: "unsigned",
                    14: "unsigned", 19: "unsigned", 45: "signed", 40: "str"}.get(t)
            if t in (0, 3, 13) and not o["oos"]:
                raise Err(2, 40)
            if v[0] != want and not (v[0] == "null" and "prio" in o):
                raise Err(2, 9)
            if t == 19 and v[0] == "unsigned" and not 1 <= v[1] <= len(o["states"]):
                raise Err(2, 37)
            if t in (3, 4, 5) and v[0] == "enum" and v[1] > 1:
                raise Err(2, 37)
            if "prio" in o:
                o["prio"][prio - 1] = None if v[0] == "null" else v
                act = [e for e in o["prio"] if e]
                o["pv"] = act[0] if act else o["relinquish"]
            else:
                o["pv"] = v
            self.stats["last_priority"] = prio
        else:
            raise Err(2, 40)

    def poke(self, line):
        name, val = line.split(None, 1)
        typ, inst = name.split(":")
        t, i = TYPES[typ.lower()], int(inst)
        o = self.objects[(t, i)]
        x = json.loads(val)
        kind = o["pv"][0]
        o["pv"] = (kind, float(x) if kind == "real" else x if kind == "str" else int(x))

    def snapshot(self):
        mem = {"names": {}}
        for (t, i), o in self.objects.items():
            k = f"{NAMES[t]}:{i}"
            mem["names"][k] = o["name"]
            if o["pv"] is not None:
                mem[k] = o["pv"][1]
        return mem


# ------------------------------------------------------------------ the services
class Server:
    def __init__(self, dev, args):
        self.dev, self.args = dev, args

    def frame(self, apdu):
        npdu = b"\x01\x00"
        if self.args["network"] is not None:
            mac = self.args["mac"]
            npdu = b"\x01\x08" + struct.pack(">H", self.args["network"]) + bytes([len(mac)]) + mac
        body = npdu + apdu
        return b"\x81\x0a" + struct.pack(">H", 4 + len(body)) + body

    def handle(self, data):
        """the answer datagram, or None"""
        if len(data) < 6 or data[0] != 0x81 or data[1] not in (0x0A, 0x0B):
            return None
        if struct.unpack(">H", data[2:4])[0] != len(data) or data[4] != 1:
            return None
        ctl, pos = data[5], 6
        dnet = dadr = None
        if ctl & 0x80:
            return None
        if ctl & 0x20:
            dnet = struct.unpack(">H", data[pos:pos + 2])[0]
            dlen = data[pos + 2]
            dadr = data[pos + 3:pos + 3 + dlen]
            pos += 3 + dlen
        if ctl & 0x08:
            pos += 3 + data[pos + 2]
        if ctl & 0x20:
            pos += 1
        if self.args["network"] is not None:
            if dnet != self.args["network"] and dnet != 0xFFFF:
                return None
            if dnet != 0xFFFF and dadr and dadr != self.args["mac"]:
                return None
            self.dev.stats["routed"] += 1
        elif dnet is not None:
            return None
        apdu = data[pos:]
        if not apdu:
            return None
        with self.dev.lock:
            if self.dev.mute:
                return None
            self.dev.stats["datagrams"] += 1
            out = self.apdu(apdu)
        return self.frame(out) if out else None

    def apdu(self, a):
        typ = a[0] >> 4
        if typ == 1 and len(a) >= 2 and a[1] == 8:  # Who-Is
            lo, p = ctx_val(a, 2, 0)
            hi, p = ctx_val(a, p, 1)
            if lo is not None and not lo <= self.dev.inst <= hi:
                return None
            self.dev.stats["who_is"] += 1
            return (b"\x10\x00" + enc(("oid", (8, self.dev.inst))) + enc(("unsigned", self.args["max_apdu"]))
                    + enc(("enum", 3)) + enc(("unsigned", 999)))
        if typ != 0 or len(a) < 4:
            return None
        invoke, svc = a[2], a[3]
        try:
            if svc == 12:
                self.dev.stats["rp"] += 1
                body = self.read_property(a, 4)
            elif svc == 14:
                if self.args["no_rpm"]:
                    self.dev.stats["rejected"] += 1
                    return bytes([0x60, invoke, 9])
                self.dev.stats["rpm"] += 1
                body = self.rpm(a, 4)
            elif svc == 15:
                self.dev.stats["wp"] += 1
                self.write_property(a, 4)
                return bytes([0x20, invoke, svc])
            else:
                self.dev.stats["rejected"] += 1
                return bytes([0x60, invoke, 9])
        except Err as e:
            if e.cls == 5:  # malformed request
                return bytes([0x60, invoke, 4])
            return bytes([0x50, invoke, svc]) + enc(("enum", e.cls)) + enc(("enum", e.code))
        except (IndexError, struct.error, ValueError):
            return bytes([0x60, invoke, 4])
        out = bytes([0x30, invoke, svc]) + body
        if len(out) > self.args["max_apdu"]:
            self.dev.stats["aborted"] += 1
            return bytes([0x71, invoke, 4])
        return out

    def objid(self, a, pos, num):
        n, ctx, lvt, p, ln = read_tag(a, pos)
        if not ctx or n != num or ln != 4:
            raise Err(5, 0)
        v = struct.unpack(">I", a[p:p + 4])[0]
        return v >> 22, v & 0x3FFFFF, p + 4

    def read_property(self, a, pos):
        t, i, pos = self.objid(a, pos, 0)
        p, pos = ctx_val(a, pos, 1)
        idx, pos = ctx_val(a, pos, 2)
        if p is None:
            raise Err(5, 0)
        v = self.dev.prop(t, i, p, idx)
        out = ctx_oid(0, t, i) + ctx_uint(1, p) + (ctx_uint(2, idx) if idx is not None else b"")
        return out + b"\x3e" + enc(v) + b"\x3f"

    def rpm(self, a, pos):
        out, count = b"", 0
        while pos < len(a):
            t, i, pos = self.objid(a, pos, 0)
            if a[pos] != 0x1E:
                raise Err(5, 0)
            pos += 1
            out += ctx_oid(0, t, i) + b"\x1e"
            while a[pos] != 0x1F:
                p, pos = ctx_val(a, pos, 0)
                idx, pos = ctx_val(a, pos, 1)
                if p is None:
                    raise Err(5, 0)
                count += 1
                out += ctx_uint(2, p) + (ctx_uint(3, idx) if idx is not None else b"")
                try:
                    out += b"\x4e" + enc(self.dev.prop(t, i, p, idx)) + b"\x4f"
                except Err as e:
                    out += b"\x5e" + enc(("enum", e.cls)) + enc(("enum", e.code)) + b"\x5f"
            pos += 1
            out += b"\x1f"
        self.dev.stats["max_rpm"] = max(self.dev.stats["max_rpm"], count)
        return out

    def write_property(self, a, pos):
        t, i, pos = self.objid(a, pos, 0)
        p, pos = ctx_val(a, pos, 1)
        idx, pos = ctx_val(a, pos, 2)
        if p is None or a[pos] != 0x3E:
            raise Err(5, 0)
        v, pos = dec_app(a, pos + 1)
        if a[pos] != 0x3F:
            raise Err(2, 9)  # several values: not written here
        prio, pos = ctx_val(a, pos + 1, 4)
        self.dev.write(t, i, p, idx, v, prio or 16)


def write_json(path, obj):
    tmp = path + ".tmp"
    with open(tmp, "w") as f:
        json.dump(obj, f)
    os.replace(tmp, path)


def watch(dev, sdir):
    while True:
        p = os.path.join(sdir, "poke")
        if os.path.exists(p):
            try:
                with open(p) as f, dev.lock:
                    for line in f:
                        if line.strip():
                            dev.poke(line.strip())
            except (OSError, ValueError, KeyError):
                pass
            try:
                os.unlink(p)
            except FileNotFoundError:
                pass
        with dev.lock:
            dev.mute = os.path.exists(os.path.join(sdir, "mute"))
            try:
                dev.status = int(open(os.path.join(sdir, "status")).read().strip() or 0)
            except (OSError, ValueError):
                dev.status = 0
            try:
                dev.faults = {l.strip() for l in open(os.path.join(sdir, "fault")) if l.strip()}
            except OSError:
                dev.faults = set()
            mem, stats = dev.snapshot(), dict(dev.stats)
        write_json(os.path.join(sdir, "mem.json"), mem)
        write_json(os.path.join(sdir, "stats.json"), stats)
        time.sleep(0.05)


def main():
    argv = sys.argv[1:]
    if len(argv) < 2:
        sys.exit(__doc__)
    port, sdir = int(argv[0]), argv[1]
    args = {"device": 1234, "max_apdu": 1476, "no_rpm": False, "network": None, "mac": b"", "objects": 0}
    i = 2
    while i < len(argv):
        k = argv[i]
        if k == "--no-rpm":
            args["no_rpm"] = True
            i += 1
            continue
        v = argv[i + 1]
        if k == "--device":
            args["device"] = int(v)
        elif k == "--max-apdu":
            args["max_apdu"] = int(v)
        elif k == "--network":
            args["network"] = int(v)
        elif k == "--mac":
            args["mac"] = bytes.fromhex(v)
        elif k == "--objects":
            args["objects"] = int(v)
        i += 2
    os.makedirs(sdir, exist_ok=True)
    dev = Device(args["device"], args["objects"])
    srv = Server(dev, args)
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    sock.bind((os.environ.get("EMU_HOST", "127.0.0.1"), port))
    threading.Thread(target=watch, args=(dev, sdir), daemon=True).start()
    while True:
        data, peer = sock.recvfrom(2048)
        try:
            out = srv.handle(data)
        except (IndexError, struct.error, Err):
            out = None  # a malformed datagram: dropped, as a device does
        if out:
            sock.sendto(out, peer)


if __name__ == "__main__":
    main()
