/* S7CommPlus codec: values (PValues to and from gateway values) and legitimation. */
#define _GNU_SOURCE
#include "gw_s7plus.h"

#include <ctype.h>
#include <math.h>
#include <openssl/evp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "gw_util.h"
#include "gw_s7plus_int.h"

/* ================================================================= values */

enum { W_SCALAR, W_USINT, W_BYTES, W_WORDS };
static const struct {
    int sdt;
    const char *name, *dt;
    int plain;     /* s7p_plain_type, or -1 for one decoded here */
    uint8_t wire;  /* PValue type of a write */
    int how;       /* W_SCALAR typed scalar, W_USINT the byte as USINT, W_BYTES/W_WORDS a USINT/UINT array */
} SDT[] = {
    {S7P_SDT_BOOL, "Bool", "bool", S7P_V_BOOL, S7P_DT_BOOL, W_SCALAR},
    {S7P_SDT_BBOOL, "BBool", "bool", S7P_V_BOOL, S7P_DT_BOOL, W_SCALAR},
    {S7P_SDT_BYTE, "Byte", "uint8", S7P_V_BYTE, S7P_DT_BYTE, W_SCALAR},
    {S7P_SDT_CHAR, "Char", "string", S7P_V_CHAR, S7P_DT_USINT, W_USINT},
    {S7P_SDT_WORD, "Word", "uint16", S7P_V_WORD, S7P_DT_WORD, W_SCALAR},
    {S7P_SDT_INT, "Int", "int16", S7P_V_INT, S7P_DT_INT, W_SCALAR},
    {S7P_SDT_DWORD, "DWord", "uint32", S7P_V_DWORD, S7P_DT_DWORD, W_SCALAR},
    {S7P_SDT_DINT, "DInt", "int32", S7P_V_DINT, S7P_DT_DINT, W_SCALAR},
    {S7P_SDT_REAL, "Real", "float", S7P_V_REAL, S7P_DT_REAL, W_SCALAR},
    {S7P_SDT_DATE, "Date", "datetime", S7P_V_DATE, S7P_DT_UINT, W_SCALAR},
    {S7P_SDT_TOD, "Time_Of_Day", "uint32", S7P_V_TOD, S7P_DT_UDINT, W_SCALAR},
    {S7P_SDT_TIME, "Time", "int32", S7P_V_TIME, S7P_DT_DINT, W_SCALAR},
    {S7P_SDT_S5TIME, "S5Time", "uint32", S7P_V_S5TIME, S7P_DT_WORD, W_SCALAR},
    {S7P_SDT_DT, "Date_And_Time", "datetime", S7P_V_DT, S7P_DT_USINT, W_BYTES},
    {S7P_SDT_STRING, "String", "string", S7P_V_STRING, S7P_DT_USINT, W_BYTES},
    {S7P_SDT_LREAL, "LReal", "double", S7P_V_LREAL, S7P_DT_LREAL, W_SCALAR},
    {S7P_SDT_ULINT, "ULInt", "uint64", S7P_V_ULINT, S7P_DT_ULINT, W_SCALAR},
    {S7P_SDT_LINT, "LInt", "int64", S7P_V_LINT, S7P_DT_LINT, W_SCALAR},
    {S7P_SDT_LWORD, "LWord", "uint64", S7P_V_LWORD, S7P_DT_LWORD, W_SCALAR},
    {S7P_SDT_USINT, "USInt", "uint8", S7P_V_USINT, S7P_DT_USINT, W_SCALAR},
    {S7P_SDT_UINT, "UInt", "uint16", S7P_V_UINT, S7P_DT_UINT, W_SCALAR},
    {S7P_SDT_UDINT, "UDInt", "uint32", S7P_V_UDINT, S7P_DT_UDINT, W_SCALAR},
    {S7P_SDT_SINT, "SInt", "int8", S7P_V_SINT, S7P_DT_SINT, W_SCALAR},
    {S7P_SDT_WCHAR, "WChar", "string", -1, S7P_DT_UINT, W_SCALAR},
    {S7P_SDT_WSTRING, "WString", "string", S7P_V_WSTRING, S7P_DT_UINT, W_WORDS},
    {S7P_SDT_LTIME, "LTime", "int64", -1, S7P_DT_TIMESPAN, W_SCALAR},
    {S7P_SDT_LTOD, "LTime_Of_Day", "uint64", -1, S7P_DT_ULINT, W_SCALAR},
    {S7P_SDT_LDT, "LDT", "datetime", -1, S7P_DT_TIMESTAMP, W_SCALAR},
    {S7P_SDT_DTL, "DTL", "datetime", S7P_V_DTL, 0, W_SCALAR},
};
#define NSDT (sizeof SDT / sizeof SDT[0])

