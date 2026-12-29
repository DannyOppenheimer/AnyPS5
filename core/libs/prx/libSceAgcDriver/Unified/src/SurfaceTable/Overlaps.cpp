#include "prx/libSceAgcDriver/Unified/src/SurfaceTable/Shared.hpp"

namespace AgcDriver::Unified::Images {

bool SurfaceTable::OccupiedIn(std::span<const std::pair<std::uint64_t, std::uint64_t>> ranges) const {
    return std::ranges::any_of(ranges, [&](const auto& range) { return occupancy.Occupied(range.first, range.second); });
}

void SurfaceTable::NoteStorageShape(const SurfaceKey& key) {
    if (key.samples > 1u) return;
    std::lock_guard lock(storageShapesMutex);
    if (storageShapes.size() >= 65536u) storageShapes.clear();
    storageShapes.insert(storageShapeKeyOf(key));
    storageShapeCount.store(storageShapes.size(), std::memory_order_release);
}

bool SurfaceTable::NeedsStorageShape(const SurfaceKey& key) const {
    if (key.samples > 1u) return false;
    if (storageShapeCount.load(std::memory_order_acquire) == 0u) return false;
    std::shared_lock lock(storageShapesMutex);
    return storageShapes.contains(storageShapeKeyOf(key));
}

void SurfaceTable::ClearStorageShapes() {
    std::lock_guard lock(storageShapesMutex);
    storageShapes.clear();
    storageShapeCount.store(0u, std::memory_order_release);
}

void SurfaceTable::indexSurface(const std::shared_ptr<Surface>& surface) {
    shared.Watch(surface->key.address, surface->key.bytes);
    occupancy.Add(surface->key.address, surface->key.bytes);
    if (surface->key.bytes == 0u) return;
    const auto firstBucket = surface->key.address >> AddressBucketShift;
    const auto lastBucket = (surface->key.address + surface->key.bytes - 1u) >> AddressBucketShift;
    if (surface->key.bytes > IndexedSurfaceBytes || (lastBucket - firstBucket + 1u) > AddressBucketSpanLimit) {
        large.push_back(surface);
        return;
    }
    for (auto b = firstBucket; b <= lastBucket; ++b) addressBuckets[b].push_back(surface);
}

void SurfaceTable::unindexSurface(const Surface& surface) {
    occupancy.Remove(surface.key.address, surface.key.bytes);
    std::erase_if(large, [&](const std::shared_ptr<Surface>& held) { return held.get() == &surface; });
    if (surface.key.bytes != 0u && surface.key.bytes <= IndexedSurfaceBytes) {
        const auto firstBucket = surface.key.address >> AddressBucketShift;
        const auto lastBucket = (surface.key.address + surface.key.bytes - 1u) >> AddressBucketShift;
        if ((lastBucket - firstBucket + 1u) <= AddressBucketSpanLimit) {
            for (auto b = firstBucket; b <= lastBucket; ++b) {
                const auto it = addressBuckets.find(b);
                if (it == addressBuckets.end()) continue;
                auto& bucket = it->second;
                for (std::size_t i = 0; i < bucket.size(); ++i) {
                    if (bucket[i].get() != &surface) continue;
                    bucket[i] = std::move(bucket.back());
                    bucket.pop_back();
                    break;
                }
                if (bucket.empty()) addressBuckets.erase(it);
            }
        }
    }
    Events::Images().Note(surface.key.address, surface.key.bytes, Events::ImageSetOwner);
}

void SurfaceTable::OverlappingInto(std::uint64_t address, std::uint64_t bytes, std::vector<std::shared_ptr<Surface>>& out) const {
    out.clear();
    std::lock_guard lock(mutex);
    static_cast<void>(visitOverlapping(address, bytes, [&](const std::shared_ptr<Surface>& surface) {
        out.push_back(surface);
        return false;
    }));
}

std::vector<std::shared_ptr<Surface>> SurfaceTable::Overlapping(std::uint64_t address, std::uint64_t bytes) const {
    std::vector<std::shared_ptr<Surface>> overlapping;
    OverlappingInto(address, bytes, overlapping);
    return overlapping;
}

bool SurfaceTable::Holds(std::uint64_t address, std::uint64_t bytes) const {
    std::lock_guard lock(mutex);
    return visitOverlapping(address, bytes, [](const std::shared_ptr<Surface>&) { return true; });
}

bool SurfaceTable::HoldsSeededBacking(const SurfaceKey& key) const {
    std::lock_guard lock(mutex);
    return visitOverlapping(key.address, key.bytes, [&](const std::shared_ptr<Surface>& surface) { return surface->seeded && !surface->retired && SameBacking(surface->key, key); });
}

}
