// HD stills without a game: two made-up pictures, a small animation over one of
// them, a dissolve between them and a cursor on top; every dot of every composed
// frame is checked.
#include "gpu_still_hd.h"
#include "psx_sdl.h"
#include "../src/png_write.h"
#include <zlib.h>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

static unsigned failures, checked;
static void check(bool ok, const std::string &why) {
    if (!ok && failures++ < 20) std::cerr << why << '\n';
}

namespace {
constexpr int SCALE = 2;
constexpr int FW = 80, FH = 64;                 // presented frame
constexpr int W = 40, H = 30, CODED_H = 32;     // picture shown, decoded height
constexpr int X = 24, Y = 17;                   // where it sits

struct Picture {
    std::vector<uint16_t> words;                // what the game would send to the MDEC
    std::vector<uint8_t> output;                // what the MDEC would give back
    std::vector<uint32_t> dots;                 // W * H
    std::vector<uint32_t> hd;                   // (W*SCALE) * (H*SCALE)
};

uint32_t argb(unsigned r, unsigned g, unsigned b) { return 0xFF000000u | (r << 16) | (g << 8) | b; }

Picture make(unsigned id) {
    Picture p;
    for (unsigned i = 0; i < 37 + id; i++) p.words.push_back((uint16_t)(id * 1000 + i * 7));
    p.dots.resize(W * H);
    for (int y = 0; y < H; y++)
        for (int x = 0; x < W; x++)             // red tells the pictures apart, except in a shared "sky"
            p.dots[y * W + x] = y < 6 ? argb(99, (unsigned)x * 3, (unsigned)y * 5)
                                      : argb(id * 80 + 10, (unsigned)x * 3, (unsigned)y * 5);
    const int rows = CODED_H / 16;
    p.output.assign((size_t)((W + 15) / 16) * rows * 768, 0x5A);
    for (int y = 0; y < H; y++)
        for (int x = 0; x < W; x++) {
            uint8_t *d = &p.output[(size_t)((x / 16) * rows + y / 16) * 768 + ((y % 16) * 16 + x % 16) * 3];
            d[0] = (uint8_t)(p.dots[y * W + x] >> 16);
            d[1] = (uint8_t)(p.dots[y * W + x] >> 8);
            d[2] = (uint8_t)p.dots[y * W + x];
        }
    p.hd.resize((size_t)W * SCALE * H * SCALE);
    for (int y = 0; y < H * SCALE; y++)
        for (int x = 0; x < W * SCALE; x++)     // no HD colour is an original colour
            p.hd[(size_t)y * W * SCALE + x] = argb(200 + id * 20, (unsigned)x, (unsigned)y * 2);
    return p;
}

void decode(const Picture &p) {
    gpu_still_hd_decoded(p.words.data(), (uint32_t)p.words.size(), p.output.data(), (uint32_t)p.output.size());
}

bool inside(int x, int y) { return x >= X && y >= Y && x < X + W && y < Y + H; }
bool cursor(int x, int y) { return x >= X + 7 && x < X + 12 && y >= Y + 9 && y < Y + 15 && ((x + y) & 1); }

// A small animation over `f`: a rectangle of the window, most of its dots new,
// some left as the picture has them (still background inside a moving picture).
void animate(std::vector<uint32_t> &f, unsigned step) {
    for (int y = Y + 4; y < Y + 22; y++)
        for (int x = X + 18; x < X + 34; x++)
            if ((x * 5 + y * 3 + (int)step) % 7)
                f[y * FW + x] = argb(120 + (step * 9 + x * 7) % 90, (unsigned)(y * 11 + x) % 256, step * 40);
}

// A frame: each dot of the window from `a` or, where `mix` says so, from `b`;
// a cursor over it; black around.
std::vector<uint32_t> frame(const Picture &a, const Picture &b, unsigned mix_percent) {
    std::vector<uint32_t> f(FW * FH, argb(0, 0, 0));
    for (int y = 0; y < FH; y++)
        for (int x = 0; x < FW; x++) {
            if (inside(x, y)) {
                const bool from_b = ((unsigned)(x * 31 + y * 17) % 100) < mix_percent;
                f[y * FW + x] = (from_b ? b : a).dots[(y - Y) * W + (x - X)];
            }
            if (cursor(x, y)) f[y * FW + x] = argb(1, 2, 3);
        }
    return f;
}

// One channel of the frame's smooth (bilinear) value at an output dot.
unsigned smooth(const std::vector<uint32_t> &f, int x, int y, int bx, int by, int shift) {
    const double px = x + (bx + 0.5) / SCALE - 0.5, py = y + (by + 0.5) / SCALE - 0.5;
    const int x0 = (int)std::floor(px), y0 = (int)std::floor(py);
    const double tx = px - x0, ty = py - y0;
    auto at = [&](int i, int j) {
        return (double)(f[(size_t)std::clamp(j, 0, FH - 1) * FW + std::clamp(i, 0, FW - 1)] >> shift & 255u);
    };
    const double top = at(x0, y0) * (1 - tx) + at(x0 + 1, y0) * tx;
    const double low = at(x0, y0 + 1) * (1 - tx) + at(x0 + 1, y0 + 1) * tx;
    return (unsigned)std::floor(top * (1 - ty) + low * ty + 0.5);
}

// Every output dot against the rule: the newest picture, else the older one, else
// the frame drawn smooth.
void check_output(const std::vector<uint32_t> &f, const StillHdImage &out,
                  const Picture &newest, const Picture *older, const std::string &what) {
    check(out.w == FW * SCALE && out.h == FH * SCALE, what + ": size");
    for (int y = 0; y < FH; y++)
        for (int x = 0; x < FW; x++) {
            const uint32_t dot = f[y * FW + x];
            const Picture *from = nullptr;
            if (inside(x, y) && newest.dots[(y - Y) * W + (x - X)] == dot) from = &newest;
            else if (inside(x, y) && older && older->dots[(y - Y) * W + (x - X)] == dot) from = older;
            for (int by = 0; by < SCALE; by++)
                for (int bx = 0; bx < SCALE; bx++) {
                    const uint32_t want = from
                        ? from->hd[(size_t)((y - Y) * SCALE + by) * W * SCALE + (x - X) * SCALE + bx]
                        : argb(smooth(f, x, y, bx, by, 16), smooth(f, x, y, bx, by, 8), smooth(f, x, y, bx, by, 0));
                    const uint32_t got = out.argb[(size_t)(y * SCALE + by) * out.w + x * SCALE + bx];
                    checked++;
                    check(got == want, what + ": dot " + std::to_string(x) + "," + std::to_string(y));
                }
        }
}

// A frame of a small animation: the pack knows it but not where it sits.
constexpr int SW = 18, SH = 14, SX = 35, SY = 21;

Picture make_small(unsigned id) {
    Picture p;
    for (unsigned i = 0; i < 11; i++) p.words.push_back((uint16_t)(7000 + id * 100 + i));
    p.dots.resize(SW * SH);
    p.output.assign((size_t)((SW + 15) / 16) * 768, 0);
    for (int y = 0; y < SH; y++)
        for (int x = 0; x < SW; x++) {
            p.dots[y * SW + x] = argb(250 - id, (unsigned)x * 13, (unsigned)y * 17);
            uint8_t *d = &p.output[(size_t)(x / 16) * 768 + (y * 16 + x % 16) * 3];
            d[0] = (uint8_t)(p.dots[y * SW + x] >> 16);
            d[1] = (uint8_t)(p.dots[y * SW + x] >> 8);
            d[2] = (uint8_t)p.dots[y * SW + x];
        }
    p.hd.resize((size_t)SW * SCALE * SH * SCALE);
    for (int y = 0; y < SH * SCALE; y++)
        for (int x = 0; x < SW * SCALE; x++)
            p.hd[(size_t)y * SW * SCALE + x] = argb(7 + id, (unsigned)x * 5, (unsigned)y * 7);
    return p;
}

// The small frame pasted at (px, py), the cursor still on top.
std::vector<uint32_t> paste(std::vector<uint32_t> f, const Picture &p, int px, int py) {
    for (int y = 0; y < SH; y++)
        for (int x = 0; x < SW; x++)
            if (!cursor(px + x, py + y)) f[(size_t)(py + y) * FW + px + x] = p.dots[y * SW + x];
    return f;
}

void check_small(const std::vector<uint32_t> &f, const StillHdImage &out, const Picture &p,
                 int px, int py, const std::string &what) {
    for (int y = 0; y < SH; y++)
        for (int x = 0; x < SW; x++) {
            if (f[(size_t)(py + y) * FW + px + x] != p.dots[y * SW + x]) continue;
            for (int by = 0; by < SCALE; by++)
                for (int bx = 0; bx < SCALE; bx++) {
                    checked++;
                    check(out.argb[(size_t)((py + y) * SCALE + by) * out.w + (px + x) * SCALE + bx] ==
                              p.hd[(size_t)(y * SCALE + by) * SW * SCALE + x * SCALE + bx],
                          what + ": dot " + std::to_string(x) + "," + std::to_string(y));
                }
        }
}

void set_dir(const std::string &dir) {
#ifdef _WIN32
    _putenv_s("PSX_STILL_HD_DIR", dir.c_str());
#else
    setenv("PSX_STILL_HD_DIR", dir.c_str(), 1);
#endif
}
}  // namespace

