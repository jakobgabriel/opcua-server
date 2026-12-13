#define _GNU_SOURCE
#include "gw_ua.h"

#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#include <open62541/plugin/historydatabase.h>

#include "gw_uaconv.h"
#include "gw_util.h"

#define ROOT_FOLDER "folder:"

/* ------------------------------------------------------------------ types */

typedef struct server_job {
    void (*fn)(UA_Server *, void *);
    void *arg;
    bool done;
    struct server_job *next;
} server_job;

typedef struct method {
    char *folder, *name, *key, *owner;
    UA_NodeId id;
    gw_method_fn fn;
    void *ctx;
    int ninputs;
    gw_datatype *in_types;
    gw_datatype *out_types;
    int noutputs;
    bool bound; /* an existing node (e.g. from a nodeset) the gateway implements; not deleted on removal */
    struct method *next;
} method;

struct gw_call {
    void *op; /* the server's async operation context */
    char *method_key;
    char *user;
};

struct gw_ua {
    gw_gateway *gw;
    UA_UInt64 tick_id;
    uint64_t flush_timer;
    /* server jobs (any thread -> server thread) */
    pthread_mutex_t mu;
    pthread_cond_t cv;
    server_job *jobs;
    /* gateway thread state */
    gw_map *folders;      /* created folder paths (a set) */
    gw_strv pending;      /* tag names with a value to write, in order; may repeat */
    gw_map *pending_set;  /* the names in pending still to write */
    method *methods;
    gw_map *fprops; /* folder path -> fprops* */
    bool started;
};

typedef struct {
    cJSON *want;  /* the registered properties */
    cJSON *shown; /* what the nodes hold; NULL: no nodes */
} fprops;

static UA_NodeId sid(gw_ua *ua, const char *s) { return UA_NODEID_STRING_ALLOC(ua->gw->ns, s); }

UA_NodeId gw_ua_folder_id(gw_ua *ua, const char *path) {
    char *s = gw_printf(ROOT_FOLDER "%s", path ? path : "");
    UA_NodeId id = sid(ua, s);
    free(s);
    return id;
}

UA_NodeId gw_ua_tag_id(gw_ua *ua, const char *name) { return sid(ua, name); }

/* ------------------------------------------------------------ server jobs */

/* Runs on the server thread every 10 ms: queued jobs and new method calls. */
static void drain_async(gw_ua *ua, UA_Server *server);

static void server_tick(UA_Server *server, void *data) {
    gw_ua *ua = data;
    pthread_mutex_lock(&ua->mu);
    server_job *jobs = ua->jobs;
    ua->jobs = NULL;
    pthread_mutex_unlock(&ua->mu);
    /* reverse to FIFO */
    server_job *fifo = NULL;
    while (jobs) {
        server_job *n = jobs->next;
        jobs->next = fifo;
        fifo = jobs;
        jobs = n;
    }
    while (fifo) {
        server_job *n = fifo->next;
        fifo->fn(server, fifo->arg);
        pthread_mutex_lock(&ua->mu);
        fifo->done = true;
        pthread_cond_broadcast(&ua->cv);
        pthread_mutex_unlock(&ua->mu);
        fifo = n;
    }
    drain_async(ua, server);
}

void gw_run_in_server(gw_gateway *gw, void (*fn)(UA_Server *, void *), void *arg) {
    gw_ua *ua = gw->ua;
    server_job job = {.fn = fn, .arg = arg};
    pthread_mutex_lock(&ua->mu);
    job.next = ua->jobs;
    ua->jobs = &job;
    while (!job.done && !gw->stopping) pthread_cond_wait(&ua->cv, &ua->mu);
    pthread_mutex_unlock(&ua->mu);
}

/* ------------------------------------------------------------- client writes */

typedef struct {
    gw_gateway *gw;
    char *name;
    cJSON *value;
    gw_quality quality;
    int64_t source_ts;
} client_write;

static void apply_client_write(void *arg) {
    client_write *w = arg;
    gw_tag *tag = gw_tags_find(w->gw->tags, w->name);
    if (tag) {
        cJSON *v = w->value;
        if (tag->dt.scalar == GW_DT_JSON) { /* json tags hold JSON text on the server */
            cJSON *parsed = cJSON_IsString(v) ? cJSON_Parse(v->valuestring) : NULL;
            if (parsed) {
                cJSON_Delete(v);
                v = parsed;
            }
        }
        gw_value rec;
        gw_value_init(&rec, v, w->quality);
        rec.source_ts = w->source_ts;
        rec.origin = strdup(GW_ORIGIN_OPCUA_CLIENT);
        gw_err err = {0};
        if (!gw_tags_write(w->gw->tags, w->name, &rec, &err))
            GW_WARN("OPC UA client wrote incompatible value to %s: %s", w->name, err.message);
        gw_err_clear(&err);
        gw_value_clear(&rec);
    } else {
        cJSON_Delete(w->value);
    }
    free(w->name);
    free(w);
}

static bool is_admin_session(const UA_NodeId *sessionId) {
    /* open62541's internal admin session: GUID ns0 with data1 = 1 */
    return !sessionId || (sessionId->namespaceIndex == 0 && sessionId->identifierType == UA_NODEIDTYPE_GUID &&
                          sessionId->identifier.guid.data1 == 1 && sessionId->identifier.guid.data2 == 0);
}

static void on_client_write(UA_Server *server, const UA_NodeId *sessionId, void *sessionContext,
                            const UA_NodeId *nodeId, void *nodeContext, const UA_NumericRange *range,
                            const UA_DataValue *data) {
    gw_ua *ua = nodeContext;
    if (is_admin_session(sessionId) || !ua || nodeId->identifierType != UA_NODEIDTYPE_STRING) return;
    if (!data->hasValue || !data->value.type) return;
    client_write *w = calloc(1, sizeof *w);
    w->gw = ua->gw;
    w->name = gw_bytes_str((const char *)nodeId->identifier.string.data, nodeId->identifier.string.length);
    w->value = gw_ua_jsonable(&data->value);
    w->quality = gw_ua_quality(data->hasStatus ? data->status : UA_STATUSCODE_GOOD);
    w->source_ts = data->hasSourceTimestamp ? gw_ua_ms(data->sourceTimestamp)
                   : data->hasServerTimestamp ? gw_ua_ms(data->serverTimestamp)
                                               : 0;
    gw_loop_post(ua->gw->loop, apply_client_write, w);
}

