#include "prx/libSceAgcDriver/Unified/src/SurfaceTable/Shared.hpp"

namespace AgcDriver::Unified::Images {

void SurfaceTable::noteRecreated(const SurfaceKey& key, const std::shared_ptr<DeviceSurface>& created) {
    const auto retiredBefore = recentlyRetired.find(key);
    if (retiredBefore == recentlyRetired.end()) return;
    counts.recreatedSameKey++;
    const bool sameDevice = [&] {
        const auto previous = retiredBefore->second.lock();
        return previous != nullptr && previous == created;
    }();
    if (sameDevice) counts.recreatedSameDevice++;
    recentlyRetired.erase(retiredBefore);
    return;
}

std::shared_ptr<Surface> SurfaceTable::Create(const SurfaceKey& key, std::span<const std::uint32_t, 8> words, std::string& reason, bool requireStorage) {
    return createWith(key, [&](std::string& why) -> std::shared_ptr<DeviceSurface> {
        const bool needStorage = requireStorage || NeedsStorageShape(key);
        const auto decoded = Graphics::TryDecodeTextureResource(words);
        if (decoded.rejection == nullptr) {
            if (auto revived = takeParked(key, decoded.resource, needStorage)) return revived;
        }
        return needStorage ? device.CreateStorage(key, words, why) : device.Create(key, words, why);
    }, reason);
}

std::shared_ptr<Surface> SurfaceTable::CreateResource(const SurfaceKey& key, const Graphics::GuestTextureResource& resource, std::string& reason, bool requireStorage) {
    return createWith(key, [&](std::string& why) -> std::shared_ptr<DeviceSurface> {
        const bool needStorage = requireStorage || NeedsStorageShape(key);
        if (auto revived = takeParked(key, resource, needStorage)) return revived;
        return device.CreateFromResourceWithUsage(key, resource, needStorage, why);
    }, reason);
}

template<typename TCreate>
std::shared_ptr<Surface> SurfaceTable::createWith(const SurfaceKey& key, TCreate&& create, std::string& reason) {
    std::unique_lock lock(mutex);
    if (const auto found = surfaces.find(key); found != surfaces.end()) {
        found->second->used = ++clock;
        return found->second;
    }
    lock.unlock();
    auto created = create(reason);
    if (created == nullptr && reason.find("result -2") != std::string::npos) {
        if (const auto hook = memoryReliefHook.load(std::memory_order_acquire); hook != nullptr) hook();
        std::vector<std::shared_ptr<DeviceSurface>> released;
        lock.lock();
        for (auto it = parked.begin(); it != parked.end();) {
            if (it->device.use_count() != 1) {
                ++it;
                continue;
            }
            released.push_back(std::move(it->device));
            it = eraseParkedLocked(it);
        }
        counts.releasedForMemory += released.size();
        lock.unlock();
        if (!released.empty()) {
            released.clear();
            reason.clear();
            created = create(reason);
            if (created != nullptr) {
                lock.lock();
                counts.retriedAfterRelease++;
                lock.unlock();
            }
        }
    }
    lock.lock();
    if (const auto raced = surfaces.find(key); raced != surfaces.end()) {
        raced->second->used = ++clock;
        return raced->second;
    }
    if (created == nullptr) {
        counts.refused++;
        return nullptr;
    }
    noteRecreated(key, created);
    auto surface = std::make_shared<Surface>();
    surface->key = key;
    surface->device = std::move(created);
    surface->used = ++clock;
    surface->generation = NextGeneration();
    surface->born = clock;
    restoreRegistrationLocked(surface);
    surfaces.emplace(key, surface);
    indexSurface(surface);
    heldBytes += key.bytes;
    watchLife("created", *surface);
    counts.created++;
    noteCreatedLocked(key.address);
    if (budget != 0u && heldBytes > budget && heldBytes >= evictRetryBytes) evict();
    relievePendingLocked();
    return surface;
}

}
