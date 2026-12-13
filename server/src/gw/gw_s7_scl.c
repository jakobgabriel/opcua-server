/* S7 UDT sources: TYPE ... END_TYPE declarations of TIA Portal / STEP 7 (SCL), and the UDT set
 * of a connector config (files, sources, explicit layouts). */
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

/* ---- sources (SCL: TYPE "name" ... STRUCT ... END_STRUCT; END_TYPE) ---- */

enum { T_EOF, T_ID, T_QID, T_NUM, T_PUNCT };

typedef struct {
    const char *p, *file;
    int line;
    s7_udts *u;
    char *err;
} scl;

typedef struct {
    int kind;
    char text[S7_NAME_MAX + 1];
    long num;
    int line;
} tok;

static bool scl_fail(scl *x, int line, char *msg) {
    if (!x->err) x->err = gw_printf("%s:%d: %s", x->file, line, msg);
    free(msg);
    return false;
}

/* Whitespace, comments (// (* *) / * * /) and attributes { ... }. */
static bool skip_ws(scl *x) {
    for (;;) {
        const char *p = x->p;
        if (*p == '\n') x->line++, x->p++;
        else if (isspace((unsigned char)*p)) x->p++;
        else if (p[0] == '/' && p[1] == '/') {
            while (*x->p && *x->p != '\n') x->p++;
        } else if ((p[0] == '(' && p[1] == '*') || (p[0] == '/' && p[1] == '*')) {
            char close = p[0] == '(' ? ')' : '/';
            int line = x->line;
            x->p += 2;
            while (*x->p && !(x->p[0] == '*' && x->p[1] == close)) {
                if (*x->p == '\n') x->line++;
                x->p++;
            }
            if (!*x->p) return scl_fail(x, line, strdup("unterminated comment"));
            x->p += 2;
        } else if (*p == '{') {
            int line = x->line;
            char q = 0;
            x->p++;
            while (*x->p && (q || *x->p != '}')) {
                if (*x->p == '\n') x->line++;
                if (q && *x->p == q) q = 0;
                else if (!q && (*x->p == '\'' || *x->p == '"')) q = *x->p;
                x->p++;
            }
            if (!*x->p) return scl_fail(x, line, strdup("unterminated attribute { ... }"));
            x->p++;
        } else return true;
    }
}

static bool next(scl *x, tok *t) {
    memset(t, 0, sizeof *t);
    if (!skip_ws(x)) return false;
    t->line = x->line;
    const char *p = x->p;
    if (!*p) {
        t->kind = T_EOF;
        return true;
    }
    if (isalpha((unsigned char)*p) || *p == '_') {
        size_t n = 0;
        while (isalnum((unsigned char)*p) || *p == '_') {
            if (n == S7_NAME_MAX) return scl_fail(x, t->line, strdup("name too long"));
            t->text[n++] = *p++;
        }
        t->kind = T_ID;
    } else if (*p == '"') {
        size_t n = 0;
        p++;
        while (*p && *p != '"' && *p != '\n') {
            if (n == S7_NAME_MAX) return scl_fail(x, t->line, strdup("name too long"));
            t->text[n++] = *p++;
        }
        if (*p != '"') return scl_fail(x, t->line, strdup("unterminated \"name\""));
        p++;
        t->kind = T_QID;
    } else if (isdigit((unsigned char)*p) || (*p == '-' && isdigit((unsigned char)p[1]))) {
        bool neg = *p == '-';
        if (neg) p++;
        long v = 0;
        while (isdigit((unsigned char)*p)) {
            if (v > 1000000) return scl_fail(x, t->line, strdup("number too large"));
            v = v * 10 + (*p++ - '0');
        }
        while (*p == '.' && isdigit((unsigned char)p[1])) /* 0.1 (a version); not 0..3 */
            for (p++; isdigit((unsigned char)*p); p++) {}
        t->num = neg ? -v : v;
        t->kind = T_NUM;
    } else if ((p[0] == ':' && p[1] == '=') || (p[0] == '.' && p[1] == '.')) {
        t->text[0] = p[0], t->text[1] = p[1];
        p += 2;
        t->kind = T_PUNCT;
    } else if (strchr(":;[],=#.", *p)) {
        t->text[0] = *p++;
        t->kind = T_PUNCT;
    } else {
        return scl_fail(x, t->line, gw_printf("unexpected character '%c'", isprint((unsigned char)*p) ? *p : '?'));
    }
    x->p = p;
    return true;
}