/* ------------------------------------------------------------- folder properties */

static void props_sync(gw_ua *ua, const char *path);
static void props_hide(gw_ua *ua, const char *path);

/* ------------------------------------------------------------- projection */

static UA_StatusCode ensure_folder(gw_ua *ua, const char *path, const char *display) {
    if (gw_map_has(ua->folders, path)) return UA_STATUSCODE_GOOD;
    UA_NodeId parent;
    const char *name;
    char *head = NULL;
    if (!*path) {
        parent = UA_NODEID_NUMERIC(0, UA_NS0ID_OBJECTSFOLDER);
        name = "Hub";
    } else {
        const char *slash = strrchr(path, '/');
        head = slash ? strndup(path, (size_t)(slash - path)) : strdup("");
        UA_StatusCode rc = ensure_folder(ua, head, NULL);
        if (rc != UA_STATUSCODE_GOOD) {
            free(head);
            return rc;
        }
        parent = gw_ua_folder_id(ua, head);
        name = display ? display : (slash ? slash + 1 : path);
    }
    UA_ObjectAttributes attr = UA_ObjectAttributes_default;
    attr.displayName = UA_LOCALIZEDTEXT("", (char *)name);
    UA_NodeId id = gw_ua_folder_id(ua, path);
    UA_StatusCode rc = UA_Server_addObjectNode(ua->gw->server, id, parent, UA_NODEID_NUMERIC(0, UA_NS0ID_ORGANIZES),
                                               UA_QUALIFIEDNAME(ua->gw->ns, (char *)name),
                                               UA_NODEID_NUMERIC(0, UA_NS0ID_FOLDERTYPE), attr, NULL, NULL);
    UA_NodeId_clear(&id);
    if (*path) UA_NodeId_clear(&parent);
    free(head);
    if (rc == UA_STATUSCODE_BADNODEIDEXISTS) rc = UA_STATUSCODE_GOOD;
    if (rc == UA_STATUSCODE_GOOD) {
        gw_map_set(ua->folders, path, ua);
        props_sync(ua, path);
    } else {
        GW_WARN("cannot create folder %s: %s", *path ? path : "Hub", UA_StatusCode_name(rc));
    }
    return rc;
}

static void add_property(gw_ua *ua, const gw_tag *tag, const char *name, const UA_Variant *value,
                         UA_UInt32 datatype) {
    UA_VariableAttributes attr = UA_VariableAttributes_default;
    attr.displayName = UA_LOCALIZEDTEXT("", (char *)name);
    attr.dataType = UA_NODEID_NUMERIC(0, datatype);
    attr.valueRank = UA_VALUERANK_SCALAR;
    attr.accessLevel = UA_ACCESSLEVELMASK_READ;
    attr.userAccessLevel = UA_ACCESSLEVELMASK_READ;
    attr.value = *value;
    char *ids = gw_printf("%s#%s", tag->name, name);
    UA_NodeId id = sid(ua, ids), parent = sid(ua, tag->name);
    UA_StatusCode rc = UA_Server_addVariableNode(ua->gw->server, id, parent, UA_NODEID_NUMERIC(0, UA_NS0ID_HASPROPERTY),
                                                 UA_QUALIFIEDNAME(0, (char *)name),
                                                 UA_NODEID_NUMERIC(0, UA_NS0ID_PROPERTYTYPE), attr, NULL, NULL);
    if (rc != UA_STATUSCODE_GOOD) GW_WARN("%s for %s: %s", name, tag->name, UA_StatusCode_name(rc));
    UA_NodeId_clear(&id);
    UA_NodeId_clear(&parent);
    free(ids);
}

static void delete_node(gw_ua *ua, const char *idstr) {
    UA_NodeId id = sid(ua, idstr);
    UA_Server_deleteNode(ua->gw->server, id, true);
    UA_NodeId_clear(&id);
}

static void mark_pending(gw_ua *ua, const char *name) {
    if (gw_map_has(ua->pending_set, name)) return;
    gw_map_set(ua->pending_set, name, ua);
    gw_strv_push(&ua->pending, name);
}

