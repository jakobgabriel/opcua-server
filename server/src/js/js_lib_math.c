/* Math and Date. A date knows UTC only: scripts of a server should not depend on its time zone. */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

#include "js_int.h"

#define FN(name) static js_val name(js *J, js_val self, int argc, js_val *argv)
#define UNUSED (void)self, (void)argc, (void)argv, (void)J
#define MATH1(name, expr) \
    FN(m_##name) { UNUSED; double x = js_to_num(J, js_arg(argc, argv, 0)); return js_number(expr); }

MATH1(abs, fabs(x)) MATH1(ceil, ceil(x)) MATH1(floor, floor(x)) MATH1(trunc, trunc(x)) MATH1(sqrt, sqrt(x))
MATH1(cbrt, rint(cbrt(x)) * rint(cbrt(x)) * rint(cbrt(x)) == x ? rint(cbrt(x)) : cbrt(x))
MATH1(exp, exp(x)) MATH1(expm1, expm1(x)) MATH1(log, log(x)) MATH1(log1p, log1p(x))
MATH1(log2, log2(x)) MATH1(log10, log10(x)) MATH1(sin, sin(x)) MATH1(cos, cos(x)) MATH1(tan, tan(x))
MATH1(asin, asin(x)) MATH1(acos, acos(x)) MATH1(atan, atan(x)) MATH1(sinh, sinh(x)) MATH1(cosh, cosh(x))
MATH1(tanh, tanh(x)) MATH1(sign, x > 0 ? 1 : x < 0 ? -1 : x) MATH1(fround, (double)(float)x)
MATH1(round, fabs(x) < 4503599627370496.0 ? copysign(floor(x) + (x - floor(x) >= 0.5), x) : x)

FN(m_atan2) { UNUSED; double y = js_to_num(J, js_arg(argc, argv, 0)); return js_number(atan2(y, js_to_num(J, js_arg(argc, argv, 1)))); }
FN(m_pow) { UNUSED; return js_binary(J, P2('*', '*'), js_arg(argc, argv, 0), js_arg(argc, argv, 1)); }
FN(m_max) {
    UNUSED;
    double m = -INFINITY;
    for (int i = 0; i < argc; i++) { double x = js_to_num(J, argv[i]); if (isnan(x) || x > m) m = x; if (isnan(m)) break; }
    js_charge(J, (size_t)argc);
    return js_number(m);
}
FN(m_min) {
    UNUSED;
    double m = INFINITY;
    for (int i = 0; i < argc; i++) { double x = js_to_num(J, argv[i]); if (isnan(x) || x < m) m = x; if (isnan(m)) break; }
    js_charge(J, (size_t)argc);
    return js_number(m);
}
FN(m_hypot) {
    UNUSED;
    double s = 0;
    for (int i = 0; i < argc; i++) s = hypot(s, js_to_num(J, argv[i]));
    js_charge(J, (size_t)argc);
    return js_number(s);
}

/* xorshift64*: enough to spread test data, not for secrets */
FN(m_random) {
    UNUSED;
    static _Thread_local uint64_t s;
    if (!s) s = (uint64_t)js_clock_us() * 0x9E3779B97F4A7C15u | 1;
    s ^= s >> 12, s ^= s << 25, s ^= s >> 27;
    return js_number((double)(s * 0x2545F4914F6CDD1Du >> 11) / 9007199254740992.0);
}

void js_lib_math(js *J) {
    static const js_reg fns[] = {
        {"abs", m_abs}, {"ceil", m_ceil}, {"floor", m_floor}, {"trunc", m_trunc}, {"sqrt", m_sqrt}, {"cbrt", m_cbrt},
        {"exp", m_exp}, {"expm1", m_expm1}, {"log", m_log}, {"log1p", m_log1p}, {"log2", m_log2}, {"log10", m_log10},
        {"sin", m_sin}, {"cos", m_cos}, {"tan", m_tan}, {"asin", m_asin}, {"acos", m_acos}, {"atan", m_atan},
        {"sinh", m_sinh}, {"cosh", m_cosh}, {"tanh", m_tanh}, {"sign", m_sign}, {"fround", m_fround},
        {"round", m_round}, {"atan2", m_atan2}, {"pow", m_pow}, {"max", m_max}, {"min", m_min}, {"hypot", m_hypot},
        {"random", m_random}, {NULL, NULL}};
    static const struct { const char *name; double v; } consts[] = {
        {"PI", 3.141592653589793}, {"E", 2.718281828459045}, {"LN2", 0.6931471805599453}, {"LN10", 2.302585092994046},
        {"LOG2E", 1.4426950408889634}, {"LOG10E", 0.4342944819032518}, {"SQRT2", 1.4142135623730951},
        {"SQRT1_2", 0.7071067811865476}};
    js_val m = js_object(J);
    js_register(J, m.u.o, fns);
    for (size_t i = 0; i < sizeof consts / sizeof *consts; i++) js_set(J, m, consts[i].name, js_number(consts[i].v));
    m.u.o->frozen = true;
    js_set_global(J, "Math", m);
}

/* ---- Date */

static int64_t days(int64_t y, int m, int d) { /* since 1970-01-01, in the Gregorian calendar */
    y -= m <= 2;
    int64_t era = (y >= 0 ? y : y - 399) / 400, yoe = y - era * 400;
    int64_t doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    return era * 146097 + yoe * 365 + yoe / 4 - yoe / 100 + doy - 719468;
}

typedef struct {
    int64_t y;
    int mon, d, h, min, s, ms, wd;
} civil;

static bool split(double t, civil *c) {
    if (!isfinite(t)) return false;
    int64_t ms = (int64_t)t, day = ms / 86400000, rest = ms % 86400000;
    if (rest < 0) rest += 86400000, day--;
    int64_t z = day + 719468, era = (z >= 0 ? z : z - 146096) / 146097, doe = z - era * 146097;
    int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365, doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    int64_t mp = (5 * doy + 2) / 153;
    c->d = (int)(doy - (153 * mp + 2) / 5 + 1);
    c->mon = (int)(mp < 10 ? mp + 3 : mp - 9);
    c->y = yoe + era * 400 + (c->mon <= 2);
    c->wd = (int)(((day % 7) + 11) % 7);
    c->h = (int)(rest / 3600000), c->min = (int)(rest / 60000 % 60), c->s = (int)(rest / 1000 % 60), c->ms = (int)(rest % 1000);
    return true;
}

static double limit(double t) { return fabs(t) <= 8.64e15 ? trunc(t) + 0.0 : NAN; }

/* 2026-01-31, 2026-01-31T12:30, ...:15, ...:15.123, each with Z or +01:00 */
static double parse(const char *s) {
    int y, m, d, h = 0, min = 0, n = 0, zh = 0, zm = 0;
    double sec = 0;
    if (sscanf(s, "%4d-%2d-%2d%n", &y, &m, &d, &n) != 3 || n != 10 || y < 0 || m < 1 || m > 12 || d < 1 || d > 31) return NAN;
    s += n;
    if (*s == 'T' || *s == ' ') {
        if (sscanf(++s, "%2d:%2d%n", &h, &min, &n) != 2 || n != 5) return NAN;
        s += n;
        if (*s == ':') {
            char *end;
            size_t k = strspn(s + 1, "0123456789.");
            if (k < 2 || k > 20) return NAN;
            sec = strtod(s + 1, &end);
            if (end != s + 1 + k) return NAN;
            s = end;
        }
        if (h < 0 || h > 24 || min < 0 || min > 59 || !(sec >= 0 && sec < 60)) return NAN;
    }
    if (*s == 'Z') s++;
    else if (*s == '+' || *s == '-') {
        int sign = *s == '-' ? 1 : -1;
        if (sscanf(s + 1, "%2d:%2d%n", &zh, &zm, &n) != 2 || n != 5 || zh < 0 || zm < 0) return NAN;
        s += 1 + n;
        min += sign * (zh * 60 + zm);
    }
    if (*s) return NAN;
    return limit((double)days(y, m, d) * 86400000.0 + h * 3600000.0 + min * 60000.0 + floor(sec * 1000 + 0.5));
}

static double now(void) {
    struct timespec t;
    clock_gettime(CLOCK_REALTIME, &t);
    return (double)t.tv_sec * 1000 + (double)(t.tv_nsec / 1000000);
}

static double from_parts(js *J, int argc, js_val *argv) { /* year, month from 0, day, h, min, s, ms */
    double p[7] = {1970, 0, 1, 0, 0, 0, 0};
    for (int i = 0; i < 7 && i < argc; i++) {
        p[i] = js_to_num(J, argv[i]);
        if (!(fabs(p[i]) < 1e9)) return NAN;
        p[i] = trunc(p[i]);
    }
    double y = p[0] + floor(p[1] / 12), m = p[1] - floor(p[1] / 12) * 12;
    if (fabs(y) > 300000) return NAN;
    return limit(((double)days((int64_t)y, (int)m + 1, 1) + p[2] - 1) * 86400000.0 + p[3] * 3600000.0 + p[4] * 60000.0 + p[5] * 1000.0 + p[6]);
}

FN(date_new) {
    UNUSED;
    js_obj *d = js_obj_new(J, JS_DATE);
    if (!argc) d->u.time = now();
    else if (argc > 1) d->u.time = from_parts(J, argc, argv);
    else if (argv[0].tag == JS_STRING) d->u.time = parse(js_cstr(J, argv[0], NULL));
    else d->u.time = limit(js_to_num(J, argv[0]));
    return js_vo(d);
}
FN(date_now) { UNUSED; return js_number(now()); }
FN(date_parse) { UNUSED; return js_number(parse(js_cstr(J, js_arg(argc, argv, 0), NULL))); }
FN(date_utc) { UNUSED; return js_number(from_parts(J, argc, argv)); }

static double date_self(js *J, js_val self) {
    if (!js_is(self, JS_DATE)) js_throw(J, "TypeError", "this is not a date");
    return self.u.o->u.time;
}

js_val js_date_iso(js *J, js_val self, int argc, js_val *argv) {
    UNUSED;
    civil c;
    char b[64];
    if (!split(date_self(J, self), &c)) js_throw(J, "RangeError", "the date is not valid");
    bool wide = c.y < 0 || c.y > 9999;
    snprintf(b, sizeof b, wide ? "%+07lld-%02d-%02dT%02d:%02d:%02d.%03dZ" : "%04lld-%02d-%02dT%02d:%02d:%02d.%03dZ", (long long)c.y,
             c.mon, c.d, c.h, c.min, c.s, c.ms);
    return js_string(J, b, strlen(b));
}

#define PART(name, expr) \
    FN(d_##name) { UNUSED; civil c; return js_number(split(date_self(J, self), &c) ? (double)(expr) : NAN); }
PART(year, c.y) PART(month, c.mon - 1) PART(day, c.d) PART(weekday, c.wd) PART(hours, c.h) PART(minutes, c.min)
PART(seconds, c.s) PART(millis, c.ms)
FN(d_time) { UNUSED; return js_number(date_self(J, self)); }

void js_lib_date(js *J) {
    static const js_reg statics[] = {{"now", date_now}, {"parse", date_parse}, {"UTC", date_utc}, {NULL, NULL}};
    static const js_reg proto[] = {
        {"getTime", d_time}, {"valueOf", d_time}, {"toISOString", js_date_iso}, {"toJSON", js_date_iso}, {"getUTCFullYear", d_year},
        {"getUTCMonth", d_month}, {"getUTCDate", d_day}, {"getUTCDay", d_weekday}, {"getUTCHours", d_hours},
        {"getUTCMinutes", d_minutes}, {"getUTCSeconds", d_seconds}, {"getUTCMilliseconds", d_millis}, {NULL, NULL}};
    js_val d = js_function(J, "Date", date_new);
    js_register(J, d.u.o, statics);
    J->p_date = js_obj_new(J, JS_PLAIN);
    js_register(J, J->p_date, proto);
    js_set_global(J, "Date", d);
}
