/* The gateway's actor loop: one thread that owns all gateway state. Other threads
 * (OPC UA server callbacks, HTTP, connector I/O) never touch that state directly;
 * they post closures here. */
#ifndef GW_LOOP_H
#define GW_LOOP_H

#include <stdbool.h>
#include <stdint.h>

typedef struct gw_loop gw_loop;
typedef void (*gw_fn)(void *arg);

gw_loop *gw_loop_new(void);
bool gw_loop_start(gw_loop *l);   /* spawns the thread */
void gw_loop_stop(gw_loop *l);    /* runs queued tasks, then joins the thread */
void gw_loop_free(gw_loop *l);
bool gw_loop_in_thread(const gw_loop *l);

/* Queue fn(arg) to run on the loop thread. Safe from any thread. */
void gw_loop_post(gw_loop *l, gw_fn fn, void *arg);
/* Run fn(arg) on the loop thread and wait for it (runs inline when already on it). */
void gw_loop_call(gw_loop *l, gw_fn fn, void *arg);

/* Timers fire on the loop thread. repeat_ms 0 = one-shot. Returns an id > 0.
 * `cleanup` (optional) is called with arg when the timer is cancelled or a
 * one-shot timer has fired. */
uint64_t gw_loop_timer(gw_loop *l, int64_t delay_ms, int64_t repeat_ms, gw_fn fn, void *arg, gw_fn cleanup);
void gw_loop_cancel(gw_loop *l, uint64_t id); /* safe from any thread; 0 is ignored */

#endif
