/* The S7comm client of the s7 connector (gw_s7comm.h): every reply parser on raw bytes,
 * and the whole client (reassembly, pipelining, reference matching, continuations) on a
 * socket pair whose far end sends the input as the PLC's byte stream.
 * Input: one mode byte, a parameter byte, then the bytes. */
#include <sys/socket.h>
#include <unistd.h>

#include "fuzz_common.h"
#include "gw_s7comm.h"

static void client(const uint8_t *data, size_t size, uint8_t param) {
    int sv[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv)) return;
    int big = 1 << 20;
    setsockopt(sv[1], SOL_SOCKET, SO_SNDBUF, &big, sizeof big);
    setsockopt(sv[0], SOL_SOCKET, SO_RCVBUF, &big, sizeof big);
    if (size && write(sv[1], data, size) < 0) {
        close(sv[0]), close(sv[1]);
        return;
    }
    shutdown(sv[1], SHUT_WR); /* the PLC says nothing more: the client sees the end, never waits */
    s7cli *c = s7c_on_fd(sv[0], 240 + (param & 3) * 240, 1 + (param >> 2 & 7), 100);
    uint8_t a[2000], b[16], t[4];
    s7c_item items[3] = {
        {.area = S7C_AREA_DB, .wordlen = S7C_WL_BYTE, .db = 1, .start = 0, .amount = (param & 0x20) ? 2000 : 40, .data = a},
        {.area = S7C_AREA_M, .wordlen = S7C_WL_BYTE, .start = 3, .amount = 7, .data = b},
        {.area = S7C_AREA_T, .wordlen = S7C_WL_TIMER, .start = 2, .amount = 2, .data = t}};
    switch (param >> 6) {
    case 0: (void)s7c_read(c, items, 3); break;
    case 1: (void)s7c_write(c, &items[(param & 0x20) ? 0 : 1]); break;
    case 2: {
        uint16_t list[512];
        size_t n;
        int sz;
        s7c_cpu_info ci;
        int st;
        if (s7c_list_dbs(c, list, 512, &n) >= 0 && s7c_db_size(c, 7, &sz) >= 0) (void)s7c_get_cpu_info(c, &ci);
        (void)s7c_cpu_state(c, &st);
        break;
    }
    default: (void)s7c_password(c, "secret"); break;
    }
    s7c_close(c);
    close(sv[1]);
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    if (size < 2) return 0;
    uint8_t mode = data[0] % 7, param = data[1];
    data += 2, size -= 2;
    uint8_t buf[2000];
    switch (mode) {
    case 0: {
        /* up to 20 parts, the first bytes say how many bytes each asks for */
        size_t n = 1 + param % 20, off = 0;
        s7c_part parts[20];
        for (size_t i = 0; i < n; i++) {
            int want = i < size ? data[i] % 100 + 1 : 1;
            if (off + (size_t)want > sizeof buf) want = 1, off = 0;
            parts[i] = (s7c_part){.data = buf + off, .bytes = want, .bit = want == 1 && (param & 0x80)};
            off += (size_t)want;
        }
        (void)s7c_parse_read(data, size, 1, parts, n);
        break;
    }
    case 1: (void)s7c_parse_write(data, size, 1, 1 + param % 20); break;
    case 2: {
        const uint8_t *pl;
        size_t n;
        bool more;
        uint8_t seq;
        if (!s7c_parse_userdata(data, size, 1, param & 7, param >> 3 & 7, &pl, &n, &more, &seq) &&
            (pl < data || pl + n > data + size))
            abort(); /* a payload must lie inside the reply */
        break;
    }
    case 3: {
        int pdu, jobs;
        if (!s7c_parse_setup(data, size, 1, &pdu, &jobs) && (jobs < 1 || jobs > 8)) abort();
        break;
    }
    case 4: {
        s7c_cpu_info ci;
        (void)s7c_parse_cpu_state(data, size);
        size_t half = size / 2;
        s7c_parse_cpu_info(data, half, data + half, size - half, &ci);
        break;
    }
    case 5: {
        const uint8_t *s7;
        size_t n;
        bool eot;
        if (!s7c_parse_cotp_dt(data, size, &s7, &n, &eot) && (s7 < data || s7 + n != data + size)) abort();
        break;
    }
    default: client(data, size, param);
    }
    return 0;
}
