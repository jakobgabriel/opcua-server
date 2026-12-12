/* NodeSet2 files loaded at runtime. Each upload is stored as <dir>/<id>.xml
 * (next to the state file, or in a temporary directory when nothing is
 * persisted) and loaded with open62541's nodeset loader on the server thread.
 * The file is scanned beforehand for its namespaces, node ids and methods, so
 * an upload can be refused when it would collide with existing nodes and can
 * be removed again node by node. */
#define _GNU_SOURCE
#include "gw_nodesets.h"

#include <errno.h>
#include <libgen.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#ifdef OPCUA_HAVE_NODESETLOADER
#include <open62541/plugin/nodesetloader.h>
#endif

#include "gw_bus.h"
#include "gw_core.h"
#include "gw_state.h"
#include "gw_ua.h"
#include "gw_uaconv.h"
#include "gw_util.h"

#define PREFIX "/api/v1"
#define NAMESPACE_NOTE "namespaces stay registered until the server restarts"

bool gw_nodesets_supported(void) {
#ifdef OPCUA_HAVE_NODESETLOADER
    return true;
#else
    return false;
#endif
}

/* ------------------------------------------------------------------ types */

typedef struct {
    char *node_id, *browse_name, *display_name, *parent;
} ns_method;

typedef struct {
    gw_strv uris;  /* NamespaceUris: file index i+1 */
    gw_strv nodes; /* nsu ids of the nodes outside namespace 0, in document order */
    ns_method *methods;
    size_t nmethods;
    size_t ns0_nodes;
    bool root;
} parsed;

typedef struct {
    char *id, *origin, *description, *file, *status, *error;
    parsed p;
    size_t bytes;
    int64_t loaded_at;
} nodeset;

typedef struct {
    char *file;
    UA_StatusCode rc;
} config_note;

struct gw_nodesets {
    gw_gateway *gw;
    nodeset **items; /* creation order */
    size_t n;
    config_note *notes;
    size_t nnotes;
    char *dir;
    bool temp_dir;
};

static void parsed_clear(parsed *p) {
    gw_strv_free(&p->uris);
    gw_strv_free(&p->nodes);
    for (size_t i = 0; i < p->nmethods; i++) {
        free(p->methods[i].node_id);
        free(p->methods[i].browse_name);
        free(p->methods[i].display_name);
        free(p->methods[i].parent);
    }
    free(p->methods);
    memset(p, 0, sizeof *p);
}

static void nodeset_free(nodeset *s) {
    if (!s) return;
    free(s->id);
    free(s->origin);
    free(s->description);
    free(s->file);
    free(s->status);
    free(s->error);
    parsed_clear(&s->p);
    free(s);
}

static void set_status(nodeset *s, const char *status, const char *error) {
    free(s->status);
    free(s->error);
    s->status = strdup(status);
    s->error = gw_strdup(error);
}

/* ------------------------------------------------------------ XML scanner */

static char *xml_text(const char *s, size_t n) {
    gw_sb sb = {0};
    for (size_t i = 0; i < n; i++) {
        if (s[i] != '&') {
            gw_sb_addn(&sb, s + i, 1);
            continue;
        }
        const char *semi = memchr(s + i, ';', n - i);
        size_t len = semi ? (size_t)(semi - (s + i)) + 1 : 0;
        const char *rep = NULL;
        char num[8] = {0};
        if (len == 4 && !strncmp(s + i, "&lt;", 4)) rep = "<";
        else if (len == 4 && !strncmp(s + i, "&gt;", 4)) rep = ">";
        else if (len == 5 && !strncmp(s + i, "&amp;", 5)) rep = "&";
        else if (len == 6 && !strncmp(s + i, "&quot;", 6)) rep = "\"";
        else if (len == 6 && !strncmp(s + i, "&apos;", 6)) rep = "'";
        else if (len > 3 && s[i + 1] == '#') {
            long c = s[i + 2] == 'x' ? strtol(s + i + 3, NULL, 16) : strtol(s + i + 2, NULL, 10);
            if (c > 0 && c < 128) {
                num[0] = (char)c;
                rep = num;
            }
        }
        if (rep) {
            gw_sb_addn(&sb, rep, strlen(rep));
            i += len - 1;
        } else {
            gw_sb_addn(&sb, "&", 1);
        }
    }
    return gw_sb_take(&sb);
}

