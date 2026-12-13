/* S7comm client: user-data functions (system status lists, CPU state and identification, block
 * list, block info, session password) and error texts. */
#define _GNU_SOURCE
#include "gw_s7comm.h"

#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#include "gw_s7comm_int.h"

/* -------------------------------------------------------------- user data */

int s7c_parse_userdata(const uint8_t *s7, size_t len, uint16_t ref, uint8_t group, uint8_t sub, const uint8_t **payload,
                       size_t *plen_out, bool *more, uint8_t *seq) {
    if (len < HDR_JOB || s7[0] != 0x32 || s7[1] != 7 || s7ci_be16(s7 + 4) != ref) return S7C_E_PROTO;
    size_t plen = s7ci_be16(s7 + 6), dlen = s7ci_be16(s7 + 8);
    if (HDR_JOB + plen + dlen > len || plen < 12) return S7C_E_PROTO;
    const uint8_t *p = s7 + HDR_JOB, *d = p + plen;
    if (p[0] != 0 || p[1] != 1 || p[2] != 0x12 || p[3] < 8 || p[5] != (0x80 | group) || p[6] != sub) return S7C_E_PROTO;
    *seq = p[7];
    *more = p[9] != 0;
    unsigned err = s7ci_be16(p + 10);
    if (err) return S7C_HDR | (int)err;
    if (dlen < 4) return S7C_E_PROTO;
    if (d[0] != 0xFF) return S7C_ITEM | d[0];
    size_t n = s7ci_be16(d + 2);
    if (n > dlen - 4) return S7C_E_PROTO;
    *payload = d + 4;
    *plen_out = n;
    return 0;
}

/* A user-data function with its continuations; the payloads, concatenated, into out. */
static int userdata(s7cli *c, uint8_t group, uint8_t sub, const uint8_t *arg, size_t alen, uint8_t *out, size_t cap,
                    size_t *len) {
    uint8_t req[HDR_JOB + 12 + 4 + 32];
    if (alen > 32) return S7C_E_PROTO;
    *len = 0;
    uint8_t seq = 0;
    for (int frag = 0; frag < MAX_FRAGMENTS; frag++) {
        uint16_t ref = s7ci_next_ref(c);
        size_t plen, dlen;
        req[0] = 0x32, req[1] = 7, req[2] = 0, req[3] = 0;
        s7ci_put16(req + 4, ref);
        uint8_t *p = req + HDR_JOB;
        if (!frag) {
            plen = 8, dlen = 4 + alen;
            memcpy(p, (uint8_t[]){0, 1, 0x12, 4, 0x11, (uint8_t)(0x40 | group), sub, 0}, 8);
            p[8] = 0xFF, p[9] = 0x09;
            s7ci_put16(p + 10, (unsigned)alen);
            memcpy(p + 12, arg, alen);
        } else {
            plen = 12, dlen = 4;
            memcpy(p, (uint8_t[]){0, 1, 0x12, 8, 0x12, (uint8_t)(0x40 | group), sub, seq, 0, 0, 0, 0}, 12);
            memcpy(p + 12, (uint8_t[]){0x0A, 0, 0, 0}, 4);
        }
        s7ci_put16(req + 6, (unsigned)plen);
        s7ci_put16(req + 8, (unsigned)dlen);
        size_t rlen;
        int rc = s7ci_transact(c, req, HDR_JOB + plen + dlen, &rlen);
        const uint8_t *pl;
        size_t n;
        bool more;
        if (!rc) rc = s7c_parse_userdata(c->rx, rlen, ref, group, sub, &pl, &n, &more, &seq);
        if (rc) return rc;
        if (*len + n > cap) return S7C_E_PROTO;
        memcpy(out + *len, pl, n);
        *len += n;
        if (!more) return 0;
    }
    return S7C_E_PROTO;
}

int s7c_szl(s7cli *c, uint16_t id, uint16_t index, uint8_t *out, size_t cap, size_t *len) {
    uint8_t a[4];
    s7ci_put16(a, id);
    s7ci_put16(a + 2, index);
    return userdata(c, 4, 1, a, 4, out, cap, len);
}

int s7c_parse_cpu_state(const uint8_t *szl, size_t len) {
    if (len < 12) return S7C_CPU_UNKNOWN;
    uint8_t mode = szl[8 + 3];
    return mode == 0x08 ? S7C_CPU_RUN : mode == 0x03 || mode == 0x04 ? S7C_CPU_STOP : S7C_CPU_UNKNOWN;
}

int s7c_cpu_state(s7cli *c, int *state) {
    uint8_t b[256];
    size_t n;
    int rc = s7c_szl(c, 0x0424, 0, b, sizeof b, &n);
    *state = rc ? S7C_CPU_UNKNOWN : s7c_parse_cpu_state(b, n);
    return rc;
}

static void copy_text(char *dst, size_t cap, const uint8_t *src, size_t n) {
    if (n > cap - 1) n = cap - 1;
    size_t k = 0;
    for (; k < n && src[k]; k++) dst[k] = src[k] >= 0x20 && src[k] < 0x7F ? (char)src[k] : ' ';
    dst[k] = 0;
}

