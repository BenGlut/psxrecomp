#include "psx_path_utf8.h"
#include "composition_cache.h"
#include "hd_upload_rows.hpp"
#include "gpu_hd_textures.h"
#include "gpu_gl_renderer.h"
#include "hd_texture_pack.h"
#include "hashed_texture_pack.h"
#include "texture_pack_preload.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <vector>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <memory>
#include <new>
#include <string>
#include <vector>

namespace {
constexpr size_t kVramWords = 1024u * 512u;
/* What one view asks for must fit, or the least recently used rule rebuilds
 * it all at every picture: Tomb Raider III's worst second asked for 561
 * compositions, 32 MiB (first level, DualPass HD pack, 2026-12-29). */
constexpr size_t kCompositionBudget = 64u * 1024u * 1024u;
/* A tiled scene can use hundreds of small compositions per frame. The byte
 * budget above bounds memory; a limit of sixteen, then of 256 entries,
 * thrashed below that budget. The count only guards against endless ones. */
constexpr size_t kCompositionCount = 4096;
constexpr uint32_t kCompositionDimension = 8192;
constexpr size_t kMaxParts = 64;
/* Elective full preload of an installed pack: at most this much pixel storage
 * pinned across both formats, decoded by at most this many threads. Anything
 * beyond decodes on demand under the normal budget. */
constexpr size_t kPreloadMaxBytes = size_t{512} * 1024u * 1024u;
constexpr unsigned kPreloadThreads = 4;
constexpr int kMaxPieces = 64;          /* pictures in one uploaded area */
using psx_hd::Composition;
const uint16_t* native_vram = nullptr;

/* VRAM rectangles that held a texture the pack replaces, so that it can be
 * found again when the same words come back without its own upload: a restored
 * savestate, or an area the game saved and puts back in other blocks. Bounded
 * by count and by area, the least recently seen dropped first. The area is four
 * VRAMs, not one: a game may upload its tiles once and change the other sheets
 * for twenty levels, and the tiles must still be known when their area is saved
 * and put back. Only a restored savestate checks all of them again. */
class LearnedRects {
public:
    using Rect = std::array<uint16_t, 4>;   /* x, y, width, height in words */
    explicit LearnedRects(size_t most) : most_(most) {}
    /* The words at `rect` now are a texture the pack replaces. */
    void learn(const Rect& rect) {
        size_t at = size_t(std::find(rects_.begin(), rects_.end(), rect) - rects_.begin());
        if (at == rects_.size()) {
            rects_.push_back(rect); seen_.emplace_back(); area_ += area(rect);
        }
        Seen& seen = seen_[at];
        seen.last = ++clock_;
        const uint32_t mark = sample(rect);
        if (std::find(seen.marks.begin(), seen.marks.begin() + seen.count, mark) ==
            seen.marks.begin() + seen.count) {
            if (seen.count < seen.marks.size()) seen.marks[seen.count++] = mark;
            else seen.marks[seen.next++ % seen.marks.size()] = mark;
        }
        while (rects_.size() > 1 && (rects_.size() > most_ || area_ > kMostArea)) {
            const size_t oldest = size_t(std::min_element(seen_.begin(), seen_.end(),
                [](const Seen& a, const Seen& b) { return a.last < b.last; }) - seen_.begin());
            area_ -= area(rects_[oldest]);
            rects_[oldest] = rects_.back(); seen_[oldest] = seen_.back();
            rects_.pop_back(); seen_.pop_back();
        }
    }
    /* Every rectangle, least recently seen first. */
    std::vector<Rect> all() const { return ordered([](size_t) { return true; }); }
    /* Those an upload to `block` touches and whose words may be a texture seen
     * there. A few sampled words decide, so that uploads of other things (a
     * movie played over old textures) are not hashed again and again. */
    std::vector<Rect> back_in(const Rect& block) const {
        return ordered([&](size_t i) {
            const Rect& r = rects_[i];
            if (r == block || !overlap(r[0], r[2], block[0], block[2], 1024) ||
                !overlap(r[1], r[3], block[1], block[3], 512)) return false;
            const Seen& seen = seen_[i];
            const auto end = seen.marks.begin() + seen.count;
            return std::find(seen.marks.begin(), end, sample(r)) != end;
        });
    }
private:
    struct Seen {
        uint64_t last = 0;
        std::array<uint32_t, 8> marks{};   /* sample() of the textures seen here */
        uint32_t count = 0, next = 0;
    };
    static size_t area(const Rect& r) { return size_t(r[2]) * r[3]; }
    /* Two spans on an axis that wraps at `size`. */
    static bool overlap(unsigned a, unsigned an, unsigned b, unsigned bn, unsigned size) {
        return ((b - a) & (size - 1)) < an || ((a - b) & (size - 1)) < bn;
    }
    static uint32_t sample(const Rect& r) {
        const size_t last = area(r) - 1;
        uint32_t hash = 2166136261u;
        for (size_t i = 0; i < 16; ++i) {
            const size_t at = last * i / 15;
            hash = (hash ^ native_vram[((r[1] + at / r[2]) & 511) * 1024 + ((r[0] + at % r[2]) & 1023)]) * 16777619u;
        }
        return hash;
    }
    template <class Wanted> std::vector<Rect> ordered(Wanted wanted) const {
        std::vector<size_t> found;
        for (size_t i = 0; i < rects_.size(); ++i) if (wanted(i)) found.push_back(i);
        std::sort(found.begin(), found.end(), [&](size_t a, size_t b) { return seen_[a].last < seen_[b].last; });
        std::vector<Rect> result;
        for (const size_t i : found) result.push_back(rects_[i]);
        return result;
    }
    static constexpr size_t kMostArea = 4 * kVramWords;
    size_t most_;
    std::vector<Rect> rects_;
    std::vector<Seen> seen_;
    size_t area_ = 0;
    uint64_t clock_ = 0;
};
struct Session {
    std::string root;
    std::string fallback; /* the pack used where root has no replacement */
    HdTexturePack* beetle = nullptr;
    HashedTexturePack* hashed = nullptr;
    size_t hashed_count = 0; /* replacements in hashed: looked up before beetle */
    bool replacements = false;
    bool native_preview = false;
    bool dump = false;
    bool dump_failed = false;
    bool copy_pending = false;
    psx_hd::CompositionCache compositions{kCompositionBudget, kCompositionCount};
    std::string dump_error;
    std::deque<std::string> diagnostics;
    /* CRC-32 packs only. VRAM copies have a list of their own: a game that
     * copies sprites to ever new places must not push the uploads out. */
    LearnedRects learned{2048}, learned_copies{256};
    psx_hd::UploadRows upload_rows;
    GpuHdTextureDiag diag{};
    ~Session() { hd_texture_pack_destroy(beetle); hashed_texture_pack_destroy(hashed); }
};
struct Lease {
    HdTexturePixels beetle{};
    HashedTexturePixels hashed{};
    std::shared_ptr<Composition> composition;
    ~Lease() { hd_texture_pixels_release(&beetle); hashed_texture_pixels_release(&hashed); }
};
std::unique_ptr<Session> session;
std::string fallback_root;
uint64_t generation = 1;
uint64_t composition_serial = 0;

using DecodedParts = std::array<std::shared_ptr<const psx_texpreload::Image>, kMaxParts>;

void fail(char* error, size_t capacity, const char* message) {
    if (error && capacity) std::snprintf(error, capacity, "%s", message);
}
bool is_beetle_root(const std::filesystem::path& root) {
    std::error_code error;
    if (std::filesystem::exists(root / "Hashes.ini", error)) return true;
    if (std::filesystem::exists(root.parent_path() / "Hashes.ini", error)) return true;
    const auto name = psx_path::utf8(root.filename());
    const std::string suffix = "-texture-replacements";
    return name.size() >= suffix.size() &&
           name.compare(name.size() - suffix.size(), suffix.size(), suffix) == 0;
}
int window_coord(int value, int mask, int offset) {
    return (value & ~(mask * 8)) | ((offset & mask) * 8);
}
bool make_query(uint16_t texpage, uint16_t cx, uint16_t cy, const int limits[4],
                uint32_t window, HdTextureDrawQuery& query) {
    if (!native_vram || !limits || ((texpage >> 7) & 3u) == 3u) return false;
    if (limits[0] < 0 || limits[1] < 0 || limits[2] > 255 || limits[3] > 255 ||
        limits[0] > limits[2] || limits[1] > limits[3]) return false;
    int first[2] = {255,255}, last[2] = {0,0};
    for (int axis = 0; axis < 2; ++axis) {
        int mask = (window >> (axis * 5)) & 31;
        int offset = (window >> (10 + axis * 5)) & 31;
        for (int p = limits[axis]; p <= limits[axis + 2]; ++p) {
            const int mapped = window_coord(p, mask, offset);
            first[axis] = std::min(first[axis], mapped);
            last[axis] = std::max(last[axis], mapped);
        }
    }
    query = {};
    query.page_x = (texpage & 15u) * 64u;
    query.page_y = ((texpage >> 4) & 1u) * 256u;
    query.depth = (texpage >> 7) & 3u;
    query.u_first = static_cast<uint8_t>(first[0]);
    query.u_last = static_cast<uint8_t>(last[0]);
    query.v_first = static_cast<uint8_t>(first[1]);
    query.v_last = static_cast<uint8_t>(last[1]);
    query.clut_x = cx; query.clut_y = cy;
    query.vram = native_vram; query.vram_word_count = kVramWords;
    return true;
}
/* 0 cutout, 128 see-through, 255 opaque; 254 opaque by a picture named without
 * ST, which leaves the see-through bit of a semi primitive to the game's texel. */
uint8_t replacement_class(const uint8_t* pixel, bool semi) {
    if (!semi) return pixel[3] >= 128 ? 254 : 0;
    if (!(pixel[0] | pixel[1] | pixel[2] | pixel[3])) return 0;
    if (pixel[3] <= 242) return 128;
    return (pixel[0] | pixel[1] | pixel[2]) ? 255 : 0;
}
void replacement_pixel(const HashedTexturePixels& image, bool semi, bool linear,
                       double x, double y, uint8_t* output) {
    const int nx = std::clamp(static_cast<int>(std::floor(x)), 0, static_cast<int>(image.width) - 1);
    const int ny = std::clamp(static_cast<int>(std::floor(y)), 0, static_cast<int>(image.height) - 1);
    const uint8_t* nearest = image.rgba + static_cast<size_t>(ny) * image.stride + nx * 4;
    const uint8_t alpha = replacement_class(nearest, semi);
    output[3] = alpha;
    if (!alpha) { output[0] = output[1] = output[2] = 0; return; }
    if (!linear) { std::memcpy(output, nearest, 3); return; }
    /* Scaling filters colors within the nearest PSX class. Alpha class is
     * discrete: mixing cutout/STP/opaque would alter the primitive's blend. */
    x -= 0.5; y -= 0.5;
    const int bx = static_cast<int>(std::floor(x)), by = static_cast<int>(std::floor(y));
    const double fx = x - bx, fy = y - by;
    double sum[3]{}, weight = 0;
    for (int dy = 0; dy < 2; ++dy) for (int dx = 0; dx < 2; ++dx) {
        const int px = std::clamp(bx + dx, 0, static_cast<int>(image.width) - 1);
        const int py = std::clamp(by + dy, 0, static_cast<int>(image.height) - 1);
        const uint8_t* pixel = image.rgba + static_cast<size_t>(py) * image.stride + px * 4;
        if (replacement_class(pixel, semi) != alpha) continue;
        const double w = (dx ? fx : 1 - fx) * (dy ? fy : 1 - fy);
        for (int channel = 0; channel < 3; ++channel) sum[channel] += pixel[channel] * w;
        weight += w;
    }
    for (int channel = 0; channel < 3; ++channel)
        output[channel] = weight > 0 ? static_cast<uint8_t>(std::clamp(sum[channel] / weight + 0.5, 0.0, 255.0)) : nearest[channel];
}
void native_pixel(const HdTextureDrawQuery& query, const std::array<uint16_t,256>& palette,
                  int u, int v, uint8_t* output) {
    const unsigned per_word = 4u >> query.depth;
    uint16_t word = query.vram[(query.page_y + v) * 1024u + query.page_x + u / per_word];
    if (query.depth == HD_TEXTURE_DEPTH_4BPP) word = palette[(word >> ((u & 3) * 4)) & 15];
    else if (query.depth == HD_TEXTURE_DEPTH_8BPP) word = palette[(word >> ((u & 1) * 8)) & 255];
    output[0] = static_cast<uint8_t>(((word & 31u) * 255u + 15u) / 31u);
    output[1] = static_cast<uint8_t>((((word >> 5) & 31u) * 255u + 15u) / 31u);
    output[2] = static_cast<uint8_t>((((word >> 10) & 31u) * 255u + 15u) / 31u);
    output[3] = !word ? 0 : (word & 0x8000u) ? 128 : 255;
}
std::vector<uint64_t> composition_signature(const HdTextureDrawQuery& query,
    const std::array<HashedTextureMatch,kMaxParts>& matches, size_t count,
    std::array<uint16_t,256>& palette) {
    const unsigned per_word = 4u >> query.depth;
    const unsigned first_word = query.u_first / per_word, last_word = query.u_last / per_word;
    const uint32_t native_height = query.v_last - query.v_first + 1;
    const size_t palette_size = query.depth == HD_TEXTURE_DEPTH_4BPP ? 16 : query.depth == HD_TEXTURE_DEPTH_8BPP ? 256 : 0;
    for (size_t i = 0; i < palette_size; ++i)
        palette[i] = query.vram[(query.clut_y & 511u) * 1024u + ((query.clut_x + i) & 1023u)];
    std::vector<uint64_t> signature{
        static_cast<uint64_t>(query.page_x) | (static_cast<uint64_t>(query.page_y) << 16) | (static_cast<uint64_t>(query.depth) << 32),
        static_cast<uint64_t>(query.u_first) | (static_cast<uint64_t>(query.v_first) << 8) |
            (static_cast<uint64_t>(query.u_last) << 16) | (static_cast<uint64_t>(query.v_last) << 24),
        hashed_texture_hash_rect(query.vram, query.vram_word_count, query.page_x + first_word,
            query.page_y + query.v_first, last_word - first_word + 1, native_height),
        hashed_texture_hash_words_le(palette.data(), palette_size)};
    signature.push_back(hashed_texture_pack_linear_filter(session->hashed) != 0);
    for (size_t i = 0; i < count; ++i) {
        const auto& match = matches[i];
        signature.insert(signature.end(), {match.entry_id, static_cast<uint32_t>(match.origin_u),
            static_cast<uint32_t>(match.origin_v), match.source_width, match.source_height,
            static_cast<uint32_t>(match.clip_u), static_cast<uint32_t>(match.clip_v),
            match.clip_width, match.clip_height, match.key.semitransparent});
    }
    return signature;
}
std::shared_ptr<Composition> find_composition(const std::vector<uint64_t>& signature, uint64_t ready_mask) {
    auto cached = session->compositions.find(signature, ready_mask);
    if (cached) ++session->diag.composition_hits;
    return cached;
}
std::shared_ptr<Composition> compose(const HdTextureDrawQuery& query,
    const std::array<HashedTextureMatch,kMaxParts>& matches, const DecodedParts& decoded, size_t count,
    std::vector<uint64_t> signature, const std::array<uint16_t,256>& palette) {
    const unsigned per_word = 4u >> query.depth;
    if (query.page_x + query.u_last / per_word >= 1024 || query.page_y + query.v_last >= 512) return {};
    const uint32_t native_width = query.u_last - query.u_first + 1;
    const uint32_t native_height = query.v_last - query.v_first + 1;
    const bool linear = hashed_texture_pack_linear_filter(session->hashed) != 0;
    double scale_x = 1, scale_y = 1;
    uint64_t ready_mask = 0;
    for (size_t i = 0; i < count; ++i) {
        if (!decoded[i]) continue;
        const auto& pixel = *decoded[i];
        ready_mask |= UINT64_C(1) << i;
        scale_x = std::max(scale_x, static_cast<double>(pixel.width) / matches[i].source_width);
        scale_y = std::max(scale_y, static_cast<double>(pixel.height) / matches[i].source_height);
    }
    if (auto cached = find_composition(signature, ready_mask)) return cached;
    const double wanted_width = std::ceil(native_width * scale_x);
    const double wanted_height = std::ceil(native_height * scale_y);
    if (wanted_width > kCompositionDimension || wanted_height > kCompositionDimension) return {};
    const uint32_t width = static_cast<uint32_t>(wanted_width), height = static_cast<uint32_t>(wanted_height);
    const size_t bytes = static_cast<size_t>(width) * height * 4u;
    if (bytes > kCompositionBudget) return {};
    session->compositions.make_room(bytes);
    auto result = std::make_shared<Composition>();
    result->signature = std::move(signature); result->width = width; result->height = height;
    result->ready_mask = ready_mask;
    result->rgba.resize(bytes);
    for (uint32_t y = 0; y < height; ++y) for (uint32_t x = 0; x < width; ++x)
        native_pixel(query, palette, query.u_first + (static_cast<uint64_t>(x) * 2 + 1) * native_width / (width * 2u),
            query.v_first + (static_cast<uint64_t>(y) * 2 + 1) * native_height / (height * 2u),
            result->rgba.data() + (static_cast<size_t>(y) * width + x) * 4);
    for (size_t i = 0; i < count; ++i) {
        if (!decoded[i]) continue;
        // A draw may reference 64 full images. Expand one only when it is
        // needed, after checking both the cache and the output size.
        Lease part;
        if (!psx_texpreload::Lease::acquire(decoded[i], part.hashed)) return {};
        const auto& image = part.hashed;
        const auto& match = matches[i];
        const int x0 = std::clamp(static_cast<int>(std::floor((match.clip_u - query.u_first) * static_cast<double>(width) / native_width)), 0, static_cast<int>(width));
        const int y0 = std::clamp(static_cast<int>(std::floor((match.clip_v - query.v_first) * static_cast<double>(height) / native_height)), 0, static_cast<int>(height));
        const int x1 = std::clamp(static_cast<int>(std::ceil((match.clip_u + match.clip_width - query.u_first) * static_cast<double>(width) / native_width)), 0, static_cast<int>(width));
        const int y1 = std::clamp(static_cast<int>(std::ceil((match.clip_v + match.clip_height - query.v_first) * static_cast<double>(height) / native_height)), 0, static_cast<int>(height));
        for (int y = y0; y < y1; ++y) for (int x = x0; x < x1; ++x) {
            const double u = query.u_first + (x + 0.5) * native_width / width;
            const double v = query.v_first + (y + 0.5) * native_height / height;
            if (u < match.clip_u || u >= match.clip_u + match.clip_width ||
                v < match.clip_v || v >= match.clip_v + match.clip_height) continue;
            replacement_pixel(image, match.key.semitransparent != 0, linear,
                (u - match.origin_u) * image.width / match.source_width,
                (v - match.origin_v) * image.height / match.source_height,
                result->rgba.data() + (static_cast<size_t>(y) * width + x) * 4);
        }
    }
    ++session->diag.composition_builds;
    session->diag.composition_pixels += static_cast<uint64_t>(width) * height;
    result->cache_key = (UINT64_C(1) << 63) | ++composition_serial;
    session->compositions.insert(result);
    return result;
}
bool dumps_suppressed = false;
void dump_query(const HdTextureDrawQuery& query, int semi) {
    if (!session->dump || session->dump_failed || dumps_suppressed) return;
    char error[256]{};
    const int status = hashed_texture_pack_dump_draw(session->hashed, &query, semi, error, sizeof(error));
    if (status == HD_TEXTURE_LOOKUP_FOUND) ++session->diag.dumped_textures;
    if (status < 0) {
        /* Keep the configured raster authority until a safe session boundary.
         * Tearing it down inside a pre-draw query would lose command order. */
        session->dump_failed = true;
        session->dump_error = error;
    }
}
}

