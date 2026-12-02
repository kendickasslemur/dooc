#include "waycomp_damage.h"
#include <string.h>

static int32_t min_i32(int32_t a, int32_t b) { return a < b ? a : b; }
static int32_t max_i32(int32_t a, int32_t b) { return a > b ? a : b; }

void waycomp_damage_init(waycomp_damage_ring_t *ring, int32_t width, int32_t height) {
    if (!ring) return;
    memset(ring, 0, sizeof(*ring));
    ring->surface_width = width > 0 ? width : 0;
    ring->surface_height = height > 0 ? height : 0;
    ring->full_damage = true;
}

void waycomp_damage_reset(waycomp_damage_ring_t *ring) {
    if (!ring) return;
    ring->count = 0;
    ring->full_damage = false;
    ring->coalesced = false;
}

void waycomp_damage_mark_full(waycomp_damage_ring_t *ring) {
    if (!ring) return;
    ring->count = 0;
    ring->full_damage = true;
    ring->coalesced = false;
}

void waycomp_damage_add(waycomp_damage_ring_t *ring, int32_t x, int32_t y, int32_t w, int32_t h) {
    if (!ring || w <= 0 || h <= 0 || ring->full_damage) return;

    int32_t x1 = max_i32(0, x);
    int32_t y1 = max_i32(0, y);
    int32_t x2 = x + w;
    int32_t y2 = y + h;

    if (ring->surface_width > 0) x2 = min_i32(x2, ring->surface_width);
    if (ring->surface_height > 0) y2 = min_i32(y2, ring->surface_height);

    if (x2 <= x1 || y2 <= y1) return;

    waycomp_rect_t clipped = { x1, y1, x2 - x1, y2 - y1 };

    if (ring->surface_width > 0 && ring->surface_height > 0 &&
        clipped.x == 0 && clipped.y == 0 &&
        clipped.width >= ring->surface_width && clipped.height >= ring->surface_height) {
        waycomp_damage_mark_full(ring);
        return;
    }

    if (!ring->coalesced && ring->count < WAYCOMP_MAX_DAMAGE_RECTS) {
        ring->rects[ring->count++] = clipped;
        return;
    }

    /* Coalesce all rects into bounding box in slot 0 when ring saturates. */
    int32_t bx1 = clipped.x;
    int32_t by1 = clipped.y;
    int32_t bx2 = clipped.x + clipped.width;
    int32_t by2 = clipped.y + clipped.height;

    for (uint32_t i = 0; i < ring->count; i++) {
        waycomp_rect_t r = ring->rects[i];
        bx1 = min_i32(bx1, r.x);
        by1 = min_i32(by1, r.y);
        bx2 = max_i32(bx2, r.x + r.width);
        by2 = max_i32(by2, r.y + r.height);
    }

    ring->rects[0] = (waycomp_rect_t){ bx1, by1, bx2 - bx1, by2 - by1 };
    ring->count = 1;
    ring->coalesced = true;
}

uint32_t waycomp_damage_export(const waycomp_damage_ring_t *ring,
                               waycomp_rect_t *out_rects,
                               uint32_t max_rects) {
    if (!ring || !out_rects || max_rects == 0) return 0;
    if (ring->full_damage) {
        out_rects[0] = (waycomp_rect_t){
            0, 0, ring->surface_width, ring->surface_height
        };
        return 1;
    }
    uint32_t n = ring->count < max_rects ? ring->count : max_rects;
    for (uint32_t i = 0; i < n; i++) {
        out_rects[i] = ring->rects[i];
    }
    return n;
}
