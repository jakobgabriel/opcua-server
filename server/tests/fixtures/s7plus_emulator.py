"""An S7-1500 with two optimized data blocks, for the s7plus end-to-end test (test_e2e.c).

Runs the PLC emulator of the s7commplus package (MIT, pip install s7commplus) with the
type information a TIA project would give these blocks:

    "Data" (DB1)                       "Motor_DB" (DB2)
      temperature  Real        @0        speed    Real  @0
      count        Int         @4        enabled  Bool  @4.0
      running      Bool        @6.1
      name         String[254] @8
      setpoint     Real        @264
      big          DInt        @268
      levels       Array[1..3] of Int @272
      motor        Struct { rpm UDInt @280, on Bool @284.0 }
      ghost        Int  (in the type information, but the PLC refuses it)
      grid         Array[0..1, 1..3] of Int @320
      pumps        Array[1..2] of Struct { rpm UDInt, on Bool } @340

usage: s7plus_emulator.py <port> <state dir> [<cert> <key>]
It listens on 127.0.0.1, or on $EMU_HOST (the laptop lab, lab/plcsim, sets 0.0.0.0).

The test changes and inspects the memory through files in <state dir>: it writes
"poke" ("<db> <offset> <hex>" per line), which is applied and removed; the emulator
rewrites "db1.hex" and "db2.hex" (the blocks' bytes) every 50 ms."""

import os
import struct
import sys
import time

from s7commplus.server import S7CommPlusServer
from s7commplus.vlq import encode_uint32_vlq

TI_DATA, TI_MOTOR, TI_MOTOR_STRUCT = 0x90000001, 0x90000002, 0x90000003
SDT = {"Bool": 1, "Int": 5, "DInt": 7, "Real": 8, "String": 19, "UDInt": 54, "Struct": 17}


def vartype(lid, sdt, info_type, info, bit=0):
    flags = (info_type << 12) | bit
    return struct.pack("<II", lid, 0x1000 + lid) + bytes([SDT[sdt]]) + struct.pack(">H", flags) + bytes([bit]) + info


def scalar(lid, sdt, offset, bit=0):
    return vartype(lid, sdt, 8, struct.pack("<HH", offset, offset), bit)


def string(lid, length, offset):
    return vartype(lid, "String", 9, struct.pack("<HHII", length, length + 2, offset, offset))


def array(lid, sdt, offset, lower, count):
    return vartype(lid, sdt, 10, struct.pack("<HHIIiI", 0, 0, offset, offset, lower, count))


def md_array(lid, sdt, offset, dims):
    """dims as declared [(lower, count), ...]; stored the other way round ([0] varies fastest)."""
    stored = list(reversed(dims)) + [(0, 0)] * (6 - len(dims))
    total = 1
    for _, c in dims:
        total *= c
    info = struct.pack("<HHIIiI", 0, 0, offset, offset, 0, total)
    info += struct.pack("<6i", *[lo for lo, _ in stored]) + struct.pack("<6I", *[c for _, c in stored])
    return vartype(lid, sdt, 11, info)


def struct_array(lid, offset, relation, lower, count):
    info = struct.pack("<HHIIiI", 0, 0, offset, offset, lower, count) + struct.pack("<III", 0, 0, relation) + bytes(16)
    return vartype(lid, "Struct", 13, info)


def struct_member(lid, offset, relation):
    return vartype(lid, "Struct", 12, struct.pack("<HHIII4I", 0, 0, offset, offset, relation, 0, 0, 0, 0))


def type_object(rid, members):
    """A type: its vartype list (one block: FirstId, elements) and varname list."""
    elements = b"".join(m for _, m in members)
    names = b"".join(bytes([len(n)]) + n.encode() + b"\x00" for n, _ in members)
    return (
        b"\xa1" + struct.pack(">I", rid) + encode_uint32_vlq(1) + b"\x00\x00"
        + b"\xab" + struct.pack(">H", 4 + len(elements)) + struct.pack("<I", 0) + elements + b"\x00\x00"
        + b"\xac" + struct.pack(">H", len(names)) + names + b"\x00\x00"
        + b"\xa2"
    )


