#include "prx/libSceAgcDriver/Unified/src/SurfaceTable/Shared.hpp"

namespace AgcDriver::Unified::Images {

namespace {

struct SurfaceTableRegistry {
    std::mutex mutex;
    std::vector<SurfaceTable*> tables;
};

SurfaceTableRegistry& surfaceTableRegistry() {
    static auto* registry = new SurfaceTableRegistry;
    return *registry;
}

std::uint64_t reclaimAllSurfaceTables(std::uint64_t bytes) {
    if (bytes == 0u) return 0u;
    auto& registry = surfaceTableRegistry();
    std::unique_lock lock(registry.mutex, std::try_to_lock);
    if (!lock.owns_lock()) return 0u;
    std::uint64_t reclaimed = 0;
    for (SurfaceTable* table : registry.tables) {
        if (reclaimed >= bytes) break;
        reclaimed += table->Reclaim(bytes - reclaimed);
    }
    return reclaimed + ReleaseAllSpares();
}

}

SurfaceTable::SurfaceTable(SurfaceDevice& device, const Events::ChangeLog& shared, const Events::ChangeLog& gpuWrites, std::uint64_t budgetBytes) : device(device), shared(shared), gpuWrites(gpuWrites), budget(budgetBytes) {
    auto& registry = surfaceTableRegistry();
    std::lock_guard lock(registry.mutex);
    registry.tables.push_back(this);
    Graphics::SetExternalTextureCacheReclaimer(reclaimAllSurfaceTables);
}

SurfaceTable::~SurfaceTable() {
    auto& registry = surfaceTableRegistry();
    std::lock_guard lock(registry.mutex);
    std::erase(registry.tables, this);
}

std::uint64_t SurfaceTable::Reclaim(std::uint64_t bytes) {
    if (bytes == 0u) return 0u;
    std::unique_lock lock(mutex, std::try_to_lock);
    if (!lock.owns_lock()) return 0u;
    return reclaimLocked(bytes);
}

std::uint64_t SurfaceTable::Relieve(std::uint64_t bytes, bool takesRecent, std::chrono::steady_clock::time_point now) {
    if (bytes == 0u) return 0u;
    std::unique_lock lock(mutex, std::try_to_lock);
    if (!lock.owns_lock()) return 0u;
    markUse(now);
    return reclaimLocked(bytes, true, takesRecent ? std::numeric_limits<std::uint64_t>::max() : useMarkBefore(now - RecentImageTime));
}

void SurfaceTable::evictEntryLocked(const SurfaceKey& key, const std::shared_ptr<Surface>& surface) {
    watchLife("evicted", *surface);
    keepRegistrationLocked(*surface);
    surface->retired = true;
    static_cast<void>(surface->ReleaseSlotOwner());
    RaiseGeneration(*surface);
    retiredSurfaces.push_back(surface);
    const auto serial = retirements.fetch_add(1, std::memory_order_release) + 1u;
    retiredLog.emplace_back(serial, surface.get());
    if (retiredLog.size() > RetiredLogEntries) retiredLog.pop_front();
    dropStale(*surface);
    unindexSurface(*surface);
    heldBytes -= key.bytes;
    counts.evicted++;
}

void SurfaceTable::evict() {
    std::vector<std::pair<std::uint64_t, SurfaceKey>> order;
    order.reserve(surfaces.size());
    for (const auto& [key, surface] : surfaces) order.emplace_back(surface->used, key);
    std::ranges::sort(order, {}, &std::pair<std::uint64_t, SurfaceKey>::first);
    const auto target = budget - budget / 8u;
    for (const auto& [used, key] : order) {
        if (heldBytes <= target || surfaces.size() <= 1u) break;
        const auto found = surfaces.find(key);
        if (found == surfaces.end()) continue;
        if (found->second->gpuNewer || found->second->refreshing ||
            (found->second->device != nullptr && found->second->device.use_count() > 1)) {
            counts.evictionsKept++;
            continue;
        }
        evictEntryLocked(key, found->second);
        evictedHold.push_back(std::move(found->second));
        hasEvicted.store(true, std::memory_order_release);
        surfaces.erase(found);
    }
    evictRetryBytes = heldBytes > target ? std::max(budget, heldBytes) + (std::uint64_t{128} << 20u) : 0u;
}

std::vector<std::shared_ptr<Surface>> SurfaceTable::TakeEvicted() {
    std::lock_guard lock(mutex);
    std::vector<std::shared_ptr<Surface>> taken;
    taken.swap(evictedHold);
    hasEvicted.store(false, std::memory_order_release);
    return taken;
}

std::uint64_t SurfaceTable::reclaimLocked(std::uint64_t bytes, bool untilCompleted, std::uint64_t usedBefore) {
    std::uint64_t reclaimed = 0;
    for (auto it = parked.begin(); it != parked.end() && reclaimed < bytes;) {
        if (it->device.use_count() == 1 && it->parkedAt < usedBefore) {
            reclaimed += it->key.bytes;
            counts.releasedForMemory++;
            it = eraseParkedLocked(it);
        } else {
            ++it;
        }
    }
    if (reclaimed < bytes) reclaimed += reclaimSurfacesLocked(bytes - reclaimed, untilCompleted, usedBefore);
    if (budget != 0u && heldBytes <= budget - budget / 8u) evictRetryBytes = 0u;
    return reclaimed;
}

std::uint64_t SurfaceTable::reclaimSurfacesLocked(std::uint64_t bytes, bool untilCompleted, std::uint64_t usedBefore) {
    if (surfaces.size() <= 1u) return 0u;
    std::uint64_t reclaimed = 0;
    std::vector<std::pair<std::uint64_t, SurfaceKey>> order;
    for (const auto& [key, surface] : surfaces) {
        if (surface->used < usedBefore && !surface->gpuNewer && !surface->refreshing && surface->state == State::Ready && surface->device != nullptr && surface->device.use_count() == 1) {
            order.emplace_back(surface->used, key);
        }
    }
    std::ranges::sort(order, {}, &std::pair<std::uint64_t, SurfaceKey>::first);
    for (const auto& [used, key] : order) {
        if (reclaimed >= bytes || surfaces.size() <= 1u) break;
        const auto found = surfaces.find(key);
        if (found == surfaces.end()) continue;
        evictEntryLocked(key, found->second);
        if (untilCompleted) {
            evictedHold.push_back(std::move(found->second));
            hasEvicted.store(true, std::memory_order_release);
        }
        surfaces.erase(found);
        reclaimed += key.bytes;
    }
    return reclaimed;
}

std::uint64_t SurfaceTable::RelieveIdle(std::uint64_t bytes, std::chrono::steady_clock::time_point now) {
    std::unique_lock lock(mutex, std::try_to_lock);
    if (!lock.owns_lock()) return 0u;
    return relieveIdleLocked(bytes, now);
}

std::uint64_t SurfaceTable::relieveIdleLocked(std::uint64_t bytes, std::chrono::steady_clock::time_point now) {
    markUse(now);
    if (bytes == 0u) return 0u;
    const auto recent = useMarkBefore(now - RecentImageTime);
    std::uint64_t reclaimed = 0;
    for (auto it = parked.begin(); it != parked.end() && parkedBytes > ParkedUnderPressureBytes;) {
        if (it->device.use_count() != 1 || it->parkedAt >= recent) {
            ++it;
            continue;
        }
        reclaimed += it->key.bytes;
        counts.releasedForMemory++;
        it = eraseParkedLocked(it);
    }
    return reclaimed + reclaimSurfacesLocked(bytes, true, useMarkBefore(now - IdleImageTime));
}

void SurfaceTable::markUse(std::chrono::steady_clock::time_point now) {
    if (useMarks.empty() || now - useMarks.back().first >= UseMarkInterval) useMarks.emplace_back(now, clock + 1u);
    while (useMarks.size() > 1u && now - useMarks[1].first >= IdleImageTime) useMarks.pop_front();
}

std::uint64_t SurfaceTable::useMarkBefore(std::chrono::steady_clock::time_point time) const {
    const auto after = std::upper_bound(useMarks.begin(), useMarks.end(), time, [](std::chrono::steady_clock::time_point value, const auto& mark) { return value < mark.first; });
    return after == useMarks.begin() ? 0u : std::prev(after)->second;
}

void SurfaceTable::relievePendingLocked() {
    if (const auto idle = TakeIdleReliefBytes(); idle != 0u) relieveIdleLocked(idle, std::chrono::steady_clock::now());
    if (const auto relief = TakePressureRelief(); relief.bytes != 0u) {
        const auto now = std::chrono::steady_clock::now();
        markUse(now);
        reclaimLocked(relief.bytes, true, relief.takesRecent ? std::numeric_limits<std::uint64_t>::max() : useMarkBefore(now - RecentImageTime));
    }
}

void SurfaceTable::queueWorkLocked(const std::shared_ptr<Surface>& surface) {
    if (surface->queued) return;
    surface->queued = true;
    work.push_back(surface);
    hasWork.store(true, std::memory_order_release);
}

std::vector<std::shared_ptr<Surface>> SurfaceTable::TakeWork() {
    std::lock_guard lock(mutex);
    std::vector<std::shared_ptr<Surface>> taken;
    taken.swap(work);
    for (const auto& surface : taken) surface->queued = false;
    hasWork.store(false, std::memory_order_release);
    std::erase_if(taken, [](const std::shared_ptr<Surface>& surface) { return surface->retired || surface->gpuNewer; });
    return taken;
}

void SurfaceTable::MarkReady(Surface& surface, std::uint64_t stamp, std::uint64_t imageStamp) {
    std::lock_guard lock(mutex);
    surface.state = State::Ready;
    surface.refreshing = false;
    surface.stamp = stamp;
    surface.imageStamp = imageStamp;
    surface.lastWriter = 0;
    surface.rawWritten = false;
    watchLife("filled from memory", surface);
    counts.detiled++;
}

}