static void create_node(gw_ua *ua, gw_tag *tag) {
    gw_strv segs = gw_split(tag->name, '/', false);
    gw_sb parent = {0};
    for (size_t i = 0; i + 1 < segs.n; i++) {
        if (i) gw_sb_addc(&parent, '/');
        gw_sb_add(&parent, segs.v[i]);
        const cJSON *d = cJSON_GetArrayItem(tag->display_path, (int)i);
        ensure_folder(ua, parent.buf, cJSON_IsString(d) ? d->valuestring : NULL);
    }
    if (segs.n == 1) ensure_folder(ua, "", NULL);
    char *ppath = parent.buf ? gw_sb_take(&parent) : strdup("");
    const cJSON *dlast = cJSON_GetArrayItem(tag->display_path, (int)segs.n - 1);
    const char *display = cJSON_IsString(dlast) ? dlast->valuestring : segs.v[segs.n - 1];

    bool hist = ua->gw->cfg.historizing;
    UA_Byte rw = UA_ACCESSLEVELMASK_READ | UA_ACCESSLEVELMASK_WRITE;
    UA_Byte hbits = hist ? (UA_ACCESSLEVELMASK_HISTORYREAD | UA_ACCESSLEVELMASK_HISTORYWRITE) : 0;
    UA_VariableAttributes attr = UA_VariableAttributes_default;
    attr.displayName = UA_LOCALIZEDTEXT("", (char *)display);
    attr.description = UA_LOCALIZEDTEXT("", tag->description ? tag->description : "");
    attr.dataType = gw_ua_type_for(tag->dt.scalar)->typeId;
    attr.valueRank = tag->dt.array ? UA_VALUERANK_ONE_DIMENSION : UA_VALUERANK_SCALAR;
    UA_UInt32 any_length = 0; /* value rank 1 needs one array dimension; 0: any length */
    if (tag->dt.array) {
        attr.arrayDimensions = &any_length;
        attr.arrayDimensionsSize = 1;
    }
    attr.accessLevel = (tag->writable ? rw : UA_ACCESSLEVELMASK_READ) | hbits;
    attr.userAccessLevel = attr.accessLevel;
    attr.historizing = hist;
    attr.minimumSamplingInterval = 0;
    UA_Variant initial;
    UA_Variant_init(&initial);
    if (tag->cur.value && !cJSON_IsNull(tag->cur.value)) gw_ua_tag_variant(tag->cur.value, tag->dt, &initial);
    attr.value = initial;

    UA_NodeId id = sid(ua, tag->name), pid = gw_ua_folder_id(ua, ppath);
    UA_QualifiedName bn = UA_QUALIFIEDNAME(ua->gw->ns, (char *)display);
    UA_NodeId refType = UA_NODEID_NUMERIC(0, UA_NS0ID_ORGANIZES), typeDef = UA_NODEID_NUMERIC(0, UA_NS0ID_BASEDATAVARIABLETYPE);
    UA_StatusCode rc = UA_Server_addVariableNode(ua->gw->server, id, pid, refType, bn, typeDef, attr, ua, NULL);
    if (rc == UA_STATUSCODE_BADNODEIDEXISTS) {
        UA_Server_deleteNode(ua->gw->server, id, true);
        rc = UA_Server_addVariableNode(ua->gw->server, id, pid, refType, bn, typeDef, attr, ua, NULL);
    }
    UA_Variant_clear(&initial);
    if (rc != UA_STATUSCODE_GOOD) {
        GW_ERROR("cannot create node for tag %s: %s", tag->name, UA_StatusCode_name(rc));
    } else {
        UA_ValueCallback cb = {.onRead = NULL, .onWrite = on_client_write};
        UA_Server_setVariableNode_valueCallback(ua->gw->server, id, cb);
        if (tag->unit) {
            UA_EUInformation eu;
            UA_EUInformation_init(&eu);
            eu.displayName = UA_LOCALIZEDTEXT("", tag->unit);
            eu.description = UA_LOCALIZEDTEXT("", tag->unit);
            eu.namespaceUri = UA_STRING("http://www.opcfoundation.org/UA/units/un/cefact");
            eu.unitId = -1;
            UA_Variant v;
            UA_Variant_setScalar(&v, &eu, &UA_TYPES[UA_TYPES_EUINFORMATION]);
            add_property(ua, tag, "EngineeringUnits", &v, UA_NS0ID_EUINFORMATION);
        }
        if (tag->has_eu) {
            UA_Range r = {tag->eu_low, tag->eu_high};
            UA_Variant v;
            UA_Variant_setScalar(&v, &r, &UA_TYPES[UA_TYPES_RANGE]);
            add_property(ua, tag, "EURange", &v, UA_NS0ID_RANGE);
        }
        if ((tag->cur.value && !cJSON_IsNull(tag->cur.value)) || tag->cur.quality != GW_Q_GOOD) mark_pending(ua, tag->name);
    }
    UA_NodeId_clear(&id);
    UA_NodeId_clear(&pid);
    free(ppath);
    gw_strv_free(&segs);
}

static bool folder_in_use(gw_ua *ua, const char *path, const char *except) {
    size_t n = gw_tags_count(ua->gw->tags);
    size_t plen = strlen(path);
    for (size_t i = gw_tags_upper_bound(ua->gw->tags, NULL); i < n; i++) {
        const gw_tag *t = gw_tags_at(ua->gw->tags, i);
        if (!strncmp(t->name, path, plen) && t->name[plen] == '/' && strcmp(t->name, except)) return true;
    }
    for (method *m = ua->methods; m; m = m->next)
        if (!strcmp(m->folder, path) || (!strncmp(m->folder, path, plen) && m->folder[plen] == '/')) return true;
    return false;
}

static void remove_node(gw_ua *ua, gw_tag *tag) {
    gw_map_del(ua->pending_set, tag->name); /* its entry in pending is skipped */
    char *a = gw_printf("%s#EngineeringUnits", tag->name), *b = gw_printf("%s#EURange", tag->name);
    delete_node(ua, a);
    delete_node(ua, b);
    delete_node(ua, tag->name);
    free(a);
    free(b);
    char *path = strdup(tag->name);
    char *slash;
    while ((slash = strrchr(path, '/'))) {
        *slash = 0;
        if (folder_in_use(ua, path, tag->name)) break;
        props_hide(ua, path);
        char *fid = gw_printf(ROOT_FOLDER "%s", path);
        delete_node(ua, fid);
        free(fid);
        gw_map_del(ua->folders, path);
    }
    free(path);
}

