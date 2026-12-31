#include "prx/libSceAgcDriver/Unified/src/MemoryCore/Shared.hpp"

namespace AgcDriver::Unified {

namespace {

struct OpenHostWrites {
    static constexpr std::size_t Entries = 32;
    static constexpr std::uint64_t Overlapped = ~std::uint64_t{0};
    struct Entry {
        std::uint64_t address = 0;
        std::uint64_t size = 0;
        std::uint64_t cleanings = 0;
    };
    std::array<Entry, Entries> entries{};
    std::size_t next = 0;
};

OpenHostWrites& openHostWrites() {
    static FastTls<OpenHostWrites> tls;
    return tls.Get();
}

}

bool MemoryCore::PrepareHostWrite(std::uint64_t address, std::uint64_t size) {
    if (size == 0) return true;
#ifdef __linux__
    if (CoreMutex::HeldByThisThread()) return false;
#endif
    if (address + size < address) return false;
    const auto firstPage = address & ~(PageBytes - 1);
    const auto lastPage = (address + size - 1u) & ~(PageBytes - 1);
    const auto span = lastPage - firstPage + PageBytes;
    if (written.NeedsHostSettle(firstPage, span)) {
        auto* current = host.load(std::memory_order_acquire);
        if (current == nullptr || current->Bypass() || CoreMutex::HeldByThisThread() ||
            std::this_thread::get_id() == resolverThread || !SettleGpuWrites(firstPage, span)) return false;
    } else if (!pages.NoGpuOwnedIn(address, size) && written.Any(firstPage, span)) {
        auto* current = host.load(std::memory_order_acquire);
        if (current != nullptr && !current->Bypass() && !CoreMutex::HeldByThisThread() && std::this_thread::get_id() != resolverThread) {
            FlushGpuWrites(firstPage, span);
            hostWritesLanded.fetch_add(1, std::memory_order_relaxed);
        }
    }
    InvalidateBusyCheckedIn(firstPage, span);
    writeFaultEpoch.fetch_add(1, std::memory_order_release);
    Downgrades::WatchTouch("a host write", address, size);
    Events::Shared().NoteCpu(address, size, "host writes");
    const auto end = address + size;
    std::vector<std::pair<std::uint64_t, std::byte*>> resolvedViews;
    if (auto* current = host.load(std::memory_order_acquire); current != nullptr && !pages.NoGpuOwnedIn(address, size)) {
        for (auto page = firstPage; page < end; page += PageBytes) {
            if (pages.StateOf(page) == PageState::GpuOwned) resolvedViews.emplace_back(page, current->PatientView(page, PageBytes));
        }
    }
    const auto viewFor = [&](std::uint64_t page) -> std::byte* {
        for (const auto& [at, view] : resolvedViews) {
            if (at == page) return view;
        }
        return nullptr;
    };
    MemoryCoreHold lock(mutex);
    if (written.NeedsHostSettle(firstPage, span)) return false;
    std::vector<ProtectionChange> changes;
    for (auto page = firstPage; page < end; page += PageBytes) {
        const auto state = pages.StateOf(page);
        if (state == PageState::GpuOwned) {
            openWithPreImage(page, viewFor(page));
            hostWritesOpened.fetch_add(1, std::memory_order_relaxed);
            continue;
        }
        if (state == PageState::CpuDirty) pages.NoteWriteProof(page);
        if (state == PageState::CpuClean && pages.HandleWrite(page, changes)) hostWritesOpened.fetch_add(1, std::memory_order_relaxed);
        if (pages.OpeningForWrite(page)) {
            pages.AwaitOpenings(page, PageBytes);
#ifdef __linux__
            GuestArena::GuestArenaAssistHostOpen_nid_no_patch(page, address, size);
#endif
        }
    }
    if (anySharedPage()) {
        for (const auto& change : changes) {
            for (auto at = change.address; at < change.address + change.size; at += PageBytes) keepSharedPreImage(at);
        }
    }
    protector.Apply(changes);
    InvalidateBusyCheckedIn(firstPage, span);
    writeFaultEpoch.fetch_add(1, std::memory_order_release);
    return true;
}

bool MemoryCore::TryPrepareHostWrite(std::uint64_t address, std::uint64_t size) {
    const auto note = [&](FastHostWrite kind) { fastHostWrites[static_cast<std::size_t>(kind)].fetch_add(1, std::memory_order_relaxed); };
    if (size == 0) return true;
    if (written.MayNeedHostSettle(address, size)) {
        note(FastHostWrite::Locked);
        return false;
    }
    const auto end = address + size;
    const auto shared = [&](std::uint64_t page) { return isSharedPage(page); };
    const auto raced = [&](PageState state, std::uint64_t page) {
        if (state == PageState::CpuDirty && pages.OpeningForWrite(page) && !CoreMutex::HeldByThisThread()) {
            note(FastHostWrite::Raced);
            return true;
        }
        return false;
    };
    bool opens = false;
    bool anyTracked = false;
    for (auto page = address & ~(PageBytes - 1); page < end; page += PageBytes) {
        const auto state = pages.StateOf(page);
        if (state == PageState::GpuOwned || state == PageState::Arming) {
            note(FastHostWrite::GpuOwned);
            return false;
        }
        if (raced(state, page)) return false;
        if (state == PageState::Untracked || state == PageState::Reserved) continue;
        anyTracked = true;
        if (state != PageState::CpuClean) {
            pages.NoteWriteProof(page);
            continue;
        }
        if (shared(page)) {
            note(FastHostWrite::Shared);
            return false;
        }
        opens = true;
    }
    if (opens || anyTracked) {
        InvalidateBusyCheckedIn(address, size);
    }
    if (anyTracked) {
        writeFaultEpoch.fetch_add(1, std::memory_order_release);
    }
    Downgrades::WatchTouch("a host write", address, size);
    Events::Shared().NoteCpu(address, size, "host writes");
    if (!opens) {
        note(FastHostWrite::Ready);
        return true;
    }
    for (auto page = address & ~(PageBytes - 1); page < end; page += PageBytes) {
        for (int attempt = 0;; ++attempt) {
            const auto state = pages.StateOf(page);
            if (state == PageState::GpuOwned || state == PageState::Arming || attempt == 4) {
                note(state == PageState::GpuOwned ? FastHostWrite::GpuOwned : FastHostWrite::Raced);
                return false;
            }
            if (raced(state, page)) return false;
            if (state != PageState::CpuClean) break;
            if (shared(page)) {
                note(FastHostWrite::Shared);
                return false;
            }
            const RaisesHeld raises;
            if (!pages.BeginWriteFault(page)) continue;
            struct FinishOpening {
                PageTable& pages;
                std::uint64_t page;
                bool opened = false;
                ~FinishOpening() { pages.EndWriteFault(page, opened); }
            } finish{pages, page};
            finish.opened = protector.Open(page, PageBytes);
            if (!finish.opened) return false;
            hostWritesOpened.fetch_add(1, std::memory_order_relaxed);
            break;
        }
    }
    InvalidateBusyCheckedIn(address, size);
    writeFaultEpoch.fetch_add(1, std::memory_order_release);
    note(FastHostWrite::Opened);
    return true;
}

void MemoryCore::NoteHostWriteBegin(std::uint64_t address, std::uint64_t size) {
    if (size == 0) return;
    const auto finished = cleaningsFinished.load(std::memory_order_seq_cst);
    const auto started = cleaningsStarted.load(std::memory_order_seq_cst);
    auto& open = openHostWrites();
    open.entries[open.next++ % OpenHostWrites::Entries] = {address, size, started == finished ? started : OpenHostWrites::Overlapped};
}

void MemoryCore::FinishHostWrite(std::uint64_t address, std::uint64_t size) {
    if (size == 0 || address + size < address || CoreMutex::HeldByThisThread()) return;
    auto& open = openHostWrites();
    auto began = OpenHostWrites::Overlapped;
    for (std::size_t back = 1; back <= OpenHostWrites::Entries; ++back) {
        auto& entry = open.entries[(open.next - back) % OpenHostWrites::Entries];
        if (entry.size != size || entry.address != address) continue;
        began = entry.cleanings;
        entry = {};
        break;
    }
    if (began != OpenHostWrites::Overlapped && cleaningsStarted.load(std::memory_order_seq_cst) == began) return;
    const auto firstPage = address & ~(PageBytes - 1);
    const auto end = address + size;
    bool tracked = false;
    bool reopens = false;
    for (auto page = firstPage; page < end && !reopens; page += PageBytes) {
        const auto state = pages.StateOf(page);
        tracked = tracked || state == PageState::CpuClean || state == PageState::CpuDirty;
        reopens = state == PageState::CpuClean || (state == PageState::CpuDirty && (isSharedPage(page) || pages.OpenedAsNeighbour(page)));
    }
    if (!tracked) return;
    if (reopens) {
        MemoryCoreHold lock(mutex);
        std::vector<ProtectionChange> changes;
        for (auto page = firstPage; page < end; page += PageBytes) {
            const auto state = pages.StateOf(page);
            if (state != PageState::CpuClean && state != PageState::CpuDirty) continue;
            const auto first = std::max(page, address) - page;
            const auto last = std::min(page + PageBytes, end) - page;
            if (state == PageState::CpuClean) static_cast<void>(pages.HandleWrite(page, changes));
            else pages.NoteWriteProof(page);
            pages.NoteWrittenNeighbour(page);
            if (!isSharedPage(page)) continue;
            if (state == PageState::CpuClean) keepSharedPreImage(page);
            noteStoredIn(landedInShared[page], static_cast<std::size_t>(first), static_cast<std::size_t>(last));
        }
        protector.Apply(changes);
        consumeEpoch.fetch_add(1, std::memory_order_release);
    }
    InvalidateBusyCheckedIn(firstPage, end - firstPage);
    writeFaultEpoch.fetch_add(1, std::memory_order_release);
    if (reopens) hostWritesReopened.fetch_add(1, std::memory_order_relaxed);
    Downgrades::WatchTouch("a host write finished after a consume", address, size);
    Events::Shared().NoteCpu(address, size, "host writes");
}

std::array<std::uint64_t, static_cast<std::size_t>(MemoryCore::FastHostWrite::Count)> MemoryCore::FastHostWriteCounts() const {
    std::array<std::uint64_t, static_cast<std::size_t>(FastHostWrite::Count)> counts{};
    for (std::size_t index = 0; index < counts.size(); ++index) counts[index] = fastHostWrites[index].load(std::memory_order_relaxed);
    return counts;
}

}
