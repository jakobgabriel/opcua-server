/* S7comm client: PLC services (stop, hot and cold start, copy RAM to ROM, compress), the PLC
 * clock, and the system status lists behind protection, CP info and the SZL list. */
#define _GNU_SOURCE
#include "gw_s7comm.h"

#include <stdlib.h>
#include <string.h>
#include "gw_s7comm_int.h"

/* ------------------------------------------------------------ PLC services */

size_t s7ci_job(s7cli *c, uint8_t *req, const uint8_t *par, size_t plen) {
    req[0] = 0x32, req[1] = 1, req[2] = 0, req[3] = 0;
    s7ci_put16(req + 4, s7ci_next_ref(c));
    s7ci_put16(req + 6, (unsigned)plen);
    s7ci_put16(req + 8, 0);
    memcpy(req + HDR_JOB, par, plen);
    return HDR_JOB + plen;
}

int s7c_parse_control(const uint8_t *s7, size_t len, uint16_t ref, uint8_t fun) {
    const uint8_t *p, *d;
    size_t plen, dlen;
    int rc = s7ci_ack(s7, len, ref, &p, &plen, &d, &dlen);
    if (rc < 0) return rc;
    if (rc) {
        /* refused: the parameter says why; 0x07 after stop, 0x03 after start: already there */
        if (plen >= 2 && p[0] == fun && ((fun == 0x29 && p[1] == 0x07) || (fun == 0x28 && p[1] == 0x03)))
            return S7C_ALREADY;
        return rc;
    }
    return plen >= 1 && p[0] == fun ? 0 : S7C_E_PROTO;
}

static int service(s7cli *c, const uint8_t *par, size_t plen, int timeout_ms) {
    uint8_t req[HDR_JOB + 32];
    size_t n = s7ci_job(c, req, par, plen), rlen;
    int saved = c->timeout_ms;
    if (timeout_ms > 0) c->timeout_ms = timeout_ms;
    int rc = s7ci_transact(c, req, n, &rlen);
    c->timeout_ms = saved;
    return rc ? rc : s7c_parse_control(c->rx, rlen, s7ci_be16(req + 4), par[0]);
}

int s7c_plc_stop(s7cli *c) {
    static const uint8_t par[] = {0x29, 0, 0, 0, 0, 0, 9, 'P', '_', 'P', 'R', 'O', 'G', 'R', 'A', 'M'};
    return service(c, par, sizeof par, 0);
}

int s7c_plc_hot_start(s7cli *c) {
    static const uint8_t par[] = {0x28, 0, 0, 0, 0, 0, 0, 0xFD, 0, 0, 9, 'P', '_', 'P', 'R', 'O', 'G', 'R', 'A', 'M'};
    return service(c, par, sizeof par, 0);
}

int s7c_plc_cold_start(s7cli *c) {
    static const uint8_t par[] = {0x28, 0, 0, 0, 0, 0, 0, 0xFD, 0, 2, 'C', ' ',
                                  9,    'P', '_', 'P', 'R', 'O', 'G', 'R', 'A', 'M'};
    return service(c, par, sizeof par, 0);
}

int s7c_copy_ram_to_rom(s7cli *c, int timeout_ms) {
    static const uint8_t par[] = {0x28, 0, 0, 0, 0, 0, 0, 0xFD, 0, 2, 'E', 'P', 5, '_', 'M', 'O', 'D', 'U'};
    return service(c, par, sizeof par, timeout_ms);
}

int s7c_compress(s7cli *c, int timeout_ms) {
    static const uint8_t par[] = {0x28, 0, 0, 0, 0, 0, 0, 0xFD, 0, 0, 5, '_', 'G', 'A', 'R', 'B'};
    return service(c, par, sizeof par, timeout_ms);
}

/* ------------------------------------------------------------------ clock */

static int bcd(uint8_t b) { return (b >> 4) > 9 || (b & 15) > 9 ? -1 : (b >> 4) * 10 + (b & 15); }
static uint8_t to_bcd(int v) { return (uint8_t)((v / 10 % 10) << 4 | v % 10); }

/* 10 bytes: reserved, century (not used), then BCD year, month, day, hour, minute, second,
 * two digits of milliseconds and the third with the weekday. */
int s7c_parse_clock(const uint8_t *pl, size_t n, s7c_time *t) {
    if (n < 10) return S7C_E_PROTO;
    const uint8_t *b = pl + 2;
    int y = bcd(b[0]), mo = bcd(b[1]), d = bcd(b[2]), h = bcd(b[3]), mi = bcd(b[4]), s = bcd(b[5]), ms = bcd(b[6]);
    int ms3 = b[7] >> 4;
    if (y < 0 || mo < 1 || mo > 12 || d < 1 || d > 31 || h < 0 || h > 23 || mi < 0 || mi > 59 || s < 0 || s > 59 ||
        ms < 0 || ms3 > 9)
        return S7C_E_PROTO;
    *t = (s7c_time){.year = y < 90 ? 2000 + y : 1900 + y, .month = mo, .day = d, .hour = h, .minute = mi,
                    .second = s, .ms = ms * 10 + ms3, .weekday = (b[7] & 15) <= 7 ? b[7] & 15 : 0};
    return 0;
}

