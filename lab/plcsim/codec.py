"""Variables of the lab PLCs by name: the address of each variable (as lab/line.json gives it, the
same string the gateway's bridge uses) decoded to and from the PLC's memory, per protocol.

    s7       DB<n>.DBX<byte>.<bit>, DB<n>.DBW<byte>:int, DB<n>.DBD<byte>:real|dint   big-endian
    s7plus   Data.<member>, Motor_DB.<member> of the s7plus emulator's fixed layout   big-endian
    ads      the symbol name, with "type" BOOL, INT, DINT, REAL, LREAL, STRING(n)     little-endian
    fins     D<word>:int16|uint16|float32 (low word first), CIO<word>.<bit>          big-endian words
    cip      <Tag>:<TYPE>                                                             JSON values
"""
import re
import struct

S7_TYPES = {"int": ">h", "word": ">H", "dint": ">i", "dword": ">I", "real": ">f", "lreal": ">d"}
ADS_TYPES = {"BOOL": "<?", "INT": "<h", "UINT": "<H", "DINT": "<i", "UDINT": "<I", "REAL": "<f", "LREAL": "<d"}
# the s7plus emulator's DBs (server/connectors/s7plus/tests/s7plus_emulator.py): member -> (db, offset, type, bit)
S7PLUS = {
    "Data.temperature": (1, 0, "Real", 0), "Data.count": (1, 4, "Int", 0), "Data.running": (1, 6, "Bool", 1),
    "Data.setpoint": (1, 264, "Real", 0), "Data.big": (1, 268, "DInt", 0),
    "Motor_DB.speed": (2, 0, "Real", 0), "Motor_DB.enabled": (2, 4, "Bool", 0),
}
S7PLUS_FMT = {"Real": ">f", "Int": ">h", "DInt": ">i"}


def s7_spec(address):
    m = re.fullmatch(r"DB(\d+)\.DBX(\d+)\.([0-7])", address)
    if m:
        return int(m[1]), int(m[2]), "bool", int(m[3])
    m = re.fullmatch(r"DB(\d+)\.DB[BWD](\d+):(\w+)", address)
    if not m or m[3] not in S7_TYPES:
        raise ValueError(f"unsupported s7 address {address}")
    return int(m[1]), int(m[2]), m[3], 0


def bytes_get(buf, off, typ, bit):
    """A value from a big-endian byte buffer (s7, s7plus)."""
    if typ.lower() == "bool":
        return bool(buf[off] >> bit & 1)
    fmt = S7_TYPES.get(typ) or S7PLUS_FMT[typ]
    v = struct.unpack_from(fmt, buf, off)[0]
    return round(v, 4) if isinstance(v, float) else v


def bytes_put(buf, off, typ, bit, value):
    """Change a copy of the bytes at off: returns (offset, new bytes)."""
    if typ.lower() == "bool":
        b = buf[off] | (1 << bit) if value else buf[off] & ~(1 << bit)
        return off, bytes([b & 0xFF])
    fmt = S7_TYPES.get(typ) or S7PLUS_FMT[typ]
    return off, struct.pack(fmt, int(round(value)) if fmt[-1] in "hHiI" else float(value))


def ads_get(hexval, typ):
    raw = bytes.fromhex(hexval)
    if typ.startswith("STRING"):
        return raw.split(b"\0", 1)[0].decode("latin-1")
    v = struct.unpack_from(ADS_TYPES[typ], raw)[0]
    return round(v, 4) if isinstance(v, float) else v


def ads_hex(typ, value):
    if typ.startswith("STRING"):
        n = int(re.search(r"\((\d+)\)", typ)[1]) if "(" in typ else 80
        return (str(value).encode("latin-1", "replace")[:n].ljust(n + 1, b"\0")).hex()
    fmt = ADS_TYPES[typ]
    if fmt[-1] in "hHiI":
        value = int(round(value))
    return struct.pack(fmt, value).hex()


def fins_spec(address):
    m = re.fullmatch(r"CIO(\d+)\.(\d\d)", address)
    if m:
        return "CIO", int(m[1]), "bool", int(m[2])
    m = re.fullmatch(r"D(\d+)(?::(\w+))?", address)
    if not m:
        raise ValueError(f"unsupported fins address {address}")
    return "D", int(m[1]), m[2] or "uint16", 0


def fins_get(mem, address):
    area, word, typ, bit = fins_spec(address)
    w = lambda i: int(mem[f"{area}{i}"], 16)
    if typ == "bool":
        return bool(w(word) >> bit & 1)
    if typ == "float32":
        return round(struct.unpack(">f", struct.pack(">HH", w(word + 1), w(word)))[0], 4)
    return struct.unpack(">h" if typ == "int16" else ">H", struct.pack(">H", w(word)))[0]


def fins_poke(mem, address, value):
    """The poke line: '<area><word> <hex words>'."""
    area, word, typ, bit = fins_spec(address)
    if typ == "bool":
        cur = int(mem[f"{area}{word}"], 16)
        cur = cur | (1 << bit) if value else cur & ~(1 << bit)
        return f"{area}{word} {cur:04x}"
    if typ == "float32":
        hi, lo = struct.unpack(">HH", struct.pack(">f", float(value)))
        return f"{area}{word} {lo:04x}{hi:04x}"
    return f"{area}{word} " + struct.pack(">h" if typ == "int16" else ">H", int(round(value))).hex()


def cip_name(address):
    return address.split(":")[0]


CIP_TYPES = {"BOOL", "SINT", "INT", "DINT", "LINT", "REAL", "LREAL"}


def cip_tags(variables):
    """The --tags list of the cip emulator for a PLC's variables."""
    out = []
    for v in variables.values():
        name, typ = v["address"].split(":")
        if typ not in CIP_TYPES:
            raise ValueError(f"unsupported cip type {typ}")
        out.append([name, typ, v.get("init", 0)])
    return out


def ads_symbols(variables):
    return [[v["address"], v["type"]] for v in variables.values()]
