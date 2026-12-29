#include "prx/libSceAgcDriver/Unified/src/MemoryCoreOwned/Shared.hpp"

namespace AgcDriver::Unified {

void MemoryCore::FlushGpuWrites(std::uint64_t address, std::uint64_t size) {
    const bool holdsOwned = !pages.NoGpuOwnedIn(address, size);
    if (size == 0 || (!holdsOwned && !written.Any(address, size)) || pages.UnchangedOpenIn(address, size)) return;
    auto* current = host.load(std::memory_order_acquire);
    if (current == nullptr) return;
    flushes.fetch_add(1, std::memory_order_relaxed);
    constexpr std::size_t FlushRunPages = 256;
    const auto end = size > std::numeric_limits<std::uint64_t>::max() - address ? std::numeric_limits<std::uint64_t>::max() : address + size;
    const auto firstPage = pageOf(address);
    const auto lastPage = pageOf(end - 1u);
    const auto span = (lastPage - firstPage) <= std::numeric_limits<std::uint64_t>::max() - PageBytes ? (lastPage - firstPage) + PageBytes : std::numeric_limits<std::uint64_t>::max() - firstPage;
    const auto pieces = written.In(firstPage, span);
    if (pieces.empty() && !holdsOwned) return;
    const auto completed = current->Completed();
    const bool notesWriteBack = size <= WriteBackNoteBytes;
    const auto landFallbackOpen = [&](std::span<const std::uint64_t> fallbackPages) {
        if (fallbackPages.empty()) return;
        std::vector<OpenCandidate> batch;
        batch.reserve(fallbackPages.size());
        const bool small = size <= SmallReadBytes;
        for (const auto page : fallbackPages) {
            if (page < firstPage || page > lastPage) continue;
            if (pages.UnchangedOpenIn(page, PageBytes) || !written.Any(page, PageBytes)) continue;
            const auto pageEnd = page <= std::numeric_limits<std::uint64_t>::max() - PageBytes ? page + PageBytes : std::numeric_limits<std::uint64_t>::max();
            batch.push_back({page, small ? std::max(address, page) : page, small ? std::min(end, pageEnd) : pageEnd});
        }
        if (batch.empty()) return;
        std::uint64_t fallbackPending = 0;
        const auto nowCompleted = current->Completed();
        static_cast<void>(landOpenBatch(*current, batch, nowCompleted, notesWriteBack || batch.size() <= WriteBackNotePages, fallbackPending));
        if (fallbackPending != 0u) flushPendingBytes.fetch_add(fallbackPending, std::memory_order_relaxed);
    };
    std::vector<std::uint64_t> candidateOwned;
    std::vector<OpenCandidate> openCandidates;
    std::uint64_t pendingBytes = 0;
    std::size_t pieceIndex = 0;
    for (auto page = firstPage; pieceIndex < pieces.size() && page <= lastPage;) {
        if (pieces[pieceIndex].end <= page) {
            ++pieceIndex;
            continue;
        }
        const auto piecePage = pageOf(pieces[pieceIndex].begin);
        if (piecePage > page) page = piecePage;
        if (page > lastPage) break;
        const auto pageEnd = page <= std::numeric_limits<std::uint64_t>::max() - PageBytes ? page + PageBytes : std::numeric_limits<std::uint64_t>::max();
        std::uint64_t pageMaxSerial = 0;
        std::size_t scan = pieceIndex;
        while (scan < pieces.size() && pieces[scan].begin < pageEnd) {
            pageMaxSerial = std::max(pageMaxSerial, pieces[scan].serial);
            ++scan;
        }
        if (!pages.UnchangedOpenIn(page, PageBytes)) {
            if (pages.StateOf(page) == PageState::GpuOwned) {
                if (pageMaxSerial > completed) {
                    pendingBytes += PageBytes;
                } else {
                    candidateOwned.push_back(page);
                }
            } else {
                const bool small = size <= SmallReadBytes;
                const auto begin = small ? std::max(address, page) : page;
                const auto stop = small ? std::min(end, pageEnd) : pageEnd;
                bool subHasCompleted = false;
                std::uint64_t subMaxSerial = 0;
                for (std::size_t j = pieceIndex; j < scan; ++j) {
                    if (pieces[j].end <= begin || pieces[j].begin >= stop) continue;
                    subMaxSerial = std::max(subMaxSerial, pieces[j].serial);
                    if (pieces[j].serial <= completed) subHasCompleted = true;
                }
                if (subHasCompleted) {
                    openCandidates.push_back({page, begin, stop});
                } else if (subMaxSerial > completed) {
                    pendingBytes += stop - begin;
                }
            }
        }
        if (page == lastPage) break;
        page += PageBytes;
    }
    if (holdsOwned) {
        const auto held = candidateOwned.size();
        for (auto page = firstPage;; page += PageBytes) {
            if (pages.StateOf(page) == PageState::GpuOwned && !pages.UnchangedOpenIn(page, PageBytes) && !written.Any(page, PageBytes)) candidateOwned.push_back(page);
            if (page == lastPage) break;
        }
        if (held != 0u && candidateOwned.size() != held) std::ranges::sort(candidateOwned);
    }
    if (!openCandidates.empty()) {
        static_cast<void>(landOpenBatch(*current, openCandidates, completed, notesWriteBack || openCandidates.size() <= WriteBackNotePages, pendingBytes));
    }
    if (pendingBytes != 0u) flushPendingBytes.fetch_add(pendingBytes, std::memory_order_relaxed);
    if (candidateOwned.empty()) return;
    if (inFlightFlushCount.load(std::memory_order_acquire) != 0u) {
        std::unique_lock waitLock(flushWaitMutex);
        const auto overlapsCandidate = [&] {
            for (const auto& active : inFlightFlushes) {
                for (const auto page : candidateOwned) {
                    if (page >= active.begin && page < active.end) return true;
                }
            }
            return false;
        };
        if (overlapsCandidate()) {
            flushWaitCv.wait(waitLock, [&] { return !overlapsCandidate(); });
            waitLock.unlock();
            std::vector<std::uint64_t> remaining;
            std::vector<std::uint64_t> transitioned;
            remaining.reserve(candidateOwned.size());
            for (const auto page : candidateOwned) {
                if (pages.StateOf(page) == PageState::GpuOwned) remaining.push_back(page);
                else transitioned.push_back(page);
            }
            candidateOwned = std::move(remaining);
            landFallbackOpen(transitioned);
            if (candidateOwned.empty()) {
                return;
            }
        }
    }
    const bool hasWriteBacks = writeBackCount.load(std::memory_order_acquire) != 0u;
    std::vector<std::byte*> stagedViews;
    if (hasWriteBacks && candidateOwned.size() <= 16u) {
        stagedViews.resize(candidateOwned.size(), nullptr);
        for (std::size_t index = 0; index < candidateOwned.size(); ++index) stagedViews[index] = current->PatientView(candidateOwned[index], PageBytes);
    }
    const bool noteOwnedWriteBack = notesWriteBack || candidateOwned.size() <= WriteBackNotePages;
    std::vector<std::uint64_t> landable;
    landable.reserve(candidateOwned.size());
    std::vector<std::uint64_t> lockTransitioned;
    std::uint64_t lockedPending = 0;
    {
        MemoryCoreHold lock(mutex);
        const auto lockedCompleted = current->Completed();
        const bool tryStaged = writeBackCount.load(std::memory_order_relaxed) != 0u;
        std::vector<ProtectionChange> stagedChanges;
        for (std::size_t index = 0; index < candidateOwned.size(); ++index) {
            const auto page = candidateOwned[index];
            if (pages.StateOf(page) != PageState::GpuOwned) {
                lockTransitioned.push_back(page);
                continue;
            }
            if (written.Pending(page, PageBytes) > lockedCompleted) {
                lockedPending += PageBytes;
                continue;
            }
            auto* preView = index < stagedViews.size() ? stagedViews[index] : nullptr;
            const bool landed = tryStaged && landStaged(page, lockedCompleted, *current, false, false, {}, preView, &stagedChanges);
            if (landed) continue;
            if (noteOwnedWriteBack) noteWriteBack(page);
            landable.push_back(page);
        }
        applyStagedReclaimChanges(stagedChanges);
        if (!landable.empty() && landable.size() < MemoryCore::ReadAroundPages && MemoryCore::ReadAroundPages > ReadAheadPages) {
            const auto lands = [&](std::uint64_t p) { return pages.StateOf(p) == PageState::GpuOwned && written.Any(p, PageBytes) && written.Pending(p, PageBytes) <= lockedCompleted; };
            while (landable.size() < MemoryCore::ReadAroundPages && lands(landable.back() + PageBytes)) landable.push_back(landable.back() + PageBytes);
            std::vector<std::uint64_t> before;
            for (auto p = landable.front(); landable.size() + before.size() < MemoryCore::ReadAroundPages && p >= PageBytes && lands(p - PageBytes); p -= PageBytes) before.push_back(p - PageBytes);
            landable.insert(landable.begin(), before.rbegin(), before.rend());
        }
    }
    if (lockedPending != 0u) flushPendingBytes.fetch_add(lockedPending, std::memory_order_relaxed);
    landFallbackOpen(lockTransitioned);
    if (landable.empty()) return;
    struct InFlightGuard {
        MemoryCore* owner = nullptr;
        std::uint64_t token = 0;
        InFlightGuard() = default;
        InFlightGuard(const InFlightGuard&) = delete;
        InFlightGuard& operator=(const InFlightGuard&) = delete;
        ~InFlightGuard() {
            if (owner == nullptr || token == 0u) return;
            {
                std::lock_guard lock(owner->flushWaitMutex);
                std::erase_if(owner->inFlightFlushes, [&](const InFlightFlush& active) { return active.token == token; });
                owner->inFlightFlushCount.store(owner->inFlightFlushes.size(), std::memory_order_release);
            }
            owner->flushWaitCv.notify_all();
        }
    };
    std::vector<std::byte> mirror;
    for (std::size_t first = 0; first < landable.size();) {
        const auto chunkLimit = std::min(landable.size(), first + FlushRunPages);
        std::vector<std::pair<std::uint64_t, std::uint64_t>> chunkRuns;
        while (first < chunkLimit) {
            auto last = first + 1;
            while (last < chunkLimit && landable[last] == landable[last - 1] + PageBytes) ++last;
            chunkRuns.emplace_back(landable[first], landable[first] + (last - first) * PageBytes);
            first = last;
        }
        std::vector<std::uint64_t> postTransitioned;
        {
            InFlightGuard guard;
            {
                std::unique_lock waitLock(flushWaitMutex);
                const auto overlapsChunk = [&] {
                    for (const auto& [runBegin, runEnd] : chunkRuns) {
                        for (const auto& active : inFlightFlushes) {
                            if (active.begin < runEnd && runBegin < active.end) return true;
                        }
                    }
                    return false;
                };
                if (overlapsChunk()) flushWaitCv.wait(waitLock, [&] { return !overlapsChunk(); });
                std::vector<std::pair<std::uint64_t, std::uint64_t>> activeRuns;
                activeRuns.reserve(chunkRuns.size());
                for (auto [run, runEnd] : chunkRuns) {
                    while (run < runEnd && pages.StateOf(run) != PageState::GpuOwned) {
                        postTransitioned.push_back(run);
                        run += PageBytes;
                    }
                    while (runEnd > run && pages.StateOf(runEnd - PageBytes) != PageState::GpuOwned) {
                        runEnd -= PageBytes;
                        postTransitioned.push_back(runEnd);
                    }
                    if (run < runEnd) activeRuns.emplace_back(run, runEnd);
                }
                chunkRuns = std::move(activeRuns);
                if (chunkRuns.empty()) {
                    waitLock.unlock();
                    landFallbackOpen(postTransitioned);
                    continue;
                }
                const auto token = nextFlushToken.fetch_add(1, std::memory_order_relaxed);
                for (const auto& [runBegin, runEnd] : chunkRuns) inFlightFlushes.push_back({runBegin, runEnd, token});
                inFlightFlushCount.store(inFlightFlushes.size(), std::memory_order_release);
                guard.owner = this;
                guard.token = token;
            }
            std::vector<DirtyRange> readRanges;
            readRanges.reserve(chunkRuns.size());
            std::size_t totalPages = 0;
            for (const auto& [runBegin, runEnd] : chunkRuns) {
                readRanges.push_back({runBegin, runEnd - runBegin});
                totalPages += static_cast<std::size_t>((runEnd - runBegin) / PageBytes);
            }
            mirror.resize(totalPages * PageBytes);
            const auto mapping = current->CurrentMapping();
            const auto snapshot = written.Capture(current->Completed());
            bool readOk = false;
            if (readRanges.size() == 1u) {
                readOk = timedReadMirror(*current, readRanges.front().address, mirror);
            } else {
                readOk = timedReadMirrorRanges(*current, readRanges, mirror);
            }
            if (readOk) {
                std::vector<std::byte*> views(totalPages, nullptr);
                std::size_t viewIdx = 0;
                for (const auto& [runBegin, runEnd] : chunkRuns) {
                    for (auto page = runBegin; page < runEnd; page += PageBytes) {
                        views[viewIdx++] = current->PatientView(page, PageBytes);
                    }
                }
                {
                    MemoryCoreHold lock(mutex);
                    if (current == host.load(std::memory_order_acquire)) {
                        const auto generation = GuestAllocations::GuestAllocationsGeneration_nid_postfix();
                        const auto nowMapping = current->CurrentMapping();
                        std::vector<ProtectionChange> changes;
                        std::size_t pageIdx = 0;
                        for (const auto& [runBegin, runEnd] : chunkRuns) {
                            for (auto page = runBegin; page < runEnd; page += PageBytes, ++pageIdx) {
                                if (pages.StateOf(page) != PageState::GpuOwned) {
                                    postTransitioned.push_back(page);
                                    continue;
                                }
                                const bool mappingValid = nowMapping == mapping || (nowMapping.second == mapping.second && GuestAllocations::GuestAllocationsMappingUnchanged_nid_no_patch(page, PageBytes, mapping.first, nowMapping.first));
                                if (!mappingValid) continue;
                                auto* view = views[pageIdx] != nullptr ? views[pageIdx] : current->View(page, PageBytes);
                                if (view == nullptr) continue;
                                Downgrades::WatchTouch("a GPU-owned page landing on a flush", page, PageBytes);
                                auto retirement = written.TakeForRead(page, PageBytes, snapshot);
                                if (!retirement) continue;
                                const auto* mirrorPage = mirror.data() + pageIdx * PageBytes;
                                landWholePageThrough(page, view, mirrorPage, snapshot.completed, generation);
                                sharedPreImages.erase(page);
                                const auto reclaimed = pages.Reclaim(page, PageBytes, false);
                                retirement.unlock();
                                changes.insert(changes.end(), reclaimed.begin(), reclaimed.end());
                                ownedLandedBytes.fetch_add(PageBytes, std::memory_order_relaxed);
                            }
                        }
                        tryPromoteToWatch(changes);
                        protector.Apply(changes);
                    }
                }
            } else if (readRanges.size() > 1u) {
                for (const auto& [runBegin, runEnd] : chunkRuns) {
                    const auto count = static_cast<std::size_t>((runEnd - runBegin) / PageBytes);
                    mirror.resize(count * PageBytes);
                    const auto subMapping = current->CurrentMapping();
                    const auto subSnapshot = written.Capture(current->Completed());
                    if (!timedReadMirror(*current, runBegin, mirror)) continue;
                    std::vector<std::byte*> views(count, nullptr);
                    for (std::size_t index = 0; index < count; ++index) views[index] = current->PatientView(runBegin + index * PageBytes, PageBytes);
                    MemoryCoreHold lock(mutex);
                    if (current != host.load(std::memory_order_acquire)) break;
                    const auto generation = GuestAllocations::GuestAllocationsGeneration_nid_postfix();
                    const auto nowMapping = current->CurrentMapping();
                    std::vector<ProtectionChange> changes;
                    for (std::size_t index = 0; index < count; ++index) {
                        const auto page = runBegin + index * PageBytes;
                        if (pages.StateOf(page) != PageState::GpuOwned) {
                            postTransitioned.push_back(page);
                            continue;
                        }
                        const bool mappingValid = nowMapping == subMapping || (nowMapping.second == subMapping.second && GuestAllocations::GuestAllocationsMappingUnchanged_nid_no_patch(page, PageBytes, subMapping.first, nowMapping.first));
                        if (!mappingValid) continue;
                        auto* view = views[index] != nullptr ? views[index] : current->View(page, PageBytes);
                        if (view == nullptr) continue;
                        Downgrades::WatchTouch("a GPU-owned page landing on a flush", page, PageBytes);
                        auto retirement = written.TakeForRead(page, PageBytes, subSnapshot);
                        if (!retirement) continue;
                        const auto* mirrorPage = mirror.data() + index * PageBytes;
                        landWholePageThrough(page, view, mirrorPage, subSnapshot.completed, generation);
                        sharedPreImages.erase(page);
                        const auto reclaimed = pages.Reclaim(page, PageBytes, false);
                        retirement.unlock();
                        changes.insert(changes.end(), reclaimed.begin(), reclaimed.end());
                        ownedLandedBytes.fetch_add(PageBytes, std::memory_order_relaxed);
                    }
                    tryPromoteToWatch(changes);
                    protector.Apply(changes);
                }
            }
        }
        landFallbackOpen(postTransitioned);
    }
}

}
