#include "prx/libSceAgcDriver/Unified/src/SurfaceTable/Shared.hpp"

namespace AgcDriver::Unified::Images {

Occupancy::Occupancy() : bits(new std::atomic<std::uint64_t>[Words]()), chunks(Chunks) {}

std::uint32_t& Occupancy::heldIn(std::uint64_t block) {
    if (block >= OccupancyFlatBlocks) return highCounts[block];
    auto& chunk = chunks[static_cast<std::size_t>(block / ChunkBlocks)];
    if (chunk == nullptr) chunk = std::make_unique<std::uint32_t[]>(ChunkBlocks);
    return chunk[static_cast<std::size_t>(block % ChunkBlocks)];
}

void Occupancy::set(std::uint64_t block, bool on) {
    if (block < OccupancyFlatBlocks) {
        const auto mask = std::uint64_t{1} << (block % 64u);
        if (on) bits[static_cast<std::size_t>(block / 64u)].fetch_or(mask, std::memory_order_release);
        else bits[static_cast<std::size_t>(block / 64u)].fetch_and(~mask, std::memory_order_release);
        return;
    }
    std::lock_guard lock(highMutex);
    if (on) high[block] = 1u;
    else high.erase(block);
    highCount.store(high.size(), std::memory_order_release);
}

void Occupancy::Add(std::uint64_t address, std::uint64_t bytes) {
    if (bytes == 0u) return;
    const auto first = address / OccupancyBlockBytes;
    const auto last = (address + bytes - 1u) / OccupancyBlockBytes;
    std::uint64_t added = 0u;
    std::size_t pendingWord = 0u;
    std::uint64_t pendingMask = 0u;
    for (auto block = first; block <= last; ++block) {
        if (heldIn(block)++ != 0u) continue;
        ++added;
        if (block < OccupancyFlatBlocks) {
            const auto word = static_cast<std::size_t>(block / 64u);
            const auto bit = std::uint64_t{1} << (block % 64u);
            if (pendingMask != 0u && word != pendingWord) {
                bits[pendingWord].fetch_or(pendingMask, std::memory_order_release);
                pendingMask = 0u;
            }
            pendingWord = word;
            pendingMask |= bit;
        } else {
            set(block, true);
        }
    }
    if (pendingMask != 0u) bits[pendingWord].fetch_or(pendingMask, std::memory_order_release);
    if (added != 0u) blocks.fetch_add(added, std::memory_order_relaxed);
}

void Occupancy::Remove(std::uint64_t address, std::uint64_t bytes) {
    if (bytes == 0u) return;
    const auto first = address / OccupancyBlockBytes;
    const auto last = (address + bytes - 1u) / OccupancyBlockBytes;
    std::uint64_t removed = 0u;
    std::size_t pendingWord = 0u;
    std::uint64_t pendingMask = 0u;
    for (auto block = first; block <= last; ++block) {
        auto& held = heldIn(block);
        if (held == 0u) {
            if (block >= OccupancyFlatBlocks) highCounts.erase(block);
            continue;
        }
        if (--held != 0u) continue;
        if (block >= OccupancyFlatBlocks) highCounts.erase(block);
        ++removed;
        if (block < OccupancyFlatBlocks) {
            const auto word = static_cast<std::size_t>(block / 64u);
            const auto bit = std::uint64_t{1} << (block % 64u);
            if (pendingMask != 0u && word != pendingWord) {
                bits[pendingWord].fetch_and(~pendingMask, std::memory_order_release);
                pendingMask = 0u;
            }
            pendingWord = word;
            pendingMask |= bit;
        } else {
            set(block, false);
        }
    }
    if (pendingMask != 0u) bits[pendingWord].fetch_and(~pendingMask, std::memory_order_release);
    if (removed != 0u) blocks.fetch_sub(removed, std::memory_order_relaxed);
}

bool Occupancy::Occupied(std::uint64_t address, std::uint64_t bytes) const {
    if (bytes == 0u || blocks.load(std::memory_order_relaxed) == 0u) return false;
    const auto first = address / OccupancyBlockBytes;
    const auto last = address + bytes - 1u < address ? ~std::uint64_t{0} / OccupancyBlockBytes : (address + bytes - 1u) / OccupancyBlockBytes;
    auto block = first;
    while (block <= last && block < OccupancyFlatBlocks) {
        const auto word = bits[static_cast<std::size_t>(block / 64u)].load(std::memory_order_acquire);
        const auto from = block % 64u;
        const auto span = std::min<std::uint64_t>(64u - from, last - block + 1u);
        const auto mask = (span == 64u ? ~std::uint64_t{0} : ((std::uint64_t{1} << span) - 1u)) << from;
        if ((word & mask) != 0u) return true;
        block += span;
    }
    if (block > last || highCount.load(std::memory_order_acquire) == 0u) return false;
    std::lock_guard lock(highMutex);
    if (last - block >= high.size()) {
        for (const auto& [held, count] : high) {
            if (held >= block && held <= last) return true;
        }
        return false;
    }
    for (; block <= last; ++block) {
        if (high.contains(block)) return true;
    }
    return false;
}

}