int main() {
    namespace fs = std::filesystem;
    const auto root = fs::temp_directory_path() / ("psx-still-hd-" +
        std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    fs::create_directories(root / "img");

    const Picture a = make(0), b = make(1), stranger = make(2);
    std::vector<StillHdEntry> entries;
    unsigned image = 0;
    for (const Picture *p : { &a, &b }) {
        StillHdEntry e{};
        e.crc = (uint32_t)crc32(0, (const Bytef *)p->words.data(), (uInt)p->words.size() * 2);
        e.halfwords = (uint32_t)p->words.size();
        e.image = image;
        e.w = W; e.h = H; e.coded_h = CODED_H; e.x = X; e.y = Y;
        entries.push_back(e);
        std::vector<uint8_t> rgba;
        for (uint32_t c : p->hd) {
            rgba.push_back((uint8_t)(c >> 16)); rgba.push_back((uint8_t)(c >> 8));
            rgba.push_back((uint8_t)c); rgba.push_back(255);
        }
        char name[32];
        std::snprintf(name, sizeof name, "%05u.png", image++);
        FILE *f = std::fopen((root / "img" / name).string().c_str(), "wb");
        check(f && png_write_rgba(f, rgba.data(), W * SCALE, H * SCALE), "write an HD picture");
        if (f) std::fclose(f);
    }
    const Picture one = make_small(0), two = make_small(1);
    for (const Picture *p : { &one, &two }) {
        StillHdEntry e{};
        e.crc = (uint32_t)crc32(0, (const Bytef *)p->words.data(), (uInt)p->words.size() * 2);
        e.halfwords = (uint32_t)p->words.size();
        e.image = image;
        e.w = SW; e.h = SH; e.coded_h = 16; e.flags = STILL_HD_FLOATING;
        entries.push_back(e);
        std::vector<uint8_t> rgba;
        for (uint32_t c : p->hd) {
            rgba.push_back((uint8_t)(c >> 16)); rgba.push_back((uint8_t)(c >> 8));
            rgba.push_back((uint8_t)c); rgba.push_back(255);
        }
        char name[32];
        std::snprintf(name, sizeof name, "%05u.png", image++);
        FILE *f = std::fopen((root / "img" / name).string().c_str(), "wb");
        check(f && png_write_rgba(f, rgba.data(), SW * SCALE, SH * SCALE), "write a small HD picture");
        if (f) std::fclose(f);
    }
    std::sort(entries.begin(), entries.end(), [](const StillHdEntry &l, const StillHdEntry &r) {
        return l.crc != r.crc ? l.crc < r.crc : l.halfwords < r.halfwords;
    });
    {
        std::ofstream out(root / "index.bin", std::ios::binary);
        const uint32_t count = (uint32_t)entries.size(), scale = SCALE;
        out.write("STILHD01", 8);
        out.write(reinterpret_cast<const char *>(&count), 4);
        out.write(reinterpret_cast<const char *>(&scale), 4);
        out.write(reinterpret_cast<const char *>(entries.data()), (std::streamsize)(entries.size() * sizeof entries[0]));
    }

    StillHdImage out{};

    // No pack: nothing happens.
    set_dir("0");
    check(!gpu_still_hd_init(), "off when the directory is 0");
    decode(a);
    check(!gpu_still_hd_compose(frame(a, a, 0).data(), FW, FH, &out), "no pack, no picture");
    gpu_still_hd_shutdown();

    set_dir(root.string());
    check(gpu_still_hd_init(), "the pack loads");
    check(!gpu_still_hd_compose(frame(a, a, 0).data(), FW, FH, &out), "nothing before the first picture");

    decode(a);
    gpu_still_hd_flush();
    auto f = frame(a, a, 0);
    check(gpu_still_hd_compose(f.data(), FW, FH, &out), "the first picture is shown");
    check_output(f, out, a, nullptr, "first picture with a cursor");
    const uint64_t serial = out.serial;
    check(gpu_still_hd_compose(f.data(), FW, FH, &out) && out.serial == serial, "a still frame is not rebuilt");

    for (unsigned step = 0; step < 4; step++) {         // a small animation over the first picture
        const Picture small = make(3 + step);           // its decode is not in the pack
        decode(small);
        gpu_still_hd_flush();
        f = frame(a, a, 0);
        animate(f, step);
        check(gpu_still_hd_compose(f.data(), FW, FH, &out), "a picture with a small animation is shown");
        check_output(f, out, a, nullptr, "animation step " + std::to_string(step));
    }

    decode(b);
    gpu_still_hd_flush();
    for (unsigned percent : { 0u, 1u, 25u, 50u, 75u, 99u, 100u }) {
        f = frame(a, b, percent);
        check(gpu_still_hd_compose(f.data(), FW, FH, &out), "dissolve " + std::to_string(percent) + "% is shown");
        check_output(f, out, b, &a, "dissolve " + std::to_string(percent) + "%");
    }

    decode(stranger);                                   // a movie frame, a small animation
    gpu_still_hd_flush();
    f = frame(b, b, 0);
    check(gpu_still_hd_compose(f.data(), FW, FH, &out), "an unknown decode changes nothing");
    check_output(f, out, b, &a, "after an unknown decode");

    check(!gpu_still_hd_compose(frame(stranger, stranger, 0).data(), FW, FH, &out),
          "another 24-bit screen stays as it is");

    decode(a);                                          // and back: a is the newest again
    gpu_still_hd_flush();
    f = frame(b, a, 40);
    check(gpu_still_hd_compose(f.data(), FW, FH, &out), "the way back is shown");
    check_output(f, out, a, &b, "dissolve back");

    // A small animation whose frames are in the pack: found on the screen, frame
    // after frame, and drawn in HD over the view; elsewhere the view's rule holds.
    for (const Picture *p : { &one, &two, &one }) {
        decode(*p);
        const auto g = paste(frame(a, a, 0), *p, SX, SY);
        check(gpu_still_hd_compose(g.data(), FW, FH, &out), "a view with a small frame is shown");
        check_small(g, out, *p, SX, SY, "small frame");
        check(out.argb[(size_t)((Y + 2) * SCALE) * out.w + (X + 2) * SCALE] ==
                  a.hd[(size_t)(2 * SCALE) * W * SCALE + 2 * SCALE], "the view around it");
    }
    decode(two);                                        // it moved: looked for again
    auto moved = paste(frame(a, a, 0), two, SX - 9, SY + 6);
    check(gpu_still_hd_compose(moved.data(), FW, FH, &out), "a moved small frame is shown");
    check_small(moved, out, two, SX - 9, SY + 6, "moved small frame");
    check(gpu_still_hd_state_bytes() == 8u + W * H * 3u, "the state holds the view, not the frame");
    decode(a);
    gpu_still_hd_flush();
    f = frame(a, a, 0);
    check(gpu_still_hd_compose(f.data(), FW, FH, &out), "the animation gone");
    check_output(f, out, a, &b, "after the animation");
    f = frame(b, a, 40);
    check(gpu_still_hd_compose(f.data(), FW, FH, &out), "back to the dissolve");

    // A taller frame with the display area further down (PAL).
    constexpr int DOWN = 9;
    std::vector<uint32_t> tall((size_t)FW * (FH + 2 * DOWN), argb(0, 0, 0));
    std::copy(f.begin(), f.end(), tall.begin() + (size_t)DOWN * FW);
    gpu_still_hd_origin(DOWN);
    check(gpu_still_hd_compose(tall.data(), FW, FH + 2 * DOWN, &out), "a display area below the top is shown");
    for (int y = Y; y < Y + H; y++)
        for (int x = X; x < X + W; x++) {
            if (cursor(x, y) || f[y * FW + x] != a.dots[(y - Y) * W + (x - X)]) continue;
            checked++;
            check(out.argb[(size_t)((y + DOWN) * SCALE) * out.w + x * SCALE] ==
                      a.hd[(size_t)((y - Y) * SCALE) * W * SCALE + (x - X) * SCALE], "shifted dot");
        }
    gpu_still_hd_origin(0);

    // A save state: the newest picture goes with it, and a new process that loads
    // it shows that view in HD before the game decodes anything.
    const uint32_t bytes = gpu_still_hd_state_bytes();
    check(bytes == 8u + W * H * 3u, "the state holds the newest picture");
    std::vector<uint8_t> state(bytes);
    gpu_still_hd_state_write(state.data());
    gpu_still_hd_shutdown();
    check(gpu_still_hd_init(), "the pack loads again");
    check(gpu_still_hd_state_bytes() == 0u, "no picture yet, nothing to save");
    gpu_still_hd_state_read(state.data(), bytes - 1u);
    check(gpu_still_hd_state_bytes() == 0u, "a cut record is ignored");
    gpu_still_hd_state_read(state.data(), bytes);
    gpu_still_hd_flush();
    f = frame(a, a, 0);
    check(gpu_still_hd_compose(f.data(), FW, FH, &out), "the loaded view is shown");
    check_output(f, out, a, nullptr, "after a state load");

    gpu_still_hd_shutdown();
    fs::remove_all(root);
    if (failures) { std::cerr << failures << " wrong dots of " << checked << '\n'; return 1; }
    std::cout << "gpu_still_hd_test: 0 wrong dots of " << checked << '\n';
    return 0;
}
