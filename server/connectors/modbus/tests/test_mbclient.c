/* Unit tests of the modbus connector: the Modbus TCP and RTU client, against scripted peers. */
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
#include "gw_mbclient.h"
#include "gw_modbus.h"
#include "gw_test.h"

/* ---- the own Modbus client (gw_mbclient.h) */

static void mbt_put16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)v;
}

/* A Modbus TCP server on a socket pair: holding register i holds 1000 + i. It reads what
 * requests come within 30 ms and answers them in reverse order. A request for address 500 is
 * not answered in time: its reply goes out just before the answer to a request for address 40
 * (a late reply). Address 999 draws exception 2. */
typedef struct {
    int fd;
    int served;
} mbt_tcp_peer;

static void *mbt_tcp_run(void *arg) {
    mbt_tcp_peer *p = arg;
    uint8_t late[16];
    size_t nlate = 0;
    for (;;) {
        uint8_t q[MBCL_MAX_IN_FLIGHT][12];
        size_t nq = 0;
        while (nq < MBCL_MAX_IN_FLIGHT) {
            struct pollfd pf = {p->fd, POLLIN, 0};
            if (poll(&pf, 1, nq ? 30 : 2000) <= 0) break;
            if (recv(p->fd, q[nq], 12, MSG_WAITALL) != 12) return NULL;
            nq++;
        }
        if (!nq) return NULL;
        if (nlate && q[0][9] == 40) { /* the next run: long after the client gave up on it */
            send(p->fd, late, nlate, 0);
            nlate = 0;
        }
        for (size_t k = nq; k-- > 0;) {
            const uint8_t *r = q[k];
            uint16_t addr = (uint16_t)(r[8] << 8 | r[9]), cnt = (uint16_t)(r[10] << 8 | r[11]);
            uint8_t a[7 + 2 + 250];
            memcpy(a, r, 4);
            a[6] = r[6];
            size_t n;
            if (addr == 999) {
                a[7] = 0x83;
                a[8] = 2;
                n = 2;
            } else {
                a[7] = 3;
                a[8] = (uint8_t)(2 * cnt);
                for (int i = 0; i < cnt; i++) mbt_put16(a + 9 + 2 * i, (uint16_t)(1000 + addr + i));
                n = 2 + 2 * (size_t)cnt;
            }
            mbt_put16(a + 4, (uint16_t)(n + 1));
            if (addr == 500) {
                memcpy(late, a, 7 + n);
                nlate = 7 + n;
                continue;
            }
            send(p->fd, a, 7 + n, 0);
            p->served++;
        }
    }
}

/* An RTU device on a socket pair, unit 1: register i holds 2000 + i. Address 1 answers with a
 * bad CRC, 2 from unit 9, 3 with exception 2, 4 not at all. Unit 0 (broadcast) is not answered. */
static void *mbt_rtu_run(void *arg) {
    int fd = *(int *)arg;
    uint8_t q[8];
    while (recv(fd, q, 8, MSG_WAITALL) == 8) {
        if (mbcl_crc16(q, 6) != (uint16_t)(q[6] | q[7] << 8) || q[0] == 0) continue;
        uint16_t addr = (uint16_t)(q[2] << 8 | q[3]);
        uint8_t a[8] = {1, 3, 2, 0, 0};
        size_t n = 5;
        mbt_put16(a + 3, (uint16_t)(2000 + addr));
        if (addr == 3) {
            a[1] = 0x83;
            a[2] = 2;
            n = 3;
        }
        if (addr == 2) a[0] = 9;
        uint16_t crc = mbcl_crc16(a, n);
        if (addr == 1) crc ^= 1;
        a[n] = (uint8_t)crc;
        a[n + 1] = (uint8_t)(crc >> 8);
        if (addr != 4) send(fd, a, n + 2, 0);
    }
    return NULL;
}

