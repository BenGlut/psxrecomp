/* gpu_still_hd.c -- HD replacement of 24-bit MDEC still pictures (see gpu_still_hd.h). */
#include "gpu_still_hd.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <zlib.h>

#include "psx_sdl.h"

#define STB_IMAGE_STATIC
#define STB_IMAGE_IMPLEMENTATION
#define STBI_NO_STDIO
#include "../third_party/stb_image.h"

#define STILL_SLOTS      3              /* the newest picture, the one it replaces, and one spare */
#define STILL_MAX_SIDE   1024
#define STILL_MAX_COUNT  (1u << 20)
#define STILL_FILE_MAX   (32u * 1024u * 1024u)
#define SMALL_SLOTS      16             /* frames of the small animations */
#define SMALL_HINTS      8
#define SMALL_TRIES      3              /* searches of the screen for one decoded frame */

enum { SLOT_EMPTY, SLOT_WANTED, SLOT_LOADING, SLOT_READY, SLOT_FAILED };

typedef struct Slot {
    int entry, state;
    uint64_t used;
    uint32_t *original;         /* w * h, ARGB */
    uint32_t *hd;               /* (w * scale) * (h * scale), ARGB */
} Slot;

/* A frame of a small animation (STILL_HD_FLOATING): the pack does not say where
 * it sits, it is found on the screen by its own dots. */
typedef struct Small {
    int entry;                  /* -1: empty */
    int px, py, tries;          /* px -1: not found yet */
    uint64_t used;
    uint32_t *original, *hd;
} Small;

static Small s_small[SMALL_SLOTS];
static struct { int w, h, x, y; } s_hints[SMALL_HINTS];
static int s_next_hint;
static uint64_t s_floating_known, s_floating_found;
static uint32_t s_floating_dots;

static int s_init, s_enabled, s_stopping;
static char s_root[1024], s_chosen[1024];
static StillHdEntry *s_entries;
static uint32_t s_count, s_scale;
static Slot s_slots[STILL_SLOTS];
static uint64_t s_clock, s_generation;
static SDL_mutex *s_mutex;
static SDL_cond *s_wake, *s_done;
static SDL_Thread *s_worker;

/* What the presenter last saw and answered. */
static uint32_t *s_frame, *s_out;
static size_t s_frame_cap, s_out_cap;
static int s_frame_w, s_frame_h, s_answer;
static int s_origin, s_frame_origin;    /* rows above the display area */
static uint64_t s_frame_generation, s_serial;

static uint64_t s_known, s_loads, s_failures, s_composed, s_frames, s_missed;
static uint32_t s_picture_bytes;      /* MDEC output of the pack's largest picture */
static uint32_t s_matched_dots, s_hd_dots;

static uint8_t *read_file(const char *path, size_t *len) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    uint8_t *data = NULL;
    long size;
    if (fseek(f, 0, SEEK_END) == 0 && (size = ftell(f)) > 0 && (unsigned long)size <= STILL_FILE_MAX &&
        fseek(f, 0, SEEK_SET) == 0 && (data = (uint8_t *)malloc((size_t)size)) != NULL) {
        if (fread(data, 1, (size_t)size, f) == (size_t)size) *len = (size_t)size;
        else { free(data); data = NULL; }
    }
    fclose(f);
    return data;
}

static int compare_key(uint32_t crc, uint32_t halfwords, const StillHdEntry *e) {
    if (crc != e->crc) return crc < e->crc ? -1 : 1;
    if (halfwords != e->halfwords) return halfwords < e->halfwords ? -1 : 1;
    return 0;
}

static int find_entry(uint32_t crc, uint32_t halfwords) {
    uint32_t lo = 0, hi = s_count;
    while (lo < hi) {
        const uint32_t mid = lo + (hi - lo) / 2;
        const int c = compare_key(crc, halfwords, &s_entries[mid]);
        if (!c) return (int)mid;
        if (c < 0) hi = mid;
        else lo = mid + 1;
    }
    return -1;
}