static int configure_pack(const char* root, int replacements,
                          int dump, char* error, size_t capacity) {
    if (error && capacity) error[0] = 0;
    if ((!root || !root[0]) && !replacements && !dump) {
        gpu_hd_textures_shutdown(); return 1;
    }
    if (!root || !root[0]) { fail(error, capacity, "Select an external texture-pack directory."); return 0; }
    try {
        auto next = std::make_unique<Session>();
        next->root = root; next->replacements = replacements != 0; next->dump = dump != 0;
        const bool beetle = is_beetle_root(std::filesystem::u8path(root));
        if (beetle) {
            if (!hd_texture_pack_create(root, &next->beetle, error, capacity)) return 0;
        } else {
            char ignored[256]{};
            hd_texture_pack_create(root, &next->beetle, ignored, sizeof(ignored));
        }
        if (!next->beetle) {
            auto directory = std::filesystem::u8path(root);
            if (psx_path::utf8(directory.filename()) == "replacements") directory = directory.parent_path();
            std::filesystem::create_directories(directory / "replacements");
            std::filesystem::create_directories(directory / "dumps");
        }
        if (!hashed_texture_pack_create(root, &next->hashed, error, capacity)) return 0;
        {
            HashedTexturePackInfo hashed_info{};
            hashed_texture_pack_get_info(next->hashed, &hashed_info);
            next->hashed_count = hashed_info.replacement_count;
            /* Numeric names put where hashed names go are still a pack. A folder
             * with hashed pictures keeps theirs. */
            char ignored[256]{};
            if (!next->beetle && !next->hashed_count)
                hd_texture_pack_create(psx_path::utf8(std::filesystem::u8path(root) / "replacements").c_str(),
                                       &next->beetle, ignored, sizeof(ignored));
        }
        next->fallback = replacements ? fallback_root : std::string();
        std::error_code same_error;
        if (!next->fallback.empty() && !(next->beetle &&
                std::filesystem::equivalent(std::filesystem::u8path(next->fallback),
                                            std::filesystem::u8path(root), same_error))) {
            char problem[512]{};
            const int added = next->beetle
                ? hd_texture_pack_add_missing(next->beetle, next->fallback.c_str(), problem, sizeof(problem))
                : hd_texture_pack_create(next->fallback.c_str(), &next->beetle, problem, sizeof(problem));
            if (added)
                std::fprintf(stdout, "psxrecomp: texture pack fallback '%s'\n", next->fallback.c_str());
            else
                std::fprintf(stderr, "psxrecomp: texture pack fallback '%s' left out: %s\n",
                             next->fallback.c_str(), problem);
        }
        if (next->replacements) {
            /* Replacements decoded and resident before the game draws, within
             * kPreloadMaxBytes; the rest stays on the budgeted async path. */
            const auto t0 = std::chrono::steady_clock::now();
            HdTexturePreloadResult dr{}, br{};
            const int dstatus = hashed_texture_pack_preload(next->hashed, kPreloadMaxBytes,
                                                          kPreloadThreads, &dr);
            int bstatus = 1;
            if (next->beetle) {
                const size_t left = dr.bytes < kPreloadMaxBytes ? kPreloadMaxBytes - dr.bytes : 0;
                bstatus = hd_texture_pack_preload(next->beetle, left, kPreloadThreads, &br);
            }
            const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - t0).count();
            const int requested = dr.requested + br.requested;
            if (requested > 0 || dstatus < 0 || bstatus < 0)
                std::fprintf(stdout, "psxrecomp: texture pack: preloaded %d/%d images (%.1f MiB) in %lld ms"
                             "%s; %d over the %u MiB preload cap, %d failed (%d worker errors);"
                             " the rest decode on demand\n",
                             dr.loaded + br.loaded, requested, (dr.bytes + br.bytes) / 1048576.0,
                             static_cast<long long>(ms),
                             (dstatus < 0 || bstatus < 0) ? " (preload error)" :
                             (dstatus == 1 && bstatus == 1) ? " (complete)" : " (partial)",
                             dr.over_budget + br.over_budget, static_cast<unsigned>(kPreloadMaxBytes / (1024u * 1024u)),
                             dr.failed + br.failed, dr.worker_errors + br.worker_errors);
        }
        /* Quiesce renderer users (GL render thread: dump_draw appends to the
         * old session's sources) before flushing its dumps or reading its
         * residency; the cache is rebuilt from the new session. */
        if (session) gl_renderer_clear_hd_texture_cache();
        if (session) {
            char dump_error[256]{};
            if (hashed_texture_pack_flush_dumps(session->hashed, dump_error, sizeof(dump_error)) < 0) {
                session->dump_error = dump_error;
                fail(error, capacity, dump_error); return 0;
            }
        }
        if (session && (session->replacements || session->dump) && session->root == next->root &&
            session->fallback == next->fallback) {
            if (!hashed_texture_pack_copy_tracking(next->hashed, session->hashed)) {
                fail(error, capacity, "Could not preserve texture-upload tracking during reload."); return 0;
            }
            if (session->beetle && next->beetle) {
                uint8_t* saved = nullptr; size_t saved_size = 0;
                if (!hd_texture_pack_tracking_state_save(session->beetle, &saved, &saved_size)) {
                    fail(error, capacity, "Could not save Beetle texture-upload tracking during reload."); return 0;
                }
                const int restored = hd_texture_pack_tracking_state_load(next->beetle, saved, saved_size);
                std::free(saved);
                if (!restored) { fail(error, capacity, "Could not restore Beetle texture-upload tracking during reload."); return 0; }
                /* Restage after rewind/load rehashes these bounded upload
                 * rectangles against restored VRAM. A same-pack reload must
                 * preserve that knowledge as well as current residency. */
                next->learned = session->learned;
                next->learned_copies = session->learned_copies;
            }
        }
        /* This also flushes all queued users before old replacement textures
         * and pixel leases may be destroyed. */
        gl_renderer_set_hd_texture_mode(next->replacements || next->dump);
        gl_renderer_clear_hd_texture_cache();
        session = std::move(next); ++generation;
        HashedTexturePackInfo info{};
        hashed_texture_pack_get_info(session->hashed, &info);
        size_t replacements_found = info.replacement_count;
        size_t ambiguous = info.ambiguous_count;
        if (session->beetle) {
            HdTexturePackInfo beetle_info{};
            hd_texture_pack_get_info(session->beetle, &beetle_info);
            replacements_found += beetle_info.unique_key_count;
            ambiguous += beetle_info.ambiguous_key_count;
        }
        std::fprintf(stdout, "psxrecomp: texture pack '%s': %zu replacements, %zu ambiguous, %zu ignored\n",
                     session->root.c_str(), replacements_found, ambiguous, info.ignored_count);
        if (session->replacements && !replacements_found)
            std::fprintf(stderr, "psxrecomp: texture pack '%s' has no usable picture: the original textures stay. "
                         "Check that this is the folder that holds Hashes.ini or replacements.\n",
                         session->root.c_str());
        if (info.diagnostic && info.diagnostic[0])
            std::fprintf(stderr, "psxrecomp: texture pack: %s\n", info.diagnostic);
        return 1;
    } catch (const std::exception& exception) {
        fail(error, capacity, exception.what()); return 0;
    }
}

