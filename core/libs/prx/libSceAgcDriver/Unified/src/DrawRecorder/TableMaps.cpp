#include "prx/libSceAgcDriver/Unified/src/DrawRecorder/Recorder.hpp"

namespace AgcDriver::Unified::Record {

namespace {

constexpr std::uint64_t MapBudgetBytes = 256ull << 20u;

inline VkBuffer DrawRecorder::faultFor(const Context& context, std::uint64_t serial, std::uint64_t completed) {
    while (!faults.empty() && faults.front().serial <= completed && faults.front().serial != serial) {
        readFaults(faults.front().buffer->Bytes(), faults.front().serial, faults.front().Observed());
        spareFaults.push_back(std::move(faults.front().buffer));
        faults.pop_front();
    }
    if (!pendingTableStores.empty() && context.recorder != nullptr) landTableStores(*context.recorder);
    if (faults.empty() || faults.back().serial != serial) {
        std::shared_ptr<Graphics::Buffer> buffer;
        if (!spareFaults.empty()) {
            buffer = std::move(spareFaults.back());
            spareFaults.pop_back();
        } else {
            buffer = std::make_shared<Graphics::Buffer>(context, ShaderRecompiler::BdaAbi::FaultBufferBytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
            std::memset(buffer->Bytes().data(), 0, buffer->Bytes().size());
        }
        faults.push_back({std::move(buffer), serial});
    }
    if (ShaderRecompiler::LoopGuardLimit(false) != 0u && context.recorder != nullptr) watchLoops(*context.recorder, serial);
    return faults.back().buffer->Handle();
}

inline void DrawRecorder::retireMapId(std::uint64_t id) {
    if (id == 0u) return;
    const auto found = maps.find(id);
    if (found == maps.end()) return;
    if (id == lastMapId) {
        lastMapId = 0;
        lastMapHandle = VK_NULL_HANDLE;
        lastMapEntry = nullptr;
    }
    mapBytes -= found->second.buffer->Bytes().size();
    retiredMaps.push_back(std::move(found->second));
    maps.erase(found);
    totals.mapRetired++;
}

inline bool DrawRecorder::recycleMap(std::shared_ptr<Graphics::Buffer> buffer) {
    const auto bytes = buffer->Bytes();
    return Tables::Uploads::Get().Recycle({std::move(buffer), bytes});
}

inline std::shared_ptr<Graphics::Buffer> DrawRecorder::takeMap(const Context& context, std::size_t bytes) {
    if (auto spare = Tables::Uploads::Get().Spare(bytes)) return std::static_pointer_cast<Graphics::Buffer>(std::move(spare.owner));
    return makeMap(context, bytes);
}

inline std::shared_ptr<Graphics::Buffer> DrawRecorder::preparedMap(const Tables::Mirror& mirror) {
    const auto& held = mirror.source != nullptr ? *mirror.source : mirror;
    if (held.upload == nullptr || held.upload->Words() != held.map.size()) return nullptr;
    auto block = Tables::Uploads::Get().Take(*held.upload);
    if (!block) return nullptr;
    totals.mapsPrepared++;
    return std::static_pointer_cast<Graphics::Buffer>(std::move(block.owner));
}

inline bool DrawRecorder::drainRetiredMaps(std::uint64_t completed) {
    bool destroyedAny = false;
    for (std::size_t index = 0; index < retiredMaps.size();) {
        if (retiredMaps[index].serial > completed) {
            ++index;
            continue;
        }
        auto retired = std::move(retiredMaps[index]);
        retiredMaps[index] = std::move(retiredMaps.back());
        retiredMaps.pop_back();
        if (!recycleMap(std::move(retired.buffer))) destroyedAny = true;
    }
    return destroyedAny;
}

inline VkBuffer DrawRecorder::mapBuffer(const Context& context, const Tables::Mirror& mirror, std::uint64_t serial, std::uint64_t completed) {
    if (mirror.id != 0u && mirror.id == lastMapId && lastMapHandle != VK_NULL_HANDLE) {
        if (lastMapEntry != nullptr) {
            lastMapEntry->serial = serial;
            lastMapEntry->lastUse = ++mapUseClock;
        }
        totals.mapHits++;
        return lastMapHandle;
    }
    if (const auto found = maps.find(mirror.id); found != maps.end()) {
        found->second.serial = serial;
        found->second.lastUse = ++mapUseClock;
        totals.mapHits++;
        lastMapId = mirror.id;
        lastMapHandle = found->second.buffer->Handle();
        lastMapEntry = &found->second;
        return lastMapHandle;
    }
    bool destroyedAny = drainRetiredMaps(completed);
    if (mapBytes > MapBudgetBytes) {
        const auto targetBytes = (MapBudgetBytes * 3u) / 4u;
        std::vector<std::pair<std::uint64_t, std::uint64_t>> evictable;
        evictable.reserve(maps.size());
        for (const auto& [id, entry] : maps) {
            if (entry.serial <= completed) evictable.emplace_back(entry.lastUse, id);
        }
        std::ranges::sort(evictable);
        for (const auto& [used, id] : evictable) {
            if (mapBytes <= targetBytes) break;
            const auto at = maps.find(id);
            if (at == maps.end()) continue;
            if (at->first == lastMapId) {
                lastMapId = 0;
                lastMapHandle = VK_NULL_HANDLE;
                lastMapEntry = nullptr;
            }
            const auto retiredBytes = at->second.buffer->Bytes().size();
            mapBytes -= retiredBytes;
            if (!recycleMap(std::move(at->second.buffer))) destroyedAny = true;
            maps.erase(at);
            totals.mapRetired++;
        }
    }
    if (destroyedAny) mapRetireEpoch++;
    const auto& words = mirror.source != nullptr ? mirror.source->map : mirror.map;
    const auto bytes = std::max<std::size_t>(words.size() * sizeof(std::uint32_t), 16u);
    const auto allocBytes = std::bit_ceil(std::max<std::size_t>(bytes, std::size_t{4096}));
    auto buffer = preparedMap(mirror);
    const bool written = buffer != nullptr;
    if (!written && words.size() >= Tables::PreparedUploadWords) totals.mapsCopiedLarge++;
    if (!written) buffer = takeMap(context, allocBytes);
    Tables::WriteMap(mirror, buffer->Bytes(), written, mapUploadScratch);
    const auto handle = buffer->Handle();
    mapBytes += buffer->Bytes().size();
    auto& stored = maps[mirror.id];
    stored = {std::move(buffer), serial, ++mapUseClock};
    lastMapId = mirror.id;
    lastMapHandle = handle;
    lastMapEntry = &stored;
    totals.mapUploads++;
    totals.mapUploadBytes += written ? (words.size() - std::min<std::size_t>(mirror.slotBase, words.size())) * sizeof(std::uint32_t) : bytes;
    return handle;
}

inline VkBuffer DrawRecorder::mirrorTableHandle() {
    const auto& residency = ResidencyService::Get();
    const auto gen = residency.Detaches();
    if (cachedMirrorTable == nullptr || cachedMirrorDetaches != gen) {
        cachedMirrorTable = residency.MirrorTable();
        cachedMirrorDetaches = gen;
    }
    return cachedMirrorTable != nullptr ? cachedMirrorTable->Handle() : VK_NULL_HANDLE;
}

}

}
