/* Sparkplug B 3.0 codec; see gw_sp_codec.h. The payload messages are our own protobuf
 * encoding (gw_sp_msg.c, gw_sp_pb.c); values and properties are converted in gw_sp_value.c. */
#define _GNU_SOURCE
#include "gw_sp_codec.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gw_sp_msg.h"
#include "gw_sp_value.h"
#include "gw_util.h"

/* ---------------------------------------------------------------- datatypes */

static const char *const NAMES[GW_SP__COUNT] = {
    "Unknown",     "Int8",        "Int16",        "Int32",        "Int64",       "UInt8",       "UInt16",
    "UInt32",      "UInt64",      "Float",        "Double",       "Boolean",     "String",      "DateTime",
    "Text",        "UUID",        "DataSet",      "Bytes",        "File",        "Template",    "PropertySet",
    "PropertySetList", "Int8Array", "Int16Array", "Int32Array",   "Int64Array",  "UInt8Array",  "UInt16Array",
    "UInt32Array", "UInt64Array", "FloatArray",   "DoubleArray",  "BooleanArray", "StringArray", "DateTimeArray",
};

static const char *const TAG_TYPES[GW_SP__COUNT] = {
    [GW_SP_INT8] = "int8",           [GW_SP_INT16] = "int16",           [GW_SP_INT32] = "int32",
    [GW_SP_INT64] = "int64",         [GW_SP_UINT8] = "uint8",           [GW_SP_UINT16] = "uint16",
    [GW_SP_UINT32] = "uint32",       [GW_SP_UINT64] = "uint64",         [GW_SP_FLOAT] = "float",
    [GW_SP_DOUBLE] = "double",       [GW_SP_BOOLEAN] = "bool",          [GW_SP_STRING] = "string",
    [GW_SP_TEXT] = "string",         [GW_SP_DATETIME] = "datetime",     [GW_SP_UUID] = "guid",
    [GW_SP_BYTES] = "bytes",         [GW_SP_DATASET] = "json",          [GW_SP_TEMPLATE] = "json",
    [GW_SP_INT8ARRAY] = "int8[]",    [GW_SP_INT16ARRAY] = "int16[]",    [GW_SP_INT32ARRAY] = "int32[]",
    [GW_SP_INT64ARRAY] = "int64[]",  [GW_SP_UINT8ARRAY] = "uint8[]",    [GW_SP_UINT16ARRAY] = "uint16[]",
    [GW_SP_UINT32ARRAY] = "uint32[]", [GW_SP_UINT64ARRAY] = "uint64[]", [GW_SP_FLOATARRAY] = "float[]",
    [GW_SP_DOUBLEARRAY] = "double[]", [GW_SP_BOOLEANARRAY] = "bool[]",  [GW_SP_STRINGARRAY] = "string[]",
    [GW_SP_DATETIMEARRAY] = "datetime[]",
};

const char *gw_sp_type_name(int code) { return code >= 0 && code < GW_SP__COUNT ? NAMES[code] : "Unknown"; }

int gw_sp_type_code(const char *name) {
    for (int i = 0; i < GW_SP__COUNT; i++)
        if (name && !strcmp(NAMES[i], name)) return i;
    return -1;
}

const char *gw_sp_tag_datatype(int code) { return code >= 0 && code < GW_SP__COUNT ? TAG_TYPES[code] : NULL; }

bool gw_sp_unsupported(int code) {
    return code == GW_SP_UNKNOWN || code == GW_SP_FILE || code == GW_SP_PROPERTYSET || code == GW_SP_PROPERTYSETLIST ||
           code < 0 || code >= GW_SP__COUNT;
}

