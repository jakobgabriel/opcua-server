#define _GNU_SOURCE
#include "gw_uaconv.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <open62541/types_generated_handling.h>
#include <open62541/util.h>

#include "gw_util.h"

int64_t gw_ua_ms(UA_DateTime t) { return t ? (t - UA_DATETIME_UNIX_EPOCH) / UA_DATETIME_MSEC : 0; }
UA_DateTime gw_ua_datetime(int64_t ms) { /* saturates instead of overflowing */
    if (ms < GW_TS_MIN) ms = GW_TS_MIN;
    if (ms > GW_TS_MAX) ms = GW_TS_MAX;
    return ms * UA_DATETIME_MSEC + UA_DATETIME_UNIX_EPOCH;
}

gw_quality gw_ua_quality(UA_StatusCode code) {
    if (UA_StatusCode_isGood(code)) return GW_Q_GOOD;
    if (UA_StatusCode_isUncertain(code)) return GW_Q_UNCERTAIN;
    return GW_Q_BAD;
}

const char *gw_ua_status_name(UA_StatusCode code) { return code == UA_STATUSCODE_GOOD ? NULL : UA_StatusCode_name(code); }

bool gw_ua_status_parse(const char *name, UA_StatusCode *code) {
    if (!name) return false;
    /* open62541 has no reverse lookup; scan the known range of codes by top 16 bits */
    static const UA_StatusCode severities[] = {0x00000000, 0x40000000, 0x80000000};
    for (int s = 0; s < 3; s++)
        for (UA_UInt32 sub = 0; sub < 0x200; sub++) {
            UA_StatusCode c = severities[s] | (sub << 16);
            const char *n = UA_StatusCode_name(c);
            if (n && strcmp(n, name) == 0) {
                *code = c;
                return true;
            }
        }
    return false;
}

UA_StatusCode gw_ua_status_for(const gw_value *v) {
    UA_StatusCode c;
    if (v->status_detail && gw_ua_status_parse(v->status_detail, &c) && gw_ua_quality(c) == v->quality) return c;
    return v->quality == GW_Q_GOOD ? UA_STATUSCODE_GOOD : v->quality == GW_Q_UNCERTAIN ? UA_STATUSCODE_UNCERTAIN
                                                                                       : UA_STATUSCODE_BAD;
}

const UA_DataType *gw_ua_type_for(gw_scalar s) {
    switch (s) {
    case GW_DT_BOOL: return &UA_TYPES[UA_TYPES_BOOLEAN];
    case GW_DT_INT8: return &UA_TYPES[UA_TYPES_SBYTE];
    case GW_DT_INT16: return &UA_TYPES[UA_TYPES_INT16];
    case GW_DT_INT32: return &UA_TYPES[UA_TYPES_INT32];
    case GW_DT_INT64: return &UA_TYPES[UA_TYPES_INT64];
    case GW_DT_UINT8: return &UA_TYPES[UA_TYPES_BYTE];
    case GW_DT_UINT16: return &UA_TYPES[UA_TYPES_UINT16];
    case GW_DT_UINT32: return &UA_TYPES[UA_TYPES_UINT32];
    case GW_DT_UINT64: return &UA_TYPES[UA_TYPES_UINT64];
    case GW_DT_FLOAT: return &UA_TYPES[UA_TYPES_FLOAT];
    case GW_DT_DOUBLE: return &UA_TYPES[UA_TYPES_DOUBLE];
    case GW_DT_DATETIME: return &UA_TYPES[UA_TYPES_DATETIME];
    case GW_DT_GUID: return &UA_TYPES[UA_TYPES_GUID];
    case GW_DT_BYTES: return &UA_TYPES[UA_TYPES_BYTESTRING];
    case GW_DT_STRING:
    case GW_DT_JSON:
    default: return &UA_TYPES[UA_TYPES_STRING];
    }
}

static char *ua_string_dup(const UA_String *s) { return gw_bytes_str((const char *)s->data, s->length); }

char *gw_ua_nodeid_str(const UA_NodeId *id) {
    UA_String out = UA_STRING_NULL;
    UA_NodeId_print(id, &out);
    char *s = ua_string_dup(&out);
    UA_String_clear(&out);
    return s;
}