/* (w * scale) x (h * scale) ARGB, or NULL. */
static uint32_t *load_picture(const StillHdEntry *e, uint32_t scale) {
    static const char *const kinds[] = { "jpg", "png" };
    for (int k = 0; k < 2; k++) {
        char path[1100];
        const int n = snprintf(path, sizeof path, "%s/img/%05u.%s", s_root, (unsigned)e->image, kinds[k]);
        if (n < 0 || (size_t)n >= sizeof path) return NULL;
        size_t len = 0;
        uint8_t *file = read_file(path, &len);
        if (!file) continue;
        int w = 0, h = 0, channels = 0;
        uint8_t *rgba = NULL;
        if (stbi_info_from_memory(file, (int)len, &w, &h, &channels) &&
            w == (int)(e->w * scale) && h == (int)(e->h * scale))
            rgba = stbi_load_from_memory(file, (int)len, &w, &h, &channels, 4);
        free(file);
        if (!rgba) return NULL;
        uint32_t *out = (uint32_t *)malloc((size_t)w * (size_t)h * sizeof *out);
        if (out)
            for (size_t i = 0; i < (size_t)w * (size_t)h; i++)
                out[i] = 0xFF000000u | ((uint32_t)rgba[i * 4] << 16) |
                         ((uint32_t)rgba[i * 4 + 1] << 8) | rgba[i * 4 + 2];
        stbi_image_free(rgba);
        return out;
    }
    return NULL;
}

static Slot *wanted_slot(void) {
    Slot *best = NULL;
    for (int i = 0; i < STILL_SLOTS; i++)
        if (s_slots[i].state == SLOT_WANTED && (!best || s_slots[i].used > best->used)) best = &s_slots[i];
    return best;
}

static int worker(void *unused) {
    (void)unused;
    SDL_LockMutex(s_mutex);
    while (!s_stopping) {
        Slot *slot = wanted_slot();
        if (!slot) { SDL_CondWait(s_wake, s_mutex); continue; }
        const int entry = slot->entry;
        const StillHdEntry e = s_entries[entry];
        slot->state = SLOT_LOADING;
        SDL_UnlockMutex(s_mutex);
        uint32_t *hd = load_picture(&e, s_scale);
        SDL_LockMutex(s_mutex);
        if (slot->entry == entry && slot->state == SLOT_LOADING) {
            slot->hd = hd;
            slot->state = hd ? SLOT_READY : SLOT_FAILED;
            if (hd) s_loads++;
            else s_failures++;          /* missing or the wrong size: the picture stays as it is */
            s_generation++;
        } else {
            free(hd);           /* the slot was given to another picture meanwhile */
        }
        SDL_CondBroadcast(s_done);
    }
    SDL_UnlockMutex(s_mutex);
    return 0;
}

static int load_index(void) {
    char path[1100];
    const int n = snprintf(path, sizeof path, "%s/index.bin", s_root);
    if (n < 0 || (size_t)n >= sizeof path) return 0;
    size_t len = 0;
    uint8_t *file = read_file(path, &len);
    if (!file) return 0;
    uint32_t count = 0, scale = 0;
    int ok = len >= 16 && !memcmp(file, "STILHD01", 8);
    if (ok) {
        memcpy(&count, file + 8, 4);
        memcpy(&scale, file + 12, 4);
        ok = count > 0 && count <= STILL_MAX_COUNT && scale >= 2 && scale <= 4 &&
             len - 16 == (size_t)count * sizeof(StillHdEntry);
    }
    if (ok && (s_entries = (StillHdEntry *)malloc((size_t)count * sizeof *s_entries)) != NULL) {
        memcpy(s_entries, file + 16, (size_t)count * sizeof *s_entries);
        for (uint32_t i = 0; ok && i < count; i++) {
            const StillHdEntry *e = &s_entries[i];
            ok = e->w > 0 && e->w <= STILL_MAX_SIDE && e->h > 0 && e->h <= STILL_MAX_SIDE &&
                 e->coded_h >= e->h && e->coded_h <= STILL_MAX_SIDE && !(e->coded_h % 16) &&
                 (!i || compare_key(e->crc, e->halfwords, &s_entries[i - 1]) > 0);
        }
    } else ok = 0;
    free(file);
    if (!ok) {
        free(s_entries);
        s_entries = NULL;
        return 0;
    }
    s_count = count;
    s_scale = scale;
    for (uint32_t i = 0; i < count; i++) {
        if (s_entries[i].flags & STILL_HD_FLOATING) continue;
        const uint32_t bytes = (s_entries[i].w + 15u) / 16u * (s_entries[i].coded_h / 16u) * 768u;
        if (bytes > s_picture_bytes) s_picture_bytes = bytes;
    }
    return 1;
}

