#define STB_IMAGE_IMPLEMENTATION
#include "../third_party/stb_image.h"
#include "hd_texture_pack.h"
#include "texture_pack_preload.hpp"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iterator>
#include <new>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace fs = std::filesystem;

/* This thread's heap allocations while counting (the decode workers have their own). */
thread_local bool g_counting = false;
thread_local std::size_t g_allocations = 0;
void* operator new(std::size_t size) {
    if (g_counting) ++g_allocations;
    if (void* p = std::malloc(size ? size : 1)) return p;
    throw std::bad_alloc();
}
void operator delete(void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }

namespace {

int failures = 0;

void check(bool condition, const char* message) {
    if (!condition) {
        std::fprintf(stderr, "FAIL: %s\n", message);
        ++failures;
    }
}
std::string key_name(uint32_t texture_hash, uint32_t palette_hash) {
    std::ostringstream out;
    out << std::hex << std::nouppercase << texture_hash << '-'
        << palette_hash << ".png";
    return out.str();
}

std::string padded_key_name(uint32_t texture_hash, uint32_t palette_hash) {
    std::ostringstream out;
    out << std::hex << std::nouppercase << std::setw(8) << std::setfill('0')
        << texture_hash << '-' << palette_hash << ".png";
    return out.str();
}

void touch(const fs::path& path) {
    std::ofstream output(path, std::ios::binary);
    output.put('\0');
}

uint32_t png_crc(const uint8_t* data, size_t size) {
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < size; ++i) {
        crc ^= data[i];
        for (int bit = 0; bit < 8; ++bit)
            crc = (crc >> 1) ^ ((crc & 1u) ? 0xEDB88320u : 0u);
    }
    return crc ^ 0xFFFFFFFFu;
}

void append_be32(std::vector<uint8_t>& bytes, uint32_t value) {
    bytes.push_back(static_cast<uint8_t>(value >> 24));
    bytes.push_back(static_cast<uint8_t>(value >> 16));
    bytes.push_back(static_cast<uint8_t>(value >> 8));
    bytes.push_back(static_cast<uint8_t>(value));
}

void append_png_chunk(std::vector<uint8_t>& png, const char type[4],
                      const std::vector<uint8_t>& payload) {
    append_be32(png, static_cast<uint32_t>(payload.size()));
    const size_t crc_start = png.size();
    png.insert(png.end(), type, type + 4);
    png.insert(png.end(), payload.begin(), payload.end());
    append_be32(png, png_crc(png.data() + crc_start, png.size() - crc_start));
}

/* Generate an original, tiny RGBA PNG in the test itself. The single stored
 * DEFLATE block keeps the fixture independent of an encoder library. */
void write_test_png(const fs::path& path, uint32_t width, uint32_t height) {
    std::vector<uint8_t> raw;
    raw.reserve(static_cast<size_t>(height) * (1u + width * 4u));
    for (uint32_t y = 0; y < height; ++y) {
        raw.push_back(0); /* PNG filter: None */
        for (uint32_t x = 0; x < width; ++x) {
            raw.push_back(static_cast<uint8_t>(x * 3u));
            raw.push_back(static_cast<uint8_t>(y * 17u));
            raw.push_back(0xA5u);
            /* Exercise packs that use 7-bit alpha (127 = opaque),
             * not conventional 8-bit PNG opacity.  Keep the fixture aligned
             * with the shipping assets so the renderer's alpha contract stays
             * covered by the pack test. */
            raw.push_back(0x7Fu);
        }
    }
    check(raw.size() <= 65535u, "generated PNG fits one stored DEFLATE block");

    std::vector<uint8_t> zlib{0x78u, 0x01u, 0x01u};
    const uint16_t length = static_cast<uint16_t>(raw.size());
    const uint16_t inverse = static_cast<uint16_t>(~length);
    zlib.push_back(static_cast<uint8_t>(length));
    zlib.push_back(static_cast<uint8_t>(length >> 8));
    zlib.push_back(static_cast<uint8_t>(inverse));
    zlib.push_back(static_cast<uint8_t>(inverse >> 8));
    zlib.insert(zlib.end(), raw.begin(), raw.end());
    uint32_t s1 = 1, s2 = 0;
    for (uint8_t value : raw) { s1 = (s1 + value) % 65521u; s2 = (s2 + s1) % 65521u; }
    append_be32(zlib, (s2 << 16) | s1);

    std::vector<uint8_t> png{0x89u, 'P', 'N', 'G', 0x0Du, 0x0Au, 0x1Au, 0x0Au};
    std::vector<uint8_t> ihdr;
    append_be32(ihdr, width); append_be32(ihdr, height);
    ihdr.insert(ihdr.end(), {8u, 6u, 0u, 0u, 0u});
    append_png_chunk(png, "IHDR", ihdr);
    append_png_chunk(png, "IDAT", zlib);
    append_png_chunk(png, "IEND", {});
    std::ofstream output(path, std::ios::binary);
    output.write(reinterpret_cast<const char*>(png.data()),
                 static_cast<std::streamsize>(png.size()));
}

struct TempTree {
    fs::path path;

    TempTree() {
        const auto tick = std::chrono::steady_clock::now().time_since_epoch().count();
        path = fs::temp_directory_path() /
               ("psxrecomp_hd_pack_" + std::to_string(tick));
        fs::create_directories(path);
    }

    ~TempTree() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

struct Fixture {
    TempTree temp;
    fs::path root;
    fs::path replacements;
    std::vector<uint16_t> vram;
    std::vector<uint16_t> upload_words;
    std::vector<uint16_t> wrap_words;
    uint32_t upload_hash = 0;
    uint32_t wrap_hash = 0;
    uint32_t palette4_hash = 0;
    uint32_t palette8_hash = 0;

