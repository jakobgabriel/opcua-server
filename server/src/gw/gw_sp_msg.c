/* Sparkplug B payload messages; see gw_sp_msg.h. Field numbers are those of the Sparkplug B 3.0
 * specification (Payload, Payload.Metric, .PropertySet, .PropertyValue, .PropertySetList,
 * .DataSet, .DataSet.Row, .DataSet.DataSetValue, .Template). */
#include "gw_sp_msg.h"

#include <stdalign.h>
#include <stdlib.h>
#include <string.h>

#include "gw_sp_pb.h"

/* ---------------------------------------------------------------- arena */

struct gw_spm_block {
    gw_spm_block *next;
    size_t used, cap;
    alignas(16) unsigned char data[];
};

void *gw_spm_alloc(gw_spm_arena *a, size_t n) {
    n = (n + 15) & ~(size_t)15;
    if (!n) n = 16;
    gw_spm_block *b = a->head;
    if (!b || b->cap - b->used < n) {
        size_t cap = n > 8192 ? n : 8192;
        if (cap > SIZE_MAX - sizeof *b) return NULL;
        b = malloc(sizeof *b + cap);
        if (!b) return NULL;
        b->cap = cap;
        b->used = 0;
        b->next = a->head;
        a->head = b;
    }
    void *p = b->data + b->used;
    b->used += n;
    memset(p, 0, n);
    return p;
}

char *gw_spm_strn(gw_spm_arena *a, const void *s, size_t n) {
    if (n == SIZE_MAX) return NULL;
    char *d = gw_spm_alloc(a, n + 1);
    if (d && n) memcpy(d, s, n);
    return d;
}

char *gw_spm_str(gw_spm_arena *a, const char *s) { return gw_spm_strn(a, s ? s : "", s ? strlen(s) : 0); }

void gw_spm_arena_free(gw_spm_arena *a) {
    while (a->head) {
        gw_spm_block *n = a->head->next;
        free(a->head);
        a->head = n;
    }
}

/* ---------------------------------------------------------------- decoding */

typedef struct {
    gw_spm_arena *a;
} dec;

/* Room for the elements of repeated field `field`; *n is set to 0 for filling in. */
static void *room(dec *d, const gw_pb_field *msg, uint32_t field, bool packed, size_t size, size_t *n) {
    long count = gw_pb_count(msg->data, msg->len, field, packed);
    *n = 0;
    if (count < 0 || (size_t)count > SIZE_MAX / size) return NULL;
    return gw_spm_alloc(d->a, (size_t)count * size);
}

/* Value fields int..string sit at consecutive numbers: off 0 int, 1 long, 2 float, 3 double,
 * 4 bool, 5 string. */
static bool scalar(dec *d, gw_spm_value *v, uint32_t off, const gw_pb_field *f) {
    static const int KIND[6] = {GW_SPV_INT, GW_SPV_LONG, GW_SPV_FLOAT, GW_SPV_DOUBLE, GW_SPV_BOOL, GW_SPV_STRING};
    static const int WT[6] = {GW_PB_VARINT, GW_PB_VARINT, GW_PB_FIXED32, GW_PB_FIXED64, GW_PB_VARINT, GW_PB_LEN};
    if (off > 5) return false;
    if (f->wt != WT[off]) return true; /* the wrong wire type: an unknown field, skipped */
    v->kind = KIND[off];
    switch (off) {
    case 0: v->i = (uint32_t)f->v; return true;
    case 1: v->l = f->v; return true;
    case 2: {
        uint32_t bits = (uint32_t)f->v;
        memcpy(&v->f, &bits, 4);
        return true;
    }
    case 3: memcpy(&v->d, &f->v, 8); return true;
    case 4: v->b = f->v != 0; return true;
    default: return (v->s = gw_spm_strn(d->a, f->data, f->len)) != NULL;
    }
}

static bool want(const gw_pb_field *f, int wt) { return f->wt == wt; }

static bool metric(dec *d, const gw_pb_field *msg, gw_spm_metric *m, int depth);

static bool pset(dec *d, const gw_pb_field *msg, gw_spm_pset *ps, int depth);

