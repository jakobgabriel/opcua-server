/* S7comm client: blocks. Lists (all types, one type), block info, upload, download, delete, and
 * the whole-data-block helpers (get, fill). */
#define _GNU_SOURCE
#include "gw_s7comm.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "gw_s7comm_int.h"

#define S7_EPOCH_1984 441763200LL /* 1984-01-01 in Unix seconds: S7 block dates count from it */
#define BLOCK_HEADER 36           /* the compact block header in front of the MC7 code */
#define BLOCK_FOOTER 56           /* behind it: author, family, name, checksum */
#define MAX_IMAGE (1 << 20)

static uint32_t be32(const uint8_t *p) {
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

static bool block_type_ok(uint8_t t) { return t == S7C_BLK_OB || (t >= S7C_BLK_DB && t <= S7C_BLK_SFB); }

/* The block type of a sub block type in a block header (0x08 OB, 0x0A DB ...); 0 when unknown. */
static uint8_t from_sub(uint8_t sub) {
    static const uint8_t T[] = {[0x08] = S7C_BLK_OB, [0x0A] = S7C_BLK_DB,  [0x0B] = S7C_BLK_SDB, [0x0C] = S7C_BLK_FC,
                                [0x0D] = S7C_BLK_SFC, [0x0E] = S7C_BLK_FB, [0x0F] = S7C_BLK_SFB};
    return sub < sizeof T ? T[sub] : 0;
}

/* '0' type, then the number in five ASCII digits. */
static void put_name(uint8_t *p, uint8_t type, int number) {
    p[0] = 0x30, p[1] = type;
    char d[6];
    snprintf(d, sizeof d, "%05d", number);
    memcpy(p + 2, d, 5);
}

static int64_t s7_date(uint16_t days, uint32_t ms) {
    return days ? (S7_EPOCH_1984 + (int64_t)days * 86400) * 1000 + (ms % 86400000u) : 0;
}

static void text8(char *dst, const uint8_t *src) {
    size_t k = 0;
    for (; k < 8 && src[k]; k++) dst[k] = src[k] >= 0x20 && src[k] < 0x7F ? (char)src[k] : ' ';
    while (k && dst[k - 1] == ' ') k--;
    dst[k] = 0;
}

/* --------------------------------------------------------------- lists */

int s7c_parse_block_counts(const uint8_t *pl, size_t n, s7c_block_counts *counts) {
    memset(counts, 0, sizeof *counts);
    if (n % 4) return S7C_E_PROTO;
    for (size_t i = 0; i + 4 <= n; i += 4) {
        int k = s7ci_be16(pl + i + 2);
        switch (pl[i + 1]) {
        case S7C_BLK_OB: counts->ob = k; break;
        case S7C_BLK_FB: counts->fb = k; break;
        case S7C_BLK_FC: counts->fc = k; break;
        case S7C_BLK_SFB: counts->sfb = k; break;
        case S7C_BLK_SFC: counts->sfc = k; break;
        case S7C_BLK_DB: counts->db = k; break;
        case S7C_BLK_SDB: counts->sdb = k; break;
        }
    }
    return 0;
}

int s7c_list_blocks(s7cli *c, s7c_block_counts *counts) {
    uint8_t b[128];
    size_t n;
    int rc = s7ci_userdata(c, 3, 1, NULL, 0, b, sizeof b, &n);
    return rc ? rc : s7c_parse_block_counts(b, n, counts);
}

int s7c_list_blocks_of_type(s7cli *c, uint8_t type, uint16_t *list, size_t cap, size_t *count) {
    *count = 0;
    if (!block_type_ok(type)) return S7C_R_RANGE;
    size_t blen = cap * 4 + 4;
    uint8_t *b = malloc(blen);
    if (!b) return S7C_E_NOMEM;
    size_t n;
    int rc = s7ci_userdata(c, 3, 2, (const uint8_t[]){0x30, type}, 2, b, blen, &n);
    if (!rc)
        for (size_t i = 0; i + 4 <= n && *count < cap; i += 4) list[(*count)++] = s7ci_be16(b + i);
    free(b);
    return rc;
}

int s7c_list_dbs(s7cli *c, uint16_t *list, size_t cap, size_t *count) {
    return s7c_list_blocks_of_type(c, S7C_BLK_DB, list, cap, count);
}

/* ---------------------------------------------------------------- info */

/* The block info answer: type at 1, language 10, sub block type 11, number 12, load size 14,
 * times 22..33, SBB length 34, local data 38, MC7 size 40, author, family and name 42..65,
 * version 66, checksum 68. A short answer (older CPUs) gives the sizes only. */
int s7c_parse_block_info(const uint8_t *pl, size_t n, s7c_block_info *bi) {
    memset(bi, 0, sizeof *bi);
    if (n < 42) return S7C_E_PROTO;
    bi->type = pl[1];
    bi->flags = pl[9];
    bi->lang = pl[10];
    if (from_sub(pl[11])) bi->type = from_sub(pl[11]);
    bi->number = s7ci_be16(pl + 12);
    bi->load_size = (int)(be32(pl + 14) & 0x7FFFFFFF);
    bi->code_time = s7_date(s7ci_be16(pl + 26), be32(pl + 22));
    bi->intf_time = s7_date(s7ci_be16(pl + 32), be32(pl + 28));
    bi->sbb_length = s7ci_be16(pl + 34);
    bi->local_data = s7ci_be16(pl + 38);
    bi->mc7_size = s7ci_be16(pl + 40);
    if (n >= 70) {
        text8(bi->author, pl + 42);
        text8(bi->family, pl + 50);
        text8(bi->name, pl + 58);
        bi->version = pl[66];
        bi->checksum = s7ci_be16(pl + 68);
    }
    return 0;
}

int s7c_get_block_info(s7cli *c, uint8_t type, int number, s7c_block_info *bi) {
    if (!block_type_ok(type) || number < 0 || number > 65535) return S7C_R_RANGE;
    uint8_t a[8], b[512];
    put_name(a, type, number);
    a[7] = 0x41;
    size_t n;
    int rc = s7ci_userdata(c, 3, 3, a, sizeof a, b, sizeof b, &n);
    return rc ? rc : s7c_parse_block_info(b, n, bi);
}

int s7c_db_size(s7cli *c, int db, int *mc7_size) {
    s7c_block_info bi;
    int rc = s7c_get_block_info(c, S7C_BLK_DB, db, &bi);
    if (!rc) *mc7_size = bi.mc7_size;
    return rc;
}

/* A full image: the header (36 bytes: sub block type at 5, number 6, load size 8, times 16..27,
 * SBB length 28, local data 32, MC7 size 34), the MC7 code, the footer (56 bytes: author, family
 * and name at 20, checksum at 46). */
int s7c_parse_block(const uint8_t *im, size_t len, s7c_block_info *bi) {
    memset(bi, 0, sizeof *bi);
    if (len < BLOCK_HEADER + BLOCK_FOOTER) return S7C_E_BLOCK;
    size_t mc7 = s7ci_be16(im + 34);
    if (be32(im + 8) != len || BLOCK_HEADER + mc7 > len - BLOCK_FOOTER || !from_sub(im[5])) return S7C_E_BLOCK;
    const uint8_t *f = im + len - BLOCK_FOOTER;
    *bi = (s7c_block_info){.type = from_sub(im[5]), .flags = im[3], .lang = im[4], .number = s7ci_be16(im + 6),
                           .load_size = (int)len, .code_time = s7_date(s7ci_be16(im + 20), be32(im + 16)),
                           .intf_time = s7_date(s7ci_be16(im + 26), be32(im + 22)), .sbb_length = s7ci_be16(im + 28),
                           .local_data = s7ci_be16(im + 32), .mc7_size = (int)mc7, .checksum = s7ci_be16(f + 46)};
    text8(bi->author, f + 20);
    text8(bi->family, f + 28);
    text8(bi->name, f + 36);
    return 0;
}

/* --------------------------------------------------------------- upload */

/* One step of an upload (start 0x1D, upload 0x1E, end 0x1F): the answer's parameters and data. */
static int upload_step(s7cli *c, uint8_t fun, uint8_t id, const uint8_t *name, const uint8_t **par, size_t *plen,
                       const uint8_t **data, size_t *dlen) {
    uint8_t p[18] = {fun, 0, 0, 0, 0, 0, 0, id}, req[HDR_JOB + 18];
    size_t pl = 8;
    if (name) {
        p[8] = 9, p[9] = 0x5F;
        memcpy(p + 10, name, 7);
        p[17] = 0x41;
        pl = 18;
    }
    size_t n = s7ci_job(c, req, p, pl), rlen;
    int rc = s7ci_transact(c, req, n, &rlen);
    if (!rc) rc = s7ci_ack(c->rx, rlen, s7ci_be16(req + 4), par, plen, data, dlen);
    if (!rc && (*plen < 1 || (*par)[0] != fun)) rc = S7C_E_PROTO;
    return rc;
}

int s7c_upload(s7cli *c, uint8_t type, int number, bool full, uint8_t *out, size_t cap, size_t *len) {
    *len = 0;
    if (!block_type_ok(type) || number < 0 || number > 65535) return S7C_R_RANGE;
    uint8_t name[7];
    put_name(name, type, number);
    const uint8_t *p, *d;
    size_t pl, dl;
    int rc = upload_step(c, 0x1D, 0, name, &p, &pl, &d, &dl);
    if (rc) return rc;
    if (pl < 8) return S7C_E_PROTO;
    uint8_t id = p[7];
    uint8_t *im = malloc(MAX_IMAGE);
    if (!im) return S7C_E_NOMEM;
    size_t have = 0;
    for (int slices = 0;; slices++) {
        if (slices > MAX_IMAGE / 64 || (rc = upload_step(c, 0x1E, id, NULL, &p, &pl, &d, &dl))) break;
        /* data: a length word, 0x00 0xFB, the bytes; the data length of the answer counts */
        if (pl < 2 || dl < 4 || dl - 4 > MAX_IMAGE - have) {
            rc = S7C_E_PROTO;
            break;
        }
        memcpy(im + have, d + 4, dl - 4);
        have += dl - 4;
        if (!p[1]) break; /* no more */
    }
    if (rc >= 0) {
        int erc = upload_step(c, 0x1F, id, NULL, &p, &pl, &d, &dl); /* end it, also after a refusal */
        if (!rc) rc = erc;
    }
    if (!rc) {
        size_t mc7 = have >= BLOCK_HEADER ? s7ci_be16(im + 34) : 0;
        const uint8_t *src = full ? im : im + BLOCK_HEADER;
        size_t n = full ? have : mc7;
        if (have < BLOCK_HEADER || BLOCK_HEADER + mc7 > have) rc = S7C_E_PROTO;
        else if (n > cap) rc = S7C_E_ROOM;
        else memcpy(out, src, n), *len = n;
    }
    free(im);
    return rc;
}

/* ------------------------------------------------------ download, delete */

static int control_block(s7cli *c, uint8_t type, int number, uint8_t sfun, const char *cmd) {
    uint8_t p[26] = {0x28, 0, 0, 0, 0, 0, 0, 0xFD, 0, 0x0A, 1, 0};
    put_name(p + 12, type, number);
    p[19] = sfun, p[20] = 5;
    memcpy(p + 21, cmd, 5);
    uint8_t req[HDR_JOB + 26];
    size_t n = s7ci_job(c, req, p, sizeof p), rlen;
    int rc = s7ci_transact(c, req, n, &rlen);
    return rc ? rc : s7c_parse_control(c->rx, rlen, s7ci_be16(req + 4), 0x28);
}

int s7c_delete_block(s7cli *c, uint8_t type, int number) {
    if (!block_type_ok(type) || number < 0 || number > 65535) return S7C_R_RANGE;
    return control_block(c, type, number, 0x42, "_DELE");
}

/* The CPU asks for the image (job 0x1B, as often as it needs) and says when it has it (0x1C). */
static int serve_download(s7cli *c, const uint8_t *im, size_t len) {
    size_t off = 0;
    for (int steps = 0; steps < MAX_IMAGE / 64; steps++) {
        size_t rlen;
        int rc = s7ci_recv_pdu(c, &rlen);
        if (rc) return rc;
        const uint8_t *q = c->rx;
        if (rlen < HDR_JOB + 1 || q[0] != 0x32 || q[1] != 1 || (q[HDR_JOB] != 0x1B && q[HDR_JOB] != 0x1C))
            return S7C_E_PROTO;
        uint8_t fun = q[HDR_JOB], ans[HDR_ACK + 2 + 4 + 1024];
        ans[0] = 0x32, ans[1] = 3, ans[2] = 0, ans[3] = 0;
        memcpy(ans + 4, q + 4, 2); /* the CPU's reference */
        memset(ans + 8, 0, 4);
        if (fun == 0x1C) {
            s7ci_put16(ans + 6, 1);
            ans[HDR_ACK] = 0x1C;
            return s7ci_send_pdu(c, ans, HDR_ACK + 1);
        }
        size_t room = (size_t)c->pdu - HDR_ACK - 2 - 4, k = len - off < room ? len - off : room;
        if (k > 1024) k = 1024;
        s7ci_put16(ans + 6, 2);
        s7ci_put16(ans + 8, (unsigned)(4 + k));
        ans[HDR_ACK] = 0x1B, ans[HDR_ACK + 1] = off + k < len;
        s7ci_put16(ans + HDR_ACK + 2, (unsigned)k);
        ans[HDR_ACK + 4] = 0, ans[HDR_ACK + 5] = 0xFB;
        memcpy(ans + HDR_ACK + 6, im + off, k);
        off += k;
        if ((rc = s7ci_send_pdu(c, ans, HDR_ACK + 6 + k))) return rc;
    }
    return S7C_E_PROTO;
}

int s7c_download(s7cli *c, int number, const uint8_t *image, size_t len) {
    s7c_block_info bi;
    if (len > 999999 || s7c_parse_block(image, len, &bi)) return S7C_E_BLOCK;
    if (number > 65535) return S7C_R_RANGE;
    uint8_t *im = malloc(len);
    if (!im) return S7C_E_NOMEM;
    memcpy(im, image, len);
    if (number >= 0) s7ci_put16(im + 6, (unsigned)number);
    else number = bi.number;
    s7ci_put16(im + len - BLOCK_FOOTER + 46, 0); /* the CPU computes the checksum */
    uint8_t p[32] = {0x1A, 0, 1, 0, 0, 0, 0, 0, 9, 0x5F};
    put_name(p + 10, bi.type, number);
    p[17] = 0x50, p[18] = 0x0D, p[19] = 0x31;
    char sz[13];
    snprintf(sz, sizeof sz, "%06zu%06d", len, bi.mc7_size);
    memcpy(p + 20, sz, 12);
    uint8_t req[HDR_JOB + 32];
    size_t n = s7ci_job(c, req, p, sizeof p), rlen;
    int rc = s7ci_transact(c, req, n, &rlen);
    if (!rc) {
        const uint8_t *ap, *ad;
        size_t apl, adl;
        rc = s7ci_ack(c->rx, rlen, s7ci_be16(req + 4), &ap, &apl, &ad, &adl);
        if (!rc && (apl < 1 || ap[0] != 0x1A)) rc = S7C_E_PROTO;
    }
    if (!rc) rc = serve_download(c, im, len);
    if (!rc) rc = control_block(c, bi.type, number, 0x50, "_INSE");
    free(im);
    return rc;
}

/* ------------------------------------------------------------ data blocks */

int s7c_db_get(s7cli *c, int db, uint8_t *out, size_t cap, size_t *len) {
    int size;
    *len = 0;
    int rc = s7c_db_size(c, db, &size);
    if (rc) return rc;
    if ((size_t)size > cap) return S7C_E_ROOM;
    s7c_item it = {.area = S7C_AREA_DB, .wordlen = S7C_WL_BYTE, .db = (uint16_t)db, .amount = size, .data = out};
    if (size && ((rc = s7c_read(c, &it, 1)) || (rc = it.result))) return rc;
    *len = (size_t)size;
    return 0;
}

int s7c_db_fill(s7cli *c, int db, uint8_t value) {
    int size;
    int rc = s7c_db_size(c, db, &size);
    if (rc || !size) return rc;
    uint8_t *b = malloc((size_t)size);
    if (!b) return S7C_E_NOMEM;
    memset(b, value, (size_t)size);
    s7c_item it = {.area = S7C_AREA_DB, .wordlen = S7C_WL_BYTE, .db = (uint16_t)db, .amount = size, .data = b};
    rc = s7c_write(c, &it);
    free(b);
    return rc;
}
