/* Register ranges a Modbus device does not have (see gw_kind_modbus_holes.h). */
#include "gw_kind_modbus_holes.h"

#include <stdlib.h>
#include <string.h>

/* The first hole that ends after `at` */
static size_t after(const mbh_holes *h, int space, int at) {
    size_t lo = 0, hi = h->n;
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        const mbh_hole *x = &h->v[mid];
        if (x->space < space || (x->space == space && x->end <= at)) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}

bool mbh_hit(const mbh_holes *h, int space, int start, int end) {
    if (!h->n || start >= end) return false;
    size_t i = after(h, space, start);
    return i < h->n && h->v[i].space == space && h->v[i].start < end;
}

void mbh_add(mbh_holes *h, int space, int start, int end) {
    if (start >= end) return;
    /* the holes [i, j) that touch the new one become part of it */
    size_t i = after(h, space, start - 1), j = i;
    for (; j < h->n && h->v[j].space == space && h->v[j].start <= end; j++) {
        if (h->v[j].start < start) start = h->v[j].start;
        if (h->v[j].end > end) end = h->v[j].end;
    }
    if (i == j) {
        if (h->n >= MBH_MAX) h->n = i = j = 0;
        if (h->n == h->cap) {
            size_t cap = h->cap ? h->cap * 2 : 16;
            mbh_hole *v = realloc(h->v, cap * sizeof *v);
            if (!v) return;
            h->v = v;
            h->cap = cap;
        }
        memmove(h->v + i + 1, h->v + i, (h->n - i) * sizeof *h->v);
        h->n++;
    } else {
        memmove(h->v + i + 1, h->v + j, (h->n - j) * sizeof *h->v);
        h->n -= j - i - 1;
    }
    h->v[i] = (mbh_hole){space, start, end};
}

void mbh_free(mbh_holes *h) {
    free(h->v);
    *h = (mbh_holes){0};
}
