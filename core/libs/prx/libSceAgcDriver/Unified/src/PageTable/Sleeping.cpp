#include "prx/libSceAgcDriver/Unified/src/PageTable/Shared.hpp"

namespace AgcDriver::Unified {

template <typename Visit>
void PageTable::eachWordIn(std::uint64_t address, std::uint64_t size, Visit&& visit) const noexcept {
    const auto end = endPage(address, size);
    for (auto page = firstPage(address); page < end;) {
        const auto slot = slotOf(page);
        const auto stop = slot + static_cast<std::size_t>(std::min<std::uint64_t>(end - page, RegionPages - slot));
        if (const auto* region = tracked(page); region != nullptr) {
            for (auto word = slot / 64u; word <= (stop - 1u) / 64u; ++word) {
                auto mask = ~std::uint64_t{0};
                if (word == slot / 64u) mask &= ~std::uint64_t{0} << (slot % 64u);
                if (word == (stop - 1u) / 64u) mask &= ~std::uint64_t{0} >> (63u - (stop - 1u) % 64u);
                if (visit(*region, word, mask)) return;
            }
        }
        page += stop - slot;
    }
}

bool PageTable::SleepingIn(std::uint64_t address, std::uint64_t size, std::uint64_t busyFloor) const noexcept {
    if (size == 0u || !AnySleeping() || !sleepFilter.MayOverlap(address, size)) return false;
    bool found = false;
    eachWordIn(address, size, [&](const Region& region, std::size_t word, std::uint64_t mask) {
        const auto bits = region.asleep[word].load(std::memory_order_acquire) & mask;
        return found = bits != 0u && (busyFloor == 0u || anyWrittenBefore(region, word, bits, busyFloor));
    });
    return found;
}

bool PageTable::AskedAsleep(std::uint64_t address, std::uint64_t size) const noexcept {
    if (size == 0u || !sleeps) return false;
    const auto first = firstPage(address);
    const auto end = endPage(address, size);
    const bool looks = AnySleeping() && sleepFilter.MayOverlap(address, size);
    bool found = false;
    static_cast<void>(forEachDirtyRegion(first / RegionPages, (end - 1u) / RegionPages + 1u, [&](std::uint64_t regionIndex, const Region& region) {
        if (region.dirtyPages.load(std::memory_order_acquire) == 0u) return false;
        const auto regionStart = regionIndex * RegionPages;
        const auto slot = static_cast<std::size_t>(std::max(first, regionStart) - regionStart);
        const auto last = static_cast<std::size_t>(std::min(end, regionStart + RegionPages) - regionStart) - 1u;
        for (auto word = slot / 64u; word <= last / 64u; ++word) {
            auto mask = region.listed[word].load(std::memory_order_acquire);
            if (word == slot / 64u) mask &= ~std::uint64_t{0} << (slot % 64u);
            if (word == last / 64u) mask &= ~std::uint64_t{0} >> (63u - last % 64u);
            noteRead(region, word, mask);
            if (mask != 0u && (region.askedNow[word].load(std::memory_order_relaxed) & mask) != mask) region.askedNow[word].fetch_or(mask, std::memory_order_relaxed);
            if (looks && (region.asleep[word].load(std::memory_order_acquire) & mask) != 0u) found = true;
            if (region.holdsLeft.load(std::memory_order_acquire) != 0u && (leftBits(region, word) & mask) != 0u) found = true;
        }
        return false;
    }));
    return found;
}

void PageTable::AppendSleeping(std::uint64_t address, std::uint64_t size, std::vector<std::pair<std::uint64_t, std::uint64_t>>& ranges) const {
    if (size == 0u || !AnyUnseen()) return;
    eachWordIn(address, size, [&](const Region& region, std::size_t word, std::uint64_t mask) {
        const auto leftOpen = leftBits(region, word) & region.listed[word].load(std::memory_order_acquire);
        for (auto bits = (region.asleep[word].load(std::memory_order_acquire) | leftOpen) & mask; bits != 0u; bits &= bits - 1u) {
            const auto begin = (region.regionIndex * RegionPages + word * 64u + static_cast<std::size_t>(std::countr_zero(bits))) * PageBytes;
            ranges.emplace_back(std::max(begin, address), std::min(begin + PageBytes, address + size));
        }
        return false;
    });
}

void PageTable::Watch(std::uint64_t address, std::uint64_t size) const noexcept {
    if (size == 0u || !sleeps) return;
    eachWordIn(address, size, [](const Region& region, std::size_t word, std::uint64_t mask) {
        if ((region.watchedReads[word].load(std::memory_order_relaxed) & mask) != mask) region.watchedReads[word].fetch_or(mask, std::memory_order_release);
        return false;
    });
}

bool PageTable::halfSleeps(const Region& region, std::size_t slot) noexcept {
    constexpr auto Words = HalfRegionBytes / PageBytes / 64u;
    const auto first = slot / 64u / Words * Words;
    return std::any_of(region.asleep.begin() + first, region.asleep.begin() + first + Words, [](const auto& bits) { return bits.load(std::memory_order_acquire) != 0u; });
}

std::uint64_t PageTable::unseenHalf(std::uint64_t address) const noexcept {
    const auto base = address & ~(HalfRegionBytes - 1u);
    const auto page = base / PageBytes;
    const auto* region = tracked(page);
    if (region == nullptr) return 0u;
    if (region->asleepPages.load(std::memory_order_acquire) != 0u && halfSleeps(*region, slotOf(page))) return base;
    const auto leaving = region->leavingHalves.load(std::memory_order_acquire) & ~region->awakeHalves.load(std::memory_order_acquire);
    return ((leaving >> (slotOf(page) * PageBytes / HalfRegionBytes)) & 1u) != 0u ? base : 0u;
}

bool PageTable::mayLeave(Region& region, std::size_t slot) {
    const auto word = slot / 64u;
    const auto bit = std::uint64_t{1} << (slot % 64u);
    if (!sleeps) return true;
    const auto asked = region.watchedReads[word].load(std::memory_order_acquire) | region.askedNow[word].load(std::memory_order_relaxed) | region.askedBefore[word].load(std::memory_order_relaxed);
    if (((asked | region.mirrorAhead[word].load(std::memory_order_acquire)) & bit) != 0u) {
        ++counts.notLeftAsked;
        return false;
    }
    const auto half = static_cast<std::uint8_t>(1u << (slot * PageBytes / HalfRegionBytes));
    if ((region.awakeHalves.load(std::memory_order_acquire) & half) != 0u) {
        ++counts.notLeftNearPointers;
        return false;
    }
    if ((region.leavingHalves.load(std::memory_order_relaxed) & half) != 0u) return true;
    region.leavingHalves.fetch_or(half, std::memory_order_acq_rel);
    leavingFilter.Mark((region.regionIndex * RegionPages + slot) * PageBytes);
    leavingHalfCount.fetch_add(1u, std::memory_order_acq_rel);
    sleepGeneration.fetch_add(1u, std::memory_order_acq_rel);
    sleepChanges.fetch_add(1u, std::memory_order_acq_rel);
    return false;
}

void PageTable::markLeft(Region& region, std::size_t slot) {
    if (!sleeps) return;
    const auto side = walkFrame & 1u;
    region.left[side][slot / 64u].fetch_or(std::uint64_t{1} << (slot % 64u), std::memory_order_seq_cst);
    const auto held = static_cast<std::uint8_t>(1u << side);
    if ((region.holdsLeft.load(std::memory_order_relaxed) & held) != 0u) return;
    region.holdsLeft.fetch_or(held, std::memory_order_seq_cst);
    leftRegions[side].push_back(&region);
}

bool PageTable::LeftIn(std::uint64_t address, std::uint64_t size) const noexcept {
    if (size == 0u || leavingHalfCount.load(std::memory_order_acquire) == 0u) return false;
    bool found = false;
    eachWordIn(address, size, [&](const Region& region, std::size_t word, std::uint64_t mask) { return found = (leftBits(region, word) & region.listed[word].load(std::memory_order_acquire) & mask) != 0u; });
    return found;
}

void PageTable::ForgetLeft() {
    std::lock_guard lock(mutex);
    if (walkLeavesBusy || !walkRest().empty()) return;
    const auto side = (walkFrame + 1u) & 1u;
    for (auto* region : leftRegions[side]) {
        for (auto& word : region->left[side]) word.store(0u, std::memory_order_release);
        region->holdsLeft.fetch_and(static_cast<std::uint8_t>(~(1u << side)), std::memory_order_acq_rel);
    }
    leftRegions[side].clear();
}

void PageTable::noteWoken(Region& region, std::size_t word, std::uint64_t bits) noexcept {
    region.restless[word] |= region.wokenBefore[word] & bits;
    region.wokenNow[word] |= bits;
}

void PageTable::KeepAwake(std::uint64_t address) {
    std::lock_guard lock(mutex);
    const auto page = firstPage(address);
    if (auto* region = regionOf(page, false); region != nullptr) region->awakeHalves.fetch_or(static_cast<std::uint8_t>(1u << (slotOf(page) * PageBytes / HalfRegionBytes)), std::memory_order_release);
}

PageTable::WakesAhead::WakesAhead() noexcept : before(wakingAhead().Get()) { wakingAhead().Get() = 1u; }

PageTable::WakesAhead::~WakesAhead() noexcept { wakingAhead().Get() = before; }

void PageTable::wake(Region& region, std::uint64_t page) {
    const auto slot = slotOf(page);
    const auto bit = std::uint64_t{1} << (slot % 64);
    if ((region.asleep[slot / 64].load(std::memory_order_relaxed) & bit) == 0u) return;
    if (wakeNote) wakeNote(page * PageBytes);
    region.asleep[slot / 64].fetch_and(~bit, std::memory_order_acq_rel);
    region.asleepPages.fetch_sub(1u, std::memory_order_acq_rel);
    sleepingPages.fetch_sub(1u, std::memory_order_acq_rel);
    sleepFilter.Unmark(page * PageBytes);
    ++counts.woken;
}

void PageTable::putToSleep(std::vector<std::uint64_t>& found) {
    if (!sleeps || !framePaced || frameEpoch < std::max(UnreadFrames * 2u, restsUntil)) return;
    std::erase_if(found, [&](std::uint64_t page) {
        auto* region = regionOf(page, false);
        if (region == nullptr) return false;
        const auto slot = slotOf(page);
        const auto word = slot / 64;
        const auto bit = std::uint64_t{1} << (slot % 64);
        if ((region->listed[word].load(std::memory_order_relaxed) & bit) == 0u || region->states[slot] != PageState::CpuDirty) return false;
        if (((region->readNow[word].load(std::memory_order_relaxed) | region->readBefore[word].load(std::memory_order_relaxed) | region->watchedReads[word].load(std::memory_order_acquire) | region->restless[word] | region->wokenNow[word]) & bit) != 0u) return false;
        const auto resultsAlone = region->gpuWritten[word].load(std::memory_order_acquire) & ~region->shared[word].load(std::memory_order_acquire);
        if (((resultsAlone | region->unproven[word].load(std::memory_order_acquire) | region->failedOpen[word].load(std::memory_order_acquire) | region->mirrorAhead[word].load(std::memory_order_acquire)) & bit) != 0u) return false;
        if ((region->awakeHalves.load(std::memory_order_acquire) >> (slot * PageBytes / HalfRegionBytes) & 1u) != 0u) return false;
        const auto gap = frameEpoch - region->lastConsume[slot];
        if (gap >= HistoryFrames || std::popcount(static_cast<std::uint8_t>(region->history[slot] << gap)) < sleepRules.afterWrites) return false;
        setBusy(*region, slot, 0u);
        forget(*region, slot);
        sleepFilter.Mark(page * PageBytes);
        const bool firstOfHalf = !halfSleeps(*region, slot);
        region->asleep[word].fetch_or(bit, std::memory_order_acq_rel);
        region->asleepPages.fetch_add(1u, std::memory_order_acq_rel);
        if (firstOfHalf) sleepGeneration.fetch_add(1u, std::memory_order_acq_rel);
        sleepingPages.fetch_add(1u, std::memory_order_acq_rel);
        ++counts.fellAsleep;
        sleepChanges.fetch_add(1u, std::memory_order_acq_rel);
        return true;
    });
    counts.leftAsleep += sleepingPages.load(std::memory_order_relaxed);
}

void PageTable::takeSleeping(std::vector<std::uint64_t>& found) {
    for (const auto& [index, region] : regions) {
        for (std::size_t word = 0; word < region->asleep.size() && region->asleepPages.load(std::memory_order_relaxed) != 0u; ++word) {
            for (auto bits = region->asleep[word].load(std::memory_order_relaxed); bits != 0u; bits &= bits - 1u) {
                const auto page = index * RegionPages + word * 64u + static_cast<std::size_t>(std::countr_zero(bits));
                wake(*region, page);
                found.push_back(page);
            }
        }
    }
}

}