bool gw_ua_nodeid_parse(const char *s, UA_NodeId *out) {
    UA_NodeId_init(out);
    return s && UA_NodeId_parse(out, UA_STRING((char *)s)) == UA_STATUSCODE_GOOD;
}

static cJSON *guid_json(const UA_Guid *g) {
    char buf[40];
    snprintf(buf, sizeof buf, "%08x-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x", g->data1, g->data2, g->data3,
             g->data4[0], g->data4[1], g->data4[2], g->data4[3], g->data4[4], g->data4[5], g->data4[6], g->data4[7]);
    return cJSON_CreateString(buf);
}

cJSON *gw_ua_jsonable_data(const void *p, const UA_DataType *t) {
    if (!p || !t) return cJSON_CreateNull();
    switch (t->typeKind) {
    case UA_DATATYPEKIND_BOOLEAN: return cJSON_CreateBool(*(const UA_Boolean *)p);
    case UA_DATATYPEKIND_SBYTE: return cJSON_CreateNumber(*(const UA_SByte *)p);
    case UA_DATATYPEKIND_BYTE: return cJSON_CreateNumber(*(const UA_Byte *)p);
    case UA_DATATYPEKIND_INT16: return cJSON_CreateNumber(*(const UA_Int16 *)p);
    case UA_DATATYPEKIND_UINT16: return cJSON_CreateNumber(*(const UA_UInt16 *)p);
    case UA_DATATYPEKIND_INT32: return cJSON_CreateNumber(*(const UA_Int32 *)p);
    case UA_DATATYPEKIND_UINT32: return cJSON_CreateNumber(*(const UA_UInt32 *)p);
    case UA_DATATYPEKIND_INT64: return cJSON_CreateNumber((double)*(const UA_Int64 *)p);
    case UA_DATATYPEKIND_UINT64: return cJSON_CreateNumber((double)*(const UA_UInt64 *)p);
    case UA_DATATYPEKIND_FLOAT: return gw_json_float(*(const UA_Float *)p);
    case UA_DATATYPEKIND_DOUBLE: return gw_json_float(*(const UA_Double *)p);
    case UA_DATATYPEKIND_ENUM: return cJSON_CreateNumber(*(const UA_Int32 *)p);
    case UA_DATATYPEKIND_STRING:
    case UA_DATATYPEKIND_XMLELEMENT: {
        char *s = ua_string_dup((const UA_String *)p);
        cJSON *o = cJSON_CreateString(s);
        free(s);
        return o;
    }
    case UA_DATATYPEKIND_BYTESTRING: {
        const UA_ByteString *b = p;
        char *s = gw_base64_encode(b->data, b->length, false);
        cJSON *o = cJSON_CreateString(s);
        free(s);
        return o;
    }
    case UA_DATATYPEKIND_DATETIME: {
        char buf[32];
        return cJSON_CreateString(gw_ts_format(gw_ua_ms(*(const UA_DateTime *)p), buf));
    }
    case UA_DATATYPEKIND_GUID: return guid_json(p);
    case UA_DATATYPEKIND_LOCALIZEDTEXT: {
        char *s = ua_string_dup(&((const UA_LocalizedText *)p)->text);
        cJSON *o = cJSON_CreateString(s);
        free(s);
        return o;
    }
    case UA_DATATYPEKIND_QUALIFIEDNAME: {
        const UA_QualifiedName *q = p;
        char *s = gw_printf("%u:%.*s", q->namespaceIndex, (int)q->name.length, (const char *)q->name.data);
        cJSON *o = cJSON_CreateString(s);
        free(s);
        return o;
    }
    case UA_DATATYPEKIND_NODEID: {
        char *s = gw_ua_nodeid_str(p);
        cJSON *o = cJSON_CreateString(s);
        free(s);
        return o;
    }
    case UA_DATATYPEKIND_EXPANDEDNODEID: {
        UA_String out = UA_STRING_NULL;
        UA_ExpandedNodeId_print(p, &out);
        char *s = ua_string_dup(&out);
        UA_String_clear(&out);
        cJSON *o = cJSON_CreateString(s);
        free(s);
        return o;
    }
    case UA_DATATYPEKIND_STATUSCODE: return cJSON_CreateString(UA_StatusCode_name(*(const UA_StatusCode *)p));
    case UA_DATATYPEKIND_VARIANT: return gw_ua_jsonable(p);
    case UA_DATATYPEKIND_DATAVALUE: return gw_ua_jsonable(&((const UA_DataValue *)p)->value);
    case UA_DATATYPEKIND_EXTENSIONOBJECT: {
        const UA_ExtensionObject *e = p;
        if (e->encoding >= UA_EXTENSIONOBJECT_DECODED) return gw_ua_jsonable_data(e->content.decoded.data, e->content.decoded.type);
        if (e->encoding == UA_EXTENSIONOBJECT_ENCODED_NOBODY) return cJSON_CreateNull();
        return gw_ua_jsonable_data(&e->content.encoded.body, &UA_TYPES[UA_TYPES_BYTESTRING]);
    }
    default: {
        /* structures: field by field */
        if (t->typeKind == UA_DATATYPEKIND_STRUCTURE || t->typeKind == UA_DATATYPEKIND_OPTSTRUCT) {
            cJSON *o = cJSON_CreateObject();
            uintptr_t ptr = (uintptr_t)p;
            for (size_t i = 0; i < t->membersSize; i++) {
                const UA_DataTypeMember *m = &t->members[i];
                ptr += m->padding;
                if (m->isOptional && !m->isArray) {
                    const void *inner = *(void *const *)ptr;
                    cJSON_AddItemToObject(o, m->memberName ? m->memberName : "?",
                                          inner ? gw_ua_jsonable_data(inner, m->memberType) : cJSON_CreateNull());
                    ptr += sizeof(void *);
                } else if (m->isArray) {
                    size_t n = *(const size_t *)ptr;
                    ptr += sizeof(size_t);
                    const char *arr = *(const char *const *)ptr;
                    cJSON *a = cJSON_CreateArray();
                    for (size_t k = 0; k < n && arr; k++)
                        cJSON_AddItemToArray(a, gw_ua_jsonable_data(arr + k * m->memberType->memSize, m->memberType));
                    cJSON_AddItemToObject(o, m->memberName ? m->memberName : "?", a);
                    ptr += sizeof(void *);
                } else {
                    cJSON_AddItemToObject(o, m->memberName ? m->memberName : "?",
                                          gw_ua_jsonable_data((const void *)ptr, m->memberType));
                    ptr += m->memberType->memSize;
                }
            }
            return o;
        }
        return cJSON_CreateString(t->typeName ? t->typeName : "?");
    }
    }
}