extern "C" int gpu_hd_textures_configure(const char* root, int replacements,
                                          int dump, char* error, size_t capacity) {
    char problem[512]{};
    if (configure_pack(root, replacements, dump, problem, sizeof(problem))) {
        if (error && capacity) error[0] = 0;
        return 1;
    }
    /* A configured pack that is refused must not take the fallback down with
     * it. Not with dumping on, which needs the configured folder, and not over
     * a running session, which stays as it was. */
    if (!session && replacements && !dump && root && root[0] && !fallback_root.empty() && fallback_root != root) {
        std::fprintf(stderr, "psxrecomp: texture pack '%s' left out: %s\n", root, problem);
        const std::string spare = fallback_root;
        return configure_pack(spare.c_str(), replacements, dump, error, capacity);
    }
    fail(error, capacity, problem);
    return 0;
}
extern "C" void gpu_hd_textures_set_fallback(const char* root) {
    fallback_root = root ? root : "";
}
extern "C" void gpu_hd_textures_shutdown(void) {
    fallback_root.clear();
    gl_renderer_set_hd_texture_mode(0);
    gl_renderer_clear_hd_texture_cache();
    session.reset(); ++generation;
}
extern "C" int gpu_hd_textures_reload(char* error, size_t capacity) {
    if (!session) { fail(error, capacity, "No texture-pack session is active."); return 0; }
    const std::string root = session->root;
    return gpu_hd_textures_configure(root.c_str(), session->replacements, session->dump, error, capacity);
}
extern "C" void gpu_hd_textures_set_dump_enabled(int enabled) {
    if (!session || session->dump == (enabled != 0)) return;
    /* The render thread may be dumping (dump_draw) or tracking residency. */
    gl_renderer_render_thread_sync("hd_set_dump");
    if (enabled && !session->replacements) gpu_hd_textures_reset_tracking();
    if (!enabled) {
        char error[256]{};
        if (hashed_texture_pack_flush_dumps(session->hashed, error, sizeof(error)) < 0) {
            session->dump_error = error; session->dump_failed = true; return;
        }
    }
    gl_renderer_set_hd_texture_mode(session->replacements || enabled);
    session->dump = enabled != 0;
    session->dump_failed = false;
}
extern "C" void gpu_hd_textures_toggle_preview(void) {
    if (!session || !session->replacements) return;
    /* Drain queued GL draws and discard held presents. Keep VRAM authority,
     * upload identities and both decoded and GPU-resident images intact. */
    gl_renderer_invalidate_present();
    session->native_preview = !session->native_preview;
}
extern "C" int gpu_hd_textures_native_preview(void) { return session && session->native_preview; }
extern "C" int gpu_hd_textures_replacements_enabled(void) { return session && session->replacements; }
extern "C" int gpu_hd_textures_dump_enabled(void) { return session && session->dump; }
extern "C" int gpu_hd_textures_active(void) { return session && (session->replacements || session->dump); }
extern "C" void gpu_hd_textures_get_diag(GpuHdTextureDiag* out) {
    if (!out) return;
    *out = {};
    if (!session) { out->root = ""; out->diagnostic = ""; return; }
    /* Counters and dump queues are written by the GL render thread. */
    gl_renderer_render_thread_sync("hd_diag");
    *out = session->diag;
    out->root = session->root.c_str(); out->active = gpu_hd_textures_active();
    out->replacements = session->replacements; out->dump = session->dump && !session->dump_failed;
    out->format = session->beetle ? 1 : 2;
    size_t used = 0, used_bytes = 0;
    session->compositions.used_since_last(&used, &used_bytes);
    out->composition_kept = session->compositions.size();
    out->composition_bytes = session->compositions.bytes();
    out->composition_dropped = session->compositions.dropped();
    out->composition_used = used;
    out->composition_used_bytes = used_bytes;
    HashedTexturePackInfo info{}; hashed_texture_pack_get_info(session->hashed, &info);
    out->decoded_images = info.decoded_images;
    out->decode_evictions = info.decode_evictions;
    out->decoded_bytes = info.decoded_bytes;
    out->dumped_textures = info.queued_dump_count; out->pending_dump_sources = info.pending_dump_sources;
    if (session->beetle) { HdTexturePackInfo beetle_info{}; hd_texture_pack_get_info(session->beetle, &beetle_info); out->replacement_count = beetle_info.unique_key_count; }
    HdTextureReferenceStats references{};
    hd_texture_pack_reference_stats(session->beetle, &references);
    out->reference_pictures = references.pictures; out->reference_searched = references.searched;
    out->reference_found = references.found; out->reference_flat = references.flat;
    out->reference_twice = references.twice; out->reference_index_ms = references.index_ms;
    out->reference_worst_ms = references.worst_ms; out->reference_total_ms = references.total_ms;
    out->replacement_count += info.replacement_count;
    std::string diagnostic = info.diagnostic ? info.diagnostic : "";
    if (!session->dump_error.empty()) {
        if (!diagnostic.empty()) diagnostic += "; ";
        diagnostic += session->dump_error;
    }
    if (session->diagnostics.empty() || session->diagnostics.back() != diagnostic)
        session->diagnostics.push_back(std::move(diagnostic));
    out->diagnostic = session->diagnostics.back().c_str();
}
extern "C" int gpu_hd_textures_debug_uploads_at(int x, int y, char* out, size_t cap) {
    if (out && cap) out[0] = '\0';
    return session ? hd_texture_pack_debug_uploads_at(session->beetle, (unsigned)x, (unsigned)y, out, cap) : 0;
}
extern "C" void gpu_hd_textures_note_applied(void) { if (session) ++session->diag.applied_draws; }
extern "C" void gpu_hd_textures_preload_gl(size_t budget, unsigned limit,
                                            int (*upload)(const GpuHdTextureImage*)) {
    if (!session || !session->replacements || !upload) return;
    size_t cursor = 0;
    auto* pack = session->hashed;
    // Only expand already resident images, one at a time. A skipped image
    // remains eligible for ordinary first-draw acquisition.
    while (limit && budget) {
        const uint64_t id = psx_texpreload::next_startup(pack, cursor);
        if (!id) break;
        std::shared_ptr<const psx_texpreload::Image> source;
        if (psx_texpreload::acquire_source(pack, id, source) != HD_TEXTURE_LOOKUP_FOUND) continue;
        const size_t bytes = source->rgba_bytes();
        if (!bytes || bytes > budget) continue;
        // Expand the very source we sized. The lease also covers a rejected upload.
        Lease part;
        auto& pixels = part.hashed;
        if (!psx_texpreload::Lease::acquire(std::move(source), pixels)) continue;
        GpuHdTextureImage image{};
        image.rgba = pixels.rgba;
        image.stride = pixels.stride;
        image.width = image.source_width = pixels.width;
        image.height = image.source_height = pixels.height;
        image.cache_key = id;
        image.generation = generation;
        if (!upload(&image)) continue;
        --limit;
        budget -= bytes;
    }
}
extern "C" void gpu_hd_textures_note_gl_cache(int eviction) {
    if (session) {
        if (eviction) ++session->diag.gl_evictions;
        else ++session->diag.gl_uploads;
    }
}
extern "C" void gpu_hd_textures_bind_vram(const uint16_t* vram) { native_vram = vram; }
extern "C" void gpu_hd_textures_suppress_dumps(int on) { dumps_suppressed = on != 0; }
/* The renderer comes through here at power-on and again at every GPU reset (GP1 00h). A reset leaves video memory as it was, so what was
 * uploaded to it keeps its identity: games call it after loading (Re-Volt, before each menu and race) and lost every replacement. Only
 * cleared video memory holds nothing to keep. */