static char *trimmed(const char *s, size_t n) {
    while (n && (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n')) s++, n--;
    while (n && (s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '\r' || s[n - 1] == '\n')) n--;
    return xml_text(s, n);
}

/* The end ('>') of the tag starting at p, honouring quoted attribute values. */
static const char *tag_end(const char *p, const char *end) {
    char q = 0;
    for (; p < end; p++) {
        if (q) {
            if (*p == q) q = 0;
        } else if (*p == '"' || *p == '\'') {
            q = *p;
        } else if (*p == '>') {
            return p;
        }
    }
    return NULL;
}

static char *attr(const char *tag, const char *end, const char *name) {
    size_t nl = strlen(name);
    for (const char *p = tag; p + nl + 2 < end; p++) {
        if ((p[-1] != ' ' && p[-1] != '\t' && p[-1] != '\n' && p[-1] != '\r') || strncmp(p, name, nl)) continue;
        const char *e = p + nl;
        while (e < end && (*e == ' ' || *e == '\t')) e++;
        if (e >= end || *e != '=') continue;
        e++;
        while (e < end && (*e == ' ' || *e == '\t')) e++;
        if (e >= end || (*e != '"' && *e != '\'')) continue;
        const char *v = e + 1, *ve = memchr(v, *e, (size_t)(end - v));
        if (!ve) return NULL;
        return xml_text(v, (size_t)(ve - v));
    }
    return NULL;
}

static bool name_is(const char *p, const char *end, const char *name) {
    size_t n = strlen(name);
    return p + n <= end && !strncmp(p, name, n) &&
           (p + n == end || p[n] == ' ' || p[n] == '>' || p[n] == '/' || p[n] == '\t' || p[n] == '\n' || p[n] == '\r');
}

static const char *const NODE_ELEMENTS[] = {"UAObject",   "UAVariable",      "UAMethod", "UAObjectType", "UAVariableType",
                                            "UADataType", "UAReferenceType", "UAView",   NULL};

/* "ns=1;i=5" in the file's namespace table -> "nsu=<uri>;i=5"; ns0 -> "i=5". */
static char *file_id_to_nsu(const char *nid, const gw_strv *uris, bool *ns0) {
    unsigned long idx = 0;
    const char *rest = nid;
    *ns0 = false;
    if (!strncmp(nid, "ns=", 3)) {
        char *e;
        idx = strtoul(nid + 3, &e, 10);
        if (*e != ';') return NULL;
        rest = e + 1;
    }
    if (idx == 0) {
        *ns0 = true;
        return strdup(rest);
    }
    if (idx > uris->n) return NULL;
    return gw_printf("nsu=%s;%s", uris->v[idx - 1], rest);
}

static const char *find_str(const char *p, const char *end, const char *needle) {
    return memmem(p, (size_t)(end - p), needle, strlen(needle));
}

static bool parse_nodeset(const char *xml, size_t len, parsed *out, gw_err *err) {
    memset(out, 0, sizeof *out);
    const char *p = xml, *end = xml + len;
    bool in_uris = false;
    while (p < end && (p = memchr(p, '<', (size_t)(end - p)))) {
        if (end - p >= 4 && !strncmp(p, "<!--", 4)) {
            const char *c = find_str(p, end, "-->");
            p = c ? c + 3 : end;
            continue;
        }
        if (end - p >= 9 && !strncmp(p, "<![CDATA[", 9)) {
            const char *c = find_str(p, end, "]]>");
            p = c ? c + 3 : end;
            continue;
        }
        const char *te = tag_end(p, end);
        if (!te) break;
        const char *name = p + 1;
        if (name_is(name, te, "UANodeSet")) out->root = true;
        else if (name_is(name, te, "NamespaceUris")) in_uris = true;
        else if (name_is(name, te, "/NamespaceUris")) in_uris = false;
        else if (in_uris && name_is(name, te, "Uri")) {
            const char *close = memchr(te, '<', (size_t)(end - te));
            if (close) {
                char *u = trimmed(te + 1, (size_t)(close - te - 1));
                gw_strv_push(&out->uris, u);
                free(u);
            }
        } else if (name[0] == 'U' && name[1] == 'A') {
            const char *elem = NULL;
            for (int i = 0; NODE_ELEMENTS[i]; i++)
                if (name_is(name, te, NODE_ELEMENTS[i])) elem = NODE_ELEMENTS[i];
            if (elem) {
                char *nid = attr(name, te, "NodeId");
                bool ns0 = false;
                char *nsu = nid ? file_id_to_nsu(nid, &out->uris, &ns0) : NULL;
                if (!nsu) {
                    gw_fail(err, "invalid_nodeset", 422, "%s %s: NodeId %s does not name a namespace of NamespaceUris",
                            elem, nid ? nid : "(no NodeId)", nid ? nid : "");
                    free(nid);
                    parsed_clear(out);
                    return false;
                }
                if (ns0) {
                    out->ns0_nodes++;
                } else {
                    gw_strv_push(&out->nodes, nsu);
                    if (!strcmp(elem, "UAMethod")) {
                        out->methods = realloc(out->methods, (out->nmethods + 1) * sizeof *out->methods);
                        ns_method *m = &out->methods[out->nmethods++];
                        memset(m, 0, sizeof *m);
                        m->node_id = strdup(nsu);
                        char *bn = attr(name, te, "BrowseName");
                        const char *colon = bn ? strchr(bn, ':') : NULL;
                        bool numbered = colon && strspn(bn, "0123456789") == (size_t)(colon - bn) && colon > bn;
                        m->browse_name = strdup(bn ? (numbered ? colon + 1 : bn) : "");
                        free(bn);
                        char *parent = attr(name, te, "ParentNodeId");
                        bool pns0;
                        m->parent = parent ? file_id_to_nsu(parent, &out->uris, &pns0) : NULL;
                        if (parent && !m->parent) m->parent = strdup(parent);
                        free(parent);
                        if (te[-1] != '/') {
                            const char *close = find_str(te, end, "</UAMethod>");
                            const char *dn = close ? find_str(te, close, "<DisplayName") : NULL;
                            const char *dne = dn ? tag_end(dn, close) : NULL;
                            const char *dnc = dne ? memchr(dne, '<', (size_t)(close - dne)) : NULL;
                            if (dnc) m->display_name = trimmed(dne + 1, (size_t)(dnc - dne - 1));
                        }
                    }
                }
                free(nsu);
                free(nid);
            }
        }
        p = te + 1;
    }
    if (!out->root) {
        parsed_clear(out);
        return gw_fail(err, "invalid_nodeset", 422, "not a NodeSet2 document (no <UANodeSet> element)");
    }
    if (!out->nodes.n) {
        parsed_clear(out);
        return gw_fail(err, "invalid_nodeset", 422, "the nodeset declares no nodes outside namespace 0");
    }
    return true;
}

cJSON *gw_nodeset_scan(const char *xml, size_t len, gw_err *err) {
    parsed p;
    if (!parse_nodeset(xml, len, &p, err)) return NULL;
    cJSON *o = cJSON_CreateObject();
    cJSON *a = cJSON_AddArrayToObject(o, "namespaces");
    for (size_t i = 0; i < p.uris.n; i++) cJSON_AddItemToArray(a, cJSON_CreateString(p.uris.v[i]));
    a = cJSON_AddArrayToObject(o, "nodes");
    for (size_t i = 0; i < p.nodes.n; i++) cJSON_AddItemToArray(a, cJSON_CreateString(p.nodes.v[i]));
    cJSON_AddNumberToObject(o, "ns0_nodes", (double)p.ns0_nodes);
    a = cJSON_AddArrayToObject(o, "methods");
    for (size_t i = 0; i < p.nmethods; i++) {
        cJSON *m = cJSON_CreateObject();
        cJSON_AddStringToObject(m, "node_id", p.methods[i].node_id);
        cJSON_AddStringToObject(m, "browse_name", p.methods[i].browse_name);
        if (p.methods[i].display_name) cJSON_AddStringToObject(m, "display_name", p.methods[i].display_name);
        if (p.methods[i].parent) cJSON_AddStringToObject(m, "parent", p.methods[i].parent);
        cJSON_AddItemToArray(a, m);
    }
    parsed_clear(&p);
    return o;
}

/* ------------------------------------------------------------- node ids */

bool gw_nodeid_resolve(gw_gateway *gw, const char *text, UA_NodeId *out) {
    UA_NodeId_init(out);
    if (!text) return false;
    if (strncmp(text, "nsu=", 4)) return gw_ua_nodeid_parse(text, out);
    const char *q = text + 4;
    for (; *q; q++)
        if (*q == ';' && strchr("isgb", q[1]) && q[1] && q[2] == '=') break;
    if (!*q) return false;
    char *uri = gw_strndup(text + 4, (size_t)(q - text - 4));
    size_t idx = 0;
    UA_StatusCode rc = UA_Server_getNamespaceByName(gw->server, UA_STRING(uri), &idx);
    free(uri);
    if (rc != UA_STATUSCODE_GOOD) return false;
    char *s = gw_printf("ns=%zu;%s", idx, q + 1);
    bool ok = gw_ua_nodeid_parse(s, out);
    free(s);
    return ok;
}

char *gw_nodeid_nsu(gw_gateway *gw, const UA_NodeId *id) {
    char *plain = gw_ua_nodeid_str(id);
    if (id->namespaceIndex == 0) return plain;
    UA_String uri = UA_STRING_NULL;
    if (UA_Server_getNamespaceByIndex(gw->server, id->namespaceIndex, &uri) != UA_STATUSCODE_GOOD) return plain;
    const char *rest = strchr(plain, ';');
    char *s = gw_printf("nsu=%.*s;%s", (int)uri.length, (const char *)uri.data, rest ? rest + 1 : plain);
    UA_String_clear(&uri);
    free(plain);
    return s;
}

/* ------------------------------------------------- server-thread jobs */

static bool node_exists(gw_gateway *gw, const char *nsu) {
    UA_NodeId id;
    if (!gw_nodeid_resolve(gw, nsu, &id)) return false;
    UA_NodeClass nc;
    UA_StatusCode rc = UA_Server_readNodeClass(gw->server, id, &nc);
    UA_NodeId_clear(&id);
    return rc == UA_STATUSCODE_GOOD;
}

static void delete_nodes(gw_gateway *gw, const gw_strv *nodes) {
    for (size_t i = nodes->n; i-- > 0;) {
        UA_NodeId id;
        if (!gw_nodeid_resolve(gw, nodes->v[i], &id)) continue;
        UA_Server_deleteNode(gw->server, id, true);
        UA_NodeId_clear(&id);
    }
}

typedef struct {
    gw_gateway *gw;
    const char *file;
    const parsed *p;
    UA_StatusCode rc;
    char *conflict; /* a node that existed before */
    size_t missing; /* nodes the loader did not create */
} load_job;

static void load_on_server(UA_Server *server, void *arg) {
    load_job *j = arg;
    for (size_t i = 0; i < j->p->nodes.n; i++)
        if (node_exists(j->gw, j->p->nodes.v[i])) {
            j->conflict = strdup(j->p->nodes.v[i]);
            j->rc = UA_STATUSCODE_BADNODEIDEXISTS;
            return;
        }
#ifdef OPCUA_HAVE_NODESETLOADER
    j->rc = UA_Server_loadNodeset(server, j->file, NULL);
#else
    (void)server;
    j->rc = UA_STATUSCODE_BADNOTSUPPORTED;
#endif
    if (j->rc == UA_STATUSCODE_GOOD)
        for (size_t i = 0; i < j->p->nodes.n; i++)
            if (!node_exists(j->gw, j->p->nodes.v[i])) j->missing++;
    if (j->rc != UA_STATUSCODE_GOOD || j->missing) delete_nodes(j->gw, &j->p->nodes);
}

typedef struct {
    gw_gateway *gw;
    const gw_strv *nodes;
} delete_job;

static void delete_on_server(UA_Server *server, void *arg) {
    delete_job *j = arg;
    (void)server;
    delete_nodes(j->gw, j->nodes);
}

/* ------------------------------------------------------------ storage */

static nodeset *find(gw_nodesets *n, const char *id) {
    for (size_t i = 0; i < n->n; i++)
        if (!strcmp(n->items[i]->id, id)) return n->items[i];
    return NULL;
}

static const char *owner_of(gw_nodesets *n, const char *nsu) {
    for (size_t i = 0; i < n->n; i++)
        for (size_t k = 0; k < n->items[i]->p.nodes.n; k++)
            if (!strcmp(n->items[i]->p.nodes.v[k], nsu)) return n->items[i]->id;
    return NULL;
}

static void add_item(gw_nodesets *n, nodeset *s) {
    n->items = realloc(n->items, (n->n + 1) * sizeof *n->items);
    n->items[n->n++] = s;
}

static void remove_item(gw_nodesets *n, nodeset *s) {
    for (size_t i = 0; i < n->n; i++)
        if (n->items[i] == s) {
            memmove(&n->items[i], &n->items[i + 1], (n->n - i - 1) * sizeof *n->items);
            n->n--;
            return;
        }
}

static bool valid_id(const char *id) {
    size_t n = id ? strlen(id) : 0;
    if (!n || n > 128 || id[0] == '.') return false;
    return strspn(id, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._-") == n;
}

static int mkdir_p(const char *path) {
    char *p = strdup(path);
    for (char *c = p + 1; *c; c++)
        if (*c == '/') {
            *c = 0;
            if (mkdir(p, 0755) != 0 && errno != EEXIST) {
                free(p);
                return -1;
            }
            *c = '/';
        }
    free(p);
    return mkdir(path, 0755);
}

static bool ensure_dir(gw_nodesets *n, gw_err *err) {
    if (n->dir) return true;
    gw_state *st = n->gw->state;
    if (st->enabled) {
        char *copy = strdup(st->path);
        n->dir = gw_printf("%s/nodesets", dirname(copy));
        free(copy);
    } else {
        const char *tmp = getenv("TMPDIR");
        char *tpl = gw_printf("%s/opcua-server-nodesets-XXXXXX", tmp && *tmp ? tmp : "/tmp");
        if (!mkdtemp(tpl)) {
            free(tpl);
            return gw_fail(err, "internal", 500, "cannot create a directory for nodeset files: %s", strerror(errno));
        }
        n->dir = tpl;
        n->temp_dir = true;
    }
    if (mkdir_p(n->dir) != 0 && errno != EEXIST) {
        gw_fail(err, "internal", 500, "cannot create %s: %s", n->dir, strerror(errno));
        free(n->dir);
        n->dir = NULL;
        return false;
    }
    return true;
}

static bool write_file(const char *path, const char *data, size_t len, gw_err *err) {
    char *tmp = gw_printf("%s.tmp", path);
    FILE *f = fopen(tmp, "wb");
    bool ok = f && fwrite(data, 1, len, f) == len;
    if (f && fclose(f) != 0) ok = false;
    if (ok && rename(tmp, path) != 0) ok = false;
    if (!ok) {
        gw_fail(err, "internal", 500, "cannot write %s: %s", path, strerror(errno));
        unlink(tmp);
    }
    free(tmp);
    return ok;
}

static char *read_file(const char *path, size_t *len) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    gw_sb sb = {0};
    char buf[16384];
    size_t k;
    while ((k = fread(buf, 1, sizeof buf, f)) > 0) gw_sb_addn(&sb, buf, k);
    fclose(f);
    *len = sb.len;
    return gw_sb_take(&sb);
}

/* Load `s` (file written, p parsed) into the server; sets status/error. */
static bool load(gw_nodesets *n, nodeset *s, gw_err *err) {
    load_job j = {.gw = n->gw, .file = s->file, .p = &s->p, .rc = UA_STATUSCODE_BADSHUTDOWN};
    gw_run_in_server(n->gw, load_on_server, &j);
    bool ok = false;
    if (j.conflict) {
        const char *owner = owner_of(n, j.conflict);
        gw_fail(err, "node_exists", 409, "node %s already exists%s%s%s", j.conflict, owner ? " (nodeset '" : "",
                owner ? owner : "", owner ? "')" : "");
    } else if (j.rc == UA_STATUSCODE_BADNOTSUPPORTED) {
        gw_fail(err, "not_supported", 501, "this build cannot load NodeSet2 files");
    } else if (j.rc != UA_STATUSCODE_GOOD) {
        gw_fail(err, "load_failed", 422,
                "the nodeset loader rejected the file (%s); every namespace it requires must be loaded first",
                UA_StatusCode_name(j.rc));
    } else if (j.missing) {
        gw_fail(err, "load_failed", 422,
                "the nodeset loader created only %zu of %zu nodes; nothing was kept (are its required models loaded?)",
                s->p.nodes.n - j.missing, s->p.nodes.n);
    } else {
        ok = true;
    }
    free(j.conflict);
    if (ok) {
        set_status(s, "loaded", NULL);
        s->loaded_at = gw_now_ms();
    } else {
        set_status(s, "failed", err && err->message ? err->message : "load failed");
    }
    return ok;
}

static nodeset *install(gw_nodesets *n, const char *id, const char *description, const char *xml, size_t len,
                        gw_err *err) {
    if (!gw_nodesets_supported()) {
        gw_fail(err, "not_supported", 501, "this build cannot load NodeSet2 files (open62541 without its nodeset loader)");
        return NULL;
    }
    if (!valid_id(id)) {
        gw_fail_ptr(err, "invalid_request", 422, "/id", "letters, digits, '.', '_' and '-' (at most 128)",
                    "invalid nodeset id");
        return NULL;
    }
    if (find(n, id)) {
        gw_already_exists(err, "nodeset");
        return NULL;
    }
    nodeset *s = calloc(1, sizeof *s);
    if (!parse_nodeset(xml, len, &s->p, err) || !ensure_dir(n, err)) {
        nodeset_free(s);
        return NULL;
    }
    s->id = strdup(id);
    s->origin = strdup("api");
    s->description = gw_strdup(description);
    s->file = gw_printf("%s/%s.xml", n->dir, id);
    s->bytes = len;
    if (!write_file(s->file, xml, len, err)) {
        nodeset_free(s);
        return NULL;
    }
    if (!load(n, s, err)) {
        unlink(s->file);
        nodeset_free(s);
        return NULL;
    }
    add_item(n, s);
    GW_INFO("nodeset '%s' loaded: %zu nodes, %zu methods", s->id, s->p.nodes.n, s->p.nmethods);
    return s;
}

/* Remove its nodes from the server and its file (api nodesets). */
static void uninstall(gw_nodesets *n, nodeset *s) {
    if (gw_str_eq(s->status, "loaded")) {
        delete_job j = {.gw = n->gw, .nodes = &s->p.nodes};
        gw_run_in_server(n->gw, delete_on_server, &j);
    }
    if (gw_str_eq(s->origin, "api")) unlink(s->file);
    remove_item(n, s);
}

static void changed(gw_gateway *gw, const char *id, const char *what) {
    gw_state_changed(gw->state);
    gw_bindings_refresh(gw);
    cJSON *d = cJSON_CreateObject();
    cJSON_AddStringToObject(d, "id", id);
    cJSON_AddStringToObject(d, "change", what);
    gw_bus_publish(gw->bus, "nodeset", d);
}

/* ---------------------------------------------------------- lifecycle */

gw_nodesets *gw_nodesets_new(gw_gateway *gw) {
    gw_nodesets *n = calloc(1, sizeof *n);
    n->gw = gw;
    return n;
}

void gw_nodesets_free(gw_nodesets *n) {
    if (!n) return;
    for (size_t i = 0; i < n->n; i++) {
        if (n->temp_dir) unlink(n->items[i]->file);
        nodeset_free(n->items[i]);
    }
    free(n->items);
    for (size_t i = 0; i < n->nnotes; i++) free(n->notes[i].file);
    free(n->notes);
    if (n->temp_dir && n->dir) rmdir(n->dir);
    free(n->dir);
    free(n);
}

void gw_nodesets_note_config(gw_gateway *gw, const char *file, UA_StatusCode rc) {
    gw_nodesets *n = gw->nodesets;
    n->notes = realloc(n->notes, (n->nnotes + 1) * sizeof *n->notes);
    n->notes[n->nnotes].file = strdup(file);
    n->notes[n->nnotes].rc = rc;
    n->nnotes++;
}

static void strip_suffix(char *s, const char *suffix) {
    size_t n = strlen(s), k = strlen(suffix);
    if (n > k && !strcasecmp(s + n - k, suffix)) s[n - k] = 0;
}

/* "…/DemoExtensions.NodeSet2.xml" -> "DemoExtensions", unique among the items. */
static char *id_from_file(gw_nodesets *n, const char *file) {
    const char *base = strrchr(file, '/');
    char *id = strdup(base ? base + 1 : file);
    strip_suffix(id, ".xml");
    strip_suffix(id, ".nodeset2");
    for (char *c = id; *c; c++)
        if (!strchr("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._-", *c)) *c = '-';
    if (!valid_id(id)) {
        free(id);
        id = strdup("nodeset");
    }
    char *unique = strdup(id);
    for (int k = 2; find(n, unique); k++) {
        free(unique);
        unique = gw_printf("%s-%d", id, k);
    }
    free(id);
    return unique;
}

static void restore(void *arg) {
    gw_gateway *gw = arg;
    gw_nodesets *n = gw->nodesets;
    /* files listed in nodeset_files (loaded by main before startup) */
    for (size_t i = 0; i < n->nnotes; i++) {
        nodeset *s = calloc(1, sizeof *s);
        s->id = id_from_file(n, n->notes[i].file);
        s->origin = strdup("config");
        s->file = strdup(n->notes[i].file);
        size_t len = 0;
        char *xml = read_file(s->file, &len);
        gw_err err = {0};
        s->bytes = len;
        if (!xml) set_status(s, "failed", "cannot read the file");
        else if (!parse_nodeset(xml, len, &s->p, &err)) set_status(s, "failed", err.message);
        else if (n->notes[i].rc != UA_STATUSCODE_GOOD)
            set_status(s, "failed", n->notes[i].rc == UA_STATUSCODE_BADNOTSUPPORTED
                                        ? "this build cannot load NodeSet2 files"
                                        : UA_StatusCode_name(n->notes[i].rc));
        else set_status(s, "loaded", NULL);
        if (gw_str_eq(s->status, "loaded")) s->loaded_at = gw->started_ms;
        gw_err_clear(&err);
        free(xml);
        add_item(n, s);
    }
    /* uploads persisted in the state file */
    const cJSON *saved = cJSON_GetObjectItem(gw->state->loaded, "nodesets");
    const cJSON *it;
    cJSON_ArrayForEach(it, saved) {
        const char *id = gw_json_str(it, "id", NULL);
        if (!valid_id(id) || find(n, id)) continue;
        gw_err err = {0};
        if (!ensure_dir(n, &err)) {
            GW_ERROR("nodeset '%s': %s", id, err.message);
            gw_err_clear(&err);
            continue;
        }
        nodeset *s = calloc(1, sizeof *s);
        s->id = strdup(id);
        s->origin = strdup("api");
        s->description = gw_strdup(gw_json_str(it, "description", NULL));
        s->file = gw_printf("%s/%s.xml", n->dir, id);
        size_t len = 0;
        char *xml = read_file(s->file, &len);
        s->bytes = len;
        if (!xml) set_status(s, "failed", "the stored file is missing");
        else if (!parse_nodeset(xml, len, &s->p, &err)) set_status(s, "failed", err.message);
        else if (!load(n, s, &err)) GW_ERROR("nodeset '%s': %s", id, err.message);
        gw_err_clear(&err);
        free(xml);
        add_item(n, s);
    }
    gw_bindings_refresh(gw);
}

void gw_nodesets_start(gw_gateway *gw) {
    gw_bindings_restore(gw);
    /* the loader runs on the server thread, which only turns once main() enters
     * its loop: post the restore instead of running it inside gw_start */
    gw_loop_post(gw->loop, restore, gw);
}

void gw_nodesets_snapshot(gw_gateway *gw, cJSON *doc) {
    cJSON *a = cJSON_AddArrayToObject(doc, "nodesets");
    gw_nodesets *n = gw->nodesets;
    for (size_t i = 0; n && i < n->n; i++) {
        nodeset *s = n->items[i];
        if (!gw_str_eq(s->origin, "api")) continue;
        cJSON *o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "id", s->id);
        if (s->description) cJSON_AddStringToObject(o, "description", s->description);
        cJSON_AddItemToArray(a, o);
    }
}

/* ---------------------------------------------------------------- JSON */

static cJSON *summary_json(gw_gateway *gw, const nodeset *s) {
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "id", s->id);
    cJSON_AddStringToObject(o, "origin", s->origin);
    cJSON_AddStringToObject(o, "status", s->status);
    if (s->error) cJSON_AddStringToObject(o, "error", s->error);
    cJSON_AddItemToObject(o, "description", s->description ? cJSON_CreateString(s->description) : cJSON_CreateNull());
    if (gw_str_eq(s->origin, "config")) cJSON_AddStringToObject(o, "file", s->file);
    cJSON *ns = cJSON_AddArrayToObject(o, "namespaces");
    for (size_t i = 0; i < s->p.uris.n; i++) cJSON_AddItemToArray(ns, cJSON_CreateString(s->p.uris.v[i]));
    cJSON_AddNumberToObject(o, "node_count", (double)s->p.nodes.n);
    cJSON_AddNumberToObject(o, "method_count", (double)s->p.nmethods);
    cJSON_AddNumberToObject(o, "bytes", (double)s->bytes);
    char ts[32];
    cJSON_AddItemToObject(o, "loaded_at", s->loaded_at ? cJSON_CreateString(gw_ts_format(s->loaded_at, ts)) : cJSON_CreateNull());
    (void)gw;
    return o;
}

