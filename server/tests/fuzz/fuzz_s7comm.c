/* The S7comm client of the s7 connector (gw_s7comm.h): every reply parser on raw bytes,
 * and the whole client (reassembly, pipelining, reference matching, continuations) on a
 * socket pair whose far end sends the input as the PLC's byte stream.
 * Modes 7 and 8 cover the services snap7 had (blocks, upload and download, clock, PLC services,
 * several items in one write, raw PDUs).
 * Input: one mode byte, a parameter byte, then the bytes. */
#include <stdlib.h>
#include <string.h>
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

/* The services snap7 had, against the input as the PLC. */
static void services(const uint8_t *data, size_t size, uint8_t param) {
    int sv[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv)) return;
    int big = 1 << 20;
    setsockopt(sv[1], SOL_SOCKET, SO_SNDBUF, &big, sizeof big);
    setsockopt(sv[0], SOL_SOCKET, SO_RCVBUF, &big, sizeof big);
    if (size && write(sv[1], data, size) < 0) {
        close(sv[0]), close(sv[1]);
        return;
    }
    shutdown(sv[1], SHUT_WR);
    s7cli *c = s7c_on_fd(sv[0], 240 + (param & 3) * 240, 1 + (param >> 2 & 3), 100);
    static uint8_t out[1 << 16];
    size_t n;
    switch (param >> 4) {
    case 0: {
        uint8_t a[3] = {1, 2, 3}, b[700];
        s7c_item it[3] = {{.area = S7C_AREA_DB, .wordlen = S7C_WL_BYTE, .db = 1, .amount = 3, .data = a},
                          {.area = S7C_AREA_M, .wordlen = S7C_WL_BIT, .start = 9, .amount = 1, .data = a},
                          {.area = S7C_AREA_DB, .wordlen = S7C_WL_BYTE, .db = 2, .amount = 700, .data = b}};
        memset(b, 0, sizeof b);
        (void)s7c_write_multi(c, it, 3);
        break;
    }
    case 1: (void)s7c_upload(c, S7C_BLK_FC, 3, false, out, sizeof out, &n); break;
    case 2: (void)s7c_upload(c, S7C_BLK_DB, 3, true, out, 300, &n); break;
    case 3: {
        uint8_t img[36 + 100 + 56] = {0x70, 0x70, 1, 0, 5, 0x0A, 0, 5, 0, 0, 0, sizeof img};
        img[35] = 100;
        (void)s7c_download(c, -1, img, sizeof img);
        break;
    }
    case 4: {
        s7c_time t;
        if (s7c_get_clock(c, &t) >= 0) (void)s7c_set_clock(c, &(s7c_time){2026, 12, 13, 10, 0, 0, 5, 1});
        break;
    }
    case 5: (void)(s7c_plc_stop(c) >= 0 && s7c_plc_hot_start(c) >= 0 && s7c_plc_cold_start(c) >= 0); break;
    case 6: (void)(s7c_copy_ram_to_rom(c, 100) >= 0 && s7c_compress(c, 100) >= 0 && s7c_delete_block(c, 0x41, 1) >= 0); break;
    case 7: {
        uint16_t ids[64];
        s7c_protection pr;
        s7c_cp_info cp;
        if (s7c_szl_list(c, ids, 64, &n) >= 0 && s7c_get_protection(c, &pr) >= 0) (void)s7c_get_cp_info(c, &cp);
        break;
    }
    case 8: {
        s7c_block_counts bc;
        uint16_t list[100];
        s7c_block_info bi;
        if (s7c_list_blocks(c, &bc) >= 0 && s7c_list_blocks_of_type(c, S7C_BLK_FB, list, 100, &n) >= 0)
            (void)s7c_get_block_info(c, S7C_BLK_FB, 1, &bi);
        break;
    }
    case 9: (void)(s7c_db_get(c, 1, out, 4000, &n) >= 0 && s7c_db_fill(c, 2, 0xAA) >= 0); break;
    case 10: (void)s7c_clear_password(c); break;
    default: {
        uint8_t raw[] = {0x32, 1, 0, 0, 0, 0, 0, 2, 0, 0, 0x28, 0};
        (void)s7c_exchange(c, raw, sizeof raw, out, 512, &n);
    }
    }
    s7c_close(c);
    close(sv[1]);
}

/* The parsers of those services on raw bytes. */
static void service_parsers(const uint8_t *data, size_t size, uint8_t param) {
    s7c_block_info bi;
    s7c_block_counts bc;
    s7c_time t;
    int res[20];
    switch (param % 6) {
    case 0:
        if (!s7c_parse_block(data, size, &bi) && (size_t)bi.mc7_size + 92 > size) abort(); /* code and frame fit */
        break;
    case 1: (void)s7c_parse_block_info(data, size, &bi); break;
    case 2: (void)s7c_parse_block_counts(data, size, &bc); break;
    case 3:
        if (!s7c_parse_clock(data, size, &t) && (t.month < 1 || t.month > 12 || t.ms > 999)) abort();
        break;
    case 4: (void)s7c_parse_control(data, size, 1, param & 0x80 ? 0x29 : 0x28); break;
    default: (void)s7c_parse_write_items(data, size, 1, res, 1 + (param >> 3) % 20);
    }
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    if (size < 2) return 0;
    uint8_t mode = data[0] % 9, param = data[1];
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
    case 6: client(data, size, param); break;
    case 7: service_parsers(data, size, param); break;
    default: services(data, size, param);
    }
    return 0;
}
