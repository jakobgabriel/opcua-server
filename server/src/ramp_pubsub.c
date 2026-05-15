#include "ramp_pubsub.h"

#include <stdio.h>
#include <string.h>

#ifdef UA_ENABLE_PUBSUB
#include <open62541/server.h>
#include <open62541/server_pubsub.h>
#include <open62541/types.h>

static UA_NodeId parse_node_id(const char *s) {
    UA_NodeId id;
    UA_NodeId_init(&id);
    if (!s || !*s) return id;
    UA_String src = UA_STRING((char *)s);
    UA_StatusCode rc = UA_NodeId_parse(&id, src);
    if (rc != UA_STATUSCODE_GOOD) {
        fprintf(stderr, "ramp_pubsub: cannot parse NodeId '%s'\n", s);
        UA_NodeId_init(&id);
    }
    return id;
}

static int build_udp_connection(UA_Server *server, const RampPubsub *cfg, UA_NodeId *connection_id) {
    UA_PubSubConnectionConfig conn = {0};
    conn.name = UA_STRING("opcua-ramp UDP Connection");
    conn.transportProfileUri = UA_STRING("http://opcfoundation.org/UA-Profile/Transport/pubsub-udp-uadp");
    UA_NetworkAddressUrlDataType net = {
        UA_STRING_NULL,
        UA_STRING("opc.udp://224.0.0.22:4840/")
    };
    UA_Variant_setScalar(&conn.address, &net, &UA_TYPES[UA_TYPES_NETWORKADDRESSURLDATATYPE]);
    conn.publisherIdType = UA_PUBLISHERIDTYPE_UINT32;
    conn.publisherId.uint32 = (UA_UInt32)cfg->publisher_id;
    return UA_Server_addPubSubConnection(server, &conn, connection_id) == UA_STATUSCODE_GOOD ? 0 : -1;
}

static int build_mqtt_connection(UA_Server *server, const RampPubsub *cfg, UA_NodeId *connection_id) {
    UA_PubSubConnectionConfig conn = {0};
    conn.name = UA_STRING("opcua-ramp MQTT Connection");
    conn.transportProfileUri = UA_STRING("http://opcfoundation.org/UA-Profile/Transport/pubsub-mqtt-uadp");
    UA_NetworkAddressUrlDataType net = {
        UA_STRING_NULL,
        UA_STRING(cfg->broker_url ? cfg->broker_url : "opc.mqtt://localhost:1883")
    };
    UA_Variant_setScalar(&conn.address, &net, &UA_TYPES[UA_TYPES_NETWORKADDRESSURLDATATYPE]);
    conn.publisherIdType = UA_PUBLISHERIDTYPE_UINT32;
    conn.publisherId.uint32 = (UA_UInt32)cfg->publisher_id;
    return UA_Server_addPubSubConnection(server, &conn, connection_id) == UA_STATUSCODE_GOOD ? 0 : -1;
}

int ramp_pubsub_apply(UA_Server *server, const RampPubsub *cfg) {
    if (!cfg || !cfg->enabled) return 0;

    UA_NodeId connection_id;
    UA_NodeId_init(&connection_id);

    int rc;
    if (cfg->transport && strcmp(cfg->transport, "mqtt") == 0) {
        rc = build_mqtt_connection(server, cfg, &connection_id);
    } else {
        rc = build_udp_connection(server, cfg, &connection_id);
    }
    if (rc != 0) {
        fprintf(stderr, "ramp_pubsub: connection setup failed\n");
        return -1;
    }

    UA_NodeId pds_id;
    UA_NodeId_init(&pds_id);
    UA_PublishedDataSetConfig pds = {0};
    pds.publishedDataSetType = UA_PUBSUB_DATASET_PUBLISHEDITEMS;
    pds.name = UA_STRING("opcua-ramp PDS");
    UA_Server_addPublishedDataSet(server, &pds, &pds_id);

    for (size_t i = 0; i < cfg->topics_count; i++) {
        const RampPubsubTopic *t = &cfg->topics[i];
        UA_DataSetFieldConfig field = {0};
        field.dataSetFieldType = UA_PUBSUB_DATASETFIELD_VARIABLE;
        field.field.variable.fieldNameAlias = UA_STRING(t->name ? t->name : "field");
        field.field.variable.promotedField = false;
        field.field.variable.publishParameters.publishedVariable = parse_node_id(t->node_id);
        field.field.variable.publishParameters.attributeId = UA_ATTRIBUTEID_VALUE;

        UA_NodeId out_field;
        UA_StatusCode src = UA_Server_addDataSetField(server, pds_id, &field, &out_field).result;
        if (src != UA_STATUSCODE_GOOD) {
            fprintf(stderr, "ramp_pubsub: addDataSetField(%s) failed: 0x%08x\n",
                    t->name ? t->name : "?", (unsigned)src);
        }
        UA_NodeId_clear(&field.field.variable.publishParameters.publishedVariable);
    }

    UA_WriterGroupConfig wg = {0};
    wg.name = UA_STRING("opcua-ramp WriterGroup");
    wg.publishingInterval = (cfg->topics_count > 0 && cfg->topics[0].interval_ms > 0)
                            ? (UA_Double)cfg->topics[0].interval_ms : 500.0;
    wg.writerGroupId = 100;
    wg.encodingMimeType = UA_PUBSUB_ENCODING_UADP;
    UA_NodeId wg_id;
    UA_Server_addWriterGroup(server, connection_id, &wg, &wg_id);
    UA_Server_setWriterGroupOperational(server, wg_id);

    UA_DataSetWriterConfig dsw = {0};
    dsw.name = UA_STRING("opcua-ramp DataSetWriter");
    dsw.dataSetWriterId = 62541;
    dsw.keyFrameCount = 10;
    UA_NodeId dsw_id;
    UA_Server_addDataSetWriter(server, wg_id, pds_id, &dsw, &dsw_id);

    fprintf(stderr, "ramp_pubsub: %s publisher started (publisher_id=%d, topics=%zu)\n",
            cfg->transport ? cfg->transport : "udp",
            cfg->publisher_id, cfg->topics_count);
    return 0;
}

#else /* !UA_ENABLE_PUBSUB */

int ramp_pubsub_apply(UA_Server *server, const RampPubsub *cfg) {
    (void)server;
    if (cfg && cfg->enabled) {
        fprintf(stderr, "ramp_pubsub: built without UA_ENABLE_PUBSUB; ignoring\n");
    }
    return 0;
}

#endif
