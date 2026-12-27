#!/usr/bin/env python3
"""An Allen-Bradley Logix controller behind an EtherNet/IP module, for the cip connector tests.

usage: cip_emulator.py <port> <state dir> [--path <port,link>] [--reply-limit <bytes>] [--tags <file>]
It listens on 127.0.0.1, or on $EMU_HOST (the laptop lab, lab/plcsim, sets 0.0.0.0).

Standard library only. EtherNet/IP encapsulation over TCP (RegisterSession,
UnRegisterSession, SendRRData), Unconnected Send with the route path given by --path (default
"1,0"; "" serves the Message Router directly, like a Micro800), Multiple Service Packet, Read
Tag, Read Tag Fragmented, Write Tag, Read-Modify-Write, Get Attributes All / Get Attribute
Single on the Identity object, the Symbol object's tag list (Get Instance Attribute List,
paged) and templates (Get Attribute List, Read Template). Replies are cut at --reply-limit bytes
(default 500) as an unconnected Logix message is: a Read Tag that does not fit answers 0x06.
The framing was checked against the source of pycomm3.

Tags (controller scope):
    Speed REAL 12.5, Count DINT 42, Status DINT 1, Flag BOOL 1, Small SINT -5, Word INT 1234,
    UWord UINT 65000, UD UDINT 4000000000, Big LINT 1234567890123, Ratio LREAL 3.25,
    Setpoint DINT 1000, Speeds DINT[10] = 0, 10, ... 90, Grid INT[3,4] = 10*i + j,
    Trend REAL[200] = i / 2, Name STRING "Line 1", Motor1 Motor, Motors Motor[2]
    and, with --tags FILE, the tags of FILE, a JSON list of ["<name>", "<BOOL|SINT|INT|DINT|LINT|
    USINT|UINT|UDINT|ULINT|REAL|LREAL>", <initial value>].
    Motor: Speed REAL, Running BOOL, Name STRING, Temps REAL[3], Drive Drive (Amps REAL, Fault BOOL)
    and a program Main with Count DINT 7 and Temp REAL 21.0. A system tag and a module tag are
    in the list too, for the connector to leave out.

The test drives it through files in <state dir>:
    poke     "<tag> <json value>" per line (e.g. "Count 99"; atomic tags and elements): written, then removed
    mode     "program": the controller reports PROGRAM mode (else RUN)
    fault    present: a major fault in the identity status
    mute     present: requests get no answer (the controller hangs)
    nomsp    present: Multiple Service Packet answers "service not supported"
    drop     present: every connection is closed, then the file is removed
and reads:
    tags.json  {"Count": 42, ...} the atomic tags and arrays, every 50 ms
    stats.json request counters, the largest Multiple Service Packet, fragments, sessions
"""

import json
import os
import socket
import struct
import sys
import threading
import time

BOOL, SINT, INT, DINT, LINT, USINT, UINT, UDINT, ULINT, REAL, LREAL = (
    0xC1, 0xC2, 0xC3, 0xC4, 0xC5, 0xC6, 0xC7, 0xC8, 0xC9, 0xCA, 0xCB)
FMT = {BOOL: "<B", SINT: "<b", INT: "<h", DINT: "<i", LINT: "<q", USINT: "<B", UINT: "<H", UDINT: "<I",
       ULINT: "<Q", REAL: "<f", LREAL: "<d"}
TYPES = {"BOOL": BOOL, "SINT": SINT, "INT": INT, "DINT": DINT, "LINT": LINT, "USINT": USINT, "UINT": UINT,
         "UDINT": UDINT, "ULINT": ULINT, "REAL": REAL, "LREAL": LREAL}
STRUCT = 0x02A0


def size_of(t):
    return struct.calcsize(FMT[t])


