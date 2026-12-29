/* The cache of pictures put together from several replacements. A view asks for
 * the same pictures in turn: they must all stay as long as their bytes fit. */
#include "composition_cache.h"

#include <cstdio>

static int failures = 0;
static void check(bool ok, const char* what) {
    if (!ok) { std::fprintf(stderr, "FAIL: %s\n", what); ++failures; }
}

static std::vector<uint64_t> signature(uint64_t i) { return {UINT64_MAX, 7, i, i * 3}; }
static std::shared_ptr<psx_hd::Composition> picture(std::vector<uint64_t> words, size_t bytes) {
    auto result = std::make_shared<psx_hd::Composition>();
    result->signature = std::move(words);
    result->rgba.resize(bytes);
    return result;
}

int main() {
    const size_t count = 300, bytes = 256;
    {
        psx_hd::CompositionCache cache(count * bytes, 4096);
        size_t builds = 0, hits = 0;
        for (int round = 0; round < 3; ++round)
            for (size_t i = 0; i < count; ++i) {
                if (cache.find(signature(i), 0)) { ++hits; continue; }
                cache.make_room(bytes);
                cache.insert(picture(signature(i), bytes));
                ++builds;
            }
        check(builds == 300 && hits == 600 && cache.dropped() == 0, "300 pictures asked in turn are built once");
        check(cache.size() == count && cache.bytes() == count * bytes, "all of them are kept");
        size_t used = 0, used_bytes = 0;
        cache.used_since_last(&used, &used_bytes);
        check(used == count && used_bytes == count * bytes, "what was asked since the start");
        check(cache.find(signature(5), 0) != nullptr, "a kept picture is found");
        cache.used_since_last(&used, &used_bytes);
        check(used == 1 && used_bytes == bytes, "what was asked since the last reading");

        /* One more than the budget holds: only the least recently used goes. */
        cache.make_room(bytes);
        cache.insert(picture(signature(count), bytes));
        check(cache.dropped() == 1 && cache.size() == count, "one picture is dropped");
        check(!cache.find(signature(0), 0), "it is the oldest");
        for (size_t i = 1; i <= count; ++i)
            check(cache.find(signature(i), 0) != nullptr, "every other one stays");
        cache.clear();
        check(cache.size() == 0 && cache.bytes() == 0 && !cache.find(signature(5), 0), "clear empties it");
    }
    {
        psx_hd::CompositionCache cache(1 << 20, 4);
        for (size_t i = 0; i < 5; ++i) { cache.make_room(bytes); cache.insert(picture(signature(i), bytes)); }
        check(cache.size() == 4 && cache.dropped() == 1 && !cache.find(signature(0), 0), "the count is bounded too");
    }
    {
        /* The same signature with other parts ready is another picture. */
        psx_hd::CompositionCache cache(1 << 20, 4096);
        auto partial = picture(signature(1), bytes);
        partial->ready_mask = 1;
        cache.insert(partial);
        check(!cache.find(signature(1), 3), "other ready parts are not found");
        check(cache.find(signature(1), 1) == partial, "the same ready parts are");
    }
    {
        /* Versions of one picture: the same leading words, then what changes. */
        psx_hd::CompositionCache cache(4 * bytes, 4096);
        for (uint64_t line = 0; line < 4; ++line) {
            auto version = picture({UINT64_MAX, 1, 42, line}, bytes);
            version->version_words = 3;
            cache.make_room(bytes); cache.insert(version);
        }
        check(cache.versions({UINT64_MAX, 1, 42, 99}, 3) == 4, "four versions of it are kept");
        check(cache.versions({UINT64_MAX, 1, 43, 99}, 3) == 0, "none of another one");
        cache.make_room(bytes); cache.insert(picture(signature(9), bytes));
        check(cache.versions({UINT64_MAX, 1, 42, 99}, 3) == 3, "a dropped version is no longer counted");
    }
    if (failures) { std::fprintf(stderr, "test_composition_cache: %d failure(s)\n", failures); return 1; }
    std::printf("test_composition_cache: passed\n");
    return 0;
}