cJSON *gw_ua_jsonable(const UA_Variant *v) {
    if (!v || !v->type) return cJSON_CreateNull();
    if (UA_Variant_isScalar(v)) return gw_ua_jsonable_data(v->data, v->type);
    cJSON *a = cJSON_CreateArray();
    for (size_t i = 0; i < v->arrayLength; i++)
        cJSON_AddItemToArray(a, gw_ua_jsonable_data((const char *)v->data + i * v->type->memSize, v->type));
    return a;
}

static bool num_of(const cJSON *v, double *d) {
    if (cJSON_IsNumber(v)) {
        *d = v->valuedouble;
        return true;
    }
    if (cJSON_IsBool(v)) {
        *d = cJSON_IsTrue(v);
        return true;
    }
    if (cJSON_IsString(v)) {
        char *end;
        *d = strtod(v->valuestring, &end);
        return end != v->valuestring && *end == 0;
    }
    return false;
}

/* Fill one scalar of `type` at p from JSON. */
static bool scalar_from_json(const cJSON *v, const UA_DataType *t, void *p) {
    double d;
    switch (t->typeKind) {
    case UA_DATATYPEKIND_BOOLEAN:
        if (cJSON_IsString(v)) {
            if (!strcasecmp(v->valuestring, "true") || !strcmp(v->valuestring, "1")) *(UA_Boolean *)p = true;
            else if (!strcasecmp(v->valuestring, "false") || !strcmp(v->valuestring, "0")) *(UA_Boolean *)p = false;
            else return false;
            return true;
        }
        if (cJSON_IsBool(v)) *(UA_Boolean *)p = cJSON_IsTrue(v);
        else if (cJSON_IsNumber(v)) *(UA_Boolean *)p = v->valuedouble != 0;
        else return false;
        return true;
    case UA_DATATYPEKIND_SBYTE:
    case UA_DATATYPEKIND_BYTE:
    case UA_DATATYPEKIND_INT16:
    case UA_DATATYPEKIND_UINT16:
    case UA_DATATYPEKIND_INT32:
    case UA_DATATYPEKIND_UINT32:
    case UA_DATATYPEKIND_INT64:
    case UA_DATATYPEKIND_UINT64:
    case UA_DATATYPEKIND_ENUM:
        if (!num_of(v, &d) || !isfinite(d) || d != floor(d)) return false;
        switch (t->typeKind) {
        case UA_DATATYPEKIND_SBYTE: if (d < -128 || d > 127) return false; *(UA_SByte *)p = (UA_SByte)d; break;
        case UA_DATATYPEKIND_BYTE: if (d < 0 || d > 255) return false; *(UA_Byte *)p = (UA_Byte)d; break;
        case UA_DATATYPEKIND_INT16: if (d < -32768 || d > 32767) return false; *(UA_Int16 *)p = (UA_Int16)d; break;
        case UA_DATATYPEKIND_UINT16: if (d < 0 || d > 65535) return false; *(UA_UInt16 *)p = (UA_UInt16)d; break;
        case UA_DATATYPEKIND_INT32:
        case UA_DATATYPEKIND_ENUM:
            if (d < -2147483648.0 || d > 2147483647.0) return false;
            *(UA_Int32 *)p = (UA_Int32)d;
            break;
        case UA_DATATYPEKIND_UINT32: if (d < 0 || d > 4294967295.0) return false; *(UA_UInt32 *)p = (UA_UInt32)d; break;
        case UA_DATATYPEKIND_INT64:
            if (d < -9223372036854775808.0 || d >= 9223372036854775808.0) return false;
            *(UA_Int64 *)p = (UA_Int64)d;
            break;
        default:
            if (d < 0 || d >= 18446744073709551616.0) return false;
            *(UA_UInt64 *)p = (UA_UInt64)d;
        }
        return true;
    case UA_DATATYPEKIND_FLOAT:
        if (!num_of(v, &d) || cJSON_IsBool(v)) return false;
        *(UA_Float *)p = (UA_Float)d;
        return true;
    case UA_DATATYPEKIND_DOUBLE:
        if (!num_of(v, &d) || cJSON_IsBool(v)) return false;
        *(UA_Double *)p = d;
        return true;
    case UA_DATATYPEKIND_STRING:
    case UA_DATATYPEKIND_XMLELEMENT: {
        if (cJSON_IsString(v)) *(UA_String *)p = UA_STRING_ALLOC(v->valuestring);
        else {
            char *s = gw_json_print(v);
            *(UA_String *)p = UA_STRING_ALLOC(s);
            free(s);
        }
        return true;
    }
    case UA_DATATYPEKIND_LOCALIZEDTEXT: {
        char *s = cJSON_IsString(v) ? strdup(v->valuestring) : gw_json_print(v);
        *(UA_LocalizedText *)p = UA_LOCALIZEDTEXT_ALLOC("", s);
        free(s);
        return true;
    }
    case UA_DATATYPEKIND_DATETIME: {
        int64_t ms;
        if (!gw_ts_parse(v, &ms)) return false;
        *(UA_DateTime *)p = gw_ua_datetime(ms);
        return true;
    }
    case UA_DATATYPEKIND_GUID: {
        if (!cJSON_IsString(v) || !gw_is_uuid(v->valuestring)) return false;
        char buf[37];
        gw_uuid_lower(v->valuestring, buf);
        return UA_Guid_parse((UA_Guid *)p, UA_STRING(buf)) == UA_STATUSCODE_GOOD;
    }
    case UA_DATATYPEKIND_BYTESTRING: {
        if (!cJSON_IsString(v)) return false;
        size_t n;
        uint8_t *b = gw_base64_decode(v->valuestring, &n, false);
        if (!b) return false;
        UA_ByteString *bs = p;
        UA_ByteString_init(bs);
        if (n) UA_ByteString_allocBuffer(bs, n);
        memcpy(bs->data, b, n);
        free(b);
        return true;
    }
    case UA_DATATYPEKIND_NODEID:
        return cJSON_IsString(v) && gw_ua_nodeid_parse(v->valuestring, p);
    case UA_DATATYPEKIND_QUALIFIEDNAME: {
        if (!cJSON_IsString(v)) return false;
        const char *s = v->valuestring, *colon = strchr(s, ':');
        UA_UInt16 ns = 0;
        if (colon && colon > s && strspn(s, "0123456789") == (size_t)(colon - s)) {
            ns = (UA_UInt16)atoi(s);
            s = colon + 1;
        }
        *(UA_QualifiedName *)p = UA_QUALIFIEDNAME_ALLOC(ns, s);
        return true;
    }
    case UA_DATATYPEKIND_VARIANT: {
        /* infer */
        UA_Variant *out = p;
        UA_Variant_init(out);
        const UA_DataType *it = cJSON_IsBool(v) ? &UA_TYPES[UA_TYPES_BOOLEAN]
                                : gw_json_is_int(v) ? &UA_TYPES[UA_TYPES_INT64]
                                : cJSON_IsNumber(v) ? &UA_TYPES[UA_TYPES_DOUBLE]
                                                    : &UA_TYPES[UA_TYPES_STRING];
        if (cJSON_IsNull(v)) return true;
        return gw_ua_variant_from_json(v, it, out, NULL);
    }
    default:
        return false;
    }
}

