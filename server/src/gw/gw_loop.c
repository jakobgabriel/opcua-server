#define _GNU_SOURCE
#include "gw_loop.h"

#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "gw_util.h"

typedef struct task {
    gw_fn fn;
    void *arg;
    struct task *next;
} task;

typedef struct timer {
    uint64_t id;
    int64_t due, repeat;
    gw_fn fn, cleanup;
    void *arg;
    struct timer *next;
} timer;

struct gw_loop {
    pthread_t thread;
    pthread_mutex_t mu;
    pthread_cond_t cv;
    task *head, *tail;
    timer *timers; /* sorted by due */
    timer *firing; /* the timer whose callback is running */
    uint64_t next_id;
    bool running, stopping, started;
};

static void insert_timer(gw_loop *l, timer *t) {
    timer **pp = &l->timers;
    while (*pp && (*pp)->due <= t->due) pp = &(*pp)->next;
    t->next = *pp;
    *pp = t;
}

static void *run(void *arg) {
    gw_loop *l = arg;
    pthread_mutex_lock(&l->mu);
    for (;;) {
        if (l->head) {
            task *t = l->head;
            l->head = t->next;
            if (!l->head) l->tail = NULL;
            pthread_mutex_unlock(&l->mu);
            t->fn(t->arg);
            free(t);
            pthread_mutex_lock(&l->mu);
            continue;
        }
        int64_t now = gw_mono_ms();
        if (l->timers && l->timers->due <= now) {
            timer *t = l->timers;
            l->timers = t->next;
            uint64_t id = t->id;
            l->firing = t;
            pthread_mutex_unlock(&l->mu);
            t->fn(t->arg);
            pthread_mutex_lock(&l->mu);
            l->firing = NULL;
            /* the callback may have cancelled itself: id is then 0 */
            if (t->repeat > 0 && t->id == id) {
                t->due = now + t->repeat;
                insert_timer(l, t);
            } else {
                if (t->cleanup) {
                    pthread_mutex_unlock(&l->mu);
                    t->cleanup(t->arg);
                    pthread_mutex_lock(&l->mu);
                }
                free(t);
            }
            continue;
        }
        if (l->stopping) break;
        if (l->timers) {
            int64_t wait = l->timers->due - now;
            struct timespec ts;
            clock_gettime(CLOCK_MONOTONIC, &ts);
            ts.tv_sec += wait / 1000;
            ts.tv_nsec += (wait % 1000) * 1000000;
            if (ts.tv_nsec >= 1000000000) {
                ts.tv_sec++;
                ts.tv_nsec -= 1000000000;
            }
            pthread_cond_timedwait(&l->cv, &l->mu, &ts);
        } else {
            pthread_cond_wait(&l->cv, &l->mu);
        }
    }
    pthread_mutex_unlock(&l->mu);
    return NULL;
}

gw_loop *gw_loop_new(void) {
    gw_loop *l = calloc(1, sizeof *l);
    pthread_mutex_init(&l->mu, NULL);
    pthread_condattr_t ca;
    pthread_condattr_init(&ca);
    pthread_condattr_setclock(&ca, CLOCK_MONOTONIC);
    pthread_cond_init(&l->cv, &ca);
    pthread_condattr_destroy(&ca);
    l->next_id = 1;
    return l;
}

bool gw_loop_start(gw_loop *l) {
    l->running = true;
    if (pthread_create(&l->thread, NULL, run, l) != 0) return false;
    pthread_setname_np(l->thread, "gateway");
    l->started = true;
    return true;
}

void gw_loop_stop(gw_loop *l) {
    if (!l->started) return;
    pthread_mutex_lock(&l->mu);
    l->stopping = true;
    pthread_cond_signal(&l->cv);
    pthread_mutex_unlock(&l->mu);
    pthread_join(l->thread, NULL);
    l->started = false;
}

void gw_loop_free(gw_loop *l) {
    if (!l) return;
    gw_loop_stop(l);
    for (task *t = l->head; t;) {
        task *n = t->next;
        free(t);
        t = n;
    }
    for (timer *t = l->timers; t;) {
        timer *n = t->next;
        if (t->cleanup) t->cleanup(t->arg);
        free(t);
        t = n;
    }
    pthread_mutex_destroy(&l->mu);
    pthread_cond_destroy(&l->cv);
    free(l);
}

bool gw_loop_in_thread(const gw_loop *l) { return l->started && pthread_equal(pthread_self(), l->thread); }

void gw_loop_post(gw_loop *l, gw_fn fn, void *arg) {
    task *t = calloc(1, sizeof *t);
    t->fn = fn;
    t->arg = arg;
    pthread_mutex_lock(&l->mu);
    if (l->tail) l->tail->next = t;
    else l->head = t;
    l->tail = t;
    pthread_cond_signal(&l->cv);
    pthread_mutex_unlock(&l->mu);
}

typedef struct {
    gw_fn fn;
    void *arg;
    bool done;
    pthread_mutex_t mu;
    pthread_cond_t cv;
} sync_call;

static void run_sync(void *p) {
    sync_call *c = p;
    c->fn(c->arg);
    pthread_mutex_lock(&c->mu);
    c->done = true;
    pthread_cond_signal(&c->cv);
    pthread_mutex_unlock(&c->mu);
}

void gw_loop_call(gw_loop *l, gw_fn fn, void *arg) {
    if (!l->started || gw_loop_in_thread(l)) {
        fn(arg);
        return;
    }
    sync_call c = {.fn = fn, .arg = arg};
    pthread_mutex_init(&c.mu, NULL);
    pthread_cond_init(&c.cv, NULL);
    gw_loop_post(l, run_sync, &c);
    pthread_mutex_lock(&c.mu);
    while (!c.done) pthread_cond_wait(&c.cv, &c.mu);
    pthread_mutex_unlock(&c.mu);
    pthread_mutex_destroy(&c.mu);
    pthread_cond_destroy(&c.cv);
}

uint64_t gw_loop_timer(gw_loop *l, int64_t delay_ms, int64_t repeat_ms, gw_fn fn, void *arg, gw_fn cleanup) {
    timer *t = calloc(1, sizeof *t);
    t->due = gw_mono_ms() + (delay_ms > 0 ? delay_ms : 0);
    t->repeat = repeat_ms;
    t->fn = fn;
    t->arg = arg;
    t->cleanup = cleanup;
    pthread_mutex_lock(&l->mu);
    t->id = l->next_id++;
    uint64_t id = t->id;
    insert_timer(l, t);
    pthread_cond_signal(&l->cv);
    pthread_mutex_unlock(&l->mu);
    return id;
}

void gw_loop_cancel(gw_loop *l, uint64_t id) {
    if (!id) return;
    timer *found = NULL;
    pthread_mutex_lock(&l->mu);
    for (timer **pp = &l->timers; *pp; pp = &(*pp)->next) {
        if ((*pp)->id == id) {
            found = *pp;
            *pp = found->next;
            break;
        }
    }
    if (!found && l->firing && l->firing->id == id) l->firing->id = 0; /* cancelled from its own callback */
    pthread_mutex_unlock(&l->mu);
    if (found) {
        if (found->cleanup) found->cleanup(found->arg);
        free(found);
    }
}
