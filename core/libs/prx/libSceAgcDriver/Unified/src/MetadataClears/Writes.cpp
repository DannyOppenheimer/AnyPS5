#include "prx/libSceAgcDriver/Unified/src/MetadataClears/Shared.hpp"

namespace AgcDriver::Unified::Images {

namespace {

constexpr std::size_t EarlyWrites = 256;
constexpr std::size_t PendingWrites = 32;

bool couldClearMetadata(std::uint64_t address, std::uint64_t size) {
    return (address & 255u) == 0u && size >= 256u && size <= (8ull << 20u);
}

}

void MetadataClears::NoteWrite(std::uint64_t address, std::uint64_t size) {
    if (size == 0u) return;
    const bool mayOverlap = mayOverlapSpans(address, size);
    const bool plausibleEarly = couldClearMetadata(address, size);
    if (!plausibleEarly && !mayOverlap) return;
    if (!mayOverlap && matchesLastEarlyFast(address, address + size)) return;
    std::lock_guard lock(mutex);
    if (!mayOverlap && !mayOverlapSpans(address, size)) {
        addEarlyLocked(address, address + size);
        return;
    }
    noteWriteLocked(address, size);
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
    std::lock_guard lock(mutex);
    for (const auto& [address, size] : ranges) {
        if (size == 0u) continue;
        if (mayOverlapSpans(address, size)) {
            noteWriteLocked(address, size);
        } else if (couldClearMetadata(address, size)) {
            addEarlyLocked(address, address + size);
        }
    }
}

void MetadataClears::addEarlyLocked(std::uint64_t begin, std::uint64_t end) {
    if (!earlyWrites.empty()) {
        const auto last = earlyWrites.size() < EarlyWrites ? earlyWrites.size() - 1u : (earlyNext + EarlyWrites - 1u) % EarlyWrites;
        if (earlyWrites[last] == std::pair{begin, end}) return;
    }
    if (earlyWrites.size() < EarlyWrites) earlyWrites.emplace_back(begin, end);
    else {
        earlyWrites[earlyNext % EarlyWrites] = {begin, end};
        earlyNext = (earlyNext + 1u) % EarlyWrites;
    }
    publishLastEarlyLocked(begin, end);
    ++earlyWriteSerial;
}

void MetadataClears::carryPendingLocked(const Target& target) {
    for (const auto& [begin, end] : target.pendingWrites) addEarlyLocked(begin, end);
}

void MetadataClears::addPendingWrite(Target& target, std::uint64_t begin, std::uint64_t end) {
    if (!couldClearMetadata(begin, end - begin)) return;
    std::erase_if(target.pendingWrites, [&](const auto& write) {
        if (write.second <= begin || end <= write.first) return false;
        begin = std::min(begin, write.first);
        end = std::max(end, write.second);
        return true;
    });
    if (target.pendingWrites.size() >= PendingWrites) target.pendingWrites.erase(target.pendingWrites.begin());
    target.pendingWrites.emplace_back(begin, end);
}

void MetadataClears::noteWriteLocked(std::uint64_t address, std::uint64_t size) {
    bool matched = false;
    const auto end = address <= std::numeric_limits<std::uint64_t>::max() - size ? address + size : std::numeric_limits<std::uint64_t>::max();
    for (const auto& span : spansNearLocked(address, end)) {
        if (span.end <= address || span.target == nullptr) continue;
        matched = true;
        const auto owner = span.owner / 2u;
        auto& target = *span.target;
        addPendingWrite(target, address, end);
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
        addEarlyLocked(address, address + size);
    }
    return;
}

void MetadataClears::setPending(std::uint64_t address, Target& target, bool dcc, bool cmask) {
    if (target.dccPending != dcc || target.cmaskPending != cmask) pendingGeneration.fetch_add(1, std::memory_order_release);
    const bool before = target.dccPending || target.cmaskPending;
    target.dccPending = dcc;
    target.cmaskPending = cmask;
    const bool after = dcc || cmask;
    if (!after) target.pendingWrites.clear();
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