void gpu_still_hd_use(const char *dir) {
    const int n = snprintf(s_chosen, sizeof s_chosen, "%s", dir ? dir : "");
    if (n < 0 || (size_t)n >= sizeof s_chosen) s_chosen[0] = 0;
}

int gpu_still_hd_init(void) {
    if (s_init) return s_enabled;
    s_init = 1;
    const char *env = getenv("PSX_STILL_HD_DIR");
    if (env && env[0] == '0' && !env[1]) return 0;
    int n;
    if (env && env[0]) n = snprintf(s_root, sizeof s_root, "%s", env);
    else if (s_chosen[0]) n = snprintf(s_root, sizeof s_root, "%s", s_chosen);
    else {
        const char *base = SDL_GetBasePath();
        n = snprintf(s_root, sizeof s_root, "%sstill_hd", base ? base : "");
#if !defined(PSX_SDL3)
        SDL_free((void *)base);
#endif
    }
    if (n < 0 || (size_t)n >= sizeof s_root || !load_index()) return 0;
    for (int i = 0; i < STILL_SLOTS; i++) s_slots[i].entry = -1;
    for (int i = 0; i < SMALL_SLOTS; i++) s_small[i].entry = -1;
    s_mutex = SDL_CreateMutex();
    s_wake = SDL_CreateCond();
    s_done = SDL_CreateCond();
    if (s_mutex && s_wake && s_done) s_worker = SDL_CreateThread(worker, "psx-still-hd", NULL);
    if (!s_worker) { gpu_still_hd_shutdown(); s_init = 1; return 0; }
    s_enabled = 1;
    return 1;
}

void gpu_still_hd_shutdown(void) {
    s_enabled = 0;
    if (s_worker) {
        SDL_LockMutex(s_mutex);
        s_stopping = 1;
        SDL_CondBroadcast(s_wake);
        SDL_UnlockMutex(s_mutex);
        SDL_WaitThread(s_worker, NULL);
        s_worker = NULL;
    }
    for (int i = 0; i < STILL_SLOTS; i++) {
        free(s_slots[i].original);
        free(s_slots[i].hd);
    }
    memset(s_slots, 0, sizeof s_slots);
    for (int i = 0; i < SMALL_SLOTS; i++) {
        free(s_small[i].original);
        free(s_small[i].hd);
    }
    memset(s_small, 0, sizeof s_small);
    memset(s_hints, 0, sizeof s_hints);
    s_next_hint = 0;
    s_floating_known = s_floating_found = 0;
    s_floating_dots = 0;
    if (s_done) SDL_DestroyCond(s_done);
    if (s_wake) SDL_DestroyCond(s_wake);
    if (s_mutex) SDL_DestroyMutex(s_mutex);
    s_done = s_wake = NULL;
    s_mutex = NULL;
    free(s_entries); free(s_frame); free(s_out);
    s_entries = NULL; s_frame = s_out = NULL;
    s_frame_cap = s_out_cap = 0;
    s_frame_w = s_frame_h = s_answer = s_stopping = s_init = 0;
    s_origin = s_frame_origin = 0;
    s_count = s_scale = 0;
    s_known = s_loads = s_failures = s_composed = s_frames = s_missed = 0;
    s_picture_bytes = 0;
    s_matched_dots = s_hd_dots = 0;
}

