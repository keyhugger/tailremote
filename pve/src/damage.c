#include "damage.h"

#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

static atomic_uint_fast64_t g_epoch;

int tr_damage_reset(tr_damage_t *d, uint32_t h) {
    if (h != d->h || !d->gen) {
        uint64_t *n = (uint64_t *)realloc(d->gen, (size_t)(h ? h : 1u) * sizeof(uint64_t));
        if (!n) return -1;
        d->gen = n;
        d->h = h;
    }
    memset(d->gen, 0, (size_t)h * sizeof(uint64_t));
    d->ctr = 0;
    d->epoch = atomic_fetch_add(&g_epoch, 1) + 1u; /* never 0: a fresh view never matches */
    return 0;
}

bool tr_damage_verify_enabled(void) {
    static int v = -1;
    if (v < 0) v = getenv("TR_DAMAGE_VERIFY") != NULL;
    return v != 0;
}

void tr_damage_free(tr_damage_t *d) {
    free(d->gen);
    memset(d, 0, sizeof(*d));
}

void tr_damage_mark(tr_damage_t *d, int64_t y0, int64_t y1) {
    if (!d->gen) return;
    if (y0 < 0) y0 = 0;
    if (y1 > (int64_t)d->h) y1 = d->h;
    if (y0 >= y1) return;
    uint64_t g = ++d->ctr;
    for (int64_t y = y0; y < y1; ++y) d->gen[y] = g;
}

bool tr_damage_needs_full(const tr_damage_t *d, const tr_damage_view_t *v, uint32_t w, uint32_t h) {
    return !d->gen || v->epoch != d->epoch || v->w != w || v->h != h || d->h != h;
}

void tr_damage_commit(const tr_damage_t *d, tr_damage_view_t *v, uint32_t w, uint32_t h, bool valid, uint32_t y0,
                      uint32_t y1) {
    v->epoch = d->epoch;
    v->ctr = d->ctr;
    v->w = w;
    v->h = h;
    v->valid = valid;
    v->y0 = valid ? y0 : 0;
    v->y1 = valid ? (y1 > y0 ? y1 : y0) : h;
}
