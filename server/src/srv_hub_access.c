#include "srv_log.h"
#include "srv_hub_access.h"
#include "srv_script.h"
#include "srv_write_rights.h"

#include <open62541/plugin/accesscontrol.h>
#include <open62541/types.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ------------------------------------------------------------------------ */
/* Read-only marker set: NodeIds of hub variables whose UserAccessLevel was   */
/* requested without CurrentWrite. Chained hash table, single-threaded use.  */
/* ------------------------------------------------------------------------ */

#define RO_BUCKETS 4096

typedef struct RoEntry {
    UA_NodeId id;
    struct RoEntry *next;
} RoEntry;

static RoEntry *ro_table[RO_BUCKETS];

static size_t ro_bucket(const UA_NodeId *id) {
    return (size_t)(UA_NodeId_hash(id) % RO_BUCKETS);
}

static bool ro_contains(const UA_NodeId *id) {
    for (RoEntry *e = ro_table[ro_bucket(id)]; e; e = e->next) {
        if (UA_NodeId_equal(&e->id, id)) return true;
    }
    return false;
}

static void ro_add(const UA_NodeId *id) {
    if (ro_contains(id)) return;
    RoEntry *e = (RoEntry *)calloc(1, sizeof(RoEntry));
    if (!e) return;
    if (UA_NodeId_copy(id, &e->id) != UA_STATUSCODE_GOOD) { free(e); return; }
    size_t b = ro_bucket(id);
    e->next = ro_table[b];
    ro_table[b] = e;
}

static void ro_remove(const UA_NodeId *id) {
    RoEntry **pp = &ro_table[ro_bucket(id)];
    while (*pp) {
        if (UA_NodeId_equal(&(*pp)->id, id)) {
            RoEntry *dead = *pp;
            *pp = dead->next;
            UA_NodeId_clear(&dead->id);
            free(dead);
            return;
        }
        pp = &(*pp)->next;
    }
}

static void ro_clear(void) {
    for (size_t b = 0; b < RO_BUCKETS; b++) {
        RoEntry *e = ro_table[b];
        while (e) {
            RoEntry *n = e->next;
            UA_NodeId_clear(&e->id);
            free(e);
            e = n;
        }
        ro_table[b] = NULL;
    }
}

/* ------------------------------------------------------------------------ */
/* Wrapper state                                                             */
/* ------------------------------------------------------------------------ */

typedef struct {
    UA_AccessControl inner;     /* callbacks installed before we wrapped */
    char **hub_users;
    size_t hub_users_count;
    bool allow_all;
} HubAccess;

static HubAccess g_hub;

static bool session_is_hub(UA_Server *server, const UA_NodeId *sessionId) {
    if (!sessionId || g_hub.hub_users_count == 0) return false;
    UA_String user;
    UA_String_init(&user);
    if (UA_Server_getSessionAttribute_scalar(server, sessionId,
                                             UA_QUALIFIEDNAME(0, "clientUserId"),
                                             &UA_TYPES[UA_TYPES_STRING],
                                             &user) != UA_STATUSCODE_GOOD) {
        return false;
    }
    for (size_t i = 0; i < g_hub.hub_users_count; i++) {
        size_t n = strlen(g_hub.hub_users[i]);
        if (user.length == n && memcmp(user.data, g_hub.hub_users[i], n) == 0) return true;
    }
    return false;
}

bool srv_session_is_hub(UA_Server *server, const UA_NodeId *sessionId) {
    return session_is_hub(server, sessionId);
}

static bool in_hub_ns(UA_Server *server, UA_UInt16 ns) {
    size_t idx = 0;
    if (UA_Server_getNamespaceByName(server, UA_STRING(SRV_HUB_NS_URI), &idx) != UA_STATUSCODE_GOOD) {
        return false;
    }
    return ns == (UA_UInt16)idx;
}

static UA_Boolean hub_allowAddNode(UA_Server *server, UA_AccessControl *ac,
                                   const UA_NodeId *sessionId, void *sessionContext,
                                   const UA_AddNodesItem *item) {
    if (g_hub.allow_all) {
        return g_hub.inner.allowAddNode
                   ? g_hub.inner.allowAddNode(server, ac, sessionId, sessionContext, item)
                   : true;
    }
    if (!session_is_hub(server, sessionId)) return false;
    if (!in_hub_ns(server, item->requestedNewNodeId.nodeId.namespaceIndex)) return false;


    /* Remember variables requested as read-only for other users. */
    if (item->nodeClass == UA_NODECLASS_VARIABLE &&
        item->nodeAttributes.encoding >= UA_EXTENSIONOBJECT_DECODED &&
        item->nodeAttributes.content.decoded.type == &UA_TYPES[UA_TYPES_VARIABLEATTRIBUTES]) {
        const UA_VariableAttributes *va =
            (const UA_VariableAttributes *)item->nodeAttributes.content.decoded.data;
        if ((va->specifiedAttributes & UA_NODEATTRIBUTESMASK_USERACCESSLEVEL) &&
            !(va->userAccessLevel & UA_ACCESSLEVELMASK_WRITE)) {
            ro_add(&item->requestedNewNodeId.nodeId);
        } else {
            ro_remove(&item->requestedNewNodeId.nodeId);
        }
    }
    return true;
}

