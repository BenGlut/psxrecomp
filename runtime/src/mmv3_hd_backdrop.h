#ifndef PSX_MMV3_HD_BACKDROP_H
#define PSX_MMV3_HD_BACKDROP_H

#include <stdint.h>
#include <stdlib.h>

/* MMV3 snapshots a 640x512 map in 20x4 tiles, then expands the 320x256
 * background in 10x2 tiles on return. Each tile copies a strip to the
 * same staging area and draws two triangles. Track this exact sequence
 * as it happens. Release builds have no diagnostic event history. */
typedef struct {
    int x, y, right, bottom;
} Mmv3MapDraw;

typedef struct {
    uint64_t frame;
    int source, capacity, saved, expanding, step;
    Mmv3MapDraw *draws;
} Mmv3Backdrop;

static void mmv3_backdrop_reset(Mmv3Backdrop *map)
{
    free(map->draws);
    *map = (Mmv3Backdrop){0};
}

/* VRAM contents survive idle frames. Only a rewind makes earlier
 * observations unsafe without a corresponding write. */
static void mmv3_backdrop_frame(Mmv3Backdrop *map, uint64_t frame)
{
    if (frame < map->frame) mmv3_backdrop_reset(map);
    map->frame = frame;
}

/* FRONTEND packs 4-bit map sprites to the right of the map, with a
 * dedicated palette strip. The intro shares some palette rows but uses
 * different canvases. These are native dimensions, not pack sizes. */
static int mmv3_map_sprite(int depth, int page_x, int cx, int cy, int w, int h)
{
    if (depth != 0 || page_x < 640 || cx != 640 || cy < 256 || cy > 325)
        return 0;
    if (cy >= 257 && cy <= 264) return w == 80 && h == 80;
    if (cy == 285) return w == 96 && h == 32; /* logo */
    return w > 0 && w <= 120 && h > 0 && h <= 95;
}

static void mmv3_map_draw(Mmv3Backdrop *map, uint64_t frame,
                          int x, int y, int end_x, int end_y)
{
    mmv3_backdrop_frame(map, frame);
    if (x < 0 || y < 0 || end_x > 640 || end_y > 512 || x >= end_x || y >= end_y)
        return;
    /* The preceding draw event already removed overlapping rectangles.
     * Reuse storage across frames, never evict a surviving sprite. */
    if (map->source == map->capacity) {
        if (map->capacity >= 640 * 512) return; /* disjoint, nonempty rects */
        int capacity = map->capacity ? 2 * map->capacity : 8;
        Mmv3MapDraw *draws = realloc(map->draws, (size_t)capacity * sizeof(*draws));
        if (!draws) return;
        map->draws = draws;
        map->capacity = capacity;
    }
    map->draws[map->source++] = (Mmv3MapDraw){x, y, end_x - 1, end_y - 1};
}

static int mmv3_tile_event(int step, int up, int kind,
                           int x, int y, int right, int bottom)
{
    const int tile = step / 4;
    const int cols = up ? 10 : 20;
    if (tile >= (up ? 20 : 80)) return 0;
    const int u = tile % cols * 32, v = tile / cols * 128;
    const int sx = up ? 640 + u : u, sy = up ? 256 + v : v;
    const int h = sy == 384 ? 128 : 130;
    switch (step % 4) {
    case 0:
        return kind == GL_COH_COPY_SRC && x == sx && y == sy &&
               right == sx + 33 && bottom == sy + h - 1;
    case 1:
        return kind == GL_COH_COPY && x == 960 && y == 0 &&
               right == 993 && bottom == h - 1;
    default:
        return kind == GL_COH_DRAW && x == (up ? u * 2 : 640 + u / 2) &&
               y == (up ? v * 2 : 256 + v / 2) &&
               right == x + (up ? 64 : 16) &&
               bottom == (up ? (v ? 511 : 256) : y + h / 2 - 1);
    }
}

static void mmv3_backdrop_event(Mmv3Backdrop *map, uint64_t frame, int kind,
                                int x, int y, int right, int bottom)
{
    mmv3_backdrop_frame(map, frame);
    if (kind == GL_COH_PACK || kind == GL_COH_PEEK ||
        kind == GL_COH_ENSURE || kind == GL_COH_PRESENT || kind == GL_COH_DIFF)
        return;
    const int write = kind != GL_COH_COPY_SRC;
    /* Damage bounds are inclusive. Drop even partially covered evidence
     * and fail closed on wrapped writes. Reads never cover a sprite. */
    const int wraps = x < 0 || y < 0 || right >= 1024 || bottom >= 512;
    if (write) {
        for (int i = map->source - 1; i >= 0; --i) {
            const Mmv3MapDraw *d = &map->draws[i];
            if (wraps || (x <= d->right && y <= d->bottom && right >= d->x && bottom >= d->y))
                map->draws[i] = map->draws[--map->source];
        }
    }
    /* Once expansion starts, its source is the staged copy at (640,256).
     * Drawing the first tile overwrites (0,0), not that copy. An interrupted
     * sequence can restart only while its source is still intact. */
    const int next = map->step && mmv3_tile_event(map->step, map->expanding,
                                                   kind, x, y, right, bottom);
    /* A tile ending at vertex x=640 covers pixels through x=639.
     * Transfer bounds, on the other hand, are inclusive. */
    const int touches_stage = x < 960 && bottom >= 256 &&
        (right > 640 || (right == 640 && (kind != GL_COH_DRAW || x == 640)));
    if (!next && write && map->saved && (wraps || (map->expanding
            ? touches_stage
            : x < 320 && y < 256))) {
        map->saved = map->step = map->expanding = 0;
    }
    if (!next) {
        map->step = 0;
        if (kind != GL_COH_COPY_SRC) return;
        const int up = x == 640 && y == 256;
        if ((up ? !map->saved : !map->source) ||
            !mmv3_tile_event(0, up, kind, x, y, right, bottom))
            return;
        map->expanding = up;
        if (!up) map->source = map->saved = 0;
    }
    ++map->step;
    if (map->expanding && map->step == 20 * 4) map->saved = 0;
}

static int mmv3_snapshot(const Mmv3Backdrop *map, int sx, int sy,
                          int dx, int dy, int w, int h)
{
    return !map->expanding && map->step == 80 * 4 &&
           sx == 640 && sy == 256 && dx == 0 && dy == 0 && w == 320 && h == 256;
}

static int mmv3_restore(const Mmv3Backdrop *map)
{
    return map->expanding && map->step == 20 * 4;
}

#endif
