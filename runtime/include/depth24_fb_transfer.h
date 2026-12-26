/* Which CPU-to-VRAM transfers are pictures of a 24-bit movie, and which are textures.
 *
 * While GP1 selects 24-bit, a movie picture is packed RGB888: the GPU renderers present it from the CPU copy of VRAM and must not
 * stage it as 15-bit texels. Every other transfer (the textures of the screen that follows the movie) must still reach the GPU. */
#ifndef DEPTH24_FB_TRANSFER_H
#define DEPTH24_FB_TRANSFER_H

/* x, y, w, h: the transfer, in halfwords. band_x, band_y: start of the shown area. dw, dh: its size in pixels. */
static inline int depth24_transfer_is_movie(int x, int y, int w, int h, int band_x, int band_y, int dw, int dh) {
    const int vram_w = 1024, vram_h = 512;
    if (w <= 0 || h <= 0) return 0;
    int fb_w = (dw * 3 + 1) / 2; /* RGB W -> halfwords */
    int fb_h = dh;
    if (fb_w < 8) fb_w = 8;
    if (fb_h < 1) fb_h = 1;
    /* Classic VRAM texture pages. The area heuristic below treats 256x256 as "half of a 320-wide RGB888 FB" (480x240/2) and would skip
     * staging them during FMV: TM4 post-intro loading text then samples an empty FBO. */
    if (w <= 256 && h <= 256) return 0;
    int x0 = x & (vram_w - 1), y0 = y & (vram_h - 1);
    /* Must target the CRTC scanout band. */
    if (x0 + w <= band_x || x0 >= band_x + fb_w || y0 + h <= band_y || y0 >= band_y + fb_h) return 0;
    /* A movie picture lies inside the band or covers most of its width. A transfer that only bites into one side of it is a texture whose
     * pages were laid out for the 15-bit screen that follows: Gran Turismo 2 sends 176x480 at x 384 before it leaves 24-bit, across the
     * edge between the movie's two buffers at x 0 and x 480. */
    int inside = x0 + 16 >= band_x && x0 + w <= band_x + fb_w + 16;
    int left = x0 > band_x ? x0 : band_x, right = x0 + w < band_x + fb_w ? x0 + w : band_x + fb_w;
    if (!inside && right - left < (fb_w * 3) / 4) return 0;
    /* MotK: 768x128 class blits; allow slack. */
    if (h >= fb_h - 8 && h <= fb_h + 16 && w >= (fb_w * 3) / 4) return 1;
    return (long long)w * h >= ((long long)fb_w * fb_h) / 2;
}

#endif
