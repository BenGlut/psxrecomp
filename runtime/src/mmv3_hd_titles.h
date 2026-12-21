#ifndef PSX_MMV3_HD_TITLES_H
#define PSX_MMV3_HD_TITLES_H

#include <stdint.h>

/* The front end repacks its 4-bit atlas between menus. Identify unscaled
 * title sprites by their native palette and canvas, never a pack index.
 * Most faces start 15 rows above the bottom on the title's sloping axis.
 * Three short marks have extra padding. Two share a size with letters,
 * whose extrusion always touches the first row. */
static int mmv3_title_anchor(int w, int h, const uint16_t *row)
{
    if (w == 12 && h == 27) return 13;
    if ((w == 12 && h == 26) || (w == 16 && h == 27)) {
        int i = 0;
        while (i < w / 4 && !row[i]) ++i;
        if (i == w / 4) return w == 12 ? 24 : 18;
    }
    if ((w == 12 && h == 26) || (w == 16 && h >= 26 && h <= 28) ||
        (w == 20 && h >= 26 && h <= 30) || (w == 24 && (h == 28 || h == 31)) ||
        (w == 28 && h == 32))
        return h - 15;
    return 0;
}

typedef struct {
    uint64_t frame;
    int valid, x, line;
    float dy;
} Mmv3TitleRun;

/* The game emits right to left. On a -1/2 slope, rounding Y to whole
 * pixels can move 2*Y + X by one. Keep the first face's phase until the
 * next run. Never change advances, animation or guest coordinates. */
static float mmv3_title_offset(Mmv3TitleRun *run, uint64_t frame,
                               int x, int y, int w, int h, int cx, int cy,
                               int depth, int page_x, int page_y,
                               const int uv[4], const uint16_t *vram)
{
    /* An intervening non-title sprite ends the run, even when the
     * next glyph would fit the previous line and spacing. */
    const int continuing = run->valid && run->frame == frame;
    run->valid = 0;
    if (!vram || depth != 0 || cx != 64 || (cy != 256 && cy != 295) ||
        w < 12 || w > 28 || h < 26 || h > 32 ||
        uv[0] < 0 || uv[1] < 0 || uv[2] > 255 || uv[3] > 255 ||
        (uv[0] & 3) || uv[2] - uv[0] + 1 != w || uv[3] - uv[1] + 1 != h)
        return 0;
    const int u = page_x + uv[0] / 4, v = page_y + uv[1];
    const int top = mmv3_title_anchor(w, h, vram + v * 1024 + u);
    if (!top) return 0;
    const int line = 2 * (y + top) + x;
    const int delta = run->line - line;
    if (!continuing || x >= run->x ||
        run->x - x > 25 || delta < -1 || delta > 1)
        run->line = line;
    run->frame = frame;
    run->valid = 1;
    run->x = x;
    return (run->line - line) * 0.5f;
}

#endif
