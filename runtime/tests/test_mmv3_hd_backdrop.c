#include <stdio.h>

enum { GL_COH_PACK, GL_COH_PEEK, GL_COH_ENSURE, GL_COH_PRESENT,
       GL_COH_DRAW, GL_COH_COPY, GL_COH_COPY_SRC, GL_COH_UPLOAD };
#include "mmv3_hd_backdrop.h"

#define CHECK(expr) do { if (!(expr)) { fprintf(stderr, "Failed: %s\n", #expr); return 1; } } while (0)

static void tiles(Mmv3Backdrop *map, int up, int broken)
{
    int n = 0;
    for (int y = 0; y < (up ? 256 : 512); y += 128) {
        for (int x = 0; x < (up ? 320 : 640); x += 32) {
            int u = x + (up ? 640 : 0), v = y + (up ? 256 : 0);
            int h = v == 384 ? 128 : 130;
            mmv3_backdrop_event(map, 42, GL_COH_COPY_SRC, u, v, u + 33, v + h - 1);
            mmv3_backdrop_event(map, 42, GL_COH_COPY, 960, 0, 993, h - 1);
            mmv3_backdrop_event(map, 42, GL_COH_PACK, 0, 0, 0, 0);
            int dx = up ? 2*x : 640 + x/2, dy = up ? 2*y : 256 + y/2;
            int bottom = up ? (y == 0 ? 256 : 511) : dy + h/2 - 1;
            for (int i = 0; i < 2; ++i) {
                if (++n == broken) continue;
                mmv3_backdrop_event(map, 42, GL_COH_DRAW, dx, dy,
                                    dx + (up ? 64 : 16), bottom);
            }
        }
    }
}

int main(void)
{
    Mmv3Backdrop map = {0};
    tiles(&map, 0, 0);
    CHECK(!mmv3_snapshot(&map, 640, 256, 0, 0, 320, 256));
    tiles(&map, 1, 0);
    CHECK(!mmv3_restore(&map));

    map.source = 1;
    map.hd_frame = 39;
    tiles(&map, 0, 0);
    CHECK(!mmv3_snapshot(&map, 640, 256, 0, 0, 320, 256));
    map.hd_frame = 40;
    tiles(&map, 0, 31);
    CHECK(!mmv3_snapshot(&map, 640, 256, 0, 0, 320, 256));
    map.source = 1;
    tiles(&map, 0, 0);
    CHECK(mmv3_snapshot(&map, 640, 256, 0, 0, 320, 256));
    CHECK(!mmv3_snapshot(&map, 640, 256, 0, 0, 320, 255));
    mmv3_backdrop_event(&map, 42, GL_COH_COPY_SRC, 640, 256, 959, 511);
    mmv3_backdrop_event(&map, 42, GL_COH_COPY, 0, 0, 319, 255);
    map.saved = 1;
    mmv3_backdrop_event(&map, 42, GL_COH_UPLOAD, 0, 0, 1, 1);
    tiles(&map, 1, 0);
    CHECK(!mmv3_restore(&map));
    map.saved = 1;
    tiles(&map, 1, 7);
    CHECK(!mmv3_restore(&map));
    map.saved = 1;
    tiles(&map, 1, 0);
    CHECK(mmv3_restore(&map));
    CHECK(!map.saved);
    return 0;
}