static bool is_kw(const tok *t, const char *k) { return t->kind == T_ID && !strcasecmp(t->text, k); }
static bool is_p(const tok *t, const char *s) { return t->kind == T_PUNCT && !strcmp(t->text, s); }

static bool expect_p(scl *x, const char *s, const char *what) {
    tok t;
    if (!next(x, &t)) return false;
    if (is_p(&t, s)) return true;
    return scl_fail(x, t.line, gw_printf("expected %s", what));
}

/* An initial value after ":=", up to the ';' that ends the declaration. */
static bool skip_init(scl *x) {
    int depth = 0, line = x->line;
    char q = 0;
    for (; *x->p; x->p++) {
        char c = *x->p;
        if (c == '\n') x->line++;
        if (q) {
            if (c == q) q = 0;
        } else if (c == '\'' || c == '"') q = c;
        else if (c == '[' || c == '(') depth++;
        else if ((c == ']' || c == ')') && depth) depth--;
        else if (c == ';' && !depth) return true;
    }
    return scl_fail(x, line, strdup("initial value without ';'"));
}

static bool parse_members(scl *x, s7_struct *s, int depth);

/* The type after "name :". */
static bool parse_typespec(scl *x, s7_struct *s, s7_member *m, int depth) {
    tok t;
    if (!next(x, &t)) return false;
    if (depth > S7_MAX_DEPTH) return scl_fail(x, t.line, strdup("structs nested too deep"));
    if (is_kw(&t, "STRUCT")) {
        s7_struct *sub = s7i_new_struct(x->u, NULL, gw_printf("%s:%d", x->file, t.line));
        m->type = S7_UDT;
        m->sub = sub;
        return parse_members(x, sub, depth + 1);
    }
    if (is_kw(&t, "ARRAY")) {
        if (m->ndims) return scl_fail(x, t.line, strdup("an array of arrays: use Array[a..b, c..d]"));
        if (!expect_p(x, "[", "[ after Array")) return false;
        for (;;) {
            tok lo, hi, sep;
            if (!next(x, &lo)) return false;
            if (lo.kind != T_NUM)
                return scl_fail(x, lo.line, strdup("array bounds are numbers (a constant name is not supported)"));
            if (!expect_p(x, "..", "..")) return false;
            if (!next(x, &hi)) return false;
            if (hi.kind != T_NUM)
                return scl_fail(x, hi.line, strdup("array bounds are numbers (a constant name is not supported)"));
            if (hi.num < lo.num || hi.num - lo.num >= 65536)
                return scl_fail(x, hi.line, strdup("array bounds are numbers lo..hi with hi >= lo"));
            if (m->ndims == S7_MAX_DIMS) return scl_fail(x, hi.line, strdup("more than 6 array dimensions"));
            m->lo[m->ndims] = (int)lo.num;
            m->n[m->ndims] = (int)(hi.num - lo.num + 1);
            m->total *= m->n[m->ndims++];
            if (m->total > 65536 * 8) return scl_fail(x, hi.line, strdup("the array is too large"));
            if (!next(x, &sep)) return false;
            if (is_p(&sep, "]")) break;
            if (!is_p(&sep, ",")) return scl_fail(x, sep.line, strdup("expected , or ] in the array bounds"));
        }
        tok of;
        if (!next(x, &of)) return false;
        if (!is_kw(&of, "OF")) return scl_fail(x, of.line, strdup("expected OF after the array bounds"));
        return parse_typespec(x, s, m, depth);
    }
    if (t.kind == T_QID) {
        m->type = S7_UDT;
        m->ref = strdup(t.text);
        return true;
    }
    if (t.kind != T_ID) return scl_fail(x, t.line, strdup("expected a type"));
    int e = s7i_elementary(t.text);
    if (e == S7_STRING || e == S7_WSTRING) {
        m->type = (s7_type)e;
        long max = e == S7_STRING ? S7_MAX_STRING : S7_MAX_WSTRING;
        m->len = (int)max;
        const char *save = x->p;
        int sl = x->line;
        tok b;
        if (!next(x, &b)) return false;
        if (is_p(&b, "[")) {
            tok n;
            if (!next(x, &n)) return false;
            if (n.kind != T_NUM || n.num < 1 || n.num > max)
                return scl_fail(x, n.line, gw_printf("%s length is 1..%ld", t.text, max));
            m->len = (int)n.num;
            if (!expect_p(x, "]", "]")) return false;
        } else {
            x->p = save;
            x->line = sl;
        }
        return true;
    }
    if (e >= 0) {
        m->type = (s7_type)e;
        return true;
    }
    static const char *const UNSUPPORTED[] = {"ltime", "ltod", "ldt", "wchar", "timer", "any", "pointer", "variant",
                                              "block_db", "block_fb", "block_fc", "time_of_day_l", NULL};
    for (int i = 0; UNSUPPORTED[i]; i++)
        if (!strcasecmp(UNSUPPORTED[i], t.text))
            return scl_fail(x, t.line, gw_printf("type %s is not supported", t.text));
    m->type = S7_UDT;
    /* STEP 7 classic: UDT 17 */
    if (!strcasecmp(t.text, "UDT")) {
        const char *save = x->p;
        int sl = x->line;
        tok n;
        if (!next(x, &n)) return false;
        if (n.kind == T_NUM) {
            m->ref = gw_printf("UDT%ld", n.num);
            return true;
        }
        x->p = save;
        x->line = sl;
    }
    m->ref = strdup(t.text);
    return true;
}

