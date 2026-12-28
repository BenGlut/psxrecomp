/* [video] screen_reads_hires on a real, hidden OpenGL context, driven through
 * the renderer facade (gr_*).
 *
 *  - off (the default), a 15-bit sprite that copies the other framebuffer back
 *    reads its native pixels: the copy is blocks of S x S;
 *  - on, the copy keeps every pixel of the internal-resolution picture, the
 *    native video memory is bit-identical, and texels past the edge of that
 *    framebuffer still come from video memory;
 *  - a fill, an upload or a copy into that framebuffer between two sprites of
 *    one draw area is seen by the second sprite;
 *  - back off restores the exact image.
 * Original source-owned scene; no retail payload. */
#define main rt_fixture_main
#include "test_gl_render_thread.c"
#undef main

#define S 4
#define BUF_H 240
static uint16_t nat_off[1024 * 512], nat_on[1024 * 512], nat_tmp[1024 * 512];
#define PIXELS (320 * S * BUF_H * S)
static uint32_t off[PIXELS], on[PIXELS], src[PIXELS], tmp[PIXELS];

static void read_picture(int y, uint32_t *out) {
    int w = 0, h = 0;
    check(gl_renderer_read_display_hires(0, y, 320, BUF_H, out, PIXELS, &w, &h) == PIXELS &&
          w == 320 * S && h == BUF_H * S, "read the frame at S");
}

static void blur_frame(uint32_t *hr, uint16_t *nat) {
    /* The picture, in the lower framebuffer: slanted edges. */
    gr_set_draw_area(0, 256, 319, 256 + BUF_H - 1);
    gr_set_draw_offset(0, 0);
    mask_bits(0, 0);
    gr_set_semi_transparency(0, 0);
    gr_set_color_modulation(128, 128, 128, 1);
    gr_fill_rect(0, 256, 320, BUF_H, 0x0000);
    for (int i = 0; i < 12; i++)
        gr_draw_flat_triangle(3 + i * 9, 261, 30 + i * 21, 346 + i, 1 + i * 2, 456 - i * 3, 0x001f);
    /* Areas over several pictures, as a game sets to clear them: they must
     * not be taken for framebuffers. */
    gr_set_draw_area(0, 0, 511, 511);
    gr_set_draw_area(0, 0, 1023, 511);
    /* The upper framebuffer copies it back with sprites, as a blur does: a
     * 128 x 128 grid, whose second row runs 16 rows past the picture. */
    gr_set_draw_area(0, 0, 319, BUF_H - 1);
    gr_set_color_modulation(128, 128, 128, 1);
    gr_fill_rect(0, 0, 320, BUF_H, 0x0000);
    for (int y = 0; y < BUF_H; y += 128)
        for (int x = 0; x < 320; x += 128)
            gr_draw_textured_rect(x, y, x + 128 > 320 ? 320 - x : 128, 128, 0, y, 0, 0,
                                  (uint16_t)(0x0110 | (x >> 6)));
    gl_renderer_render_thread_frame_boundary();
    read_picture(0, hr);
    gr_vram_transfer_out(0, 0, 1024, 512, nat);
}

/* Native pixels whose S x S block is not one colour. */
static int blocks_mixed(const uint32_t *hr) {
    int n = 0;
    for (int y = 0; y < BUF_H; y++)
        for (int x = 0; x < 320; x++) {
            const uint32_t a = hr[(size_t)y * S * 320 * S + (size_t)x * S] & 0xF8F8F8u;
            for (int j = 0; j < S * S; j++)
                if ((hr[((size_t)y * S + j / S) * 320 * S + (size_t)x * S + j % S] & 0xF8F8F8u) != a) { n++; break; }
        }
    return n;
}
/* Internal pixels that differ, at the 15 bits a 15-bit copy keeps. */
static int differing(const uint32_t *a, const uint32_t *b) {
    int n = 0;
    for (int i = 0; i < PIXELS; i++) n += ((a[i] ^ b[i]) & 0xF8F8F8u) != 0;
    return n;
}

