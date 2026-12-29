#include "prx/libSceAgcDriver/Unified/src/SurfaceTable/Shared.hpp"

namespace AgcDriver::Unified::Images {

std::optional<Found> SurfaceTable::Find(const SurfaceKey& key, std::span<const std::uint32_t, 8> words, std::string& reason) {
    return findWith(key, [&](std::string& why) -> std::shared_ptr<DeviceSurface> {
        const bool needStorage = NeedsStorageShape(key);
        const auto decoded = Graphics::TryDecodeTextureResource(words);
        if (decoded.rejection == nullptr) {
            if (auto revived = takeParked(key, decoded.resource, needStorage)) return revived;
        }
        return needStorage ? device.CreateStorage(key, words, why) : device.Create(key, words, why);
    }, reason);
}

std::optional<Found> SurfaceTable::FindFromResource(const SurfaceKey& key, const Graphics::GuestTextureResource& resource, std::string& reason) {
    return findWith(key, [&](std::string& why) -> std::shared_ptr<DeviceSurface> {
        const bool needStorage = NeedsStorageShape(key);
        if (auto revived = takeParked(key, resource, true)) return revived;
        return needStorage ? device.CreateFromResourceWithUsage(key, resource, true, why) : device.CreateFromResource(key, resource, why);
    }, reason);
}

template<typename TCreate>
std::optional<Found> SurfaceTable::findWith(const SurfaceKey& key, TCreate&& create, std::string& reason) {
    std::unique_lock lock(mutex);
    counts.lookups++;
    const auto found = surfaces.find(key);
    if (!newer.empty() && (found == surfaces.end() || !found->second->gpuNewer)) {
        if (std::erase_if(newer, [](const std::shared_ptr<Surface>& surface) { return !surface->gpuNewer || surface->retired; }) != 0u) {
            newerFlatDirty = true;
            newerFilter.InvalidateLocked();
            newerCount.store(newer.size(), std::memory_order_release);
        }
        for (auto& other : newer) {
            const auto& otherKey = other->key;
            if (otherKey == key || !SameBacking(otherKey, key)) continue;
            const auto otherOwner = OwnerOf(*other);
            if (gpuWrites.ChangedSince(key.address, key.bytes, other->imageStamp, otherOwner) || shared.ChangedSince(key.address, key.bytes, other->stamp, otherOwner)) break;
            other->used = ++clock;
            counts.ready++;
            return Found{other, true};
        }
    }
    const auto owner = found != surfaces.end() ? OwnerOf(*found->second) : std::uintptr_t{0};
    const auto since = found != surfaces.end() && found->second->gpuNewer ? found->second->imageStamp : std::uint64_t{0};
    if (gpuWrites.ChangedSince(key.address, key.bytes, since, owner)) {
        if (found != surfaces.end() && watchesLife()) watchLife("lookup finds GPU writes over it", *found->second, changeOf(*found->second));
        counts.gpuWritten++;
        return Found{nullptr, false, true};
    }
    if (found != surfaces.end()) {
        auto& surface = found->second;
        surface->used = ++clock;
        if (surface->gpuNewer) {
            if (!shared.ChangedSince(key.address, key.bytes, surface->stamp, owner)) {
                counts.ownServed++;
                counts.ready++;
                return Found{surface, true};
            }
            if (watchesLife()) watchLife("lookup finds memory changed under a GPU-newer record", *surface, changeOf(*surface));
            counts.gpuWritten++;
            return Found{nullptr, false, true};
        }
        if (!surface->mirrorStale && surface->state == State::Ready && (shared.ChangedSince(key.address, key.bytes, surface->stamp, Events::ImageSetOwner) || gpuWrites.ChangedSince(key.address, key.bytes, surface->imageStamp))) {
            if (watchesLife()) watchLife("lookup refills from memory", *surface, changeOf(*surface));
            surface->state = State::Stale;
            work.push_back(surface);
            hasWork.store(true, std::memory_order_release);
            counts.stale++;
        }
        if (surface->state == State::Ready) counts.ready++;
        else counts.pending++;
        return Found{surface, surface->state == State::Ready};
    }
    lock.unlock();
    auto created = create(reason);
    lock.lock();
    if (const auto raced = surfaces.find(key); raced != surfaces.end()) {
        raced->second->used = ++clock;
        return Found{raced->second, raced->second->state == State::Ready};
    }
    if (created == nullptr) {
        counts.refused++;
        return std::nullopt;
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
    work.push_back(surface);
    hasWork.store(true, std::memory_order_release);
    watchLife("created for a lookup", *surface);
    counts.created++;
    counts.pending++;
    if (budget != 0u && heldBytes > budget && heldBytes >= evictRetryBytes) evict();
    relievePendingLocked();
    return Found{surface, false};
}

}