void gpu_still_hd_flush(void) {
    if (!s_enabled) return;
    SDL_LockMutex(s_mutex);
    for (;;) {
        int busy = 0;
        for (int i = 0; i < STILL_SLOTS; i++)
            busy |= s_slots[i].state == SLOT_WANTED || s_slots[i].state == SLOT_LOADING;
        if (!busy) break;
        SDL_CondWait(s_done, s_mutex);
    }
    SDL_UnlockMutex(s_mutex);
}

/* Under the lock: the entry's slot, now the newest. `fresh` when its original
 * dots are still to be filled (the worker waits for the signal). */
static Slot *take_slot(int entry, int *fresh) {
    const StillHdEntry *e = &s_entries[entry];
    Slot *slot = NULL;
    *fresh = 0;
    for (int i = 0; i < STILL_SLOTS; i++)
        if (s_slots[i].entry == entry) slot = &s_slots[i];
    if (!slot) {
        slot = &s_slots[0];
        for (int i = 1; i < STILL_SLOTS; i++)
            if (s_slots[i].used < slot->used) slot = &s_slots[i];
        free(slot->hd);
        free(slot->original);
        slot->hd = NULL;
        slot->original = (uint32_t *)malloc((size_t)e->w * e->h * sizeof *slot->original);
        slot->entry = slot->original ? entry : -1;
        slot->state = slot->original ? SLOT_WANTED : SLOT_EMPTY;
        *fresh = 1;
    }
    slot->used = ++s_clock;
    return slot;
}

/* The MDEC's macroblocks, which run down columns, as rows of dots. */
static void dots_of(const StillHdEntry *e, const uint8_t *output, uint32_t *to) {
    const uint32_t rows = e->coded_h / 16u;
    for (uint32_t y = 0; y < e->h; y++)
        for (uint32_t x = 0; x < e->w; x++) {
            const uint8_t *p = output + (size_t)((x / 16u) * rows + y / 16u) * 768u +
                               ((y % 16u) * 16u + x % 16u) * 3u;
            to[y * e->w + x] =
                0xFF000000u | ((uint32_t)p[0] << 16) | ((uint32_t)p[1] << 8) | p[2];
        }
}

/* Guest thread: a frame of a small animation. Its picture is read here, not by
 * the worker: it is small, and a frame shown before its HD one would flicker. */
static void small_decoded(int entry, const uint8_t *output) {
    const StillHdEntry *e = &s_entries[entry];
    Small *slot = &s_small[0];
    SDL_LockMutex(s_mutex);
    s_floating_known++;
    for (int i = 0; i < SMALL_SLOTS; i++) {
        if (s_small[i].entry == entry) { slot = &s_small[i]; break; }
        if (s_small[i].used < slot->used) slot = &s_small[i];
    }
    const int fresh = slot->entry != entry;
    SDL_UnlockMutex(s_mutex);

    uint32_t *original = NULL, *hd = NULL;
    if (fresh) {                /* only this thread gives the small slots away */
        original = (uint32_t *)malloc((size_t)e->w * e->h * sizeof *original);
        if (original) {
            dots_of(e, output, original);
            hd = load_picture(e, s_scale);
        }
    }

    SDL_LockMutex(s_mutex);
    if (fresh) {
        free(slot->original);
        free(slot->hd);
        slot->original = original;
        slot->hd = hd;
        slot->entry = original && hd ? entry : -1;
        slot->px = slot->py = -1;
        if (hd) s_loads++;
        else s_failures++;
    }
    for (int i = 0; i < SMALL_HINTS && slot->px < 0; i++)
        if (s_hints[i].w == e->w && s_hints[i].h == e->h) { slot->px = s_hints[i].x; slot->py = s_hints[i].y; }
    slot->tries = 0;
    slot->used = ++s_clock;
    s_generation++;
    SDL_UnlockMutex(s_mutex);
}