void s7c_parse_cpu_info(const uint8_t *s1c, size_t l1c, const uint8_t *s11, size_t l11, s7c_cpu_info *info) {
    memset(info, 0, sizeof *info);
    info->fw[0] = info->fw[1] = info->fw[2] = -1;
    /* SZL 0x001C: records of entry length, each a WORD index and a name */
    if (s1c && l1c >= 8) {
        size_t el = s7ci_be16(s1c + 4), cnt = s7ci_be16(s1c + 6);
        for (size_t i = 0; el >= 4 && i < cnt && 8 + (i + 1) * el <= l1c; i++) {
            const uint8_t *r = s1c + 8 + i * el;
            switch (s7ci_be16(r)) {
            case 1: copy_text(info->as_name, sizeof info->as_name, r + 2, el - 2); break;
            case 2: copy_text(info->module_name, sizeof info->module_name, r + 2, el - 2); break;
            case 5: copy_text(info->serial_number, sizeof info->serial_number, r + 2, el - 2); break;
            case 7: copy_text(info->module_type, sizeof info->module_type, r + 2, el - 2); break;
            }
        }
    }
    /* SZL 0x0011: the first record holds the order code; the last three bytes are the firmware */
    if (s11 && l11 >= 8) {
        size_t el = s7ci_be16(s11 + 4), cnt = s7ci_be16(s11 + 6);
        if (el >= 22 && cnt >= 1 && 8 + el <= l11) copy_text(info->order_code, sizeof info->order_code, s11 + 10, 20);
        if (cnt >= 1 && el >= 3 && 8 + cnt * el <= l11) {
            const uint8_t *e = s11 + 8 + cnt * el;
            info->fw[0] = e[-3], info->fw[1] = e[-2], info->fw[2] = e[-1];
        }
    }
}

int s7c_get_cpu_info(s7cli *c, s7c_cpu_info *info) {
    uint8_t a[1024], b[1024];
    size_t na = 0, nb = 0;
    int ra = s7c_szl(c, 0x001C, 0, a, sizeof a, &na);
    if (ra < 0) return ra;
    int rb = s7c_szl(c, 0x0011, 0, b, sizeof b, &nb);
    if (rb < 0) return rb;
    s7c_parse_cpu_info(ra ? NULL : a, na, rb ? NULL : b, nb, info);
    return ra && rb ? ra : 0;
}

int s7c_list_dbs(s7cli *c, uint16_t *list, size_t cap, size_t *count) {
    size_t blen = cap * 4 + 4;
    uint8_t *b = malloc(blen);
    if (!b) return S7C_E_NOMEM;
    size_t n;
    int rc = userdata(c, 3, 2, (const uint8_t[]){0x30, 0x41}, 2, b, blen, &n);
    *count = 0;
    if (!rc)
        for (size_t i = 0; i + 4 <= n && *count < cap; i += 4) list[(*count)++] = s7ci_be16(b + i);
    free(b);
    return rc;
}

int s7c_db_size(s7cli *c, int db, int *mc7_size) {
    if (db < 0 || db > 99999) return S7C_R_RANGE;
    uint8_t a[8] = {0x30, 0x41};
    char digits[6];
    snprintf(digits, sizeof digits, "%05d", db);
    memcpy(a + 2, digits, 5);
    a[7] = 0x41;
    uint8_t b[512];
    size_t n;
    int rc = userdata(c, 3, 3, a, sizeof a, b, sizeof b, &n);
    if (rc) return rc;
    if (n < 42) return S7C_E_PROTO;
    *mc7_size = s7ci_be16(b + 40);
    return 0;
}

int s7c_password(s7cli *c, const char *password) {
    uint8_t pw[8];
    size_t n = strnlen(password, 8);
    memset(pw, ' ', sizeof pw);
    memcpy(pw, password, n);
    pw[0] ^= 0x55;
    pw[1] ^= 0x55;
    for (int i = 2; i < 8; i++) pw[i] = (uint8_t)(pw[i] ^ 0x55 ^ pw[i - 2]);
    uint8_t b[64];
    size_t len;
    int rc = userdata(c, 5, 1, pw, sizeof pw, b, sizeof b, &len);
    return rc == S7C_R_MISSING ? 0 : rc; /* the answer carries no data */
}

/* ------------------------------------------------------------------ text */

const char *s7c_strerror(int code, char *buf, size_t len) {
    switch (code) {
    case 0: return "ok";
    case S7C_E_TIMEOUT: return "the PLC did not answer in time";
    case S7C_E_IO: return "the connection to the PLC broke";
    case S7C_E_PROTO: return "the PLC sent an invalid answer";
    case S7C_E_CONNECT: return "cannot connect";
    case S7C_E_REFUSED: return "the PLC refused the connection (check rack and slot, or the TSAPs)";
    case S7C_E_NOMEM: return "out of memory";
    case S7C_R_HW_FAULT: return "hardware fault in the PLC";
    case S7C_R_ACCESS: return "access to the object is not allowed";
    case S7C_R_RANGE: return "the address is outside the area or data block";
    case S7C_R_TYPE: return "the data type is not supported";
    case S7C_R_SIZE: return "the data type or size does not match";
    case S7C_R_MISSING: return "the PLC does not have this object";
    }
    if (code & S7C_HDR)
        snprintf(buf, len, "the PLC refused the request (error class 0x%02x, code 0x%02x)", (code >> 8) & 0xFF,
                 code & 0xFF);
    else if (code & S7C_ITEM)
        snprintf(buf, len, "the PLC refused the item (return code 0x%02x)", code & 0xFF);
    else
        snprintf(buf, len, "S7 error %d", code);
    return buf;
}