static int sdt_index(int sdt) {
    for (size_t i = 0; i < NSDT; i++)
        if (SDT[i].sdt == sdt) return (int)i;
    return -1;
}

const char *s7p_sdt_name(int sdt) {
    int i = sdt_index(sdt);
    if (i >= 0) return SDT[i].name;
    return sdt == S7P_SDT_STRUCT ? "Struct" : sdt == S7P_SDT_ARRAY ? "Array" : NULL;
}

const char *s7p_sdt_datatype(int sdt) {
    int i = sdt_index(sdt);
    return i >= 0 ? SDT[i].dt : NULL;
}

static uint64_t be64(const uint8_t *b, size_t n) {
    uint64_t u = 0;
    for (size_t i = 0; i < n; i++) u = u << 8 | b[i];
    return u;
}

cJSON *s7p_decode_value(int sdt, const uint8_t *raw, size_t n, const char **why) {
    int i = sdt_index(sdt);
    if (i < 0 || sdt == S7P_SDT_DTL) return *why = "the connector does not convert this PLC type", NULL;
    static const uint8_t zero[1];
    if (!raw) raw = zero;
    if (SDT[i].plain < 0) {
        switch (sdt) {
        case S7P_SDT_WCHAR: {
            if (n != 2) break;
            uint16_t c = (uint16_t)(raw[0] << 8 | raw[1]);
            if (c >= 0xD800 && c <= 0xDFFF) return *why = "the PLC holds half a UTF-16 character", NULL;
            uint8_t b[6] = {0, 1, 0, 1, raw[0], raw[1]};
            s7p_plain a = {.type = S7P_V_WSTRING, .len = 1, .name = "WChar"};
            return s7p_plain_decode(&a, b);
        }
        case S7P_SDT_LTIME:
            if (n != 8) break;
            return cJSON_CreateNumber((double)(int64_t)be64(raw, 8));
        case S7P_SDT_LTOD: {
            if (n != 8) break;
            uint64_t ns = be64(raw, 8);
            if (ns >= 86400000000000ull) return *why = "the PLC holds a time of day past midnight", NULL;
            return cJSON_CreateNumber((double)ns);
        }
        case S7P_SDT_LDT: {
            if (n != 8) break;
            int64_t ns = (int64_t)be64(raw, 8);
            if (ns < 0) return *why = "the PLC holds a time before 1970", NULL;
            char b[32];
            return cJSON_CreateString(gw_ts_format(ns / 1000000, b));
        }
        }
        return *why = "the PLC sent a value of the wrong size", NULL;
    }
    s7p_plain a = {.type = (s7p_plain_type)SDT[i].plain, .name = SDT[i].name};
    if (a.type == S7P_V_STRING) {
        /* [max][length][characters]: a value cut short is not a string */
        if (n < 2 || raw[0] > S7P_MAX_STRING || raw[1] > raw[0] || (size_t)raw[1] + 2 > n)
            return *why = "the PLC sent a malformed STRING", NULL;
        a.len = raw[1];
    } else if (a.type == S7P_V_WSTRING) {
        if (n < 4) return *why = "the PLC sent a malformed WSTRING", NULL;
        size_t max = (size_t)raw[0] << 8 | raw[1], len = (size_t)raw[2] << 8 | raw[3];
        if (max > S7P_MAX_WSTRING || len > max || 4 + 2 * len > n) return *why = "the PLC sent a malformed WSTRING", NULL;
        a.len = (int)len;
    } else if ((size_t)s7p_plain_size(&a) != n) {
        return *why = "the PLC sent a value of the wrong size", NULL;
    }
    cJSON *j = s7p_plain_decode(&a, raw);
    if (!j) *why = "the PLC holds a value the type cannot represent";
    return j;
}

