#pragma once

#include "prx/libSceAgcDriver/Execution/include/Driver.hpp"
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <type_traits>

namespace AgcDriver::Unified {

template <typename TKey>
class PreparationCache {
    static_assert(std::is_trivially_copyable_v<TKey> && sizeof(TKey) % sizeof(std::uint64_t) == 0u);

    static constexpr std::size_t Sets = 512;
    static constexpr std::size_t Ways = 4;
    static constexpr std::size_t Stripes = 64;

    struct Entry {
        bool valid = false;
        std::uint64_t epoch = 0;
        std::uint64_t hash = 0;
        TKey key;
    };

    struct Table {
        std::array<std::array<Entry, Ways>, Sets> sets{};
        std::array<std::uint8_t, Sets> next{};
        std::array<std::mutex, Stripes> stripes;
    };

    static Table& table() {
        static auto& shared = *new Table();
        return shared;
    }

    static std::uint64_t hashOf(const TKey& key) {
        std::uint64_t hash = 0x9e3779b97f4a7c15ull;
        std::array<std::uint64_t, sizeof(TKey) / sizeof(std::uint64_t)> words{};
        std::memcpy(words.data(), &key, sizeof(words));
        for (const auto word : words) {
            hash = (hash ^ word) * 0xff51afd7ed558ccdull;
            hash ^= hash >> 29u;
        }
        return hash;
    }

public:
    class Lookup {
        const TKey& key;
        std::uint64_t ownBefore = 0;
        std::uint64_t before = 0;
        std::uint64_t hash = 0;
        std::size_t set = 0;
        bool known = false;

    public:
        explicit Lookup(const TKey& key) : key(key), before(AgcDriverShaderPreparationEpoch_nid_no_patch(&ownBefore)) {
            if (before == 0u) return;
            hash = hashOf(key);
            set = static_cast<std::size_t>(hash % Sets);
            auto& cache = table();
            std::lock_guard lock(cache.stripes[set % Stripes]);
            for (const auto& entry : cache.sets[set]) {
                if (!entry.valid || entry.hash != hash || entry.epoch != before || std::memcmp(&entry.key, &key, sizeof(TKey)) != 0) continue;
                known = true;
                return;
            }
        }

        [[nodiscard]] bool Usable() const { return before != 0u; }

        [[nodiscard]] bool Known() const { return known; }

        bool Store() {
            if (before == 0u) return false;
            std::uint64_t ownAfter = 0;
            const auto after = AgcDriverShaderPreparationEpoch_nid_no_patch(&ownAfter);
            if (after == 0u || after - before != ownAfter - ownBefore) return false;
            auto& cache = table();
            std::lock_guard lock(cache.stripes[set % Stripes]);
            auto& way = cache.next[set];
            auto& entry = cache.sets[set][way];
            way = static_cast<std::uint8_t>((way + 1u) % Ways);
            entry.valid = true;
            entry.epoch = after;
            entry.hash = hash;
            std::memcpy(&entry.key, &key, sizeof(TKey));
            return true;
        }
    };
};

}
