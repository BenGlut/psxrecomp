#ifdef NDEBUG
#undef NDEBUG
#endif
#include "hd_upload_rows.hpp"
#include <cassert>
int main() {
    psx_hd::UploadRows rows;
    uint16_t a[256] = {1, 2, 3};
    assert(!rows.push(8, 20, 3, 1, a));
    assert(rows.push(8, 21, 3, 1, a));
    assert(rows.height == 2 && rows.words.size() == 6);
    uint8_t bytes[12] = {1,0,2,0,3,0,1,0,2,0,3,0};
    assert(rows.hash() == crc32_compute(bytes, sizeof bytes));
    std::vector<uint16_t> vram(1024 * 512);
    for (unsigned y : {20u, 21u}) std::copy(a, a + 3, vram.begin() + y * 1024 + 8);
    assert(rows.unchanged(vram.data(), vram.size()));
    vram[20 * 1024 + 8] ^= 1;
    assert(!rows.unchanged(vram.data(), vram.size()));
    assert(!rows.unchanged(nullptr, vram.size()));
    assert(!rows.unchanged(vram.data(), 16));
    assert(!rows.push(8, 23, 3, 1, a)); // gap starts a new candidate
    assert(rows.y == 23 && rows.height == 1);
    assert(!rows.push(9, 24, 3, 1, a)); // changed x
    assert(!rows.push(9, 25, 2, 1, a)); // changed width
    assert(!rows.push(9, 26, 2, 2, a)); // complete upload breaks a run
    assert(rows.words.empty());
    assert(!rows.push(1023, 0, 3, 1, a));
    assert(!rows.push(~0u, 0, 3, 1, a));
    assert(!rows.push(0, 512, 3, 1, a));
    assert(!rows.push(0, 0, 257, 1, a));
    assert(!rows.push(0, 0, 3, 1, nullptr));
    for (unsigned y = 0; y < 257; ++y) rows.push(0, y, 256, 1, a);
    assert(rows.height == 1 && rows.y == 256 && rows.words.size() == 256);
    rows.clear(); assert(rows.height == 0 && rows.words.empty());
}