/* A property value as a variant of its type; false when the value does not fit it. */
static bool prop_variant(const cJSON *v, UA_Variant *out, UA_UInt32 *type) {
    UA_Variant_init(out);
    const cJSON *val = v;
    const char *t = NULL;
    if (cJSON_IsObject(v)) {
        t = gw_json_str(v, "type", NULL);
        val = cJSON_GetObjectItem(v, "value");
        if (!t) return false;
    } else if (cJSON_IsString(v)) {
        t = "String";
    } else if (cJSON_IsBool(v)) {
        t = "Boolean";
    } else if (cJSON_IsNumber(v) || cJSON_IsNull(v)) {
        t = "Int64";
    } else {
        return false;
    }
    bool none = !val || cJSON_IsNull(val);
    if (!strcmp(t, "String")) {
        *type = UA_NS0ID_STRING;
        if (none) return true;
        if (!cJSON_IsString(val)) return false;
        UA_String s = UA_STRING(val->valuestring);
        return UA_Variant_setScalarCopy(out, &s, &UA_TYPES[UA_TYPES_STRING]) == UA_STATUSCODE_GOOD;
    }
    if (!strcmp(t, "Boolean")) {
        *type = UA_NS0ID_BOOLEAN;
        if (none) return true;
        if (!cJSON_IsBool(val)) return false;
        UA_Boolean b = cJSON_IsTrue(val);
        return UA_Variant_setScalarCopy(out, &b, &UA_TYPES[UA_TYPES_BOOLEAN]) == UA_STATUSCODE_GOOD;
    }
    if (!cJSON_IsNumber(val) && !none) return false;
    if (!strcmp(t, "Int64")) {
        *type = UA_NS0ID_INT64;
        if (none) return true;
        UA_Int64 i = (UA_Int64)val->valuedouble;
        return UA_Variant_setScalarCopy(out, &i, &UA_TYPES[UA_TYPES_INT64]) == UA_STATUSCODE_GOOD;
    }
    if (!strcmp(t, "Double")) {
        *type = UA_NS0ID_DOUBLE;
        if (none) return true;
        UA_Double d = val->valuedouble;
        return UA_Variant_setScalarCopy(out, &d, &UA_TYPES[UA_TYPES_DOUBLE]) == UA_STATUSCODE_GOOD;
    }
    if (!strcmp(t, "DateTime")) {
        *type = UA_NS0ID_DATETIME;
        if (none) return true;
        UA_DateTime d = gw_ua_datetime((int64_t)val->valuedouble);
        return UA_Variant_setScalarCopy(out, &d, &UA_TYPES[UA_TYPES_DATETIME]) == UA_STATUSCODE_GOOD;
    }
    return false;
}

static UA_NodeId prop_id(gw_ua *ua, const char *path, const char *name) {
    char *s = gw_printf(ROOT_FOLDER "%s#%s", path, name);
    UA_NodeId id = sid(ua, s);
    free(s);
    return id;
}

static void prop_add(gw_ua *ua, const char *path, const char *name, const cJSON *v) {
    UA_Variant value;
    UA_UInt32 type = UA_NS0ID_BASEDATATYPE;
    if (!prop_variant(v, &value, &type)) return;
    UA_VariableAttributes attr = UA_VariableAttributes_default;
    attr.displayName = UA_LOCALIZEDTEXT("", (char *)name);
    attr.dataType = UA_NODEID_NUMERIC(0, type);
    attr.valueRank = UA_VALUERANK_SCALAR;
    attr.accessLevel = UA_ACCESSLEVELMASK_READ;
    attr.userAccessLevel = UA_ACCESSLEVELMASK_READ;
    attr.value = value;
    UA_NodeId id = prop_id(ua, path, name), parent = gw_ua_folder_id(ua, path);
    UA_StatusCode rc = UA_Server_addVariableNode(ua->gw->server, id, parent, UA_NODEID_NUMERIC(0, UA_NS0ID_HASPROPERTY),
                                                 UA_QUALIFIEDNAME(ua->gw->ns, (char *)name),
                                                 UA_NODEID_NUMERIC(0, UA_NS0ID_PROPERTYTYPE), attr, NULL, NULL);
    if (rc != UA_STATUSCODE_GOOD) GW_WARN("property %s of folder %s: %s", name, path, UA_StatusCode_name(rc));
    UA_Variant_clear(&value);
    UA_NodeId_clear(&id);
    UA_NodeId_clear(&parent);
}

static void prop_write(gw_ua *ua, const char *path, const char *name, const cJSON *v) {
    UA_Variant value;
    UA_UInt32 type;
    if (!prop_variant(v, &value, &type)) return;
    UA_NodeId id = prop_id(ua, path, name);
    UA_StatusCode rc = UA_Server_writeValue(ua->gw->server, id, value);
    if (rc != UA_STATUSCODE_GOOD) GW_WARN("property %s of folder %s: %s", name, path, UA_StatusCode_name(rc));
    UA_Variant_clear(&value);
    UA_NodeId_clear(&id);
}

static void prop_delete(gw_ua *ua, const char *path, const char *name) {
    UA_NodeId id = prop_id(ua, path, name);
    UA_Server_deleteNode(ua->gw->server, id, true);
    UA_NodeId_clear(&id);
}

/* Bring the nodes of path's properties in line with what is registered (folder present). */
static void props_sync(gw_ua *ua, const char *path) {
    fprops *p = ua->fprops ? gw_map_get(ua->fprops, path) : NULL;
    if (!p || !ua->started) return;
    cJSON *shown = p->shown ? p->shown : cJSON_CreateObject();
    const cJSON *it;
    cJSON_ArrayForEach(it, shown) {
        if (!cJSON_GetObjectItem(p->want, it->string)) prop_delete(ua, path, it->string);
    }
    cJSON_ArrayForEach(it, p->want) {
        const cJSON *old = cJSON_GetObjectItem(shown, it->string);
        if (!old) prop_add(ua, path, it->string, it);
        else if (!cJSON_Compare(old, it, true)) prop_write(ua, path, it->string, it);
    }
    cJSON_Delete(shown);
    p->shown = cJSON_Duplicate(p->want, true);
}

/* The folder goes away: its property nodes too; the registration stays. */
static void props_hide(gw_ua *ua, const char *path) {
    fprops *p = ua->fprops ? gw_map_get(ua->fprops, path) : NULL;
    if (!p || !p->shown) return;
    const cJSON *it;
    cJSON_ArrayForEach(it, p->shown) prop_delete(ua, path, it->string);
    cJSON_Delete(p->shown);
    p->shown = NULL;
}