extern "C" void gpu_hd_textures_set_vram(const uint16_t* vram) {
    native_vram = vram;
    if (!vram || std::all_of(vram, vram + kVramWords, [](uint16_t w) { return w == 0; })) gpu_hd_textures_reset_tracking();
}
extern "C" void gpu_hd_textures_reset_tracking(void) {
    if (session) session->upload_rows.clear();
    if (!session) return;
    gl_renderer_reset_hd_tracking();
    session->compositions.clear();
    session->copy_pending = false;
    hd_texture_pack_reset_tracking(session->beetle);
    hashed_texture_pack_reset_tracking(session->hashed);
}
extern "C" void gpu_hd_textures_begin_upload(int x, int y, int width, int height) {
    /* The GP0 header arrives before native payload writes. Complete uploads
     * establish their fresh provenance only in track_upload(), after writing. */
    gpu_hd_textures_invalidate(x, y, width, height);
}
extern "C" void gpu_hd_textures_begin_copy(int sx, int sy, int dx, int dy, int width, int height) {
    if (!session || !native_vram) return;
    session->copy_pending = false;
    if (width < 1 || width > 1024 || height < 1 || height > 512) { gpu_hd_textures_reset_tracking(); return; }
    const bool carried = hd_texture_pack_begin_copy(session->beetle, sx & 1023, sy & 511,
        dx & 1023, dy & 511, width, height) > 0;
    session->copy_pending = hashed_texture_pack_begin_copy(session->hashed, sx & 1023, sy & 511,
        dx & 1023, dy & 511, width, height, native_vram, kVramWords) > 0;
    if (!session->copy_pending)
        hashed_texture_pack_invalidate(session->hashed, dx & 1023, dy & 511, width, height);
    session->copy_pending |= carried;
}
extern "C" void gpu_hd_textures_end_copy(void) {
    if (!session || !session->copy_pending) return;
    session->copy_pending = false;
    hd_texture_pack_end_copy(session->beetle, native_vram, kVramWords);
    LearnedRects::Rect copied{};
    for (size_t i = 0; i < hd_texture_pack_copied_whole(session->beetle, i, copied.data()); ++i)
        session->learned_copies.learn(copied);
    if (hashed_texture_pack_end_copy(session->hashed, native_vram, kVramWords) < 0)
        gpu_hd_textures_reset_tracking();
}
namespace {
constexpr uint32_t kResidencyMagic = 0x52444850u; /* "PHDR" */
constexpr uint32_t kResidencyVersion = 2u;   /* 2: + the pack's identity */
/* A pack with the hashed names: same header, the identity unused (the uploads
 * it names are the game's, whatever replaces them). */
constexpr uint32_t kHashedResidencyMagic = 0x48444850u; /* "PHDH" */
constexpr uint32_t kHashedResidencyVersion = 1u;
constexpr size_t kResidencyHeader = 16u;
void put32(uint8_t* at, uint32_t v) { for (int i = 0; i < 4; ++i) at[i] = uint8_t(v >> (8 * i)); }
uint32_t get32(const uint8_t* at) { uint32_t v = 0; for (int i = 0; i < 4; ++i) v |= uint32_t(at[i]) << (8 * i); return v; }
}
extern "C" int gpu_hd_textures_residency_save(uint8_t** data, size_t* size) {
    if (data) *data = nullptr;
    if (size) *size = 0;
    if (!data || !size || !session || !native_vram) return 0;
    gl_renderer_render_thread_sync("hd_residency");   /* it tracks the uploads */
    uint8_t* tracking = nullptr; size_t tracking_size = 0;
    if (!(session->beetle
            ? hd_texture_pack_tracking_state_save(session->beetle, &tracking, &tracking_size)
            : hashed_texture_pack_tracking_save(session->hashed, &tracking, &tracking_size))) return 0;
    uint8_t* out = static_cast<uint8_t*>(std::malloc(kResidencyHeader + tracking_size));
    if (!out) { std::free(tracking); return 0; }
    put32(out, session->beetle ? kResidencyMagic : kHashedResidencyMagic);
    put32(out + 4, session->beetle ? kResidencyVersion : kHashedResidencyVersion);
    put32(out + 8, hd_texture_crc32_words_le(native_vram, kVramWords));
    put32(out + 12, session->beetle ? hd_texture_pack_identity(session->beetle) : 0u);
    if (tracking_size) std::memcpy(out + kResidencyHeader, tracking, tracking_size);
    std::free(tracking);
    *data = out; *size = kResidencyHeader + tracking_size;
    return 1;
}
extern "C" int gpu_hd_textures_residency_load(const uint8_t* data, size_t size) {
    if (!data || size < kResidencyHeader || !session || !native_vram) return 0;
    gl_renderer_render_thread_sync("hd_residency");
    if (!session->beetle) {
        if (get32(data) != kHashedResidencyMagic || get32(data + 4) != kHashedResidencyVersion) return 0;
        if (get32(data + 8) != hd_texture_crc32_words_le(native_vram, kVramWords)) return 0;
        return hashed_texture_pack_tracking_load(session->hashed, data + kResidencyHeader,
                                                 size - kResidencyHeader);
    }
    if (get32(data) != kResidencyMagic || get32(data + 4) != kResidencyVersion) return 0;
    /* Saved with another pack: its residency names other uploads. */
    if (get32(data + 12) != hd_texture_pack_identity(session->beetle)) return 0;
    if (get32(data + 8) != hd_texture_crc32_words_le(native_vram, kVramWords)) return 0;
    if (!hd_texture_pack_tracking_state_check(data + kResidencyHeader, size - kResidencyHeader)) return 0;
    return hd_texture_pack_tracking_state_load(session->beetle, data + kResidencyHeader,
                                               size - kResidencyHeader);
}
extern "C" void gpu_hd_textures_invalidate(int x, int y, int width, int height) {
    if (!session || width < 1 || height < 1) return;
    if (width > 1024 || height > 512) { gpu_hd_textures_reset_tracking(); return; }
    hd_texture_pack_invalidate(session->beetle, x & 1023, y & 511, width, height);
    hashed_texture_pack_invalidate(session->hashed, x & 1023, y & 511, width, height);
}
/* Only a rectangle whose present words still hash to a replacement key
 * becomes resident again: the same words at the same place as an upload this
 * session saw, so no identity is invented. */