static cJSON *detail_json(gw_gateway *gw, const nodeset *s, bool with_nodes) {
    cJSON *o = summary_json(gw, s);
    cJSON *ms = cJSON_AddArrayToObject(o, "methods");
    for (size_t i = 0; i < s->p.nmethods; i++) {
        const ns_method *m = &s->p.methods[i];
        cJSON *x = cJSON_CreateObject();
        cJSON_AddStringToObject(x, "node_id", m->node_id);
        cJSON_AddStringToObject(x, "browse_name", m->browse_name);
        cJSON_AddStringToObject(x, "display_name", m->display_name ? m->display_name : m->browse_name);
        cJSON_AddItemToObject(x, "parent", m->parent ? cJSON_CreateString(m->parent) : cJSON_CreateNull());
        const char *b = gw_bindings_for_method(gw, m->node_id);
        cJSON_AddItemToObject(x, "binding", b ? cJSON_CreateString(b) : cJSON_CreateNull());
        cJSON_AddItemToArray(ms, x);
    }
    if (with_nodes) {
        cJSON *nodes = cJSON_AddArrayToObject(o, "nodes");
        for (size_t i = 0; i < s->p.nodes.n; i++) cJSON_AddItemToArray(nodes, cJSON_CreateString(s->p.nodes.v[i]));
    }
    return o;
}

