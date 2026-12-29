#include "prx/libSceAgcDriver/Unified/src/SurfaceTable/Shared.hpp"

namespace AgcDriver::Unified::Images {

namespace {

constexpr std::size_t ParkedHeldRecords = 2048;

constexpr std::size_t ParkedRecordLimit = 1024;

}

std::uint64_t SurfaceTable::parkedByteBudget() const {
    if (budget == 0u) return std::uint64_t{768} << 20u;
    return std::clamp<std::uint64_t>(budget / 8u, std::uint64_t{256} << 20u, std::uint64_t{768} << 20u);
}

SurfaceTable::ParkedList::iterator SurfaceTable::eraseParkedLocked(ParkedList::iterator it) {
    if (const auto bucket = parkedByShape.find(shapeOf(it->key)); bucket != parkedByShape.end()) {
        auto& list = bucket->second;
        for (std::size_t i = 0; i < list.size(); ++i) {
            if (list[i] != it) continue;
            list[i] = list.back();
            list.pop_back();
            break;
        }
        if (list.empty()) parkedByShape.erase(bucket);
    }
    parkedBytes -= it->key.bytes;
    return parked.erase(it);
}

void SurfaceTable::parkLocked(const SurfaceKey& key, std::shared_ptr<DeviceSurface> parkedDevice) {
    const auto it = parked.emplace(parked.end(), ParkedEntry{key, std::move(parkedDevice), clock});
    parkedByShape[shapeOf(key)].push_back(it);
    parkedBytes += key.bytes;
    const auto byteLimit = parkedByteBudget();
    if (parked.size() <= ParkedRecordLimit && parkedBytes <= byteLimit) {
        parkedRetiresSinceTrim = 0;
        return;
    }
    if (ParkedRecordLimit != 0u && parked.size() <= ParkedHeldRecords && parkedBytes <= byteLimit + (byteLimit >> 2u) && ++parkedRetiresSinceTrim < 16u) return;
    parkedRetiresSinceTrim = 0;
    std::uint64_t freeBytes = 0;
    std::size_t freeRecords = 0;
    for (const auto& entry : parked) {
        if (entry.device.use_count() != 1) continue;
        freeBytes += entry.key.bytes;
        ++freeRecords;
    }
    for (auto at = parked.begin(); at != parked.end() && (freeRecords > ParkedRecordLimit || freeBytes > byteLimit || parked.size() > ParkedHeldRecords);) {
        const bool isFree = at->device.use_count() == 1;
        if (!isFree && parked.size() <= ParkedHeldRecords) {
            ++at;
            continue;
        }
        if (isFree) {
            freeBytes -= at->key.bytes;
            --freeRecords;
        }
        at = eraseParkedLocked(at);
    }
}

std::shared_ptr<DeviceSurface> SurfaceTable::takeParked(const SurfaceKey& key, const Graphics::GuestTextureResource& resource, bool requireStorage) {
    std::lock_guard lock(mutex);
    const auto bucket = parkedByShape.find(shapeOf(key));
    if (bucket == parkedByShape.end()) return nullptr;
    const auto take = [&](ParkedList::iterator it) {
        auto revived = std::move(it->device);
        static_cast<void>(eraseParkedLocked(it));
        revived->Recycle();
        counts.revived++;
        return revived;
    };
    const auto free = [&](const auto& candidate) { return candidate.use_count() == 1; };
    auto sameKeyShape = parked.end();
    auto shapeMatch = parked.end();
    for (const auto it : bucket->second) {
        if (!free(it->device) || !it->device->MatchesUsage(requireStorage)) continue;
        if (it->key == key) {
            if (it->device->Matches(resource)) return take(it);
            if (sameKeyShape == parked.end() && it->device->MatchesShape(resource)) sameKeyShape = it;
        } else if (shapeMatch == parked.end() && it->device->MatchesShape(resource)) {
            shapeMatch = it;
        }
    }
    if (sameKeyShape != parked.end()) {
        sameKeyShape->device->Rebase(resource);
        return take(sameKeyShape);
    }
    if (shapeMatch != parked.end()) {
        shapeMatch->device->Rebase(resource);
        counts.revivedElsewhere++;
        return take(shapeMatch);
    }
    return nullptr;
}

}