def type_info_reply():
    data = [
        ("temperature", scalar(10, "Real", 0)),
        ("count", scalar(11, "Int", 4)),
        ("running", scalar(12, "Bool", 6, 1)),
        ("name", string(13, 254, 8)),
        ("setpoint", scalar(14, "Real", 264)),
        ("big", scalar(15, "DInt", 268)),
        ("levels", array(16, "Int", 272, 1, 3)),
        ("motor", struct_member(17, 280, TI_MOTOR_STRUCT)),
        ("ghost", scalar(18, "Int", 300)),
        ("grid", md_array(19, "Int", 320, [(0, 2), (1, 3)])),
        ("pumps", struct_array(20, 340, TI_MOTOR_STRUCT, 1, 2)),
    ]
    motor_struct = [("rpm", scalar(1, "UDInt", 0)), ("on", scalar(2, "Bool", 4, 0))]
    motor_db = [("speed", scalar(10, "Real", 0)), ("enabled", scalar(11, "Bool", 4, 0))]
    container = (
        b"\xa1" + struct.pack(">I", 537) + encode_uint32_vlq(534) + b"\x00\x00"
        + type_object(TI_DATA, data) + type_object(TI_MOTOR_STRUCT, motor_struct) + type_object(TI_MOTOR, motor_db)
        + b"\xa2"
    )
    return encode_uint32_vlq(0) + container + struct.pack(">I", 0)


def main():
    port, state = int(sys.argv[1]), sys.argv[2]
    tls = len(sys.argv) >= 5
    srv = S7CommPlusServer(protocol_version=2 if tls else 1)
    reply = type_info_reply()
    db1 = bytearray(512)
    db1[0:4] = struct.pack(">f", 21.5)
    db1[4:6] = struct.pack(">h", -5)
    db1[6] = 0x02
    db1[8:15] = bytes([254, 5]) + b"Pump1"
    db1[272:278] = struct.pack(">hhh", 7, 8, 9)
    db1[280:284] = struct.pack(">I", 1500)
    db1[320:332] = struct.pack(">6h", 1, 2, 3, 4, 5, 6)
    db1[340:344] = struct.pack(">I", 100)
    db1[348:352] = struct.pack(">I", 200)
    db1[352] = 0x01
    grid = {(19, e): ("Int", 320 + 2 * e, 0) for e in range(6)}
    pumps = {}
    for e in range(2):
        pumps[(20, e, 1, 1)] = ("UDInt", 340 + 8 * e, 0)
        pumps[(20, e, 1, 2)] = ("Bool", 344 + 8 * e, 0)
    data = srv.register_symbolic_db(1, db1, TI_DATA, reply, {
        (10,): ("Real", 0, 0), (11,): ("Int", 4, 0), (12,): ("Bool", 6, 1), (13,): ("String", 8, 0),
        (14,): ("Real", 264, 0), (15,): ("DInt", 268, 0),
        (16, 0): ("Int", 272, 0), (16, 1): ("Int", 274, 0), (16, 2): ("Int", 276, 0),
        (17, 1): ("UDInt", 280, 0), (17, 2): ("Bool", 284, 0), **grid, **pumps,
    })
    data.name = "Data"
    db2 = bytearray(16)
    db2[0:4] = struct.pack(">f", 3.25)
    motor = srv.register_symbolic_db(2, db2, TI_MOTOR, reply, {(10,): ("Real", 0, 0), (11,): ("Bool", 4, 0)})
    motor.name = "Motor_DB"
    if tls:
        srv.start(host=os.environ.get("EMU_HOST", "127.0.0.1"), port=port, use_tls=True, tls_cert=sys.argv[3], tls_key=sys.argv[4])
    else:
        srv.start(host=os.environ.get("EMU_HOST", "127.0.0.1"), port=port)
    print("listening", flush=True)
    blocks = {1: data, 2: motor}
    poke = os.path.join(state, "poke")
    while True:
        if os.path.exists(poke):
            with open(poke) as f:
                for line in f:
                    db, offset, value = line.split()
                    blocks[int(db)].write(int(offset), bytes.fromhex(value))
            os.unlink(poke)
        for n, db in blocks.items():
            tmp = os.path.join(state, f"db{n}.tmp")
            with open(tmp, "w") as f:
                f.write(db.read(0, len(db.data)).hex())
            os.replace(tmp, os.path.join(state, f"db{n}.hex"))
        time.sleep(0.05)


if __name__ == "__main__":
    main()