/* ----------------------------------------------------------------- API */

static nodeset *get_or_404(gw_gateway *gw, const char *id, gw_err *err) {
    nodeset *s = find(gw->nodesets, id);
    if (!s) gw_not_found(err, "nodeset");
    return s;
}

static bool is_xml(gw_req *req) {
    const char *ct = gw_req_header(req, "content-type");
    return ct && strstr(ct, "xml");
}

/* The XML and description of a POST/PUT: a raw XML body (description from
 * the query) or JSON {id?, xml, description?}. */
static bool upload_body(gw_req *req, const char *schema, const char **id, const char **xml, size_t *len,
                        const char **description, gw_err *err) {
    if (is_xml(req)) {
        *xml = gw_req_body(req, len);
        *description = gw_req_query(req, "description");
        if (id) *id = gw_req_query(req, "id");
        if (id && !*id) return gw_fail_ptr(err, "invalid_request", 422, "/query/id", "required", "id is required");
        return true;
    }
    cJSON *body = gw_req_json(req, err);
    if (!body || !gw_api_check_body(body, schema, err)) return false;
    *xml = gw_json_str(body, "xml", "");
    *len = strlen(*xml);
    *description = gw_json_str(body, "description", NULL);
    if (id) *id = gw_json_str(body, "id", NULL);
    return true;
}

