/* S7 addresses: types, sizes, and parsing of absolute addresses (gw_s7.h). */
#define _GNU_SOURCE
#include "gw_s7.h"

#include <ctype.h>
#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gw_util.h"
#include "gw_s7_int.h"

/* ---- names ---- */

static const char *AREAS[] = {"DB", "I", "Q", "M", "T", "C"};
const char *s7_area_name(s7_area a) { return (unsigned)a < 6 ? AREAS[a] : "?"; }

static const struct {
    const char *name;
    s7_type type;
    int size;           /* bytes; 0: depends on the length */
    const char *dt;     /* tag datatype */
} TYPES[] = {
    {"bool", S7_BOOL, 1, "bool"},       {"byte", S7_BYTE, 1, "uint8"},     {"sint", S7_SINT, 1, "int8"},
    {"usint", S7_USINT, 1, "uint8"},    {"char", S7_CHAR, 1, "string"},    {"word", S7_WORD, 2, "uint16"},
    {"int", S7_INT, 2, "int16"},        {"uint", S7_UINT, 2, "uint16"},    {"date", S7_DATE, 2, "datetime"},
    {"s5time", S7_S5TIME, 2, "uint32"}, {"dword", S7_DWORD, 4, "uint32"},  {"dint", S7_DINT, 4, "int32"},
    {"udint", S7_UDINT, 4, "uint32"},   {"real", S7_REAL, 4, "float"},     {"time", S7_TIME, 4, "int32"},
    {"tod", S7_TOD, 4, "uint32"},       {"lword", S7_LWORD, 8, "uint64"},  {"lint", S7_LINT, 8, "int64"},
    {"ulint", S7_ULINT, 8, "uint64"},   {"lreal", S7_LREAL, 8, "double"},  {"dt", S7_DT, 8, "datetime"},
    {"dtl", S7_DTL, 12, "datetime"},    {"string", S7_STRING, 0, "string"}, {"wstring", S7_WSTRING, 0, "string"},
    {"counter", S7_COUNTER, 2, "uint16"}, {"struct", S7_UDT, 0, "json"},
};
#define NTYPES (sizeof TYPES / sizeof TYPES[0])

static int type_index(s7_type t) {
    for (size_t i = 0; i < NTYPES; i++)
        if (TYPES[i].type == t) return (int)i;
    return 0;
}

const char *s7_type_name(s7_type t) { return TYPES[type_index(t)].name; }
bool s7_is_composite(const s7_addr *a) { return a->count > 0 || a->type == S7_UDT; }
const char *s7_datatype(const s7_addr *a) { return s7_is_composite(a) ? "json" : TYPES[type_index(a->type)].dt; }

/* One element's bytes (a bool: 1). */
int s7i_scalar_size(s7_type t, int len, const s7_struct *udt) {
    if (t == S7_STRING) return len + 2;
    if (t == S7_WSTRING) return 2 * len + 4;
    if (t == S7_UDT) return udt ? s7_struct_size(udt) : 0;
    return TYPES[type_index(t)].size;
}

/* Distance between array elements in bits: bools pack, anything larger than a byte
 * starts at an even byte. */
long s7i_stride_bits(s7_type t, int len, const s7_struct *udt) {
    if (t == S7_BOOL) return 1;
    int n = s7i_scalar_size(t, len, udt);
    return (long)(n > 1 && n % 2 ? n + 1 : n) * 8;
}

int s7_size(const s7_addr *a) {
    if (a->count > 0) {
        if (a->type == S7_BOOL) return (a->bit + a->count + 7) / 8;
        return (int)((a->count - 1) * s7i_stride_bits(a->type, a->len, a->udt) / 8) + s7i_scalar_size(a->type, a->len, a->udt);
    }
    return s7i_scalar_size(a->type, a->len, a->udt);
}

bool s7_is_numeric(const s7_addr *a) {
    if (s7_is_composite(a)) return false;
    switch (a->type) {
    case S7_BOOL:
    case S7_CHAR:
    case S7_DATE:
    case S7_DT:
    case S7_DTL:
    case S7_STRING:
    case S7_WSTRING: return false;
    default: return true;
    }
}

bool s7_is_integral(const s7_addr *a) { return s7_is_numeric(a) && a->type != S7_REAL && a->type != S7_LREAL; }

const char *s7_not_writable(const s7_addr *a) {
    if (a->area == S7_I) return "inputs are written by the process image, not by clients";
    if (s7_is_composite(a)) return "a whole array or UDT is read only: write its members one by one";
    return NULL;
}

