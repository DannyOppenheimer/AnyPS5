#include "prx/libSceAgcDriver/Unified/src/PageTable/Shared.hpp"

namespace AgcDriver::Unified {

std::vector<ProtectionChange> PageTable::MarkGpuOwned(std::uint64_t address, std::uint64_t size) {
    std::lock_guard lock(mutex);
    std::vector<ProtectionChange> changes;
    for (auto page = firstPage(address); page < endPage(address, size); ++page) {
        auto* region = regionOf(page, false);
        if (region == nullptr) continue;
        const auto slot = slotOf(page);
        const auto clearMask = ~(std::uint64_t{1} << (slot % 64));
        region->unchangedOpen[slot / 64].fetch_and(clearMask, std::memory_order_acq_rel);
        region->whole[slot / 64].fetch_and(clearMask, std::memory_order_acq_rel);
        const auto state = region->states[slot].load(std::memory_order_acquire);
        if (state == PageState::Untracked || state == PageState::GpuOwned || state == PageState::Reserved) continue;
        unlist(page);
        setBusy(*region, slot, 0u);
        forget(*region, slot);
        setState(page, PageState::GpuOwned);
        appendChange(changes, page, Protection::NoAccess);
    }
    return changes;
}

bool PageTable::TryOwnPlanes(std::span<const DirtyRange> planes, const std::function<bool(std::span<const ProtectionChange>)>& arm) {
    if (!arm || planes.empty()) return false;
    std::lock_guard lock(mutex);
    std::vector<ProtectionChange> prior;
    for (const auto& [address, size] : planes) {
        if (size == 0 || address + size < address || ((address | size) & (PageBytes - 1u)) != 0u) return false;
        for (auto page = firstPage(address); page < endPage(address, size); ++page) {
            auto* region = regionOf(page, false);
            if (region == nullptr) return false;
            const auto slot = slotOf(page);
            const auto busy = region->opening[slot / 64].load(std::memory_order_acquire) | region->faulted[slot / 64].load(std::memory_order_acquire);
            if ((busy & (std::uint64_t{1} << (slot % 64))) != 0u) return false;
            const auto state = region->states[slot].load(std::memory_order_acquire);
            if (state != PageState::GpuOwned && state != PageState::CpuClean && state != PageState::CpuDirty) return false;
            if (region->busyUntil[slot] != 0 || unchangedOpenPage(*region, slot) ||
                (region->watched[slot / 64].load(std::memory_order_acquire) & (std::uint64_t{1} << (slot % 64))) != 0u) return false;
            appendChange(prior, page, protectionOf(state));
        }
    }
    const auto finish = [&](bool armed) {
        for (const auto& [address, size, protection] : prior) {
            if (protection == Protection::NoAccess) continue;
            const auto state = protection == Protection::ReadOnly ? PageState::CpuClean : PageState::CpuDirty;
            for (auto page = firstPage(address); page < endPage(address, size); ++page) {
                auto& region = *regionOf(page, false);
                const auto slot = slotOf(page);
                auto& cell = region.states[slot];
                if (cell.load(std::memory_order_acquire) != PageState::Arming) continue;
                if (!armed) {
                    cell.store(state, std::memory_order_release);
                    continue;
                }
                unlist(page);
                forget(region, slot);
                const auto mask = ~(std::uint64_t{1} << (slot % 64));
                region.whole[slot / 64].fetch_and(mask, std::memory_order_acq_rel);
                region.hashed[slot / 64].fetch_and(mask, std::memory_order_acq_rel);
                cell.store(PageState::GpuOwned, std::memory_order_release);
                account(region, slot, state, PageState::GpuOwned);
            }
        }
        return armed;
    };
    for (const auto& [address, size, protection] : prior) {
        if (protection == Protection::NoAccess) continue;
        for (auto page = firstPage(address); page < endPage(address, size); ++page) {
            auto expected = protection == Protection::ReadOnly ? PageState::CpuClean : PageState::CpuDirty;
            auto& region = *regionOf(page, false);
            const auto slot = slotOf(page);
            if (!region.states[slot].compare_exchange_strong(expected, PageState::Arming, std::memory_order_acq_rel)) return finish(false);
            const auto busy = region.opening[slot / 64].load(std::memory_order_acquire) | region.faulted[slot / 64].load(std::memory_order_acquire);
            if ((busy & (std::uint64_t{1} << (slot % 64))) != 0u) return finish(false);
        }
    }
    if (!arm(prior)) return finish(false);
    return finish(true);
}

void PageTable::MarkUnchangedOpen(std::uint64_t page) {
    std::lock_guard lock(mutex);
    const auto p = firstPage(page);
    auto* region = regionOf(p, false);
    if (region == nullptr) return;
    const auto slot = slotOf(p);
    region->unchangedOpen[slot / 64].fetch_or(std::uint64_t{1} << (slot % 64), std::memory_order_acq_rel);
}

bool PageTable::ClearUnchangedOpen(std::uint64_t address, std::uint64_t size) {
    if (size == 0) return false;
    std::lock_guard lock(mutex);
    bool cleared = false;
    for (auto page = firstPage(address); page < endPage(address, size); ++page) {
        auto* region = regionOf(page, false);
        if (region == nullptr) continue;
        const auto slot = slotOf(page);
        const auto bit = std::uint64_t{1} << (slot % 64);
        if ((region->unchangedOpen[slot / 64].fetch_and(~bit, std::memory_order_acq_rel) & bit) != 0) cleared = true;
    }
    return cleared;
}

bool PageTable::UnchangedOpenIn(std::uint64_t address, std::uint64_t size) const {
    if (size == 0) return false;
    const auto end = endPage(address, size);
    for (auto page = firstPage(address); page < end;) {
        const auto* region = tracked(page);
        if (region == nullptr) return false;
        const auto slot = slotOf(page);
        const auto stop = slot + static_cast<std::size_t>(std::min<std::uint64_t>(end - page, RegionPages - slot));
        for (auto at = slot; at < stop;) {
            const auto span = std::min<std::size_t>(stop - at, 64u - at % 64u);
            const auto mask = (span == 64u ? ~std::uint64_t{0} : (std::uint64_t{1} << span) - 1u) << (at % 64u);
            if ((region->unchangedOpen[at / 64].load(std::memory_order_acquire) & mask) != mask) return false;
            at += span;
        }
        page += stop - slot;
    }
    return true;
}

GpuTake PageTable::TakeForGpu(std::uint64_t address, std::uint64_t size, bool takeDirty) {
    GpuTake take;
    if (size == 0) return take;
    const auto append = [](std::vector<DirtyRange>& list, std::uint64_t begin, std::uint64_t end) {
        if (end <= begin) return;
        if (!list.empty() && list.back().address + list.back().size == begin) list.back().size += end - begin;
        else list.push_back({begin, end - begin});
    };
    const auto end = address + size;
    const auto firstWhole = (address + PageBytes - 1) & ~(PageBytes - 1);
    const auto lastWhole = end & ~(PageBytes - 1);
    if (firstWhole >= lastWhole) {
        append(take.open, address, end);
        return take;
    }
    std::lock_guard lock(mutex);
    append(take.open, address, firstWhole);
    static_assert(sizeof(std::atomic<PageState>) == 1);
    constexpr std::uint64_t allOwned = 0x0101010101010101ull * static_cast<std::uint8_t>(PageState::GpuOwned);
    constexpr std::uint64_t allUntracked = 0x0101010101010101ull * static_cast<std::uint8_t>(PageState::Untracked);
    const auto endP = lastWhole / PageBytes;
    for (auto page = firstWhole / PageBytes; page < endP;) {
        auto* region = regionOf(page, false);
        const auto slot = slotOf(page);
        const auto stop = slot + static_cast<std::size_t>(std::min<std::uint64_t>(endP - page, RegionPages - slot));
        const auto base = page - slot;
        page = base + stop;
        if (region == nullptr) {
            append(take.open, (base + slot) * PageBytes, (base + stop) * PageBytes);
            continue;
        }
        const auto takeOne = [&](std::size_t idx, bool needsSettle) {
            const auto curPage = base + idx;
            const auto atBytes = curPage * PageBytes;
            if (needsSettle) settle(*region, curPage, true);
            const auto state = region->states[idx].load(std::memory_order_acquire);
            if (state == PageState::GpuOwned) {
                append(take.owned, atBytes, atBytes + PageBytes);
                return;
            }
            const bool followed = state == PageState::CpuClean || state == PageState::CpuDirty;
            if (!followed || region->busyUntil[idx] != 0 || unchangedOpenPage(*region, idx) || (!takeDirty && state == PageState::CpuDirty)) {
                append(take.open, atBytes, atBytes + PageBytes);
                return;
            }
            unlist(curPage);
            forget(*region, idx);
            const bool dirty = setState(curPage, PageState::GpuOwned) == PageState::CpuDirty;
            if (dirty && !takeDirty) {
                setState(curPage, PageState::CpuDirty);
                list(curPage);
                append(take.open, atBytes, atBytes + PageBytes);
                return;
            }
            if (dirty) append(take.dirty, atBytes, atBytes + PageBytes);
            appendChange(take.changes, curPage, Protection::NoAccess);
            append(take.owned, atBytes, atBytes + PageBytes);
        };
        for (auto at = slot; at < stop;) {
            const auto span = std::min<std::size_t>(stop - at, 64u - at % 64u);
            const auto wordEnd = at + span;
            const auto mask = (span == 64u ? ~std::uint64_t{0} : (std::uint64_t{1} << span) - 1u) << (at % 64u);
            const bool quietWord = ((region->opening[at / 64].load(std::memory_order_acquire) | region->faulted[at / 64].load(std::memory_order_acquire)) & mask) == 0u;
            if (!quietWord) {
                for (auto idx = at; idx < wordEnd; ++idx) takeOne(idx, true);
            } else {
                const auto count = wordEnd - at;
                if (count >= 32u && CpuCacheProfile::AllBytesEqual(&region->states[at], count, static_cast<std::uint8_t>(PageState::GpuOwned))) {
                    append(take.owned, (base + at) * PageBytes, (base + wordEnd) * PageBytes);
                } else if (count >= 32u && CpuCacheProfile::AllBytesEqual(&region->states[at], count, static_cast<std::uint8_t>(PageState::Untracked))) {
                    append(take.open, (base + at) * PageBytes, (base + wordEnd) * PageBytes);
                } else {
                    auto idx = at;
                    for (; idx < wordEnd && idx % 8u != 0u; ++idx) takeOne(idx, false);
                    for (; idx + 8u <= wordEnd; idx += 8u) {
                        std::uint64_t wide = 0;
                        std::memcpy(&wide, &region->states[idx], sizeof(wide));
                        if (wide == allOwned) append(take.owned, (base + idx) * PageBytes, (base + idx + 8u) * PageBytes);
                        else if (wide == allUntracked) append(take.open, (base + idx) * PageBytes, (base + idx + 8u) * PageBytes);
                        else {
                            for (std::size_t j = 0; j < 8u; ++j) takeOne(idx + j, false);
                        }
                    }
                    for (; idx < wordEnd; ++idx) takeOne(idx, false);
                }
            }
            at = wordEnd;
        }
    }
    append(take.open, lastWhole, end);
    return take;
}

std::vector<ProtectionChange> PageTable::MarkDeviceWritten(std::uint64_t address, std::uint64_t size, std::vector<std::uint64_t>* settledDirty) {
    std::lock_guard lock(mutex);
    std::vector<ProtectionChange> changes;
    for (auto page = firstPage(address); page < endPage(address, size); ++page) {
        auto* region = regionOf(page, false);
        if (region == nullptr) continue;
        const auto slot = slotOf(page);
        settle(*region, page, true);
        const auto state = region->states[slot].load(std::memory_order_acquire);
        if (state != PageState::CpuClean && state != PageState::CpuDirty) continue;
        if (state == PageState::CpuDirty) {
            if (settledDirty != nullptr) settledDirty->push_back(page);
            unlist(page);
            setBusy(*region, slot, 0u);
            forget(*region, slot);
            setState(page, PageState::CpuClean);
            appendChange(changes, page, Protection::ReadOnly);
        }
        const auto bit = std::uint64_t{1} << (slot % 64);
        if ((region->unreported[slot / 64] & bit) != 0) {
            region->unreported[slot / 64] &= ~bit;
            --region->unreportedPages;
        }
        region->written[slot / 64] &= ~bit;
        region->device[slot / 64] |= bit;
    }
    return changes;
}

std::vector<DirtyRange> PageTable::GpuOwnedIn(std::uint64_t address, std::uint64_t size) const {
    std::lock_guard lock(mutex);
    std::vector<DirtyRange> ranges;
    if (counts.gpuOwnedPages == 0) return ranges;
    const auto end = endPage(address, size);
    for (auto page = firstPage(address); page < end;) {
        const auto* region = regionOf(page);
        const auto slot = slotOf(page);
        const auto stop = slot + static_cast<std::size_t>(std::min<std::uint64_t>(end - page, RegionPages - slot));
        const auto base = page - slot;
        page = base + stop;
        if (region == nullptr || region->gpuOwnedPages.load(std::memory_order_relaxed) == 0u) continue;
        for (auto at = slot; at < stop; ++at) {
            if (region->states[at] != PageState::GpuOwned) continue;
            const auto found = (base + at) * PageBytes;
            if (!ranges.empty() && ranges.back().address + ranges.back().size == found) ranges.back().size += PageBytes;
            else ranges.push_back({found, PageBytes});
        }
    }
    return ranges;
}

bool PageTable::NoGpuOwnedIn(std::uint64_t address, std::uint64_t bytes) const {
    if (bytes == 0u || gpuOwnedCount.load(std::memory_order_acquire) == 0u) return true;
    const auto end = endPage(address, bytes);
    if ((end - 1u) / RegionPages >= LeafCount * LeafRegions) return false;
    for (auto page = firstPage(address); page < end;) {
        const auto* region = tracked(page);
        const auto slot = slotOf(page);
        const auto stop = slot + static_cast<std::size_t>(std::min<std::uint64_t>(end - page, RegionPages - slot));
        if (region != nullptr && region->gpuOwnedPages.load(std::memory_order_acquire) != 0u) {
            for (auto at = slot; at < stop; ++at) {
                if (region->states[at].load(std::memory_order_acquire) == PageState::GpuOwned) return false;
            }
        }
        page += stop - slot;
    }
    return true;
}

bool PageTable::NoGpuOwnedOrWrittenIn(std::uint64_t address, std::uint64_t bytes) const {
    if (bytes == 0u) return true;
    const bool checkOwned = gpuOwnedCount.load(std::memory_order_acquire) != 0u;
    const bool checkWritten = anyGpuWritten.load(std::memory_order_acquire);
    if (!checkOwned && !checkWritten) return true;
    const auto end = endPage(address, bytes);
    if ((end - 1u) / RegionPages >= LeafCount * LeafRegions) return !checkOwned && !GpuWrittenIn(address, bytes);
    static_assert(sizeof(std::atomic<std::uint64_t>) == sizeof(std::uint64_t));
    for (auto page = firstPage(address); page < end;) {
        const auto* region = tracked(page);
        const auto slot = slotOf(page);
        const auto stop = slot + static_cast<std::size_t>(std::min<std::uint64_t>(end - page, RegionPages - slot));
        page += stop - slot;
        if (region == nullptr) continue;
        if (checkOwned && region->gpuOwnedPages.load(std::memory_order_acquire) != 0u) {
            for (auto at = slot; at < stop; ++at) {
                if (region->states[at].load(std::memory_order_acquire) == PageState::GpuOwned) return false;
            }
        }
        if (checkWritten && region->gpuWrittenPages.load(std::memory_order_acquire) != 0u) {
            auto at = slot;
            if (at < stop && (at % 64u != 0u || stop - at < 64u)) {
                const auto span = std::min<std::size_t>(stop - at, 64u - at % 64u);
                const auto mask = (span == 64u ? ~std::uint64_t{0} : (std::uint64_t{1} << span) - 1u) << (at % 64u);
                if ((region->gpuWritten[at / 64u].load(std::memory_order_acquire) & mask) != 0u) return false;
                at += span;
            }
            const auto fullWords = (stop - at) / 64u;
            if (fullWords >= 4u) {
                if (CpuCacheProfile::AnyBitSet64(reinterpret_cast<const std::uint64_t*>(&region->gpuWritten[at / 64u]), fullWords)) return false;
            } else {
                for (std::size_t w = 0; w < fullWords; ++w) {
                    if (region->gpuWritten[at / 64u + w].load(std::memory_order_acquire) != 0u) return false;
                }
            }
            at += fullWords * 64u;
            if (at < stop) {
                const auto span = stop - at;
                const auto mask = (std::uint64_t{1} << span) - 1u;
                if ((region->gpuWritten[at / 64u].load(std::memory_order_acquire) & mask) != 0u) return false;
            }
        }
    }
    return true;
}

bool PageTable::CpuDirtyTrackedIn(std::uint64_t address, std::uint64_t bytes) const {
    if (bytes == 0u) return false;
    const auto end = endPage(address, bytes);
    if ((end - 1u) / RegionPages >= LeafCount * LeafRegions) return false;
    bool anyDirty = false;
    for (auto page = firstPage(address); page < end;) {
        const auto* region = tracked(page);
        if (region == nullptr) return false;
        const auto slot = slotOf(page);
        const auto stop = slot + static_cast<std::size_t>(std::min<std::uint64_t>(end - page, RegionPages - slot));
        for (auto at = slot; at < stop; ++at) {
            const auto state = region->states[at].load(std::memory_order_acquire);
            if (state == PageState::CpuDirty) {
                anyDirty = true;
            } else if (state != PageState::CpuClean) {
                return false;
            }
        }
        page += stop - slot;
    }
    return anyDirty;
}

bool PageTable::CleanIn(std::uint64_t address, std::uint64_t size) const {
    if (size == 0) return false;
    std::lock_guard lock(mutex);
    return cleanLocked(address, size);
}

bool PageTable::cleanLocked(std::uint64_t address, std::uint64_t size) const {
    if (size == 0) return false;
    static_assert(sizeof(std::atomic<PageState>) == 1);
    constexpr std::uint64_t allClean = 0x0101010101010101ull * static_cast<std::uint8_t>(PageState::CpuClean);
    const auto end = endPage(address, size);
    for (auto page = firstPage(address); page < end;) {
        const auto* region = regionOf(page);
        if (region == nullptr) return false;
        const auto slot = slotOf(page);
        const auto stop = slot + static_cast<std::size_t>(std::min<std::uint64_t>(end - page, RegionPages - slot));
        if (region->watchedPages.load(std::memory_order_relaxed) != 0) {
            for (auto at = slot; at < stop;) {
                const auto span = std::min<std::size_t>(stop - at, 64u - at % 64u);
                const auto mask = (span == 64u ? ~std::uint64_t{0} : (std::uint64_t{1} << span) - 1u) << (at % 64u);
                if ((region->watched[at / 64].load(std::memory_order_relaxed) & mask) != 0) return false;
                at += span;
            }
        }
        if (region->gpuWrittenPages.load(std::memory_order_relaxed) != 0) {
            for (auto at = slot; at < stop;) {
                const auto span = std::min<std::size_t>(stop - at, 64u - at % 64u);
                const auto mask = (span == 64u ? ~std::uint64_t{0} : (std::uint64_t{1} << span) - 1u) << (at % 64u);
                if ((region->gpuWritten[at / 64].load(std::memory_order_relaxed) & mask) != 0) return false;
                at += span;
            }
        }
        auto at = slot;
        for (; at < stop && at % 8u != 0; ++at) {
            if (region->states[at] != PageState::CpuClean) return false;
        }
        for (; at + 8u <= stop; at += 8u) {
            std::uint64_t wide = 0;
            std::memcpy(&wide, &region->states[at], sizeof(wide));
            if (wide != allClean) return false;
        }
        for (; at < stop; ++at) {
            if (region->states[at] != PageState::CpuClean) return false;
        }
        page += stop - slot;
    }
    return true;
}

}