class Template:
    """A structure: members (name, type, info, offset), handle, instance, size."""

    def __init__(self, name, instance, handle, size, members):
        self.name, self.instance, self.handle, self.size, self.members = name, instance, handle, size, members

    def raw(self):
        """Read Template data: member info, then 'Name;n...' and the member names."""
        info = b"".join(struct.pack("<HHI", m[2], m[1], m[3]) for m in self.members)
        names = (self.name + ";n").encode() + b"\x00" + b"".join(m[0].encode() + b"\x00" for m in self.members)
        data = info + names
        while (len(data) + 21) % 4:
            data += b"\x00"
        return data

    def def_words(self):
        return (len(self.raw()) + 21) // 4


STRING_T = Template("ASCIISTRING82", 0x0F01, 0x0FCE, 88, [("LEN", DINT, 0, 0), ("DATA", SINT, 82, 4)])
DRIVE_T = Template("Drive", 0x0102, 0x2345, 8, [("Amps", REAL, 0, 0), ("ZZZZZZZZZZDrive1", SINT, 0, 4),
                                                ("Fault", BOOL, 0, 4)])
# Motor: Speed REAL @0, hidden SINT @4 with Running bit 0, Name STRING @8 (88), Temps REAL[3] @96, Drive @108
MOTOR_T = Template("Motor", 0x0101, 0x1234, 116, [
    ("Speed", REAL, 0, 0), ("ZZZZZZZZZZMotor1", SINT, 0, 4), ("Running", BOOL, 0, 4),
    ("Name", 0x8000 | STRING_T.instance, 0, 8), ("Temps", REAL, 3, 96), ("Drive", 0x8000 | DRIVE_T.instance, 0, 108)])
TEMPLATES = {t.instance: t for t in (STRING_T, DRIVE_T, MOTOR_T)}
BY_HANDLE = {t.handle: t for t in TEMPLATES.values()}


def string_bytes(s):
    b = s.encode()[:82]
    return struct.pack("<i", len(b)) + b + bytes(82 - len(b)) + bytes(2)


def motor_bytes(speed, running, name, temps, amps, fault):
    b = bytearray(116)
    struct.pack_into("<f", b, 0, speed)
    b[4] = (1 if running else 0)
    b[8:96] = string_bytes(name)
    for i, t in enumerate(temps):
        struct.pack_into("<f", b, 96 + 4 * i, t)
    struct.pack_into("<f", b, 108, amps)
    b[112] = 1 if fault else 0
    return b


class Tag:
    def __init__(self, name, type_, dims, data, tpl=None, instance=0):
        self.name, self.type, self.dims, self.data, self.tpl, self.instance = name, type_, dims, data, tpl, instance

    def esize(self):
        return self.tpl.size if self.tpl else size_of(self.type)

    def symbol_type(self):
        t = (0x8000 | self.tpl.instance) if self.tpl else self.type
        return t | (len(self.dims) << 13)


def atomic_tag(name, t, values, dims=()):
    data = bytearray(b"".join(struct.pack(FMT[t], v) for v in values))
    return Tag(name, t, list(dims), data)


