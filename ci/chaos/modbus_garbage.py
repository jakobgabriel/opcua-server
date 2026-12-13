#!/usr/bin/env python3
"""A Modbus/TCP 'device' that answers with wrong, short, oversized and exception responses, or hangs up."""
import os, random, socket, struct, sys, threading, time
rnd = random.Random(3); END = time.time() + float(sys.argv[2])
srv = socket.socket(); srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
srv.bind(("127.0.0.1", int(sys.argv[1]))); srv.listen(8); srv.settimeout(1)
def serve(c):
    c.settimeout(2)
    try:
        while time.time() < END:
            q = c.recv(260)
            if len(q) < 8: return
            tid, _, _, uid, fc = struct.unpack(">HHHBB", q[:8])
            k = rnd.random()
            if k < 0.2: pdu = bytes([fc | 0x80, rnd.randrange(256)])
            elif k < 0.4: pdu = bytes([fc, rnd.randrange(256)]) + os.urandom(rnd.randrange(0, 250))
            elif k < 0.5: pdu = b""
            elif k < 0.6: c.close(); return
            elif k < 0.7: time.sleep(3); continue
            else:
                n = struct.unpack(">H", q[10:12])[0] if len(q) >= 12 else 1
                pdu = bytes([fc, min(2 * n, 255)]) + os.urandom(min(2 * n, 255))
            ln = len(pdu) + 1 if rnd.random() < 0.8 else rnd.randrange(65536)
            c.sendall(struct.pack(">HHHB", tid if rnd.random() < 0.9 else rnd.randrange(65536), 0, ln, uid) + pdu)
    except OSError:
        pass
    finally:
        c.close()
while time.time() < END:
    try: c, _ = srv.accept()
    except socket.timeout: continue
    threading.Thread(target=serve, args=(c,), daemon=True).start()
