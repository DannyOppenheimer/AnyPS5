#include "prx/libSceAgcDriver/Unified/src/PageTable/Shared.hpp"

namespace AgcDriver::Unified {

void PageTable::unlist(std::uint64_t page) {
    auto* region = regionOf(page, false);
    if (region == nullptr) return;
    const auto slot = slotOf(page);
    auto& word = region->listed[slot / 64];
    const auto bit = std::uint64_t{1} << (slot % 64);
    wake(*region, page);
    const auto prev = word.load(std::memory_order_relaxed);
    if ((prev & bit) == 0) return;
    word.store(prev & ~bit, std::memory_order_release);
    if (region->dirtyPages.fetch_sub(1, std::memory_order_acq_rel) == 1u) maybeClearRegionDirtyLocked(*region);
}

void PageTable::setBusy(Region& region, std::size_t slot, std::uint32_t until) {
    region.busyUntil[slot] = until;
    clearBusyChecked(region, slot);
    const auto bit = std::uint64_t{1} << (slot % 64u);
    if (until != 0u) region.busy[slot / 64u].fetch_or(bit, std::memory_order_release);
    else region.busy[slot / 64u].fetch_and(~bit, std::memory_order_release);
}

void PageTable::account(Region& region, std::size_t slot, PageState state, PageState next) {
    if ((state == PageState::Untracked) != (next == PageState::Untracked)) next == PageState::Untracked ? region.untrackedPages.fetch_add(1, std::memory_order_release) : region.untrackedPages.fetch_sub(1, std::memory_order_release);
    if ((state == PageState::Reserved) != (next == PageState::Reserved)) next == PageState::Reserved ? region.reservedPages.fetch_add(1, std::memory_order_release) : region.reservedPages.fetch_sub(1, std::memory_order_release);
    if (state == PageState::GpuOwned && next != PageState::GpuOwned) {
        --counts.gpuOwnedPages;
        gpuOwnedCount.fetch_sub(1, std::memory_order_release);
        region.gpuOwnedPages.fetch_sub(1, std::memory_order_release);
    }
    if (state != PageState::GpuOwned && next == PageState::GpuOwned) {
        ++counts.gpuOwnedPages;
        gpuOwnedCount.fetch_add(1, std::memory_order_release);
        region.gpuOwnedPages.fetch_add(1, std::memory_order_release);
    }
    const auto followed = [](PageState value) { return value == PageState::CpuClean || value == PageState::CpuDirty; };
    if (followed(state) != followed(next)) followed(next) ? ++region.trackedPages : --region.trackedPages;
    const bool dirtyChanged = (state == PageState::CpuDirty) != (next == PageState::CpuDirty);
    if (dirtyChanged) next == PageState::CpuDirty ? ++region.writablePages : --region.writablePages;
    const auto bit = std::uint64_t{1} << (slot % 64);
    if (dirtyChanged || (!followed(state) && followed(next))) {
        auto& word = region.unreported[slot / 64];
        if ((word & bit) == 0) {
            word |= bit;
            ++region.unreportedPages;
        }
        if (next == PageState::CpuDirty && (state == PageState::Reserved || state == PageState::Untracked)) region.written[slot / 64] &= ~bit;
        else if (next == PageState::CpuDirty) region.written[slot / 64] |= bit;
    }
    if (!followed(next) || next == PageState::CpuDirty) region.device[slot / 64] &= ~bit;
}

void PageTable::settle(Region& region, std::uint64_t page, bool listed) {
    const auto slot = slotOf(page);
    const auto bit = std::uint64_t{1} << (slot % 64);
    while ((region.opening[slot / 64].load(std::memory_order_acquire) & bit) != 0) std::this_thread::yield();
    if ((region.faulted[slot / 64].load(std::memory_order_acquire) & bit) == 0) return;
    ++counts.writeFaults;
    clearBusyChecked(region, slot);
    account(region, slot, PageState::CpuClean, PageState::CpuDirty);
    if (listed && region.states[slot].load(std::memory_order_acquire) == PageState::CpuDirty) list(page);
    if ((region.faulted[slot / 64].fetch_and(~bit, std::memory_order_acq_rel) & bit) != 0u) {
        const auto prevFaulted = region.faultedPages.fetch_sub(1, std::memory_order_acq_rel);
        pendingFaults.fetch_sub(1, std::memory_order_acq_rel);
        if (prevFaulted == 1u) maybeClearRegionDirtyLocked(region);
    }
}

}