/* Members up to END_STRUCT. */
static bool parse_members(scl *x, s7_struct *s, int depth) {
    for (;;) {
        tok t;
        if (!next(x, &t)) return false;
        if (is_kw(&t, "END_STRUCT")) return true;
        if (t.kind == T_EOF) return scl_fail(x, t.line, strdup("END_STRUCT missing"));
        if (t.kind != T_ID && t.kind != T_QID) return scl_fail(x, t.line, strdup("expected a member name"));
        char *e = NULL;
        s7_member *m = s7i_add_member(s, t.text, &e);
        if (!m) return scl_fail(x, t.line, e);
        if (!expect_p(x, ":", ": after the member name")) return false;
        if (!parse_typespec(x, s, m, depth)) return false;
        tok end;
        if (!next(x, &end)) return false;
        if (is_p(&end, ":=")) {
            if (!skip_init(x) || !next(x, &end)) return false;
        }
        if (!is_p(&end, ";")) return scl_fail(x, end.line, gw_printf("expected ; after member \"%s\"", m->name));
    }
}

static bool parse_type_decl(scl *x, int line) {
    tok t;
    if (!next(x, &t)) return false;
    char name[S7_NAME_MAX + 1];
    if (t.kind == T_QID) snprintf(name, sizeof name, "%s", t.text);
    else if (is_kw(&t, "UDT")) {
        tok n;
        if (!next(x, &n)) return false;
        if (n.kind != T_NUM) return scl_fail(x, n.line, strdup("expected UDT <number>"));
        snprintf(name, sizeof name, "UDT%ld", n.num);
    } else if (t.kind == T_ID) snprintf(name, sizeof name, "%s", t.text);
    else return scl_fail(x, t.line, strdup("expected the type name after TYPE"));
    /* header: TITLE, VERSION, AUTHOR, FAMILY, NAME, KNOW_HOW_PROTECT, ... up to STRUCT */
    for (;;) {
        if (!next(x, &t)) return false;
        if (is_kw(&t, "STRUCT")) break;
        if (t.kind == T_EOF || is_kw(&t, "END_TYPE"))
            return scl_fail(x, t.line, gw_printf("type \"%s\": expected STRUCT", name));
        if (is_kw(&t, "TITLE"))
            while (*x->p && *x->p != '\n') x->p++;
    }
    char *where = gw_printf("%s:%d", x->file, line);
    s7_struct *s = s7i_new_struct(x->u, name, where);
    char *e = NULL;
    if (!s7i_name_struct(x->u, s, &e)) {
        if (!x->err) x->err = e;
        else free(e);
        return false;
    }
    if (!parse_members(x, s, 0)) return false;
    for (;;) {
        if (!next(x, &t)) return false;
        if (is_kw(&t, "END_TYPE")) return true;
        if (!is_p(&t, ";")) return scl_fail(x, t.line, gw_printf("type \"%s\": expected END_TYPE", name));
    }
}

