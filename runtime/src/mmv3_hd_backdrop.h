#ifndef PSX_MMV3_HD_BACKDROP_H
#define PSX_MMV3_HD_BACKDROP_H

#include <stdint.h>

/* MMV3 snapshots a 640x512 map in 20x4 tiles, then expands the 320x256
 * background in 10x2 tiles on return. Each tile copies a strip to the
 * same staging area and draws two triangles. Track this exact sequence
 * as it happens. Release builds have no diagnostic event history. */
typedef struct {
    uint64_t hd_frame;
    int source, saved, expanding, step;
} Mmv3Backdrop;

static int mmv3_tile_event(const Mmv3Backdrop *map, int kind,
                           int x, int y, int right, int bottom)
{
    const int up = map->expanding;
    const int tile = map->step / 4;
    const int cols = up ? 10 : 20;
    if (tile >= (up ? 20 : 80)) return 0;
    const int u = tile % cols * 32, v = tile / cols * 128;
    const int sx = up ? 640 + u : u, sy = up ? 256 + v : v;
    const int h = sy == 384 ? 128 : 130;
    switch (map->step % 4) {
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
    if (kind == GL_COH_PACK || kind == GL_COH_PEEK ||
        kind == GL_COH_ENSURE || kind == GL_COH_PRESENT)
        return;
    if (kind != GL_COH_COPY_SRC && x < 320 && y < 256)
        map->saved = 0;
    if (!map->step) {
        if (kind != GL_COH_COPY_SRC) return;
        map->expanding = x == 640 && y == 256;
        /* The last map draw precedes the snapshot by up to two frames. */
        if (map->expanding ? !map->saved : (!map->source || frame - map->hd_frame > 2))
            return;
    }
    if (mmv3_tile_event(map, kind, x, y, right, bottom)) {
        ++map->step;
        if (map->expanding) map->saved = 0;
        else map->source = 0;
    } else {
        map->step = 0;
    }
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
