#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_PAGEHASHES_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_PAGEHASHES_HPP

#include <bit>
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

namespace AgcDriver::Unified {

class PageHashes {
public:
    class Entry {
    public:
        [[nodiscard]] std::uint64_t Page() const { return (key & ~Known) - 1u; }
        [[nodiscard]] bool Is(std::uint64_t other) const { return (key & Known) != 0u && hash == other; }
        [[nodiscard]] bool HasHash() const { return (key & Known) != 0u; }
        void Set(std::uint64_t next) {
            key |= Known;
            hash = next;
        }
        void Forget() { key &= ~Known; }

    private:
        friend class PageHashes;
        static constexpr std::uint64_t Known = std::uint64_t{1} << 63u;

        std::uint64_t key = 0;
        std::uint64_t hash = 0;
    };

    [[nodiscard]] std::size_t Size() const { return used; }

    [[nodiscard]] const Entry* Find(std::uint64_t page) const {
        if (entries.empty()) return nullptr;
        const auto& entry = entries[placeOf(page)];
        return entry.key != 0u ? &entry : nullptr;
    }
    [[nodiscard]] Entry* Find(std::uint64_t page) { return const_cast<Entry*>(std::as_const(*this).Find(page)); }

    std::pair<Entry*, bool> Insert(std::uint64_t page) {
        if (entries.empty()) entries.resize(FirstPlaces);
        auto at = placeOf(page);
        if (entries[at].key != 0u) return {&entries[at], false};
        if ((used + 1u) * 2u > entries.size()) {
            grow();
            at = placeOf(page);
        }
        ++used;
        entries[at].key = page + 1u;
        entries[at].hash = 0u;
        return {&entries[at], true};
    }

    bool Erase(std::uint64_t page) {
        if (entries.empty()) return false;
        auto hole = placeOf(page);
        if (entries[hole].key == 0u) return false;
        const auto mask = entries.size() - 1u;
        for (auto at = (hole + 1u) & mask; entries[at].key != 0u; at = (at + 1u) & mask) {
            const auto home = homeOf(entries[at].Page());
            if (((at - home) & mask) < ((at - hole) & mask)) continue;
            entries[hole] = entries[at];
            hole = at;
        }
        entries[hole] = {};
        --used;
        return true;
    }

    void EraseIn(std::uint64_t first, std::uint64_t last) {
        std::vector<std::uint64_t> pages;
        for (const auto& entry : entries) {
            if (entry.key != 0u && entry.Page() >= first && entry.Page() <= last) pages.push_back(entry.Page());
        }
        for (const auto page : pages) Erase(page);
    }

    void Clear() {
        entries.clear();
        used = 0;
    }

private:
    static constexpr std::size_t FirstPlaces = 16384;

    [[nodiscard]] std::size_t homeOf(std::uint64_t page) const { return static_cast<std::size_t>((page * 0x9e3779b97f4a7c15ull) >> (64u - static_cast<unsigned>(std::countr_zero(entries.size())))); }
    [[nodiscard]] std::size_t placeOf(std::uint64_t page) const {
        const auto mask = entries.size() - 1u;
        auto at = homeOf(page);
        while (entries[at].key != 0u && entries[at].Page() != page) at = (at + 1u) & mask;
        return at;
    }
    void grow() {
        std::vector<Entry> larger(entries.size() * 2u);
        larger.swap(entries);
        for (const auto& entry : larger) {
            if (entry.key != 0u) entries[placeOf(entry.Page())] = entry;
        }
    }

    std::vector<Entry> entries;
    std::size_t used = 0;
};

}

#endif