static bool integral(const cJSON *v, double lo, double hi, double *out) {
    if (!cJSON_IsNumber(v) || !isfinite(v->valuedouble) || v->valuedouble != floor(v->valuedouble) ||
        v->valuedouble < lo || v->valuedouble > hi)
        return false;
    *out = v->valuedouble;
    return true;
}

bool s7p_encode_value(int sdt, int slen, const cJSON *value, s7p_buf *pv, gw_err *err) {
    int i = sdt_index(sdt);
    if (i < 0 || sdt == S7P_SDT_DTL)
        return gw_fail(err, "invalid_request", 422, "the connector cannot write this PLC type");
    if (!value) return gw_fail(err, "invalid_request", 422, "cannot write null to a %s", SDT[i].name);
    const char *name = SDT[i].name;
    uint8_t b[2 * S7P_MAX_WSTRING + 8];
    size_t n = 0;
    if (SDT[i].plain < 0) {
        double d;
        switch (sdt) {
        case S7P_SDT_WCHAR: {
            s7p_plain a = {.type = S7P_V_WSTRING, .len = 1, .name = "WChar"};
            if (!s7p_plain_encode(&a, value, b, err)) return false;
            if (b[3] != 1) return gw_fail(err, "invalid_request", 422, "cannot write WChar: expected one character");
            memmove(b, b + 4, 2);
            n = 2;
            break;
        }
        case S7P_SDT_LTIME:
            if (!integral(value, -9223372036854775808.0, 9223372036854774784.0, &d))
                return gw_fail(err, "invalid_request", 422, "cannot write LTime: expected an integer number of nanoseconds");
            s7pi_be_bytes(b, (uint64_t)(int64_t)d, 8);
            n = 8;
            break;
        case S7P_SDT_LTOD:
            if (!integral(value, 0, 86399999999999.0, &d))
                return gw_fail(err, "invalid_request", 422, "cannot write LTime_Of_Day: expected nanoseconds since midnight");
            s7pi_be_bytes(b, (uint64_t)d, 8);
            n = 8;
            break;
        case S7P_SDT_LDT: {
            int64_t ms;
            if (!gw_ts_parse(value, &ms) || ms < 0 || ms > 9223372036854LL)
                return gw_fail(err, "invalid_request", 422, "cannot write LDT: expected an RFC 3339 timestamp from 1970 to 2262");
            s7pi_be_bytes(b, (uint64_t)ms * 1000000u, 8);
            n = 8;
            break;
        }
        }
    } else {
        s7p_plain a = {.type = (s7p_plain_type)SDT[i].plain, .name = SDT[i].name};
        if (a.type == S7P_V_STRING || a.type == S7P_V_WSTRING) {
            /* written with the declared length: a PLC refuses a STRING[10] sent as STRING[254] */
            int max = a.type == S7P_V_STRING ? S7P_MAX_STRING : S7P_MAX_WSTRING;
            if (slen < 1 || slen > max)
                return gw_fail(err, "invalid_request", 422, "cannot write %s: its declared length is unknown", name);
            a.len = slen;
        }
        if (!s7p_plain_encode(&a, value, b, err)) return false;
        n = (size_t)s7p_plain_size(&a);
    }
    bool ok;
    switch (SDT[i].how) {
    case W_USINT: ok = s7p_pvalue_typed(pv, S7P_DT_USINT, b, 1); break;
    case W_BYTES: ok = s7p_pvalue_array(pv, S7P_DT_USINT, b, n); break;
    case W_WORDS: ok = s7p_pvalue_array(pv, S7P_DT_UINT, b, n); break;
    default: ok = s7p_pvalue_typed(pv, SDT[i].wire, b, n); break;
    }
    if (!ok || pv->err) return gw_fail(err, "internal", 500, "cannot encode %s", name);
    return true;
}

const char *const s7p_dtl_members[8] = {"YEAR", "MONTH", "DAY", "WEEKDAY", "HOUR", "MINUTE", "SECOND", "NANOSECOND"};
static const int DTL_SIZE[8] = {2, 1, 1, 1, 1, 1, 1, 4};

