#include "prx/libSceAgcDriver/Unified/src/PageTable/Shared.hpp"

namespace AgcDriver::Unified {

std::size_t PageTable::MarkShared(std::uint64_t address, std::uint64_t size) {
    std::lock_guard lock(mutex);
    std::size_t marked = 0;
    const auto end = endPage(address, size);
    for (auto page = firstPage(address); page < end;) {
        const auto slot = slotOf(page);
        const auto count = std::min<std::uint64_t>(end - page, 64u - slot % 64u);
        const auto mask = (count == 64u ? ~std::uint64_t{0} : (std::uint64_t{1} << count) - 1u) << (slot % 64u);
        marked += static_cast<std::size_t>(std::popcount(mask & ~regionOf(page, true)->shared[slot / 64u].fetch_or(mask, std::memory_order_seq_cst)));
        page += count;
    }
    return marked;
}

bool PageTable::SharedPage(std::uint64_t address) const {
    const auto page = firstPage(address);
    const auto* region = tracked(page);
    if (region == nullptr) return false;
    const auto slot = slotOf(page);
    return (region->shared[slot / 64u].load(std::memory_order_seq_cst) & (std::uint64_t{1} << (slot % 64u))) != 0u;
}

bool PageTable::OpenSharedIn(std::uint64_t address, std::uint64_t size) const {
    const auto end = endPage(address, size);
    for (auto page = firstPage(address); page < end;) {
        const auto slot = slotOf(page);
        const auto span = std::min<std::uint64_t>(end - page, 64u - slot % 64u);
        const auto mask = (span == 64u ? ~std::uint64_t{0} : (std::uint64_t{1} << span) - 1u) << (slot % 64u);
        const auto* region = tracked(page);
        page += span;
        if (region == nullptr) continue;
        for (auto bits = region->shared[slot / 64u].load(std::memory_order_acquire) & mask; bits != 0u; bits &= bits - 1u) {
            const auto at = slot / 64u * 64u + static_cast<std::size_t>(std::countr_zero(bits));
            if (region->states[at].load(std::memory_order_acquire) == PageState::CpuDirty) return true;
        }
    }
    return false;
}

void PageTable::NoteWriteProof(std::uint64_t address) {
    const auto page = firstPage(address);
    auto* region = tracked(page);
    if (region == nullptr) return;
    const auto slot = slotOf(page);
    region->writeProof[slot / 64u].fetch_or(std::uint64_t{1} << (slot % 64u), std::memory_order_acq_rel);
}

bool PageTable::TakeWriteProof(std::uint64_t address) {
    const auto page = firstPage(address);
    auto* region = tracked(page);
    if (region == nullptr) return true;
    const auto slot = slotOf(page);
    const auto bit = std::uint64_t{1} << (slot % 64u);
    auto& word = region->writeProof[slot / 64u];
    return (word.load(std::memory_order_acquire) & bit) != 0u && (word.fetch_and(~bit, std::memory_order_acq_rel) & bit) != 0u;
}

bool PageTable::OpenedAsNeighbour(std::uint64_t address) const {
    const auto page = firstPage(address);
    const auto* region = tracked(page);
    if (region == nullptr) return false;
    const auto slot = slotOf(page);
    const auto holds = [&](const auto& bits) { return (bits[slot / 64u].load(std::memory_order_acquire) >> (slot % 64u) & 1u) != 0u; };
    return holds(region->opening) || holds(region->unproven);
}

void PageTable::NoteWrittenNeighbour(std::uint64_t address) {
    const auto page = firstPage(address);
    auto* region = tracked(page);
    if (region == nullptr) return;
    AwaitOpenings(address, 1u);
    const auto slot = slotOf(page);
    region->unproven[slot / 64u].fetch_and(~(std::uint64_t{1} << (slot % 64u)), std::memory_order_acq_rel);
}

void PageTable::NoteChanged(std::span<const std::uint64_t> addresses) {
    if (addresses.empty()) return;
    std::lock_guard lock(mutex);
    const auto epoch = framePaced ? frameEpoch : consumeEpoch;
    for (const auto address : addresses) {
        const auto page = firstPage(address);
        if (auto* region = regionOf(page, false); region != nullptr && region->busyUntil[slotOf(page)] != 0) static_cast<void>(noteWritten(*region, page, epoch));
    }
}

void PageTable::NoteGpuWritten(std::uint64_t address, std::uint64_t size) {
    const auto end = endPage(address, size);
    bool allNoted = true;
    for (auto page = firstPage(address); page < end && allNoted;) {
        const auto slot = slotOf(page);
        const auto* region = tracked(page);
        if (region == nullptr) {
            allNoted = false;
            break;
        }
        const auto span = std::min<std::uint64_t>(end - page, 64u - slot % 64u);
        const auto mask = (span == 64u ? ~std::uint64_t{0} : (std::uint64_t{1} << span) - 1u) << (slot % 64u);
        if ((region->gpuWritten[slot / 64].load(std::memory_order_acquire) & mask) != mask) allNoted = false;
        page += span;
    }
    if (allNoted) return;
    std::lock_guard lock(mutex);
    for (auto page = firstPage(address); page < end; ++page) {
        auto* region = regionOf(page, true);
        const auto slot = slotOf(page);
        auto& word = region->gpuWritten[slot / 64];
        const auto bit = std::uint64_t{1} << (slot % 64);
        if ((word.fetch_or(bit, std::memory_order_release) & bit) != 0) continue;
        region->gpuWrittenPages.fetch_add(1, std::memory_order_release);
        ++counts.gpuWrittenPages;
        anyGpuWritten.store(true, std::memory_order_release);
        gpuWrittenEpoch.fetch_add(1, std::memory_order_release);
    }
}

void PageTable::NoteMirrorAhead(std::uint64_t address, std::uint64_t size) {
    const auto end = (address + size) / PageBytes;
    for (auto page = (address + PageBytes - 1u) / PageBytes; page < end;) {
        const auto slot = slotOf(page);
        const auto span = std::min<std::uint64_t>(end - page, 64u - slot % 64u);
        const auto mask = (span == 64u ? ~std::uint64_t{0} : (std::uint64_t{1} << span) - 1u) << (slot % 64u);
        page += span;
        auto* region = tracked(page - span);
        if (region == nullptr) {
            std::lock_guard lock(mutex);
            region = regionOf(page - span, true);
        }
        auto& word = region->mirrorAhead[slot / 64u];
        if ((word.load(std::memory_order_acquire) & mask) != mask) word.fetch_or(mask, std::memory_order_acq_rel);
    }
}

bool PageTable::MirrorAhead(std::uint64_t address) const {
    const auto page = firstPage(address);
    const auto* region = tracked(page);
    if (region == nullptr) return false;
    const auto slot = slotOf(page);
    return (region->mirrorAhead[slot / 64u].load(std::memory_order_acquire) & (std::uint64_t{1} << (slot % 64u))) != 0u;
}

bool PageTable::TakeMirrorAhead(std::uint64_t address) {
    const auto page = firstPage(address);
    auto* region = tracked(page);
    if (region == nullptr) return false;
    const auto slot = slotOf(page);
    const auto bit = std::uint64_t{1} << (slot % 64u);
    auto& word = region->mirrorAhead[slot / 64u];
    if ((word.load(std::memory_order_acquire) & bit) == 0u) return false;
    return (word.fetch_and(~bit, std::memory_order_acq_rel) & bit) != 0u;
}

bool PageTable::GpuWrittenIn(std::uint64_t address, std::uint64_t size) const {
    if (!anyGpuWritten.load(std::memory_order_acquire)) return false;
    const auto end = endPage(address, size);
    std::unique_lock lock(mutex, std::defer_lock);
    if ((end - 1u) / RegionPages >= LeafCount * LeafRegions) lock.lock();
    if (counts.gpuWrittenPages == 0 && lock.owns_lock()) return false;
    static_assert(sizeof(std::atomic<std::uint64_t>) == sizeof(std::uint64_t));
    for (auto page = firstPage(address); page < end;) {
        const auto slot = slotOf(page);
        const auto stop = slot + static_cast<std::size_t>(std::min<std::uint64_t>(end - page, RegionPages - slot));
        const auto* region = lock.owns_lock() ? regionOf(page) : tracked(page);
        page += stop - slot;
        if (region == nullptr || region->gpuWrittenPages.load(std::memory_order_acquire) == 0) continue;
        auto at = slot;
        if (at < stop && (at % 64u != 0u || stop - at < 64u)) {
            const auto span = std::min<std::size_t>(stop - at, 64u - at % 64u);
            const auto mask = (span == 64u ? ~std::uint64_t{0} : (std::uint64_t{1} << span) - 1u) << (at % 64u);
            if ((region->gpuWritten[at / 64u].load(std::memory_order_acquire) & mask) != 0) return true;
            at += span;
        }
        const auto fullWords = (stop - at) / 64u;
        if (fullWords >= 4u) {
            if (CpuCacheProfile::AnyBitSet64(reinterpret_cast<const std::uint64_t*>(&region->gpuWritten[at / 64u]), fullWords)) return true;
        } else {
            for (std::size_t w = 0; w < fullWords; ++w) {
                if (region->gpuWritten[at / 64u + w].load(std::memory_order_acquire) != 0u) return true;
            }
        }
        at += fullWords * 64u;
        if (at < stop) {
            const auto span = stop - at;
            const auto mask = (std::uint64_t{1} << span) - 1u;
            if ((region->gpuWritten[at / 64u].load(std::memory_order_acquire) & mask) != 0) return true;
        }
    }
    return false;
}

std::vector<ProtectionChange> PageTable::Reclaim(std::uint64_t address, std::uint64_t size, bool forWrite) {
    std::lock_guard lock(mutex);
    std::vector<ProtectionChange> changes;
    for (auto page = firstPage(address); page < endPage(address, size); ++page) {
        auto* region = regionOf(page, false);
        if (region == nullptr || region->states[slotOf(page)] != PageState::GpuOwned) continue;
        if (forWrite) {
            setState(page, PageState::CpuDirty);
            list(page);
            appendChange(changes, page, Protection::ReadWrite);
        } else {
            setState(page, PageState::CpuClean);
            appendChange(changes, page, Protection::ReadOnly);
        }
    }
    return changes;
}

PageState PageTable::StateOf(std::uint64_t address) const {
    const auto page = firstPage(address);
    if (page / RegionPages < LeafCount * LeafRegions) {
        const auto* region = tracked(page);
        return region == nullptr ? PageState::Untracked : region->states[slotOf(page)].load(std::memory_order_acquire);
    }
    std::lock_guard lock(mutex);
    const auto* region = regionOf(page);
    return region == nullptr ? PageState::Untracked : region->states[slotOf(page)].load(std::memory_order_acquire);
}

bool PageTable::Covers(std::uint64_t address, std::uint64_t size) const {
    if (size == 0) return false;
    std::lock_guard lock(mutex);
    const auto end = endPage(address, size);
    for (auto page = firstPage(address); page < end;) {
        const auto* region = regionOf(page);
        if (region == nullptr) return false;
        const auto regionEnd = (page / RegionPages + 1) * RegionPages;
        if (region->trackedPages == RegionPages) {
            page = regionEnd;
            continue;
        }
        for (; page < std::min(end, regionEnd); ++page) {
            const auto state = region->states[slotOf(page)].load(std::memory_order_acquire);
            if (state != PageState::CpuClean && state != PageState::CpuDirty) return false;
        }
    }
    return true;
}

}
