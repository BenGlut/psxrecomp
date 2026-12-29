#ifndef PSXRECOMP_HD_TEXTURE_REFERENCE_HPP
#define PSXRECOMP_HD_TEXTURE_REFERENCE_HPP

/* A game may send a picture to the screen in pieces: a backdrop that scrolls, in blocks, at places of its
 * choice. No upload is a whole picture then, and none has a replacement of its own. A pack that ships the
 * picture's own dots has each piece looked for in them: the piece's place in the picture is its place in
 * the replacement. Nothing here knows any game. The mask bit of a dot is not part of the picture. */

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

namespace psx_hdref {

constexpr unsigned kBlock = 4;          /* the index keys on blocks of 4 x 4 dots */
constexpr unsigned kMargin = 8;         /* dots around a piece that shape its enlarged picture */
constexpr unsigned kMaxSide = 1024;
constexpr size_t kMaxPictures = 4096;
constexpr size_t kMaxDots = size_t{8} * 1024 * 1024;
constexpr unsigned kBuckets = 1u << 20;

struct Picture {
    unsigned width = 0, height = 0;
    std::vector<uint16_t> dots;          /* row after row */
};

/* one: found at one place, or at places whose surroundings are the same. flat: one colour, which says
 * nothing about a place. two: found at places with different surroundings, which were enlarged differently. */
enum class Found : uint8_t { none, one, flat, two };

struct Hit {
    Found found = Found::none;
    uint32_t picture = 0;
    uint16_t x = 0, y = 0;
};

class Set {
public:
    bool add(Picture picture) {
        if (picture.width < kBlock || picture.height < kBlock || picture.width > kMaxSide ||
            picture.height > kMaxSide || pictures_.size() >= kMaxPictures ||
            picture.dots.size() != size_t{picture.width} * picture.height ||
            dots_ + picture.dots.size() > kMaxDots) return false;
        dots_ += picture.dots.size();
        pictures_.push_back(std::move(picture));
        return true;
    }

    /* Once, after the last add: the places of every block that is not of one colour. */
    void index() {
        std::vector<uint32_t> buckets;
        buckets.reserve(dots_);
        start_.assign(kBuckets + 1, 0);
        for (const Picture& p : pictures_)
            for (unsigned y = 0; y + kBlock <= p.height; ++y)
                for (unsigned x = 0; x + kBlock <= p.width; ++x) {
                    const uint32_t b = block(p.dots.data() + size_t{y} * p.width + x, p.width);
                    buckets.push_back(b);
                    if (b != kBuckets) ++start_[b + 1];
                }
        for (unsigned b = 0; b < kBuckets; ++b) start_[b + 1] += start_[b];
        places_.resize(start_[kBuckets]);
        std::vector<uint32_t> next(start_.begin(), start_.end() - 1);
        size_t n = 0;
        for (size_t i = 0; i < pictures_.size(); ++i)
            for (unsigned y = 0; y + kBlock <= pictures_[i].height; ++y)
                for (unsigned x = 0; x + kBlock <= pictures_[i].width; ++x, ++n)
                    if (buckets[n] != kBuckets)
                        places_[next[buckets[n]]++] = static_cast<uint32_t>(i << 20 | size_t{y} << 10 | x);
    }

    size_t size() const { return pictures_.size(); }
    unsigned width(size_t i) const { return pictures_[i].width; }
    unsigned height(size_t i) const { return pictures_[i].height; }

