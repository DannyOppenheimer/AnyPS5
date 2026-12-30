#include "prx/libSceAgcDriver/Unified/src/MemoryCoreOwned/Shared.hpp"

namespace AgcDriver::Unified {

void MemoryCore::takeOpenPieces(std::uint64_t address, std::uint64_t bytes, std::uint64_t serial) {
    if (pages.NoGpuOwnedIn(address, bytes)) {
        written.Take(address, bytes, serial);
        return;
    }
    const auto end = address + bytes;
    auto begin = address;
    for (auto at = address; at < end;) {
        const auto next = std::min(end, pageOf(at) + PageBytes);
        if (pages.StateOf(at) == PageState::GpuOwned) {
            if (at > begin) written.Take(begin, at - begin, serial);
            begin = next;
        }
        at = next;
    }
    if (end > begin) written.Take(begin, end - begin, serial);
}

void MemoryCore::openWithPreImage(std::uint64_t page, std::byte* preResolvedView) {
    auto* current = host.load(std::memory_order_acquire);
    auto* view = preResolvedView != nullptr ? preResolvedView : (current != nullptr ? current->View(page, PageBytes) : nullptr);
    if (view != nullptr) {
        std::vector<std::byte> image(PageBytes);
        if (tryCopyGuest(reinterpret_cast<std::uintptr_t>(view), image.data(), PageBytes)) {
            if (isSharedPage(page)) sharedImages()[page] = image;
            preImages[page] = std::move(image);
            activePreImages.store(preImages.size(), std::memory_order_release);
            preImageCount.fetch_add(1, std::memory_order_relaxed);
        } else {
            written.Discard(page, PageBytes);
        }
    } else {
        written.Discard(page, PageBytes);
    }
    consumeEpoch.fetch_add(1, std::memory_order_release);
    writeFaultEpoch.fetch_add(1, std::memory_order_release);
    protector.Apply(pages.Reclaim(page, PageBytes, true));
    consumeEpoch.fetch_add(1, std::memory_order_release);
    writeFaultEpoch.fetch_add(1, std::memory_order_release);
    Events::Shared().Note(page, PageBytes, 0, "pre-image opens");
}

std::uint64_t MemoryCore::applyLandOpenPieces(MemoryHost& current, std::uint64_t page, std::uint64_t begin, std::uint64_t end, std::span<const std::byte> mirror, GpuWritten::Snapshot snapshot, MemoryHost::Mapping mapping, bool staged, std::uint64_t landedSerial) {
    const auto span = end - begin;
    const auto generation = GuestAllocations::GuestAllocationsGeneration_nid_postfix();
    auto* preView = current.PatientView(begin, static_cast<std::size_t>(span));
    MemoryCoreTimedMutex timedMutex(mutex);
    std::unique_lock lock(timedMutex);
    const auto found = preImages.find(page);
    auto* view = preView != nullptr ? preView : current.View(begin, static_cast<std::size_t>(span));
    const auto nowMapping = current.CurrentMapping();
    const bool mappingValid = &current == host.load(std::memory_order_acquire) &&
        (nowMapping == mapping || (nowMapping.second == mapping.second && GuestAllocations::GuestAllocationsMappingUnchanged_nid_no_patch(begin, span, mapping.first, nowMapping.first)));
    if (found == preImages.end() || view == nullptr || !mappingValid) return 0;
    const ViewWriteGuard viewGuard(viewWriteSeq, viewWriteActive);
    std::optional<SideGate::Leading> results(std::in_place, imageGate);
    std::vector<WrittenRange> pieces;
    auto retirement = written.TakeOpen(begin, span, snapshot, pieces);
    auto& before = found->second;
    auto& images = sharedImages();
    const auto sharedIt = images.find(page);
    auto* sharedBefore = sharedIt != images.end() ? sharedIt->second.data() : nullptr;
    const auto currentGeneration = GuestAllocations::GuestAllocationsGeneration_nid_postfix();
    const auto pageView = reinterpret_cast<std::uintptr_t>(view) - static_cast<std::size_t>(begin - page);
    const auto prevIt = landedPages.find(page);
    const LandedPage* prev = (prevIt != landedPages.end() && prevIt->second.view == pageView) ? &prevIt->second : nullptr;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> changes;
    if (prev != nullptr && prev->generation != currentGeneration) {
        std::uint64_t observed = 0;
        if (GuestAllocations::GuestAllocationsChangesSince_nid_no_patch(prev->generation, changes, observed)) {
            std::erase_if(changes, [&](const auto& c) { return c.second <= begin || c.first >= end; });
            std::sort(changes.begin(), changes.end());
        } else {
            prev = nullptr;
        }
    }
    const auto pieceSerial = staged ? landedSerial : snapshot.completed;
    std::uint64_t changed = 0;
    for (const auto& piece : pieces) {
        if (piece.serial > snapshot.completed) continue;
        for (auto at = piece.begin; at < piece.end; ++at) {
            const auto off = static_cast<std::uint16_t>(at - page);
            const auto vOff = static_cast<std::size_t>(at - begin);
            const auto byte = mirror[vOff];
            bool prevValidAt = prev != nullptr;
            if (prevValidAt && !changes.empty()) {
                for (const auto& c : changes) {
                    if (at >= c.first && at < c.second) {
                        prevValidAt = false;
                        break;
                    }
                }
            }
            if (prevValidAt && prev->serialAt(off) > pieceSerial) continue;
            if (byte != before[off]) {
                view[vOff] = byte;
                before[off] = byte;
                if (sharedBefore != nullptr) sharedBefore[off] = byte;
                ++changed;
            } else if (view[vOff] != byte && prevValidAt && testValid(prev->valid, off) && view[vOff] == prev->bytes[off] && before[off] != prev->bytes[off]) {
                view[vOff] = byte;
                before[off] = byte;
                if (sharedBefore != nullptr) sharedBefore[off] = byte;
                ++changed;
            }
        }
    }
    results.reset();
    std::vector<DirtyRange> diffUploads;
    for (std::size_t i = 0; i < static_cast<std::size_t>(span); ++i) {
        if (view[i] == mirror[i]) continue;
        const auto guestAddr = begin + i;
        const auto off = static_cast<std::uint16_t>(guestAddr - page);
        bool prevValidAt = prev != nullptr;
        if (prevValidAt && !changes.empty()) {
            for (const auto& c : changes) {
                if (guestAddr >= c.first && guestAddr < c.second) {
                    prevValidAt = false;
                    break;
                }
            }
        }
        if (prevValidAt && prev->serialAt(off) > pieceSerial) continue;
        if (!diffUploads.empty() && diffUploads.back().address + diffUploads.back().size == guestAddr) {
            ++diffUploads.back().size;
        } else {
            diffUploads.push_back({guestAddr, 1u});
        }
    }
    for (const auto& piece : pieces) {
        if (piece.serial > snapshot.completed) continue;
        recordLandedRange(piece.begin, view + (piece.begin - begin), std::span<const std::byte>(mirror.data() + (piece.begin - begin), static_cast<std::size_t>(piece.end - piece.begin)), pieceSerial, generation);
    }
    retirement.unlock();
    if (changed != 0) Downgrades::WatchTouch("an opened page landing", begin, span);
    if (!written.Any(page, PageBytes)) {
        preImages.erase(found);
        activePreImages.store(preImages.size(), std::memory_order_release);
    }
    diffLandedBytes.fetch_add(changed, std::memory_order_relaxed);
    if (span < PageBytes) {
        smallReads.fetch_add(1, std::memory_order_relaxed);
        smallReadBytes.fetch_add(span, std::memory_order_relaxed);
    }
    if (changed != 0) Events::Shared().NoteCpu(begin, span, "landed pieces");
    const auto uploads = !diffUploads.empty() ? withoutUnlandedWrites(std::move(diffUploads)) : std::vector<DirtyRange>{};
    lock.unlock();
    for (const auto& upload : uploads) current.Upload(upload.address, upload.size);
    return changed;
}

std::uint64_t MemoryCore::landOpenPieces(std::uint64_t page, std::uint64_t completed, std::uint64_t begin, std::uint64_t end, bool notesWriteBack) {
    auto* current = host.load(std::memory_order_acquire);
    if (current == nullptr) return 0;
    begin = std::max(begin, page);
    end = std::min(end, page + PageBytes);
    if (begin >= end) return 0;
    const auto span = end - begin;
    std::vector<std::byte> mirror(static_cast<std::size_t>(span));
    auto mapping = current->CurrentMapping();
    auto snapshot = written.Capture(completed);
    bool staged = false;
    std::uint64_t landedSerial = completed;
    {
        MemoryCoreHold lock(mutex);
        const auto found = preImages.find(page);
        if (found == preImages.end()) return 0;
        if (!written.Any(page, PageBytes)) {
            preImages.erase(found);
            activePreImages.store(preImages.size(), std::memory_order_release);
            return 0;
        }
        const auto pieces = written.In(begin, span);
        if (std::ranges::none_of(pieces, [&](const WrittenRange& piece) { return piece.serial <= completed; })) return 0;
        if (const auto* bytes = stagedPage(page, completed); bytes != nullptr) {
            auto& back = writeBacks.at(page);
            snapshot = back.snapshot;
            mapping = back.mapping;
            landedSerial = back.serial;
            back.serial = 0;
            std::memcpy(mirror.data(), bytes + (begin - page), mirror.size());
            staged = true;
            writeBackLanded.fetch_add(1, std::memory_order_relaxed);
        } else if (notesWriteBack) {
            noteWriteBack(page);
        }
    }
    if (!staged && !timedReadMirror(*current, begin, mirror)) return 0;
    return applyLandOpenPieces(*current, page, begin, end, mirror, snapshot, mapping, staged, landedSerial);
}

std::uint64_t MemoryCore::landOpenBatch(MemoryHost& current, std::span<const OpenCandidate> candidates, std::uint64_t completed, bool notesWriteBack, std::uint64_t& pendingBytes) {
    if (candidates.empty()) return 0;
    if (candidates.size() == 1u) {
        const auto& c = candidates.front();
        const auto landed = landOpenPieces(c.page, completed, c.begin, c.end, notesWriteBack);
        if (landed == 0 && written.Pending(c.begin, c.end - c.begin) > completed) pendingBytes += c.end - c.begin;
        return landed;
    }
    struct PreparedOpen {
        std::uint64_t page = 0;
        std::uint64_t begin = 0;
        std::uint64_t end = 0;
        std::vector<std::byte> mirror;
        GpuWritten::Snapshot snapshot{};
        MemoryHost::Mapping mapping{};
        std::uint64_t landedSerial = 0;
        std::size_t readOffset = 0;
        bool staged = false;
        bool needsRead = false;
        bool ready = false;
    };
    const auto baseMapping = current.CurrentMapping();
    const auto baseSnapshot = written.Capture(completed);
    std::vector<PreparedOpen> prepared;
    prepared.reserve(candidates.size());
    {
        MemoryCoreHold lock(mutex);
        for (const auto& raw : candidates) {
            const auto begin = std::max(raw.begin, raw.page);
            const auto end = std::min(raw.end, raw.page + PageBytes);
            if (begin >= end) continue;
            const auto found = preImages.find(raw.page);
            if (found == preImages.end()) continue;
            if (!written.Any(raw.page, PageBytes)) {
                preImages.erase(found);
                activePreImages.store(preImages.size(), std::memory_order_release);
                continue;
            }
            const auto span = end - begin;
            const auto pieces = written.In(begin, span);
            if (std::ranges::none_of(pieces, [&](const WrittenRange& piece) { return piece.serial <= completed; })) {
                if (written.Pending(begin, span) > completed) pendingBytes += span;
                continue;
            }
            PreparedOpen item;
            item.page = raw.page;
            item.begin = begin;
            item.end = end;
            if (const auto* bytes = stagedPage(raw.page, completed); bytes != nullptr) {
                auto& back = writeBacks.at(raw.page);
                item.snapshot = back.snapshot;
                item.mapping = back.mapping;
                item.landedSerial = back.serial;
                back.serial = 0;
                item.mirror.assign(bytes + (begin - raw.page), bytes + (end - raw.page));
                item.staged = true;
                item.ready = true;
                writeBackLanded.fetch_add(1, std::memory_order_relaxed);
            } else {
                if (notesWriteBack) noteWriteBack(raw.page);
                item.snapshot = baseSnapshot;
                item.mapping = baseMapping;
                item.landedSerial = completed;
                item.needsRead = true;
            }
            prepared.push_back(std::move(item));
        }
    }
    if (prepared.empty()) return 0;
    std::vector<DirtyRange> readRanges;
    std::size_t totalRead = 0;
    for (auto& item : prepared) {
        if (!item.needsRead) continue;
        item.readOffset = totalRead;
        const auto span = item.end - item.begin;
        if (!readRanges.empty() && readRanges.back().address + readRanges.back().size == item.begin) {
            readRanges.back().size += span;
        } else {
            readRanges.push_back({item.begin, span});
        }
        totalRead += static_cast<std::size_t>(span);
    }
    std::vector<std::byte> readBuf;
    if (!readRanges.empty()) {
        readBuf.resize(totalRead);
        if (timedReadMirrorRanges(current, readRanges, readBuf)) {
            for (auto& item : prepared) {
                if (item.needsRead) item.ready = true;
            }
        } else {
            for (auto& item : prepared) {
                if (!item.needsRead) continue;
                item.mirror.resize(static_cast<std::size_t>(item.end - item.begin));
                if (timedReadMirror(current, item.begin, item.mirror)) {
                    item.needsRead = false;
                    item.ready = true;
                }
            }
        }
    }
    std::uint64_t totalChanged = 0;
    for (const auto& item : prepared) {
        if (!item.ready) continue;
        const auto span = static_cast<std::size_t>(item.end - item.begin);
        const auto mirrorSpan = item.needsRead
            ? std::span<const std::byte>(readBuf.data() + item.readOffset, span)
            : std::span<const std::byte>(item.mirror.data(), item.mirror.size());
        const auto landed = applyLandOpenPieces(current, item.page, item.begin, item.end, mirrorSpan, item.snapshot, item.mapping, item.staged, item.landedSerial);
        if (landed == 0 && written.Pending(item.begin, item.end - item.begin) > completed) pendingBytes += item.end - item.begin;
        totalChanged += landed;
    }
    return totalChanged;
}

void MemoryCore::noteHot(std::uint64_t page) {
    for (auto& entry : hot) {
        if (entry.page != page) continue;
        entry.life = HotLifetime;
        return;
    }
    if (hot.size() < HotPages) {
        hot.push_back({page, HotLifetime});
        hotCount.store(hot.size(), std::memory_order_release);
        return;
    }
    *std::ranges::min_element(hot, {}, &Hot::life) = {page, HotLifetime};
}

}