static void h_list(gw_gateway *gw, gw_req *req, char **p) {
    cJSON *o = cJSON_CreateObject();
    cJSON *items = cJSON_AddArrayToObject(o, "items");
    for (size_t i = 0; i < gw->nodesets->n; i++) cJSON_AddItemToArray(items, summary_json(gw, gw->nodesets->items[i]));
    cJSON_AddNullToObject(o, "next_cursor");
    cJSON_AddBoolToObject(o, "supported", gw_nodesets_supported());
    gw_http_respond_json(req, 200, o);
}

static void h_create(gw_gateway *gw, gw_req *req, char **p) {
    gw_err err = {0};
    const char *id = NULL, *xml = NULL, *desc = NULL;
    size_t len = 0;
    nodeset *s = upload_body(req, "NodesetIn", &id, &xml, &len, &desc, &err)
                     ? install(gw->nodesets, id, desc, xml, len, &err)
                     : NULL;
    if (!s) {
        gw_http_respond_err(req, &err);
        return;
    }
    changed(gw, s->id, "created");
    gw_http_respond_json(req, 201, detail_json(gw, s, false));
}

static void h_get(gw_gateway *gw, gw_req *req, char **p) {
    gw_err err = {0};
    nodeset *s = get_or_404(gw, p[0], &err);
    if (!s) gw_http_respond_err(req, &err);
    else gw_http_respond_json(req, 200, detail_json(gw, s, gw_str_eq(gw_req_query(req, "nodes"), "true")));
}

