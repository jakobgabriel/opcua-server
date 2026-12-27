/* Unit tests of the write queue of a device connector (gw_wqueue.h) and of the offline queue (gw_outbox.h). */
#define _GNU_SOURCE
#include <cJSON.h>
#include <pthread.h>

#include "gw_outbox.h"
#include "gw_test.h"
#include "gw_util.h"
#include "gw_wqueue.h"

static gw_wqueue *queue(const char *writes) {
    char *t = gw_printf("{\"writes\":%s}", writes);
    cJSON *c = cJSON_Parse(t);
    gw_wqueue *q = gw_wqueue_new(c);
    cJSON_Delete(c);
    free(t);
    return q;
}

/* "a=5": a write of that JSON value; "a=5!": it must be kept; "a=5#8": with options; "m()": a call. */
static gw_op *parse(const char *s, bool *keep) {
    char *t = strdup(s), *eq = strchr(t, '='), *hash = strchr(t, '#');
    gw_op *op = gw_op_new(eq ? GW_OP_WRITE : GW_OP_CALL, NULL, NULL);
    *keep = t[strlen(t) - 1] == '!';
    if (*keep) t[strlen(t) - 1] = 0;
    if (hash) {
        op->options = cJSON_CreateObject();
        cJSON_AddNumberToObject(op->options, "priority", atoi(hash + 1));
        *hash = 0;
    }
    if (eq) {
        *eq = 0;
        gw_value_init(&op->value, cJSON_Parse(eq + 1), GW_Q_GOOD);
    }
    op->address = strdup(t);
    free(t);
    return op;
}

static char *text(const gw_op *op) {
    if (op->type == GW_OP_CALL) return strdup(op->address);
    char *v = gw_json_print(op->value.value), *s = gw_printf("%s=%s", op->address, v);
    free(v);
    return s;
}

/* Push the list, take everything: what is left, and in *dropped what went. */
static bool sends(const char *writes, const char *list, const char *want, const char *want_dropped) {
    gw_wqueue *q = queue(writes);
    gw_sb sent = {0}, dropped = {0};
    gw_sb_add(&sent, "");
    gw_sb_add(&dropped, "");
    char *l = strdup(list), *sp = NULL;
    for (char *t = strtok_r(l, " ", &sp); t; t = strtok_r(NULL, " ", &sp)) {
        bool keep;
        gw_op *op = parse(t, &keep), *old = gw_wqueue_push(q, op, keep);
        if (!old) continue;
        char *s = text(old);
        gw_sb_addf(&dropped, "%s%s", dropped.len ? " " : "", s);
        free(s);
        gw_op_free(old);
    }
    free(l);
    for (gw_op *op; (op = gw_wqueue_take(q));) {
        char *s = text(op);
        gw_sb_addf(&sent, "%s%s", sent.len ? " " : "", s);
        free(s);
        gw_op_free(op);
    }
    gw_wqueue_free(q);
    char *a = gw_sb_take(&sent), *b = gw_sb_take(&dropped);
    bool ok = !strcmp(a, want) && !strcmp(b, want_dropped);
    if (!ok) fprintf(stderr, "  %s\n  sent    %s\n  want    %s\n  dropped %s\n  want    %s\n", list, a, want, b, want_dropped);
    free(a);
    free(b);
    return ok;
}

#define ON "{\"coalesce\":true}"

static void test_order(void) {
    CHECK(sends("{}", "a=5 a=6 a=7", "a=5 a=6 a=7", ""));
    CHECK(sends(ON, "a=5 a=6 a=7", "a=7", "a=5 a=6"));
    CHECK(sends(ON, "a=5 b=5 a=6 b=6 c=9", "a=6 b=6 c=9", "a=5 b=5"));
    /* two spellings of one address: the last write of all still comes last */
    CHECK(sends(ON, "DB1.DBW0=5 db1.dbw0=6 DB1.DBW0=7", "db1.dbw0=6 DB1.DBW0=7", "DB1.DBW0=5"));
    /* pulses, also as numbers, texts and inside arrays and structures */
    CHECK(sends(ON, "a=true a=false a=true", "a=true a=false a=true", ""));
    CHECK(sends(ON, "a=1 a=0 a=1", "a=1 a=0 a=1", ""));
    CHECK(sends(ON, "a=\"ON\" a=\"off\"", "a=\"ON\" a=\"off\"", ""));
    CHECK(sends(ON, "a=[5,true] a=[6,true]", "a=[5,true] a=[6,true]", ""));
    CHECK(sends(ON, "a={\"x\":{\"go\":false}} a={\"x\":{\"go\":true}}", "a={\"x\":{\"go\":false}} a={\"x\":{\"go\":true}}", ""));
    CHECK(sends(ON, "a=[5,6] a=[7,8]", "a=[7,8]", "a=[5,6]"));
    CHECK(sends(ON, "a=\"5\" a=\"x\" a=null", "a=null", "a=\"5\" a=\"x\""));
    /* what was set before a trigger is not dropped for what comes after it */
    CHECK(sends(ON, "r=5 go=true r=6 go=true r=7 r=8", "r=5 go=true r=6 go=true r=8", "r=7"));
    CHECK(sends(ON, "r=5 start r=6 r=7", "r=5 start r=7", "r=6"));
    CHECK(sends("{\"coalesce\":true,\"ordered\":[\"cmd*\"]}", "r=5 cmd1=8 r=6 cmd1=9 r=7 r=8", "r=5 cmd1=8 r=6 cmd1=9 r=8", "r=7"));
    /* a write that must run is not dropped, but is no trigger */
    CHECK(sends(ON, "b=5 a=5! a=6 a=7 b=6", "a=5 a=7 b=6", "a=6 b=5"));
    CHECK(sends(ON, "a=5#8 a=6#16 a=7#16 a=8", "a=5 a=7 a=8", "a=6"));
}

