#ifndef PSX_HD_UPLOAD_ROWS_HPP
#define PSX_HD_UPLOAD_ROWS_HPP
#include "crc32.h"
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>
namespace psx_hd {
/* Bounded candidates only. A caller must verify both the complete pack key
 * and the current VRAM words before granting a candidate any provenance. */
struct UploadRows {
    unsigned x = 0, y = 0, width = 0, height = 0;
    std::vector<uint16_t> words;
    uint32_t running_crc = 0xffffffffu;
    void clear() { width = height = 0; words.clear(); running_crc = 0xffffffffu; }
    bool push(unsigned left, unsigned top, unsigned w, unsigned h, const uint16_t* data) {
        if (!data || h != 1 || !w || w > 256 || left >= 1024 || w > 1024 - left || top >= 512) {
            clear(); return false;
        }
        if (width != w || x != left || y + height != top || height >= 256) {
            clear(); x = left; y = top; width = w;
        }
        std::array<uint8_t, 512> bytes{};
        for (unsigned i = 0; i < w; ++i) {
            bytes[2 * i] = uint8_t(data[i]); bytes[2 * i + 1] = uint8_t(data[i] >> 8);
        }
        running_crc = crc32_update(running_crc, bytes.data(), w * 2);
        words.insert(words.end(), data, data + w); ++height;
        return height > 1;
    }
    uint32_t hash() const { return running_crc ^ 0xffffffffu; }
    bool unchanged(const uint16_t* vram, size_t count) const {
        if (!height || !vram || count < 1024u * 512u) return false;
        for (unsigned r = 0; r < height; ++r)
            if (!std::equal(words.begin() + size_t(r) * width,
                            words.begin() + size_t(r + 1) * width,
                            vram + (y + r) * 1024u + x)) return false;
        return true;
    }
};
}
#endif
