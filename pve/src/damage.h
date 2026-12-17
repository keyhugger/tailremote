/*
 * Row damage tracking for VM framebuffers.
 *
 * A source (RFB or D-Bus display) stamps every row it writes with an increasing generation.
 * Each consumer keeps a view: the generation it last copied and which history (epoch) that
 * was. Rows stamped later than the view are the ones that changed since that consumer's last
 * copy, so several consumers of one VM each get correct damage. A new size or a new source
 * starts a new epoch, which makes the next copy a full one.
 *
 * Not thread-safe by itself: the source calls everything under its framebuffer lock.
 */
#ifndef TR_PVE_DAMAGE_H
#define TR_PVE_DAMAGE_H

#include <stdbool.h>
#include <stdint.h>

typedef struct {
    uint64_t *gen; /* per row: generation of the last write */
    uint32_t h;
    uint64_t ctr;   /* last generation handed out */
    uint64_t epoch; /* identifies this history; changes on reset */
} tr_damage_t;

/* Consumer side. Zero-initialise; the first copy through a fresh view is a full one. */
typedef struct {
    uint64_t epoch;
    uint64_t ctr;
    uint32_t w, h;
    /* Result of the last copy: rows [y0, y1) changed (none when equal) when valid; when not
     * valid the whole frame was copied. */
    bool valid;
    uint32_t y0, y1;
} tr_damage_view_t;

/* New picture of h rows: everything counts as changed for every consumer. 0, or -1 (OOM). */
int tr_damage_reset(tr_damage_t *d, uint32_t h);
void tr_damage_free(tr_damage_t *d);

/* Rows [y0, y1) were written (clamped to the picture). */
void tr_damage_mark(tr_damage_t *d, int64_t y0, int64_t y1);

/* True when the view can't be brought up to date row by row (new epoch or geometry). */
bool tr_damage_needs_full(const tr_damage_t *d, const tr_damage_view_t *v, uint32_t w, uint32_t h);

static inline bool tr_damage_row_dirty(const tr_damage_t *d, const tr_damage_view_t *v, uint32_t y) {
    return y < d->h && d->gen[y] > v->ctr;
}

/* Record that the view now matches the source (after copying), with the copied row range. */
void tr_damage_commit(const tr_damage_t *d, tr_damage_view_t *v, uint32_t w, uint32_t h, bool valid, uint32_t y0,
                      uint32_t y1);

/* TR_DAMAGE_VERIFY set: sources check every incremental copy against the picture (tests). */
bool tr_damage_verify_enabled(void);

#endif