/* One dot in nine of the frame at (px, py): is at least half of it on screen? */
static int small_there(const uint32_t *frame, int w, int h, const Small *s, int px, int py) {
    const StillHdEntry *e = &s_entries[s->entry];
    if (px < 0 || py < 0 || px + e->w > w || py + e->h > h) return 0;
    uint32_t same = 0, seen = 0;
    for (int y = 1; y < e->h; y += 3)
        for (int x = 1; x < e->w; x += 3, seen++)
            same += frame[(size_t)(py + y) * (size_t)w + (size_t)(px + x)] == s->original[(size_t)y * e->w + (size_t)x];
    return seen && same * 2u >= seen;
}

/* The whole screen, for a frame whose place is not known: eight of its dots
 * first (two may be under a cursor), then the frame. */
static int small_search(const uint32_t *frame, int w, int h, Small *s) {
    const StillHdEntry *e = &s_entries[s->entry];
    int sx[8], sy[8];
    for (int i = 0; i < 8; i++) {
        sx[i] = (int)((2 * (i % 4) + 1) * e->w / 8);
        sy[i] = (int)((2 * (i / 4) + 1) * e->h / 4);
        for (int k = 0; k < 8 && sx[i] + 1 < e->w; k++, sx[i]++)     /* a dot unlike its neighbour */
            if (s->original[(size_t)sy[i] * e->w + (size_t)sx[i]] != s->original[(size_t)sy[i] * e->w + (size_t)sx[i] + 1]) break;
    }
    for (int py = 0; py + e->h <= h; py++)
        for (int px = 0; px + e->w <= w; px++) {
            int misses = 0;
            for (int i = 0; i < 8 && misses < 3; i++)
                misses += frame[(size_t)(py + sy[i]) * (size_t)w + (size_t)(px + sx[i])] !=
                          s->original[(size_t)sy[i] * e->w + (size_t)sx[i]];
            if (misses < 3 && small_there(frame, w, h, s, px, py)) {
                s->px = px; s->py = py;
                return 1;
            }
        }
    return 0;
}

/* Under the lock: the small frames on this screen, newest first, one a place. */
static int small_on_screen(const uint32_t *frame, int w, int h, const Small **on) {
    Small *order[SMALL_SLOTS];
    int count = 0, n = 0, searches = 2;
    for (int i = 0; i < SMALL_SLOTS; i++) {
        Small *s = &s_small[i];
        if (s->entry < 0) continue;
        int k = count++;
        while (k && order[k - 1]->used < s->used) { order[k] = order[k - 1]; k--; }
        order[k] = s;
    }
    for (int i = 0; i < count; i++) {
        Small *s = order[i];
        const StillHdEntry *e = &s_entries[s->entry];
        int covered = 0;
        for (int k = 0; k < n; k++) {
            const StillHdEntry *o = &s_entries[on[k]->entry];
            covered |= s->px == on[k]->px && s->py == on[k]->py && e->w == o->w && e->h == o->h;
        }
        if (covered) continue;
        if (!small_there(frame, w, h, s, s->px, s->py)) {
            if (!searches || s->tries >= SMALL_TRIES) continue;
            searches--;
            s->tries++;
            if (!small_search(frame, w, h, s)) continue;
            s_floating_found++;
            int at = 0;
            while (at < SMALL_HINTS && !(s_hints[at].w == e->w && s_hints[at].h == e->h)) at++;
            if (at == SMALL_HINTS) { at = s_next_hint; s_next_hint = (s_next_hint + 1) % SMALL_HINTS; }
            s_hints[at].w = e->w; s_hints[at].h = e->h; s_hints[at].x = s->px; s_hints[at].y = s->py;
        }
        on[n++] = s;
    }
    return n;
}

