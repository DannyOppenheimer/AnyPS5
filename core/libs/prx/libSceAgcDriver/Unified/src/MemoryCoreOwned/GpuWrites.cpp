#include "prx/libSceAgcDriver/Unified/src/MemoryCoreOwned/Shared.hpp"

namespace AgcDriver::Unified {

void WriteFaultMessage(const char* format, ...) {
    char line[512];
    va_list args;
    va_start(args, format);
    const auto n = std::vsnprintf(line, sizeof(line), format, args);
    va_end(args);
    if (n <= 0) return;
    const auto bytes = std::min(static_cast<std::size_t>(n), sizeof(line) - 1);
#ifdef _WIN32
    const auto handle = GetStdHandle(STD_ERROR_HANDLE);
    DWORD written = 0;
    if (handle != nullptr && handle != INVALID_HANDLE_VALUE) WriteFile(handle, line, static_cast<DWORD>(bytes), &written, nullptr);
#else
    const auto written = ::write(STDERR_FILENO, line, bytes);
    static_cast<void>(written);
#endif
}

namespace {

enum class OpenTakes { Locked, Open, Compare };

OpenTakes openTakes() {
    static const OpenTakes mode = [] {
        const char* value = std::getenv("APS5_RECODE_OPEN_TAKE_LOCKED");
        if (value == nullptr || std::string_view(value) == "0") return OpenTakes::Open;
        return std::string_view(value) == "compare" ? OpenTakes::Compare : OpenTakes::Locked;
    }();
    return mode;
}

}

MemoryCore::OpensOwnedReads::OpensOwnedReads() : previous(opensOwnedReads) {
    opensOwnedReads = true;
}

MemoryCore::OpensOwnedReads::~OpensOwnedReads() {
    opensOwnedReads = previous;
}

MemoryCore::~MemoryCore() {
    {
        std::lock_guard lock(parkMutex);
        resolverStop = true;
    }
    parkSignal.notify_all();
    if (resolver.joinable()) resolver.join();
}

void MemoryCore::SetHost(MemoryHost* next) {
    host.store(next, std::memory_order_release);
    if (next == nullptr) return;
    std::lock_guard lock(parkMutex);
    if (resolverStarted) return;
    resolverStarted = true;
    resolver = std::thread([this] { resolverLoop(); });
    resolverThread = resolver.get_id();
}

bool MemoryCore::TryNotePlaneWrites(std::span<const DirtyRange> planes, std::uint64_t serial) {
    auto* current = host.load(std::memory_order_acquire);
    if (serial == 0u || current == nullptr || planes.empty()) return false;
    for (const auto& [address, size] : planes) {
        if (size == 0u || address + size < address || !current->PatientView(address, static_cast<std::size_t>(size))) return false;
    }
    MemoryCoreHold lock(mutex);
    if (!pages.TryOwnPlanes(planes, [this](std::span<const ProtectionChange> prior) {
            return protector.ArmPlanes(prior);
        })) return false;
    for (auto prev = lastGpuWriteSerial.load(std::memory_order_relaxed); serial > prev && !lastGpuWriteSerial.compare_exchange_weak(prev, serial, std::memory_order_release, std::memory_order_relaxed);) {
    }
    for (const auto& [address, size] : planes) {
        if (!writeBacks.empty() || !preImages.empty()) {
            for (auto page = address; page < address + size; page += PageBytes) {
                preImages.erase(page);
                if (const auto back = writeBacks.find(page); back != writeBacks.end()) back->second.serial = 0;
            }
            activePreImages.store(preImages.size(), std::memory_order_release);
        }
        written.Note(address, size, serial, WritePolicy::SettleBeforeHostWrite);
        ownedPages.fetch_add(size / PageBytes, std::memory_order_relaxed);
    }
    readableGen.fetch_add(1, std::memory_order_release);
    return true;
}

GpuWriteMark MemoryCore::NoteGpuWrite(std::uint64_t address, std::uint64_t size, std::uint64_t serial, bool takeDirty) {
    GpuWriteMark mark;
    if (size == 0) return mark;
    for (auto prev = lastGpuWriteSerial.load(std::memory_order_relaxed); serial > prev && !lastGpuWriteSerial.compare_exchange_weak(prev, serial, std::memory_order_release, std::memory_order_relaxed);) {
    }
    auto* current = host.load(std::memory_order_acquire);
    const bool hasPatientView = current != nullptr && current->PatientView(address, static_cast<std::size_t>(size)) != nullptr;
    if (current != nullptr && pages.GpuOwnedQuiet(address, size)) {
        const bool fullyViewed = hasPatientView || current->FullyViewed(address, size);
        if (fullyViewed) {
            mark.sequence = written.Note(address, size, serial, WritePolicy::Normal, &mark.hadEarlierWrite);
            if (ReadbackAhead::Enabled()) std::atomic_thread_fence(std::memory_order_seq_cst);
            if (!pages.GpuOwnedQuiet(address, size)) {
                quietRetakes.fetch_add(1, std::memory_order_relaxed);
                if (hasPatientView) {
                    takeViewed(mark, address, size, takeDirty);
                } else {
                    for (const auto& piece : current->ViewedPieces(address, size)) takeViewed(mark, piece.address, piece.size, takeDirty);
                    pieceWrites.fetch_add(1, std::memory_order_relaxed);
                }
                return mark;
            }
            const auto end = address + size;
            const auto firstWhole = (address + PageBytes - 1) & ~(PageBytes - 1);
            const auto lastWhole = end & ~(PageBytes - 1);
            if (firstWhole >= lastWhole) {
                mark.open.push_back({address, size});
                openBytes.fetch_add(size, std::memory_order_relaxed);
            } else {
                if (address < firstWhole) mark.open.push_back({address, firstWhole - address});
                mark.owned.push_back({firstWhole, lastWhole - firstWhole});
                if (lastWhole < end) mark.open.push_back({lastWhole, end - lastWhole});
                openBytes.fetch_add((firstWhole - address) + (end - lastWhole), std::memory_order_relaxed);
                ownedPages.fetch_add((lastWhole - firstWhole) / PageBytes, std::memory_order_relaxed);
            }
            quietOwnedTakes.fetch_add(1, std::memory_order_relaxed);
            if (!hasPatientView) pieceWrites.fetch_add(1, std::memory_order_relaxed);
            return mark;
        }
    }
    const auto earlier = written.In(address, size);
    mark.sequence = written.Note(address, size, serial, WritePolicy::Normal, &mark.hadEarlierWrite);
    if (hasPatientView) {
        takeViewed(mark, address, size, takeDirty);
        dropEarlierWrites(mark, earlier);
        return mark;
    }
    const auto viewed = current != nullptr ? current->ViewedPieces(address, size) : std::vector<DirtyRange>{};
    auto cursor = address;
    for (const auto& piece : viewed) {
        if (piece.address > cursor) leaveUnviewed(mark, cursor, piece.address - cursor, current);
        takeViewed(mark, piece.address, piece.size, takeDirty);
        cursor = piece.address + piece.size;
    }
    if (cursor < address + size) leaveUnviewed(mark, cursor, address + size - cursor, current);
    if (!viewed.empty()) pieceWrites.fetch_add(1, std::memory_order_relaxed);
    dropEarlierWrites(mark, earlier);
    return mark;
}

void MemoryCore::dropEarlierWrites(GpuWriteMark& mark, const std::vector<WrittenRange>& earlier) {
    if (earlier.empty() || mark.upload.empty()) return;
    auto sorted = earlier;
    std::ranges::sort(sorted, {}, &WrittenRange::begin);
    std::vector<DirtyRange> kept;
    kept.reserve(mark.upload.size());
    const auto keep = [&](std::uint64_t begin, std::uint64_t stop) {
        if (stop <= begin) return;
        if (!kept.empty() && kept.back().address + kept.back().size == begin) kept.back().size += stop - begin;
        else kept.push_back({begin, stop - begin});
    };
    for (const auto& range : mark.upload) {
        auto cursor = range.address;
        const auto end = range.address + range.size;
        std::size_t pieceIndex = 0;
        while (cursor < end) {
            const auto next = std::min(end, pageOf(cursor) + PageBytes);
            while (pieceIndex < sorted.size() && sorted[pieceIndex].end <= cursor) ++pieceIndex;
            if (pieceIndex >= sorted.size() || sorted[pieceIndex].begin >= next) {
                keep(cursor, next);
            } else {
                keptGpuPages.fetch_add(1, std::memory_order_relaxed);
                auto at = cursor;
                for (std::size_t k = pieceIndex; k < sorted.size() && sorted[k].begin < next; ++k) {
                    const auto pieceBegin = std::max(sorted[k].begin, cursor);
                    const auto pieceEnd = std::min(sorted[k].end, next);
                    if (pieceBegin > at) {
                        keep(at, pieceBegin);
                        uploadedBesideGpuBytes.fetch_add(pieceBegin - at, std::memory_order_relaxed);
                    }
                    at = std::max(at, pieceEnd);
                }
                if (at < next) {
                    keep(at, next);
                    uploadedBesideGpuBytes.fetch_add(next - at, std::memory_order_relaxed);
                }
            }
            cursor = next;
        }
    }
    mark.upload = std::move(kept);
}

void MemoryCore::takeViewed(GpuWriteMark& mark, std::uint64_t address, std::uint64_t size, bool takeDirty) {
    if (ReadbackAhead::Enabled()) std::atomic_thread_fence(std::memory_order_seq_cst);
    const bool isOwned = pages.GpuOwnedQuiet(address, size);
    const bool isOpen = !isOwned && openTakes() != OpenTakes::Locked && pages.OpenForGpu(address, size);
    if (isOwned || (isOpen && openTakes() == OpenTakes::Open)) {
        const auto end = address + size;
        const auto firstWhole = (address + PageBytes - 1) & ~(PageBytes - 1);
        const auto lastWhole = end & ~(PageBytes - 1);
        if (firstWhole >= lastWhole) {
            mark.open.push_back({address, size});
            openBytes.fetch_add(size, std::memory_order_relaxed);
        } else {
            if (address < firstWhole) mark.open.push_back({address, firstWhole - address});
            mark.owned.push_back({firstWhole, lastWhole - firstWhole});
            if (lastWhole < end) mark.open.push_back({lastWhole, end - lastWhole});
            openBytes.fetch_add((firstWhole - address) + (end - lastWhole), std::memory_order_relaxed);
            ownedPages.fetch_add((lastWhole - firstWhole) / PageBytes, std::memory_order_relaxed);
        }
        (isOwned ? quietOwnedTakes : openTakeCount).fetch_add(1, std::memory_order_relaxed);
        return;
    }
    MemoryCoreHold lock(mutex);
    std::vector<DirtyRange> watchedRuns;
    if (pages.HasWatchedIn(address, size)) {
        const std::array<std::pair<std::uint64_t, std::uint64_t>, 1> span{{{address, size}}};
        watchedRuns = pages.WatchedRunsIn(span);
    }
    auto take = pages.TakeForGpu(address, size, takeDirty);
    if (!take.changes.empty()) readableGen.fetch_add(1, std::memory_order_release);
    protector.Apply(take.changes);
    const auto registered = pages.Register(address, size);
    protector.Apply(registered);
    if (isOpen) compareOpenTake(address, size, take, registered.empty());
    std::vector<DirtyRange> watchedRanges;
    if (!watchedRuns.empty()) {
        std::vector<ProtectionChange> fallbackRearm;
        pollWatchedRuns(watchedRuns, watchedRanges, fallbackRearm);
        if (!fallbackRearm.empty()) {
            std::vector<ProtectionChange> rearm;
            for (const auto& change : fallbackRearm) {
                const auto stop = change.address + change.size;
                for (auto page = change.address & ~(PageBytes - 1u); page < stop; page += PageBytes) {
                    if (pages.StateOf(page) == PageState::CpuClean) rearm.push_back({page, PageBytes, change.protection});
                }
            }
            if (!rearm.empty()) protector.Apply(rearm);
        }
        if (takeDirty) {
            for (const auto& range : watchedRanges) Events::Shared().NoteCpuFound(range.address, range.size, "CPU dirty ranges");
        } else if (!watchedRanges.empty()) {
            std::vector<ProtectionChange> dirtyChanges;
            std::vector<std::uint64_t> releasedPages;
            for (const auto& range : watchedRanges) {
                const auto stop = range.address + range.size;
                for (auto page = range.address & ~(PageBytes - 1u); page < stop; page += PageBytes) {
                    const auto state = pages.StateOf(page);
                    if (state == PageState::GpuOwned) {
                        const auto reclaimed = pages.Reclaim(page, PageBytes, true);
                        dirtyChanges.insert(dirtyChanges.end(), reclaimed.begin(), reclaimed.end());
                        releasedPages.push_back(page);
                    } else if (state == PageState::CpuClean) {
                        static_cast<void>(pages.HandleWrite(page, dirtyChanges));
                    }
                }
            }
            if (!dirtyChanges.empty()) protector.Apply(dirtyChanges);
            if (!releasedPages.empty()) {
                std::ranges::sort(releasedPages);
                releasedPages.erase(std::unique(releasedPages.begin(), releasedPages.end()), releasedPages.end());
                std::vector<DirtyRange> keptOwned;
                for (const auto& ownedRange : take.owned) {
                    auto cursor = ownedRange.address;
                    const auto ownedEnd = ownedRange.address + ownedRange.size;
                    for (const auto page : releasedPages) {
                        if (page + PageBytes <= cursor) continue;
                        if (page >= ownedEnd) break;
                        if (page > cursor) keptOwned.push_back({cursor, page - cursor});
                        take.open.push_back({page, PageBytes});
                        cursor = std::min(ownedEnd, page + PageBytes);
                    }
                    if (cursor < ownedEnd) keptOwned.push_back({cursor, ownedEnd - cursor});
                }
                take.owned = std::move(keptOwned);
            }
        }
    }
    if (!take.dirty.empty() && (anySharedPage() || !sharedPreImages.empty())) take.dirty = narrowShared(std::move(take.dirty), true);
    std::uint64_t owned = 0;
    for (const auto& range : take.owned) owned += range.size / PageBytes;
    std::uint64_t open = 0;
    for (const auto& range : take.open) open += range.size;
    ownedPages.fetch_add(owned, std::memory_order_relaxed);
    openBytes.fetch_add(open, std::memory_order_relaxed);
    mark.owned.insert(mark.owned.end(), take.owned.begin(), take.owned.end());
    mark.open.insert(mark.open.end(), take.open.begin(), take.open.end());
    mark.upload.insert(mark.upload.end(), take.dirty.begin(), take.dirty.end());
    if (takeDirty && !watchedRanges.empty()) mark.upload.insert(mark.upload.end(), watchedRanges.begin(), watchedRanges.end());
}

void MemoryCore::compareOpenTake(std::uint64_t address, std::uint64_t size, const GpuTake& take, bool wasRegistered) {
    const auto firstWhole = (address + PageBytes - 1u) & ~(PageBytes - 1u);
    const auto lastWhole = (address + size) & ~(PageBytes - 1u);
    const auto wholeBytes = firstWhole < lastWhole ? lastWhole - firstWhole : 0u;
    std::uint64_t opened = 0;
    std::uint64_t owned = 0;
    for (const auto& range : take.open) opened += range.size;
    for (const auto& range : take.owned) owned += range.size;
    openTakesCompared.fetch_add(1, std::memory_order_relaxed);
    if (wasRegistered && take.changes.empty() && take.dirty.empty() && owned == wholeBytes && opened == size - wholeBytes) return;
    if (openTakesDiffered.fetch_add(1, std::memory_order_relaxed) < 16u) {
        std::fprintf(stderr, "[recode-open-take-differs] 0x%llx+0x%llx: the locked note took %llu of %llu whole bytes, left %llu open, found %zu dirty ranges, changed %zu protections%s\n", static_cast<unsigned long long>(address), static_cast<unsigned long long>(size), static_cast<unsigned long long>(owned), static_cast<unsigned long long>(wholeBytes), static_cast<unsigned long long>(opened), take.dirty.size(), take.changes.size(), wasRegistered ? "" : ", registered new pages");
    }
}

void MemoryCore::leaveUnviewed(GpuWriteMark& mark, std::uint64_t address, std::uint64_t size, MemoryHost* current) {
    if (current != nullptr && unviewedReports.fetch_add(1, std::memory_order_relaxed) < UnviewedReports) {
        const auto firstPage = pageOf(address);
        const auto lastPage = pageOf(address + size - 1);
        std::fprintf(stderr, "[recode-gpu-owned] write outside the second view: 0x%llx+0x%llx, %s memory; first page %s, last page %s\n", static_cast<unsigned long long>(address), static_cast<unsigned long long>(size), Protector::RegionKind(address), current->View(firstPage, PageBytes) != nullptr ? "viewed" : "not viewed", current->View(lastPage, PageBytes) != nullptr ? "viewed" : "not viewed");
    }
    const auto drop = [&](std::uint64_t begin, std::uint64_t stop) {
        MemoryCoreHold lock(mutex);
        if (stop > begin && pages.NoGpuOwnedIn(begin, stop - begin)) {
            written.Discard(begin, stop - begin);
            gpuOnlyBytes.fetch_add(stop - begin, std::memory_order_relaxed);
            return;
        }
        std::uint64_t run = 0;
        std::uint64_t runEnd = 0;
        const auto flush = [&] {
            if (runEnd > run) written.Discard(run, runEnd - run);
            run = runEnd = 0;
        };
        for (auto at = begin; at < stop;) {
            const auto next = std::min(stop, pageOf(at) + PageBytes);
            if (pages.StateOf(pageOf(at)) == PageState::GpuOwned) {
                ownedUnviewedBytes.fetch_add(next - at, std::memory_order_relaxed);
                flush();
            } else {
                if (runEnd == at && runEnd > run) {
                    runEnd = next;
                } else {
                    flush();
                    run = at;
                    runEnd = next;
                }
                gpuOnlyBytes.fetch_add(next - at, std::memory_order_relaxed);
            }
            at = next;
        }
        flush();
    };
    auto cursor = address;
    for (const auto& range : Protector::ReadableRanges(address, size)) {
        if (range.address > cursor) drop(cursor, range.address);
        mark.open.push_back(range);
        unviewedBytes.fetch_add(range.size, std::memory_order_relaxed);
        cursor = range.address + range.size;
    }
    if (cursor < address + size) drop(cursor, address + size);
}

void MemoryCore::NoteLandedGpuWrite(std::uint64_t address, std::uint64_t size, std::uint64_t serial) {
    if (size == 0) return;
    written.Take(address, size, serial);
}

std::uint64_t MemoryCore::NoteWrittenBytes(std::uint64_t address, std::uint64_t size, std::uint64_t serial) {
    return written.Note(address, size, serial);
}

std::uint64_t MemoryCore::NoteStoredBytes(std::uint64_t address, std::span<const std::byte> before, std::uint64_t serial) {
    const auto sequence = written.Note(address, before.size(), serial);
    std::lock_guard lock(storedMutex);
    storedBefore[address] = StoredBefore{std::vector<std::byte>(before.begin(), before.end()), sequence};
    return sequence;
}

void MemoryCore::ReleaseStoredBytes(std::uint64_t address, std::uint64_t size, std::uint64_t sequence) {
    written.TakeNoted(address, size, sequence);
    std::lock_guard lock(storedMutex);
    const auto found = storedBefore.find(address);
    if (found != storedBefore.end() && found->second.sequence == sequence) storedBefore.erase(found);
}

void MemoryCore::ReleaseLandedWrite(std::uint64_t address, std::uint64_t size, std::uint64_t sequence) {
    static_cast<void>(written.TakeNoted(address, size, sequence));
}

}