static void test_config(void) {
    gw_wqueue *q = queue("{\"priority\":\"writes\"}");
    CHECK(gw_wqueue_first(q));
    bool keep;
    CHECK(!gw_wqueue_push(q, parse("a=5", &keep), false) && !gw_wqueue_push(q, parse("a=6", &keep), false));
    cJSON *c = cJSON_Parse("{\"writes\":{\"coalesce\":true}}");
    gw_wqueue_configure(q, c);
    cJSON_Delete(c);
    CHECK(!gw_wqueue_first(q));
    gw_op *old = gw_wqueue_push(q, parse("a=7", &keep), false);
    CHECK(old && old->value.value->valuedouble == 6);
    gw_op_free(old);
    gw_wqueue_free(q); /* with two waiting */
    cJSON *s = gw_wqueue_schema();
    CHECK(s != NULL);
    cJSON_Delete(s);
}

#define MANY 100000

static void *taker(void *arg) {
    gw_wqueue *q = arg;
    int last[10] = {0}, bad = 0;
    for (bool end = false; !end;) {
        gw_op *op = gw_wqueue_take(q);
        if (!op) continue;
        if (op->type == GW_OP_CALL) {
            end = true;
        } else {
            int a = op->address[0] - '0', v = (int)op->value.value->valuedouble;
            if (v <= last[a]) bad++;
            last[a] = v;
        }
        gw_op_free(op);
    }
    for (int a = 0; a < 10; a++) bad += last[a] != MANY - 10 + a + 2; /* the last value of each arrived */
    return (void *)(intptr_t)bad;
}

static void test_threads(void) {
    gw_wqueue *q = queue(ON);
    pthread_t th;
    pthread_create(&th, NULL, taker, q);
    for (int i = 0; i < MANY; i++) {
        gw_op *op = gw_op_new(GW_OP_WRITE, NULL, NULL);
        op->address = gw_printf("%d", i % 10);
        gw_value_init(&op->value, cJSON_CreateNumber(i + 2), GW_Q_GOOD);
        gw_op *old = gw_wqueue_push(q, op, false);
        if (old) gw_op_free(old);
    }
    bool keep;
    gw_wqueue_push(q, parse("end", &keep), false);
    void *bad;
    pthread_join(th, &bad);
    CHECK(bad == NULL);
    gw_wqueue_free(q);
    /* many addresses wait: finding the one to drop does not go through all of them */
    q = queue(ON);
    int64_t t0 = gw_mono_ms();
    int dropped = 0;
    for (int i = 0; i < 2 * MANY; i++) {
        gw_op *op = gw_op_new(GW_OP_WRITE, NULL, NULL);
        op->address = gw_printf("DB1.DBD%d", i % MANY);
        gw_value_init(&op->value, cJSON_CreateNumber(i + 2), GW_Q_GOOD);
        gw_op *old = gw_wqueue_push(q, op, false);
        if (!old) continue;
        dropped++;
        gw_op_free(old);
    }
    CHECK(dropped == MANY && gw_mono_ms() - t0 < 5000);
    gw_wqueue_free(q);
}

static bool box_push(gw_outbox *o, const char *s, size_t limit) {
    bool keep;
    gw_op *op = parse(s, &keep);
    bool dropped = gw_outbox_push(o, op, limit);
    gw_op_free(op);
    return dropped;
}

static bool box_pop(gw_outbox *o, const char *want) {
    gw_op *op = gw_op_new(GW_OP_WRITE, NULL, NULL);
    char *s = gw_outbox_pop(o, op) ? text(op) : strdup("none");
    bool ok = !strcmp(s, want);
    free(s);
    gw_op_free(op);
    return ok;
}

static void test_outbox(void) {
    gw_outbox *o = gw_outbox_new();
    CHECK(box_pop(o, "none") && gw_outbox_len(o) == 0);
    CHECK(!box_push(o, "a=1", 3) && !box_push(o, "a=2#8", 3) && !box_push(o, "a=3", 3) && box_push(o, "a=4", 3));
    CHECK(gw_outbox_len(o) == 3 && box_pop(o, "a=2"));
    CHECK(!box_push(o, "a=5", 5) && !box_push(o, "a=6", 5) && gw_outbox_len(o) == 4); /* larger, with the ring wrapped */
    CHECK(box_push(o, "a=7", 2) && gw_outbox_len(o) == 2);                            /* smaller: the newest stay */
    CHECK(box_pop(o, "a=6") && box_pop(o, "a=7") && box_pop(o, "none"));
    box_push(o, "a=8", 2);
    gw_outbox_free(o);
}

int main(void) {
    RUN(test_order);
    RUN(test_config);
    RUN(test_threads);
    RUN(test_outbox);
    TEST_MAIN_END();
}