static bool psetlist(dec *d, const gw_pb_field *msg, gw_spm_psetlist *pl, int depth) {
    if (depth > GW_SPM_MAX_DEPTH || !(pl->sets = room(d, msg, 1, false, sizeof *pl->sets, &pl->n))) return false;
    gw_pb_rd r = gw_pb_reader(msg->data, msg->len);
    gw_pb_field f;
    int rc;
    while ((rc = gw_pb_next(&r, &f)) > 0)
        if (f.field == 1 && want(&f, GW_PB_LEN) && !pset(d, &f, &pl->sets[pl->n++], depth + 1)) return false;
    return rc == 0;
}

static bool pvalue(dec *d, const gw_pb_field *msg, gw_spm_pvalue *pv, int depth) {
    if (depth > GW_SPM_MAX_DEPTH) return false;
    gw_pb_rd r = gw_pb_reader(msg->data, msg->len);
    gw_pb_field f;
    int rc;
    while ((rc = gw_pb_next(&r, &f)) > 0) {
        bool ok = true;
        switch (f.field) {
        case 1: if (want(&f, GW_PB_VARINT)) pv->has_type = true, pv->type = (uint32_t)f.v; break;
        case 2: if (want(&f, GW_PB_VARINT)) pv->is_null = f.v != 0; break;
        case 3: case 4: case 5: case 6: case 7: case 8: ok = scalar(d, &pv->v, f.field - 3, &f); break;
        case 9:
            if (!want(&f, GW_PB_LEN)) break;
            pv->v.kind = GW_SPV_PSET;
            ok = (pv->v.ps = gw_spm_alloc(d->a, sizeof *pv->v.ps)) && pset(d, &f, pv->v.ps, depth + 1);
            break;
        case 10:
            if (!want(&f, GW_PB_LEN)) break;
            pv->v.kind = GW_SPV_PSETLIST;
            ok = (pv->v.psl = gw_spm_alloc(d->a, sizeof *pv->v.psl)) && psetlist(d, &f, pv->v.psl, depth + 1);
            break;
        case 11: if (want(&f, GW_PB_LEN)) pv->v.kind = GW_SPV_NONE; break; /* extension */
        default: break;
        }
        if (!ok) return false;
    }
    return rc == 0;
}

static bool pset(dec *d, const gw_pb_field *msg, gw_spm_pset *ps, int depth) {
    if (depth > GW_SPM_MAX_DEPTH || !(ps->keys = room(d, msg, 1, false, sizeof *ps->keys, &ps->n_keys)) ||
        !(ps->values = room(d, msg, 2, false, sizeof *ps->values, &ps->n_values)))
        return false;
    gw_pb_rd r = gw_pb_reader(msg->data, msg->len);
    gw_pb_field f;
    int rc;
    while ((rc = gw_pb_next(&r, &f)) > 0) {
        bool ok = true;
        if (f.field == 1) ok = !want(&f, GW_PB_LEN) || (ps->keys[ps->n_keys++] = gw_spm_strn(d->a, f.data, f.len)) != NULL;
        else if (f.field == 2) ok = !want(&f, GW_PB_LEN) || pvalue(d, &f, &ps->values[ps->n_values++], depth + 1);
        if (!ok) return false;
    }
    return rc == 0;
}

static bool row(dec *d, const gw_pb_field *msg, gw_spm_row *rw, int depth) {
    if (depth > GW_SPM_MAX_DEPTH || !(rw->elements = room(d, msg, 1, false, sizeof *rw->elements, &rw->n))) return false;
    gw_pb_rd r = gw_pb_reader(msg->data, msg->len);
    gw_pb_field f;
    int rc;
    while ((rc = gw_pb_next(&r, &f)) > 0) {
        if (f.field != 1 || !want(&f, GW_PB_LEN)) continue;
        gw_spm_value *v = &rw->elements[rw->n++];
        gw_pb_rd er = gw_pb_reader(f.data, f.len);
        gw_pb_field e;
        int erc;
        while ((erc = gw_pb_next(&er, &e)) > 0) {
            if (e.field >= 1 && e.field <= 6) {
                if (!scalar(d, v, e.field - 1, &e)) return false;
            } else if (e.field == 7 && want(&e, GW_PB_LEN)) { /* extension */
                v->kind = GW_SPV_NONE;
            }
        }
        if (erc < 0) return false;
    }
    return rc == 0;
}