static void readmit(const LearnedRects::Rect& r) {
    static std::vector<uint16_t> words;
    const size_t count = size_t(r[2]) * r[3];
    words.resize(count);
    for (unsigned row = 0; row < r[3]; ++row)
        for (unsigned col = 0; col < r[2]; ++col)
            words[size_t(row) * r[2] + col] = native_vram[((r[1] + row) & 511) * 1024 + ((r[0] + col) & 1023)];
    if (hd_texture_pack_has_texture(session->beetle, hd_texture_crc32_words_le(words.data(), count)))
        hd_texture_pack_track_upload(session->beetle, r[0], r[1], r[2], r[3], words.data(), count, nullptr);
}
extern "C" void gpu_hd_textures_track_upload(int x, int y, int width, int height,
                                             const uint16_t* words) {
    (void)words;
    if (!session || !native_vram || width < 1 || width > 1024 || height < 1 || height > 512) return;
    if (width == 1024 && height == 512) { gpu_hd_textures_reset_tracking(); return; }
    /* gpu.c's A0 staging already contains post-mask words. Read the canonical
     * mirror here also for host-initiated transfers which use raw input. */
    const size_t count = static_cast<size_t>(width) * height;
    std::unique_ptr<uint16_t[]> applied(new (std::nothrow) uint16_t[count]);
    if (!applied) { gpu_hd_textures_reset_tracking(); return; }
    for (int row = 0; row < height; ++row)
        for (int col = 0; col < width; ++col)
            applied[static_cast<size_t>(row) * width + col] =
                native_vram[((y + row) & 511) * 1024 + ((x + col) & 1023)];
    uint32_t hash = 0;
    hd_texture_pack_track_upload(session->beetle, x & 1023, y & 511, width, height,
                                 applied.get(), count, &hash);
    hashed_texture_pack_track_upload(session->hashed, x & 1023, y & 511, width, height,
                                   native_vram, kVramWords);
    if (!session->beetle) return;
    const LearnedRects::Rect rect{uint16_t(x & 1023), uint16_t(y & 511),
                                  uint16_t(width), uint16_t(height)};
    if (hd_texture_pack_has_texture(session->beetle, hash)) {
        session->upload_rows.clear();
        session->learned.learn(rect);
        return;
    }
    /* Some libraries transfer one image as consecutive single-row uploads.
     * Their row hashes cannot name the complete replacement. Only readmit a
     * bounded run after its full key and every current VRAM word agree. */
    auto& rows = session->upload_rows;
    if (rows.push(x & 1023, y & 511, width, height, applied.get())) {
        const uint32_t whole_hash = rows.hash();
        if (hd_texture_pack_has_texture(session->beetle, whole_hash)) {
            if (rows.unchanged(native_vram, kVramWords)) {
                hd_texture_pack_track_upload(session->beetle, rows.x, rows.y,
                    rows.width, rows.height, rows.words.data(), rows.words.size(), nullptr);
                session->learned.learn({uint16_t(rows.x), uint16_t(rows.y),
                                       uint16_t(rows.width), uint16_t(rows.height)});
            }
            rows.clear();
        }
    }
    /* The game may have saved an area of VRAM and be putting it back in other
     * blocks than the original uploads: look for those again. */
    for (const auto* list : {&session->learned, &session->learned_copies})
        for (const auto& r : list->back_in(rect)) readmit(r);
}
extern "C" void gpu_hd_textures_restage(void) {
    gpu_hd_textures_reset_tracking();
    if (!session || !session->beetle || !native_vram) return;
    for (const auto* list : {&session->learned, &session->learned_copies})
        for (const auto& r : list->all()) readmit(r);
}
extern "C" int gpu_hd_textures_add_picture(const uint16_t* words, int width_words, int height,
                                          uint32_t palette_hash, const uint8_t* rgba,
                                          uint32_t width, uint32_t picture_height) {
    if (!session || !session->beetle || !session->replacements || !words ||
        width_words < 1 || width_words > 1024 || height < 1 || height > 512) return 0;
    /* The render thread looks textures up in the same pack. */
    gl_renderer_render_thread_sync("add_hd_picture");
    return hd_texture_pack_add_picture(session->beetle,
        hd_texture_crc32_words_le(words, size_t(width_words) * size_t(height)),
        palette_hash, rgba, width, picture_height) == 1 ? 1 : 0;
}
/* The selected pack in the shared hashed-name format. */
static int acquire_hashed(const HdTextureDrawQuery& query, int semi, GpuHdTextureImage* image,
                          bool allow_gl_cache, std::unique_ptr<Lease>& lease) {
    try {
        std::array<HashedTextureMatch,kMaxParts> matches{}; size_t count = 0;
        if (hashed_texture_pack_match_parts(session->hashed, &query, semi, matches.data(), matches.size(), &count) != HD_TEXTURE_LOOKUP_FOUND || !count) return 0;
        lease.reset(new (std::nothrow) Lease);
        if (!lease) return 0;
        ++session->diag.matched_draws;
        const auto& match = matches[0];
        if (count == 1 && match.clip_u <= query.u_first && match.clip_v <= query.v_first &&
            match.clip_u + match.clip_width > query.u_last && match.clip_v + match.clip_height > query.v_last) {
            /* The GPU copy outlives the decoder's smaller CPU LRU. A draw
             * using that copy must not queue another PNG decode. */
            if (allow_gl_cache && gl_renderer_hd_texture_cached(match.entry_id, generation,
                    &image->width, &image->height)) {
                image->stride = image->width * 4u;
            } else {
                hashed_texture_pack_request_decode(session->hashed, match.entry_id);
                if (hashed_texture_pack_acquire_decoded(session->hashed, match.entry_id, &lease->hashed) != HD_TEXTURE_LOOKUP_FOUND) return 0;
                image->rgba = lease->hashed.rgba; image->width = lease->hashed.width;
                image->height = lease->hashed.height; image->stride = lease->hashed.stride;
            }
            image->source_width = match.source_width; image->source_height = match.source_height;
            image->origin_u = match.origin_u; image->origin_v = match.origin_v;
            image->cache_key = match.entry_id;
            image->alpha_mode = match.key.semitransparent ? 3 : 2;
        } else {
            std::array<uint16_t,256> palette{};
            auto signature = composition_signature(query, matches, count, palette);
            const uint64_t full_mask = count == 64 ? UINT64_MAX : (UINT64_C(1) << count) - 1;
            /* An immutable, complete composition already owns all source
             * pixels. Reuse it even after those decoded PNGs are evicted.
             * Partial compositions still check for newly ready parts. */
            lease->composition = find_composition(signature, full_mask);
            if (!lease->composition) {
                DecodedParts decoded; size_t ready = 0;
                for (size_t i = 0; i < count; ++i) {
                    hashed_texture_pack_request_decode(session->hashed, matches[i].entry_id);
                    if (psx_texpreload::acquire_source(session->hashed, matches[i].entry_id,
                                                       decoded[i]) == HD_TEXTURE_LOOKUP_FOUND) ++ready;
                }
                if (!ready) return 0;
                lease->composition = compose(query, matches, decoded, count, std::move(signature), palette);
            }
            if (!lease->composition) return 0;
            const auto& composed = *lease->composition;
            image->rgba = composed.rgba.data(); image->width = composed.width;
            image->height = composed.height; image->stride = composed.width * 4u;
            image->source_width = query.u_last - query.u_first + 1;
            image->source_height = query.v_last - query.v_first + 1;
            image->origin_u = query.u_first; image->origin_v = query.v_first;
            image->cache_key = composed.cache_key; image->alpha_mode = 4;
        }
    } catch (const std::exception&) { return 0; }
    return 1;
}
/* The pixels of a matched Beetle replacement, or its GL copy. 0: not decoded yet. */
static int lease_beetle(const HdTextureMatch& match, GpuHdTextureImage* image,
                        bool allow_gl_cache, std::unique_ptr<Lease>& lease) {
    image->cache_key = (static_cast<uint64_t>(match.entry.texture_hash) << 32) | match.entry.palette_hash;
    if (allow_gl_cache && gl_renderer_hd_texture_cached(image->cache_key, generation,
            &image->width, &image->height)) {
        image->stride = image->width * 4u;
        return 1;
    }
    hd_texture_pack_request_decode(session->beetle, match.entry.texture_hash, match.entry.palette_hash);
    if (hd_texture_pack_acquire_decoded(session->beetle, match.entry.texture_hash,
            match.entry.palette_hash, &lease->beetle) != HD_TEXTURE_LOOKUP_FOUND) return 0;
    image->rgba = lease->beetle.rgba; image->width = lease->beetle.width;
    image->height = lease->beetle.height; image->stride = lease->beetle.stride;
    return 1;
}
/* A draw over several uploads of a CRC-32 pack: their pictures put together
 * once, whole, so that every draw over the same uploads uses the same result.
 * All of them have the same whole scale, or the draw stays native. */
