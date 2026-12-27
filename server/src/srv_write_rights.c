#include "srv_write_rights.h"

#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#include "gw/gw.h"
#include "gw/gw_write_policy.h"

#define BUCKETS 256

typedef struct right {
    UA_NodeId session;
    bool may_write;
    const SrvUser *user; /* NULL: anonymous or a certificate */
    struct right *next;
} right;

static struct {
    const SrvAuth *auth;
    bool active; /* something is restricted: otherwise nothing is looked up */
    pthread_mutex_t mu;
    right *b[BUCKETS];
} R = {.mu = PTHREAD_MUTEX_INITIALIZER};

void srv_write_rights_init(const SrvAuth *auth) {
    R.auth = auth;
    R.active = auth->writes != SRV_WRITES_ANYONE || auth->writes_need_encryption;
    for (size_t i = 0; i < auth->users_count; i++) R.active |= auth->users[i].write_tags != NULL;
}

void srv_write_rights_clear(void) {
    for (size_t i = 0; i < BUCKETS; i++) {
        while (R.b[i]) {
            right *r = R.b[i];
            R.b[i] = r->next;
            UA_NodeId_clear(&r->session);
            free(r);
        }
    }
    R.auth = NULL;
    R.active = false;
}

static right **slot(const UA_NodeId *session) {
    right **p = &R.b[UA_NodeId_hash(session) % BUCKETS];
    while (*p && !UA_NodeId_equal(&(*p)->session, session)) p = &(*p)->next;
    return p;
}

static const SrvUser *user_of(const UA_ExtensionObject *t) {
    if (t->encoding < UA_EXTENSIONOBJECT_DECODED || t->content.decoded.type != &UA_TYPES[UA_TYPES_USERNAMEIDENTITYTOKEN])
        return NULL;
    const UA_String *n = &((const UA_UserNameIdentityToken *)t->content.decoded.data)->userName;
    for (size_t i = 0; i < R.auth->users_count; i++) {
        const char *u = R.auth->users[i].user;
        if (u && strlen(u) == n->length && !memcmp(u, n->data, n->length)) return &R.auth->users[i];
    }
    return NULL;
}

static bool with_certificate(const UA_ExtensionObject *t) {
    return t->encoding >= UA_EXTENSIONOBJECT_DECODED && t->content.decoded.type == &UA_TYPES[UA_TYPES_X509IDENTITYTOKEN];
}

void srv_write_rights_activated(const UA_NodeId *session, const UA_ExtensionObject *token,
                                const UA_EndpointDescription *endpoint) {
    if (!R.active) return;
    const SrvUser *u = user_of(token);
    bool ok = R.auth->writes == SRV_WRITES_ANYONE;
    if (R.auth->writes == SRV_WRITES_AUTHENTICATED) ok = u || with_certificate(token);
    if (R.auth->writes == SRV_WRITES_ROLE) ok = u && u->role; /* operator or hub */
    if (R.auth->writes_need_encryption && endpoint->securityMode != UA_MESSAGESECURITYMODE_SIGNANDENCRYPT) ok = false;
    /* the gateway's own session stays inside the server; the REST API has checked its callers */
    if (u && !strcmp(u->user, GW_LOCAL_USER)) ok = true;

    pthread_mutex_lock(&R.mu);
    right **p = slot(session);
    if (!*p) {
        right *r = calloc(1, sizeof *r);
        if (r && UA_NodeId_copy(session, &r->session) != UA_STATUSCODE_GOOD) {
            free(r);
            r = NULL;
        }
        *p = r; /* out of memory: a session that is not known may not write */
    }
    if (*p) {
        (*p)->may_write = ok;
        (*p)->user = u;
    }
    pthread_mutex_unlock(&R.mu);
}

void srv_write_rights_closed(const UA_NodeId *session) {
    if (!R.active || !session) return;
    pthread_mutex_lock(&R.mu);
    right **p = slot(session), *r = *p;
    if (r) {
        *p = r->next;
        UA_NodeId_clear(&r->session);
        free(r);
    }
    pthread_mutex_unlock(&R.mu);
}

static bool in_patterns(const SrvUser *u, const UA_NodeId *node, bool hub_ns) {
    if (!hub_ns || node->identifierType != UA_NODEIDTYPE_STRING) return false;
    char buf[512];
    const UA_String *s = &node->identifier.string;
    char *name = s->length < sizeof buf ? buf : malloc(s->length + 1);
    if (!name) return false;
    memcpy(name, s->data, s->length);
    name[s->length] = 0;
    /* a method "method:<path>" is named by its path; a name with a NUL inside is nobody's tag */
    const char *n = strncmp(name, "method:", 7) ? name : name + 7;
    bool ok = false;
    if (strlen(name) == s->length)
        for (size_t i = 0; i < u->write_tags_count && !ok; i++) ok = gw_wpol_match(u->write_tags[i], n);
    if (name != buf) free(name);
    return ok;
}

bool srv_write_rights_allow(const UA_NodeId *session, const UA_NodeId *node, bool hub_ns) {
    if (!R.active) return true;
    if (!session) return false;
    pthread_mutex_lock(&R.mu);
    const right *r = *slot(session);
    bool ok = r && r->may_write;
    const SrvUser *u = r ? r->user : NULL;
    pthread_mutex_unlock(&R.mu);
    return ok && (!u || !u->write_tags || in_patterns(u, node, hub_ns));
}

static struct {
    bool (*refused)(void *ctx, const UA_NodeId *node);
    void *ctx;
} now;

void srv_write_rights_refuse_by(bool (*refused)(void *ctx, const UA_NodeId *node), void *ctx) {
    now.refused = refused;
    now.ctx = ctx;
}

bool srv_write_rights_refused(const UA_NodeId *node) { return now.refused && now.refused(now.ctx, node); }
