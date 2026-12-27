/* Unit tests of the address quarantine (gw_quarantine.h) with a scripted connector kind, and of
 * the register ranges the modbus kind learns not to span. */
#define _GNU_SOURCE
#include <cJSON.h>
#include <pthread.h>
#include <unistd.h>

#include "gw_kind_modbus_holes.h"
#include "gw_quarantine.h"
#include "gw_test.h"
#include "gw_util.h"

/* A device that has every address but those starting with "no"; "slow" ones time out. */
typedef struct {
    int reads, asked;
    char last[256];
    bool broken, fixed;
} dev;

static bool dev_read(void *p, const char *const *a, size_t n, gw_value *out, gw_err *err) {
    dev *d = p;
    d->reads++;
    d->asked += (int)n;
    d->last[0] = 0;
    if (d->broken) return gw_fail(err, GW_E_IO, 0, "gone");
    for (size_t i = 0; i < n; i++) {
        if (strlen(d->last) + strlen(a[i]) + 2 < sizeof d->last) strcat(strcat(d->last, a[i]), " ");
        bool no = !strncmp(a[i], "no", 2) && !d->fixed, slow = !strncmp(a[i], "slow", 4);
        gw_value_init(&out[i], no || slow ? NULL : cJSON_CreateString(a[i]), no || slow ? GW_Q_BAD : GW_Q_GOOD);
        if (no || slow) out[i].status_detail = strdup(no ? "no such address" : "timeout");
        out[i].refused = no;
    }
    return true;
}

static const gw_conn_kind KIND = {.kind = "fake", .read = dev_read};

static gw_quar *quar(double s) {
    gw_quar *q = gw_quar_new();
    cJSON *c = cJSON_CreateObject();
    cJSON_AddNumberToObject(c, "quarantine_s", s);
    gw_quar_start(q, c);
    cJSON_Delete(c);
    return q;
}

/* Read "a b c"; the values as "a:good b:bad ..." compared with want. */
static bool reads(gw_quar *q, dev *d, bool poll, const char *list, const char *want) {
    gw_op *op = gw_op_new(GW_OP_READ, NULL, NULL);
    op->poll = poll;
    char *l = strdup(list), *sp = NULL;
    for (char *t = strtok_r(l, " ", &sp); t; t = strtok_r(NULL, " ", &sp)) gw_strv_push(&op->addresses, t);
    bool ok = gw_quar_read(q, NULL, &KIND, d, op);
    gw_sb sb = {0};
    gw_sb_add(&sb, ok ? "" : "failed");
    for (size_t i = 0; i < op->nvalues; i++) {
        const gw_value *v = &op->values[i];
        bool own = v->quality == GW_Q_BAD || gw_str_eq(cJSON_GetStringValue(v->value), op->addresses.v[i]);
        gw_sb_addf(&sb, "%s%s", i ? " " : "", !own ? "MIXED" : v->quality == GW_Q_GOOD ? "good" : v->status_detail);
    }
    char *got = gw_sb_take(&sb);
    bool same = !strcmp(got, want);
    if (!same) fprintf(stderr, "read %s: %s, not %s\n", list, got, want);
    free(got);
    free(l);
    gw_op_free(op);
    return same;
}

static int count(gw_quar *q) {
    cJSON *o = cJSON_CreateObject();
    gw_quar_status(q, o);
    int n = (int)gw_json_num(o, "quarantined", -1);
    CHECK((n > 0) == (cJSON_GetObjectItem(o, "quarantined_addresses") != NULL));
    cJSON_Delete(o);
    return n;
}

static void test_left_out(void) {
    gw_quar *q = quar(60);
    dev d = {0};
    CHECK(reads(q, &d, true, "a no1 b slow", "good no such address good timeout"));
    CHECK(count(q) == 1); /* a timeout is not a refusal */
    CHECK(reads(q, &d, true, "a no1 b slow", "good no such address good timeout"));
    CHECK_STR(d.last, "a b slow ");
    CHECK(reads(q, &d, true, "no1 c", "no such address good")); /* another poll with the same address */
    CHECK_STR(d.last, "c ");
    /* a read that is not a poll asks, and an answer ends the quarantine */
    CHECK(reads(q, &d, false, "no1 no2", "no such address no such address"));
    CHECK_STR(d.last, "no1 no2 ");
    CHECK(count(q) == 1);
    d.fixed = true;
    CHECK(reads(q, &d, false, "no1", "good") && count(q) == 0);
    CHECK(reads(q, &d, true, "a no1", "good good"));
    /* a failed read changes nothing */
    d.fixed = false;
    CHECK(reads(q, &d, true, "a no1", "good no such address") && count(q) == 1);
    d.broken = true;
    CHECK(reads(q, &d, true, "a no1", "failed") && count(q) == 1);
    gw_quar_free(q);
}

static void test_all_refused(void) {
    gw_quar *q = quar(60);
    dev d = {0};
    CHECK(reads(q, &d, true, "no1 no2 no3", "no such address no such address no such address") && d.asked == 3);
    /* one is still asked: a dead connection must be noticed */
    CHECK(reads(q, &d, true, "no1 no2 no3", "no such address no such address no such address") && d.asked == 4 && d.reads == 2);
    d.broken = true;
    CHECK(reads(q, &d, true, "no1 no2 no3", "failed"));
    CHECK(reads(q, &d, true, "", "failed"));
    gw_quar_free(q);
}

