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
    const auto detachGen = detaches.load(std::memory_order_acquire);
    if (const auto device = knownAddress(address, size); device != 0u) {
        const auto handle = windowHandle.load(std::memory_order_acquire);
        if (handle != 0u && detaches.load(std::memory_order_acquire) == detachGen) return DeviceSpan{handle, address - MirrorGuestBase(), device, size};
    }
    NoteUse(address, size);
    std::optional<DeviceSpan> span;
    {
        std::shared_lock lock(mutex);
        if (ledger == nullptr || bindBlocked.load(std::memory_order_acquire)) return std::nullopt;
        span = ledger->Translate(address, size);
    }
    if (span && span->address != 0u && address >= MirrorGuestBase() && address + size <= MirrorWindowEnd() && span->offset == address - MirrorGuestBase()) {
        windowHandle.store(span->handle, std::memory_order_release);
        if (std::unique_lock learnLock(mutex, std::try_to_lock); learnLock.owns_lock() && ledger != nullptr && !bindBlocked.load(std::memory_order_acquire)) {
            learnSpanLocked(address, size, span->address);
        }
    }
    return span;
}

std::uint64_t ResidencyService::knownAddress(std::uint64_t address, std::uint64_t size) const {
    const auto windowStart = MirrorGuestBase();
    if (size == 0u || address < windowStart || address + size > MirrorWindowEnd() || bindBlocked.load(std::memory_order_acquire)) return 0u;
    const auto unbinds = Residency::Unbinds();
    const auto detachGen = detaches.load(std::memory_order_acquire);
    const auto device = windowDevice.load(std::memory_order_acquire);
    if (device == 0u || unbinds != mappedPages.LearnedAt() || detachGen != mappedCacheDetaches.load(std::memory_order_acquire) || !mappedPages.Holds(address, size)) return 0u;
    if (Residency::Unbinds() != unbinds || bindBlocked.load(std::memory_order_acquire)) return 0u;
    NoteUse(address, size);
    return device + (address - windowStart);
}

void ResidencyService::learnSpanLocked(std::uint64_t address, std::uint64_t size, std::uint64_t device) const {
    renewMappedPagesLocked();
    windowDevice.store(device - (address - MirrorGuestBase()), std::memory_order_release);
    for (auto chunk = address & ~(ChunkBytes - 1); chunk < address + size; chunk += ChunkBytes) {
        if (!mappedPages.HoldsWhole(chunk)) static_cast<void>(learnMappedLocked(chunk));
    }
    if (!mappedPages.Holds(address, size)) mappedPages.LearnSpan(address, size);
}

std::uint64_t ResidencyService::TranslateMapped(std::uint64_t address, std::uint64_t size) const {
    const auto [device, length] = MappedPrefix(address, size);
    return length == size ? device : 0u;
}

std::pair<std::uint64_t, std::uint64_t> ResidencyService::MappedPrefix(std::uint64_t address, std::uint64_t size) const {
    if (!Attached() || size == 0) return {0u, 0u};
    const auto windowStart = MirrorGuestBase();
    if (address < windowStart || address + size > MirrorWindowEnd()) return {0u, 0u};
    if (const auto device = knownAddress(address, size); device != 0u) return {device, size};
    std::uint64_t held = 0u;
    std::uint64_t mirror = 0u;
    {
        std::shared_lock lock(mutex);
        if (ledger == nullptr || bindBlocked.load(std::memory_order_acquire)) return {0u, 0u};
        NoteUse(address, size);
        held = ledger->HeldPrefix(address, size);
        if (held == 0u) return {0u, 0u};
        mirror = ledger->MirrorAddress(address);
    }
    if (held == size && mirror != 0u) {
        if (std::unique_lock learnLock(mutex, std::try_to_lock); learnLock.owns_lock() && ledger != nullptr && !bindBlocked.load(std::memory_order_acquire)) {
            learnSpanLocked(address, size, mirror);
        }
    }
    return {mirror, held};
}

}