/* ---- parsing ---- */

bool s7i_fail(char **why, char *msg) {
    *why = msg;
    return false;
}

/* Digits at *p into *out (bounded by hi); advances *p. */
bool s7i_digits(const char **p, long hi, long *out) {
    if (!isdigit((unsigned char)**p)) return false;
    long v = 0;
    while (isdigit((unsigned char)**p)) {
        v = v * 10 + (**p - '0');
        if (v > hi) return false;
        (*p)++;
    }
    *out = v;
    return true;
}

/* Elementary type by name (case-insensitive; TIA spellings DATE_AND_TIME and
 * TIME_OF_DAY too); -1 when it is not one. */
int s7i_elementary(const char *name) {
    char n[24];
    size_t i = 0;
    for (; name[i] && i < sizeof n - 1; i++) n[i] = (char)tolower((unsigned char)name[i]);
    if (name[i]) return -1;
    n[i] = 0;
    if (!strcmp(n, "date_and_time")) return S7_DT;
    if (!strcmp(n, "time_of_day")) return S7_TOD;
    for (size_t k = 0; k < NTYPES; k++)
        if (!strcmp(TYPES[k].name, n) && TYPES[k].type != S7_COUNTER && TYPES[k].type != S7_UDT) return (int)TYPES[k].type;
    return -1;
}

/* "<type>[<len>][<count>]" or "<UDT>[<count>]" (a UDT name may be quoted). Sets type, len
 * and count; a name that is no elementary type goes to ref (S7_UDT). */
bool s7i_parse_typestr(const char *s, s7_type *type, int *len, int *count, char ref[S7_NAME_MAX + 1], char **why) {
    char name[S7_NAME_MAX + 1];
    size_t n = 0;
    const char *p = s;
    bool quoted = *p == '"';
    if (quoted) {
        p++;
        while (*p && *p != '"' && n < S7_NAME_MAX) name[n++] = *p++;
        if (*p != '"') return s7i_fail(why, gw_printf("unterminated or too long type name in \"%s\"", s));
        p++;
    } else {
        while (*p && *p != '[' && n < S7_NAME_MAX) name[n++] = *p++;
        if (*p && *p != '[') return s7i_fail(why, gw_printf("the type name in \"%s\" is too long", s));
    }
    name[n] = 0;
    if (!n) return s7i_fail(why, strdup("empty type"));
    int t = quoted ? -1 : s7i_elementary(name);
    *len = 0;
    *count = 0;
    ref[0] = 0;
    if (t < 0) {
        *type = S7_UDT;
        memcpy(ref, name, n + 1);
    } else {
        *type = (s7_type)t;
    }
    if (*type == S7_STRING || *type == S7_WSTRING) {
        long max = *type == S7_STRING ? S7_MAX_STRING : S7_MAX_WSTRING, l = max;
        if (*p == '[') {
            p++;
            if (!s7i_digits(&p, max, &l) || l < 1 || *p != ']')
                return s7i_fail(why, gw_printf("%s[<n>] takes a length of 1..%ld", *type == S7_STRING ? "string" : "wstring", max));
            p++;
        }
        *len = (int)l;
    }
    if (*p == '[') {
        long c;
        p++;
        if (!s7i_digits(&p, 65536, &c) || c < 1 || *p != ']')
            return s7i_fail(why, gw_printf("[<n>] after a type takes a count of 1..65536 elements"));
        p++;
        *count = (int)c;
    }
    if (*p) return s7i_fail(why, gw_printf("unexpected \"%s\" after the type", p));
    return true;
}

static bool parse_type(const char *s, const s7_udts *udts, s7_addr *out, char **why) {
    char ref[S7_NAME_MAX + 1];
    if (!s7i_parse_typestr(s, &out->type, &out->len, &out->count, ref, why)) return false;
    if (out->type != S7_UDT) return true;
    if (udts == S7_UDTS_ANY) return true; /* layout unknown to the caller */
    out->udt = udts ? s7_udts_find(udts, ref) : NULL;
    if (!out->udt)
        return s7i_fail(why, udts ? gw_printf("unknown type \"%s\": not an S7 type nor a UDT of this connector", ref)
                              : gw_printf("unknown type \"%s\" (declare UDTs in the connector's udts)", ref));
    return true;
}

bool s7_parse_address(const char *address, s7_addr *out, char **why) {
    return s7_parse_address_udt(address, NULL, out, why);
}