class Plc:
    def __init__(self, extra=()):
        self.lock = threading.Lock()
        self.program = False
        self.fault = False
        self.mute = False
        self.nomsp = False
        self.conns = set()
        self.next_session = 0x1000
        self.stats = {"sessions": 0, "requests": 0, "msp": 0, "msp_max": 0, "fragments": 0, "rmw": 0, "writes": 0,
                      "ucmm": 0, "direct": 0, "wrong_path": 0, "tag_list": 0, "templates": 0, "connections": 0,
                      "open": 0, "dropped": 0, "identity": 0, "status": 0, "reads": 0}
        tags = [
            atomic_tag("Speed", REAL, [12.5]), atomic_tag("Count", DINT, [42]), atomic_tag("Status", DINT, [1]),
            atomic_tag("Flag", BOOL, [1]), atomic_tag("Small", SINT, [-5]), atomic_tag("Word", INT, [1234]),
            atomic_tag("UWord", UINT, [65000]), atomic_tag("UD", UDINT, [4000000000]),
            atomic_tag("Big", LINT, [1234567890123]), atomic_tag("Ratio", LREAL, [3.25]),
            atomic_tag("Setpoint", DINT, [1000]),
            atomic_tag("Speeds", DINT, [10 * i for i in range(10)], [10]),
            atomic_tag("Grid", INT, [10 * i + j for i in range(3) for j in range(4)], [3, 4]),
            atomic_tag("Trend", REAL, [i / 2 for i in range(200)], [200]),
            Tag("Name", STRUCT, [], bytearray(string_bytes("Line 1")), STRING_T),
            Tag("Motor1", STRUCT, [], motor_bytes(1450.0, True, "Conveyor", [20.5, 21.5, 22.5], 3.5, False), MOTOR_T),
            Tag("Motors", STRUCT, [2], motor_bytes(100.0, False, "A", [1, 2, 3], 1.0, False) +
                motor_bytes(200.0, True, "B", [4, 5, 6], 2.0, True), MOTOR_T),
            Tag("Program:Main", DINT, [], bytearray(4)),
            atomic_tag("__SystemTag", DINT, [0]),
            atomic_tag("Local:1:I", DINT, [0]),
        ] + [atomic_tag(n, TYPES[t], [v]) for n, t, v in extra]
        self.tags = {}
        for i, t in enumerate(tags):
            t.instance = 0x10 + 7 * i
            self.tags[t.name.lower()] = t
        self.tags["__systemtag"].system = True
        self.programs = {"program:main": {}}
        for i, t in enumerate([atomic_tag("Count", DINT, [7]), atomic_tag("Temp", REAL, [21.0])]):
            t.instance = 0x200 + i
            self.programs["program:main"][t.name.lower()] = t

    # ---- paths
    def resolve(self, path):
        """Symbol and element segments -> (type, tpl, data, offset, elements available) or a status."""
        segs, o = [], 0
        while o < len(path):
            s = path[o]
            if s == 0x91:
                n = path[o + 1]
                segs.append(("sym", path[o + 2:o + 2 + n].decode(errors="replace")))
                o += 2 + n + (n & 1)
            elif s == 0x28:
                segs.append(("idx", path[o + 1]))
                o += 2
            elif s == 0x29:
                segs.append(("idx", struct.unpack_from("<H", path, o + 2)[0]))
                o += 4
            elif s == 0x2A:
                segs.append(("idx", struct.unpack_from("<I", path, o + 2)[0]))
                o += 6
            else:
                return 0x04
        if not segs or segs[0][0] != "sym":
            return 0x04
        name = segs[0][1].lower()
        scope = self.tags
        if name.startswith("program:"):
            if name not in self.programs or len(segs) < 2 or segs[1][0] != "sym":
                return 0x05
            scope = self.programs[name]
            segs = segs[1:]
            name = segs[0][1].lower()
        tag = scope.get(name)
        if tag is None or name.startswith("program:"):
            return 0x05
        type_, tpl, data, off = tag.type, tag.tpl, tag.data, 0
        dims = list(tag.dims)
        count = 1
        for d in dims:
            count *= d
        i = 1
        while i < len(segs):
            kind, val = segs[i]
            if kind == "idx":
                idx = [val]
                while i + 1 < len(segs) and segs[i + 1][0] == "idx":
                    i += 1
                    idx.append(segs[i][1])
                if not dims or len(idx) != len(dims) or any(x >= d for x, d in zip(idx, dims)):
                    return (0xFF, 0x2105)
                flat = 0
                for x, d in zip(idx, dims):
                    flat = flat * d + x
                esize = tpl.size if tpl else size_of(type_)
                off += flat * esize
                count -= flat
                dims = []
            else:
                if not tpl or dims:
                    return 0x04
                m = next((m for m in tpl.members if m[0].lower() == val.lower()), None)
                if m is None:
                    return 0x04
                mname, mtype, info, moff = m
                off += moff
                if mtype & 0x8000:
                    tpl = TEMPLATES[mtype & 0x0FFF]
                    type_ = STRUCT
                else:
                    tpl = None
                    type_ = mtype
                if mtype == BOOL:
                    return ("bit", data, off, info)
                dims = [info] if info else []
                count = info if info else 1
            i += 1
        return (type_, tpl, data, off, count)

    def type_header(self, type_, tpl):
        return struct.pack("<HH", STRUCT, tpl.handle) if tpl else struct.pack("<H", type_)

    # ---- services
    def tag_service(self, service, path, data, limit):
        r = self.resolve(path)
        if isinstance(r, int):
            return r, b"", 0
        if isinstance(r, tuple) and len(r) == 2:
            return r[0], b"", r[1]
        if r[0] == "bit":  # a BOOL member: read as BOOL
            _, mem, off, bit = r
            if service == 0x4C:
                return 0, struct.pack("<HB", BOOL, 1 if mem[off] >> bit & 1 else 0), 0
            if service == 0x4D:
                v = data[4] if len(data) >= 5 else 0
                mem[off] = (mem[off] | (1 << bit)) if v else (mem[off] & ~(1 << bit))
                return 0, b"", 0
            return 0x08, b"", 0
        type_, tpl, mem, off, avail = r
        esize = tpl.size if tpl else size_of(type_)
        if service in (0x4C, 0x52):
            self.stats["reads"] += 1
            if len(data) < 2:
                return 0x13, b"", 0
            count = struct.unpack_from("<H", data)[0]
            if count < 1 or count > avail:
                return 0xFF, b"", 0x2105
            value = bytes(mem[off:off + count * esize])
            head = self.type_header(type_, tpl)
            start = 0
            if service == 0x52:
                if len(data) < 6:
                    return 0x13, b"", 0
                start = struct.unpack_from("<I", data, 2)[0]
                self.stats["fragments"] += 1
            room = max(limit - 4 - len(head), 0)
            part = value[start:start + room]
            status = 0x06 if start + len(part) < len(value) else 0
            if service == 0x4C and status:
                part = part  # a Read Tag that does not fit: the first part, status 0x06
            return status, head + part, 0
        if service == 0x4D:
            self.stats["writes"] += 1
            if len(data) < 4:
                return 0x13, b"", 0
            t = struct.unpack_from("<H", data)[0]
            o = 2
            if t == STRUCT:
                h = struct.unpack_from("<H", data, 2)[0]
                o = 4
                if not tpl or h != tpl.handle:
                    return 0xFF, b"", 0x2107
            elif t != type_ or tpl:
                return 0xFF, b"", 0x2107
            count = struct.unpack_from("<H", data, o)[0]
            payload = data[o + 2:]
            if count < 1 or count > avail or len(payload) != count * esize:
                return 0x13 if len(payload) < count * esize else 0x15, b"", 0
            mem[off:off + len(payload)] = payload
            return 0, b"", 0
        if service == 0x4E:
            self.stats["rmw"] += 1
            if tpl or type_ not in (SINT, INT, DINT, LINT, USINT, UINT, UDINT, ULINT):
                return 0xFF, b"", 0x2107
            size = struct.unpack_from("<H", data)[0]
            if size != esize or len(data) != 2 + 2 * size:
                return 0x13, b"", 0
            for k in range(size):
                mem[off + k] = (mem[off + k] & data[2 + size + k]) | data[2 + k]
            return 0, b"", 0
        return 0x08, b"", 0

    def symbols(self, scope, start, limit):
        out, status = b"", 0
        items = sorted(scope.values(), key=lambda t: t.instance)
        for t in items:
            if t.instance < start:
                continue
            name = t.name.encode()
            sym_type = t.symbol_type() | (0x1000 if getattr(t, "system", False) else 0)
            dims = (t.dims + [0, 0, 0])[:3]
            e = struct.pack("<IH", t.instance, len(name)) + name + struct.pack("<HIII", sym_type, *dims)
            if len(out) + len(e) > limit - 8:
                status = 0x06
                break
            out += e
        return status, out

    def class_service(self, service, cls, inst, attr, data, limit, path):
        if cls == 0x01 and inst == 1:
            status_word = (0x70 if self.program else 0x60) | (0x0400 if self.fault else 0) | 0x3000
            if service == 0x01:
                self.stats["identity"] += 1
                name = b"1756-L83E/B"
                return 0, struct.pack("<HHHBBHI", 1, 14, 166, 33, 11, status_word, 0x00C0FFEE) + bytes([len(name)]) + name, 0
            if service == 0x0E and attr == 5:
                self.stats["status"] += 1
                return 0, struct.pack("<H", status_word), 0
            return 0x08, b"", 0
        if cls == 0x6B and service == 0x55:
            self.stats["tag_list"] += 1
            scope = self.tags
            if path and path[0] == 0x91:
                n = path[1]
                pname = path[2:2 + n].decode(errors="replace").lower()
                if pname not in self.programs:
                    return 0x05, b"", 0
                scope = self.programs[pname]
            status, out = self.symbols(scope, inst, limit)
            return status, out, 0
        if cls == 0x6C:
            t = TEMPLATES.get(inst)
            if t is None:
                return 0x05, b"", 0
            self.stats["templates"] += 1
            if service == 0x03:
                if len(data) < 2:
                    return 0x13, b"", 0
                n = struct.unpack_from("<H", data)[0]
                out = struct.pack("<H", n)
                for k in range(n):
                    a = struct.unpack_from("<H", data, 2 + 2 * k)[0]
                    if a == 4:
                        out += struct.pack("<HHI", 4, 0, t.def_words())
                    elif a == 5:
                        out += struct.pack("<HHI", 5, 0, t.size)
                    elif a == 2:
                        out += struct.pack("<HHH", 2, 0, len(t.members))
                    elif a == 1:
                        out += struct.pack("<HHH", 1, 0, t.handle)
                    else:
                        return 0x0A, b"", 0
                return 0, out, 0
            if service == 0x4C:
                off, cnt = struct.unpack_from("<IH", data)
                raw = t.raw()
                part = raw[off:off + min(cnt, limit - 8)]
                return (0x06 if off + len(part) < len(raw) else 0), part, 0
            return 0x08, b"", 0
        return 0x05, b"", 0

    def dispatch(self, req, limit):
        """A CIP request -> its reply bytes."""
        if len(req) < 2 or len(req) < 2 + 2 * req[1]:
            return bytes([(req[0] if req else 0) | 0x80, 0, 0x13, 0])
        service, words = req[0], req[1]
        path, data = req[2:2 + 2 * words], req[2 + 2 * words:]
        status, out, ext = 0x08, b"", 0
        if service == 0x0A:
            if self.nomsp:
                status = 0x08
            else:
                self.stats["msp"] += 1
                n = struct.unpack_from("<H", data)[0]
                self.stats["msp_max"] = max(self.stats["msp_max"], n)
                offs = [struct.unpack_from("<H", data, 2 + 2 * k)[0] for k in range(n)] + [len(data)]
                replies, used, failed = [], 4 + 2 + 2 * n, False
                for k in range(n):
                    sub = data[offs[k]:offs[k + 1]]
                    r = self.dispatch(sub, max(limit - used, 8))
                    if used + len(r) > limit:  # does not fit: partial, no data
                        r = bytes([sub[0] | 0x80, 0, 0x06, 0])
                    failed |= r[2] != 0
                    replies.append(r)
                    used += len(r)
                body = struct.pack("<H", n)
                o = 2 + 2 * n
                for r in replies:
                    body += struct.pack("<H", o)
                    o += len(r)
                out = body + b"".join(replies)
                status = 0x1E if failed else 0
        elif path[:1] in (b"\x91",) and service in (0x4C, 0x4D, 0x4E, 0x52):
            status, out, ext = self.tag_service(service, path, data, limit)
        else:
            cls = inst = attr = None
            o, prefix = 0, b""
            if path[:1] == b"\x91":  # a program scope before the class (tag list of a program)
                n = path[1]
                prefix = path[:2 + n + (n & 1)]
                o = len(prefix)
            while o < len(path):
                s = path[o]
                if s == 0x20:
                    cls, o = path[o + 1], o + 2
                elif s == 0x21:
                    cls, o = struct.unpack_from("<H", path, o + 2)[0], o + 4
                elif s == 0x24:
                    inst, o = path[o + 1], o + 2
                elif s == 0x25:
                    inst, o = struct.unpack_from("<H", path, o + 2)[0], o + 4
                elif s == 0x26:
                    inst, o = struct.unpack_from("<I", path, o + 2)[0], o + 6
                elif s == 0x30:
                    attr, o = path[o + 1], o + 2
                else:
                    break
            if cls is not None:
                status, out, ext = self.class_service(service, cls, inst or 0, attr, data, limit, prefix)
        head = bytes([service | 0x80, 0, status, 1 if ext else 0]) + (struct.pack("<H", ext) if ext else b"")
        return head + out