static bool dataset(dec *d, const gw_pb_field *msg, gw_spm_dataset *ds, int depth) {
    if (depth > GW_SPM_MAX_DEPTH || !(ds->columns = room(d, msg, 2, false, sizeof *ds->columns, &ds->n_columns)) ||
        !(ds->types = room(d, msg, 3, true, sizeof *ds->types, &ds->n_types)) ||
        !(ds->rows = room(d, msg, 4, false, sizeof *ds->rows, &ds->n_rows)))
        return false;
    gw_pb_rd r = gw_pb_reader(msg->data, msg->len);
    gw_pb_field f;
    int rc;
    while ((rc = gw_pb_next(&r, &f)) > 0) {
        bool ok = true;
        switch (f.field) {
        case 1: if (want(&f, GW_PB_VARINT)) ds->has_num_of_columns = true, ds->num_of_columns = f.v; break;
        case 2: ok = !want(&f, GW_PB_LEN) || (ds->columns[ds->n_columns++] = gw_spm_strn(d->a, f.data, f.len)) != NULL; break;
        case 3:
            if (f.wt == GW_PB_VARINT) {
                ds->types[ds->n_types++] = (uint32_t)f.v;
            } else if (f.wt == GW_PB_LEN) { /* packed */
                gw_pb_rd pr = gw_pb_reader(f.data, f.len);
                uint64_t v;
                while (pr.p < pr.end && (ok = gw_pb_varint(&pr, &v))) ds->types[ds->n_types++] = (uint32_t)v;
            }
            break;
        case 4: ok = !want(&f, GW_PB_LEN) || row(d, &f, &ds->rows[ds->n_rows++], depth + 1); break;
        default: break;
        }
        if (!ok) return false;
    }
    return rc == 0;
}

static bool template(dec *d, const gw_pb_field *msg, gw_spm_template *tp, int depth) {
    if (depth > GW_SPM_MAX_DEPTH || !(tp->metrics = room(d, msg, 2, false, sizeof *tp->metrics, &tp->n_metrics)))
        return false;
    gw_pb_rd r = gw_pb_reader(msg->data, msg->len);
    gw_pb_field f;
    int rc;
    while ((rc = gw_pb_next(&r, &f)) > 0) {
        bool ok = true;
        switch (f.field) {
        case 2: ok = !want(&f, GW_PB_LEN) || metric(d, &f, &tp->metrics[tp->n_metrics++], depth + 1); break;
        default: break;
        }
        if (!ok) return false;
    }
    return rc == 0;
}

static bool metric(dec *d, const gw_pb_field *msg, gw_spm_metric *m, int depth) {
    if (depth > GW_SPM_MAX_DEPTH) return false;
    gw_pb_rd r = gw_pb_reader(msg->data, msg->len);
    gw_pb_field f;
    int rc;
    while ((rc = gw_pb_next(&r, &f)) > 0) {
        bool ok = true, var = f.wt == GW_PB_VARINT, len = f.wt == GW_PB_LEN;
        gw_spm_value *v = &m->v;
        switch (f.field) {
        case 1: ok = !len || (m->name = gw_spm_strn(d->a, f.data, f.len)) != NULL; break;
        case 2: if (var) m->has_alias = true, m->alias = f.v; break;
        case 3: if (var) m->has_timestamp = true, m->timestamp = f.v; break;
        case 4: if (var) m->has_datatype = true, m->datatype = (uint32_t)f.v; break;
        case 5: if (var) m->is_historical = f.v != 0; break;
        case 6: if (var) m->is_transient = f.v != 0; break;
        case 7: if (var) m->is_null = f.v != 0; break;
        case 9:
            ok = !len || ((m->properties = gw_spm_alloc(d->a, sizeof *m->properties)) && pset(d, &f, m->properties, depth + 1));
            break;
        case 10: case 11: case 12: case 13: case 14: case 15: ok = scalar(d, v, f.field - 10, &f); break;
        case 16:
            if (!len) break;
            v->kind = GW_SPV_BYTES;
            v->bytes.len = f.len;
            ok = (v->bytes.data = (uint8_t *)gw_spm_strn(d->a, f.data, f.len)) != NULL;
            break;
        case 17:
            if (!len) break;
            v->kind = GW_SPV_DATASET;
            ok = (v->ds = gw_spm_alloc(d->a, sizeof *v->ds)) && dataset(d, &f, v->ds, depth + 1);
            break;
        case 18:
            if (!len) break;
            v->kind = GW_SPV_TEMPLATE;
            ok = (v->tp = gw_spm_alloc(d->a, sizeof *v->tp)) && template(d, &f, v->tp, depth + 1);
            break;
        case 19: if (len) v->kind = GW_SPV_NONE; break; /* extension */
        default: break;
        }
        if (!ok) return false;
    }
    return rc == 0;
}

