#include <stdio.h>

enum { GL_COH_PACK, GL_COH_PEEK, GL_COH_ENSURE, GL_COH_PRESENT,
       GL_COH_DRAW, GL_COH_COPY, GL_COH_COPY_SRC, GL_COH_UPLOAD,
       GL_COH_DIFF, GL_COH_FILL, GL_COH_FLUSH };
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

    CHECK(mmv3_map_sprite(0, 640, 640, 285, 96, 32));
    CHECK(mmv3_map_sprite(0, 704, 640, 298, 68, 70));
    CHECK(!mmv3_map_sprite(0, 640, 64, 295, 16, 27)); /* title */
    CHECK(!mmv3_map_sprite(0, 640, 640, 263, 56, 40)); /* intro */
    CHECK(!mmv3_map_sprite(0, 640, 640, 285, 16, 16));
    CHECK(!mmv3_map_sprite(1, 640, 640, 285, 96, 32));
    CHECK(!mmv3_map_sprite(0, 0, 640, 285, 96, 32));
    mmv3_map_draw(&map, 40, 640, 0, 736, 32);
    CHECK(!map.source);

    const int writes[] = {GL_COH_DRAW, GL_COH_UPLOAD, GL_COH_COPY, GL_COH_FILL, GL_COH_FLUSH};
    for (size_t i = 0; i < sizeof writes / sizeof writes[0]; ++i) {
        mmv3_map_draw(&map, 40, 432, 16, 622, 78);
        mmv3_backdrop_event(&map, 41, writes[i], 432, 16, 621, 77);
        CHECK(!map.source);
        tiles(&map, 0, 0);
        CHECK(!mmv3_snapshot(&map, 640, 256, 0, 0, 320, 256));
    }
    for (int x = 0; x < 256; x += 16)
        mmv3_map_draw(&map, 40, x, 10, x + 16, 22);
    CHECK(map.source == (int)(sizeof map.draws / sizeof map.draws[0]));
    mmv3_backdrop_event(&map, 41, GL_COH_UPLOAD, 990, 8, 1200, 32);
    CHECK(!map.source);
    mmv3_map_draw(&map, 39, 432, 16, 622, 78);
    tiles(&map, 0, 0);
    CHECK(!mmv3_snapshot(&map, 640, 256, 0, 0, 320, 256));
    mmv3_map_draw(&map, 40, 432, 16, 622, 78);
    tiles(&map, 0, 31);
    CHECK(!mmv3_snapshot(&map, 640, 256, 0, 0, 320, 256));
    map = (Mmv3Backdrop){0};
    mmv3_map_draw(&map, 40, 432, 16, 622, 78);
    mmv3_map_draw(&map, 40, 131, 87, 199, 157);
    mmv3_backdrop_event(&map, 41, GL_COH_DRAW, 131, 87, 198, 156);
    mmv3_backdrop_event(&map, 41, GL_COH_UPLOAD, 622, 16, 639, 77);
    mmv3_backdrop_event(&map, 41, GL_COH_COPY_SRC, 432, 16, 621, 77);
    CHECK(map.source == 1);
    tiles(&map, 0, 0);
    CHECK(mmv3_snapshot(&map, 640, 256, 0, 0, 320, 256));
    CHECK(!map.source);
    CHECK(!mmv3_snapshot(&map, 640, 256, 0, 0, 320, 255));
    mmv3_backdrop_event(&map, 42, GL_COH_COPY_SRC, 640, 256, 959, 511);
    mmv3_backdrop_event(&map, 42, GL_COH_COPY, 0, 0, 319, 255);
    CHECK(!map.step);
    tiles(&map, 0, 0);
    CHECK(!mmv3_snapshot(&map, 640, 256, 0, 0, 320, 256));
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
