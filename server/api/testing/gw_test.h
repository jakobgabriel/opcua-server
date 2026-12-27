/* Minimal test harness for the gateway unit and integration tests. */
#ifndef GW_TEST_H
#define GW_TEST_H

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int gw_t_failed, gw_t_checks;

#define CHECK(cond)                                                                 \
    do {                                                                            \
        gw_t_checks++;                                                              \
        if (!(cond)) {                                                              \
            gw_t_failed++;                                                          \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); \
        }                                                                           \
    } while (0)

/* CHECK with a printf message instead of the condition's text */
#define CHECKM(cond, ...)                                              \
    do {                                                               \
        gw_t_checks++;                                                 \
        if (!(cond)) {                                                 \
            gw_t_failed++;                                             \
            fprintf(stderr, "%s:%d: CHECK failed: ", __FILE__, __LINE__); \
            fprintf(stderr, __VA_ARGS__);                              \
            fputc('\n', stderr);                                       \
        }                                                              \
    } while (0)

#define CHECK_STR(a, b)                                                                          \
    do {                                                                                         \
        const char *_a = (a), *_b = (b);                                                         \
        gw_t_checks++;                                                                           \
        if (!_a || !_b || strcmp(_a, _b) != 0) {                                                 \
            gw_t_failed++;                                                                       \
            fprintf(stderr, "%s:%d: \"%s\" != \"%s\"\n", __FILE__, __LINE__, _a ? _a : "(null)", \
                    _b ? _b : "(null)");                                                         \
        }                                                                                        \
    } while (0)

#define RUN(fn)                               \
    do {                                      \
        int _before = gw_t_failed;            \
        fn();                                 \
        fprintf(stderr, "%s %s\n", gw_t_failed == _before ? "ok  " : "FAIL", #fn); \
    } while (0)

#define TEST_MAIN_END()                                                         \
    fprintf(stderr, "%d checks, %d failed\n", gw_t_checks, gw_t_failed);        \
    return gw_t_failed ? 1 : 0

#endif