bool gw_spm_unpack(gw_spm_arena *a, const void *data, size_t len, gw_spm_payload *p) {
    memset(p, 0, sizeof *p);
    dec d = {a};
    gw_pb_field msg = {.data = data, .len = data ? len : 0};
    if (!(p->metrics = room(&d, &msg, 2, false, sizeof *p->metrics, &p->n_metrics))) return false;
    gw_pb_rd r = gw_pb_reader(msg.data, msg.len);
    gw_pb_field f;
    int rc;
    while ((rc = gw_pb_next(&r, &f)) > 0) {
        bool ok = true;
        switch (f.field) {
        case 1: if (want(&f, GW_PB_VARINT)) p->has_timestamp = true, p->timestamp = f.v; break;
        case 2: ok = !want(&f, GW_PB_LEN) || metric(&d, &f, &p->metrics[p->n_metrics++], 1); break;
        case 3: if (want(&f, GW_PB_VARINT)) p->has_seq = true, p->seq = f.v; break;
        case 4: ok = !want(&f, GW_PB_LEN) || (p->uuid = gw_spm_strn(a, f.data, f.len)) != NULL; break;
        default: break;
        }
        if (!ok) return false;
    }
    return rc == 0;
}

int gw_spm_peek_seq(const void *data, size_t len) {
    gw_spm_arena a = {0};
    gw_spm_payload p;
    int seq = gw_spm_unpack(&a, data, len, &p) && p.has_seq ? (int)(p.seq % 256) : -1;
    gw_spm_arena_free(&a);
    return seq;
}

/* ---------------------------------------------------------------- encoding */

static void put_pset(gw_pb_wr *w, const gw_spm_pset *ps);

/* The scalars int..string at field numbers base..base+5; false for other kinds. */
static bool put_scalar(gw_pb_wr *w, const gw_spm_value *v, uint32_t base) {
    switch (v->kind) {
    case GW_SPV_INT: gw_pb_put_varint(w, base, v->i); return true;
    case GW_SPV_LONG: gw_pb_put_varint(w, base + 1, v->l); return true;
    case GW_SPV_FLOAT: {
        uint32_t bits;
        memcpy(&bits, &v->f, 4);
        gw_pb_put_fixed32(w, base + 2, bits);
        return true;
    }
    case GW_SPV_DOUBLE: {
        uint64_t bits;
        memcpy(&bits, &v->d, 8);
        gw_pb_put_fixed64(w, base + 3, bits);
        return true;
    }
    case GW_SPV_BOOL: gw_pb_put_varint(w, base + 4, v->b); return true;
    case GW_SPV_STRING: gw_pb_put_str(w, base + 5, v->s); return true;
    default: return false;
    }
}

static void put_pvalue(gw_pb_wr *w, const gw_spm_pvalue *pv) {
    if (pv->has_type) gw_pb_put_varint(w, 1, pv->type);
    if (pv->is_null) gw_pb_put_varint(w, 2, 1);
    if (put_scalar(w, &pv->v, 3)) return;
    size_t mark;
    if (pv->v.kind == GW_SPV_PSET && pv->v.ps) {
        mark = gw_pb_begin(w, 9);
        put_pset(w, pv->v.ps);
        gw_pb_end(w, mark);
    } else if (pv->v.kind == GW_SPV_PSETLIST && pv->v.psl) {
        mark = gw_pb_begin(w, 10);
        for (size_t i = 0; i < pv->v.psl->n; i++) {
            size_t m2 = gw_pb_begin(w, 1);
            put_pset(w, &pv->v.psl->sets[i]);
            gw_pb_end(w, m2);
        }
        gw_pb_end(w, mark);
    }
}