static void test_mbclient(void) {
    /* CRC: the specification's example frame 01 03 00 00 00 0A C5 CD */
    CHECK(mbcl_crc16((uint8_t[]){1, 3, 0, 0, 0, 10}, 6) == 0xCDC5);

    /* requests */
    uint8_t pdu[MBCL_MAX_PDU];
    uint16_t regs[200] = {0x1234, 0xABCD};
    mbcl_req r = {.unit = 1, .fc = MBCL_FC_READ_HR, .addr = 0x10, .count = 2, .regs = regs};
    CHECK(mbcl_pdu_build(&r, pdu) == 5 && !memcmp(pdu, (uint8_t[]){3, 0, 0x10, 0, 2}, 5));
    r.fc = MBCL_FC_WRITE_REGS;
    CHECK(mbcl_pdu_build(&r, pdu) == 10 && !memcmp(pdu, (uint8_t[]){16, 0, 0x10, 0, 2, 4, 0x12, 0x34, 0xAB, 0xCD}, 10));
    uint16_t coils[10] = {1, 0, 1, 1, 0, 0, 0, 0, 1, 1};
    mbcl_req w = {.unit = 1, .fc = MBCL_FC_WRITE_COILS, .addr = 19, .count = 10, .regs = coils};
    CHECK(mbcl_pdu_build(&w, pdu) == 8 && !memcmp(pdu, (uint8_t[]){15, 0, 19, 0, 10, 2, 0x0D, 0x03}, 8));
    w = (mbcl_req){.unit = 1, .fc = MBCL_FC_WRITE_COIL, .addr = 172, .count = 1, .regs = coils};
    CHECK(mbcl_pdu_build(&w, pdu) == 5 && !memcmp(pdu, (uint8_t[]){5, 0, 172, 0xFF, 0}, 5));
    r = (mbcl_req){.fc = MBCL_FC_READ_HR, .count = 126, .regs = regs};
    CHECK(mbcl_pdu_build(&r, pdu) == 0); /* more than 125 registers */
    r = (mbcl_req){.fc = MBCL_FC_READ_HR, .addr = 65535, .count = 2, .regs = regs};
    CHECK(mbcl_pdu_build(&r, pdu) == 0); /* past the last address */
    r = (mbcl_req){.fc = 7, .count = 1, .regs = regs};
    CHECK(mbcl_pdu_build(&r, pdu) == 1 && pdu[0] == 7); /* any other function: raw, its data only */
    r = (mbcl_req){.fc = MBCL_FC_WRITE_REGS, .count = 124, .regs = regs};
    CHECK(mbcl_pdu_build(&r, pdu) == 0);

    /* responses */
    r = (mbcl_req){.fc = MBCL_FC_READ_HR, .addr = 0, .count = 2, .regs = regs};
    CHECK(mbcl_pdu_parse(&r, (uint8_t[]){3, 4, 0, 1, 0xFF, 0xFE}, 6) == 0 && regs[0] == 1 && regs[1] == 0xFFFE);
    CHECK(mbcl_pdu_parse(&r, (uint8_t[]){3, 6, 0, 1, 0xFF, 0xFE}, 6) == MBCL_E_BADDATA); /* byte count lies */
    CHECK(mbcl_pdu_parse(&r, (uint8_t[]){3, 4, 0, 1, 0xFF}, 5) == MBCL_E_BADDATA);       /* short */
    CHECK(mbcl_pdu_parse(&r, (uint8_t[]){3, 2, 0, 1}, 4) == MBCL_E_BADDATA);             /* fewer registers */
    CHECK(mbcl_pdu_parse(&r, (uint8_t[]){4, 4, 0, 1, 0, 2}, 6) == MBCL_E_BADDATA);       /* another function */
    CHECK(mbcl_pdu_parse(&r, (uint8_t[]){0x83, 2}, 2) == MBCL_E_EXCEPTION(2));
    CHECK(MBCL_IS_EXCEPTION(MBCL_E_EXCEPTION(2)) && !MBCL_IS_EXCEPTION(MBCL_E_TIMEOUT));
    CHECK(mbcl_pdu_parse(&r, (uint8_t[]){0x83, 0}, 2) == MBCL_E_BADDATA);
    CHECK(mbcl_pdu_parse(&r, (uint8_t[]){0x83, 2, 0}, 3) == MBCL_E_BADDATA);
    CHECK(mbcl_pdu_parse(&r, NULL, 0) == MBCL_E_BADDATA);
    r = (mbcl_req){.fc = MBCL_FC_READ_COILS, .count = 10, .regs = regs};
    CHECK(mbcl_pdu_parse(&r, (uint8_t[]){1, 2, 0x0D, 0x03}, 4) == 0 && regs[0] == 1 && regs[1] == 0 && regs[2] == 1 &&
          regs[3] == 1 && regs[4] == 0 && regs[8] == 1 && regs[9] == 1);
    w = (mbcl_req){.fc = MBCL_FC_WRITE_COIL, .addr = 172, .count = 1, .regs = coils};
    CHECK(mbcl_pdu_parse(&w, (uint8_t[]){5, 0, 172, 0xFF, 0}, 5) == 0);
    CHECK(mbcl_pdu_parse(&w, (uint8_t[]){5, 0, 172, 0, 0}, 5) == MBCL_E_BADDATA); /* not the value written */
    w = (mbcl_req){.fc = MBCL_FC_WRITE_COILS, .addr = 19, .count = 10, .regs = coils};
    CHECK(mbcl_pdu_parse(&w, (uint8_t[]){15, 0, 19, 0, 10}, 5) == 0);
    CHECK(mbcl_pdu_parse(&w, (uint8_t[]){15, 0, 19, 0, 9}, 5) == MBCL_E_BADDATA);
    CHECK(mbcl_pdu_parse(&w, (uint8_t[]){15, 0, 20, 0, 10}, 5) == MBCL_E_BADDATA);

    /* framing */
    CHECK(mbcl_rtu_frame_len(3, (uint8_t[]){1}, 1) == 0);
    CHECK(mbcl_rtu_frame_len(3, (uint8_t[]){1, 3}, 2) == 0);
    CHECK(mbcl_rtu_frame_len(3, (uint8_t[]){1, 3, 4}, 3) == 9);
    CHECK(mbcl_rtu_frame_len(3, (uint8_t[]){1, 0x83}, 2) == 5);
    CHECK(mbcl_rtu_frame_len(3, (uint8_t[]){1, 4}, 2) == -1);
    CHECK(mbcl_rtu_frame_len(3, (uint8_t[]){1, 3, 252}, 3) == -1);
    CHECK(mbcl_rtu_frame_len(16, (uint8_t[]){1, 16}, 2) == 8);
    uint16_t tid;
    uint8_t unit;
    CHECK(mbcl_mbap_parse((uint8_t[]){0, 7, 0, 0, 0, 6, 1}, &tid, &unit) == 5 && tid == 7 && unit == 1);
    CHECK(mbcl_mbap_parse((uint8_t[]){0, 7, 0, 1, 0, 6, 1}, &tid, &unit) == -1); /* protocol id */
    CHECK(mbcl_mbap_parse((uint8_t[]){0, 7, 0, 0, 0, 1, 1}, &tid, &unit) == -1); /* no function code */
    CHECK(mbcl_mbap_parse((uint8_t[]){0, 7, 0, 0, 0, 255, 1}, &tid, &unit) == -1);
    CHECK(mbcl_mbap_parse((uint8_t[]){0, 7, 0, 0, 0xFF, 0xFF, 1}, &tid, &unit) == -1);
    char eb[128];
    CHECK(strstr(mbcl_strerror(MBCL_E_EXCEPTION(2), eb, sizeof eb), "illegal data address") != NULL);
    CHECK(mbcl_baud_supported(19200) && mbcl_baud_supported(115200) && !mbcl_baud_supported(12345));

    /* TCP: pipelined, replies out of order, an exception, a timeout and its late reply */
    int sv[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    mbt_tcp_peer peer = {.fd = sv[1]};
    pthread_t th;
    pthread_create(&th, NULL, mbt_tcp_run, &peer);
    mbcli *c = mbcl_on_fd(sv[0], &(mbcl_opts){.max_in_flight = 4, .timeout_ms = 200});
    uint16_t out[6][4];
    int addrs[6] = {0, 10, 20, 500, 999, 30};
    mbcl_req rq[6];
    for (int i = 0; i < 6; i++)
        rq[i] = (mbcl_req){.unit = 1, .fc = MBCL_FC_READ_HR, .addr = (uint16_t)addrs[i], .count = 3, .regs = out[i]};
    CHECK(mbcl_run(c, rq, 6) == 0);
    CHECK(!rq[0].result && out[0][0] == 1000 && out[0][2] == 1002);
    CHECK(!rq[1].result && out[1][0] == 1010 && !rq[2].result && out[2][1] == 1021);
    CHECKM(rq[3].result == MBCL_E_TIMEOUT, "unanswered request times out (%d)", rq[3].result);
    CHECK(rq[4].result == MBCL_E_EXCEPTION(2));
    CHECK(!rq[5].result && out[5][0] == 1030);
    mbcl_req one = {.unit = 1, .fc = MBCL_FC_READ_HR, .addr = 40, .count = 1, .regs = out[0]};
    CHECKM(mbcl_run(c, &one, 1) == 0 && !one.result && out[0][0] == 1040, "the late reply is dropped (%d, %u)",
           one.result, out[0][0]);
    mbcl_close(c);
    pthread_join(th, NULL);
    close(sv[1]);

    /* RTU: CRC, unit, exception, timeout, broadcast */
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    pthread_create(&th, NULL, mbt_rtu_run, &sv[1]);
    c = mbcl_on_fd(sv[0], &(mbcl_opts){.rtu = true, .baud = 115200, .timeout_ms = 150, .byte_timeout_ms = 20,
                                       .broadcast_delay_ms = 5});
    int want[6] = {0, MBCL_E_CRC, MBCL_E_BADDATA, MBCL_E_EXCEPTION(2), MBCL_E_TIMEOUT, 0};
    uint16_t at[6] = {0, 1, 2, 3, 4, 5};
    for (int i = 0; i < 6; i++) {
        uint16_t v = 0;
        mbcl_req q = {.unit = 1, .fc = MBCL_FC_READ_HR, .addr = at[i], .count = 1, .regs = &v};
        int rc = mbcl_run(c, &q, 1);
        CHECKM(rc == 0 && q.result == want[i] && (want[i] || v == 2000 + at[i]), "RTU address %u: %d (%u)", at[i],
               q.result, v);
    }
    uint16_t val = 42;
    mbcl_req bc = {.unit = 0, .fc = MBCL_FC_WRITE_REG, .addr = 5, .count = 1, .regs = &val};
    CHECK(mbcl_run(c, &bc, 1) == 0 && bc.result == 0);
    mbcl_req bcr = {.unit = 0, .fc = MBCL_FC_READ_HR, .addr = 5, .count = 1, .regs = &val};
    CHECK(mbcl_run(c, &bcr, 1) == 0 && bcr.result == MBCL_E_REQUEST); /* nobody answers a broadcast read */
    mbcl_close(c);
    pthread_join(th, NULL);
    close(sv[1]);

    /* a lost connection fails the requests not answered */
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    close(sv[1]);
    c = mbcl_on_fd(sv[0], &(mbcl_opts){.timeout_ms = 100});
    mbcl_req lost = {.unit = 1, .fc = MBCL_FC_READ_HR, .count = 1, .regs = &val};
    int rc = mbcl_run(c, &lost, 1);
    CHECKM(rc < 0 && lost.result == rc, "lost connection: %d", rc);
    mbcl_close(c);
}

/* A model device for the functions beyond reads and writes: holding registers 0..99, a server
 * id, and device identification objects 0..6 of which a reply carries three at most. */
typedef struct {
    uint16_t hr[100];
} mbt_dev;

static size_t mbt_model(mbt_dev *d, const uint8_t *q, size_t n, uint8_t *a) {
    a[0] = q[0];
    uint16_t addr = n >= 3 ? (uint16_t)(q[1] << 8 | q[2]) : 0, cnt = n >= 5 ? (uint16_t)(q[3] << 8 | q[4]) : 0;
    switch (q[0]) {
    case 3:
        if (addr + cnt > 100) break;
        a[1] = (uint8_t)(2 * cnt);
        for (int i = 0; i < cnt; i++) mbt_put16(a + 2 + 2 * i, d->hr[addr + i]);
        return 2 + 2 * (size_t)cnt;
    case 22: {
        if (addr >= 100) break;
        uint16_t and_ = cnt, or_ = (uint16_t)(q[5] << 8 | q[6]);
        d->hr[addr] = (uint16_t)((d->hr[addr] & and_) | (or_ & ~and_));
        memcpy(a, q, 7);
        return 7;
    }
    case 23: {
        uint16_t wa = (uint16_t)(q[5] << 8 | q[6]), wc = (uint16_t)(q[7] << 8 | q[8]);
        if (addr + cnt > 100 || wa + wc > 100) break;
        for (int i = 0; i < wc; i++) d->hr[wa + i] = (uint16_t)(q[10 + 2 * i] << 8 | q[11 + 2 * i]);
        a[1] = (uint8_t)(2 * cnt);
        for (int i = 0; i < cnt; i++) mbt_put16(a + 2 + 2 * i, d->hr[addr + i]);
        return 2 + 2 * (size_t)cnt;
    }
    case 17:
        memcpy(a + 1, "\x05" "OWN\xFF\x01", 6);
        return 7;
    case 8: /* diagnostics: echo */
        memcpy(a, q, n);
        return n;
    case 43: {
        static const char *obj[7] = {"Vendor", "Product", "1.0", "https://example.invalid", "Model", "User app", "x"};
        if (n != 4 || q[1] != 0x0E || q[2] < 1 || q[2] > 3) break;
        int first = q[3], last = q[2] == 1 ? 2 : q[2] == 2 ? 6 : 6, k = 0;
        size_t at = 7;
        for (int i = first; i <= last && k < 3; i++, k++) {
            a[at] = (uint8_t)i;
            a[at + 1] = (uint8_t)strlen(obj[i]);
            memcpy(a + at + 2, obj[i], strlen(obj[i]));
            at += 2 + strlen(obj[i]);
        }
        bool more = first + k <= last;
        memcpy(a + 1, (uint8_t[]){0x0E, q[2], 0x82, more ? 0xFF : 0, more ? (uint8_t)(first + k) : 0, (uint8_t)k}, 6);
        return at;
    }
    }
    a[0] = q[0] | 0x80;
    a[1] = q[0] == 3 || q[0] == 22 || q[0] == 23 ? 2 : 1;
    return 2;
}

/* TCP: answers each request as it comes. flaky: a request that arrives while another is still
 * being answered is lost (a device that takes one request at a time). */
typedef struct {
    int fd;
    bool flaky;
    mbt_dev dev;
} mbt_model_peer;

static void *mbt_model_tcp(void *arg) {
    mbt_model_peer *p = arg;
    uint8_t h[7], q[260], a[7 + 260];
    while (recv(p->fd, h, 7, MSG_WAITALL) == 7) {
        size_t n = (size_t)(h[4] << 8 | h[5]) - 1;
        if (n > 253 || recv(p->fd, q, n, MSG_WAITALL) != (ssize_t)n) return NULL;
        if (p->flaky) { /* busy for 3 ms; whatever arrives meanwhile is lost */
            struct pollfd pf = {p->fd, POLLIN, 0};
            uint8_t junk[1024];
            while (poll(&pf, 1, 3) > 0)
                if (recv(p->fd, junk, sizeof junk, 0) <= 0) return NULL;
        }
        size_t m = mbt_model(&p->dev, q, n, a + 7);
        memcpy(a, h, 4);
        mbt_put16(a + 4, (uint16_t)(m + 1));
        a[6] = h[6];
        send(p->fd, a, 7 + m, 0);
    }
    return NULL;
}

/* RTU: requests end with 10 ms of silence (the client waits that long between frames at most) */
static void *mbt_model_rtu(void *arg) {
    mbt_model_peer *p = arg;
    uint8_t q[260], a[260];
    for (;;) {
        size_t n = 0;
        struct pollfd pf = {p->fd, POLLIN, 0};
        if (poll(&pf, 1, 2000) <= 0) return NULL;
        while (n < sizeof q && poll(&pf, 1, 10) > 0) {
            ssize_t got = recv(p->fd, q + n, sizeof q - n, 0);
            if (got <= 0) return NULL;
            n += (size_t)got;
        }
        if (n < 4 || mbcl_crc16(q, n - 2) != (uint16_t)(q[n - 2] | q[n - 1] << 8) || q[0] != 1) continue;
        a[0] = 1;
        size_t m = 1 + mbt_model(&p->dev, q + 1, n - 3, a + 1);
        uint16_t crc = mbcl_crc16(a, m);
        a[m] = (uint8_t)crc;
        a[m + 1] = (uint8_t)(crc >> 8);
        for (size_t i = 0; i < m + 2; i += 5) /* in pieces, as a serial line delivers them */
            send(p->fd, a + i, m + 2 - i < 5 ? m + 2 - i : 5, 0);
    }
}

static int mbt_traced;

static void mbt_trace(void *ctx, bool sent, const uint8_t *f, size_t n) {
    (void)ctx;
    (void)sent;
    if (n) mbt_traced++;
    (void)f;
}

static void test_mbclient_functions(void) {
    uint8_t pdu[MBCL_MAX_PDU];
    uint16_t regs[8] = {0x00F2, 0x0025}, wr[3] = {1, 2, 3};
    /* 22: the example of the specification */
    mbcl_req m = {.unit = 1, .fc = MBCL_FC_MASK_WRITE, .addr = 4, .count = 1, .regs = regs};
    CHECK(mbcl_pdu_build(&m, pdu) == 7 && !memcmp(pdu, (uint8_t[]){22, 0, 4, 0, 0xF2, 0, 0x25}, 7));
    CHECK(mbcl_pdu_parse(&m, (uint8_t[]){22, 0, 4, 0, 0xF2, 0, 0x25}, 7) == 0);
    CHECK(mbcl_pdu_parse(&m, (uint8_t[]){22, 0, 4, 0, 0xF2, 0, 0x24}, 7) == MBCL_E_BADDATA);
    /* 23 */
    mbcl_req rw = {.fc = MBCL_FC_READ_WRITE, .addr = 3, .count = 2, .regs = regs, .waddr = 14, .wcount = 3, .wregs = wr};
    CHECK(mbcl_pdu_build(&rw, pdu) == 16 && !memcmp(pdu, (uint8_t[]){23, 0, 3, 0, 2, 0, 14, 0, 3, 6, 0, 1, 0, 2, 0, 3}, 16));
    CHECK(mbcl_pdu_parse(&rw, (uint8_t[]){23, 4, 0, 9, 0xAB, 0xCD}, 6) == 0 && regs[0] == 9 && regs[1] == 0xABCD);
    CHECK(mbcl_pdu_parse(&rw, (uint8_t[]){23, 2, 0, 9}, 4) == MBCL_E_BADDATA);
    rw.wcount = 122;
    CHECK(mbcl_pdu_build(&rw, pdu) == 0); /* more than 121 written */
    rw.wcount = 0;
    CHECK(mbcl_pdu_build(&rw, pdu) == 0);
    /* 17 and raw */
    uint8_t out[8];
    mbcl_req id = {.fc = MBCL_FC_REPORT_ID, .out = out, .out_cap = sizeof out};
    CHECK(mbcl_pdu_build(&id, pdu) == 1 && pdu[0] == 17);
    CHECK(mbcl_pdu_parse(&id, (uint8_t[]){17, 3, 'A', 'B', 0xFF}, 5) == 0 && id.out_len == 4 && out[1] == 'A');
    CHECK(mbcl_pdu_parse(&id, (uint8_t[]){17, 4, 'A', 'B', 0xFF}, 5) == MBCL_E_BADDATA); /* count lies */
    id.out_cap = 2;
    CHECK(mbcl_pdu_parse(&id, (uint8_t[]){17, 3, 'A', 'B', 0xFF}, 5) == MBCL_E_BADDATA); /* no room */
    mbcl_req raw = {.fc = 8, .data = (uint8_t[]){0, 0, 0x12, 0x34}, .data_len = 4, .out = out, .out_cap = sizeof out};
    CHECK(mbcl_pdu_build(&raw, pdu) == 5 && !memcmp(pdu, (uint8_t[]){8, 0, 0, 0x12, 0x34}, 5));
    CHECK(mbcl_pdu_parse(&raw, (uint8_t[]){0x88, 1}, 2) == MBCL_E_EXCEPTION(1));
    raw.fc = 0x88;
    CHECK(mbcl_pdu_build(&raw, pdu) == 0); /* not a function code */
    raw = (mbcl_req){.fc = 8, .data_len = 1};
    CHECK(mbcl_pdu_build(&raw, pdu) == 0); /* a length without data */
    /* RTU reply lengths */
    CHECK(mbcl_rtu_frame_len(22, (uint8_t[]){1, 22}, 2) == 10 && mbcl_rtu_frame_len(7, (uint8_t[]){1, 7}, 2) == 5);
    CHECK(mbcl_rtu_frame_len(8, (uint8_t[]){1, 8}, 2) == 8 && mbcl_rtu_frame_len(17, (uint8_t[]){1, 17, 6}, 3) == 11);
    CHECK(mbcl_rtu_frame_len(24, (uint8_t[]){1, 24, 0}, 3) == 0 && mbcl_rtu_frame_len(24, (uint8_t[]){1, 24, 0, 6}, 4) == 12);
    CHECK(mbcl_rtu_frame_len(24, (uint8_t[]){1, 24, 1, 0}, 4) == -1);
    uint8_t mei[] = {1, 43, 14, 1, 0x81, 0, 0, 2, 0, 1, 'V', 1, 2, 'P', 'Q'};
    CHECK(mbcl_rtu_frame_len(43, mei, 10) == 0 && mbcl_rtu_frame_len(43, mei, sizeof mei) == (int)sizeof mei + 2);
    mei[2] = 13;
    CHECK(mbcl_rtu_frame_len(43, mei, sizeof mei) == -1);
    CHECK(mbcl_rtu_frame_len(99, (uint8_t[]){1, 99}, 2) == -1 && mbcl_rtu_len_known(8) && !mbcl_rtu_len_known(99) &&
          mbcl_rtu_len_known(43) && !mbcl_rtu_len_known(0x83));
    /* device identification */
    static mbcl_device_id dev;
    bool more;
    uint8_t next;
    uint8_t one[] = {14, 1, 0x81, 0xFF, 2, 2, 0, 1, 'V', 1, 2, 'P', 'Q'};
    CHECK(mbcl_parse_device_id(one, sizeof one, &dev, &more, &next) == 0 && dev.n == 2 && more && next == 2 &&
          !strcmp(dev.obj[1].value, "PQ") && dev.conformity == 0x81);
    CHECK(mbcl_parse_device_id(one, sizeof one - 1, &dev, &more, &next) == MBCL_E_BADDATA); /* an object cut off */
    one[3] = 7;
    CHECK(mbcl_parse_device_id(one, sizeof one, &dev, &more, &next) == MBCL_E_BADDATA); /* more follows: 0 or FF */

    /* over TCP: the functions against the model device, traced */
    int sv[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    static mbt_model_peer peer;
    memset(&peer, 0, sizeof peer);
    peer.fd = sv[1];
    for (int i = 0; i < 100; i++) peer.dev.hr[i] = (uint16_t)i;
    pthread_t th;
    pthread_create(&th, NULL, mbt_model_tcp, &peer);
    mbt_traced = 0;
    mbcli *c = mbcl_on_fd(sv[0], &(mbcl_opts){.max_in_flight = 4, .timeout_ms = 300, .trace = mbt_trace});
    regs[0] = 0xFF00;
    regs[1] = 0x0005;
    peer.dev.hr[4] = 0x1234;
    m = (mbcl_req){.unit = 1, .fc = MBCL_FC_MASK_WRITE, .addr = 4, .count = 1, .regs = regs};
    CHECK(mbcl_run(c, &m, 1) == 0 && !m.result && peer.dev.hr[4] == 0x1205);
    rw = (mbcl_req){.unit = 1, .fc = MBCL_FC_READ_WRITE, .addr = 10, .count = 3, .regs = regs, .waddr = 11, .wcount = 1, .wregs = wr};
    CHECK(mbcl_run(c, &rw, 1) == 0 && !rw.result && regs[0] == 10 && regs[1] == 1 && regs[2] == 12);
    uint8_t big[MBCL_MAX_PDU];
    id = (mbcl_req){.unit = 1, .fc = MBCL_FC_REPORT_ID, .out = big, .out_cap = sizeof big};
    CHECK(mbcl_run(c, &id, 1) == 0 && !id.result && id.out_len == 6 && !memcmp(big + 1, "OWN", 3));
    CHECK(mbcl_read_device_id(c, 1, 2, &dev) == 0 && dev.n == 7 && !strcmp(dev.obj[0].value, "Vendor") &&
          !strcmp(dev.obj[6].value, "x") && dev.obj[3].id == 3);
    CHECK(mbcl_read_device_id(c, 1, 1, &dev) == 0 && dev.n == 3);
    CHECK(mbcl_read_device_id(c, 1, 4, &dev) == MBCL_E_REQUEST);
    raw = (mbcl_req){.unit = 1, .fc = 8, .data = (uint8_t[]){0, 0, 0xAB, 0xCD}, .data_len = 4, .out = big, .out_cap = sizeof big};
    CHECK(mbcl_run(c, &raw, 1) == 0 && !raw.result && raw.out_len == 4 && big[2] == 0xAB);
    raw.fc = 65;
    CHECK(mbcl_run(c, &raw, 1) == 0 && raw.result == MBCL_E_EXCEPTION(1));
    CHECKM(mbt_traced >= 2 * 9, "every frame traced (%d)", mbt_traced);
    mbcl_close(c);
    pthread_join(th, NULL);
    close(sv[1]);

    /* RTU: the same functions, the replies in pieces */
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    peer.fd = sv[1];
    pthread_create(&th, NULL, mbt_model_rtu, &peer);
    c = mbcl_on_fd(sv[0], &(mbcl_opts){.rtu = true, .baud = 115200, .timeout_ms = 300, .byte_timeout_ms = 50});
    CHECK(mbcl_read_device_id(c, 1, 3, &dev) == 0 && dev.n == 7 && !strcmp(dev.obj[4].value, "Model"));
    m.unit = 1;
    regs[0] = 0;
    regs[1] = 0x00FF;
    CHECK(mbcl_run(c, &m, 1) == 0 && !m.result && peer.dev.hr[4] == 0x00FF);
    raw.fc = 8;
    CHECK(mbcl_run(c, &raw, 1) == 0 && !raw.result && raw.out_len == 4);
    raw.fc = 99; /* no reply length known on RTU: not sent */
    CHECK(mbcl_run(c, &raw, 1) == 0 && raw.result == MBCL_E_REQUEST);
    id.unit = 0; /* nobody answers a broadcast */
    CHECK(mbcl_run(c, &id, 1) == 0 && id.result == MBCL_E_REQUEST);
    mbcl_close(c);
    pthread_join(th, NULL);
    close(sv[1]);
}

/* Auto in flight: up while the device copes, back to one with a lower ceiling when it does not */
static void test_mbclient_auto(void) {
    for (int flaky = 0; flaky < 2; flaky++) {
        int sv[2];
        CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
        static mbt_model_peer peer;
        memset(&peer, 0, sizeof peer);
        peer.fd = sv[1];
        peer.flaky = flaky;
        pthread_t th;
        pthread_create(&th, NULL, mbt_model_tcp, &peer);
        mbcli *c = mbcl_on_fd(sv[0], &(mbcl_opts){.max_in_flight = 8, .auto_in_flight = true, .timeout_ms = 60});
        int level = 0, ceiling = 0, top = 1, bad = 0;
        uint16_t v[16];
        for (int b = 0; b < 40; b++) {
            mbcl_req q[16];
            for (int i = 0; i < 16; i++) q[i] = (mbcl_req){.unit = 1, .fc = 3, .addr = (uint16_t)i, .count = 1, .regs = &v[i]};
            if (mbcl_run(c, q, 16) < 0) break;
            for (int i = 0; i < 16; i++) bad += q[i].result != 0;
            mbcl_in_flight(c, &level, &ceiling);
            if (level > top) top = level;
        }
        if (!flaky)
            CHECKM(level == 8 && ceiling == 8 && !bad, "auto climbs to the top (%d/%d, %d bad)", level, ceiling, bad);
        else
            CHECKM(level == 1 && ceiling == 1 && top == 2 && bad > 0, "auto falls back to one and stays (%d/%d, top %d)",
                   level, ceiling, top);
        mbcl_close(c);
        pthread_join(th, NULL);
        close(sv[1]);
    }
    /* a ceiling learned before holds */
    int sv[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    mbcli *c = mbcl_on_fd(sv[0], &(mbcl_opts){.max_in_flight = 8, .auto_in_flight = true, .auto_ceiling = 2});
    int level, ceiling;
    mbcl_in_flight(c, &level, &ceiling);
    CHECK(level == 1 && ceiling == 2);
    mbcl_close(c);
    close(sv[1]);
}

int main(void) {
    RUN(test_mbclient);
    RUN(test_mbclient_functions);
    RUN(test_mbclient_auto);
    TEST_MAIN_END();
}