void gpu_still_hd_decoded(const uint16_t *input, uint32_t halfwords,
                          const uint8_t *output, uint32_t bytes) {
    if (!s_enabled || !input || !output || !halfwords) return;
    const int entry = find_entry((uint32_t)crc32(0, (const Bytef *)input, (uInt)halfwords * 2u), halfwords);
    if (entry < 0) {                /* a movie, a small animation: not a picture of the pack */
        if (bytes >= s_picture_bytes) {     /* as large as a picture: counted, for coverage */
            SDL_LockMutex(s_mutex);
            s_missed++;
            SDL_UnlockMutex(s_mutex);
        }
        return;
    }
    const StillHdEntry *e = &s_entries[entry];
    const uint32_t rows = e->coded_h / 16u;
    if (bytes < (uint64_t)((e->w + 15u) / 16u) * rows * 768u) return;
    if (e->flags & STILL_HD_FLOATING) { small_decoded(entry, output); return; }

    SDL_LockMutex(s_mutex);
    s_known++;
    int fresh;
    Slot *slot = take_slot(entry, &fresh);
    if (fresh && slot->original) {
        dots_of(e, output, slot->original);
        SDL_CondSignal(s_wake);
    }
    s_generation++;
    SDL_UnlockMutex(s_mutex);
}

static const Slot *newest_slot(void) {
    const Slot *best = NULL;
    for (int i = 0; i < STILL_SLOTS; i++)
        if (s_slots[i].entry >= 0 && s_slots[i].original && (!best || s_slots[i].used > best->used))
            best = &s_slots[i];
    return best;
}