void gw_ua_set_folder_props(gw_ua *ua, const char *path, const cJSON *props) {
    if (!ua || !path) return;
    if (!ua->fprops) ua->fprops = gw_map_new();
    fprops *p = gw_map_get(ua->fprops, path);
    if (!props) {
        if (!p) return;
        props_hide(ua, path);
        gw_map_del(ua->fprops, path);
        cJSON_Delete(p->want);
        free(p);
        return;
    }
    if (!p) {
        p = calloc(1, sizeof *p);
        gw_map_set(ua->fprops, path, p);
    } else if (cJSON_Compare(p->want, props, true)) {
        return;
    }
    cJSON_Delete(p->want);
    p->want = cJSON_Duplicate(props, true);
    if (gw_map_has(ua->folders, path)) props_sync(ua, path);
}

static void on_created(void *ctx, gw_tag *tag) {
    gw_ua *ua = ctx;
    if (ua->started) create_node(ua, tag);
}

static void on_deleted(void *ctx, gw_tag *tag) {
    gw_ua *ua = ctx;
    if (ua->started) remove_node(ua, tag);
}

static void on_value(void *ctx, gw_tag *tag, const gw_value *rec) {
    gw_ua *ua = ctx;
    if (gw_str_eq(rec->origin, GW_ORIGIN_OPCUA_CLIENT)) return; /* the server already has it */
    mark_pending(ua, tag->name);
}

void gw_ua_flush(gw_ua *ua) {
    gw_strv batch = ua->pending;
    memset(&ua->pending, 0, sizeof ua->pending);
    for (size_t i = 0; i < batch.n; i++) {
        if (!gw_map_del(ua->pending_set, batch.v[i])) continue; /* deleted, or written already */
        gw_tag *tag = gw_tags_find(ua->gw->tags, batch.v[i]);
        if (!tag || !tag->cur.value || cJSON_IsNull(tag->cur.value)) continue; /* cannot write "no value" */
        UA_DataValue dv;
        UA_DataValue_init(&dv);
        if (!gw_ua_tag_variant(tag->cur.value, tag->dt, &dv.value)) continue;
        dv.hasValue = true;
        dv.status = gw_ua_status_for(&tag->cur);
        dv.hasStatus = dv.status != UA_STATUSCODE_GOOD;
        if (tag->cur.source_ts) {
            dv.sourceTimestamp = gw_ua_datetime(tag->cur.source_ts);
            dv.hasSourceTimestamp = true;
        }
        UA_NodeId id = sid(ua, tag->name);
        UA_StatusCode rc = UA_Server_writeDataValue(ua->gw->server, id, dv);
        if (rc != UA_STATUSCODE_GOOD) GW_WARN("write %s: %s", tag->name, UA_StatusCode_name(rc));
        UA_NodeId_clear(&id);
        UA_DataValue_clear(&dv);
    }
    gw_strv_free(&batch);
}

static void flush_tick(void *arg) { gw_ua_flush(arg); }

/* ---------------------------------------------------------------- methods */

static method *find_method(gw_ua *ua, const char *key) {
    for (method *m = ua->methods; m; m = m->next)
        if (!strcmp(m->key, key)) return m;
    return NULL;
}

static method *find_method_id(gw_ua *ua, const UA_NodeId *id) {
    for (method *m = ua->methods; m; m = m->next)
        if (UA_NodeId_equal(&m->id, id)) return m;
    return NULL;
}

static UA_Argument *arguments(const cJSON *spec, size_t *n, gw_datatype **types) {
    *n = (size_t)cJSON_GetArraySize(spec);
    *types = calloc(*n ? *n : 1, sizeof **types);
    if (!*n) return NULL;
    UA_Argument *args = UA_Array_new(*n, &UA_TYPES[UA_TYPES_ARGUMENT]);
    size_t i = 0;
    const cJSON *a;
    cJSON_ArrayForEach(a, spec) {
        const char *name = cJSON_GetStringValue(cJSON_GetArrayItem(a, 0));
        const char *dt = cJSON_GetStringValue(cJSON_GetArrayItem(a, 1));
        gw_datatype t = {GW_DT_STRING, false};
        if (dt) gw_datatype_parse(dt, &t);
        (*types)[i] = t;
        args[i].name = UA_STRING_ALLOC(name ? name : "arg");
        args[i].dataType = gw_ua_type_for(t.scalar)->typeId;
        args[i].valueRank = t.array ? UA_VALUERANK_ONE_DIMENSION : UA_VALUERANK_SCALAR;
        i++;
    }
    return args;
}

static void free_method(method *m) {
    free(m->folder);
    free(m->name);
    free(m->key);
    free(m->owner);
    free(m->in_types);
    free(m->out_types);
    UA_NodeId_clear(&m->id);
    free(m);
}

typedef struct {
    UA_NodeId id;
    bool on;
    UA_StatusCode rc;
} async_arg;

static void set_async(UA_Server *server, void *arg) {
    async_arg *a = arg;
    a->rc = UA_Server_setMethodNodeAsync(server, a->id, a->on);
}

