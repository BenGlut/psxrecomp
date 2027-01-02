#ifndef PSXRECOMP_GPU_HD_TEXTURES_H
#define PSXRECOMP_GPU_HD_TEXTURES_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Emulation-thread configuration. Roots are external user-owned directories;
 * a successful replacement session selects native CPU VRAM authority on GL.
 * Reconfiguration retains the previous session if opening the new root fails.
 * Empty root with both options off clears the current session. */
int gpu_hd_textures_configure(const char* root, int replacements_enabled,
                             int dump_enabled, char* error, size_t capacity);
/* Installer-only scan; never changes the active renderer session or user files.
 * Checks declared target and every replacement image; not full-game coverage. */
int gpu_hd_textures_validate_install(const char* input, const char* game_id,
    char* resolved, size_t resolved_capacity, char* message, size_t capacity);
/* A second pack for the textures the configured one does not replace: the
 * configured pack always wins. Beetle format. Used by the next configure or
 * reload; NULL or shutdown clears it. */
void gpu_hd_textures_set_fallback(const char* root);
void gpu_hd_textures_shutdown(void);
int gpu_hd_textures_reload(char* error, size_t capacity);
void gpu_hd_textures_set_dump_enabled(int enabled);
/* Emulation thread: preview native textures without changing the pack or its tracking. */
void gpu_hd_textures_toggle_preview(void);
/* Whether draws currently bypass the configured replacements. */
int gpu_hd_textures_native_preview(void);
int gpu_hd_textures_replacements_enabled(void);
int gpu_hd_textures_dump_enabled(void);
int gpu_hd_textures_active(void);
typedef struct GpuHdTextureDiag {
    const char* root;
    int active, replacements, dump, format;
    uint64_t draw_queries, matched_draws, ready_draws, applied_draws, dumped_textures;
    size_t replacement_count;
    const char* diagnostic;
    uint64_t pending_dump_sources;
    uint64_t composition_hits, composition_builds, composition_pixels;
    uint64_t gl_uploads, gl_evictions;
    uint64_t decoded_images, decode_evictions, decoded_bytes;
    uint64_t displayed_pictures;   /* uploads shown in HD without a draw */
    /* Compositions held now, their bytes, those dropped to make room, and
     * those (and their bytes) asked for since the previous reading. */
    uint64_t composition_kept, composition_bytes, composition_dropped;
    uint64_t composition_used, composition_used_bytes;
    /* Reference pictures: how many, the uploads looked for in them, found, refused
     * (of one colour, at places with different surroundings), and the time. */
    uint64_t reference_pictures, reference_searched, reference_found, reference_flat, reference_twice;
    double reference_index_ms, reference_worst_ms, reference_total_ms;
} GpuHdTextureDiag;
void gpu_hd_textures_get_diag(GpuHdTextureDiag* out);
void gpu_hd_textures_note_applied(void);
void gpu_hd_textures_note_gl_cache(int eviction);
/* Non-GL backends can observe native draws for dumping; replacements remain
 * an OpenGL presentation feature. */
void gpu_hd_textures_observe_draw(uint16_t texpage, uint16_t clut_x,
                                 uint16_t clut_y, const int limits[4],
                                 uint32_t texture_window, int semitransparent);

/* Native VRAM and residency hooks. A full restage resets identity rather than
 * pretending a savestate is an original texture upload. */
void gpu_hd_textures_set_vram(const uint16_t* vram);
/* Move to another copy of the same native VRAM (the GL render thread's
 * private copy and gpu.c's array match at every hand-off); keeps residency. */
void gpu_hd_textures_bind_vram(const uint16_t* vram);
/* Smooth motion's generated frames replay real frames' draws for
 * presentation only: their queries never dump (renderer thread). */
void gpu_hd_textures_suppress_dumps(int on);
/* Residency is hashed from the bound native VRAM after the write; words may
 * be NULL (a replayed upload whose payload already reached that VRAM). */
void gpu_hd_textures_track_upload(int x, int y, int width_words, int height,
                                 const uint16_t* words);
/* Header-before-payload invalidation and pre/post native copy observations. */
void gpu_hd_textures_begin_upload(int x, int y, int width_words, int height);
void gpu_hd_textures_begin_copy(int source_x, int source_y, int destination_x,
                                int destination_y, int width_words, int height);
