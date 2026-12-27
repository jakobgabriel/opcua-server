/* Unit tests of the s7 connector: the S7comm client, against a scripted PLC. */
#define _GNU_SOURCE
#include <cJSON.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <unistd.h>
#include <string.h>

#include "gw_err.h"
#include "gw_s7.h"
#include "gw_s7comm.h"
#include "gw_test.h"

/* ---- S7comm client (gw_s7comm.h): parsers on exact bytes, the client against a peer thread */

static size_t s7t_ack(uint8_t *b, uint16_t ref, uint8_t ec, uint8_t ecode, const uint8_t *par, size_t plen,
                      const uint8_t *data, size_t dlen) {
    b[0] = 0x32, b[1] = 3, b[2] = 0, b[3] = 0, b[4] = (uint8_t)(ref >> 8), b[5] = (uint8_t)ref;
    b[6] = (uint8_t)(plen >> 8), b[7] = (uint8_t)plen, b[8] = (uint8_t)(dlen >> 8), b[9] = (uint8_t)dlen;
    b[10] = ec, b[11] = ecode;
    if (plen) memcpy(b + 12, par, plen);
    if (dlen) memcpy(b + 12 + plen, data, dlen);
    return 12 + plen + dlen;
}

/* A tiny S7 PLC on one end of a socket pair: DB1 of 4096 bytes where byte a holds a * 7; reads and
 * writes. It gathers the requests that arrive together, sends one reply with a reference nobody
 * waits for, then answers the gathered requests in reverse order. */
typedef struct {
    int fd;
    uint8_t db1[4096];
    int requests, max_batch;
    const uint8_t *image; /* uploaded in slices of 100 bytes */
    size_t image_len, up_at;
    uint8_t down[4096]; /* what a download brought */
    size_t down_len;
    bool download, stopped;
    char inserted[8], deleted[8];
} s7t_peer;

static bool s7t_recv(int fd, uint8_t *b, size_t n, int ms) {
    for (size_t got = 0; got < n;) {
        struct pollfd p = {.fd = fd, .events = POLLIN};
        if (poll(&p, 1, ms) <= 0) return false;
        ssize_t r = recv(fd, b + got, n - got, 0);
        if (r <= 0) return false;
        got += (size_t)r;
    }
    return true;
}

static void s7t_send(int fd, const uint8_t *s7, size_t n) {
    uint8_t b[4096];
    b[0] = 3, b[1] = 0, b[2] = (uint8_t)((n + 7) >> 8), b[3] = (uint8_t)(n + 7), b[4] = 2, b[5] = 0xF0, b[6] = 0x80;
    memcpy(b + 7, s7, n);
    if (send(fd, b, n + 7, MSG_NOSIGNAL) < 0) return;
}