bool gw_ua_add_method(gw_ua *ua, const gw_method_def *def, gw_err *err) {
    char *key = *def->folder ? gw_printf("%s/%s", def->folder, def->name) : strdup(def->name);
    method *old = find_method(ua, key);
    if (old) gw_ua_remove_method(ua, def->folder, def->name);
    method *m = calloc(1, sizeof *m);
    m->folder = strdup(def->folder);
    m->name = strdup(def->name);
    m->key = key;
    m->owner = strdup(def->owner ? def->owner : "");
    m->fn = def->fn;
    m->ctx = def->ctx;
    char *ids = gw_printf("method:%s", key);
    m->id = sid(ua, ids);
    free(ids);
    if (ensure_folder(ua, def->folder, NULL) != UA_STATUSCODE_GOOD) {
        free_method(m);
        return gw_fail(err, "opcua_error", 502, "cannot create folder %s", def->folder);
    }
    size_t nin, nout;
    UA_Argument *in = arguments(def->inputs, &nin, &m->in_types);
    UA_Argument *out = arguments(def->outputs, &nout, &m->out_types);
    m->ninputs = (int)nin;
    m->noutputs = (int)nout;
    UA_MethodAttributes attr = UA_MethodAttributes_default;
    attr.displayName = UA_LOCALIZEDTEXT("", (char *)def->name);
    attr.description = UA_LOCALIZEDTEXT("", (char *)(def->description ? def->description : ""));
    attr.executable = attr.userExecutable = true;
    UA_NodeId parent = gw_ua_folder_id(ua, def->folder);
    UA_StatusCode rc = UA_Server_addMethodNode(ua->gw->server, m->id, parent, UA_NODEID_NUMERIC(0, UA_NS0ID_HASCOMPONENT),
                                               UA_QUALIFIEDNAME(ua->gw->ns, (char *)def->name), attr, NULL, nin, in,
                                               nout, out, NULL, NULL);
    UA_NodeId_clear(&parent);
    UA_Array_delete(in, nin, &UA_TYPES[UA_TYPES_ARGUMENT]);
    UA_Array_delete(out, nout, &UA_TYPES[UA_TYPES_ARGUMENT]);
    if (rc != UA_STATUSCODE_GOOD) {
        free_method(m);
        return gw_fail(err, "opcua_error", 502, "cannot create method %s: %s", def->name, UA_StatusCode_name(rc));
    }
    /* marking a node async must happen on the server thread */
    async_arg a = {.id = m->id, .on = true};
    gw_run_in_server(ua->gw, set_async, &a);
    m->next = ua->methods;
    ua->methods = m;
    return true;
}

static void unlink_method(gw_ua *ua, method *m) {
    for (method **pp = &ua->methods; *pp; pp = &(*pp)->next)
        if (*pp == m) {
            *pp = m->next;
            return;
        }
}

static void delete_method(gw_ua *ua, method *m) {
    unlink_method(ua, m);
    UA_Server_deleteNode(ua->gw->server, m->id, true);
    /* remove the folder chain if it is now empty */
    char *path = strdup(m->folder);
    while (*path && !folder_in_use(ua, path, "")) {
        props_hide(ua, path);
        char *fid = gw_printf(ROOT_FOLDER "%s", path);
        delete_node(ua, fid);
        free(fid);
        gw_map_del(ua->folders, path);
        char *slash = strrchr(path, '/');
        if (!slash) break;
        *slash = 0;
    }
    free(path);
    free_method(m);
}

bool gw_ua_bind_method(gw_ua *ua, const UA_NodeId *node, const char *key, int noutputs, const gw_datatype *out_types,
                       gw_method_fn fn, void *ctx, gw_err *err) {
    gw_ua_unbind_method(ua, key);
    if (find_method_id(ua, node)) return gw_fail(err, "conflict", 409, "the method is already implemented by the gateway");
    method *m = calloc(1, sizeof *m);
    m->folder = strdup("");
    m->name = strdup(key);
    m->key = strdup(key);
    m->owner = strdup(key);
    m->bound = true;
    m->fn = fn;
    m->ctx = ctx;
    UA_NodeId_copy(node, &m->id);
    m->noutputs = noutputs;
    m->in_types = calloc(1, sizeof *m->in_types);
    m->out_types = calloc(noutputs > 0 ? (size_t)noutputs : 1, sizeof *m->out_types);
    if (noutputs > 0) memcpy(m->out_types, out_types, (size_t)noutputs * sizeof *out_types);
    async_arg a = {.id = m->id, .on = true};
    gw_run_in_server(ua->gw, set_async, &a);
    if (a.rc != UA_STATUSCODE_GOOD) {
        free_method(m);
        return gw_fail(err, "opcua_error", 502, "cannot take over the method: %s", UA_StatusCode_name(a.rc));
    }
    m->next = ua->methods;
    ua->methods = m;
    return true;
}

void gw_ua_unbind_method(gw_ua *ua, const char *key) {
    method *m = find_method(ua, key);
    if (!m || !m->bound) return;
    unlink_method(ua, m);
    /* back to the node's own (usually missing) implementation; fails quietly
     * when the node was deleted meanwhile */
    async_arg a = {.id = m->id, .on = false};
    gw_run_in_server(ua->gw, set_async, &a);
    free_method(m);
}

void gw_ua_remove_method(gw_ua *ua, const char *folder, const char *name) {
    char *key = *folder ? gw_printf("%s/%s", folder, name) : strdup(name);
    method *m = find_method(ua, key);
    free(key);
    if (m && !m->bound) delete_method(ua, m);
}

void gw_ua_remove_methods_of(gw_ua *ua, const char *owner) {
    method *m = ua->methods;
    while (m) {
        method *n = m->next;
        if (!strcmp(m->owner, owner) && !m->bound) delete_method(ua, m);
        m = n;
    }
}

typedef struct {
    gw_ua *ua;
    void *op;
    UA_NodeId method_id;
    cJSON *inputs;
    char *user;
} pending_call;

static void answer(UA_Server *server, void *op, UA_StatusCode code) {
    UA_AsyncOperationResponse resp;
    memset(&resp, 0, sizeof resp);
    resp.callMethodResult.statusCode = code;
    UA_Server_setAsyncOperationResult(server, &resp, op);
}

static void dispatch_call(void *arg) {
    pending_call *pc = arg;
    method *m = find_method_id(pc->ua, &pc->method_id);
    if (!m) {
        answer(pc->ua->gw->server, pc->op, UA_STATUSCODE_BADMETHODINVALID);
    } else {
        gw_call *call = calloc(1, sizeof *call);
        call->op = pc->op;
        call->method_key = strdup(m->key);
        call->user = pc->user;
        pc->user = NULL;
        m->fn(m->ctx, call, pc->inputs);
    }
    UA_NodeId_clear(&pc->method_id);
    cJSON_Delete(pc->inputs);
    free(pc->user);
    free(pc);
}

