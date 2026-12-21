#include "mmv3_hd_titles.h"
#include <stdio.h>

#define CHECK(expr) do { if (!(expr)) { fprintf(stderr, "Failed: %s\n", #expr); return 1; } } while (0)

int main(void)
{
    static uint16_t vram[512 * 1024];
    Mmv3TitleRun run = {0};
    int uv[] = {4, 0, 19, 26};
    vram[256 * 1024 + 1] = 4;
    const uint16_t *populated = vram + 256 * 1024 + 1;
    CHECK(mmv3_title_anchor(16, 27, vram) == 18);
    CHECK(mmv3_title_anchor(16, 27, populated) == 12);
    CHECK(mmv3_title_anchor(12, 26, populated) == 11);
    CHECK(mmv3_title_anchor(12, 26, vram) == 24);
    CHECK(mmv3_title_anchor(12, 27, vram) == 13);
    CHECK(mmv3_title_anchor(8, 12, vram) == 0);
    CHECK(mmv3_title_anchor(12, 18, vram) == 0);

#define OFFSET(x, y) mmv3_title_offset(&run, 10, x, y, 16, 27, 64, 256, 0, 0, 256, uv, vram)
    CHECK(OFFSET(51, 20) == 0);
    CHECK(OFFSET(42, 25) == -0.5f);
    CHECK(OFFSET(33, 29) == 0);
    CHECK(OFFSET(25, 60) == 0);
    CHECK(OFFSET(16, 64) == 0.5f);
    CHECK(OFFSET(60, 42) == 0);
    CHECK(OFFSET(31, 57) == 0);
    CHECK(mmv3_title_offset(&run, 11, 22, 61, 16, 27, 64, 256, 0, 0, 256, uv, vram) == 0);
    /* Frame 11 establishes its own phase at x=22, one unit below
     * frame 10 in 2*(y+top)+x. The next face must use the new phase. */
    CHECK(mmv3_title_offset(&run, 11, 13, 66, 16, 27, 64, 256, 0, 0, 256, uv, vram) == -0.5f);
    CHECK(mmv3_title_offset(&run, 11, 13, 66, 16, 27, 0, 256, 0, 0, 256, uv, vram) == 0);
    CHECK(mmv3_title_offset(&run, 11, 13, 66, 16, 27, 64, 256, 1, 0, 256, uv, vram) == 0);
    uv[2]--;
    CHECK(mmv3_title_offset(&run, 11, 13, 66, 16, 27, 64, 256, 0, 0, 256, uv, vram) == 0);
    CHECK(!run.valid);
    uv[2]++;
    CHECK(OFFSET(51, 20) == 0);
    CHECK(mmv3_title_offset(&run, 10, 46, 22, 16, 27, 0, 256, 0, 0, 256, uv, vram) == 0);
    CHECK(!run.valid);
    CHECK(OFFSET(42, 25) == 0);
    CHECK(OFFSET(33, 29) == 0.5f);
    CHECK(mmv3_title_offset(&run, 11, 23, 34, 16, 27, 64, 256, 0, 0, 256, uv, vram) == 0);
    CHECK(OFFSET(51, 20) == 0);
    CHECK(mmv3_title_offset(&run, 10, 46, 22, 16, 27, 64, 256, 0, 0, 256, uv, NULL) == 0);
    CHECK(OFFSET(42, 25) == 0);
    return 0;
}