    /* words: a piece of width x height dots, row after row, as it was sent. */
    Hit find(const uint16_t* words, unsigned width, unsigned height) const {
        Hit hit;
        if (pictures_.empty() || start_.empty() || !words || width < kBlock || height < kBlock) return hit;
        const size_t count = size_t{width} * height;
        size_t other = 1;
        while (other < count && !((words[other] ^ words[0]) & 0x7FFFu)) ++other;
        if (other == count) { hit.found = Found::flat; return hit; }

        /* The rarest of sixteen blocks spread over the piece. Every block of a picture that is not of one
         * colour is in the index: one that is not there says the piece is in no picture. */
        unsigned ax = 0, ay = 0;
        uint32_t best = kBuckets, fewest = UINT32_MAX;
        const auto consider = [&](unsigned x, unsigned y) {
            const uint32_t b = block(words + size_t{y} * width + x, width);
            if (b == kBuckets) return;
            const uint32_t n = start_[b + 1] - start_[b];
            if (n < fewest) { fewest = n; best = b; ax = x; ay = y; }
        };
        for (unsigned j = 0; j < 4; ++j)
            for (unsigned i = 0; i < 4; ++i) consider(i * (width - kBlock) / 3, j * (height - kBlock) / 3);
        for (unsigned y = 0; best == kBuckets && y + kBlock <= height; ++y)
            for (unsigned x = 0; best == kBuckets && x + kBlock <= width; ++x) consider(x, y);
        if (best == kBuckets) return hit;

        for (uint32_t at = start_[best]; at < start_[best + 1]; ++at) {
            const uint32_t place = places_[at], i = place >> 20;
            const Picture& p = pictures_[i];
            const int x = static_cast<int>(place & 1023u) - static_cast<int>(ax);
            const int y = static_cast<int>(place >> 10 & 1023u) - static_cast<int>(ay);
            if (x < 0 || y < 0 || x + width > p.width || y + height > p.height ||
                !holds(p, x, y, words, width, height)) continue;
            if (hit.found == Found::none) {
                hit = {Found::one, i, static_cast<uint16_t>(x), static_cast<uint16_t>(y)};
            } else if (!alike(pictures_[hit.picture], hit.x, hit.y, p, x, y, width, height)) {
                hit.found = Found::two;
                break;
            }
        }
        return hit;
    }

private:
    /* The bucket of the 4 x 4 block at `at`; kBuckets for a block of one colour. */
    static uint32_t block(const uint16_t* at, size_t stride) {
        uint32_t h = 2166136261u, differ = 0;
        for (unsigned y = 0; y < kBlock; ++y)
            for (unsigned x = 0; x < kBlock; ++x) {
                const uint32_t dot = at[y * stride + x] & 0x7FFFu;
                differ |= dot ^ (at[0] & 0x7FFFu);
                h = (h ^ dot) * 16777619u;
            }
        return differ ? (h ^ h >> 20) & (kBuckets - 1) : kBuckets;
    }

    static bool holds(const Picture& p, int x, int y, const uint16_t* words, unsigned width, unsigned height) {
        for (unsigned row = 0; row < height; ++row) {
            const uint16_t* a = p.dots.data() + size_t{p.width} * (y + row) + x;
            const uint16_t* b = words + size_t{width} * row;
            for (unsigned i = 0; i < width; ++i)
                if ((a[i] ^ b[i]) & 0x7FFFu) return false;
        }
        return true;
    }

    /* Are the dots around the two places the same, where both pictures have them? */
    static bool alike(const Picture& a, int ax, int ay, const Picture& b, int bx, int by,
                      unsigned width, unsigned height) {
        const int m = kMargin, w = static_cast<int>(width), h = static_cast<int>(height);
        for (int dy = -m; dy < h + m; ++dy) {
            if (ay + dy < 0 || by + dy < 0 || ay + dy >= static_cast<int>(a.height) ||
                by + dy >= static_cast<int>(b.height)) continue;
            const uint16_t* p = a.dots.data() + size_t{a.width} * (ay + dy);
            const uint16_t* q = b.dots.data() + size_t{b.width} * (by + dy);
            for (int dx = -m; dx < w + m; ++dx) {
                if (dy >= 0 && dy < h && dx == 0) dx = w;      /* the piece itself is the same */
                if (ax + dx < 0 || bx + dx < 0 || ax + dx >= static_cast<int>(a.width) ||
                    bx + dx >= static_cast<int>(b.width)) continue;
                if ((p[ax + dx] ^ q[bx + dx]) & 0x7FFFu) return false;
            }
        }
        return true;
    }

    std::vector<Picture> pictures_;
    std::vector<uint32_t> start_;        /* kBuckets + 1 offsets into places_ */
    std::vector<uint32_t> places_;       /* picture << 20 | y << 10 | x */
    size_t dots_ = 0;
};

}  // namespace psx_hdref

#endif