static size_t s7t_answer(s7t_peer *p, const uint8_t *q, uint8_t *out) {
    uint16_t ref = (uint16_t)(q[4] << 8 | q[5]);
    const uint8_t *par = q + 10;
    uint8_t d[2048], rp[2] = {par[0], par[1]};
    size_t dl = 0;
    if (par[0] == 0x04) {
        for (int i = 0; i < par[1]; i++) {
            const uint8_t *it = par + 2 + 12 * i;
            int amount = it[4] << 8 | it[5], addr = (it[9] << 16 | it[10] << 8 | it[11]) / 8;
            if (addr + amount > 4096) {
                memcpy(d + dl, (uint8_t[]){0x05, 0, 0, 0}, 4), dl += 4;
                continue;
            }
            d[dl] = 0xFF, d[dl + 1] = 0x04, d[dl + 2] = (uint8_t)((amount * 8) >> 8), d[dl + 3] = (uint8_t)(amount * 8);
            memcpy(d + dl + 4, p->db1 + addr, (size_t)amount);
            dl += 4 + (size_t)amount;
            if (amount % 2 && i + 1 < par[1]) d[dl++] = 0;
        }
    } else if (par[0] == 0x05) { /* write var: byte, bit or octet items */
        const uint8_t *data = par + 2 + 12 * par[1];
        for (int i = 0; i < par[1]; i++) {
            const uint8_t *it = par + 2 + 12 * i;
            int addr = (it[9] << 16 | it[10] << 8 | it[11]) / 8;
            int len = data[2] << 8 | data[3], bytes = data[1] == 0x04 ? len / 8 : len;
            bool ok = addr + bytes <= 4096;
            if (ok) memcpy(p->db1 + addr, data + 4, (size_t)bytes);
            d[dl++] = ok ? 0xFF : 0x05;
            data += 4 + bytes + (bytes % 2 && i + 1 < par[1]);
        }
    } else if (par[0] == 0x1D || par[0] == 0x1F) { /* start and end upload: id 7 */
        uint8_t up[] = {par[0], 0, 0, 0, 0, 0, 0, 7};
        p->up_at = 0;
        return s7t_ack(out, ref, 0, 0, up, sizeof up, NULL, 0);
    } else if (par[0] == 0x1E) {
        size_t k = p->image_len - p->up_at < 100 ? p->image_len - p->up_at : 100;
        d[0] = (uint8_t)((k + 4) >> 8), d[1] = (uint8_t)(k + 4), d[2] = 0, d[3] = 0xFB;
        memcpy(d + 4, p->image + p->up_at, k);
        p->up_at += k;
        rp[1] = p->up_at < p->image_len;
        return s7t_ack(out, ref, 0, 0, rp, 2, d, 4 + k);
    } else if (par[0] == 0x1A) { /* request download: then the PLC asks for the image */
        p->download = true;
        return s7t_ack(out, ref, 0, 0, rp, 1, NULL, 0);
    } else if (par[0] == 0x28 || par[0] == 0x29) { /* PLC services; insert and delete name a block */
        size_t plen = (size_t)(q[6] << 8 | q[7]);
        if (plen == 26) memcpy(par[19] == 0x50 ? p->inserted : p->deleted, par + 13, 6);
        bool stop = par[0] == 0x29, run = stop || plen == 20 || plen == 22; /* stop, hot or cold start */
        bool already = run && stop == p->stopped;
        if (run && !already) p->stopped = stop;
        rp[1] = already ? (stop ? 0x07 : 0x03) : 0;
        return s7t_ack(out, ref, already ? 0x84 : 0, already ? 0x04 : 0, rp, 2, NULL, 0);
    }
    return s7t_ack(out, ref, 0, 0, rp, 2, d, dl);
}

/* The PLC side of a download: ask for the image (job 0x1B) until it is complete, then 0x1C. */
static void s7t_download(s7t_peer *p) {
    p->download = false;
    p->down_len = 0;
    for (int step = 0; step < 100; step++) {
        uint8_t job[] = {0x32, 1, 0, 0, 0x55, (uint8_t)step, 0, 2, 0, 0, 0x1B, 0};
        s7t_send(p->fd, job, sizeof job);
        uint8_t h[4], b[2048];
        if (!s7t_recv(p->fd, h, 4, 2000)) return;
        size_t len = (size_t)(h[2] << 8 | h[3]) - 4;
        if (len > sizeof b || !s7t_recv(p->fd, b, len, 1000)) return;
        const uint8_t *a = b + 3; /* after COTP */
        size_t k = (size_t)(a[12 + 2] << 8 | a[12 + 3]);
        if (a[1] != 3 || a[5] != step || p->down_len + k > sizeof p->down) return;
        memcpy(p->down + p->down_len, a + 12 + 6, k);
        p->down_len += k;
        if (!a[13]) break;
    }
    uint8_t end[] = {0x32, 1, 0, 0, 0x56, 0, 0, 1, 0, 0, 0x1C};
    s7t_send(p->fd, end, sizeof end);
    uint8_t h[4], b[64];
    if (s7t_recv(p->fd, h, 4, 2000)) s7t_recv(p->fd, b, (size_t)(h[2] << 8 | h[3]) - 4, 1000);
}

static void *s7t_run(void *arg) {
    s7t_peer *p = arg;
    for (;;) {
        uint8_t reqs[8][1100];
        int n = 0;
        while (n < 8) {
            uint8_t h[4];
            if (!s7t_recv(p->fd, h, 4, n ? 20 : 3000)) break;
            size_t len = (size_t)(h[2] << 8 | h[3]) - 4;
            if (len > sizeof reqs[0] || !s7t_recv(p->fd, reqs[n], len, 1000)) return NULL;
            n++;
        }
        if (!n) return NULL;
        p->requests += n;
        if (n > p->max_batch) p->max_batch = n;
        uint8_t out[2048];
        s7t_send(p->fd, out, s7t_ack(out, 0xEEEE, 0, 0, (uint8_t[]){0x04, 0}, 2, NULL, 0)); /* nobody waits for it */
        for (int i = n - 1; i >= 0; i--) s7t_send(p->fd, out, s7t_answer(p, reqs[i] + 3, out));
        if (p->download) s7t_download(p);
    }
}

