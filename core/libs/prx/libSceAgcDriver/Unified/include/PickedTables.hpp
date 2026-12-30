#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_PICKEDTABLES_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_PICKEDTABLES_HPP

#include "prx/libSceAgcDriver/Unified/include/FastLock.hpp"
#include "prx/libSceAgcDriver/Unified/include/ReadLists.hpp"
#include "prx/libSceAgcDriver/Unified/include/Refill.hpp"
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <unordered_map>
#include <vector>

namespace AgcDriver::Unified::Tables {

struct Mirror;

struct PickedTable {
    std::shared_ptr<const Mirror> map;
    std::shared_ptr<const std::vector<Heap::ImageUse>> uses;
};

class PickedTables {
public:
    static constexpr std::size_t Shards = 16;
    static constexpr std::uint64_t IdleFrames = 120;

    [[nodiscard]] PickedTable Find(std::uint64_t shader, std::span<const ReadLists::PickedEntry> entries, std::uint64_t frame);
    void Keep(std::uint64_t shader, std::span<const ReadLists::PickedEntry> entries, PickedTable table, std::uint64_t frame);
    void Clear();
    [[nodiscard]] std::size_t Size() const;

private:
    struct Held {
        std::uint64_t shader = 0;
        std::vector<ReadLists::PickedEntry> entries;
        PickedTable table;
        std::atomic<std::uint64_t> used{0};
    };
    struct Shard {
        mutable SrwMutex mutex;
        std::unordered_multimap<std::uint64_t, std::unique_ptr<Held>> held;
    };

    [[nodiscard]] static std::uint64_t hashOf(std::uint64_t shader, std::span<const ReadLists::PickedEntry> entries);
    [[nodiscard]] static Held* find(const Shard& shard, std::uint64_t hash, std::uint64_t shader, std::span<const ReadLists::PickedEntry> entries);
    void sweep(std::uint64_t frame);

    std::array<Shard, Shards> shards;
    std::atomic<std::uint64_t> swept{0};
};

}

#endif