static void test_ends(void) {
    gw_quar *q = quar(60);
    dev d = {0};
    CHECK(reads(q, &d, true, "a no1 no2", "good no such address no such address") && count(q) == 2);
    gw_quar_written(q, "no1");
    gw_quar_written(q, "never seen");
    CHECK(count(q) == 1);
    gw_quar_clear(q);
    CHECK(count(q) == 0);
    CHECK(reads(q, &d, true, "a no1", "good no such address"));
    CHECK_STR(d.last, "a no1 ");
    gw_quar_free(q);
    /* 0: off */
    q = quar(0);
    CHECK(reads(q, &d, true, "a no1", "good no such address") && count(q) == 0);
    CHECK(reads(q, &d, true, "a no1", "good no such address"));
    CHECK_STR(d.last, "a no1 ");
    gw_quar_free(q);
}

static void test_backoff(void) {
    gw_quar *q = quar(0.2);
    dev d = {0};
    CHECK(reads(q, &d, true, "a no1 no1", "good no such address no such address")); /* twice in one poll counts once */
    int64_t t0 = gw_mono_ms();
    int64_t at[3] = {0};
    int n = 0;
    while (n < 3 && gw_mono_ms() - t0 < 5000) {
        CHECK(reads(q, &d, true, "a no1", "good no such address"));
        if (strstr(d.last, "no1")) at[n++] = gw_mono_ms() - t0;
        usleep(5000);
    }
    /* asked again after 0.2, 0.4 and 0.8 s more */
    CHECK(n == 3 && at[0] >= 195 && at[1] - at[0] >= 395 && at[2] - at[1] >= 795);
    gw_quar_free(q);
}

static void *status_main(void *arg) {
    for (int i = 0; i < 2000; i++) {
        cJSON *o = cJSON_CreateObject(); /* not count(): the checks are the main thread's */
        gw_quar_status(arg, o);
        cJSON_Delete(o);
        if (i % 7 == 0) gw_quar_clear(arg);
    }
    return NULL;
}

static void test_threads(void) {
    gw_quar *q = quar(60);
    dev d = {0};
    pthread_t th;
    pthread_create(&th, NULL, status_main, q);
    for (int i = 0; i < 2000; i++) CHECK(reads(q, &d, true, "a no1 b no2", "good no such address good no such address"));
    pthread_join(th, NULL);
    gw_quar_free(q);
}

static void test_status_list(void) {
    gw_quar *q = quar(60);
    dev d = {0};
    gw_sb a = {0}, w = {0};
    for (int i = 0; i < 50; i++) {
        gw_sb_addf(&a, "%sno%d", i ? " " : "", i);
        gw_sb_addf(&w, "%sno such address", i ? " " : "");
    }
    char *as = gw_sb_take(&a), *ws = gw_sb_take(&w);
    CHECK(reads(q, &d, true, as, ws) && count(q) == 50);
    cJSON *o = cJSON_CreateObject();
    gw_quar_status(q, o);
    const cJSON *l = cJSON_GetObjectItem(o, "quarantined_addresses");
    CHECK(cJSON_GetArraySize(l) == 20);
    CHECK_STR(gw_json_str(cJSON_GetArrayItem(l, 0), "reason", ""), "no such address");
    CHECK(gw_json_str(cJSON_GetArrayItem(l, 0), "retry_at", NULL) != NULL);
    cJSON_Delete(o);
    free(as);
    free(ws);
    gw_quar_free(q);
}

static void test_modbus_holes(void) {
    mbh_holes h = {0};
    CHECK(!mbh_hit(&h, 1, 0, 65536));
    mbh_add(&h, 1, 100, 102);
    mbh_add(&h, 1, 50, 51);
    mbh_add(&h, 2, 7, 9);
    mbh_add(&h, 1, 5, 5); /* empty: nothing */
    CHECK(h.n == 3);
    CHECK(mbh_hit(&h, 1, 101, 110) && mbh_hit(&h, 1, 0, 101) && mbh_hit(&h, 1, 50, 51));
    CHECK(!mbh_hit(&h, 1, 102, 200) && !mbh_hit(&h, 1, 51, 100) && !mbh_hit(&h, 2, 50, 51) && !mbh_hit(&h, 1, 100, 100));
    mbh_add(&h, 1, 51, 100); /* joins its neighbours */
    CHECK(h.n == 2 && mbh_hit(&h, 1, 75, 76) && !mbh_hit(&h, 1, 102, 103) && !mbh_hit(&h, 1, 49, 50));
    mbh_free(&h);
    /* against a plain bitmap */
    bool map[3][400] = {{0}};
    unsigned r = 12345;
    bool same = true;
    for (int i = 0; i < 3000; i++) {
        r = r * 1103515245u + 12345u;
        int sp = (int)(r >> 16) % 3, s = (int)(r >> 8) % 390, e = s + 1 + (int)(r >> 20) % 9;
        if (i % 10 == 0) {
            mbh_add(&h, sp, s, e);
            for (int k = s; k < e; k++) map[sp][k] = true;
        }
        bool want = false;
        for (int k = s; k < e; k++) want |= map[sp][k];
        same = same && mbh_hit(&h, sp, s, e) == want;
        for (size_t k = 1; k < h.n; k++)
            same = same && (h.v[k - 1].space < h.v[k].space || h.v[k - 1].end < h.v[k].start);
        if (i % 1000 == 999) {
            mbh_free(&h);
            memset(map, 0, sizeof map);
        }
    }
    CHECK(same);
    for (int i = 0; i < 2 * MBH_MAX; i++) mbh_add(&h, 1, 3 * i, 3 * i + 1);
    CHECK(h.n <= MBH_MAX && mbh_hit(&h, 1, 3 * (2 * MBH_MAX - 1), 3 * (2 * MBH_MAX - 1) + 1));
    mbh_free(&h);
}

int main(void) {
    RUN(test_left_out);
    RUN(test_all_refused);
    RUN(test_ends);
    RUN(test_backoff);
    RUN(test_threads);
    RUN(test_status_list);
    RUN(test_modbus_holes);
    TEST_MAIN_END();
}