static void test_s7comm(void) {
    CHECK(s7c_tsap(S7C_CONN_PG, 0, 1) == 0x0101 && s7c_tsap(S7C_CONN_OP, 0, 2) == 0x0202 &&
          s7c_tsap(S7C_CONN_BASIC, 1, 3) == 0x0323);

    /* COTP data units */
    const uint8_t *s7;
    size_t n;
    bool eot;
    CHECK(s7c_parse_cotp_dt((uint8_t[]){2, 0xF0, 0x80, 0x32}, 4, &s7, &n, &eot) == 0 && eot && n == 1 && s7[0] == 0x32);
    CHECK(s7c_parse_cotp_dt((uint8_t[]){2, 0xF0, 0x00, 0x32}, 4, &s7, &n, &eot) == 0 && !eot);
    CHECK(s7c_parse_cotp_dt((uint8_t[]){9, 0xF0, 0x80, 0x32}, 4, &s7, &n, &eot) == S7C_E_PROTO); /* LI past the end */
    CHECK(s7c_parse_cotp_dt((uint8_t[]){2, 0x80, 0x80, 0x32}, 4, &s7, &n, &eot) == S7C_E_PROTO); /* a disconnect */

    /* setup communication */
    uint8_t b[1024];
    int pdu, jobs;
    size_t len = s7t_ack(b, 1, 0, 0, (uint8_t[]){0xF0, 0, 0, 3, 0, 3, 0x01, 0xE0}, 8, NULL, 0);
    CHECK(s7c_parse_setup(b, len, 1, &pdu, &jobs) == 0 && pdu == 480 && jobs == 3);
    len = s7t_ack(b, 1, 0, 0, (uint8_t[]){0xF0, 0, 0, 0, 0xFF, 0xFF, 0x00, 0xF0}, 8, NULL, 0);
    CHECK(s7c_parse_setup(b, len, 1, &pdu, &jobs) == 0 && pdu == 240 && jobs == 1);
    CHECK(s7c_parse_setup(b, len, 2, &pdu, &jobs) == S7C_E_PROTO); /* another reference */
    len = s7t_ack(b, 1, 0x81, 0x04, NULL, 0, NULL, 0);
    CHECK(s7c_parse_setup(b, len, 1, &pdu, &jobs) == S7C_E_PROTO);

    /* read var: 3 bytes (with a fill byte after them), 2 bytes of a timer, a refused item, a bit */
    uint8_t d1[3], d2[2], d3[4], d4[1];
    s7c_part parts[4] = {{.data = d1, .bytes = 3}, {.data = d2, .bytes = 2}, {.data = d3, .bytes = 4},
                         {.data = d4, .bytes = 1, .bit = true}};
    uint8_t data[] = {0xFF, 0x04, 0, 24, 1, 2, 3, 0, 0xFF, 0x09, 0, 2, 9, 8, 0x05, 0, 0, 0, 0xFF, 0x03, 0, 1, 1};
    len = s7t_ack(b, 7, 0, 0, (uint8_t[]){0x04, 4}, 2, data, sizeof data);
    CHECK(s7c_parse_read(b, len, 7, parts, 4) == 0 && d1[0] == 1 && d1[2] == 3 && d2[0] == 9 && d2[1] == 8 &&
          !parts[0].result && !parts[1].result && parts[2].result == S7C_R_RANGE && !parts[3].result && d4[0] == 1);
    CHECK(s7c_parse_read(b, len, 7, parts, 3) == S7C_E_PROTO); /* the item count differs */
    CHECK(s7c_parse_read(b, len - 1, 7, parts, 4) == S7C_E_PROTO); /* the bytes the header claims are missing */
    uint8_t longer[] = {0xFF, 0x04, 0, 32, 1, 2, 3, 4}; /* 4 bytes for 3 asked */
    len = s7t_ack(b, 7, 0, 0, (uint8_t[]){0x04, 1}, 2, longer, sizeof longer);
    CHECK(s7c_parse_read(b, len, 7, parts, 1) == S7C_E_PROTO);
    uint8_t past[] = {0xFF, 0x09, 0xFF, 0xFF, 1, 2, 3}; /* 65535 bytes claimed */
    len = s7t_ack(b, 7, 0, 0, (uint8_t[]){0x04, 1}, 2, past, sizeof past);
    parts[0].bytes = 65535;
    CHECK(s7c_parse_read(b, len, 7, parts, 1) == S7C_E_PROTO);
    parts[0].bytes = 3;
    uint8_t odd[] = {0xFF, 0x04, 0, 13, 1, 2}; /* a length in bits that is no whole byte */
    len = s7t_ack(b, 7, 0, 0, (uint8_t[]){0x04, 1}, 2, odd, sizeof odd);
    CHECK(s7c_parse_read(b, len, 7, parts, 1) == S7C_E_PROTO);
    len = s7t_ack(b, 7, 0xD2, 0x41, NULL, 0, NULL, 0); /* a header error: every part refused */
    CHECK(s7c_parse_read(b, len, 7, parts, 2) == 0 && parts[0].result == (S7C_HDR | 0xD241) &&
          parts[1].result == parts[0].result);

    /* write var */
    len = s7t_ack(b, 3, 0, 0, (uint8_t[]){0x05, 1}, 2, (uint8_t[]){0xFF}, 1);
    CHECK(s7c_parse_write(b, len, 3, 1) == 0);
    len = s7t_ack(b, 3, 0, 0, (uint8_t[]){0x05, 1}, 2, (uint8_t[]){0x03}, 1);
    CHECK(s7c_parse_write(b, len, 3, 1) == S7C_R_ACCESS);
    len = s7t_ack(b, 3, 0, 0, (uint8_t[]){0x05, 1}, 2, NULL, 0);
    CHECK(s7c_parse_write(b, len, 3, 1) == S7C_E_PROTO);

    /* user data: a system status list in two parts */
    uint8_t ud[] = {0x32, 7, 0, 0, 0, 9, 0, 12, 0, 8, 0, 1, 0x12, 8, 0x12, 0x84, 1, 5, 0, 1, 0, 0,
                    0xFF, 0x09, 0, 4, 0x04, 0x24, 0, 0};
    const uint8_t *pl;
    size_t pn;
    bool more;
    uint8_t seq;
    CHECK(s7c_parse_userdata(ud, sizeof ud, 9, 4, 1, &pl, &pn, &more, &seq) == 0 && pn == 4 && more && seq == 5 &&
          pl[0] == 0x04);
    CHECK(s7c_parse_userdata(ud, sizeof ud, 9, 3, 1, &pl, &pn, &more, &seq) == S7C_E_PROTO); /* another group */
    ud[25] = 40; /* a payload longer than the data */
    CHECK(s7c_parse_userdata(ud, sizeof ud, 9, 4, 1, &pl, &pn, &more, &seq) == S7C_E_PROTO);
    ud[25] = 4, ud[20] = 0xD6, ud[21] = 0x02; /* an error code */
    CHECK(s7c_parse_userdata(ud, sizeof ud, 9, 4, 1, &pl, &pn, &more, &seq) == (S7C_HDR | 0xD602));

    /* CPU state (SZL 0x0424) and identity (0x001C, 0x0011) */
    uint8_t st[] = {0x04, 0x24, 0, 0, 0, 20, 0, 1, 0x51, 0x44, 0xFF, 0x08};
    CHECK(s7c_parse_cpu_state(st, sizeof st) == S7C_CPU_RUN);
    st[11] = 0x03;
    CHECK(s7c_parse_cpu_state(st, sizeof st) == S7C_CPU_STOP);
    CHECK(s7c_parse_cpu_state(st, 9) == S7C_CPU_UNKNOWN);
    uint8_t s1c[8 + 2 * 34] = {0, 0x1C, 0, 0, 0, 34, 0, 2};
    s1c[9] = 2, memcpy(s1c + 10, "CPU 1516-3 PN/DP", 16);
    s1c[8 + 34 + 1] = 7, memcpy(s1c + 8 + 34 + 2, "CPU 1516\xff", 9);
    uint8_t s11[8 + 2 * 28] = {0, 0x11, 0, 0, 0, 28, 0, 2};
    memcpy(s11 + 10, "6ES7 516-3AN01-0AB0 ", 20);
    s11[sizeof s11 - 3] = 2, s11[sizeof s11 - 2] = 9, s11[sizeof s11 - 1] = 4;
    s7c_cpu_info ci;
    s7c_parse_cpu_info(s1c, sizeof s1c, s11, sizeof s11, &ci);
    CHECK(!strcmp(ci.module_name, "CPU 1516-3 PN/DP") && !strcmp(ci.module_type, "CPU 1516 ") &&
          !strncmp(ci.order_code, "6ES7 516-3AN01-0AB0", 19) && ci.fw[0] == 2 && ci.fw[1] == 9 && ci.fw[2] == 4);
    s7c_parse_cpu_info(s1c, 20, NULL, 0, &ci); /* records cut short: nothing past the end */
    CHECK(!ci.module_type[0] && ci.fw[0] == -1);

    /* the parsers of the services snap7 had: block lists, block info, clock, PLC services, images */
    uint8_t cnt[28] = {0x30, 0x38, 0, 3, 0x30, 0x41, 0, 12, 0x30, 0x43, 0, 5, 0x30, 0x45, 0, 2,
                       0x30, 0x42, 0, 1, 0x30, 0x44, 0, 9, 0x30, 0x46, 0, 4};
    s7c_block_counts bc;
    CHECK(s7c_parse_block_counts(cnt, sizeof cnt, &bc) == 0 && bc.ob == 3 && bc.db == 12 && bc.fc == 5 && bc.fb == 2 &&
          bc.sdb == 1 && bc.sfc == 9 && bc.sfb == 4);
    CHECK(s7c_parse_block_counts(cnt, 27, &bc) == S7C_E_PROTO);
    uint8_t binfo[78] = {0x30, 0x41};
    binfo[10] = 5, binfo[11] = 0x0A, binfo[12] = 0, binfo[13] = 7, binfo[17] = 200; /* DB7, 200 bytes load memory */
    binfo[26] = 0x0F, binfo[27] = 0x00;                                                /* day 3840: 1994-07-07 */
    binfo[41] = 100, memcpy(binfo + 42, "ME\0\0\0\0\0\0FAMILY  BLOCKNAM", 24), binfo[68] = 0xAB, binfo[69] = 0xCD;
    s7c_block_info bi;
    CHECK(s7c_parse_block_info(binfo, sizeof binfo, &bi) == 0 && bi.type == S7C_BLK_DB && bi.number == 7 &&
          bi.load_size == 200 && bi.mc7_size == 100 && bi.lang == 5 && !strcmp(bi.author, "ME") &&
          !strcmp(bi.family, "FAMILY") && !strcmp(bi.name, "BLOCKNAM") && bi.checksum == 0xABCD &&
          bi.code_time == (441763200LL + 3840 * 86400LL) * 1000);
    CHECK(s7c_parse_block_info(binfo, 42, &bi) == 0 && bi.mc7_size == 100 && !bi.author[0]); /* sizes only */
    CHECK(s7c_parse_block_info(binfo, 41, &bi) == S7C_E_PROTO);
    uint8_t clk[10] = {0, 0x19, 0x24, 0x12, 0x13, 0x09, 0x30, 0x15, 0x12, 0x35};
    s7c_time tm;
    CHECK(s7c_parse_clock(clk, sizeof clk, &tm) == 0 && tm.year == 2024 && tm.month == 12 && tm.day == 13 &&
          tm.hour == 9 && tm.minute == 30 && tm.second == 15 && tm.ms == 123 && tm.weekday == 5);
    clk[2] = 0x95;
    CHECK(s7c_parse_clock(clk, sizeof clk, &tm) == 0 && tm.year == 1995);
    clk[3] = 0x1A; /* no BCD */
    CHECK(s7c_parse_clock(clk, sizeof clk, &tm) == S7C_E_PROTO);
    CHECK(s7c_parse_clock(clk, 9, &tm) == S7C_E_PROTO);
    len = s7t_ack(b, 4, 0, 0, (uint8_t[]){0x29, 0}, 2, NULL, 0);
    CHECK(s7c_parse_control(b, len, 4, 0x29) == 0);
    CHECK(s7c_parse_control(b, len, 4, 0x28) == S7C_E_PROTO); /* another service answered */
    len = s7t_ack(b, 4, 0x84, 0x04, (uint8_t[]){0x29, 0x07}, 2, NULL, 0);
    CHECK(s7c_parse_control(b, len, 4, 0x29) == S7C_ALREADY);
    len = s7t_ack(b, 4, 0xD2, 0x41, (uint8_t[]){0x28, 0x02}, 2, NULL, 0);
    CHECK(s7c_parse_control(b, len, 4, 0x28) == (S7C_HDR | 0xD241));
    int wres[3];
    len = s7t_ack(b, 5, 0, 0, (uint8_t[]){0x05, 3}, 2, (uint8_t[]){0xFF, 0x05, 0xFF}, 3);
    CHECK(s7c_parse_write_items(b, len, 5, wres, 3) == 0 && !wres[0] && wres[1] == S7C_R_RANGE && !wres[2]);
    CHECK(s7c_parse_write_items(b, len - 1, 5, wres, 3) == S7C_E_PROTO);
    /* a block image: header, 250 bytes of MC7 code, footer */
    uint8_t img[36 + 250 + 56] = {0x70, 0x70, 1, 0, 5, 0x0A, 0, 5, 0, 0, 1, 0x56};
    img[35] = 250;
    for (int i = 0; i < 250; i++) img[36 + i] = (uint8_t)(i ^ 0x5A);
    memcpy(img + 36 + 250 + 20, "AUTHOR  FAMILY  NAME    ", 24);
    img[sizeof img - 10] = 0x12, img[sizeof img - 9] = 0x34;
    CHECK(s7c_parse_block(img, sizeof img, &bi) == 0 && bi.type == S7C_BLK_DB && bi.number == 5 && bi.mc7_size == 250 &&
          !strcmp(bi.author, "AUTHOR") && !strcmp(bi.name, "NAME") && bi.checksum == 0x1234);
    CHECK(s7c_parse_block(img, sizeof img - 1, &bi) == S7C_E_BLOCK); /* not the size the header says */
    CHECK(s7c_parse_block(img, 60, &bi) == S7C_E_BLOCK);             /* no room for the footer */

    /* the client: a read larger than one reply, split and pipelined; a write, pipelined too */
    int sv[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    s7t_peer *peer = calloc(1, sizeof *peer);
    peer->fd = sv[1];
    for (int i = 0; i < 4096; i++) peer->db1[i] = (uint8_t)(i * 7);
    pthread_t th;
    pthread_create(&th, NULL, s7t_run, peer);
    s7cli *c = s7c_on_fd(sv[0], 240, 4, 2000);
    uint8_t big[3000], small[5];
    s7c_item items[3] = {
        {.area = S7C_AREA_DB, .wordlen = S7C_WL_BYTE, .db = 1, .start = 100, .amount = 3000, .data = big},
        {.area = S7C_AREA_DB, .wordlen = S7C_WL_BYTE, .db = 1, .start = 7, .amount = 5, .data = small},
        {.area = S7C_AREA_DB, .wordlen = S7C_WL_BYTE, .db = 1, .start = 4094, .amount = 5, .data = small}};
    int rc = s7c_read(c, items, 3);
    bool same = true;
    for (int i = 0; i < 3000; i++) same = same && big[i] == (uint8_t)((100 + i) * 7);
    CHECK(rc == 0 && same && !items[0].result && !items[1].result && items[2].result == S7C_R_RANGE);
    CHECK(peer->requests >= 14 && peer->max_batch > 1); /* 3000 bytes at PDU 240: 14 parts, several in flight */
    uint8_t w[600];
    for (int i = 0; i < 600; i++) w[i] = (uint8_t)(255 - i);
    s7c_item wi = {.area = S7C_AREA_DB, .wordlen = S7C_WL_BYTE, .db = 1, .start = 1000, .amount = 600, .data = w};
    peer->max_batch = 0;
    CHECK(s7c_write(c, &wi) == 0 && !memcmp(peer->db1 + 1000, w, 600)); /* in parts of PDU size */
    CHECK(peer->max_batch > 1); /* the parts pipelined, answered in reverse order */
    wi.start = 4000;
    CHECK(s7c_write(c, &wi) == S7C_R_RANGE);
    /* several items in one request: two small ones, one out of range, one larger than a request */
    uint8_t m1[3] = {1, 2, 3}, m2[2] = {9, 8}, m3[2] = {7, 7}, m4[500];
    memset(m4, 0x44, sizeof m4);
    s7c_item mi[4] = {{.area = S7C_AREA_DB, .wordlen = S7C_WL_BYTE, .db = 1, .start = 10, .amount = 3, .data = m1},
                      {.area = S7C_AREA_DB, .wordlen = S7C_WL_BYTE, .db = 1, .start = 20, .amount = 2, .data = m2},
                      {.area = S7C_AREA_DB, .wordlen = S7C_WL_BYTE, .db = 1, .start = 4095, .amount = 2, .data = m3},
                      {.area = S7C_AREA_DB, .wordlen = S7C_WL_BYTE, .db = 1, .start = 2000, .amount = 500, .data = m4}};
    CHECK(s7c_write_multi(c, mi, 4) == 0 && !mi[0].result && !mi[1].result && mi[2].result == S7C_R_RANGE &&
          !mi[3].result && !memcmp(peer->db1 + 10, m1, 3) && !memcmp(peer->db1 + 20, m2, 2) &&
          !memcmp(peer->db1 + 2000, m4, 500));
    /* any PDU, its reference replaced */
    uint8_t raw[] = {0x32, 1, 0, 0, 0xAA, 0xAA, 0, 14, 0, 0, 0x04, 1, 0x12, 0x0A, 0x10, 2, 0, 3, 0, 1, 0x84, 0, 0, 80};
    uint8_t rr[256];
    size_t rn;
    CHECK(s7c_exchange(c, raw, sizeof raw, rr, sizeof rr, &rn) == 0 && rn == 12 + 2 + 4 + 3 && rr[18] == 1 &&
          rr[19] == 2 && rr[20] == 3);
    CHECK(s7c_exchange(c, raw, sizeof raw, rr, 10, &rn) == S7C_E_ROOM);
    /* upload in slices: the MC7 code, or the whole image */
    peer->image = img, peer->image_len = sizeof img;
    uint8_t up[400];
    size_t un;
    CHECK(s7c_upload(c, S7C_BLK_DB, 5, false, up, sizeof up, &un) == 0 && un == 250 && !memcmp(up, img + 36, 250));
    CHECK(s7c_upload(c, S7C_BLK_DB, 5, true, up, sizeof up, &un) == 0 && un == sizeof img && !memcmp(up, img, un));
    CHECK(s7c_upload(c, S7C_BLK_DB, 5, true, up, 100, &un) == S7C_E_ROOM && un == 0);
    CHECK(s7c_upload(c, 0x99, 5, true, up, sizeof up, &un) == S7C_R_RANGE);
    /* download: the PLC asks for the image in parts, then the block is inserted under the new number */
    CHECK(s7c_download(c, 7, img, sizeof img) == 0 && peer->down_len == sizeof img && peer->down[7] == 7 &&
          !memcmp(peer->down + 8, img + 8, 250) && !peer->down[sizeof img - 10] && !strcmp(peer->inserted, "A00007"));
    CHECK(s7c_download(c, 7, img, sizeof img - 1) == S7C_E_BLOCK);
    CHECK(s7c_delete_block(c, S7C_BLK_FC, 9) == 0 && !strcmp(peer->deleted, "C00009"));
    /* PLC services */
    CHECK(s7c_plc_hot_start(c) == S7C_ALREADY && s7c_plc_stop(c) == 0 && peer->stopped && s7c_plc_stop(c) == S7C_ALREADY);
    CHECK(s7c_plc_cold_start(c) == 0 && !peer->stopped && s7c_copy_ram_to_rom(c, 5000) == 0 && s7c_compress(c, 5000) == 0);
    s7c_close(c);
    pthread_join(th, NULL);
    close(sv[1]);
    free(peer);
}

int main(void) {
    RUN(test_s7comm);
    TEST_MAIN_END();
}