/* One sprite reads the framebuffer, `change` then rewrites the 32 x 32 it
 * read, a second sprite reads it again in the same draw area: the second copy
 * must be the new colour everywhere. */
static void changed_between(void (*change)(void), uint32_t want, const char *label) {
    gr_set_draw_area(0, 0, 319, BUF_H - 1);
    gr_set_color_modulation(128, 128, 128, 1);
    gr_draw_textured_rect(0, 0, 32, 32, 0, 0, 0, 0, 0x0110);
    change();
    gr_draw_textured_rect(64, 0, 32, 32, 0, 0, 0, 0, 0x0110);
    gl_renderer_render_thread_frame_boundary();
    read_picture(0, tmp);
    int bad = 0;
    for (int y = 0; y < 32 * S; y++)
        for (int x = 64 * S; x < 96 * S; x++) bad += (tmp[(size_t)y * 320 * S + x] & 0xF8F8F8u) != want;
    check(bad == 0, label);
}
static void change_fill(void) { gr_fill_rect(0, 256, 32, 32, 0x03e0); }
static void change_upload(void) {
    static uint16_t blue[32 * 32];
    for (int i = 0; i < 32 * 32; i++) blue[i] = 0x7c00;
    cpu_upload(0, 256, 32, 32, blue);
}
static void change_copy(void) {
    gr_fill_rect(640, 0, 32, 32, 0x7fff);
    gr_copy_rect(640, 0, 0, 256, 32, 32);
}

int main(void) {
    if (SDL_Init(SDL_INIT_VIDEO) != 0) { fprintf(stderr, "SKIP no video\n"); return 77; }
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_CORE);
#if defined(__APPLE__)
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_FLAGS, SDL_GL_CONTEXT_FORWARD_COMPATIBLE_FLAG);
#endif
    SDL_Window *win = SDL_CreateWindow("Screen reads hidden test", 0, 0, 320, 240,
                                       SDL_WINDOW_OPENGL | SDL_WINDOW_HIDDEN);
    if (!win) { fprintf(stderr, "SKIP no window\n"); return 77; }
    gr_set_backend(GR_BACKEND_OPENGL);
    gr_init(vram);
    gr_set_scale(S);
    gl_renderer_set_swap_interval(0);
    if (!gl_renderer_init_context(win)) { fprintf(stderr, "SKIP no GL context\n"); return 77; }

    blur_frame(off, nat_off);
    read_picture(256, src);
    check(blocks_mixed(src) > 100, "the picture has internal-resolution edges");
    check(blocks_mixed(off) == 0, "off by default: the copy is native blocks");
    gl_renderer_set_screen_reads_hires(1);
    blur_frame(on, nat_on);
    check(differing(on, src) == 0, "on: the copy is the picture, pixel for pixel");
    check(memcmp(nat_off, nat_on, sizeof nat_on) == 0, "native video memory unchanged");
    check(gl_renderer_render_thread_start(2) == 1, "render thread started");
    blur_frame(tmp, nat_tmp);
    check(differing(tmp, on) == 0, "render thread gives the same pixels");
    changed_between(change_fill, 0x00F800u, "a fill into the framebuffer is seen");
    changed_between(change_upload, 0x0000F8u, "an upload into the framebuffer is seen");
    changed_between(change_copy, 0xF8F8F8u, "a copy into the framebuffer is seen");
    gl_renderer_set_screen_reads_hires(0);
    blur_frame(tmp, nat_tmp);
    check(differing(tmp, off) == 0, "back off restores the exact image");
    check(glGetError() == GL_NO_ERROR, "GL errors");
    printf("checks=%d failures=%d\n", checks, failures);
    gl_renderer_shutdown(); SDL_DestroyWindow(win); SDL_Quit();
    return failures ? 1 : 0;
}