bool s7_parse_address_udt(const char *address, const s7_udts *udts, s7_addr *out, char **why) {
    memset(out, 0, sizeof *out);
    *why = NULL;
    if (!address || !*address || strlen(address) > 200) return s7i_fail(why, strdup("expected an S7 address such as DB1.DBW4"));
    char loc[208];
    snprintf(loc, sizeof loc, "%s", address);
    char *colon = strchr(loc, ':');
    const char *type = NULL;
    if (colon) {
        *colon = 0;
        type = colon + 1;
    }
    for (char *c = loc; *c; c++) *c = (char)toupper((unsigned char)*c);
    const char *p = loc;
    long v;
    char size = 0; /* X B W D */
    bool timer_counter = false;
    if (p[0] == 'D' && p[1] == 'B') {
        p += 2;
        if (!s7i_digits(&p, 65535, &v) || v < 1) return s7i_fail(why, strdup("DB<n> takes a data block number of 1..65535"));
        out->area = S7_DB;
        out->db = (int)v;
        if (strncmp(p, ".DB", 3) != 0 || !strchr("XBWD", p[3]) || !p[3])
            return s7i_fail(why, gw_printf("expected DB%d.DBX<byte>.<bit>, DB%d.DBB/DBW/DBD<byte>", out->db, out->db));
        size = p[3];
        p += 4;
    } else if (strchr("IEQAM", p[0]) && p[0]) {
        out->area = p[0] == 'I' || p[0] == 'E' ? S7_I : p[0] == 'M' ? S7_M : S7_Q;
        p++;
        if (*p && strchr("XBWD", *p)) size = *p++;
        else size = 'X'; /* I0.1, M10.7 */
    } else if (p[0] == 'T' || p[0] == 'C' || p[0] == 'Z') {
        out->area = p[0] == 'T' ? S7_T : S7_C;
        p++;
        if (!s7i_digits(&p, 65535, &v) || *p) return s7i_fail(why, gw_printf("expected %c<number>", loc[0]));
        out->start = (int)v;
        out->type = out->area == S7_T ? S7_S5TIME : S7_COUNTER;
        timer_counter = true;
    } else {
        return s7i_fail(why, gw_printf("unknown area in \"%s\": use DB<n>.DB.., I, Q, M, T or C", address));
    }
    if (!timer_counter) {
        if (!s7i_digits(&p, 65535, &v)) return s7i_fail(why, gw_printf("expected a byte offset in \"%s\"", address));
        out->start = (int)v;
        if (size == 'X') {
            long bit;
            if (*p != '.' || (p++, !s7i_digits(&p, 7, &bit))) return s7i_fail(why, gw_printf("a bit address needs .<0..7> in \"%s\"", address));
            out->bit = (int)bit;
        }
        if (*p) return s7i_fail(why, gw_printf("unexpected \"%s\" in \"%s\"", p, address));
    }
    if (type && *type) {
        if (timer_counter) {
            char t[16];
            snprintf(t, sizeof t, "%s", type);
            for (char *c = t; *c; c++) *c = (char)tolower((unsigned char)*c);
            if ((out->area == S7_T && strcmp(t, "s5time") == 0) || (out->area == S7_C && strcmp(t, "counter") == 0))
                return true;
            return s7i_fail(why, gw_printf("%s takes no type", out->area == S7_T ? "a timer" : "a counter"));
        }
        if (!parse_type(type, udts, out, why)) return false;
        int sz = s7_size(out);
        if (s7_is_composite(out) && out->type != S7_BOOL && size != 'B')
            return s7i_fail(why, strdup("an array or UDT starts at a byte address (DBB/B)"));
        if (size == 'X' && out->type != S7_BOOL) return s7i_fail(why, strdup("a bit address holds a bool"));
        if (size != 'X' && out->type == S7_BOOL) return s7i_fail(why, strdup("a bool needs a bit address (DBX/X with .<bit>)"));
        if (out->count) {
        } else if (size == 'W' && sz != 2) return s7i_fail(why, gw_printf("%s does not fit a word (W): use B", s7_type_name(out->type)));
        if (size == 'D' && sz != 4) return s7i_fail(why, gw_printf("%s does not fit a double word (D): use B", s7_type_name(out->type)));
    } else if (!timer_counter) {
        out->type = size == 'X' ? S7_BOOL : size == 'B' ? S7_BYTE : size == 'W' ? S7_WORD : S7_DWORD;
    } else if (type) {
        return s7i_fail(why, strdup("empty type"));
    }
    if (out->area != S7_T && out->area != S7_C && (long)out->start + (long)s7_size(out) > 65536)
        return s7i_fail(why, strdup("the value runs past byte 65535"));
    return true;
}
