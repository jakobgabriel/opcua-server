#define _GNU_SOURCE
#include "srv_log.h"
#include "srv_simulators.h"
#include "srv_demo_nodes.h"

#include <open62541/server.h>
#include <open62541/types.h>

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

typedef struct {
    UA_NodeId node;
    SrvSimType type;
    const UA_DataType *dt;
    double min;
    double max;
    int period_ms;
    int interval_ms;
    uint64_t ticks;
    UA_UInt64 cb_id;
} SimState;

/* every running simulator, freed by srv_simulators_stop */
static SimState **g_sims;
static size_t g_nsims;

static const UA_DataType *datatype_of(const char *name) {
    if (!name || !strcmp(name, "double")) return &UA_TYPES[UA_TYPES_DOUBLE];
    if (!strcmp(name, "float")) return &UA_TYPES[UA_TYPES_FLOAT];
    if (!strcmp(name, "int16")) return &UA_TYPES[UA_TYPES_INT16];
    if (!strcmp(name, "int32")) return &UA_TYPES[UA_TYPES_INT32];
    if (!strcmp(name, "int64")) return &UA_TYPES[UA_TYPES_INT64];
    if (!strcmp(name, "uint16")) return &UA_TYPES[UA_TYPES_UINT16];
    if (!strcmp(name, "uint32")) return &UA_TYPES[UA_TYPES_UINT32];
    if (!strcmp(name, "boolean")) return &UA_TYPES[UA_TYPES_BOOLEAN];
    return &UA_TYPES[UA_TYPES_DOUBLE];
}

static double clampd(double v, double lo, double hi) { return v < lo ? lo : v > hi ? hi : v; }

/* `value` as the simulator's data type into `buf`, set on `v`. */
static void set_value(UA_Variant *v, const UA_DataType *dt, double value, double mid, uint64_t buf[1]) {
    switch (dt->typeKind) {
    case UA_DATATYPEKIND_FLOAT: *(float *)buf = (float)value; break;
    case UA_DATATYPEKIND_INT16: *(int16_t *)buf = (int16_t)clampd(llround(value), INT16_MIN, INT16_MAX); break;
    case UA_DATATYPEKIND_INT32: *(int32_t *)buf = (int32_t)clampd(llround(value), INT32_MIN, INT32_MAX); break;
    case UA_DATATYPEKIND_INT64: *(int64_t *)buf = (int64_t)llround(value); break;
    case UA_DATATYPEKIND_UINT16: *(uint16_t *)buf = (uint16_t)clampd(llround(value), 0, UINT16_MAX); break;
    case UA_DATATYPEKIND_UINT32: *(uint32_t *)buf = (uint32_t)clampd(llround(value), 0, UINT32_MAX); break;
    case UA_DATATYPEKIND_BOOLEAN: *(UA_Boolean *)buf = value >= mid; break;
    default: *(double *)buf = value; break;
    }
    UA_Variant_setScalar(v, buf, dt);
}

static void simulator_cb(UA_Server *server, void *data) {
    SimState *s = (SimState *)data;
    s->ticks++;
    double value = 0.0;
    double span = s->max - s->min;
    if (span <= 0.0) span = 1.0;
    double period = (s->period_ms > 0) ? (double)s->period_ms : 10000.0;
    double elapsed = (double)s->ticks * (double)s->interval_ms;
    double phase = fmod(elapsed, period) / period; /* 0..1 */

    switch (s->type) {
    case SRV_SIM_SINE: value = s->min + (span / 2.0) * (1.0 + sin(2.0 * M_PI * phase)); break;
    case SRV_SIM_RAMP: value = s->min + span * phase; break;
    case SRV_SIM_TRIANGLE: value = s->min + span * (phase < 0.5 ? 2.0 * phase : 2.0 - 2.0 * phase); break;
    case SRV_SIM_SQUARE: value = phase < 0.5 ? s->max : s->min; break;
    case SRV_SIM_COUNTER: value = s->min + (double)s->ticks; break;
    case SRV_SIM_RANDOM: value = s->min + ((double)rand() / (double)RAND_MAX) * span; break;
    case SRV_SIM_CONSTANT:
    default: value = s->min; break;
    }

    UA_Variant v;
    uint64_t buf[1];
    UA_Variant_init(&v);
    set_value(&v, s->dt, value, s->min + span / 2.0, buf);
    UA_Server_writeValue(server, s->node, v);
}

