#ifndef PSXRECOMP_COMPOSITION_CACHE_H
#define PSXRECOMP_COMPOSITION_CACHE_H

/* Pictures put together on the CPU from several replacements, kept for the next
 * draw that asks for the same one. A picture is looked up by the hash of its
 * signature, then the whole signature is compared, and the least recently used
 * is dropped first, with no scan either way: one view may hold thousands.
 * Bounded by bytes; the count is a safety only. A cache smaller than what one
 * view asks for in turn drops every picture just before it is asked again. */

#include <cstddef>
#include <cstdint>
#include <iterator>
#include <list>
#include <memory>
#include <unordered_map>
#include <utility>
#include <vector>

namespace psx_hd {

struct Composition {
    std::vector<uint64_t> signature;
    std::vector<uint8_t> rgba;
    uint32_t width = 0, height = 0;
    uint64_t cache_key = 0;
    uint64_t ready_mask = 0;
    /* Leading words of the signature that all versions of one picture share
     * (0: it has no versions). */
    size_t version_words = 0;
};

class CompositionCache {
public:
    CompositionCache(size_t most_bytes, size_t most_count)
        : most_bytes_(most_bytes), most_count_(most_count) {}
    CompositionCache(const CompositionCache&) = delete;
    CompositionCache& operator=(const CompositionCache&) = delete;

    std::shared_ptr<Composition> find(const std::vector<uint64_t>& signature, uint64_t ready_mask) {
        const auto range = index_.equal_range(hash(signature, signature.size(), ready_mask));
        for (auto at = range.first; at != range.second; ++at) {
            const auto entry = at->second;
            if (entry->composition->ready_mask != ready_mask || entry->composition->signature != signature) continue;
            entry->used = ++clock_;
            order_.splice(order_.begin(), order_, entry);
            return entry->composition;
        }
        return {};
    }
    /* Drops the least recently used until one more picture of `bytes` fits. */
    void make_room(size_t bytes) {
        while (!order_.empty() && (order_.size() >= most_count_ || bytes_ + bytes > most_bytes_))
            drop_oldest();
    }
    /* make_room() with the picture's size comes first. */
    void insert(std::shared_ptr<Composition> composition) {
        const Composition& added = *composition;
        bytes_ += added.rgba.size();
        order_.push_front(Entry{std::move(composition), ++clock_});
        index_.emplace(hash(added.signature, added.signature.size(), added.ready_mask), order_.begin());
        if (added.version_words)
            versions_.emplace(hash(added.signature, added.version_words, added.signature.size()), order_.begin());
    }
    /* Kept pictures whose signature is as long as `signature` and starts with
     * its first `words`. */
    size_t versions(const std::vector<uint64_t>& signature, size_t words) const {
        size_t count = 0;
        const auto range = versions_.equal_range(hash(signature, words, signature.size()));
        for (auto at = range.first; at != range.second; ++at) {
            const auto& other = at->second->composition->signature;
            bool same = other.size() == signature.size();
            for (size_t i = 0; same && i < words; ++i) same = other[i] == signature[i];
            count += same;
        }
        return count;
    }
    void clear() { index_.clear(); versions_.clear(); order_.clear(); bytes_ = 0; }

    size_t size() const { return order_.size(); }
    size_t bytes() const { return bytes_; }
    uint64_t dropped() const { return dropped_; }
    /* What was found or added since the last call: what a stretch of play asks for. */
    void used_since_last(size_t* count, size_t* bytes) {
        *count = 0; *bytes = 0;
        for (const Entry& entry : order_) {
            if (entry.used <= mark_) break;
            ++*count; *bytes += entry.composition->rgba.size();
        }
        mark_ = clock_;
    }

private:
    struct Entry {
        std::shared_ptr<Composition> composition;
        uint64_t used;
    };
    using Index = std::unordered_multimap<uint64_t, std::list<Entry>::iterator>;
    static uint64_t hash(const std::vector<uint64_t>& words, size_t count, uint64_t seed) {
        uint64_t value = seed * UINT64_C(0x9E3779B97F4A7C15) ^ count;
        for (size_t i = 0; i < count; ++i) {
            value = (value ^ words[i]) * UINT64_C(0xD6E8FEB86659FD93);
            value ^= value >> 32;
        }
        return value;
    }
    static void forget(Index& index, uint64_t key, std::list<Entry>::iterator entry) {
        const auto range = index.equal_range(key);
        for (auto at = range.first; at != range.second; ++at)
            if (at->second == entry) { index.erase(at); return; }
    }
    void drop_oldest() {
        const auto oldest = std::prev(order_.end());
        const Composition& gone = *oldest->composition;
        bytes_ -= gone.rgba.size();
        forget(index_, hash(gone.signature, gone.signature.size(), gone.ready_mask), oldest);
        if (gone.version_words)
            forget(versions_, hash(gone.signature, gone.version_words, gone.signature.size()), oldest);
        order_.erase(oldest);
        ++dropped_;
    }

    std::list<Entry> order_; /* most recently used first */
    Index index_, versions_;
    size_t most_bytes_, most_count_;
    size_t bytes_ = 0;
    uint64_t clock_ = 0, mark_ = 0, dropped_ = 0;
};

} // namespace psx_hd

#endif
