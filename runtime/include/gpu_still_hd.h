#pragma once
/* gpu_still_hd -- high-definition replacement of 24-bit still pictures (MDEC).
 *
 * Games that show a whole picture decoded by the MDEC (pre-rendered views) draw
 * nothing that a texture pack could replace. A pack (<exe>/still_hd, or
 * PSX_STILL_HD_DIR; "0" turns it off) gives a larger version of those pictures:
 *
 *   index.bin    "STILHD01", u32 count, u32 scale (2..4), then `count` entries of
 *                StillHdEntry, sorted by (crc32, halfwords), all little endian;
 *   img/NNNNN.jpg (or .png)  the picture `image`, (w * scale) x (h * scale).
 *
 * A picture is recognised by the CRC-32 and the length of the compressed words
 * the game sends to the MDEC; its original dots are the MDEC's own output, so
 * a pack holds no original picture. On screen the rule is applied dot by dot:
 * a dot that still equals the newest picture's dot at that place shows the HD
 * block of that picture, else the previous picture's if it equals that one,
 * else the game's dot, drawn with the smooth filter. A dissolve between two
 * pictures, a cursor or a small animation on top of one stay where the game put
 * them.
 *
 * A small animation can have its frames in the pack too (STILL_HD_FLOATING).
 *
 * Presentation only: guest memory, timing and sound are untouched. No pack: no
 * effect, and the MDEC is not even watched.
 */
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct StillHdEntry {
    uint32_t crc;           /* zlib CRC-32 of the MDEC input words */
    uint32_t halfwords;     /* and their number */
    uint32_t image;         /* img/%05u */
    uint16_t w, h;          /* picture shown */
    uint16_t coded_h;       /* decoded height: macroblocks run down columns */
    int16_t x, y;           /* where the picture sits in the display area */
    uint16_t flags;         /* STILL_HD_FLOATING */
} StillHdEntry;

/* A frame of a small animation: (x, y) are not used, the frame is found on the
 * screen by its own dots, and it lies over the picture around it. */
#define STILL_HD_FLOATING 1u

typedef struct StillHdImage {
    const uint32_t *argb;   /* 0xAARRGGBB, valid until the next call */
    int w, h;               /* the frame's size times the pack's scale */
    uint64_t serial;        /* changes with the image */
} StillHdImage;

/* A game's own option names its pack folder, before the video starts. The
 * environment variable still comes first; without either, <exe>/still_hd. */
void gpu_still_hd_use(const char *dir);
/* Loads the pack once. Returns 1 when there is one. */
int gpu_still_hd_init(void);
/* Guest thread, after a 24-bit decode: the words sent and the picture they gave
 * (macroblocks of 768 bytes, in decode order). */
void gpu_still_hd_decoded(const uint16_t *input, uint32_t halfwords,
                          const uint8_t *output, uint32_t bytes);
/* Presenter owner: the rows of the frame above the display area. A PAL frame
 * holds 576 rows and centres a 480-line picture in them. */
void gpu_still_hd_origin(int rows);
/* Presenter: a 24-bit frame (0xAARRGGBB, w x h). Returns 1 and fills *out when
 * a known picture is on screen. */
int gpu_still_hd_compose(const uint32_t *frame, int w, int h, StillHdImage *out);
/* A save state restores video memory without the words that made it, so it
 * carries the newest picture: its key and its original dots. 0 bytes without a
 * pack or before the first picture; a picture the pack lacks is ignored. */
uint32_t gpu_still_hd_state_bytes(void);
void gpu_still_hd_state_write(uint8_t *out);
void gpu_still_hd_state_read(const uint8_t *data, uint32_t len);
/* Presenter owner, before teardown. The next init reloads the pack. */
void gpu_still_hd_shutdown(void);
/* Waits for the pictures asked for so far (tests). */
void gpu_still_hd_flush(void);
/* JSON fields without braces. */
int gpu_still_hd_debug_json(char *out, size_t cap);

#ifdef __cplusplus
}
#endif
