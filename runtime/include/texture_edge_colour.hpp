#ifndef PSX_TEXTURE_EDGE_COLOUR_HPP
#define PSX_TEXTURE_EDGE_COLOUR_HPP

/* A texture filter and the mip chain mix neighbouring pixels, colour and
 * alpha apart. An empty pixel (alpha 0) is usually stored as 0,0,0,0, so its
 * black came into the edge of the drawing beside it: a dark line. This gives
 * those pixels the colour of the nearest drawn ones, up to `reach` pixels
 * away. Alpha never changes, and a pixel that already hides a colour keeps
 * it: unfiltered sampling drops alpha 0, so its result is the same.
 * Only for artwork in colours: an index is not a colour, and the hashed
 * semi-transparent format reads 0,0,0,0 itself.
 * Coloured empty pixels compress less well, so fewer pictures fit in the
 * preload. Without a filter nobody sees them: they are left as they are. */

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

namespace psx_texedge {

constexpr int kReach = 16;

/* A texture filter is on: gpu_hd_textures_set_filtered(). */
inline std::atomic<bool>& wanted() {
    static std::atomic<bool> on{false};
    return on;
}

inline void fill(uint8_t* rgba, uint32_t width, uint32_t height, int reach = kReach) {
    /* For each pixel, with a border of zeros round the picture that saves the
     * edge tests: may it be filled, and is it drawn? Plain loops over whole
     * rows, which the compiler can do many pixels at a time. */
    const size_t w = width, s = w + 2;
    std::vector<uint8_t> open(s * (size_t{height} + 2), 0), drawn(open.size(), 0);
    std::vector<uint32_t> line(w);
    uint8_t any_open = 0, any_drawn = 0;
    for (size_t y = 0; y < height; ++y) {
        std::memcpy(line.data(), rgba + y * w * 4, w * 4);
        uint8_t* o = open.data() + (y + 1) * s + 1;
        for (size_t x = 0; x < w; ++x) { o[x] = line[x] == 0; any_open |= o[x]; }
        uint8_t* d = drawn.data() + (y + 1) * s + 1;
        for (size_t x = 0; x < w; ++x) { d[x] = rgba[(y * w + x) * 4 + 3] != 0; any_drawn |= d[x]; }
    }
    if (!any_open || !any_drawn) return;

    struct Dot { uint32_t x, y; };
    std::vector<Dot> ring, next;
    /* Sides first: they are nearer than the corners. */
    static constexpr int kSide[8][2] = {{-1, 0}, {1, 0}, {0, -1}, {0, 1}, {-1, -1}, {1, -1}, {-1, 1}, {1, 1}};
    const auto spread = [&](uint32_t x, uint32_t y) {
        const uint8_t* from = rgba + (size_t{y} * w + x) * 4;
        for (const auto& d : kSide) {
            const size_t tx = size_t{x} + 1 + d[0], ty = size_t{y} + 1 + d[1];
            uint8_t& free = open[ty * s + tx];
            if (!free) continue;
            free = 0;
            std::memcpy(rgba + ((ty - 1) * w + tx - 1) * 4, from, 3);
            next.push_back({static_cast<uint32_t>(tx - 1), static_cast<uint32_t>(ty - 1)});
        }
    };
    std::vector<uint8_t> edge(w + 8);   /* drawn, with an open pixel beside it */
    for (uint32_t y = 0; y < height; ++y) {
        const uint8_t *a = open.data() + size_t{y} * s, *b = a + s, *c = b + s;
        const uint8_t* d = drawn.data() + (size_t{y} + 1) * s + 1;
        for (size_t x = 0; x < w; ++x)
            edge[x] = d[x] & (a[x] | a[x + 1] | a[x + 2] | b[x] | b[x + 2] | c[x] | c[x + 1] | c[x + 2]);
        for (uint32_t x = 0; x < width; x += 8) {
            uint64_t eight;
            std::memcpy(&eight, edge.data() + x, 8);
            if (!eight) continue;
            for (uint32_t i = x; i < x + 8 && i < width; ++i)
                if (edge[i]) spread(i, y);
        }
    }
    for (int step = 1; step < reach && !next.empty(); ++step) {
        ring.swap(next);
        next.clear();
        for (const Dot& dot : ring) spread(dot.x, dot.y);
    }
}

} // namespace psx_texedge

#endif
