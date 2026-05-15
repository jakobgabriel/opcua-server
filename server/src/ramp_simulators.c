#include "ramp_simulators.h"
#include "ramp_demo_nodes.h"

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
    RampSimType type;
    double min;
    double max;
    int period_ms;
    uint64_t ticks;
} SimState;

#define RAMP_MAX_SIMULATORS 64

static SimState g_states[RAMP_MAX_SIMULATORS];
static size_t g_state_count = 0;

static void simulator_cb(UA_Server *server, void *data) {
    SimState *s = (SimState *)data;
    s->ticks++;
    double value = 0.0;
    double span = s->max - s->min;
    if (span <= 0.0) span = 1.0;

    switch (s->type) {
        case RAMP_SIM_SINE: {
            double period = (s->period_ms > 0) ? (double)s->period_ms : 10000.0;
            double t = ((double)s->ticks * 1000.0) / period;
            value = s->min + (span / 2.0) * (1.0 + sin(2.0 * M_PI * t));
            break;
        }
        case RAMP_SIM_RAMP: {
            double period = (s->period_ms > 0) ? (double)s->period_ms : 10000.0;
            double t = fmod((double)s->ticks * 1000.0, period) / period;
            value = s->min + span * t;
            break;
        }
        case RAMP_SIM_COUNTER:
            value = s->min + (double)s->ticks;
            break;
        case RAMP_SIM_RANDOM:
            value = s->min + ((double)rand() / (double)RAND_MAX) * span;
            break;
        case RAMP_SIM_CONSTANT:
        default:
            value = s->min;
            break;
    }

    UA_Variant v;
    UA_Variant_init(&v);
    UA_Variant_setScalar(&v, &value, &UA_TYPES[UA_TYPES_DOUBLE]);
    UA_Server_writeValue(server, s->node, v);
}

UA_StatusCode ramp_simulators_start(UA_Server *server,
                                    UA_UInt16 ns_idx,
                                    const UA_NodeId *parent,
                                    const RampSimulator *sims,
                                    size_t sims_count) {
    g_state_count = 0;
    for (size_t i = 0; i < sims_count && g_state_count < RAMP_MAX_SIMULATORS; i++) {
        const RampSimulator *src = &sims[i];
        if (!src->name) continue;

        UA_NodeId created;
        UA_NodeId_init(&created);
        UA_StatusCode rc = ramp_demo_nodes_add_variable(server, ns_idx, parent, src->name, &created);
        if (rc != UA_STATUSCODE_GOOD) {
            fprintf(stderr, "ramp_simulators: failed to add variable %s: 0x%08x\n",
                    src->name, (unsigned)rc);
            continue;
        }
        SimState *st = &g_states[g_state_count++];
        st->node = created;
        st->type = src->type;
        st->min = src->min;
        st->max = src->max;
        st->period_ms = (src->period_ms > 0) ? src->period_ms : 10000;
        st->ticks = 0;

        int interval = (src->interval_ms > 0) ? src->interval_ms : 500;
        UA_UInt64 cb_id = 0;
        rc = UA_Server_addRepeatedCallback(server, simulator_cb, st, (UA_Double)interval, &cb_id);
        if (rc != UA_STATUSCODE_GOOD) {
            fprintf(stderr, "ramp_simulators: addRepeatedCallback(%s) failed: 0x%08x\n",
                    src->name, (unsigned)rc);
        }
    }
    return UA_STATUSCODE_GOOD;
}