void gpu_hd_textures_end_copy(void);
void gpu_hd_textures_invalidate(int x, int y, int width_words, int height);
void gpu_hd_textures_reset_tracking(void);
/* A full VRAM restage (savestate, rewind): reset residency, then re-admit the
 * Beetle-keyed upload rectangles seen this session whose restored words still
 * carry the same key. */
void gpu_hd_textures_restage(void);
/* Emulation thread: give an HD picture to a texture the game makes itself, so
 * that no pack made ahead can have it. words are the texture as the game
 * uploads it (width_words x height); palette_hash as in hd_texture_pack.h.
 * Works beside a pack in the Beetle format (or a fallback one) and gives way to
 * its files. Kept until the pack is configured or loaded again.
 * Returns 1 when the picture is there, 0 otherwise: the texture stays native. */
int gpu_hd_textures_add_picture(const uint16_t* words, int width_words, int height,
                                uint32_t palette_hash, const uint8_t* rgba,
                                uint32_t width, uint32_t picture_height);
/* Savestate sidecar (and rewind step): the upload residency at save time,
 * bound to a CRC of the whole native VRAM. Loading it after a restage restores
 * the identities only if the restored VRAM is exactly the VRAM they described,
 * so replacements match again without fabricating an upload. A Beetle-format
 * session also asks for the same pack. save returns 0 when there is nothing to
 * keep (no pack, or a hashed-name pack with no upload tracked); free(*data). */
int gpu_hd_textures_residency_save(uint8_t** data, size_t* size);
int gpu_hd_textures_residency_load(const uint8_t* data, size_t size);

typedef struct GpuHdTextureImage {
    const uint8_t* rgba;
    uint32_t width, height, stride;
    uint64_t cache_key;
    uint64_t generation;
    int32_t origin_u, origin_v;
    uint32_t source_width, source_height;
    /* 1: Beetle (native STP), 2: hashed non-ST, 3: hashed ST alpha encoding,
     * 4: composed cutout/STP/opaque classes (alpha 0/128/255), 5: indexed,
     * 6: as 1, but the artwork's alpha gives the STP bit everywhere. */
    int alpha_mode;
    void* lease;
} GpuHdTextureImage;
/* Startup only. The callback borrows the pixels and returns nonzero on
 * success. Only successful uploads consume the image and byte budgets. */
void gpu_hd_textures_preload_gl(size_t budget, unsigned limit,
                                int (*upload)(const GpuHdTextureImage*));

/* Inclusive page-UV bounds, before native raster writes the destination.
 * Texture-window masks are applied to the queried footprint. Pending decode,
 * ambiguity and unsupported geometry return native sampling. Ready partial
 * replacements compose with native holes; pending parts never decode here. */
int gpu_hd_textures_acquire_draw(uint16_t texpage, uint16_t clut_x,
                                uint16_t clut_y, const int limits[4],
                                uint32_t texture_window, int semitransparent,
                                GpuHdTextureImage* image);
void gpu_hd_textures_release_image(GpuHdTextureImage* image);
/* Renderer-thread variant: rgba may be NULL when the GL cache already owns
 * this immutable image. CPU callers use acquire_draw above. */
int gpu_hd_textures_acquire_gl_draw(uint16_t texpage, uint16_t clut_x,
    uint16_t clut_y, const int limits[4], uint32_t texture_window,
    int semitransparent, GpuHdTextureImage* image);
/* Renderer thread: the replacement of the picture on display when the game sent
 * it straight to the screen, in one upload, and nothing was drawn over it since.
 * origin_u/origin_v: the display's first pixel inside that upload, whose size is
 * source_width x source_height. *serial names the upload. Beetle format, native
 * size `width` x `height` in 15-bit pixels. Release the image as usual. */
int gpu_hd_textures_acquire_display(int x, int y, int width, int height,
                                    GpuHdTextureImage* image, uint64_t* serial);
/* Where whole copies of that upload lie (hd_texture_pack_copies). */
int gpu_hd_textures_display_copies(uint64_t serial, int rects[][4], int capacity);
/* Renderer thread: the pieces of pictures with a replacement that VRAM holds in
 * an area that was just uploaded. Each image's origin is where its area starts
 * in the picture. Release each image as usual. Returns how many were written. */
typedef struct GpuHdPiece {
    int area[4];                   /* x, y, width, height in VRAM */
    GpuHdTextureImage image;
} GpuHdPiece;
int gpu_hd_textures_acquire_pieces(int x, int y, int width, int height, GpuHdPiece* pieces, int capacity);
void gpu_hd_textures_note_displayed(void);

#ifdef __cplusplus
}
#endif
#endif