static void put32(uint8_t *p, uint32_t v) {
    for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (8 * i));
}
static uint32_t get32(const uint8_t *p) {
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

/* The state's picture: crc, halfwords, then w * h dots of 3 bytes. */
uint32_t gpu_still_hd_state_bytes(void) {
    if (!s_enabled) return 0;
    SDL_LockMutex(s_mutex);
    const Slot *slot = newest_slot();
    const uint32_t n = slot ? 8u + (uint32_t)s_entries[slot->entry].w * s_entries[slot->entry].h * 3u : 0u;
    SDL_UnlockMutex(s_mutex);
    return n;
}

void gpu_still_hd_state_write(uint8_t *out) {
    if (!s_enabled || !out) return;
    SDL_LockMutex(s_mutex);
    const Slot *slot = newest_slot();
    if (slot) {
        const StillHdEntry *e = &s_entries[slot->entry];
        put32(out, e->crc);
        put32(out + 4, e->halfwords);
        for (size_t i = 0; i < (size_t)e->w * e->h; i++)
            for (int k = 0; k < 3; k++) out[8 + i * 3 + k] = (uint8_t)(slot->original[i] >> (16 - 8 * k));
    }
    SDL_UnlockMutex(s_mutex);
}

void gpu_still_hd_state_read(const uint8_t *data, uint32_t len) {
    if (!s_enabled || !data || len < 8u) return;
    const int entry = find_entry(get32(data), get32(data + 4));
    if (entry < 0 || (s_entries[entry].flags & STILL_HD_FLOATING) || len != 8u + (uint32_t)s_entries[entry].w * s_entries[entry].h * 3u) return;
    SDL_LockMutex(s_mutex);
    int fresh;
    Slot *slot = take_slot(entry, &fresh);
    if (fresh && slot->original) {
        for (size_t i = 0; i < (size_t)s_entries[entry].w * s_entries[entry].h; i++)
            slot->original[i] = 0xFF000000u | (uint32_t)data[8 + i * 3] << 16 |
                                (uint32_t)data[9 + i * 3] << 8 | data[10 + i * 3];
        SDL_CondSignal(s_wake);
    }
    s_generation++;
    SDL_UnlockMutex(s_mutex);
}

/* A dot of no known picture (a small animation, the pointer): drawn as the
 * presenter's smooth filter draws the frame without a pack, not as a hard block
 * beside the HD dots. `out` is its scale x scale block. */
static void smooth_dot(const uint32_t *frame, int w, int h, int x, int y, int scale,
                       uint32_t *out, int out_w) {
    const uint32_t *row = frame + (size_t)y * (size_t)w;
    const uint32_t *up = y ? row - w : row, *down = y < h - 1 ? row + w : row;
    const int left = x ? x - 1 : x, right = x < w - 1 ? x + 1 : x;
    const uint32_t dot = row[x];
    if (row[left] == dot && row[right] == dot && up[x] == dot && down[x] == dot &&
        up[left] == dot && up[right] == dot && down[left] == dot && down[right] == dot) {
        for (int by = 0; by < scale; by++)          /* a flat place: black around the view */
            for (int bx = 0; bx < scale; bx++) out[(size_t)by * (size_t)out_w + (size_t)bx] = dot;
        return;
    }
    const unsigned d = 2u * (unsigned)scale;
    for (int by = 0; by < scale; by++) {
        const int v = 2 * by + 1 - scale;          /* from the dot's centre, in 1/d */
        const uint32_t *other = v < 0 ? up : down;
        const unsigned wy = (unsigned)(v < 0 ? -v : v);
        for (int bx = 0; bx < scale; bx++) {
            const int u = 2 * bx + 1 - scale, nx = u < 0 ? left : right;
            const unsigned wx = (unsigned)(u < 0 ? -u : u);
            const unsigned a = (d - wx) * (d - wy), b = wx * (d - wy), c = (d - wx) * wy, e = wx * wy;
            uint32_t mix = 0xFF000000u;
            for (int shift = 0; shift < 24; shift += 8)
                mix |= (((dot >> shift & 255u) * a + (row[nx] >> shift & 255u) * b +
                         (other[x] >> shift & 255u) * c + (other[nx] >> shift & 255u) * e +
                         d * d / 2u) / (d * d)) << shift;
            out[(size_t)by * (size_t)out_w + (size_t)bx] = mix;
        }
    }
}

/* One frame, under the lock. Returns whether a known picture is on it. */
static int compose(const uint32_t *frame, int w, int h) {
    const Slot *order[STILL_SLOTS];
    int n = 0;
    for (int i = 0; i < STILL_SLOTS; i++) {
        const Slot *s = &s_slots[i];
        if (s->entry < 0) continue;
        int k = n++;
        while (k && order[k - 1]->used < s->used) { order[k] = order[k - 1]; k--; }
        order[k] = s;
    }
    if (!n) return 0;
    const int scale = (int)s_scale, out_w = w * scale;
    uint32_t matched = 0, hd_dots = 0, floating = 0;
    const Small *on[SMALL_SLOTS];
    const int smalls = small_on_screen(frame, w, h, on);
    for (int y = 0; y < h; y++) {
        uint32_t *out = s_out + (size_t)y * (size_t)scale * (size_t)out_w;
        for (int x = 0; x < w; x++, out += scale) {
            const uint32_t dot = frame[(size_t)y * (size_t)w + (size_t)x];
            const uint32_t *hd = NULL;
            int stride = 0, known = 0;
            for (int k = 0; k < smalls && !hd; k++) {       /* an animation lies over its view */
                const StillHdEntry *e = &s_entries[on[k]->entry];
                const int px = x - on[k]->px, py = y - on[k]->py;
                if (px < 0 || py < 0 || px >= e->w || py >= e->h ||
                    on[k]->original[(size_t)py * e->w + (size_t)px] != dot) continue;
                known = 1;
                floating++;
                stride = e->w * scale;
                hd = on[k]->hd + (size_t)py * (size_t)scale * (size_t)stride + (size_t)px * (size_t)scale;
            }
            for (int k = 0; k < n && !hd; k++) {
                const StillHdEntry *e = &s_entries[order[k]->entry];
                const int px = x - e->x, py = y - s_origin - e->y;
                if (px < 0 || py < 0 || px >= e->w || py >= e->h ||
                    order[k]->original[(size_t)py * e->w + (size_t)px] != dot) continue;
                known = 1;
                if (order[k]->state == SLOT_READY) {
                    stride = e->w * scale;
                    hd = order[k]->hd + (size_t)py * (size_t)scale * (size_t)stride + (size_t)px * (size_t)scale;
                }
            }
            matched += (uint32_t)known;
            if (hd) {
                hd_dots++;
                for (int by = 0; by < scale; by++)
                    memcpy(out + (size_t)by * (size_t)out_w, hd + (size_t)by * (size_t)stride,
                           (size_t)scale * sizeof *out);
            } else {
                smooth_dot(frame, w, h, x, y, scale, out, out_w);
            }
        }
    }
    s_matched_dots = matched;
    s_hd_dots = hd_dots;
    s_floating_dots = floating;
    /* Another 24-bit screen (a movie) may share a few dots with a picture seen
     * before: a picture is on screen only when at least half of it matches. */
    const StillHdEntry *newest = &s_entries[order[0]->entry];
    return hd_dots && (uint64_t)matched * 2u >= (uint64_t)newest->w * newest->h;
}

void gpu_still_hd_origin(int rows) {
    if (!s_enabled) return;
    SDL_LockMutex(s_mutex);
    s_origin = rows;
    SDL_UnlockMutex(s_mutex);
}

int gpu_still_hd_compose(const uint32_t *frame, int w, int h, StillHdImage *out) {
    if (!s_enabled || !frame || !out || w <= 0 || h <= 0 || w > STILL_MAX_SIDE || h > STILL_MAX_SIDE) return 0;
    const size_t dots = (size_t)w * (size_t)h, scale = s_scale;
    SDL_LockMutex(s_mutex);
    if (!s_clock) { SDL_UnlockMutex(s_mutex); return 0; }
    if (dots > s_frame_cap) {
        uint32_t *grown = (uint32_t *)realloc(s_frame, dots * sizeof *grown);
        if (grown) { s_frame = grown; s_frame_cap = dots; s_frame_w = 0; }
    }
    if (dots * scale * scale > s_out_cap) {
        uint32_t *grown = (uint32_t *)realloc(s_out, dots * scale * scale * sizeof *grown);
        if (grown) { s_out = grown; s_out_cap = dots * scale * scale; s_frame_w = 0; }
    }
    if (dots > s_frame_cap || dots * scale * scale > s_out_cap) { SDL_UnlockMutex(s_mutex); return 0; }
    if (w != s_frame_w || h != s_frame_h || s_generation != s_frame_generation || s_origin != s_frame_origin ||
        memcmp(frame, s_frame, dots * sizeof *frame)) {
        s_answer = compose(frame, w, h);
        memcpy(s_frame, frame, dots * sizeof *frame);
        s_frame_w = w; s_frame_h = h;
        s_frame_generation = s_generation;
        s_frame_origin = s_origin;
        s_serial++;
    }
    const int answer = s_answer;
    s_frames++;
    if (answer) {
        out->argb = s_out;
        out->w = w * (int)scale;
        out->h = h * (int)scale;
        out->serial = s_serial;
        s_composed++;
    }
    SDL_UnlockMutex(s_mutex);
    return answer;
}

int gpu_still_hd_debug_json(char *out, size_t cap) {
    if (!out || !cap) return 0;
    if (s_mutex) SDL_LockMutex(s_mutex);
    const int n = snprintf(out, cap,
        "\"enabled\":%d,\"pictures\":%u,\"scale\":%u,\"known_decodes\":%llu,\"loaded\":%llu,"
        "\"failed\":%llu,\"frames\":%llu,\"presented_hd\":%llu,\"missed_pictures\":%llu,\"matched_dots\":%u,\"hd_dots\":%u,\"frame\":[%d,%d],"
        "\"small_decodes\":%llu,\"small_found\":%llu,\"small_dots\":%u",
        s_enabled, (unsigned)s_count, (unsigned)s_scale, (unsigned long long)s_known,
        (unsigned long long)s_loads, (unsigned long long)s_failures, (unsigned long long)s_frames,
        (unsigned long long)s_composed, (unsigned long long)s_missed,
        (unsigned)s_matched_dots, (unsigned)s_hd_dots, s_frame_w, s_frame_h,
        (unsigned long long)s_floating_known, (unsigned long long)s_floating_found, (unsigned)s_floating_dots);
    if (s_mutex) SDL_UnlockMutex(s_mutex);
    return n;
}