int s7c_get_clock(s7cli *c, s7c_time *t) {
    uint8_t b[64];
    size_t n;
    int rc = s7ci_userdata(c, 7, 1, NULL, 0, b, sizeof b, &n);
    return rc ? rc : s7c_parse_clock(b, n, t);
}

int s7c_set_clock(s7cli *c, const s7c_time *t) {
    if (t->year < 1990 || t->year > 2089 || t->month < 1 || t->month > 12 || t->day < 1 || t->day > 31 ||
        t->hour < 0 || t->hour > 23 || t->minute < 0 || t->minute > 59 || t->second < 0 || t->second > 59 ||
        t->ms < 0 || t->ms > 999 || t->weekday < 0 || t->weekday > 7)
        return S7C_R_RANGE;
    uint8_t a[10] = {0, 0x19, to_bcd(t->year % 100), to_bcd(t->month), to_bcd(t->day), to_bcd(t->hour),
                     to_bcd(t->minute), to_bcd(t->second), to_bcd(t->ms / 10),
                     (uint8_t)((t->ms % 10) << 4 | t->weekday)};
    uint8_t b[64];
    size_t n;
    int rc = s7ci_userdata(c, 7, 2, a, sizeof a, b, sizeof b, &n);
    return rc == S7C_R_MISSING ? 0 : rc; /* the answer carries no data */
}

/* ---------------------------------------------------- system status lists */

/* The first record of an SZL answer and its length; NULL when there is none. */
static const uint8_t *first_record(const uint8_t *szl, size_t len, size_t *el) {
    if (len < 8) return NULL;
    size_t l = s7ci_be16(szl + 4), cnt = s7ci_be16(szl + 6);
    if (!cnt || !l || 8 + l > len) return NULL;
    *el = l;
    return szl + 8;
}

int s7c_szl_list(s7cli *c, uint16_t *ids, size_t cap, size_t *count) {
    size_t blen = cap * 2 + 64, n;
    uint8_t *b = malloc(blen);
    if (!b) return S7C_E_NOMEM;
    *count = 0;
    int rc = s7c_szl(c, 0x0000, 0, b, blen, &n);
    if (!rc && n >= 8) {
        size_t el = s7ci_be16(b + 4), cnt = s7ci_be16(b + 6);
        if (el != 2) rc = S7C_E_PROTO;
        for (size_t i = 0; !rc && i < cnt && 8 + 2 * (i + 1) <= n; i++) {
            if (*count == cap) {
                rc = S7C_E_ROOM;
                break;
            }
            ids[(*count)++] = s7ci_be16(b + 8 + 2 * i);
        }
    } else if (!rc) {
        rc = S7C_E_PROTO;
    }
    free(b);
    return rc;
}

int s7c_get_protection(s7cli *c, s7c_protection *p) {
    uint8_t b[256];
    size_t n, el;
    int rc = s7c_szl(c, 0x0232, 4, b, sizeof b, &n);
    if (rc) return rc;
    const uint8_t *r = first_record(b, n, &el);
    if (!r || el < 12) return S7C_E_PROTO;
    *p = (s7c_protection){.sch_schal = s7ci_be16(r + 2), .sch_par = s7ci_be16(r + 4), .sch_rel = s7ci_be16(r + 6),
                          .bart_sch = s7ci_be16(r + 8), .anl_sch = s7ci_be16(r + 10)};
    return 0;
}

static uint32_t be32(const uint8_t *p) {
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

int s7c_get_cp_info(s7cli *c, s7c_cp_info *cp) {
    uint8_t b[256];
    size_t n, el;
    int rc = s7c_szl(c, 0x0131, 1, b, sizeof b, &n);
    if (rc) return rc;
    const uint8_t *r = first_record(b, n, &el);
    if (!r || el < 14) return S7C_E_PROTO;
    *cp = (s7c_cp_info){.max_pdu = s7ci_be16(r + 2), .max_connections = s7ci_be16(r + 4), .mpi_rate = be32(r + 6),
                        .bus_rate = be32(r + 10)};
    return 0;
}

int s7c_clear_password(s7cli *c) {
    uint8_t b[64];
    size_t n;
    int rc = s7ci_userdata(c, 5, 2, NULL, 0, b, sizeof b, &n);
    return rc == S7C_R_MISSING ? 0 : rc;
}