static UA_Boolean hub_allowDeleteNode(UA_Server *server, UA_AccessControl *ac,
                                      const UA_NodeId *sessionId, void *sessionContext,
                                      const UA_DeleteNodesItem *item) {
    if (g_hub.allow_all) {
        return g_hub.inner.allowDeleteNode
                   ? g_hub.inner.allowDeleteNode(server, ac, sessionId, sessionContext, item)
                   : true;
    }
    if (!session_is_hub(server, sessionId)) return false;
    if (!in_hub_ns(server, item->nodeId.namespaceIndex)) return false;
    ro_remove(&item->nodeId);
    return true;
}

static UA_Boolean hub_allowAddReference(UA_Server *server, UA_AccessControl *ac,
                                        const UA_NodeId *sessionId, void *sessionContext,
                                        const UA_AddReferencesItem *item) {
    if (g_hub.allow_all) {
        return g_hub.inner.allowAddReference
                   ? g_hub.inner.allowAddReference(server, ac, sessionId, sessionContext, item)
                   : true;
    }
    if (!session_is_hub(server, sessionId)) return false;
    return in_hub_ns(server, item->sourceNodeId.namespaceIndex) ||
           in_hub_ns(server, item->targetNodeId.nodeId.namespaceIndex);
}

static UA_Boolean hub_allowDeleteReference(UA_Server *server, UA_AccessControl *ac,
                                           const UA_NodeId *sessionId, void *sessionContext,
                                           const UA_DeleteReferencesItem *item) {
    if (g_hub.allow_all) {
        return g_hub.inner.allowDeleteReference
                   ? g_hub.inner.allowDeleteReference(server, ac, sessionId, sessionContext, item)
                   : true;
    }
    if (!session_is_hub(server, sessionId)) return false;
    return in_hub_ns(server, item->sourceNodeId.namespaceIndex) ||
           in_hub_ns(server, item->targetNodeId.nodeId.namespaceIndex);
}

static UA_Byte hub_getUserAccessLevel(UA_Server *server, UA_AccessControl *ac,
                                      const UA_NodeId *sessionId, void *sessionContext,
                                      const UA_NodeId *nodeId, void *nodeContext) {
    UA_Byte level = g_hub.inner.getUserAccessLevel
                        ? g_hub.inner.getUserAccessLevel(server, ac, sessionId, sessionContext,
                                                         nodeId, nodeContext)
                        : 0xFF;
    if (nodeId && ro_contains(nodeId) && !session_is_hub(server, sessionId)) {
        level &= (UA_Byte)~(UA_ACCESSLEVELMASK_WRITE | UA_ACCESSLEVELMASK_HISTORYWRITE);
    }
    /* Only the hub inserts history (e.g. Sparkplug historical metrics) into its nodes. */
    if (nodeId && in_hub_ns(server, nodeId->namespaceIndex) && !session_is_hub(server, sessionId)) {
        level &= (UA_Byte)~UA_ACCESSLEVELMASK_HISTORYWRITE;
    }
    if ((level & (UA_ACCESSLEVELMASK_WRITE | UA_ACCESSLEVELMASK_HISTORYWRITE)) && nodeId &&
        !srv_write_rights_allow(sessionId, nodeId, in_hub_ns(server, nodeId->namespaceIndex))) {
        level &= (UA_Byte)~(UA_ACCESSLEVELMASK_WRITE | UA_ACCESSLEVELMASK_HISTORYWRITE);
    }
    /* the gateway's own session gets on to the write guard, which answers and records the refusal */
    if ((level & UA_ACCESSLEVELMASK_WRITE) && nodeId && srv_write_rights_refused(nodeId) && !session_is_hub(server, sessionId)) {
        level &= (UA_Byte)~UA_ACCESSLEVELMASK_WRITE;
    }
    return level;
}

/* Methods can write to a device as well. Those of OPC UA itself (namespace 0) only serve the session. */
static bool may_call(UA_Server *server, const UA_NodeId *sessionId, const UA_NodeId *methodId) {
    if (srv_script_is_method(methodId)) return srv_script_may_run(server, sessionId); /* what it writes is checked then */
    return !methodId->namespaceIndex ||
           srv_write_rights_allow(sessionId, methodId, in_hub_ns(server, methodId->namespaceIndex));
}