    Fixture()
        : root(temp.path / "pack"),
          replacements(root / "Example-texture-replacements"),
          vram(1024u * 512u, 0),
          upload_words(8u * 4u),
          wrap_words(4u * 4u) {
        fs::create_directories(replacements);
        for (unsigned i = 0; i < upload_words.size(); ++i)
            upload_words[i] = static_cast<uint16_t>(0x1200u + i * 17u);
        for (unsigned i = 0; i < wrap_words.size(); ++i)
            wrap_words[i] = static_cast<uint16_t>(0xA000u + i * 13u);
        upload_hash = hd_texture_crc32_words_le(upload_words.data(), upload_words.size());
        wrap_hash = hd_texture_crc32_words_le(wrap_words.data(), wrap_words.size());

        /* Both palettes wrap at the right edge, proving full-CLUT gathering. */
        for (unsigned i = 0; i < 16; ++i)
            vram[7u * 1024u + ((1020u + i) & 1023u)] =
                static_cast<uint16_t>(0x0100u + i * 3u);
        for (unsigned i = 0; i < 256; ++i)
            vram[8u * 1024u + ((900u + i) & 1023u)] =
                static_cast<uint16_t>(0x2000u + i * 5u);
        palette4_hash = hd_texture_hash_clut(
            vram.data(), vram.size(), 1020, 7, HD_TEXTURE_DEPTH_4BPP);
        palette8_hash = hd_texture_hash_clut(
            vram.data(), vram.size(), 900, 8, HD_TEXTURE_DEPTH_8BPP);

        /* Native upload is 8 words * 4 pixels/word by 4 rows. The 64x8 PNG is
         * a valid uniform 2x replacement for the live GL aspect check. */
        write_test_png(replacements / key_name(upload_hash, palette4_hash), 64, 8);
        touch(replacements / key_name(upload_hash, palette8_hash));
        touch(replacements / key_name(wrap_hash, 0));
        touch(replacements / "not-a-pack-key.png");
        touch(replacements / "123456789-1.png"); /* component is > 8 hex digits */

        std::ofstream hashes(root / "Hashes.ini");
        hashes << "[Textures]\n"
               << std::hex << upload_hash << '-' << palette4_hash
               << " = Test/Logical/Four bit.png\n"
               << "# comments and sections are ignored\n";
    }
};

HdTexturePack* open_pack(const fs::path& root) {
    HdTexturePack* pack = nullptr;
    char error[512]{};
    check(hd_texture_pack_create(root.string().c_str(), &pack,
                                 error, sizeof(error)) == 1,
          error[0] ? error : "pack opens");
    return pack;
}

HdTextureDrawQuery query4(const std::vector<uint16_t>& vram,
                          uint8_t u_first,
                          uint8_t u_last) {
    HdTextureDrawQuery query{};
    query.page_x = 10;
    query.page_y = 20;
    query.depth = HD_TEXTURE_DEPTH_4BPP;
    query.u_first = u_first;
    query.u_last = u_last;
    query.v_first = 0;
    query.v_last = 3;
    query.clut_x = 1020;
    query.clut_y = 7;
    query.vram = vram.data();
    query.vram_word_count = vram.size();
    return query;
}

/* Under HD authority every native primitive invalidates, almost always on a
 * frame buffer lying between the uploads: that must cost no allocation. */
void test_invalidate_beside_uploads_allocates_nothing() {
    Fixture f;
    auto* pack=open_pack(f.root); if(!pack)return;
    hd_texture_pack_track_upload(pack,10,20,8,4,f.upload_words.data(),f.upload_words.size(),nullptr);
    hd_texture_pack_track_upload(pack,600,300,8,4,f.upload_words.data(),f.upload_words.size(),nullptr);
    g_allocations = 0; g_counting = true;
    for (int i = 0; i < 100; ++i) {
        hd_texture_pack_invalidate(pack,300,100,64,32);   /* inside both uploads' union */
        hd_texture_pack_invalidate(pack,1000,500,40,20);  /* wraps both VRAM edges */
    }
    g_counting = false;
    check(g_allocations==0,"a write beside every upload allocates nothing");
    hd_texture_pack_destroy(pack);
}

void test_indexed_palette_fallback() {
    Fixture f;
    std::ostringstream stem; stem<<std::hex<<f.upload_hash;
    touch(f.replacements/(stem.str()+"-index.png"));
    auto* pack=open_pack(f.root); if(!pack)return;
    hd_texture_pack_track_upload(pack,10,20,8,4,f.upload_words.data(),f.upload_words.size(),nullptr);
    auto q=query4(f.vram,0,31); HdTextureMatch match{};
    check(hd_texture_pack_match(pack,&q,&match)==HD_TEXTURE_LOOKUP_FOUND &&
          match.entry.palette_hash==f.palette4_hash,"exact palette wins over indexed fallback");
    f.vram[7*1024+1020]^=1;
    hd_texture_pack_invalidate(pack,1020,7,1,1);
    check(hd_texture_pack_match(pack,&q,&match)==HD_TEXTURE_LOOKUP_FOUND &&
          match.entry.palette_hash==HD_TEXTURE_PALETTE_INDEXED,"changed CLUT uses palette-independent index key");
    q.depth=HD_TEXTURE_DEPTH_16BPP; q.u_last=7;
    check(hd_texture_pack_match(pack,&q,&match)==HD_TEXTURE_LOOKUP_NONE,"16bpp never uses indexed palette fallback");
    hd_texture_pack_destroy(pack);
}

/* A pack with "trailing_rows" knows a picture sent with a few lines of other
 * things under it, and still knows the plain upload. */
void test_trailing_rows() {
    Fixture f;
    std::ostringstream stem; stem<<std::hex<<f.upload_hash;
    touch(f.replacements/(stem.str()+"-index.png"));
    std::vector<uint16_t> taller=f.upload_words;          /* 8 words a line, 4 lines ... */
    for (int i=0;i<16;++i) taller.push_back(static_cast<uint16_t>(0x1234+i));  /* ... and 2 of rubbish */
    for (size_t i=32;i<taller.size();++i) f.vram[(24+(i-32)/8)*1024+10+(i-32)%8]=taller[i];
    uint32_t hash=0;
    auto* pack=open_pack(f.root); if(!pack)return;
    hd_texture_pack_track_upload(pack,10,20,8,6,taller.data(),taller.size(),&hash);
    check(hash!=f.upload_hash,"without the option the lines under a picture are part of it");
    hd_texture_pack_destroy(pack);
    { std::ofstream ini(f.root/"Hashes.ini"); ini<<"trailing_rows = 4\n"; }
    pack=open_pack(f.root); if(!pack)return;
    hd_texture_pack_track_upload(pack,10,20,8,6,taller.data(),taller.size(),&hash);
    check(hash==f.upload_hash,"with trailing_rows the upper part is found");
    auto q=query4(f.vram,0,31); HdTextureMatch match{};
    check(hd_texture_pack_match(pack,&q,&match)==HD_TEXTURE_LOOKUP_FOUND,"a draw of the picture's own lines matches");
    hd_texture_pack_track_upload(pack,10,20,8,4,f.upload_words.data(),f.upload_words.size(),&hash);
    check(hash==f.upload_hash,"the plain upload is unchanged");
    hd_texture_pack_destroy(pack);
}

/* A picture sent straight to the screen: its area matches as long as the whole
 * area still is one upload with a 16bpp replacement. */
void test_displayed_area() {
    Fixture f; HdTextureMatch match{};
    std::ostringstream stem; stem<<std::hex<<f.upload_hash;
    touch(f.replacements/(stem.str()+"-index.png"));
    auto* pack=open_pack(f.root); if(!pack)return;
    const auto send=[&](unsigned x){hd_texture_pack_track_upload(pack,uint16_t(x),20,8,4,f.upload_words.data(),f.upload_words.size(),nullptr);};
    send(10);
    check(hd_texture_pack_match_area(pack,10,20,8,4,&match)==HD_TEXTURE_LOOKUP_NONE,"an indexed replacement is not a 16bpp picture");
    hd_texture_pack_destroy(pack);
    touch(f.replacements/(stem.str()+"-0.png"));
    pack=open_pack(f.root); if(!pack)return;
    check(hd_texture_pack_match_area(pack,10,20,8,4,&match)==HD_TEXTURE_LOOKUP_NONE,"nothing sent, nothing shown");
    send(10); send(100);
    check(hd_texture_pack_match_area(pack,10,20,8,4,&match)==HD_TEXTURE_LOOKUP_FOUND &&
          match.entry.texture_hash==f.upload_hash && match.entry.palette_hash==0 &&
          match.upload_width_words==8 && match.upload_height==4 &&
          match.source_word_x==0 && match.source_y==0,"a whole upload on display matches");
    const uint64_t first=match.upload_serial;
    check(hd_texture_pack_match_area(pack,100,20,8,4,&match)==HD_TEXTURE_LOOKUP_FOUND &&
          match.upload_serial!=first,"the second display buffer has its own upload");
    int copies[4][4]={};
    check(hd_texture_pack_copies(pack,first,copies,4)==2 && copies[0][0]+copies[1][0]==110 &&
          copies[0][1]==20 && copies[1][2]==8 && copies[1][3]==4,"both display buffers hold the picture");
    check(hd_texture_pack_match_area(pack,12,21,5,2,&match)==HD_TEXTURE_LOOKUP_FOUND &&
          match.source_word_x==2 && match.source_y==1,"a display inside the upload says where it starts");
    check(hd_texture_pack_match_area(pack,10,20,9,4,&match)==HD_TEXTURE_LOOKUP_NONE,"a display larger than the upload stays native");
    check(hd_texture_pack_match_area(pack,1020,20,8,4,&match)==HD_TEXTURE_LOOKUP_ERROR,"a display that wraps is refused");
    hd_texture_pack_invalidate(pack,17,23,1,1);
    check(hd_texture_pack_match_area(pack,10,20,8,4,&match)==HD_TEXTURE_LOOKUP_NONE,"one pixel drawn over it and it is no longer that picture");
    check(hd_texture_pack_match_area(pack,100,20,8,4,&match)==HD_TEXTURE_LOOKUP_FOUND,"the other buffer is untouched");
    check(hd_texture_pack_copies(pack,match.upload_serial,copies,4)==1 && copies[0][0]==100,"a copy drawn on is not whole");
    hd_texture_pack_destroy(pack);
    /* A pack without 16bpp files, and a picture made while the game runs. */
    Fixture bare; fs::remove(bare.replacements/key_name(bare.wrap_hash,0));
    pack=open_pack(bare.root); if(!pack)return;
    std::vector<uint16_t> words(bare.upload_words); words[0]^=0x1111;
    const uint32_t made=hd_texture_crc32_words_le(words.data(),words.size());
    const std::vector<uint8_t> rgba(16*8*4,7);
    hd_texture_pack_track_upload(pack,10,20,8,4,words.data(),words.size(),nullptr);
    check(hd_texture_pack_match_area(pack,10,20,8,4,&match)==HD_TEXTURE_LOOKUP_NONE &&
          hd_texture_pack_add_picture(pack,made,0,rgba.data(),16,8)==1 &&
          hd_texture_pack_match_area(pack,10,20,8,4,&match)==HD_TEXTURE_LOOKUP_FOUND,
          "a picture added while its upload is on display is found");
    hd_texture_pack_destroy(pack);
}

/* The pack in front keeps its own pictures; the other one fills the holes. */
void test_add_missing() {
    Fixture front, back;
    fs::remove(front.replacements / key_name(front.wrap_hash, 0));
    std::ostringstream wrap; wrap << std::hex << front.wrap_hash;
    touch(front.replacements / (wrap.str() + "-index.png"));
    touch(back.replacements / "aabbccdd-00000000.png");
    touch(back.replacements / "aabbccdd-index.png");
    auto* pack = open_pack(front.root); if (!pack) return;
    const uint32_t before = hd_texture_pack_identity(pack);
    char error[512]{};
    check(!hd_texture_pack_add_missing(pack, (front.temp.path / "nothing").string().c_str(), error, sizeof(error)) &&
              error[0] && hd_texture_pack_identity(pack) == before,
          "a missing second pack is reported and changes nothing");
    check(hd_texture_pack_add_missing(pack, back.root.string().c_str(), error, sizeof(error)) == 1, "second pack is added");
    HdTexturePackInfo info{};
    hd_texture_pack_get_info(pack, &info);
    check(info.unique_key_count == 5, "only the two missing pictures are added");
    HdTexturePackEntry entry{};
    check(hd_texture_pack_lookup(pack, front.upload_hash, front.palette4_hash, &entry) == HD_TEXTURE_LOOKUP_FOUND &&
              std::string(entry.replacement_path).find(front.replacements.string()) == 0,
          "the pack in front wins for a texture that both have");
    check(hd_texture_pack_lookup(pack, front.wrap_hash, 0, &entry) == HD_TEXTURE_LOOKUP_NONE,
          "an indexed picture in front covers every palette of its texture");
    check(hd_texture_pack_lookup(pack, 0xaabbccddu, 0, &entry) == HD_TEXTURE_LOOKUP_FOUND &&
              hd_texture_pack_has_texture(pack, 0xaabbccddu) && hd_texture_pack_identity(pack) != before,
          "a missing texture comes from the second pack");
    hd_texture_pack_destroy(pack);
}

void test_crc_exact_little_endian() {
    const uint16_t ascii_words[] = {0x3231, 0x3433, 0x3635, 0x3837};
    check(hd_texture_crc32_words_le(ascii_words, 4) == 0x9AE0DAAFu,
          "CRC32 is IEEE/zlib over explicit little-endian word bytes");
    check(hd_texture_crc32_words_le(nullptr, 0) == 0,
          "empty CRC32 is the IEEE empty-buffer value");
}

void test_scan_mapping(Fixture& fixture) {
    HdTexturePack* pack = open_pack(fixture.root);
    if (!pack) return;

    HdTexturePackInfo info{};
    hd_texture_pack_get_info(pack, &info);
    check(info.unique_key_count == 3,
          "scanner accepts only valid numeric PNG keys");
    check(info.ambiguous_key_count == 0, "fixture has no ambiguous aliases");
    check(info.logical_mapping_count == 1, "Hashes.ini logical map is parsed");
    check(std::string(info.replacement_root).find("-texture-replacements") !=
              std::string::npos,
          "pack root resolves its single replacement child");

    HdTexturePackEntry entry{};
    check(hd_texture_pack_lookup(pack, fixture.upload_hash,
                                 fixture.palette4_hash, &entry) ==
              HD_TEXTURE_LOOKUP_FOUND,
          "numeric texture/palette key lookup succeeds");
    check(std::string(entry.logical_path) == "Test/Logical/Four bit.png",
          "lookup exposes the logical path from Hashes.ini");
    check(!entry.own_blend, "the native STP bit rules unless the pack says otherwise");
    hd_texture_pack_destroy(pack);
    std::ofstream(fixture.root / "Hashes.ini", std::ios::app) << "blend = replacement\n";
    pack = open_pack(fixture.root);
    check(hd_texture_pack_lookup(pack, fixture.upload_hash,
                                 fixture.palette4_hash, &entry) ==
              HD_TEXTURE_LOOKUP_FOUND && entry.own_blend,
          "Hashes.ini lets the artwork give the blend class");
    hd_texture_pack_get_info(pack, &info);
    check(info.logical_mapping_count == 1, "the blend line is not a mapping");
    hd_texture_pack_destroy(pack);

    /* The replacement directory is also a valid direct root; sibling
     * Hashes.ini remains discoverable. */
    pack = open_pack(fixture.replacements);
    if (pack) {
        check(hd_texture_pack_lookup(pack, fixture.upload_hash,
                                     fixture.palette4_hash, &entry) ==
                  HD_TEXTURE_LOOKUP_FOUND && entry.logical_path[0] != '\0',
              "direct replacement root finds sibling Hashes.ini");
        hd_texture_pack_destroy(pack);
    }

    /* Hashes.ini only names the images: a pack copied without it loads. */
    fs::rename(fixture.root / "Hashes.ini", fixture.root / "Hashes.off");
    pack = open_pack(fixture.root);
    if (pack) {
        check(hd_texture_pack_lookup(pack, fixture.upload_hash,
                                     fixture.palette4_hash, &entry) ==
                  HD_TEXTURE_LOOKUP_FOUND && entry.logical_path[0] == '\0',
              "a pack without Hashes.ini finds its replacement directory");
        hd_texture_pack_destroy(pack);
    }
    fs::rename(fixture.root / "Hashes.off", fixture.root / "Hashes.ini");

#ifdef _WIN32
    _putenv_s("PSXRECOMP_HD_TEXTURE_ROOT", fixture.root.string().c_str());
#else
    setenv("PSXRECOMP_HD_TEXTURE_ROOT", fixture.root.string().c_str(), 1);
#endif
    pack = nullptr;
    char error[128]{};
    check(hd_texture_pack_create(nullptr, &pack, error, sizeof(error)) == 1,
          "environment root is used when explicit path is absent");
    hd_texture_pack_destroy(pack);
#ifdef _WIN32
    _putenv_s("PSXRECOMP_HD_TEXTURE_ROOT", "");
#else
    unsetenv("PSXRECOMP_HD_TEXTURE_ROOT");
#endif
}

/* Pictures made while the game runs fill holes only, and never displace a file. */
void test_add_picture() {
    Fixture f;
    auto* pack = open_pack(f.root); if (!pack) return;
    const uint32_t before = hd_texture_pack_identity(pack);
    std::vector<uint8_t> rgba(64 * 8 * 4, 7);
    check(hd_texture_pack_add_picture(pack, f.upload_hash, HD_TEXTURE_PALETTE_INDEXED, rgba.data(), 64, 8) == 0,
          "a texture the files replace is left alone");
    check(hd_texture_pack_add_picture(pack, 1, 0, nullptr, 64, 8) == -1 &&
              hd_texture_pack_add_picture(pack, 1, 0, rgba.data(), 0, 8) == -1 &&
              hd_texture_pack_add_picture(nullptr, 1, 0, rgba.data(), 64, 8) == -1,
          "bad arguments are refused");
    std::vector<uint16_t> words(f.upload_words); words[0] ^= 0x1111;
    const uint32_t hash = hd_texture_crc32_words_le(words.data(), words.size());
    hd_texture_pack_track_upload(pack, 10, 20, 8, 4, words.data(), words.size(), nullptr);
    auto q = query4(f.vram, 0, 31); HdTextureMatch match{};
    check(hd_texture_pack_match(pack, &q, &match) == HD_TEXTURE_LOOKUP_NONE, "the new texture has no picture yet");
    check(hd_texture_pack_add_picture(pack, hash, HD_TEXTURE_PALETTE_INDEXED, rgba.data(), 64, 8) == 1 &&
              hd_texture_pack_match(pack, &q, &match) == HD_TEXTURE_LOOKUP_FOUND &&
              match.entry.palette_hash == HD_TEXTURE_PALETTE_INDEXED,
          "a picture added after the upload is found, for any palette");
    std::fill(rgba.begin(), rgba.end(), uint8_t(9));
    check(hd_texture_pack_add_picture(pack, hash, HD_TEXTURE_PALETTE_INDEXED, rgba.data(), 64, 8) == 1,
          "adding it again changes nothing");
    auto q8 = q; q8.depth = HD_TEXTURE_DEPTH_8BPP; q8.u_last = 15;
    check(hd_texture_pack_match(pack, &q8, &match) == HD_TEXTURE_LOOKUP_FOUND &&
              match.entry.palette_hash == HD_TEXTURE_PALETTE_INDEXED,
          "without a picture of their own, 8-bit draws take the index picture");
    check(hd_texture_pack_add_picture(pack, hash, HD_TEXTURE_PALETTE_INDEXED8, rgba.data(), 64, 8) == 1 &&
              hd_texture_pack_match(pack, &q8, &match) == HD_TEXTURE_LOOKUP_FOUND &&
              match.entry.palette_hash == HD_TEXTURE_PALETTE_INDEXED8,
          "8-bit draws take the index8 picture");
    check(hd_texture_pack_match(pack, &q, &match) == HD_TEXTURE_LOOKUP_FOUND &&
              match.entry.palette_hash == HD_TEXTURE_PALETTE_INDEXED,
          "4-bit draws keep the index picture");
    hd_texture_pack_set_decode_budget(pack, 0);
    HdTexturePixels pixels{};
    check(hd_texture_pack_request_decode(pack, hash, HD_TEXTURE_PALETTE_INDEXED) == HD_TEXTURE_LOOKUP_FOUND &&
              hd_texture_pack_acquire_decoded(pack, hash, HD_TEXTURE_PALETTE_INDEXED, &pixels) == HD_TEXTURE_LOOKUP_FOUND &&
              pixels.width == 64 && pixels.height == 8 && pixels.rgba && pixels.rgba[0] == 7,
          "its pixels are ready at once and survive an empty decode budget");
    hd_texture_pixels_release(&pixels);
    check(hd_texture_pack_identity(pack) == before, "the pack keeps its identity, so save states still match");
    std::vector<uint8_t> large(size_t(4096) * 4096 * 4);
    uint32_t noise = 1;    /* added pictures are kept compressed: only one that does not shrink fills the room */
    for (auto& byte : large) { noise = noise * 1664525u + 1013904223u; byte = uint8_t(noise >> 24); }
    check(hd_texture_pack_add_picture(pack, 2, 0, large.data(), 4096, 4096) == 0 &&
              !hd_texture_pack_has_texture(pack, 2),
          "over the limit nothing is added");
    hd_texture_pack_destroy(pack);
}

void test_palette_match_and_invalidation(Fixture& fixture) {
    HdTexturePack* pack = open_pack(fixture.root);
    if (!pack) return;
    uint32_t hash = 0;
    check(hd_texture_pack_track_upload(pack, 10, 20, 8, 4,
                                       fixture.upload_words.data(),
                                       fixture.upload_words.size(), &hash) == 1 &&
              hash == fixture.upload_hash,
          "upload tracking returns exact content hash");

    HdTextureDrawQuery four = query4(fixture.vram, 0, 31);
    HdTextureMatch match{};
    check(hd_texture_pack_match(pack, &four, &match) == HD_TEXTURE_LOOKUP_FOUND,
          "4bpp page/depth/UV query matches a containing upload");
    check(match.entry.palette_hash == fixture.palette4_hash &&
              match.source_word_x == 0 && match.source_y == 0,
          "match reports palette key and upload-relative origin");

    /* The live GP0 adapter derives page base/depth from texpage. Page X/Y are
     * fixed hardware bases, so UV 40/20 reaches the upload at VRAM 10/20 in
     * 4bpp (four pixels per word). */
    check(hd_texture_pack_match_draw(
              pack, 0x0000u, 1020, 7, 40, 71, 20, 23,
              fixture.vram.data(), fixture.vram.size(), &match) ==
              HD_TEXTURE_LOOKUP_FOUND && match.source_word_x == 0 &&
              match.source_y == 0,
          "live texpage/CLUT/UV adapter resolves a 4bpp replacement hit");
    check(hd_texture_pack_match_draw(
              pack, 0x0180u, 1020, 7, 0, 0, 0, 0,
              fixture.vram.data(), fixture.vram.size(), &match) ==
              HD_TEXTURE_LOOKUP_ERROR,
          "reserved texpage depth fails closed");

    /* Entry 20 is outside a 16-color CLUT and must not alter a 4bpp match. */
    const size_t outside4 = 7u * 1024u + ((1020u + 20u) & 1023u);
    fixture.vram[outside4] ^= 0x55AAu;
    check(hd_texture_pack_match(pack, &four, &match) == HD_TEXTURE_LOOKUP_FOUND,
          "4bpp hashes exactly 16 CLUT entries, not adjacent VRAM");
    fixture.vram[outside4] ^= 0x55AAu;
    const size_t inside4 = 7u * 1024u + ((1020u + 15u) & 1023u);
    fixture.vram[inside4] ^= 1u;
    check(hd_texture_pack_match(pack, &four, &match) == HD_TEXTURE_LOOKUP_NONE,
          "changing the sixteenth 4bpp CLUT entry rejects the palette");
    fixture.vram[inside4] ^= 1u;

    HdTextureDrawQuery eight{};
    eight.page_x = 10;
    eight.page_y = 20;
    eight.depth = HD_TEXTURE_DEPTH_8BPP;
    eight.u_first = 0;
    eight.u_last = 15;
    eight.v_first = 0;
    eight.v_last = 3;
    eight.clut_x = 900;
    eight.clut_y = 8;
    eight.vram = fixture.vram.data();
    eight.vram_word_count = fixture.vram.size();
    check(hd_texture_pack_match(pack, &eight, &match) == HD_TEXTURE_LOOKUP_FOUND,
          "8bpp query matches using the complete 256-entry CLUT");
    const size_t entry200 = 8u * 1024u + ((900u + 200u) & 1023u);
    fixture.vram[entry200] ^= 1u;
    check(hd_texture_pack_match(pack, &eight, &match) == HD_TEXTURE_LOOKUP_NONE,
          "changing CLUT entry 200 rejects an 8bpp palette");
    fixture.vram[entry200] ^= 1u;

    /* Intersect invalidation preserves disjoint surviving fragments. */
    hd_texture_pack_invalidate(pack, 14, 20, 4, 4);
    HdTextureDrawQuery left = query4(fixture.vram, 0, 15);
    check(hd_texture_pack_match(pack, &left, &match) == HD_TEXTURE_LOOKUP_FOUND,
          "non-intersected split of an upload remains matchable");
    check(hd_texture_pack_match(pack, &four, &match) == HD_TEXTURE_LOOKUP_NONE,
          "query crossing an invalidated upload fragment falls back");
    hd_texture_pack_invalidate(pack, 11, 21, 1, 1);
    check(hd_texture_pack_match(pack, &left, &match) == HD_TEXTURE_LOOKUP_NONE,
          "single-word intersect invalidation punches a real residency hole");

    hd_texture_pack_destroy(pack);
}

/* A game may upload a texture, then copy it elsewhere in VRAM and draw from
 * the copy (Micro Machines V3 does so with its vehicle skins). */
void test_copies_carry_residency(Fixture& fixture) {
    HdTexturePack* pack = open_pack(fixture.root);
    if (!pack) return;
    std::vector<uint16_t> vram = fixture.vram;
    const auto upload = [&] {
        hd_texture_pack_reset_tracking(pack);
        for (unsigned y = 0; y < 4; ++y)
            for (unsigned x = 0; x < 8; ++x)
                vram[(20 + y) * 1024 + 10 + x] = fixture.upload_words[y * 8 + x];
        hd_texture_pack_track_upload(pack, 10, 20, 8, 4, fixture.upload_words.data(),
                                     fixture.upload_words.size(), nullptr);
    };
    const auto copy = [&](unsigned sx, unsigned sy, unsigned dx, unsigned dy,
                          unsigned w, unsigned h) {
        for (unsigned y = 0; y < h; ++y)
            for (unsigned x = 0; x < w; ++x)
                vram[(dy + y) * 1024 + dx + x] = vram[(sy + y) * 1024 + sx + x];
    };
    HdTextureMatch match{};
    HdTextureDrawQuery moved = query4(vram, 0, 31);
    moved.page_x = 300; moved.page_y = 200;

    upload();
    check(hd_texture_pack_begin_copy(pack, 10, 20, 300, 200, 8, 4) == 1,
          "a copy sees the upload it copies");
    check(hd_texture_pack_match(pack, &moved, &match) == HD_TEXTURE_LOOKUP_NONE,
          "nothing matches at the destination before the copy ends");
    copy(10, 20, 300, 200, 8, 4);
    check(hd_texture_pack_end_copy(pack, vram.data(), vram.size()) == 1 &&
              hd_texture_pack_match(pack, &moved, &match) == HD_TEXTURE_LOOKUP_FOUND &&
              match.source_word_x == 0 && match.source_y == 0,
          "a copied upload matches at its new place");
    HdTextureDrawQuery original = query4(vram, 0, 31);
    check(hd_texture_pack_match(pack, &original, &match) == HD_TEXTURE_LOOKUP_FOUND,
          "the original still matches after the copy");
    hd_texture_pack_invalidate(pack, 10, 20, 8, 4);
    check(hd_texture_pack_match(pack, &moved, &match) == HD_TEXTURE_LOOKUP_FOUND,
          "the copy outlives the original");
    hd_texture_pack_invalidate(pack, 300, 200, 1, 1);
    check(hd_texture_pack_match(pack, &moved, &match) == HD_TEXTURE_LOOKUP_NONE,
          "a draw over the copy ends its residency");

    upload();
    hd_texture_pack_begin_copy(pack, 14, 22, 300, 200, 4, 2);
    copy(14, 22, 300, 200, 4, 2);
    hd_texture_pack_end_copy(pack, vram.data(), vram.size());
    HdTextureDrawQuery part = query4(vram, 0, 15);
    part.page_x = 300; part.page_y = 200; part.v_first = 0; part.v_last = 1;
    check(hd_texture_pack_match(pack, &part, &match) == HD_TEXTURE_LOOKUP_FOUND &&
              match.source_word_x == 4 && match.source_y == 2,
          "a partial copy keeps the source offset in the upload");
    check(hd_texture_pack_match(pack, &moved, &match) == HD_TEXTURE_LOOKUP_NONE,
          "a partial copy does not cover the whole upload");

    upload();
    hd_texture_pack_begin_copy(pack, 10, 20, 300, 200, 8, 4);
    copy(10, 20, 300, 200, 8, 4);
    vram[200 * 1024 + 303] ^= 0x8000u;
    check(hd_texture_pack_end_copy(pack, vram.data(), vram.size()) == 0 &&
              hd_texture_pack_match(pack, &moved, &match) == HD_TEXTURE_LOOKUP_NONE,
          "a copy whose words differ (mask bit) carries nothing");

    upload();
    check(hd_texture_pack_begin_copy(pack, 10, 20, 12, 20, 8, 4) == 0 &&
              hd_texture_pack_match(pack, &original, &match) == HD_TEXTURE_LOOKUP_NONE,
          "an overlapping copy carries nothing and invalidates its destination");
    hd_texture_pack_destroy(pack);
}

/* Uploads, copies and draws add and drop residency one by one. The result must
 * equal a tracker that indexes the same residency afresh. */
void test_index_stays_exact(Fixture& fixture) {
    HdTexturePack* pack = open_pack(fixture.root);
    HdTexturePack* fresh = open_pack(fixture.root);
    if (!pack || !fresh) return;
    std::vector<uint16_t> vram = fixture.vram;
    uint32_t seed = 7;
    const auto roll = [&](unsigned n) {
        seed = seed * 1664525u + 1013904223u;
        return (seed >> 16) % n;
    };
    bool same = true;
    unsigned found = 0;
    size_t whole = 0;
    for (unsigned step = 0; step < 4000; ++step) {
        const unsigned x = roll(60) * 4, y = 32 + roll(60) * 2;
        const unsigned kind = roll(8);
        if (kind < 4) {
            for (unsigned r = 0; r < 4; ++r)
                for (unsigned c = 0; c < 8; ++c)
                    vram[(y + r) * 1024 + x + c] = fixture.upload_words[r * 8 + c];
            hd_texture_pack_track_upload(pack, x, y, 8, 4, fixture.upload_words.data(),
                                         fixture.upload_words.size(), nullptr);
        } else if (kind < 7) {
            const unsigned dx = 300 + roll(60) * 4, dy = 32 + roll(60) * 2;
            const unsigned w = 8 + roll(24), h = 4 + roll(12);
            hd_texture_pack_begin_copy(pack, x, y, dx, dy, w, h);
            for (unsigned r = 0; r < h; ++r)
                for (unsigned c = 0; c < w; ++c)
                    vram[(dy + r) * 1024 + dx + c] = vram[(y + r) * 1024 + x + c];
            hd_texture_pack_end_copy(pack, vram.data(), vram.size());
            const size_t count = hd_texture_pack_copied_whole(pack, 0, nullptr);
            whole += count;
            for (size_t i = 0; i < count; ++i) {
                uint16_t rect[4]{};
                hd_texture_pack_copied_whole(pack, i, rect);
                std::vector<uint16_t> words;
                for (unsigned r = 0; r < rect[3]; ++r)
                    for (unsigned c = 0; c < rect[2]; ++c)
                        words.push_back(vram[(rect[1] + r) * 1024 + rect[0] + c]);
                same &= hd_texture_crc32_words_le(words.data(), words.size()) == fixture.upload_hash;
            }
        } else {
            hd_texture_pack_invalidate(pack, x + 300 * roll(2), y, 1 + roll(20), 1 + roll(8));
        }
        if (step % 40) continue;
        uint8_t* state = nullptr;
        size_t size = 0;
        same &= hd_texture_pack_tracking_state_save(pack, &state, &size) == 1 &&
                hd_texture_pack_tracking_state_load(fresh, state, size) == 1;
        std::free(state);
        for (unsigned n = 0; n < 400; ++n) {
            HdTextureDrawQuery query = query4(vram, 0, 31);
            query.page_x = static_cast<uint16_t>(roll(60) * 4 + 300 * roll(2));
            query.page_y = static_cast<uint16_t>(32 + roll(60) * 2);
            query.u_last = static_cast<uint8_t>(roll(2) ? 31 : 15);
            HdTextureMatch one{}, two{};
            const int first = hd_texture_pack_match(pack, &query, &one);
            same &= first == hd_texture_pack_match(fresh, &query, &two) &&
                    one.upload_serial == two.upload_serial &&
                    one.source_word_x == two.source_word_x && one.source_y == two.source_y;
            found += first == HD_TEXTURE_LOOKUP_FOUND;
        }
    }
    check(same && found > 100 && whole > 100,
          "residency kept through uploads, copies and draws equals a fresh index");
    hd_texture_pack_destroy(pack);
    hd_texture_pack_destroy(fresh);
}

void test_tracking_savestate_continuity(Fixture& fixture) {
    HdTexturePack* pack = open_pack(fixture.root);
    if (!pack) return;
    check(hd_texture_pack_track_upload(pack, 10, 20, 8, 4,
                                       fixture.upload_words.data(),
                                       fixture.upload_words.size(), nullptr) == 1,
          "savestate fixture upload tracks");
    hd_texture_pack_invalidate(pack, 14, 20, 4, 4);
    const HdTextureDrawQuery left = query4(fixture.vram, 0, 15);
    const HdTextureDrawQuery full = query4(fixture.vram, 0, 31);
    HdTextureMatch before{};
    check(hd_texture_pack_match(pack, &left, &before) ==
              HD_TEXTURE_LOOKUP_FOUND,
          "savestate fixture retains a split upload fragment");

    uint8_t* state = nullptr;
    size_t state_size = 0;
    check(hd_texture_pack_tracking_state_save(
              pack, &state, &state_size) == 1 && state && state_size > 24,
          "upload residency serializes to a non-empty portable wire");
    check(hd_texture_pack_tracking_state_check(state, state_size) == 1,
          "serialized upload residency passes side-effect-free preflight");

    hd_texture_pack_reset_tracking(pack);
    HdTextureMatch match{};
    check(hd_texture_pack_match(pack, &left, &match) == HD_TEXTURE_LOOKUP_NONE,
          "full-VRAM restore reset removes host upload identity");
    check(hd_texture_pack_tracking_state_load(pack, state, state_size) == 1,
          "saved upload residency restores after the VRAM reset");
    check(hd_texture_pack_tracking_upload_count(pack) == 1,
          "restore recovers the exact live upload count");
    check(hd_texture_pack_match(pack, &left, &match) ==
              HD_TEXTURE_LOOKUP_FOUND &&
              match.upload_serial == before.upload_serial,
          "restored tracker preserves replacement match and upload identity");
    check(hd_texture_pack_match(pack, &full, &match) == HD_TEXTURE_LOOKUP_NONE,
          "restored tracker preserves the invalidated residency hole");
    std::vector<uint8_t> corrupt(state, state + state_size);
    corrupt[20] = 1; /* reserved header word */
    check(hd_texture_pack_tracking_state_check(corrupt.data(), corrupt.size()) == 0,
          "corrupt tracker header fails closed");
    check(hd_texture_pack_tracking_state_check(state, state_size - 1) == 0,
          "truncated tracker wire fails closed");
    check(hd_texture_pack_tracking_state_load(
              pack, corrupt.data(), corrupt.size()) == 0 &&
              hd_texture_pack_match(pack, &left, &match) ==
                  HD_TEXTURE_LOOKUP_FOUND,
          "failed tracker load leaves the current residency untouched");
    hd_texture_pack_invalidate(pack, 10, 20, 1, 1);
    check(hd_texture_pack_match(pack, &left, &match) == HD_TEXTURE_LOOKUP_NONE,
          "restored tracker rebuilds invalidation bounds before GPU draws");
    std::free(state);
    hd_texture_pack_destroy(pack);

    state = nullptr;
    state_size = 0;
    check(hd_texture_pack_tracking_state_save(
              nullptr, &state, &state_size) == 1 && state_size == 24 &&
              hd_texture_pack_tracking_state_check(state, state_size) == 1 &&
              hd_texture_pack_tracking_state_load(nullptr, state, state_size) == 1,
          "renderer-independent states carry a valid empty HD tracker");
    std::free(state);
}

void test_wrapping(Fixture& fixture) {
    HdTexturePack* pack = open_pack(fixture.root);
    if (!pack) return;
    uint32_t hash = 0;
    check(hd_texture_pack_track_upload(pack, 1022, 510, 4, 4,
                                       fixture.wrap_words.data(),
                                       fixture.wrap_words.size(), &hash) == 1,
          "upload crossing both VRAM edges is tracked");
    HdTextureDrawQuery query{};
    query.page_x = 1022;
    query.page_y = 510;
    query.depth = HD_TEXTURE_DEPTH_16BPP;
    query.u_first = 0;
    query.u_last = 3;
    query.v_first = 0;
    query.v_last = 3;
    query.vram = fixture.vram.data();
    query.vram_word_count = fixture.vram.size();
    HdTextureMatch match{};
    check(hd_texture_pack_match(pack, &query, &match) == HD_TEXTURE_LOOKUP_FOUND,
          "wrapped page/UV footprint is covered by one logical upload");
    check(match.entry.texture_hash == fixture.wrap_hash,
          "wrapped match preserves original logical upload hash");
    hd_texture_pack_invalidate(pack, 0, 0, 1, 1);
    check(hd_texture_pack_match(pack, &query, &match) == HD_TEXTURE_LOOKUP_NONE,
          "physical-edge invalidation intersects a wrapped upload");
    hd_texture_pack_destroy(pack);
}

/* A page sent in several uploads: the draw that crosses them gets them all. */
void test_several_uploads() {
    TempTree temp;
    const fs::path root = temp.path / "pack", files = root / "Example-texture-replacements";
    fs::create_directories(files);
    std::ofstream(root / "Hashes.ini") << "[Textures]\n";
    std::vector<uint16_t> vram(1024u * 512u, 0), words[4];
    uint32_t hash[4];
    for (unsigned n = 0; n < 4; ++n) {
        for (unsigned i = 0; i < 64; ++i) words[n].push_back(static_cast<uint16_t>(n * 256 + i));
        hash[n] = hd_texture_crc32_words_le(words[n].data(), words[n].size());
    }
    const uint32_t palette = hd_texture_hash_clut(vram.data(), vram.size(), 0, 300, HD_TEXTURE_DEPTH_4BPP);
    char name[64];
    for (unsigned n : {0u, 1u}) {
        std::snprintf(name, sizeof name, "%08X-index.png", hash[n]); write_test_png(files / name, 64, 16);
    }
    write_test_png(files / key_name(hash[2], palette), 64, 16);
    HdTexturePack* pack = open_pack(root);
    if (!pack) return;
    const auto upload = [&](unsigned n, unsigned x, unsigned y) {
        hd_texture_pack_track_upload(pack, uint16_t(x), uint16_t(y), 8, 8, words[n].data(), 64, nullptr);
    };
    HdTextureDrawQuery q{};
    q.page_x = 512; q.page_y = 256; q.depth = HD_TEXTURE_DEPTH_4BPP; q.clut_y = 300;
    q.u_first = 4; q.u_last = 11; q.v_first = 2; q.v_last = 13; q.vram = vram.data(); q.vram_word_count = vram.size();
    HdTextureMatch one{}; HdTexturePart parts[4]; size_t count = 9; int bare = 9;
    const auto match = [&] { return hd_texture_pack_match_parts(pack, &q, &one, parts, 4, &count, &bare); };

    upload(0, 512, 256); upload(1, 512, 264);
    check(hd_texture_pack_match(pack, &q, &one) == HD_TEXTURE_LOOKUP_NONE, "no single upload holds the draw");
    check(match() == HD_TEXTURE_LOOKUP_FOUND && count == 2 && !bare && parts[0].entry.texture_hash == hash[0] &&
              parts[0].x == 512 && parts[0].y == 256 && parts[1].entry.texture_hash == hash[1] &&
              parts[1].y == 264 && parts[1].width_words == 8 && parts[1].height == 8,
          "two strips, one under the other, hold it together");
    q.v_last = 5;
    check(match() == HD_TEXTURE_LOOKUP_FOUND && count == 0 && one.entry.texture_hash == hash[0],
          "a draw inside one strip still gets that one");
    q.v_last = 16;
    check(match() == HD_TEXTURE_LOOKUP_NONE && count == 0, "one line that belongs to neither: native");
    q.v_last = 13;
    hd_texture_pack_invalidate(pack, 519, 271, 1, 1);
    check(match() == HD_TEXTURE_LOOKUP_NONE, "a strip that lost one word, even one not drawn: native");
    upload(2, 512, 264);
    check(match() == HD_TEXTURE_LOOKUP_NONE, "a picture in colours beside one in palette entries: native");
    upload(3, 512, 264);
    check(match() == HD_TEXTURE_LOOKUP_NONE, "a strip without a picture: native");
    upload(1, 520, 256); q.u_first = 0; q.u_last = 63; q.v_last = 7;
    check(match() == HD_TEXTURE_LOOKUP_FOUND && count == 2, "two halves side by side hold it together");

    /* 255 lines sent for a page of 256, as the draw reads all of it. */
    upload(0, 512, 503); upload(1, 520, 503);
    q.v_first = 248; q.v_last = 255;
    check(match() == HD_TEXTURE_LOOKUP_FOUND && count == 2 && bare == 1, "the last line of the page may be bare");
    upload(0, 512, 502); upload(1, 520, 502);
    check(match() == HD_TEXTURE_LOOKUP_NONE && !bare, "two bare lines: native");

    /* A 16bpp picture in a cleared page, read by a strip that goes past it. */
    write_test_png(files / padded_key_name(hash[3], 0), 8, 8);
    hd_texture_pack_destroy(pack);
    pack = open_pack(root);
    if (!pack) return;
    hd_texture_pack_track_upload(pack, 640, 40, 8, 8, words[3].data(), 64, nullptr);
    q = {}; q.page_x = 640; q.depth = HD_TEXTURE_DEPTH_16BPP; q.u_first = 0; q.u_last = 11; q.v_last = 63;
    q.vram = vram.data(); q.vram_word_count = vram.size();
    check(match() == HD_TEXTURE_LOOKUP_FOUND && count == 1 && bare == HD_TEXTURE_REST_BLANK && parts[0].x == 640 &&
              parts[0].y == 40, "zeros around a 16bpp picture need no picture of their own");
    vram[10u * 1024u + 650] = 0x8000;
    check(match() == HD_TEXTURE_LOOKUP_NONE && !bare, "a word that is drawn and held by no upload: native");
    hd_texture_pack_destroy(pack);
}

void test_ambiguity_fallback() {
    TempTree temp;
    const fs::path direct = temp.path / "ambiguous-texture-replacements";
    fs::create_directories(direct);
    uint16_t word = 0;
    uint32_t hash = 0;
    for (unsigned value = 0; value <= 0xFFFFu; ++value) {
        word = static_cast<uint16_t>(value);
        hash = hd_texture_crc32_words_le(&word, 1);
        if (hash != 0 && hash < 0x10000000u) break;
    }
    check(hash < 0x10000000u, "found a short numeric CRC for alias test");
    touch(direct / key_name(hash, 0));
    touch(direct / padded_key_name(hash, 0));

    HdTexturePack* pack = open_pack(direct);
    if (!pack) return;
    HdTexturePackEntry entry{};
    check(hd_texture_pack_lookup(pack, hash, 0, &entry) ==
              HD_TEXTURE_LOOKUP_AMBIGUOUS,
          "numeric filename aliases are rejected as ambiguous");

    std::vector<uint16_t> vram(1024u * 512u, 0);
    check(hd_texture_pack_track_upload(pack, 30, 40, 1, 1,
                                       &word, 1, nullptr) == 1,
          "ambiguous fixture upload tracks");
    HdTextureDrawQuery query{};
    query.page_x = 30;
    query.page_y = 40;
    query.depth = HD_TEXTURE_DEPTH_16BPP;
    query.vram = vram.data();
    query.vram_word_count = vram.size();
    HdTextureMatch match{};
    check(hd_texture_pack_match(pack, &query, &match) ==
              HD_TEXTURE_LOOKUP_AMBIGUOUS,
          "draw ambiguity fails closed instead of choosing enumeration order");
    hd_texture_pack_destroy(pack);
}

void test_bounded_async_decode(Fixture& fixture) {
    HdTexturePack* pack = open_pack(fixture.root);
    if (!pack) return;
    check(hd_texture_pack_track_upload(pack, 10, 20, 8, 4,
                                       fixture.upload_words.data(),
                                       fixture.upload_words.size(), nullptr) == 1,
          "decode fixture upload tracks");
    int status = hd_texture_pack_request_decode(
        pack, fixture.upload_hash, fixture.palette4_hash);
    check(status == HD_TEXTURE_LOOKUP_NONE,
          "first decode request queues work instead of decoding synchronously");

    HdTexturePixels pixels{};
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    do {
        status = hd_texture_pack_acquire_decoded(
            pack, fixture.upload_hash, fixture.palette4_hash, &pixels);
        if (status == HD_TEXTURE_LOOKUP_FOUND) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    } while (std::chrono::steady_clock::now() < deadline);
    check(status == HD_TEXTURE_LOOKUP_FOUND,
          "bounded worker publishes a decoded replacement");
    check(pixels.rgba && pixels.width == 64 && pixels.height == 8 &&
              pixels.stride == 64u * 4u,
          "decoded lease exposes expected RGBA dimensions");
    hd_texture_pack_destroy(pack);
    check(pixels.rgba && pixels.rgba[2] == 0xA5u && pixels.rgba[3] == 0x7Fu,
          "decoded lease preserves the pack's 7-bit opaque alpha");
    hd_texture_pixels_release(&pixels);
}

void test_bounded_preload(Fixture& fixture) {
    namespace tp = psx_texpreload;
    size_t retained = 0;
    {
        HdTexturePack* pack = open_pack(fixture.root);
        if (!pack) return;
        HdTexturePreloadResult r{};
        /* One valid 64x8 PNG; the other keys are empty (malformed) files. */
        const int status = hd_texture_pack_preload(pack, size_t{64} << 20, 4, &r);
        check(status >= 0 && r.loaded == 1 && r.bytes > 0 && r.bytes <= 64u * 8u * 4u,
              "preload pins the valid replacement");
        retained = r.bytes;
        check(r.requested == r.loaded + r.failed + r.over_budget &&
                  (r.requested == 1 ? status == 1 : (status == 0 && r.failed >= 1)),
              "malformed replacements are reported, not counted as preloaded");
        hd_texture_pack_set_decode_budget(pack, 1);
        HdTexturePreloadResult repeat{};
        check(hd_texture_pack_preload(pack,retained,1,&repeat) >= 0 &&
              repeat.loaded == 1 && repeat.bytes == retained &&
              repeat.failed == repeat.requested - 1,
              "repeat counts pinned images without decoding them under a reduced budget");
        check(hd_texture_pack_preload(pack,retained-1,1,&repeat) == -1 &&
              repeat.bytes == retained,
              "a smaller lifetime cap rejects and reports retained residency");
        check(hd_texture_pack_track_upload(pack, 10, 20, 8, 4,
                                           fixture.upload_words.data(),
                                           fixture.upload_words.size(), nullptr) == 1,
              "preload fixture upload tracks");
        HdTexturePixels pixels{};
        check(hd_texture_pack_acquire_decoded(pack, fixture.upload_hash, fixture.palette4_hash,
                                              &pixels) == HD_TEXTURE_LOOKUP_FOUND &&
                  pixels.width == 64,
              "a preloaded image is resident and survives budget eviction");
        hd_texture_pixels_release(&pixels);
        hd_texture_pack_destroy(pack);
    }
    {
        HdTexturePack* pack = open_pack(fixture.root);
        if (!pack) return;
        HdTexturePreloadResult r{};
        check(hd_texture_pack_preload(pack, retained - 1, 4, &r) == 0 && r.loaded == 0 &&
                  r.over_budget == 1 && r.bytes == 0,
              "the aggregate cap skips an oversized image");
        hd_texture_pack_destroy(pack);
    }
    {
        /* A cap that holds two pictures of ten: the 16bpp ones are ready. */
        Fixture many;
        fs::path valid;
        for (const auto& file : fs::directory_iterator(fixture.replacements))
            if (file.file_size() > 60) valid = file.path();
        for (unsigned n = 0; n < 10; ++n) {
            char name[32];
            std::snprintf(name, sizeof(name), "%08x-%08x.png", 0xabc00000u + n, n % 5 == 3 ? 0u : 0x1000u + n);
            fs::copy_file(valid, many.replacements / name);
        }
        HdTexturePack* pack = open_pack(many.root);
        if (!pack) return;
        HdTexturePreloadResult r{};
        HdTexturePixels pixels{};
        (void)hd_texture_pack_preload(pack, retained * 2, 1, &r);
        check(r.loaded == 2, "the cap holds two pictures");
        for (const uint32_t hash : {0xabc00003u, 0xabc00008u}) {
            check(hd_texture_pack_acquire_decoded(pack, hash, 0, &pixels) == HD_TEXTURE_LOOKUP_FOUND,
                  "a 16bpp picture is preloaded before the others");
            hd_texture_pixels_release(&pixels);
        }
        hd_texture_pack_destroy(pack);
    }
    {
        HdTexturePack* pack = open_pack(fixture.root);
        if (!pack) return;
        tp::fault_mode() = 1;
        HdTexturePreloadResult r{};
        const int status = hd_texture_pack_preload(pack, size_t{64} << 20, 4, &r);
        tp::fault_mode() = 0;
        check(status == 0 && r.worker_errors == 1 && r.loaded + 1 + r.over_budget <= r.requested,
              "an injected worker failure is caught and reported as partial");
        hd_texture_pack_destroy(pack);
    }
    {
        HdTexturePack* pack = open_pack(fixture.root);
        if (!pack) return;
        tp::fault_mode() = 3;
        HdTexturePreloadResult r{};
        const int status = hd_texture_pack_preload(pack, size_t{64} << 20, 4, &r);
        tp::fault_mode() = 0;
        check(status == -1 && r.loaded == 1 && r.bytes > 0 && r.bytes <= 64u * 8u * 4u,
              "publication failure still accounts the retained pinned image");
        check(hd_texture_pack_preload(pack,retained,1,&r) >= 0 &&
              r.loaded == 1 && r.bytes == retained && r.failed == r.requested-1,
              "publication retry accounts existing pinned residency");
        hd_texture_pack_destroy(pack);
    }
}

} // namespace