static int acquire_several(const HdTextureDrawQuery& query, const HdTexturePart* parts, size_t count,
                           int rest, GpuHdTextureImage* image, Lease& lease) {
    const unsigned per_word = 4u >> query.depth;
    const bool indexed = parts[0].entry.palette_hash >= HD_TEXTURE_PALETTE_INDEXED8;
    unsigned x0 = 1024, y0 = 512, x1 = 0, y1 = 0;
    for (size_t i = 0; i < count; ++i) {
        x0 = std::min<unsigned>(x0, parts[i].x); x1 = std::max<unsigned>(x1, parts[i].x + parts[i].width_words);
        y0 = std::min<unsigned>(y0, parts[i].y); y1 = std::max<unsigned>(y1, parts[i].y + parts[i].height);
    }
    const bool bare_last_line = rest == HD_TEXTURE_REST_LINE, blank = rest == HD_TEXTURE_REST_BLANK;
    const unsigned bare = unsigned{query.page_y} + query.v_last;
    if (bare_last_line) y1 = std::max(y1, bare + 1);
    if (blank) {      /* transparent wherever the draw reads past the parts */
        x0 = std::min<unsigned>(x0, query.page_x + query.u_first);
        x1 = std::max<unsigned>(x1, query.page_x + query.u_last + 1);
        y0 = std::min<unsigned>(y0, query.page_y + query.v_first);
        y1 = std::max<unsigned>(y1, bare + 1);
    }
    const unsigned source_width = (x1 - x0) * per_word, source_height = y1 - y0;
    image->source_width = source_width; image->source_height = source_height;
    image->origin_u = (static_cast<int>(x0) - query.page_x) * static_cast<int>(per_word);
    image->origin_v = static_cast<int>(y0) - query.page_y;
    /* The artwork's own alpha only when the packs of all the parts say so. */
    const bool own_blend = std::all_of(parts, parts + count,
        [](const HdTexturePart& part) { return part.entry.own_blend != 0; });
    image->alpha_mode = indexed ? 5 : own_blend ? 6 : 1;

    /* No hashed composition starts with this value: theirs is a page. */
    std::vector<uint64_t> signature{UINT64_MAX, query.depth, static_cast<uint64_t>(rest),
                                    (static_cast<uint64_t>(x1 - x0) << 32) | (y1 - y0)};
    for (size_t i = 0; i < count; ++i)
        signature.insert(signature.end(), {
            (static_cast<uint64_t>(parts[i].entry.texture_hash) << 32) | parts[i].entry.palette_hash,
            (static_cast<uint64_t>(parts[i].x - x0) << 32) | (parts[i].y - y0)});
    const size_t same_parts = signature.size();
    if (bare_last_line) {
        signature.push_back(bare - y0);
        signature.push_back(hashed_texture_hash_rect(query.vram, query.vram_word_count, x0, bare, x1 - x0, 1));
    }
    lease.composition = find_composition(signature, UINT64_MAX);
    if (!lease.composition) {
        /* A bare line the game keeps rewriting must not cost a picture a frame. */
        if (bare_last_line && session->compositions.versions(signature, same_parts) >= 4) return 0;
        bool ready = true;
        for (size_t i = 0; i < count; ++i)
            ready = hd_texture_pack_request_decode(session->beetle, parts[i].entry.texture_hash,
                        parts[i].entry.palette_hash) == HD_TEXTURE_LOOKUP_FOUND && ready;
        if (!ready) return 0;
        std::shared_ptr<Composition> result;
        unsigned scale_x = 0, scale_y = 0;
        for (size_t i = 0; i < count; ++i) {
            const auto& part = parts[i];
            Lease one;
            if (hd_texture_pack_acquire_decoded(session->beetle, part.entry.texture_hash,
                    part.entry.palette_hash, &one.beetle) != HD_TEXTURE_LOOKUP_FOUND) return 0;
            const unsigned w = part.width_words * per_word, h = part.height;
            if (!result) {
                scale_x = one.beetle.width / w; scale_y = one.beetle.height / h;
                const uint64_t width = uint64_t{source_width} * scale_x, height = uint64_t{source_height} * scale_y;
                if (!scale_x || !scale_y || width > kCompositionDimension || height > kCompositionDimension ||
                    width * height * 4 > kCompositionBudget) return 0;
                result = std::make_shared<Composition>();
                result->width = static_cast<uint32_t>(width); result->height = static_cast<uint32_t>(height);
                result->rgba.resize(static_cast<size_t>(width * height * 4));
            }
            if (one.beetle.width != w * scale_x || one.beetle.height != h * scale_y) return 0;
            const size_t left = size_t{part.x - x0} * per_word * scale_x, top = size_t{part.y - y0} * scale_y;
            for (size_t row = 0; row < one.beetle.height; ++row)
                std::memcpy(result->rgba.data() + ((top + row) * result->width + left) * 4,
                            one.beetle.rgba + row * one.beetle.stride, size_t{one.beetle.width} * 4);
        }
        if (bare_last_line) {
            std::array<uint16_t,256> palette{};
            for (size_t i = 0; query.depth != HD_TEXTURE_DEPTH_16BPP && i < (query.depth ? 256u : 16u); ++i)
                palette[i] = query.vram[(query.clut_y & 511u) * 1024u + ((query.clut_x + i) & 1023u)];
            for (size_t u = 0; u < source_width; ++u) {
                /* The parts may reach over this line where the draw does not read it. */
                const unsigned word_x = x0 + static_cast<unsigned>(u / per_word);
                bool held = false;
                for (size_t i = 0; i < count; ++i)
                    held = held || (word_x >= parts[i].x && word_x < unsigned{parts[i].x} + parts[i].width_words &&
                                    bare >= parts[i].y && bare < unsigned{parts[i].y} + parts[i].height);
                if (held) continue;
                uint8_t pixel[4];
                if (indexed) {
                    const unsigned word = query.vram[size_t{bare} * 1024u + word_x];
                    const unsigned bits = 16u / per_word;
                    pixel[0] = static_cast<uint8_t>((word >> (u % per_word * bits)) & ((1u << bits) - 1));
                    pixel[1] = pixel[2] = 0; pixel[3] = 255;
                } else {
                    HdTextureDrawQuery line = query;
                    line.page_x = static_cast<uint16_t>(x0); line.page_y = static_cast<uint16_t>(bare);
                    native_pixel(line, palette, static_cast<int>(u), 0, pixel);
                }
                for (size_t y = 0; y < scale_y; ++y) for (size_t x = 0; x < scale_x; ++x)
                    std::memcpy(result->rgba.data() + ((size_t{bare - y0} * scale_y + y) * result->width +
                                                       u * scale_x + x) * 4, pixel, 4);
            }
        }
        result->signature = std::move(signature);
        result->ready_mask = UINT64_MAX;
        result->version_words = bare_last_line ? same_parts : 0;
        session->compositions.make_room(result->rgba.size());
        ++session->diag.composition_builds;
        session->diag.composition_pixels += static_cast<uint64_t>(result->width) * result->height;
        result->cache_key = (UINT64_C(1) << 63) | ++composition_serial;
        session->compositions.insert(result);
        lease.composition = std::move(result);
    }
    const auto& composed = *lease.composition;
    image->rgba = composed.rgba.data(); image->width = composed.width;
    image->height = composed.height; image->stride = composed.width * 4u;
    image->cache_key = composed.cache_key;
    return 1;
}
/* The Beetle format: the selected pack, the fallback pack, or both merged. */
static int acquire_beetle(const HdTextureDrawQuery& query, GpuHdTextureImage* image,
                          bool allow_gl_cache, std::unique_ptr<Lease>& lease) {
    HdTextureMatch match{};
    std::array<HdTexturePart, kMaxParts> parts; size_t part_count = 0; int rest = 0;
    if (hd_texture_pack_match_parts(session->beetle, &query, &match, parts.data(), parts.size(),
                                    &part_count, &rest) != HD_TEXTURE_LOOKUP_FOUND) return 0;
    lease.reset(new (std::nothrow) Lease);
    if (!lease) return 0;
    ++session->diag.matched_draws;
    if (part_count) {
        try {
            return acquire_several(query, parts.data(), part_count, rest, image, *lease);
        } catch (const std::exception&) { return 0; }
    }
    if (!lease_beetle(match, image, allow_gl_cache, lease)) return 0;
    const unsigned pixels_per_word = 4u >> query.depth;
    image->source_width = match.upload_width_words * pixels_per_word;
    image->source_height = match.upload_height;
    image->origin_u = query.u_first - (match.source_word_x * pixels_per_word + (query.u_first % pixels_per_word));
    image->origin_v = query.v_first - match.source_y;
    image->alpha_mode = match.entry.palette_hash >= HD_TEXTURE_PALETTE_INDEXED8 ? 5 :
                        match.entry.own_blend ? 6 : 1;
    return 1;
}
static int acquire_draw(uint16_t tp, uint16_t cx, uint16_t cy,
                                            const int limits[4], uint32_t window,
                                            int semi, GpuHdTextureImage* image, bool allow_gl_cache) {
    if (!image) return 0;
    *image = {};
    if (!session) return 0;
    ++session->diag.draw_queries;
    HdTextureDrawQuery query{};
    if (!make_query(tp, cx, cy, limits, window, query)) return 0;
    dump_query(query, semi);
    if (!session->replacements || session->native_preview) return 0;
    /* The lease is made only for a draw that matched: most textured draws
     * (world geometry) miss, thousands per frame on the render thread. */
    std::unique_ptr<Lease> lease;
    const bool found = (session->hashed_count &&
                        acquire_hashed(query, semi, image, allow_gl_cache, lease)) ||
                       (session->beetle && acquire_beetle(query, image, allow_gl_cache, lease));
    if (!found) { *image = {}; return 0; }
    image->generation = generation; image->lease = lease.release();
    ++session->diag.ready_draws;
    return 1;
}
extern "C" int gpu_hd_textures_acquire_draw(uint16_t tp, uint16_t cx, uint16_t cy,
    const int limits[4], uint32_t window, int semi, GpuHdTextureImage* image) {
    return acquire_draw(tp, cx, cy, limits, window, semi, image, false);
}
extern "C" int gpu_hd_textures_acquire_gl_draw(uint16_t tp, uint16_t cx, uint16_t cy,
    const int limits[4], uint32_t window, int semi, GpuHdTextureImage* image) {
    return acquire_draw(tp, cx, cy, limits, window, semi, image, true);
}
extern "C" int gpu_hd_textures_acquire_display(int x, int y, int width, int height,
                                               GpuHdTextureImage* image, uint64_t* serial) {
    if (!image) return 0;
    *image = {};
    if (!session || !session->beetle || !session->replacements || session->native_preview ||
        x < 0 || y < 0 || width < 1 || height < 1 || x + width > 1024 || y + height > 512) return 0;
    HdTextureMatch match{};
    if (hd_texture_pack_match_area(session->beetle, uint16_t(x), uint16_t(y), uint16_t(width),
                                   uint16_t(height), &match) != HD_TEXTURE_LOOKUP_FOUND) return 0;
    std::unique_ptr<Lease> lease(new (std::nothrow) Lease);
    if (!lease || !lease_beetle(match, image, true, lease)) { *image = {}; return 0; }
    image->source_width = match.upload_width_words; image->source_height = match.upload_height;
    image->origin_u = match.source_word_x; image->origin_v = match.source_y;
    image->alpha_mode = 1;
    image->generation = generation; image->lease = lease.release();
    if (serial) *serial = match.upload_serial;
    return 1;
}
extern "C" int gpu_hd_textures_acquire_pieces(int x, int y, int width, int height,
                                              GpuHdPiece* pieces, int capacity) {
    if (!pieces || !session || !session->beetle || !session->replacements || session->native_preview ||
        x < 0 || y < 0 || width < 1 || height < 1 || x + width > 1024 || y + height > 512) return 0;
    HdTexturePiece found[kMaxPieces];
    const int n = hd_texture_pack_match_pieces(session->beetle, uint16_t(x), uint16_t(y), uint16_t(width),
                                               uint16_t(height), found, std::min<int>(capacity, kMaxPieces));
    int count = 0;
    for (int i = 0; i < n; ++i) {
        std::unique_ptr<Lease> lease(new (std::nothrow) Lease);
        GpuHdPiece& piece = pieces[count];
        piece.image = {};
        if (!lease || !lease_beetle(found[i].match, &piece.image, true, lease)) { piece.image = {}; continue; }
        piece.image.source_width = found[i].match.upload_width_words;
        piece.image.source_height = found[i].match.upload_height;
        piece.image.origin_u = found[i].match.source_word_x;
        piece.image.origin_v = found[i].match.source_y;
        piece.image.alpha_mode = 1;
        piece.image.generation = generation; piece.image.lease = lease.release();
        piece.area[0] = found[i].x; piece.area[1] = found[i].y;
        piece.area[2] = found[i].width; piece.area[3] = found[i].height;
        ++count;
    }
    return count;
}
extern "C" int gpu_hd_textures_display_copies(uint64_t serial, int rects[][4], int capacity) {
    return session && session->beetle ? hd_texture_pack_copies(session->beetle, serial, rects, capacity) : 0;
}
extern "C" void gpu_hd_textures_note_displayed(void) { if (session) ++session->diag.displayed_pictures; }
extern "C" void gpu_hd_textures_release_image(GpuHdTextureImage* image) {
    if (!image) return;
    delete static_cast<Lease*>(image->lease); *image = {};
}
extern "C" void gpu_hd_textures_observe_draw(uint16_t tp, uint16_t cx, uint16_t cy,
    const int limits[4], uint32_t window, int semi) {
    if (!session || !session->dump || session->dump_failed) return;
    HdTextureDrawQuery query{};
    if (make_query(tp, cx, cy, limits, window, query)) {
        ++session->diag.draw_queries; dump_query(query, semi);
    }
}