def recv_exact(conn, n):
    b = b""
    while len(b) < n:
        chunk = conn.recv(n - len(b))
        if not chunk:
            raise ConnectionError("closed")
        b += chunk
    return b


def encap(cmd, session, status, context, data=b""):
    return struct.pack("<HHII8sI", cmd, len(data), session, status, context, 0) + data


def parse_route(text):
    out = b""
    parts = [p.strip() for p in text.split(",") if p.strip()]
    for k in range(0, len(parts) - 1, 2):
        out += bytes([int(parts[k]), int(parts[k + 1])])
    return out


def serve(plc, conn, args):
    with plc.lock:
        plc.stats["connections"] += 1
        plc.stats["open"] += 1
        plc.conns.add(conn)
    session = 0
    route = parse_route(args["path"])
    try:
        while True:
            head = recv_exact(conn, 24)
            cmd, length, sess, _, context, _ = struct.unpack("<HHII8sI", head)
            body = recv_exact(conn, length) if length else b""
            if cmd == 0x65:
                with plc.lock:
                    plc.next_session += 1
                    session = plc.next_session
                    plc.stats["sessions"] += 1
                conn.sendall(encap(0x65, session, 0, context, body[:4]))
                continue
            if cmd == 0x66:
                return
            if cmd != 0x6F:
                conn.sendall(encap(cmd, sess, 0x01, context))
                continue
            if sess != session or not session:
                conn.sendall(encap(cmd, sess, 0x64, context))
                continue
            if plc.mute:
                continue
            # CPF: interface handle, timeout, items: null address, unconnected data
            n_items = struct.unpack_from("<H", body, 6)[0]
            o, msg = 8, b""
            for _ in range(n_items):
                t, ln = struct.unpack_from("<HH", body, o)
                if t == 0xB2:
                    msg = body[o + 4:o + 4 + ln]
                o += 4 + ln
            with plc.lock:
                plc.stats["requests"] += 1
                reply = handle_message(plc, msg, route, args["limit"])
            cpf = struct.pack("<IHHHHHH", 0, 0, 2, 0, 0, 0xB2, len(reply)) + reply
            conn.sendall(encap(0x6F, session, 0, context, cpf))
    except (ConnectionError, OSError, struct.error):
        pass
    finally:
        with plc.lock:
            plc.stats["open"] -= 1
            plc.conns.discard(conn)
        conn.close()


