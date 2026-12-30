#include "prx/libSceAgcDriver/Unified/include/PickedTables.hpp"
#include "prx/libSceAgcDriver/Unified/include/TableMirror.hpp"
#include <algorithm>
#include <mutex>
#include <shared_mutex>
#include <utility>

namespace AgcDriver::Unified::Tables {

std::uint64_t PickedTables::hashOf(std::uint64_t shader, std::span<const ReadLists::PickedEntry> entries) {
    std::uint64_t hash = shader ^ 0xcbf29ce484222325ull;
    const auto mix = [&](std::uint64_t value) {
        hash = (hash ^ value) * 0x9e3779b97f4a7c15ull;
        hash ^= hash >> 32u;
    };
    for (const auto& entry : entries) {
        mix(entry.base);
        for (std::size_t word = 0; word < entry.words.size(); word += 2u) mix(entry.words[word] | (static_cast<std::uint64_t>(entry.words[word + 1u]) << 32u));
    }
    return hash;
}

PickedTables::Held* PickedTables::find(const Shard& shard, std::uint64_t hash, std::uint64_t shader, std::span<const ReadLists::PickedEntry> entries) {
    const auto [begin, end] = shard.held.equal_range(hash);
    for (auto at = begin; at != end; ++at) {
        if (at->second->shader == shader && std::ranges::equal(at->second->entries, entries)) return at->second.get();
    }
    return nullptr;
}

PickedTable PickedTables::Find(std::uint64_t shader, std::span<const ReadLists::PickedEntry> entries, std::uint64_t frame) {
    sweep(frame);
    const auto hash = hashOf(shader, entries);
    const auto& shard = shards[static_cast<std::size_t>(hash % Shards)];
    std::shared_lock lock(shard.mutex);
    auto* const held = find(shard, hash, shader, entries);
    if (held == nullptr) return {};
    if (held->used.load(std::memory_order_relaxed) != frame) held->used.store(frame, std::memory_order_relaxed);
    return held->table;
}

void PickedTables::Keep(std::uint64_t shader, std::span<const ReadLists::PickedEntry> entries, PickedTable table, std::uint64_t frame) {
    const auto hash = hashOf(shader, entries);
    auto made = std::make_unique<Held>();
    made->shader = shader;
    made->entries.assign(entries.begin(), entries.end());
    made->table = std::move(table);
    made->used.store(frame, std::memory_order_relaxed);
    auto& shard = shards[static_cast<std::size_t>(hash % Shards)];
    std::lock_guard lock(shard.mutex);
    if (find(shard, hash, shader, entries) == nullptr) shard.held.emplace(hash, std::move(made));
}

void PickedTables::Clear() {
    for (auto& shard : shards) {
        std::lock_guard lock(shard.mutex);
        shard.held.clear();
    }
}

std::size_t PickedTables::Size() const {
    std::size_t count = 0;
    for (const auto& shard : shards) {
        std::shared_lock lock(shard.mutex);
        count += shard.held.size();
    }
    return count;
}

void PickedTables::sweep(std::uint64_t frame) {
    auto last = swept.load(std::memory_order_relaxed);
    if (last == frame || !swept.compare_exchange_strong(last, frame, std::memory_order_relaxed)) return;
    auto& shard = shards[static_cast<std::size_t>(frame % Shards)];
    std::vector<std::unique_ptr<Held>> dropped;
    std::lock_guard lock(shard.mutex);
    for (auto at = shard.held.begin(); at != shard.held.end();) {
        if (at->second->used.load(std::memory_order_relaxed) + IdleFrames >= frame) {
            ++at;
            continue;
        }
        dropped.push_back(std::move(at->second));
        at = shard.held.erase(at);
    }
}

}