static void drain_async(gw_ua *ua, UA_Server *server) {
    UA_AsyncOperationType type;
    const UA_AsyncOperationRequest *req = NULL;
    void *op = NULL;
    UA_DateTime timeout = 0;
    while (UA_Server_getAsyncOperationNonBlocking(server, &type, &req, &op, &timeout)) {
        if (type != UA_ASYNCOPERATIONTYPE_CALL) continue;
        const UA_CallMethodRequest *cr = &req->callMethodRequest;
        pending_call *pc = calloc(1, sizeof *pc);
        pc->ua = ua;
        pc->op = op;
        UA_NodeId_copy(&cr->methodId, &pc->method_id);
        pc->inputs = cJSON_CreateArray();
        for (size_t i = 0; i < cr->inputArgumentsSize; i++)
            cJSON_AddItemToArray(pc->inputs, gw_ua_jsonable(&cr->inputArguments[i]));
        pc->user = NULL; /* the session is not part of the async request in 1.4 */
        gw_loop_post(ua->gw->loop, dispatch_call, pc);
    }
}

const char *gw_call_session_user(const gw_call *call) { return call->user; }

void gw_call_done(gw_ua *ua, gw_call *call, UA_StatusCode status, const cJSON *outputs) {
    method *m = find_method(ua, call->method_key);
    UA_AsyncOperationResponse resp;
    memset(&resp, 0, sizeof resp);
    resp.callMethodResult.statusCode = status;
    if (status == UA_STATUSCODE_GOOD && m && m->noutputs) {
        resp.callMethodResult.outputArguments = UA_Array_new((size_t)m->noutputs, &UA_TYPES[UA_TYPES_VARIANT]);
        resp.callMethodResult.outputArgumentsSize = (size_t)m->noutputs;
        for (int i = 0; i < m->noutputs; i++) {
            const cJSON *o = cJSON_GetArrayItem(outputs, i);
            cJSON *c = o ? gw_coerce(o, m->out_types[i], NULL) : NULL;
            if (c && !gw_ua_tag_variant(c, m->out_types[i], &resp.callMethodResult.outputArguments[i]))
                resp.callMethodResult.statusCode = UA_STATUSCODE_BADTYPEMISMATCH;
            cJSON_Delete(c);
        }
    }
    UA_Server_setAsyncOperationResult(ua->gw->server, &resp, call->op);
    UA_CallMethodResult_clear(&resp.callMethodResult);
    free(call->method_key);
    free(call->user);
    free(call);
}

/* ---------------------------------------------------------------- history */

typedef struct {
    gw_ua *ua;
    UA_NodeId id;
    gw_datatype dt;
    int64_t start, end;
    int limit;
    const gw_value *recs;
    size_t nrecs;
    cJSON *out;
    UA_StatusCode rc;
} hist_job;

static void history_read_job(UA_Server *server, void *arg) {
    hist_job *j = arg;
    UA_ServerConfig *cfg = UA_Server_getConfig(server);
    if (!cfg->historyDatabase.readRaw) {
        j->rc = UA_STATUSCODE_BADHISTORYOPERATIONUNSUPPORTED;
        return;
    }
    UA_ReadRawModifiedDetails details;
    UA_ReadRawModifiedDetails_init(&details);
    details.startTime = gw_ua_datetime(j->start);
    details.endTime = gw_ua_datetime(j->end);
    details.numValuesPerNode = (UA_UInt32)j->limit;
    details.returnBounds = false;
    UA_HistoryReadValueId rv;
    UA_HistoryReadValueId_init(&rv);
    rv.nodeId = j->id;
    UA_HistoryReadResponse resp;
    UA_HistoryReadResponse_init(&resp);
    resp.results = UA_HistoryReadResult_new();
    resp.resultsSize = 1;
    UA_HistoryData *data = UA_HistoryData_new();
    UA_HistoryData *datas[1] = {data};
    UA_RequestHeader rh;
    UA_RequestHeader_init(&rh);
    UA_NodeId admin = UA_NODEID_GUID(0, (UA_Guid){1, 0, 0, {0}});
    cfg->historyDatabase.readRaw(server, cfg->historyDatabase.context, &admin, NULL, &rh, &details,
                                 UA_TIMESTAMPSTORETURN_BOTH, false, 1, &rv, &resp, datas);
    j->rc = resp.results[0].statusCode;
    if (UA_StatusCode_isGood(j->rc)) {
        j->out = cJSON_CreateArray();
        for (size_t i = 0; i < data->dataValuesSize; i++) {
            const UA_DataValue *dv = &data->dataValues[i];
            if (!dv->hasValue || UA_Variant_isEmpty(&dv->value)) continue;
            gw_value v;
            gw_value_init(&v, gw_ua_tag_value(&dv->value, j->dt), gw_ua_quality(dv->hasStatus ? dv->status : 0));
            v.source_ts = dv->hasSourceTimestamp ? gw_ua_ms(dv->sourceTimestamp) : 0;
            v.server_ts = dv->hasServerTimestamp ? gw_ua_ms(dv->serverTimestamp) : v.source_ts;
            cJSON_AddItemToArray(j->out, gw_value_to_json(&v));
            gw_value_clear(&v);
        }
    }
    UA_HistoryData_delete(data);
    UA_HistoryReadResponse_clear(&resp);
}