bool gw_ua_variant_from_json(const cJSON *v, const UA_DataType *type, UA_Variant *out, char **errmsg) {
    UA_Variant_init(out);
    if (!v || cJSON_IsNull(v)) return true;
    if (cJSON_IsArray(v)) {
        size_t n = (size_t)cJSON_GetArraySize(v);
        void *arr = UA_Array_new(n, type);
        size_t i = 0;
        const cJSON *it;
        cJSON_ArrayForEach(it, v) {
            if (!scalar_from_json(it, type, (char *)arr + i * type->memSize)) {
                UA_Array_delete(arr, n, type);
                if (errmsg) {
                    char *r = gw_json_print(it);
                    *errmsg = gw_printf("value %.40s does not fit OPC UA type %s", r, type->typeName);
                    free(r);
                }
                return false;
            }
            i++;
        }
        UA_Variant_setArray(out, arr, n, type);
        return true;
    }
    void *p = UA_new(type);
    if (!scalar_from_json(v, type, p)) {
        UA_delete(p, type);
        if (errmsg) {
            char *r = gw_json_print(v);
            *errmsg = gw_printf("value %.40s does not fit OPC UA type %s", r, type->typeName);
            free(r);
        }
        return false;
    }
    UA_Variant_setScalar(out, p, type);
    return true;
}