cJSON *s7p_dtl_decode(const s7p_buf raw[8], const char **why) {
    uint8_t b[12];
    size_t at = 0;
    for (int i = 0; i < 8; i++) {
        if (raw[i].n != (size_t)DTL_SIZE[i]) return *why = "the PLC sent a DTL member of the wrong size", NULL;
        memcpy(b + at, raw[i].p, raw[i].n);
        at += raw[i].n;
    }
    s7p_plain a = {.type = S7P_V_DTL, .name = "DTL"};
    cJSON *j = s7p_plain_decode(&a, b);
    if (!j) *why = "the PLC holds a DTL that is not a valid time";
    return j;
}

bool s7p_dtl_encode(const cJSON *value, s7p_buf pv[8], gw_err *err) {
    uint8_t b[12];
    if (!value) return gw_fail(err, "invalid_request", 422, "cannot write null to a DTL");
    s7p_plain a = {.type = S7P_V_DTL, .name = "DTL"};
    if (!s7p_plain_encode(&a, value, b, err)) return false;
    static const uint8_t WIRE[8] = {S7P_DT_UINT, S7P_DT_USINT, S7P_DT_USINT, S7P_DT_USINT,
                                    S7P_DT_USINT, S7P_DT_USINT, S7P_DT_USINT, S7P_DT_UDINT};
    size_t at = 0;
    for (int i = 0; i < 8; i++) {
        if (!s7p_pvalue_typed(&pv[i], WIRE[i], b + at, (size_t)DTL_SIZE[i]))
            return gw_fail(err, "internal", 500, "cannot encode DTL");
        at += (size_t)DTL_SIZE[i];
    }
    return true;
}

/* =========================================================== legitimation */

static bool digest(const EVP_MD *md, const void *p, size_t n, uint8_t *out) {
    unsigned len = 0;
    return EVP_Digest(p, n, out, &len, md, NULL) == 1;
}

bool s7p_legit_legacy(const char *password, const uint8_t *challenge, size_t n, uint8_t out[20]) {
    if (n < 20 || !digest(EVP_sha1(), password, strlen(password), out)) return false;
    for (int i = 0; i < 20; i++) out[i] ^= challenge[i];
    return true;
}

bool s7p_legit_new(const char *password, const uint8_t *challenge, size_t n, const uint8_t oms[32], s7p_buf *out) {
    if (n < 16) return false;
    uint8_t sha[20], key[32];
    if (!digest(EVP_sha1(), password, strlen(password), sha) || !digest(EVP_sha256(), oms, 32, key)) return false;
    /* the credentials struct: type 1 (password hash only), an empty user name, the SHA-1 of the password */
    s7p_buf pt = {0};
    s7p_put(&pt, (uint8_t[]){0x00, S7P_DT_STRUCT}, 2);
    s7p_u32(&pt, 40400);
    s7p_vlq32(&pt, 40401);
    s7p_put(&pt, (uint8_t[]){0x00, S7P_DT_UDINT}, 2);
    s7p_vlq32(&pt, 1);
    s7p_vlq32(&pt, 40402);
    s7p_put(&pt, (uint8_t[]){0x00, S7P_DT_BLOB, 0x00}, 3);
    s7p_vlq32(&pt, 0);
    s7p_vlq32(&pt, 40403);
    s7p_put(&pt, (uint8_t[]){0x00, S7P_DT_BLOB, 0x00}, 3);
    s7p_vlq32(&pt, 20);
    s7p_put(&pt, sha, 20);
    s7p_u8(&pt, 0);
    bool ok = false;
    EVP_CIPHER_CTX *c = EVP_CIPHER_CTX_new();
    uint8_t ct[256];
    int l1 = 0, l2 = 0;
    if (c && !pt.err && pt.n < sizeof ct - 16 && EVP_EncryptInit_ex(c, EVP_aes_256_cbc(), NULL, key, challenge) == 1 &&
        EVP_EncryptUpdate(c, ct, &l1, pt.p, (int)pt.n) == 1 && EVP_EncryptFinal_ex(c, ct + l1, &l2) == 1) {
        s7p_put(out, ct, (size_t)(l1 + l2));
        ok = !out->err;
    }
    EVP_CIPHER_CTX_free(c);
    s7p_buf_free(&pt);
    return ok;
}