/* A replacement that carries the picture's own dots, as a reference picture does. */
void write_reference_png(const fs::path& path, unsigned width, unsigned height, const std::vector<uint16_t>& dots) {
    write_test_png(path, width, height);      /* any size: the engine takes it from the chunk */
    std::ifstream in(path, std::ios::binary);
    std::vector<uint8_t> png((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    in.close();
    std::vector<uint8_t> data{uint8_t(width), uint8_t(width >> 8), uint8_t(height), uint8_t(height >> 8)};
    for (const uint16_t dot : dots) { data.push_back(uint8_t(dot)); data.push_back(uint8_t(dot >> 8)); }
    std::vector<uint8_t> chunk;
    append_png_chunk(chunk, "psRf", data);
    png.insert(png.end() - 12, chunk.begin(), chunk.end());        /* before IEND */
    std::ofstream(path, std::ios::binary).write(reinterpret_cast<const char*>(png.data()), std::streamsize(png.size()));
}
void test_reference_pieces() {
    TempTree temp;
    const fs::path root = temp.path / "pack", files = root / "Example-texture-replacements";
    fs::create_directories(files);
    std::ofstream(root / "Hashes.ini") << "[Textures]\n";
    write_test_png(files / "00000001-index.png", 16, 16);
    /* 64 x 32 dots that do not repeat, then: a flat corner, and one square of dots at two places. */
    std::vector<uint16_t> picture(64 * 32);
    for (unsigned y = 0; y < 32; ++y)
        for (unsigned x = 0; x < 64; ++x) picture[y * 64 + x] = uint16_t((x * 977u + y * 7919u + x * y * 31u) & 0x7FFFu);
    for (unsigned y = 24; y < 32; ++y)
        for (unsigned x = 0; x < 16; ++x) picture[y * 64 + x] = 0x1234;
    for (unsigned y = 0; y < 8; ++y)
        for (unsigned x = 0; x < 8; ++x) picture[(y + 12) * 64 + x + 40] = picture[(y + 12) * 64 + x + 16];
    write_reference_png(files / "000000b0-fffffffd.png", 64, 32, picture);
    /* 64 x 24 dots that repeat every 16 across: the places of a piece look the same all round. */
    std::vector<uint16_t> tiles(64 * 24);
    for (unsigned y = 0; y < 24; ++y)
        for (unsigned x = 0; x < 64; ++x) tiles[y * 64 + x] = uint16_t((x % 16) * 251u + y * 1021u + 5u);
    write_reference_png(files / "000000b1-fffffffd.png", 64, 24, tiles);
    write_test_png(files / "000000b2-fffffffd.png", 4, 4);          /* no dots: no entry */

    HdTexturePack* pack = open_pack(root);
    if (!pack) return;
    const auto piece = [&](const std::vector<uint16_t>& of, unsigned stride, unsigned sx, unsigned sy,
                           unsigned w, unsigned h, unsigned x, unsigned y, uint16_t mask = 0) {
        std::vector<uint16_t> words;
        for (unsigned row = 0; row < h; ++row)
            for (unsigned col = 0; col < w; ++col) words.push_back(of[(sy + row) * stride + sx + col] | mask);
        hd_texture_pack_track_upload(pack, uint16_t(x), uint16_t(y), uint16_t(w), uint16_t(h),
                                     words.data(), words.size(), nullptr);
    };
    HdTexturePiece got[8];
    const auto in = [&](unsigned x, unsigned y, unsigned w, unsigned h) {
        return hd_texture_pack_match_pieces(pack, uint16_t(x), uint16_t(y), uint16_t(w), uint16_t(h), got, 8);
    };
    const auto is = [&](const HdTexturePiece& p, unsigned x, unsigned y, unsigned w, unsigned h,
                        unsigned sx, unsigned sy, unsigned height) {
        return p.x == x && p.y == y && p.width == w && p.height == h && p.match.source_word_x == sx &&
               p.match.source_y == sy && p.match.upload_width_words == 64 && p.match.upload_height == height &&
               p.match.entry.palette_hash == HD_TEXTURE_PALETTE_REFERENCE;
    };
    HdTextureReferenceStats s{};
    hd_texture_pack_reference_stats(pack, &s);
    check(s.pictures == 2, "the two pictures are read, the file that is none is left out");

    piece(picture, 64, 9, 3, 16, 8, 100, 50);
    check(in(100, 50, 16, 8) == 1 && is(got[0], 100, 50, 16, 8, 9, 3, 32), "a piece is found where its dots are");
    piece(picture, 64, 9, 3, 16, 8, 300, 50, 0x8000);
    check(in(300, 50, 16, 8) == 1 && is(got[0], 300, 50, 16, 8, 9, 3, 32), "the mask bit is not part of the picture");
    piece(picture, 64, 0, 0, 16, 8, 200, 0);
    piece(picture, 64, 33, 21, 16, 8, 216, 0);
    check(in(200, 0, 32, 8) == 2 && is(got[0], 200, 0, 16, 8, 0, 0, 32) && is(got[1], 216, 0, 16, 8, 33, 21, 32),
          "two pieces side by side, each with its own place");
    hd_texture_pack_invalidate(pack, 100, 50, 16, 4);
    check(in(100, 50, 16, 8) == 1 && is(got[0], 100, 54, 16, 4, 9, 7, 32), "drawn over at the top: what is left");

    piece(picture, 64, 0, 24, 16, 8, 400, 0);
    check(in(400, 0, 16, 8) == 0, "a piece of one colour says nothing about its place");
    piece(picture, 64, 16, 12, 8, 8, 420, 0);
    check(in(420, 0, 8, 8) == 0, "found at two places with different surroundings: native");
    piece(tiles, 64, 19, 4, 16, 8, 440, 0);
    check(in(440, 0, 16, 8) == 1 && got[0].match.source_y == 4 && got[0].match.source_word_x % 16 == 3 &&
              got[0].match.upload_height == 24, "found at places that look the same all round: any of them");
    std::vector<uint16_t> none(picture);
    none[5 * 64 + 20] ^= 1;
    piece(none, 64, 9, 3, 16, 8, 460, 0);
    check(in(460, 0, 16, 8) == 0, "one dot off: not this picture");

    hd_texture_pack_reference_stats(pack, &s);
    check(s.searched == 8 && s.found == 5 && s.flat == 1 && s.twice == 1, "each content is looked for once");

    HdTexturePreloadResult r{};
    hd_texture_pack_preload(pack, 64u * 1024u * 1024u, 1, &r);
    check(r.requested == 1, "a reference picture is not decoded before a piece of it is shown");
    hd_texture_pack_destroy(pack);
}
int main() {
    test_crc_exact_little_endian();
    test_invalidate_beside_uploads_allocates_nothing();
    test_indexed_palette_fallback();
    test_trailing_rows();
    test_displayed_area();
    Fixture fixture;
    test_add_missing();
    test_add_picture();
    test_scan_mapping(fixture);
    test_palette_match_and_invalidation(fixture);
    test_copies_carry_residency(fixture);
    test_index_stays_exact(fixture);
    test_tracking_savestate_continuity(fixture);
    test_wrapping(fixture);
    test_several_uploads();
    test_ambiguity_fallback();
    test_bounded_async_decode(fixture);
    test_bounded_preload(fixture);
    test_reference_pieces();

    if (failures) {
        std::fprintf(stderr, "test_hd_texture_pack: %d failure(s)\n", failures);
        return 1;
    }
    std::puts("PASS: external HD texture pack scan/hash/tracker semantics");
    return 0;
}
