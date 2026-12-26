#ifdef NDEBUG
#undef NDEBUG
#endif
/* Textures sent while a movie's 24-bit mode is still on must not be taken for pictures of the movie. */
#include <assert.h>
#include <stdio.h>
#include "depth24_fb_transfer.h"

int main(void) {
    /* 320x240 shown at 0,0: the band is 480 halfwords wide. */
    assert(depth24_transfer_is_movie(0, 0, 480, 240, 0, 0, 320, 240));
    assert(depth24_transfer_is_movie(0, 0, 480, 224, 0, 0, 320, 240));    /* a few rows less */
    assert(depth24_transfer_is_movie(0, 0, 512, 240, 0, 0, 320, 240));    /* wider than the band, but starts with it */
    assert(depth24_transfer_is_movie(0, 0, 768, 128, 0, 0, 512, 128));    /* MotK */
    assert(depth24_transfer_is_movie(0, 256, 480, 240, 0, 256, 320, 240)); /* second buffer */
    assert(depth24_transfer_is_movie(0, 0, 1024, 512, 0, 0, 320, 240));   /* whole VRAM: the caller stages it */
    assert(!depth24_transfer_is_movie(0, 0, 256, 256, 0, 0, 320, 240));   /* texture page (TM4) */
    assert(!depth24_transfer_is_movie(512, 0, 512, 480, 0, 0, 320, 240)); /* beside the band */
    assert(!depth24_transfer_is_movie(384, 0, 176, 480, 0, 0, 320, 240)); /* Gran Turismo 2, after its opening movie */
    assert(!depth24_transfer_is_movie(384, 0, 176, 480, 0, 0, 320, 480));
    assert(!depth24_transfer_is_movie(384, 0, 176, 480, 480, 0, 320, 240)); /* the same with the second buffer shown */
    assert(depth24_transfer_is_movie(480, 0, 480, 240, 480, 0, 320, 240));
    assert(depth24_transfer_is_movie(384, 0, 384, 240, 0, 0, 512, 240));  /* half a picture */
    assert(!depth24_transfer_is_movie(0, 0, 0, 240, 0, 0, 320, 240));
    puts("depth24_fb_transfer: OK");
    return 0;
}
