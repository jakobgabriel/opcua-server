/* The own Modbus client of the modbus connector (gw_mbclient.h): the response parser on raw
 * bytes for every function, RTU frame lengths, MBAP headers, and the whole client (TCP with
 * pipelined transactions, RTU with CRC and unit checks) on a socket pair whose far end sends
 * the input as the device's byte stream.
 * Input: one mode byte, a parameter byte, then the bytes. */
#include <sys/socket.h>
#include <unistd.h>

#include "fuzz_common.h"
#include "gw_mbclient.h"

static const uint8_t FCS[8] = {1, 2, 3, 4, 5, 6, 15, 16};

/* A request of function FCS[param & 7] whose count comes from the parameter. */
static mbcl_req request(uint8_t param, uint8_t count, uint16_t *regs) {
    uint8_t fc = FCS[param & 7];
    int max = fc <= 2 ? MBCL_MAX_READ_BITS : fc <= 4 ? MBCL_MAX_READ_REGS : fc <= 6 ? 1 : fc == 15 ? MBCL_MAX_WRITE_BITS : MBCL_MAX_WRITE_REGS;
    int n = (param & 8) ? max : 1 + count % (max < 255 ? max : 255);
    for (int i = 0; i < n; i++) regs[i] = (uint16_t)(i * 7 + count);
    return (mbcl_req){.unit = 1, .fc = fc, .addr = (uint16_t)(count << 4), .count = (uint16_t)n, .regs = regs};
}

static void client(const uint8_t *data, size_t size, uint8_t param, bool rtu) {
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
                                              .timeout_ms = 100, .byte_timeout_ms = 10, .broadcast_delay_ms = 1});
    static uint16_t regs[6][MBCL_MAX_READ_BITS];
    mbcl_req r[6];
    for (int i = 0; i < 6; i++) {
        r[i] = request((uint8_t)(param + i), (uint8_t)(i * 37 + param), regs[i]);
        if (rtu && (param & 0x40) && i == 5) r[i].unit = 0; /* a broadcast */
    }
    int rc = mbcl_run(c, r, 6);
    for (int i = 0; i < 6; i++)
        if (r[i].result == 0x2FF || (rc < 0 && r[i].result > 0x2FF)) abort(); /* every request has a result */
    mbcl_close(c);
    close(sv[1]);
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    if (size < 2) return 0;
    uint8_t mode = data[0] % 5, param = data[1];
    data += 2, size -= 2;
    switch (mode) {
    case 0: {
        static uint16_t regs[MBCL_MAX_READ_BITS];
        mbcl_req r = request(param, size ? data[0] : 0, regs);
        uint8_t pdu[MBCL_MAX_PDU];
        if (mbcl_pdu_build(&r, pdu) > MBCL_MAX_PDU) abort();
        (void)mbcl_pdu_parse(&r, data, size);
        break;
    }
    case 1: {
        int n = mbcl_rtu_frame_len(FCS[param & 7], data, size);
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
    case 3: client(data, size, param, false); break;
    default: client(data, size, param, true);
    }
    return 0;
}
