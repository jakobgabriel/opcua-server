/* Small helpers shared by the gateway: time, strings, JSON, matching, hashing, encoding. */
#ifndef GW_UTIL_H
#define GW_UTIL_H

#include <cJSON.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* ---- time: milliseconds since the Unix epoch (UTC) ---- */
int64_t gw_now_ms(void);
int64_t gw_mono_ms(void);                       /* monotonic clock */
const char *gw_ts_format(int64_t ms, char buf[32]); /* "2026-12-11T10:00:00.000Z" */
/* RFC 3339 string, or epoch seconds / milliseconds (numbers > 1e11 are ms). */
bool gw_ts_parse_str(const char *s, int64_t *ms);
bool gw_ts_parse(const cJSON *v, int64_t *ms);
/* Unix milliseconds of years 1 to 9999: what a timestamp from outside may be (others are refused) */
#define GW_TS_MIN (-62135596800000LL)
#define GW_TS_MAX 253402300799999LL
static inline bool gw_ts_ok(double ms) { return ms >= (double)GW_TS_MIN && ms <= (double)GW_TS_MAX; }

/* ---- strings ---- */
char *gw_strdup(const char *s);                 /* NULL-safe */
char *gw_strndup(const char *s, size_t n);
char *gw_bytes_str(const void *data, size_t len);
char *gw_printf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
bool gw_str_eq(const char *a, const char *b);   /* NULL-safe */
bool gw_starts_with(const char *s, const char *prefix);
bool gw_ends_with(const char *s, const char *suffix);
void gw_free_ptr(void *pp);                     /* free(*(void**)pp); *pp = NULL */

typedef struct {
    char *buf;
    size_t len, cap;
} gw_sb;
void gw_sb_add(gw_sb *sb, const char *s);
void gw_sb_addn(gw_sb *sb, const char *s, size_t n);
void gw_sb_addf(gw_sb *sb, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void gw_sb_addc(gw_sb *sb, char c);
char *gw_sb_take(gw_sb *sb);                    /* returns "" for an empty builder */
void gw_sb_free(gw_sb *sb);

/* A '/'-split list of segments. */
typedef struct {
    char **v;
    size_t n;
} gw_strv;
void gw_strv_push(gw_strv *sv, const char *s);
void gw_strv_free(gw_strv *sv);
gw_strv gw_split(const char *s, char sep, bool drop_empty);
char *gw_join(const gw_strv *sv, const char *sep);

/* ---- JSON ---- */
/* RFC 6901 pointer; returns a borrowed node or NULL. "" and "/" return doc. */
cJSON *gw_json_pointer(cJSON *doc, const char *pointer);
char *gw_json_pointer_escape(const char *key);  /* "~" -> "~0", "/" -> "~1" */
const char *gw_json_str(const cJSON *obj, const char *key, const char *def);
double gw_json_num(const cJSON *obj, const char *key, double def);
bool gw_json_bool(const cJSON *obj, const char *key, bool def);
bool gw_json_is_int(const cJSON *v);           /* a number with an integral value */
/* Floats: numbers written with a fraction or exponent keep that (cJSON_FloatHint). */
cJSON *gw_json_float(double d);
bool gw_json_is_float(const cJSON *v);          /* float-hinted or non-integral */
char *gw_json_print(const cJSON *v);           /* compact; never NULL */
cJSON *gw_json_dup(const cJSON *v);             /* deep copy, NULL-safe */
bool gw_json_equal(const cJSON *a, const cJSON *b);
/* Merge: a new object with all of base's keys overridden by over's. */
cJSON *gw_json_merge(const cJSON *base, const cJSON *over);

/* ---- matching ---- */
/* fnmatch-style: '*' also crosses '/', '?' one char, [..] classes. */
bool gw_glob(const char *pattern, const char *name);
bool gw_glob_any(const cJSON *patterns, const char *name); /* array of strings; NULL/empty -> false */
bool gw_selected(const char *name, const cJSON *include, const cJSON *exclude);
/* MQTT filter match with '+' and '#'. */
bool gw_topic_match(const char *filter, const char *topic);
bool gw_topic_has_wildcard(const char *t);
/* Levels of `topic` matched by wildcards of `filter` joined by '/', or NULL when no match. */
char *gw_topic_wildcard_rest(const char *filter, const char *topic);

/* ---- hashing and encoding ---- */
void gw_sha256(const void *data, size_t len, uint8_t out[32]);
void gw_sha256_hex(const char *s, char out[65]);
bool gw_consttime_eq(const char *a, const char *b);
char *gw_base64_encode(const uint8_t *data, size_t len, bool url);
uint8_t *gw_base64_decode(const char *s, size_t *len, bool url); /* NULL on bad input */
bool gw_is_uuid(const char *s);
void gw_uuid_lower(const char *in, char out[37]);
void gw_random_hex(char *out, size_t nbytes);   /* writes 2*nbytes chars + NUL */

/* ---- string-keyed hash map (keys copied, values borrowed) ---- */
typedef struct gw_map gw_map;
gw_map *gw_map_new(void);
void gw_map_free(gw_map *m);            /* frees the keys, not the values */
void *gw_map_get(const gw_map *m, const char *key);
bool gw_map_has(const gw_map *m, const char *key);
void gw_map_set(gw_map *m, const char *key, void *value);
void *gw_map_del(gw_map *m, const char *key); /* returns the removed value */
size_t gw_map_count(const gw_map *m);
/* Iterate: for (size_t i = 0; gw_map_next(m, &i, &k, &v);) ... (do not modify meanwhile) */
bool gw_map_next(const gw_map *m, size_t *it, const char **key, void **value);
gw_strv gw_map_keys_sorted(const gw_map *m);

/* ---- logging (uses the server's log level) ---- */
typedef enum { GW_LOG_DEBUG, GW_LOG_INFO, GW_LOG_WARN, GW_LOG_ERROR } gw_log_level;
/* hub.limits: sizes and delays of the gateway, set once from the config before it starts */
typedef struct {
    size_t http_max_body_bytes;   /* larger request bodies: 413 */
    size_t ws_max_message_bytes;  /* WebSocket API and websocket connector */
    size_t ws_client_queue;       /* queued messages per API client before it is dropped */
    size_t route_queue;           /* values queued per route (oldest dropped) */
    int bridge_max_inflight;      /* writes in flight per bridge */
    int state_save_delay_ms;      /* persistence: delay after a change */
} gw_limits_t;
extern gw_limits_t gw_limits;

void gw_log_set_level(gw_log_level l);
bool gw_log_level_parse(const char *s, gw_log_level *out); /* trace|debug|info|warn(ing)|error|fatal */
void gw_log_set_json(bool json);                           /* one JSON object per line on stderr */
bool gw_log_is_json(void);
/* Writes one line: text "[ts] level/category-or-source\tmsg" or JSON {ts,level,source,category,msg}.
 * Trailing newlines of msg are dropped. Thread-safe; the server's logger uses it too. */
void gw_log_write(const char *level, const char *source, const char *category, const char *msg);
void gw_log(gw_log_level l, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
#define GW_DEBUG(...) gw_log(GW_LOG_DEBUG, __VA_ARGS__)
#define GW_INFO(...) gw_log(GW_LOG_INFO, __VA_ARGS__)
#define GW_WARN(...) gw_log(GW_LOG_WARN, __VA_ARGS__)
#define GW_ERROR(...) gw_log(GW_LOG_ERROR, __VA_ARGS__)

#endif
