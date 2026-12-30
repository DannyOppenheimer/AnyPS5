#include "prx/libSceAgcDriver/Unified/src/MemoryCore/Shared.hpp"

namespace AgcDriver::Unified {

std::uint64_t MemoryCore::UploadReadStamp(std::uint64_t address, std::uint64_t size) const {
    const auto stamp = pages.DirtyMutationEpoch();
    if (pages.OpenSharedIn(address, size)) return 0u;
    const auto finished = cleaningsFinished.load(std::memory_order_seq_cst);
    return cleaningsStarted.load(std::memory_order_seq_cst) == finished ? stamp : 0u;
}

void MemoryCore::SettleUploadRead(std::uint64_t address, std::span<std::byte> read, std::uint64_t stamp) {
    if (read.empty() || (stamp != 0u && stamp == pages.DirtyMutationEpoch())) return;
    const auto end = address + read.size();
    for (auto page = address & ~(PageBytes - 1u); page < end; page += PageBytes) {
        if (!isSharedPage(page)) continue;
        const auto first = std::max(address, page);
        const auto last = std::min(end, page + PageBytes);
        MemoryCoreHold lock(mutex);
        readCompared(page, first, read.subspan(static_cast<std::size_t>(first - address), static_cast<std::size_t>(last - first)));
    }
}

void MemoryCore::readCompared(std::uint64_t page, std::uint64_t address, std::span<std::byte> read) {
    for (;;) {
        pages.AwaitOpenings(page, PageBytes);
        const auto state = pages.StateOf(page);
        if (state == PageState::CpuDirty) break;
        const auto* source = reinterpret_cast<const std::byte*>(address);
        if (state != PageState::CpuClean) {
            auto* const current = host.load(std::memory_order_acquire);
            source = current != nullptr ? current->View(address, read.size()) : nullptr;
        }
        if (source == nullptr || !tryCopyGuest(reinterpret_cast<std::uintptr_t>(source), read.data(), read.size())) return;
        if (pages.StateOf(page) != PageState::CpuDirty) return;
    }
    const auto& images = sharedImages();
    const auto found = images.find(page);
    if (found == images.end()) return;
    comparedReads.fetch_add(1, std::memory_order_relaxed);
    const auto first = static_cast<std::size_t>(address - page);
    const auto last = first + read.size();
    std::vector<std::pair<std::size_t, std::size_t>> landed;
    if (const auto stored = landedInShared.find(page); stored != landedInShared.end()) {
        landed = stored->second;
        std::ranges::sort(landed);
    }
    auto cursor = first;
    const auto take = [&](std::size_t stop) {
        if (stop > cursor) std::memcpy(read.data() + (cursor - first), found->second.data() + cursor, stop - cursor);
    };
    for (const auto& [begin, end] : landed) {
        take(std::min(begin, last));
        cursor = std::max(cursor, std::min(end, last));
    }
    take(last);
}

}
