#include "prx/libSceAgcDriver/Unified/src/ResidencyService/Shared.hpp"

namespace AgcDriver::Unified {

bool ResidencyService::Prepare(std::uint64_t address, std::uint64_t size) {
    if (!Attached()) return false;
    BindLock lock(*this, BindLock::Work::Prepare);
    if (!Attached()) return false;
    if (bindBlocked.load(std::memory_order_acquire)) return false;
    const MemoryCore::OpensOwnedReads opens;
    const bool ready = uploads->Prepare(address, size, frame.load(std::memory_order_relaxed));
    refreshPendingLocked();
    return ready;
}

void ResidencyService::NoteUse(std::uint64_t address, std::uint64_t size) const {
    const auto start = MirrorGuestBase();
    if (useGranules == 0u || size == 0u || address < start) return;
    const auto now = static_cast<std::uint32_t>(frame.load(std::memory_order_relaxed));
    const auto last = std::min<std::uint64_t>((address + size - 1u - start) >> UseGranuleShift, useGranules - 1u);
    for (auto granule = (address - start) >> UseGranuleShift; granule <= last; ++granule) {
        if (useStamps[granule].load(std::memory_order_relaxed) != now) useStamps[granule].store(now, std::memory_order_relaxed);
    }
}

std::vector<GuestSpan> ResidencyService::UseSpans(std::uint64_t idleFrames, bool never) const {
    std::vector<GuestSpan> spans;
    const auto start = MirrorGuestBase();
    const auto now = frame.load(std::memory_order_relaxed);
    const auto bytes = std::uint64_t{1} << UseGranuleShift;
    for (std::size_t granule = 0; granule < useGranules; ++granule) {
        const std::uint64_t stamp = useStamps[granule].load(std::memory_order_relaxed);
        if (never ? stamp != 0u : stamp == 0u || stamp + idleFrames >= now) continue;
        const auto address = start + (static_cast<std::uint64_t>(granule) << UseGranuleShift);
        if (!spans.empty() && spans.back().address + spans.back().size == address) spans.back().size += bytes;
        else spans.push_back({address, bytes});
    }
    return spans;
}

std::optional<DeviceSpan> ResidencyService::Translate(std::uint64_t address, std::uint64_t size) const {
    if (!Attached()) return std::nullopt;
    NoteUse(address, size);
    std::shared_lock lock(mutex);
    if (ledger == nullptr || bindBlocked.load(std::memory_order_acquire)) return std::nullopt;
    return ledger->Translate(address, size);
}

std::uint64_t ResidencyService::TranslateMapped(std::uint64_t address, std::uint64_t size) const {
    const auto [device, length] = MappedPrefix(address, size);
    return length == size ? device : 0u;
}

std::pair<std::uint64_t, std::uint64_t> ResidencyService::MappedPrefix(std::uint64_t address, std::uint64_t size) const {
    if (!Attached() || size == 0) return {0u, 0u};
    const auto windowStart = MirrorGuestBase();
    if (address < windowStart || address + size > MirrorWindowEnd()) return {0u, 0u};
    if (!bindBlocked.load(std::memory_order_acquire)) {
        const auto unbinds = Residency::Unbinds();
        const auto detachGen = detaches.load(std::memory_order_acquire);
        const auto device = windowDevice.load(std::memory_order_acquire);
        if (device != 0u && unbinds == mappedCacheUnbinds.load(std::memory_order_acquire) && detachGen == mappedCacheDetaches.load(std::memory_order_acquire)) {
            bool allHit = true;
            for (auto page = address & ~(ChunkBytes - 1); page < address + size; page += ChunkBytes) {
                const auto slot = (page / ChunkBytes) & (mappedChunkCache.size() - 1u);
                if (mappedChunkCache[slot].load(std::memory_order_acquire) != (page | 1u)) {
                    allHit = false;
                    break;
                }
            }
            if (allHit && Residency::Unbinds() == unbinds && !bindBlocked.load(std::memory_order_acquire)) {
                NoteUse(address, size);
                return {device + (address - windowStart), size};
            }
        }
    }
    std::lock_guard lock(mutex);
    if (bindBlocked.load(std::memory_order_acquire)) return {0u, 0u};
    NoteUse(address, size);
    const auto held = ledger->HeldPrefix(address, size);
    if (held == 0u) return {0u, 0u};
    const auto mirror = ledger->MirrorAddress(address);
    if (held == size && mirror != 0u) {
        const auto curUnbinds = Residency::Unbinds();
        const auto curDetaches = detaches.load(std::memory_order_acquire);
        if (curUnbinds != mappedCacheUnbinds.load(std::memory_order_relaxed) || curDetaches != mappedCacheDetaches.load(std::memory_order_relaxed)) {
            clearMappedCache();
            mappedCacheUnbinds.store(curUnbinds, std::memory_order_release);
            mappedCacheDetaches.store(curDetaches, std::memory_order_release);
        }
        windowDevice.store(mirror - (address - windowStart), std::memory_order_release);
        for (auto page = address & ~(ChunkBytes - 1); page < address + size; page += ChunkBytes) {
            const auto slot = (page / ChunkBytes) & (mappedChunkCache.size() - 1u);
            if (mappedChunkCache[slot].load(std::memory_order_relaxed) == (page | 1u)) continue;
            if (ledger->Translate(page, ChunkBytes)) mappedChunkCache[slot].store(page | 1u, std::memory_order_release);
        }
    }
    return {mirror, held};
}

}