UA_StatusCode srv_folder_ensure(UA_Server *server, UA_UInt16 ns_idx, const char *path, UA_NodeId *out) {
    UA_NodeId parent = UA_NODEID_NUMERIC(0, UA_NS0ID_OBJECTSFOLDER);
    char *copy = strdup(path), *save = NULL;
    char *sofar = calloc(1, strlen(path) + 1);
    UA_StatusCode rc = UA_STATUSCODE_GOOD;
    for (char *seg = strtok_r(copy, "/", &save); seg; seg = strtok_r(NULL, "/", &save)) {
        if (*sofar) strcat(sofar, "/");
        strcat(sofar, seg);
        UA_NodeId id = UA_NODEID_STRING(ns_idx, sofar);
        UA_NodeClass nc = UA_NODECLASS_UNSPECIFIED;
        if (UA_Server_readNodeClass(server, id, &nc) != UA_STATUSCODE_GOOD) {
            UA_ObjectAttributes attr = UA_ObjectAttributes_default;
            attr.displayName = UA_LOCALIZEDTEXT("", seg);
            rc = UA_Server_addObjectNode(server, id, parent, UA_NODEID_NUMERIC(0, UA_NS0ID_ORGANIZES),
                                         UA_QUALIFIEDNAME(ns_idx, seg), UA_NODEID_NUMERIC(0, UA_NS0ID_FOLDERTYPE), attr,
                                         NULL, NULL);
            if (rc != UA_STATUSCODE_GOOD) break;
        }
        UA_NodeId_clear(&parent);
        UA_NodeId_copy(&id, &parent);
    }
    if (rc == UA_STATUSCODE_GOOD && out) UA_NodeId_copy(&parent, out);
    UA_NodeId_clear(&parent);
    free(copy);
    free(sofar);
    return rc;
}

UA_StatusCode srv_simulators_start(UA_Server *server, UA_UInt16 ns_idx, const SrvSimulator *sims, size_t sims_count) {
    for (size_t i = 0; i < sims_count; i++) {
        const SrvSimulator *src = &sims[i];
        if (!src->name) continue;
        const char *folder = src->folder && *src->folder ? src->folder : SRV_DEMO_FOLDER_NAME;
        UA_NodeId parent;
        UA_StatusCode rc = srv_folder_ensure(server, ns_idx, folder, &parent);
        if (rc != UA_STATUSCODE_GOOD) {
            srv_printf("srv_simulators: cannot create folder %s: %s\n", folder, UA_StatusCode_name(rc));
            continue;
        }
        char *id = NULL;
        if (src->node_id && *src->node_id) id = strdup(src->node_id);
        else if (!strcmp(folder, SRV_DEMO_FOLDER_NAME)) id = strdup(src->name);
        else if (asprintf(&id, "%s/%s", folder, src->name) < 0) id = NULL;

        const UA_DataType *dt = datatype_of(src->datatype);
        UA_VariableAttributes attr = UA_VariableAttributes_default;
        attr.displayName = UA_LOCALIZEDTEXT("", src->name);
        if (src->description) attr.description = UA_LOCALIZEDTEXT("", src->description);
        attr.dataType = dt->typeId;
        attr.valueRank = UA_VALUERANK_SCALAR;
        attr.accessLevel = UA_ACCESSLEVELMASK_READ | UA_ACCESSLEVELMASK_HISTORYREAD;
        attr.minimumSamplingInterval = src->interval_ms > 0 ? src->interval_ms : 100.0;
        uint64_t buf[1];
        set_value(&attr.value, dt, src->min, src->min + (src->max - src->min) / 2.0 + 1e-9, buf);

        SimState *st = calloc(1, sizeof *st);
        rc = UA_Server_addVariableNode(server, UA_NODEID_STRING(ns_idx, id ? id : src->name), parent,
                                       UA_NODEID_NUMERIC(0, UA_NS0ID_ORGANIZES), UA_QUALIFIEDNAME(ns_idx, src->name),
                                       UA_NODEID_NUMERIC(0, UA_NS0ID_BASEDATAVARIABLETYPE), attr, NULL, &st->node);
        UA_NodeId_clear(&parent);
        free(id);
        if (rc != UA_STATUSCODE_GOOD) {
            srv_printf("srv_simulators: failed to add variable %s: %s\n", src->name, UA_StatusCode_name(rc));
            free(st);
            continue;
        }
        st->type = src->type;
        st->dt = dt;
        st->min = src->min;
        st->max = src->max;
        st->period_ms = (src->period_ms > 0) ? src->period_ms : 10000;
        st->interval_ms = (src->interval_ms > 0) ? src->interval_ms : 500;
        rc = UA_Server_addRepeatedCallback(server, simulator_cb, st, (UA_Double)st->interval_ms, &st->cb_id);
        if (rc != UA_STATUSCODE_GOOD) {
            srv_printf("srv_simulators: addRepeatedCallback(%s) failed: %s\n", src->name, UA_StatusCode_name(rc));
            UA_NodeId_clear(&st->node);
            free(st);
            continue;
        }
        SimState **grown = realloc(g_sims, (g_nsims + 1) * sizeof *g_sims);
        if (grown) {
            g_sims = grown;
            g_sims[g_nsims++] = st;
        }
    }
    return UA_STATUSCODE_GOOD;
}

void srv_simulators_stop(UA_Server *server) {
    for (size_t i = 0; i < g_nsims; i++) {
        UA_Server_removeCallback(server, g_sims[i]->cb_id);
        UA_NodeId_clear(&g_sims[i]->node);
        free(g_sims[i]);
    }
    free(g_sims);
    g_sims = NULL;
    g_nsims = 0;
}