bool gw_ua_tag_variant(const cJSON *value, gw_datatype dt, UA_Variant *out) {
    UA_Variant_init(out);
    if (!value || cJSON_IsNull(value)) return true;
    const UA_DataType *t = gw_ua_type_for(dt.scalar);
    if (dt.scalar == GW_DT_JSON) {
        /* json values are stored as their JSON text */
        if (dt.array && cJSON_IsArray(value)) {
            size_t n = (size_t)cJSON_GetArraySize(value);
            UA_String *arr = UA_Array_new(n, t);
            size_t i = 0;
            const cJSON *it;
            cJSON_ArrayForEach(it, value) {
                char *s = gw_json_print(it);
                arr[i++] = UA_STRING_ALLOC(s);
                free(s);
            }
            UA_Variant_setArray(out, arr, n, t);
            return true;
        }
        char *s = gw_json_print(value);
        UA_String str = UA_STRING(s);
        UA_Variant_setScalarCopy(out, &str, t);
        free(s);
        return true;
    }
    return gw_ua_variant_from_json(value, t, out, NULL);
}

cJSON *gw_ua_tag_value(const UA_Variant *v, gw_datatype dt) {
    cJSON *j = gw_ua_jsonable(v);
    if (dt.scalar == GW_DT_JSON) {
        /* parse the JSON text back */
        if (cJSON_IsString(j)) {
            cJSON *p = cJSON_Parse(j->valuestring);
            if (p) {
                cJSON_Delete(j);
                return p;
            }
        } else if (cJSON_IsArray(j)) {
            cJSON *it;
            cJSON_ArrayForEach(it, j) {
                if (!cJSON_IsString(it)) continue;
                cJSON *p = cJSON_Parse(it->valuestring);
                if (p) cJSON_ReplaceItemViaPointer(j, it, p), it = p;
            }
        }
    }
    return j;
}
