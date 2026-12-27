/* The own Modbus client of the modbus connector (gw_mbclient.h): the response parser on raw
 * bytes for every function (reads, writes, 17, 22, 23, 43 and raw ones), RTU frame lengths,
 * MBAP headers, device identification, and the whole client (TCP with pipelined transactions
 * and auto in flight, RTU with CRC and unit checks) on a socket pair whose far end sends the
 * input as the device's byte stream.
 * Input: one mode byte (its high bits pick the second set of functions), a parameter byte,
 * then the bytes. */
#include <sys/socket.h>
#include <unistd.h>

#include "fuzz_common.h"
#include "gw_mbclient.h"

static const uint8_t FCS[16] = {1, 2, 3, 4, 5, 6, 15, 16, 17, 22, 23, 43, 8, 7, 24, 65};
static bool second; /* the functions FCS[8..15] */

/* A request of function FCS[param & 7] (of the second set when chosen) whose count comes from
 * the parameter. regs holds MBCL_MAX_READ_BITS values, out MBCL_MAX_PDU bytes. */
static mbcl_req request(uint8_t param, uint8_t count, uint16_t *regs, uint8_t *out) {
    uint8_t fc = FCS[(param & 7) | (second ? 8 : 0)];
    for (int i = 0; i < 256; i++) regs[i] = (uint16_t)(i * 7 + count);
    mbcl_req r = {.unit = 1, .fc = fc, .addr = (uint16_t)(count << 4), .regs = regs, .out = out,
                  .out_cap = (param & 8) ? 4 : MBCL_MAX_PDU};
    if (fc == MBCL_FC_MASK_WRITE) {
        r.count = 1;
    } else if (fc == MBCL_FC_READ_WRITE) {
        r.count = (uint16_t)((param & 8) ? MBCL_MAX_READ_REGS : 1 + count % MBCL_MAX_READ_REGS);
        r.waddr = (uint16_t)(count * 3);
        r.wcount = (uint16_t)(1 + count % MBCL_MAX_RW_WRITE);
        r.wregs = regs + 128;
    } else if (fc > 16) { /* raw: 43 asks for device identification, the rest send a few bytes */
        static uint8_t ask[8];
        ask[0] = 0x0E, ask[1] = (uint8_t)(1 + count % 4), ask[2] = count;
        r.data = ask;
        r.data_len = fc == MBCL_FC_MEI ? 3 : count % 8;
    } else {
        int max = fc <= 2 ? MBCL_MAX_READ_BITS : fc <= 4 ? MBCL_MAX_READ_REGS : fc <= 6 ? 1 : fc == 15 ? MBCL_MAX_WRITE_BITS : MBCL_MAX_WRITE_REGS;
        r.count = (uint16_t)((param & 8) ? max : 1 + count % (max < 255 ? max : 255));
    }
    return r;
}

static void client(const uint8_t *data, size_t size, uint8_t param, bool rtu, bool devid) {
    int sv[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv)) return;
    int big = 1 << 20;
    setsockopt(sv[1], SOL_SOCKET, SO_SNDBUF, &big, sizeof big);
    setsockopt(sv[0], SOL_SOCKET, SO_RCVBUF, &big, sizeof big);
    if (size && write(sv[1], data, size) < 0) {
        close(sv[0]), close(sv[1]);
        return;
    }
    shutdown(sv[1], SHUT_WR); /* the device says nothing more: the client sees the end, never waits */
    mbcli *c = mbcl_on_fd(sv[0], &(mbcl_opts){.rtu = rtu, .baud = 115200, .max_in_flight = 1 + (param >> 4),
                                              .auto_in_flight = (param & 0x80) != 0, .timeout_ms = 100,
                                              .byte_timeout_ms = 10, .broadcast_delay_ms = 1});
    if (devid) {
        static mbcl_device_id id;
        (void)mbcl_read_device_id(c, 1, 1 + param % 3, &id);
        if (id.n > sizeof id.obj / sizeof *id.obj) abort();
        mbcl_close(c);
        close(sv[1]);
        return;
    }
    static uint16_t regs[6][MBCL_MAX_READ_BITS];
    static uint8_t out[6][MBCL_MAX_PDU];
    mbcl_req r[6];
    for (int round = 0; round < 2; round++) { /* twice: auto in flight goes on from the first */
        for (int i = 0; i < 6; i++) {
            r[i] = request((uint8_t)(param + i), (uint8_t)(i * 37 + param), regs[i], out[i]);
            if (rtu && (param & 0x40) && i == 5) r[i].unit = 0; /* a broadcast */
        }
        int rc = mbcl_run(c, r, 6);
        for (int i = 0; i < 6; i++) {
            if (r[i].result == 0x2FF || (rc < 0 && r[i].result > 0x2FF)) abort(); /* every request has a result */
            if (!r[i].result && r[i].out_len > r[i].out_cap) abort();
        }
        int level, ceiling;
        mbcl_in_flight(c, &level, &ceiling);
        if (level < 1 || level > ceiling || ceiling > 1 + (param >> 4)) abort();
        if (rc < 0) break;
    }
    mbcl_close(c);
    close(sv[1]);
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    if (size < 2) return 0;
    uint8_t mode = data[0] % 8, param = data[1];
    second = data[0] & 0x80;
    data += 2, size -= 2;
    switch (mode) {
    case 0: {
        static uint16_t regs[MBCL_MAX_READ_BITS];
        static uint8_t out[MBCL_MAX_PDU];
        mbcl_req r = request(param, size ? data[0] : 0, regs, out);
        uint8_t pdu[MBCL_MAX_PDU];
        if (mbcl_pdu_build(&r, pdu) > MBCL_MAX_PDU) abort();
        if (!mbcl_pdu_parse(&r, data, size) && r.out_len > r.out_cap) abort();
        break;
    }
    case 1: {
        int n = mbcl_rtu_frame_len(second ? param : FCS[param & 7], data, size);
        if (n > 3 + MBCL_MAX_PDU + 2 || (n > 0 && n < 5)) abort(); /* a frame is 5..256 bytes */
        if (size >= 3) (void)mbcl_crc16(data, size);
        break;
    }
    case 2: {
        uint16_t tid;
        uint8_t unit;
        if (size >= 7) {
            int n = mbcl_mbap_parse(data, &tid, &unit);
            if (n > MBCL_MAX_PDU || (n >= 0 && n < 1)) abort();
        }
        break;
    }
    case 3: client(data, size, param, false, false); break;
    case 4: client(data, size, param, true, false); break;
    case 5: {
        static mbcl_device_id id;
        bool more;
        uint8_t next;
        id.n = param; /* objects already there */
        if (!mbcl_parse_device_id(data, size, &id, &more, &next) && id.n > sizeof id.obj / sizeof *id.obj) abort();
        break;
    }
    default: client(data, size, param, mode == 7, true);
    }
    return 0;
}
