#include "prx/libSceAgcDriver/Unified/src/SurfaceTable/Shared.hpp"

namespace AgcDriver::Unified::Images {

void SurfaceTable::NoteRefused(std::string_view reason) {
    std::lock_guard lock(mutex);
    refusedImages++;
    const auto found = std::ranges::find(refusals, reason, &std::pair<std::string, std::uint64_t>::first);
    if (found != refusals.end()) found->second++;
    else if (refusals.size() < 16u) refusals.emplace_back(std::string(reason), 1u);
}

bool SurfaceTable::RetiredSince(std::uint64_t& cursor, std::vector<const Surface*>& out) const {
    std::lock_guard lock(mutex);
    const auto latest = retirements.load(std::memory_order_acquire);
    if (cursor >= latest) return true;
    if (retiredLog.empty() || retiredLog.front().first > cursor + 1u) {
        cursor = latest;
        return false;
    }
    const auto from = std::partition_point(retiredLog.begin(), retiredLog.end(), [&](const auto& entry) { return entry.first <= cursor; });
    for (auto entry = from; entry != retiredLog.end(); ++entry) out.push_back(entry->second);
    cursor = latest;
    return true;
}

void SurfaceTable::noteCreatedLocked(const SurfaceKey& shape) {
    createdLog.emplace_back(creations.fetch_add(1, std::memory_order_release) + 1u, shape);
    if (createdLog.size() > RetiredLogEntries) createdLog.pop_front();
}

bool SurfaceTable::CreatedSince(std::uint64_t& cursor, std::vector<SurfaceKey>& shapes) const {
    std::lock_guard lock(mutex);
    const auto latest = creations.load(std::memory_order_acquire);
    if (cursor >= latest) return true;
    if (createdLog.empty() || createdLog.front().first > cursor + 1u) {
        cursor = latest;
        return false;
    }
    const auto from = std::partition_point(createdLog.begin(), createdLog.end(), [&](const auto& entry) { return entry.first <= cursor; });
    for (auto entry = from; entry != createdLog.end(); ++entry) shapes.push_back(entry->second);
    cursor = latest;
    return true;
}

void SurfaceTable::Retire(const std::shared_ptr<Surface>& surface, const char* why) {
    std::uint64_t clearAddress = 0;
    std::uint64_t clearBytes = 0;
    {
    std::lock_guard lock(mutex);
    if (surface == nullptr || surface->retired) return;
    clearAddress = surface->key.address;
    clearBytes = surface->key.bytes;
    watchLife("retired", *surface, why);
    keepRegistrationLocked(*surface);
    surface->retired = true;
    surface->gpuNewer = false;
    static_cast<void>(surface->ReleaseSlotOwner());
    RaiseGeneration(*surface);
    if (recentlyRetired.size() >= 8192u) {
        recentlyRetired.clear();
    }
    recentlyRetired[surface->key] = surface->device;
    retiredSurfaces.push_back(surface);
    const auto serial = retirements.fetch_add(1, std::memory_order_release) + 1u;
    retiredLog.emplace_back(serial, surface.get());
    if (retiredLog.size() > RetiredLogEntries) retiredLog.pop_front();
    if (surface->device != nullptr) parkLocked(surface->key, surface->device);
    dropStale(*surface);
    const auto found = surfaces.find(surface->key);
    if (found != surfaces.end() && found->second == surface) {
        unindexSurface(*surface);
        heldBytes -= surface->key.bytes;
        if (budget != 0u && heldBytes <= budget - budget / 8u) evictRetryBytes = 0u;
        surfaces.erase(found);
    }
    if (!newer.empty() && std::erase_if(newer, [&](const std::shared_ptr<Surface>& other) { return other == surface; }) != 0u) {
        newerFlatDirty = true;
        newerFilter.InvalidateLocked();
        newerCount.store(newer.size(), std::memory_order_release);
    }
    counts.retired++;
    }
    if (clearBytes != 0u && clearBytes <= (256ull << 10u)) MemoryCore::Get().ClearWhole(clearAddress, clearBytes);
}

std::shared_ptr<Surface> SurfaceTable::Seed(const std::shared_ptr<Surface>& surface) {
    std::lock_guard lock(mutex);
    if (surface == nullptr || surface->seeded) return surface;
    surface->seeded = true;
    noteCreatedLocked(surface->key);
    if (surface->gpuNewer) {
        newerFlatDirty = true;
        newerFilter.InvalidateLocked();
    }
    RaiseGeneration(*surface);
    if (surface->state == State::Ready && !surface->gpuNewer && !surface->mirrorStale && shared.ChangedSincePrecise(surface->key.address, surface->key.bytes, surface->stamp, OwnerOf(*surface))) {
        watchLife("memory changed before its first use", *surface);
        surface->state = State::Pending;
        surface->refreshing = true;
        counts.stale++;
    }
    if (surface->state == State::Pending && !surface->gpuNewer) {
        work.push_back(surface);
        hasWork.store(true, std::memory_order_release);
    }
    return surface;
}

std::string SurfaceTable::OwnersLine() const {
    std::lock_guard lock(mutex);
    std::string line = "image records: " + std::to_string(surfaces.size()) + " holding " + std::to_string(heldBytes >> 20u) + " MiB; images the records refused " + std::to_string(refusedImages);
    for (const auto& [reason, count] : refusals) line += " [" + reason + " " + std::to_string(count) + "]";
    return line;
}

TableCounts SurfaceTable::TakeCounts() {
    std::lock_guard lock(mutex);
    const auto taken = counts;
    counts = {};
    return taken;
}

std::size_t SurfaceTable::Size() const {
    std::lock_guard lock(mutex);
    return surfaces.size();
}

std::uint64_t SurfaceTable::HeldBytes() const {
    std::lock_guard lock(mutex);
    return heldBytes;
}

std::uint64_t SurfaceTable::ParkedMemory() const {
    std::lock_guard lock(mutex);
    return parkedBytes;
}

void SetMemoryReliefHook(MemoryReliefHook hook) {
    memoryReliefHook.store(hook, std::memory_order_release);
}

std::uint64_t SurfaceTable::UseClock() const {
    std::lock_guard lock(mutex);
    return clock;
}

std::uint64_t SurfaceTable::IdleBytes(std::uint64_t since) const {
    std::lock_guard lock(mutex);
    std::uint64_t bytes = 0;
    for (const auto& [key, surface] : surfaces) {
        if (surface->used < since) bytes += surface->key.bytes;
    }
    return bytes;
}

}
