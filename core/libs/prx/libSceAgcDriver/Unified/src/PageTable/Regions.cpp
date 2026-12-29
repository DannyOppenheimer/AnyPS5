#include "prx/libSceAgcDriver/Unified/src/PageTable/Shared.hpp"

namespace AgcDriver::Unified {

std::uint8_t PageTable::noteWritten(Region& region, std::uint64_t page, std::uint32_t epoch) {
    const auto slot = slotOf(page);
    const auto bit = std::uint64_t{1} << (slot % 64);
    if ((region.failedOpen[slot / 64].load(std::memory_order_acquire) & bit) != 0u) return 0;
    auto& streak = region.streak[slot];
    auto& last = region.lastConsume[slot];
    if (last == epoch) {
        ++counts.sameFrameWrites;
        auto& same = region.sameFrameCount[slot];
        if (same < 255u) ++same;
        if (framePaced && same >= 2u && streak < BusyAfterWrites) streak = BusyAfterWrites;
        return streak;
    }
    region.sameFrameCount[slot] = 0;
    const auto consecutive = last + 1 == epoch ? static_cast<std::uint8_t>(std::min<int>(streak + 1, 255)) : std::uint8_t{1};
    if (framePaced) {
        auto& history = region.history[slot];
        const auto gap = epoch - last;
        history = gap >= HistoryFrames ? std::uint8_t{0} : static_cast<std::uint8_t>(history << gap);
        ++counts.writesByHistory[static_cast<std::size_t>(std::popcount(history))];
        history |= 1u;
        streak = windowed ? static_cast<std::uint8_t>(std::popcount(history)) : consecutive;
    } else {
        streak = consecutive;
    }
    last = epoch;
    return streak;
}

void PageTable::forget(Region& region, std::size_t slot) {
    region.streak[slot] = 0;
    region.history[slot] = 0;
    region.sameFrameCount[slot] = 0;
}

PageTable::Region* PageTable::tracked(std::uint64_t page) const {
    const auto index = page / RegionPages;
    if (index >= LeafCount * LeafRegions) return nullptr;
    const auto* leaf = leaves[index >> LeafBits].load(std::memory_order_acquire);
    return leaf == nullptr ? nullptr : leaf->regions[index & (LeafRegions - 1)].load(std::memory_order_acquire);
}

PageTable::Region* PageTable::regionOf(std::uint64_t page, bool create) {
    const auto index = page / RegionPages;
    const bool farRegion = index >= LeafCount * LeafRegions;
    if (farRegion) {
        if (const auto found = farRegions.find(index); found != farRegions.end()) return found->second;
    } else if (auto* found = tracked(page)) {
        return found;
    }
    if (!create) return nullptr;
    auto* region = regions.emplace_back(index, std::make_unique<Region>()).second.get();
    region->regionIndex = index;
    if (farRegion) {
        farRegions.emplace(index, region);
        return region;
    }
    const auto leafIndex = index >> LeafBits;
    const auto regionInLeaf = index & (LeafRegions - 1);
    auto* leaf = leaves[leafIndex].load(std::memory_order_acquire);
    if (leaf == nullptr) {
        leaf = ownedLeaves.emplace_back(std::make_unique<Leaf>()).get();
        leaves[leafIndex].store(leaf, std::memory_order_release);
        leafPresent[leafIndex / 64u].fetch_or(std::uint64_t{1} << (leafIndex % 64u), std::memory_order_release);
    }
    leaf->regions[regionInLeaf].store(region, std::memory_order_release);
    leaf->present[regionInLeaf / 64u].fetch_or(std::uint64_t{1} << (regionInLeaf % 64u), std::memory_order_release);
    return region;
}

const PageTable::Region* PageTable::regionOf(std::uint64_t page) const {
    const auto index = page / RegionPages;
    if (index < LeafCount * LeafRegions) return tracked(page);
    const auto found = farRegions.find(index);
    return found == farRegions.end() ? nullptr : found->second;
}

Protection PageTable::protectionOf(PageState state) {
    switch (state) {
        case PageState::CpuClean: return Protection::ReadOnly;
        case PageState::GpuOwned: return Protection::NoAccess;
        default: return Protection::ReadWrite;
    }
}

void PageTable::appendChange(std::vector<ProtectionChange>& changes, std::uint64_t page, Protection protection) {
    const auto address = page * PageBytes;
    if (!changes.empty()) {
        auto& last = changes.back();
        if (last.protection == protection && last.address + last.size == address) {
            last.size += PageBytes;
            return;
        }
    }
    changes.push_back({address, PageBytes, protection});
}

void PageTable::list(std::uint64_t page) {
    auto* region = regionOf(page, true);
    const auto slot = slotOf(page);
    auto& word = region->listed[slot / 64];
    const auto bit = std::uint64_t{1} << (slot % 64);
    const auto prev = word.load(std::memory_order_relaxed);
    clearBusyChecked(*region, slot);
    if ((prev & bit) != 0) return;
    region->writeProof[slot / 64].fetch_or(bit, std::memory_order_release);
    region->dirtyPages.fetch_add(1, std::memory_order_acq_rel);
    markRegionDirty(region->regionIndex);
    word.store(prev | bit, std::memory_order_release);
    dirty.push_back(page);
    dirtyMutationEpoch.fetch_add(1, std::memory_order_release);
}

void PageTable::noteRead(const Region& region, std::size_t word, std::uint64_t mask) noexcept {
    if (mask != 0u && (region.readNow[word].load(std::memory_order_relaxed) & mask) != mask) region.readNow[word].fetch_or(mask, std::memory_order_relaxed);
}

}