static UA_Boolean hub_getUserExecutable(UA_Server *server, UA_AccessControl *ac, const UA_NodeId *sessionId,
                                        void *sessionContext, const UA_NodeId *methodId, void *methodContext) {
    return may_call(server, sessionId, methodId) &&
           (!g_hub.inner.getUserExecutable ||
            g_hub.inner.getUserExecutable(server, ac, sessionId, sessionContext, methodId, methodContext));
}

static UA_Boolean hub_getUserExecutableOnObject(UA_Server *server, UA_AccessControl *ac, const UA_NodeId *sessionId,
                                                void *sessionContext, const UA_NodeId *methodId, void *methodContext,
                                                const UA_NodeId *objectId, void *objectContext) {
    return may_call(server, sessionId, methodId) &&
           (!g_hub.inner.getUserExecutableOnObject ||
            g_hub.inner.getUserExecutableOnObject(server, ac, sessionId, sessionContext, methodId, methodContext,
                                                  objectId, objectContext));
}

static UA_StatusCode hub_activateSession(UA_Server *server, UA_AccessControl *ac,
                                         const UA_EndpointDescription *endpoint, const UA_ByteString *certificate,
                                         const UA_NodeId *sessionId, const UA_ExtensionObject *token,
                                         void **sessionContext) {
    UA_StatusCode rc = g_hub.inner.activateSession(server, ac, endpoint, certificate, sessionId, token, sessionContext);
    if (rc == UA_STATUSCODE_GOOD) srv_write_rights_activated(sessionId, token, endpoint);
    return rc;
}

static void hub_closeSession(UA_Server *server, UA_AccessControl *ac, const UA_NodeId *sessionId, void *sessionContext) {
    srv_write_rights_closed(sessionId);
    if (g_hub.inner.closeSession) g_hub.inner.closeSession(server, ac, sessionId, sessionContext);
}

static void hub_clear(UA_AccessControl *ac) {
    if (g_hub.inner.clear) {
        UA_AccessControl tmp = g_hub.inner;
        tmp.context = ac->context;
        /* the token policies may have been edited after install (srv_security drops
         * the certificate token): clear what the config holds now */
        tmp.userTokenPolicies = ac->userTokenPolicies;
        tmp.userTokenPoliciesSize = ac->userTokenPoliciesSize;
        g_hub.inner.clear(&tmp);
        ac->context = NULL;
    }
    for (size_t i = 0; i < g_hub.hub_users_count; i++) free(g_hub.hub_users[i]);
    free(g_hub.hub_users);
    g_hub.hub_users = NULL;
    g_hub.hub_users_count = 0;
    ro_clear();
    srv_write_rights_clear();
}

int srv_hub_access_install(UA_ServerConfig *cfg, const SrvAuth *auth) {
    memset(&g_hub, 0, sizeof(g_hub));
    g_hub.inner = cfg->accessControl;
    g_hub.allow_all = auth->allow_node_management_all;

    for (size_t i = 0; i < auth->users_count; i++) {
        if (auth->users[i].role && strcmp(auth->users[i].role, "hub") == 0) g_hub.hub_users_count++;
    }
    if (g_hub.hub_users_count > 0) {
        g_hub.hub_users = (char **)calloc(g_hub.hub_users_count, sizeof(char *));
        if (!g_hub.hub_users) return -1;
        size_t k = 0;
        for (size_t i = 0; i < auth->users_count; i++) {
            if (auth->users[i].role && strcmp(auth->users[i].role, "hub") == 0) {
                g_hub.hub_users[k++] = strdup(auth->users[i].user ? auth->users[i].user : "");
            }
        }
    }

    cfg->accessControl.allowAddNode = hub_allowAddNode;
    cfg->accessControl.allowDeleteNode = hub_allowDeleteNode;
    cfg->accessControl.allowAddReference = hub_allowAddReference;
    cfg->accessControl.allowDeleteReference = hub_allowDeleteReference;
    cfg->accessControl.getUserAccessLevel = hub_getUserAccessLevel;
    cfg->accessControl.getUserExecutable = hub_getUserExecutable;
    cfg->accessControl.getUserExecutableOnObject = hub_getUserExecutableOnObject;
    cfg->accessControl.activateSession = hub_activateSession;
    cfg->accessControl.closeSession = hub_closeSession;
    cfg->accessControl.clear = hub_clear;
    srv_write_rights_init(auth);

    if (g_hub.allow_all) {
        srv_printf("srv_security: auth.allow_node_management_all=true; "
                        "every session may add/delete nodes\n");
    }
    return 0;
}