static void h_xml(gw_gateway *gw, gw_req *req, char **p) {
    gw_err err = {0};
    nodeset *s = get_or_404(gw, p[0], &err);
    size_t len = 0;
    char *xml = s ? read_file(s->file, &len) : NULL;
    if (s && !xml) gw_fail(&err, "not_found", 404, "the file of nodeset '%s' cannot be read", s->id);
    if (!xml) gw_http_respond_err(req, &err);
    else gw_http_respond(req, 200, "application/xml", xml, len);
}

static bool editable(nodeset *s, gw_err *err) {
    if (gw_str_eq(s->origin, "config"))
        return gw_fail(err, "declared_in_config", 409,
                       "nodeset '%s' is listed in nodeset_files; change the config file instead", s->id);
    return true;
}

static void h_replace(gw_gateway *gw, gw_req *req, char **p) {
    gw_err err = {0};
    gw_nodesets *n = gw->nodesets;
    nodeset *old = get_or_404(gw, p[0], &err);
    const char *xml = NULL, *desc = NULL;
    size_t len = 0;
    if (!old || !editable(old, &err) || !upload_body(req, "NodesetReplace", NULL, &xml, &len, &desc, &err)) {
        gw_http_respond_err(req, &err);
        return;
    }
    parsed check;
    if (!parse_nodeset(xml, len, &check, &err)) {
        gw_http_respond_err(req, &err);
        return;
    }
    parsed_clear(&check);
    /* keep the old file until the new one is in */
    size_t old_len = 0;
    char *old_xml = read_file(old->file, &old_len);
    char *id = strdup(old->id), *old_desc = gw_strdup(old->description);
    uninstall(n, old);
    nodeset_free(old);
    nodeset *s = install(n, id, desc, xml, len, &err);
    if (!s && old_xml) {
        gw_err e2 = {0};
        if (!install(n, id, old_desc, old_xml, old_len, &e2)) GW_ERROR("nodeset '%s': cannot restore: %s", id, e2.message);
        gw_err_clear(&e2);
    }
    changed(gw, id, s ? "replaced" : "restored");
    if (!s) gw_http_respond_err(req, &err);
    else gw_http_respond_json(req, 200, detail_json(gw, s, false));
    free(old_xml);
    free(id);
    free(old_desc);
}