static void put_pset(gw_pb_wr *w, const gw_spm_pset *ps) {
    for (size_t i = 0; i < ps->n_keys; i++) gw_pb_put_str(w, 1, ps->keys[i]);
    for (size_t i = 0; i < ps->n_values; i++) {
        size_t mark = gw_pb_begin(w, 2);
        put_pvalue(w, &ps->values[i]);
        gw_pb_end(w, mark);
    }
}

static void put_dataset(gw_pb_wr *w, const gw_spm_dataset *ds) {
    if (ds->has_num_of_columns) gw_pb_put_varint(w, 1, ds->num_of_columns);
    for (size_t i = 0; i < ds->n_columns; i++) gw_pb_put_str(w, 2, ds->columns[i]);
    for (size_t i = 0; i < ds->n_types; i++) gw_pb_put_varint(w, 3, ds->types[i]);
    for (size_t r = 0; r < ds->n_rows; r++) {
        size_t mark = gw_pb_begin(w, 4);
        for (size_t c = 0; c < ds->rows[r].n; c++) {
            size_t m2 = gw_pb_begin(w, 1);
            put_scalar(w, &ds->rows[r].elements[c], 1);
            gw_pb_end(w, m2);
        }
        gw_pb_end(w, mark);
    }
}

static void put_metric(gw_pb_wr *w, const gw_spm_metric *m) {
    if (m->name) gw_pb_put_str(w, 1, m->name);
    if (m->has_alias) gw_pb_put_varint(w, 2, m->alias);
    if (m->has_timestamp) gw_pb_put_varint(w, 3, m->timestamp);
    if (m->has_datatype) gw_pb_put_varint(w, 4, m->datatype);
    if (m->is_historical) gw_pb_put_varint(w, 5, 1);
    if (m->is_transient) gw_pb_put_varint(w, 6, 1);
    if (m->is_null) gw_pb_put_varint(w, 7, 1);
    size_t mark;
    if (m->properties) {
        mark = gw_pb_begin(w, 9);
        put_pset(w, m->properties);
        gw_pb_end(w, mark);
    }
    if (put_scalar(w, &m->v, 10)) return;
    switch (m->v.kind) {
    case GW_SPV_BYTES: gw_pb_put_bytes(w, 16, m->v.bytes.data, m->v.bytes.len); break;
    case GW_SPV_DATASET:
        mark = gw_pb_begin(w, 17);
        put_dataset(w, m->v.ds);
        gw_pb_end(w, mark);
        break;
    case GW_SPV_TEMPLATE:
        mark = gw_pb_begin(w, 18);
        for (size_t i = 0; i < m->v.tp->n_metrics; i++) {
            size_t m2 = gw_pb_begin(w, 2);
            put_metric(w, &m->v.tp->metrics[i]);
            gw_pb_end(w, m2);
        }
        gw_pb_end(w, mark);
        break;
    default: break;
    }
}

uint8_t *gw_spm_pack(const gw_spm_payload *p, size_t *len) {
    gw_pb_wr w = {0};
    if (p->has_timestamp) gw_pb_put_varint(&w, 1, p->timestamp);
    for (size_t i = 0; i < p->n_metrics; i++) {
        size_t mark = gw_pb_begin(&w, 2);
        put_metric(&w, &p->metrics[i]);
        gw_pb_end(&w, mark);
    }
    if (p->has_seq) gw_pb_put_varint(&w, 3, p->seq);
    if (p->uuid) gw_pb_put_str(&w, 4, p->uuid);
    if (w.oom || !w.b) {
        if (!w.oom) { /* empty payload */
            *len = 0;
            return calloc(1, 1);
        }
        gw_pb_wr_free(&w);
        return NULL;
    }
    *len = w.n;
    return w.b;
}