int gw_sp_type_for_tag(gw_datatype dt, bool *lossy) {
    static const int SCALAR[GW_DT__COUNT] = {
        [GW_DT_BOOL] = GW_SP_BOOLEAN,   [GW_DT_INT8] = GW_SP_INT8,     [GW_DT_INT16] = GW_SP_INT16,
        [GW_DT_INT32] = GW_SP_INT32,    [GW_DT_INT64] = GW_SP_INT64,   [GW_DT_UINT8] = GW_SP_UINT8,
        [GW_DT_UINT16] = GW_SP_UINT16,  [GW_DT_UINT32] = GW_SP_UINT32, [GW_DT_UINT64] = GW_SP_UINT64,
        [GW_DT_FLOAT] = GW_SP_FLOAT,    [GW_DT_DOUBLE] = GW_SP_DOUBLE, [GW_DT_STRING] = GW_SP_STRING,
        [GW_DT_DATETIME] = GW_SP_DATETIME, [GW_DT_GUID] = GW_SP_UUID,  [GW_DT_BYTES] = GW_SP_BYTES,
    };
    static const int ARRAY[GW_DT__COUNT] = {
        [GW_DT_BOOL] = GW_SP_BOOLEANARRAY,  [GW_DT_INT8] = GW_SP_INT8ARRAY,     [GW_DT_INT16] = GW_SP_INT16ARRAY,
        [GW_DT_INT32] = GW_SP_INT32ARRAY,   [GW_DT_INT64] = GW_SP_INT64ARRAY,   [GW_DT_UINT8] = GW_SP_UINT8ARRAY,
        [GW_DT_UINT16] = GW_SP_UINT16ARRAY, [GW_DT_UINT32] = GW_SP_UINT32ARRAY, [GW_DT_UINT64] = GW_SP_UINT64ARRAY,
        [GW_DT_FLOAT] = GW_SP_FLOATARRAY,   [GW_DT_DOUBLE] = GW_SP_DOUBLEARRAY, [GW_DT_STRING] = GW_SP_STRINGARRAY,
        [GW_DT_DATETIME] = GW_SP_DATETIMEARRAY,
    };
    int code = dt.scalar < GW_DT__COUNT ? (dt.array ? ARRAY : SCALAR)[dt.scalar] : 0;
    if (lossy) *lossy = code == 0;
    return code ? code : GW_SP_STRING;
}

const char *gw_sp_check_id(const char *id) {
    if (!id || !*id) return "must not be empty";
    if (strpbrk(id, "/+#")) return "must not contain '/', '+' or '#'";
    return NULL;
}

gw_quality gw_sp_quality(const cJSON *props, const char *prop_name) {
    const cJSON *q = cJSON_GetObjectItem(props, prop_name ? prop_name : "Quality");
    if (!q || cJSON_IsNull(q)) return GW_Q_GOOD;
    if (cJSON_IsNumber(q) && q->valuedouble == 192) return GW_Q_GOOD;
    if (cJSON_IsNumber(q) && q->valuedouble == 500) return GW_Q_UNCERTAIN;
    return GW_Q_BAD;
}

int gw_sp_quality_code(gw_quality q) { return q == GW_Q_GOOD ? 192 : q == GW_Q_UNCERTAIN ? 500 : 0; }

void gw_sp_metric_record(const gw_sp_metric *m, const char *quality_prop, gw_value *out) {
    if (m->is_null) gw_value_init(out, NULL, GW_Q_UNCERTAIN);
    else gw_value_init(out, cJSON_Duplicate(m->value, true), gw_sp_quality(m->properties, quality_prop));
    out->source_ts = m->ts;
}

/* ---------------------------------------------------------------- payloads */

bool gw_sp_decode(const void *data, size_t len, gw_sp_type_lookup lookup, void *ctx, gw_sp_payload *out) {
    memset(out, 0, sizeof *out);
    out->seq = -1;
    gw_spm_arena a = {0};
    gw_spm_payload p;
    if (!gw_spm_unpack(&a, data, len, &p)) {
        gw_spm_arena_free(&a);
        return false;
    }
    out->ts = p.has_timestamp && p.timestamp <= (uint64_t)GW_TS_MAX ? (int64_t)p.timestamp : 0;
    out->seq = p.has_seq ? (int)(p.seq % 256) : -1;
    out->uuid = p.uuid ? strdup(p.uuid) : NULL;
    out->n = p.n_metrics;
    out->m = calloc(out->n ? out->n : 1, sizeof *out->m);
    for (size_t i = 0; i < p.n_metrics; i++) {
        const gw_spm_metric *m = &p.metrics[i];
        gw_sp_metric *mv = &out->m[i];
        mv->name = m->name ? strdup(m->name) : NULL;
        mv->has_alias = m->has_alias;
        mv->alias = m->alias;
        mv->datatype = m->has_datatype ? (int)m->datatype : lookup ? lookup(ctx, m->name, m->has_alias, m->alias) : -1;
        mv->properties = gw_spv_props_json(m->properties);
        mv->is_null = m->is_null;
        mv->is_historical = m->is_historical;
        mv->is_transient = m->is_transient;
        mv->value = mv->datatype < 0 || gw_sp_unsupported(mv->datatype) ? cJSON_CreateNull() : gw_spv_decode(m, mv->datatype);
        mv->ts = m->has_timestamp && m->timestamp <= (uint64_t)GW_TS_MAX ? (int64_t)m->timestamp : out->ts;
    }
    gw_spm_arena_free(&a);
    return true;
}

