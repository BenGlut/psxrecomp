/* test_sw_flat_fill.c -- flat (untextured) triangles and rects on the CPU.
 *
 * Under HD authority every primitive is drawn a second time on the CPU, so a
 * burst of large flat shapes is CPU time in the middle of a frame. The row is
 * clipped and marked dirty once, not once per pixel, and the pixels stay the
 * ones the per-pixel path writes (draw area, mask bits, the four blend modes). */
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../src/gpu_sw_renderer.c"

int g_ws_bd_stretch_on, g_ws_bd_stretch_pct;
int psx_ws_prim_in_backdrop(void) { return 0; }
int gpu_ws_local_split_source_width(void) { return 0; }
int g_psx_vram_dirty_tracking;
static unsigned long marks;
void gpu_vram_dirty_mark_row_impl(uint32_t y) { (void)y; marks++; }
void gpu_vram_dirty_mark_rect(int x, int y, int w, int h) {
    (void)x; (void)y; (void)w; (void)h;
}
void gpu_vram_dirty_mark_all(void) {}

static uint16_t vram[1024 * 512], reference[1024 * 512], before[1024 * 512];

/* The pixel by pixel drawing the fast path has to match. */
static void reference_triangle(int x0, int y0, int x1, int y1, int x2, int y2, uint16_t color) {
    RTarget t = rt_native();
    t.buf = reference;
    if (y0 > y1) { int tt; tt=x0; x0=x1; x1=tt; tt=y0; y0=y1; y1=tt; }
    if (y0 > y2) { int tt; tt=x0; x0=x2; x2=tt; tt=y0; y0=y2; y2=tt; }
    if (y1 > y2) { int tt; tt=x1; x1=x2; x2=tt; tt=y1; y1=y2; y2=tt; }
    if (y2 == y0) return;
    for (int y = y0; y < y2; y++) {
        if (y < t.cy1 || y > t.cy2) continue;
        int xa, xb;
        psx_triangle_edges_at_y(x0, y0, x1, y1, x2, y2, y, &xa, &xb);
        if (xa > xb) { int tt = xa; xa = xb; xb = tt; }
        for (int x = max_i(xa, t.cx1); x < min_i(xb, t.cx2 + 1); x++)
            put_opaque(&t, x, y, color);
    }
}

static void reference_rect(int x, int y, int w, int h, uint16_t color) {
    RTarget t = rt_native();
    t.buf = reference;
    for (int row = y; row < y + h; row++)
        for (int px = x; px < x + w; px++)
            put_opaque(&t, px, row, color);
}

static unsigned rnd(void) {
    static unsigned s = 0x1234567u;
    s ^= s << 13; s ^= s >> 17; s ^= s << 5;
    return s;
}
static int around(int lo, int hi) { return lo + (int)(rnd() % (unsigned)(hi - lo)); }

int main(void) {
    sw_renderer_init(vram);
    for (int i = 0; i < 1024 * 512; i++) before[i] = (uint16_t)rnd();
    memcpy(vram, before, sizeof vram);
    memcpy(reference, before, sizeof reference);

    for (int n = 0; n < 4000; n++) {
        const int cx = around(-40, 1000), cy = around(-40, 480);
        sw_set_draw_area(around(0, 300), around(0, 200), around(200, 1023), around(150, 511));
        sw_set_semi_transparency((int)(rnd() & 1), (int)(rnd() % 4));
        sw_set_mask_bits((rnd() % 4) == 0, (rnd() % 4) == 0);
        const uint16_t color = (uint16_t)(rnd() & 0x7FFF);
        if (rnd() & 1) {
            const int x0 = cx + around(-200, 200), y0 = cy + around(-100, 100);
            const int x1 = cx + around(-200, 200), y1 = cy + around(-100, 100);
            const int x2 = cx + around(-200, 200), y2 = cy + around(-100, 100);
            sw_draw_flat_triangle(x0, y0, x1, y1, x2, y2, color);
            reference_triangle(x0, y0, x1, y1, x2, y2, color);
        } else {
            const int w = around(0, 300), h = around(0, 120);
            sw_draw_flat_rect(cx, cy, w, h, color);
            reference_rect(cx, cy, w, h, color);
        }
        if (memcmp(vram, reference, sizeof vram)) {
            printf("FAIL: primitive %d draws other pixels than the per-pixel path\n", n);
            return 1;
        }
    }

    /* A burst draws rows, so it may mark at most a row per row drawn. */
    g_psx_vram_dirty_tracking = 1;
    sw_set_draw_area(0, 0, 1023, 511);
    sw_set_semi_transparency(0, 0);
    sw_set_mask_bits(0, 0);
    marks = 0;
    sw_draw_flat_rect(0, 0, 512, 240, 0x1234);
    if (marks != 240) { printf("FAIL: a 512x240 rect marked %lu rows dirty, 240 expected\n", marks); return 1; }
    sw_set_semi_transparency(1, 1);
    marks = 0;
    sw_draw_flat_triangle(0, 0, 512, 0, 0, 240, 0x1234);
    if (marks == 0 || marks > 240) { printf("FAIL: a 240 row triangle marked %lu rows dirty\n", marks); return 1; }

    printf("sw_flat_fill_test: all checks passed\n");
    return 0;
}