bool s7_udts_add_source(s7_udts *u, const char *text, const char *file, char **why) {
    *why = NULL;
    scl x = {.p = text, .file = file ? file : "source", .line = 1, .u = u};
    int types = 0;
    for (;;) {
        tok t;
        if (!next(&x, &t)) break;
        if (t.kind == T_EOF) {
            if (!types) scl_fail(&x, t.line, strdup("no TYPE ... END_TYPE declaration"));
            break;
        }
        if (!is_kw(&t, "TYPE")) {
            scl_fail(&x, t.line, gw_printf("expected TYPE (a UDT source), found \"%s\"", t.text));
            break;
        }
        if (!parse_type_decl(&x, t.line)) break;
        types++;
    }
    if (x.err) {
        *why = x.err;
        return false;
    }
    return true;
}

/* ---- from a connector's config ---- */

#define S7_MAX_SOURCE (4 << 20)

static char *read_text(const char *path, char **why) {
    FILE *f = fopen(path, "rb");
    if (!f) return s7i_fail(why, gw_printf("%s: %s", path, strerror(errno))), NULL;
    gw_sb sb = {0};
    char buf[8192];
    size_t n, total = 0;
    while ((n = fread(buf, 1, sizeof buf, f)) > 0) {
        total += n;
        if (total > S7_MAX_SOURCE) {
            fclose(f);
            gw_sb_free(&sb);
            return s7i_fail(why, gw_printf("%s: larger than 4 MiB", path)), NULL;
        }
        gw_sb_addn(&sb, buf, n);
    }
    fclose(f);
    char *s = gw_sb_take(&sb);
    if (strlen(s) != total) {
        free(s);
        return s7i_fail(why, gw_printf("%s: not a text file (or UTF-16: save it as UTF-8)", path)), NULL;
    }
    /* a UTF-8 byte order mark */
    if (!strncmp(s, "\xEF\xBB\xBF", 3)) memmove(s, s + 3, strlen(s + 3) + 1);
    return s;
}

s7_udts *s7_udts_load(const cJSON *config, char **why, char **where) {
    *why = NULL;
    *where = NULL;
    s7_udts *u = s7_udts_new();
    const cJSON *files = cJSON_GetObjectItem(config, "files"), *types = cJSON_GetObjectItem(config, "types");
    const cJSON *it;
    int i = 0;
    cJSON_ArrayForEach(it, files) {
        char *text = cJSON_IsString(it) ? read_text(it->valuestring, why) : (s7i_fail(why, strdup("expected a file path")), NULL);
        if (!text || !s7_udts_add_source(u, text, it->valuestring, why)) {
            free(text);
            *where = gw_printf("/udts/files/%d", i);
            s7_udts_free(u);
            return NULL;
        }
        free(text);
        i++;
    }
    cJSON_ArrayForEach(it, cJSON_GetObjectItem(config, "sources")) {
        char *file = gw_printf("sources/%s", it->string);
        bool ok = cJSON_IsString(it) ? s7_udts_add_source(u, it->valuestring, file, why)
                                     : s7i_fail(why, strdup("expected the source text"));
        if (ok && !s7_udts_declares(u, it->string))
            ok = s7i_fail(why, gw_printf("%s: the source does not declare TYPE \"%s\"", file, it->string));
        free(file);
        if (!ok) {
            *where = gw_printf("/udts/sources/%s", it->string);
            s7_udts_free(u);
            return NULL;
        }
    }
    cJSON_ArrayForEach(it, types) {
        if (!s7_udts_add_json(u, it->string, it, why)) {
            *where = gw_printf("/udts/types/%s", it->string);
            s7_udts_free(u);
            return NULL;
        }
    }
    if (!s7_udts_finish(u, why)) {
        *where = strdup("/udts");
        s7_udts_free(u);
        return NULL;
    }
    return u;
}