def handle_message(plc, msg, route, limit):
    if len(msg) >= 10 and msg[0] == 0x52 and msg[2:6] == b"\x20\x06\x24\x01":
        plc.stats["ucmm"] += 1
        ln = struct.unpack_from("<H", msg, 8)[0]
        inner = msg[10:10 + ln]
        o = 10 + ln + (ln & 1)
        words = msg[o] if o < len(msg) else 0
        got = msg[o + 2:o + 2 + 2 * words]
        if got != route or not route:
            plc.stats["wrong_path"] += 1
            return bytes([0xD2, 0, 0x01, 1]) + struct.pack("<H", 0x0312)
        return plc.dispatch(inner, limit)
    plc.stats["direct"] += 1
    if route and msg[:1] in (b"\x4c", b"\x4d", b"\x4e", b"\x52", b"\x0a", b"\x55"):
        # the Ethernet module itself has no tags
        return bytes([msg[0] | 0x80, 0, 0x08, 0])
    return plc.dispatch(msg, limit)


def watch(plc, sdir):
    while True:
        p = os.path.join(sdir, "poke")
        if os.path.exists(p):
            with open(p) as f:
                for line in f:
                    if line.strip():
                        name, value = line.strip().split(None, 1)
                        with plc.lock:
                            t = plc.tags.get(name.lower())
                            if t and not t.tpl:
                                v = json.loads(value)
                                vals = v if isinstance(v, list) else [v]
                                t.data[:len(vals) * size_of(t.type)] = b"".join(struct.pack(FMT[t.type], x) for x in vals)
            os.remove(p)
        mode = os.path.join(sdir, "mode")
        plc.program = os.path.exists(mode) and open(mode).read().strip() == "program"
        plc.fault = os.path.exists(os.path.join(sdir, "fault"))
        plc.mute = os.path.exists(os.path.join(sdir, "mute"))
        plc.nomsp = os.path.exists(os.path.join(sdir, "nomsp"))
        p = os.path.join(sdir, "drop")
        if os.path.exists(p):
            with plc.lock:
                for c in list(plc.conns):
                    try:
                        c.shutdown(socket.SHUT_RDWR)
                    except OSError:
                        pass
                plc.stats["dropped"] += 1
            os.remove(p)
        snap = {}
        with plc.lock:
            for t in plc.tags.values():
                if t.tpl or t.name.startswith(("__", "Program:", "Local:")):
                    continue
                n = len(t.data) // size_of(t.type)
                vals = [struct.unpack_from(FMT[t.type], t.data, k * size_of(t.type))[0] for k in range(n)]
                snap[t.name] = vals if t.dims else vals[0]
            snap["Motor1.Speed"] = struct.unpack_from("<f", plc.tags["motor1"].data, 0)[0]
            snap["Name"] = plc.tags["name"].data[4:4 + struct.unpack_from("<i", plc.tags["name"].data)[0]].decode()
            stats = json.loads(json.dumps(plc.stats))
        write_json(os.path.join(sdir, "tags.json"), snap)
        write_json(os.path.join(sdir, "stats.json"), stats)
        time.sleep(0.05)


def write_json(path, obj):
    tmp = path + ".tmp"
    with open(tmp, "w") as f:
        json.dump(obj, f)
    os.replace(tmp, path)


def main():
    port, sdir = int(sys.argv[1]), sys.argv[2]
    args = {"path": "1,0", "limit": 500, "tags": []}
    rest = sys.argv[3:]
    while rest:
        flag = rest.pop(0)
        if flag == "--path":
            args["path"] = rest.pop(0)
        elif flag == "--reply-limit":
            args["limit"] = int(rest.pop(0))
        elif flag == "--tags":
            with open(rest.pop(0)) as f:
                args["tags"] = json.load(f)
    plc = Plc(args["tags"])
    srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    srv.bind((os.environ.get("EMU_HOST", "127.0.0.1"), port))
    srv.listen(16)
    threading.Thread(target=watch, args=(plc, sdir), daemon=True).start()
    while True:
        conn, _ = srv.accept()
        threading.Thread(target=serve, args=(plc, conn, args), daemon=True).start()


if __name__ == "__main__":
    main()
