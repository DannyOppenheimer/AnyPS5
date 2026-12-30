#include "prx/libSceAgcDriver/Unified/src/MetadataClears/Shared.hpp"

namespace AgcDriver::Unified::Images {

namespace {

constexpr std::size_t EarlyWrites = 256;
constexpr std::size_t PendingWrites = 32;

bool couldClearMetadata(std::uint64_t address, std::uint64_t size) {
    return (address & 255u) == 0u && size >= 256u && size <= (8ull << 20u);
}

}

std::atomic<std::uint64_t> MetadataClears::clock{1};

std::uint64_t MetadataClears::Clock() noexcept {
    return clock.load(std::memory_order_acquire);
}

void MetadataClears::NoteWrite(std::uint64_t address, std::uint64_t size) {
    if (size == 0u) return;
    const bool mayOverlap = mayOverlapSpans(address, size);
    const bool plausibleEarly = couldClearMetadata(address, size);
    if (!plausibleEarly && !mayOverlap) return;
    const auto now = clock.fetch_add(1u, std::memory_order_acq_rel) + 1u;
    std::lock_guard lock(mutex);
    if (!mayOverlap && !mayOverlapSpans(address, size)) {
        addEarlyLocked({address, address + size, now});
        return;
    }
    noteWriteLocked(address, size, now);
}

void MetadataClears::NoteWrites(std::span<const std::pair<std::uint64_t, std::uint64_t>> ranges) {
    if (ranges.empty()) return;
    bool anyWork = false;
    for (const auto& [address, size] : ranges) {
        if (size == 0u) continue;
        if (mayOverlapSpans(address, size) || couldClearMetadata(address, size)) {
            anyWork = true;
            break;
        }
    }
    if (!anyWork) return;
    const auto now = clock.fetch_add(1u, std::memory_order_acq_rel) + 1u;
    std::lock_guard lock(mutex);
    for (const auto& [address, size] : ranges) {
        if (size == 0u) continue;
        if (mayOverlapSpans(address, size)) {
            noteWriteLocked(address, size, now);
        } else if (couldClearMetadata(address, size)) {
            addEarlyLocked({address, address + size, now});
        }
    }
}

void MetadataClears::addEarlyLocked(const MetadataWrite& write) {
    if (!earlyWrites.empty()) {
        auto& last = earlyWrites[earlyWrites.size() < EarlyWrites ? earlyWrites.size() - 1u : (earlyNext + EarlyWrites - 1u) % EarlyWrites];
        if (last.begin == write.begin && last.end == write.end) {
            last.clock = std::max(last.clock, write.clock);
            return;
        }
    }
    if (earlyWrites.size() < EarlyWrites) earlyWrites.push_back(write);
    else {
        earlyWrites[earlyNext % EarlyWrites] = write;
        earlyNext = (earlyNext + 1u) % EarlyWrites;
    }
    ++earlyWriteSerial;
}

void MetadataClears::carryPendingLocked(const Target& target) {
    for (const auto& write : target.pendingWrites) addEarlyLocked(write);
}

void MetadataClears::addPendingWrite(Target& target, MetadataWrite write) {
    target.writtenAt = std::max(target.writtenAt, write.clock);
    if (!couldClearMetadata(write.begin, write.end - write.begin)) return;
    std::erase_if(target.pendingWrites, [&](const auto& held) {
        if (held.end <= write.begin || write.end <= held.begin) return false;
        write = {std::min(write.begin, held.begin), std::max(write.end, held.end), std::max(write.clock, held.clock)};
        return true;
    });
    if (target.pendingWrites.size() >= PendingWrites) target.pendingWrites.erase(target.pendingWrites.begin());
    target.pendingWrites.push_back(write);
}

bool MetadataClears::PrecedesContent(std::uint64_t target, std::uint64_t contentClock) const {
    std::shared_lock lock(mutex);
    const auto found = targets.find(target);
    return found != targets.end() && found->second.writtenAt <= contentClock;
}

void MetadataClears::LeaveToOthers(std::uint64_t target) {
    std::lock_guard lock(mutex);
    const auto found = targets.find(target);
    if (found == targets.end()) return;
    auto& held = found->second;
    held.leftThrough = std::max(held.leftThrough, held.writtenAt);
    carryPendingLocked(held);
    setPending(target, held, false, false);
}

void MetadataClears::noteWriteLocked(std::uint64_t address, std::uint64_t size, std::uint64_t now) {
    bool matched = false;
    const auto end = address <= std::numeric_limits<std::uint64_t>::max() - size ? address + size : std::numeric_limits<std::uint64_t>::max();
    for (const auto& span : spansNearLocked(address, end)) {
        if (span.end <= address || span.target == nullptr) continue;
        matched = true;
        const auto owner = span.owner / 2u;
        auto& target = *span.target;
        addPendingWrite(target, {address, end, now});
        if ((span.owner & 1u) != 0u) {
            if (target.cmaskPending) continue;
            counts.pendingCmask++;
            setPending(owner, target, target.dccPending, true);
        } else {
            if (target.dccPending) continue;
            counts.pendingDcc++;
            setPending(owner, target, true, target.cmaskPending);
        }
    }
    if (!matched && couldClearMetadata(address, size)) {
        addEarlyLocked({address, address + size, now});
    }
    return;
}

void MetadataClears::setPending(std::uint64_t address, Target& target, bool dcc, bool cmask) {
    if (target.dccPending != dcc || target.cmaskPending != cmask) pendingGeneration.fetch_add(1, std::memory_order_release);
    const bool before = target.dccPending || target.cmaskPending;
    target.dccPending = dcc;
    target.cmaskPending = cmask;
    const bool after = dcc || cmask;
    if (!after) {
        target.pendingWrites.clear();
        target.writtenAt = 0u;
    }
    if (!before && after) {
        const auto bit = pendingBit(address, target.bytes);
        if (pendingHeld[bit]++ == 0u) pendingMask[bit >> 6u].fetch_or(std::uint64_t{1} << (bit & 63u), std::memory_order_release);
        pendingCount.fetch_add(1u, std::memory_order_release);
    } else if (before && !after) {
        const auto bit = pendingBit(address, target.bytes);
        if (--pendingHeld[bit] == 0u) pendingMask[bit >> 6u].fetch_and(~(std::uint64_t{1} << (bit & 63u)), std::memory_order_release);
        pendingCount.fetch_sub(1u, std::memory_order_release);
    }
}

bool MetadataClears::Pending(std::uint64_t target, std::uint64_t bytes) const {
    const auto bit = pendingBit(target, bytes);
    if ((pendingMask[bit >> 6u].load(std::memory_order_acquire) & (std::uint64_t{1} << (bit & 63u))) == 0u) return false;
    std::shared_lock lock(mutex);
    const auto found = targets.find(target);
    return found != targets.end() && found->second.bytes == bytes && (found->second.dccPending || found->second.cmaskPending);
}

}