static void h_delete(gw_gateway *gw, gw_req *req, char **p) {
    gw_err err = {0};
    nodeset *s = get_or_404(gw, p[0], &err);
    if (!s || !editable(s, &err)) {
        gw_http_respond_err(req, &err);
        return;
    }
    char *id = strdup(s->id);
    uninstall(gw->nodesets, s);
    nodeset_free(s);
    changed(gw, id, "deleted");
    free(id);
    gw_http_add_header(req, "X-Note", NAMESPACE_NOTE);
    gw_http_respond(req, 204, NULL, NULL, 0);
}

const gw_api_route gw_api_nodeset_routes[] = {
    {"GET", PREFIX "/nodesets", GW_ROLE_VIEWER, h_list},
    {"POST", PREFIX "/nodesets", GW_ROLE_ADMIN, h_create},
    {"GET", PREFIX "/nodesets/{nid}", GW_ROLE_VIEWER, h_get},
    {"GET", PREFIX "/nodesets/{nid}/xml", GW_ROLE_VIEWER, h_xml},
    {"PUT", PREFIX "/nodesets/{nid}", GW_ROLE_ADMIN, h_replace},
    {"DELETE", PREFIX "/nodesets/{nid}", GW_ROLE_ADMIN, h_delete},
    {NULL, NULL, 0, NULL},
};