int gw_sp_peek_seq(const void *data, size_t len) { return gw_spm_peek_seq(data, len); }

void gw_sp_payload_clear(gw_sp_payload *p) {
    for (size_t i = 0; i < p->n; i++) {
        free(p->m[i].name);
        cJSON_Delete(p->m[i].value);
        cJSON_Delete(p->m[i].properties);
    }
    free(p->m);
    free(p->uuid);
    memset(p, 0, sizeof *p);
}

uint8_t *gw_sp_encode(const gw_sp_out *metrics, size_t n, int seq, int64_t ts, size_t *len, char **why) {
    gw_spm_arena a = {0};
    gw_spm_payload p = {.has_timestamp = true, .timestamp = (uint64_t)(ts ? ts : gw_now_ms())};
    if (seq >= 0) p.has_seq = true, p.seq = (uint64_t)seq;
    p.n_metrics = n;
    p.metrics = n <= SIZE_MAX / sizeof *p.metrics ? gw_spm_alloc(&a, n * sizeof *p.metrics) : NULL;
    if (!p.metrics) abort();
    for (size_t i = 0; i < n; i++) {
        const gw_sp_out *om = &metrics[i];
        gw_spm_metric *m = &p.metrics[i];
        if (om->name && !(m->name = gw_spm_str(&a, om->name))) abort();
        if (om->has_alias) m->has_alias = true, m->alias = om->alias;
        if (om->ts) m->has_timestamp = true, m->timestamp = (uint64_t)om->ts;
        char *w = NULL;
        if (!gw_spv_encode(&a, m, om->datatype, om->value, &w)) {
            *why = gw_printf("metric %s: %s", om->name ? om->name : "(alias)", w);
            free(w);
            gw_spm_arena_free(&a);
            return NULL;
        }
        if (om->without_type) m->has_datatype = false;
        if (om->historical) m->is_historical = true;
        if (cJSON_GetArraySize(om->properties)) m->properties = gw_spv_props_encode(&a, om->properties);
    }
    uint8_t *buf = gw_spm_pack(&p, len);
    gw_spm_arena_free(&a);
    if (!buf) *why = strdup("out of memory");
    return buf;
}

/* ---------------------------------------------------------------- topics */

static const char *const MESSAGE_TYPES[] = {"NBIRTH", "NDEATH", "DBIRTH", "DDEATH", "NDATA", "DDATA", "NCMD", "DCMD"};

bool gw_sp_parse_topic(const char *topic, gw_sp_topic *out) {
    memset(out, 0, sizeof *out);
    gw_strv p = gw_split(topic, '/', false);
    bool ok = false;
    if (p.n >= 3 && !strcmp(p.v[0], GW_SP_NAMESPACE)) {
        if (!strcmp(p.v[1], "STATE") && p.n == 3) {
            strcpy(out->type, "STATE");
            out->host_id = strdup(p.v[2]);
            ok = true;
        } else if (p.n == 4 || p.n == 5) {
            bool known = false;
            for (size_t i = 0; i < sizeof MESSAGE_TYPES / sizeof *MESSAGE_TYPES; i++)
                known = known || !strcmp(p.v[2], MESSAGE_TYPES[i]);
            bool device = p.n == 5;
            if (known && (p.v[2][0] == 'D') == device) {
                snprintf(out->type, sizeof out->type, "%s", p.v[2]);
                out->group = strdup(p.v[1]);
                out->node = strdup(p.v[3]);
                out->device = device ? strdup(p.v[4]) : NULL;
                ok = true;
            }
        }
    }
    gw_strv_free(&p);
    return ok;
}

void gw_sp_topic_clear(gw_sp_topic *t) {
    free(t->group);
    free(t->node);
    free(t->device);
    free(t->host_id);
    memset(t, 0, sizeof *t);
}

char *gw_sp_topic_str(const char *type, const char *group, const char *node, const char *device) {
    return device ? gw_printf("%s/%s/%s/%s/%s", GW_SP_NAMESPACE, group, type, node, device)
                  : gw_printf("%s/%s/%s/%s", GW_SP_NAMESPACE, group, type, node);
}

char *gw_sp_state_topic(const char *host_id) { return gw_printf("%s/STATE/%s", GW_SP_NAMESPACE, host_id); }

char *gw_sp_state_payload(bool online, int64_t ts) {
    return gw_printf("{\"online\": %s, \"timestamp\": %lld}", online ? "true" : "false", (long long)(ts ? ts : gw_now_ms()));
}
