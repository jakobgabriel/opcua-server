/* Internal to the "s7plus" connector kind (gw_kind_s7plus*.c): the instance, the symbol cache
 * and the helpers its parts share. */
#ifndef GW_KIND_S7PLUS_INT_H
#define GW_KIND_S7PLUS_INT_H

#include "gw_conn.h"
#include "gw_s7plus.h"
#include "gw_s7plus_conn.h"

/* An unknown symbol reloads the catalog (the program may have been downloaded), at
 * most every CATALOG_REFRESH_MS. On a big PLC a reload takes a while and holds up the
 * polling, so while reloads find nothing new the wait doubles up to CATALOG_REFRESH_MAX_MS. */
#define CATALOG_REFRESH_MS 30000
#define CATALOG_REFRESH_MAX_MS 600000
#define CACHE_MAX 20000
#define BROWSE_MAX 10000 /* elements listed of an array; the API pages them */
#define COMPOSITE_MAX 2000 /* values in one struct or array read as JSON */

/* A resolved symbol, cached by address. */
typedef enum { SYM_LEAF, SYM_DTL, SYM_STRUCT, SYM_ARRAY } sym_kind;
typedef struct {
    sym_kind kind;
    uint8_t sdt;
    uint16_t slen;
    uint32_t offset;
    uint32_t area;
    uint32_t lids[66];
    size_t nlids;
    uint32_t dtl[8]; /* SYM_DTL: the members' ids, appended to lids */
    char *canon;     /* "DB".a.b[1] */
} sym;

typedef struct {
    gw_conn_ctx *x;
    s7p_conn *c;
    char *where;
    int timeout_ms;
    bool broken;
    /* catalog */
    s7p_db *dbs;
    size_t ndbs;
    uint32_t *ti; /* type-info id per data block, 0 when it has none */
    s7p_types types;
    int64_t catalog_at;
    int64_t refresh_ms;    /* the wait before the next reload */
    uint64_t fingerprint; /* of the catalog, to tell whether a reload changed it */
    gw_map *cache;
} s7pc;

void s7pk_cache_clear(s7pc *c);
void s7pk_bad(gw_value *v, const char *why);
bool s7pk_lost(s7pc *c, gw_err *err);
bool s7pk_call(s7pc *c, uint16_t fn, const s7p_buf *payload, s7p_buf *reply, uint16_t *rfn, int timeout_ms,
               gw_err *err);
void s7pk_item_why(uint64_t e, char *b, size_t n);
int s7pk_get_multi(s7pc *c, const s7p_item *it, s7p_result *res, size_t n, gw_err *err);
int s7pk_find_db(const s7pc *c, const char *name);
sym *s7pk_resolve(s7pc *c, const char *address, char **why, bool *lost_conn, gw_err *err);
bool s7pk_read_values(void *p, const char *const *addresses, size_t n, gw_value *out, gw_err *err);
bool s7pk_write_value(void *p, const char *address, const gw_value *v, const cJSON *options, gw_err *err);
bool s7pk_read_composite(s7pc *c, const char *address, gw_value *out, gw_err *err);
cJSON *s7pk_browse_page(void *p, const char *node, const char *filter, size_t offset, size_t limit, size_t *total,
                        gw_err *err);
cJSON *s7pk_browse(void *p, const char *node, gw_err *err);
cJSON *s7pk_describe(void *p, const char *address, gw_err *err);

#endif