bool gw_ua_history_read(gw_ua *ua, const gw_tag *tag, int64_t start, int64_t end, int limit, cJSON **out, gw_err *err) {
    if (!ua->gw->cfg.historizing)
        return gw_fail(err, "history_disabled", 409, "historizing is not enabled on the server");
    hist_job j = {.ua = ua, .dt = tag->dt, .start = start ? start : 1, .end = end ? end : gw_now_ms() + 86400000LL,
                  .limit = limit};
    j.id = sid(ua, tag->name);
    gw_run_in_server(ua->gw, history_read_job, &j);
    UA_NodeId_clear(&j.id);
    if (!UA_StatusCode_isGood(j.rc)) {
        cJSON_Delete(j.out);
        return gw_fail(err, "opcua_error", 502, "history read for %s: %s", tag->name, UA_StatusCode_name(j.rc));
    }
    *out = j.out;
    return true;
}

static void history_insert_job(UA_Server *server, void *arg) {
    hist_job *j = arg;
    UA_ServerConfig *cfg = UA_Server_getConfig(server);
    if (!cfg->historyDatabase.updateData) {
        j->rc = UA_STATUSCODE_BADHISTORYOPERATIONUNSUPPORTED;
        return;
    }
    UA_UpdateDataDetails details;
    UA_UpdateDataDetails_init(&details);
    details.nodeId = j->id;
    details.performInsertReplace = UA_PERFORMUPDATETYPE_UPDATE;
    details.updateValuesSize = j->nrecs;
    details.updateValues = UA_Array_new(j->nrecs, &UA_TYPES[UA_TYPES_DATAVALUE]);
    for (size_t i = 0; i < j->nrecs; i++) {
        UA_DataValue *dv = &details.updateValues[i];
        gw_ua_tag_variant(j->recs[i].value, j->dt, &dv->value);
        dv->hasValue = true;
        dv->status = gw_ua_status_for(&j->recs[i]);
        dv->hasStatus = true;
        dv->sourceTimestamp = gw_ua_datetime(j->recs[i].source_ts);
        dv->hasSourceTimestamp = true;
        dv->serverTimestamp = gw_ua_datetime(j->recs[i].server_ts ? j->recs[i].server_ts : j->recs[i].source_ts);
        dv->hasServerTimestamp = true;
    }
    UA_HistoryUpdateResult result;
    UA_HistoryUpdateResult_init(&result);
    UA_RequestHeader rh;
    UA_RequestHeader_init(&rh);
    UA_NodeId admin = UA_NODEID_GUID(0, (UA_Guid){1, 0, 0, {0}});
    cfg->historyDatabase.updateData(server, cfg->historyDatabase.context, &admin, NULL, &rh, &details, &result);
    j->rc = result.statusCode;
    UA_HistoryUpdateResult_clear(&result);
    details.nodeId = UA_NODEID_NULL; /* borrowed */
    UA_UpdateDataDetails_clear(&details);
}

bool gw_ua_history_insert(gw_ua *ua, const gw_tag *tag, const gw_value *recs, size_t n, gw_err *err) {
    if (!ua->gw->cfg.historizing)
        return gw_fail(err, "history_disabled", 409, "historizing is not enabled on the server");
    hist_job j = {.ua = ua, .dt = tag->dt, .recs = recs, .nrecs = n};
    j.id = sid(ua, tag->name);
    gw_run_in_server(ua->gw, history_insert_job, &j);
    UA_NodeId_clear(&j.id);
    if (!UA_StatusCode_isGood(j.rc))
        return gw_fail(err, "opcua_error", 502, "history insert for %s: %s", tag->name, UA_StatusCode_name(j.rc));
    return true;
}

/* -------------------------------------------------------------- lifecycle */

gw_ua *gw_ua_new(gw_gateway *gw) {
    gw_ua *ua = calloc(1, sizeof *ua);
    ua->folders = gw_map_new();
    ua->pending_set = gw_map_new();
    ua->gw = gw;
    pthread_mutex_init(&ua->mu, NULL);
    pthread_cond_init(&ua->cv, NULL);
    UA_Server_addRepeatedCallback(gw->server, server_tick, ua, 10, &ua->tick_id);
    UA_ServerConfig *cfg = UA_Server_getConfig(gw->server);
    cfg->asyncOperationTimeout = gw->cfg.method_timeout_ms > 0 ? gw->cfg.method_timeout_ms : 15000;
    gw_tag_listener l = {.ctx = ua, .created = on_created, .deleted = on_deleted, .value = on_value};
    gw_tags_add_listener(gw->tags, &l);
    return ua;
}

void gw_ua_start(gw_ua *ua) {
    ensure_folder(ua, "", NULL);
    ua->started = true;
    for (size_t i = 0; i < gw_tags_count(ua->gw->tags); i++) create_node(ua, gw_tags_at(ua->gw->tags, i));
    int ms = ua->gw->cfg.write_batch_ms > 0 ? ua->gw->cfg.write_batch_ms : 20;
    ua->flush_timer = gw_loop_timer(ua->gw->loop, ms, ms, flush_tick, ua, NULL);
}

void gw_ua_stop(gw_ua *ua) {
    gw_loop_cancel(ua->gw->loop, ua->flush_timer);
    ua->flush_timer = 0;
    if (ua->started) gw_ua_flush(ua);
}

void gw_ua_free(gw_ua *ua) {
    if (!ua) return;
    UA_Server_removeCallback(ua->gw->server, ua->tick_id);
    while (ua->methods) {
        method *n = ua->methods->next;
        free_method(ua->methods);
        ua->methods = n;
    }
    gw_map_free(ua->folders);
    gw_map_free(ua->pending_set);
    gw_strv_free(&ua->pending);
    if (ua->fprops) {
        const char *k;
        void *v;
        for (size_t i = 0; gw_map_next(ua->fprops, &i, &k, &v);) {
            fprops *p = v;
            cJSON_Delete(p->want);
            cJSON_Delete(p->shown);
            free(p);
        }
        gw_map_free(ua->fprops);
    }
    pthread_mutex_destroy(&ua->mu);
    pthread_cond_destroy(&ua->cv);
    free(ua);
}
