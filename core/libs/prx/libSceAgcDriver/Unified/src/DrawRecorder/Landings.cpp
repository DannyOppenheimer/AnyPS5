#include "prx/libSceAgcDriver/Unified/src/DrawRecorder/Recorder.hpp"

namespace AgcDriver::Unified::Record {

namespace {

inline std::uint64_t DrawRecorder::WriteBackAll(const Context& context, Graphics::Recorder& recorder) {
    std::lock_guard lock(mutex);
    std::uint64_t written = 0;
    if (device != context.device) return 0u;
    if (surfaceDetiler == nullptr) surfaceDetiler = std::make_unique<Images::SurfaceDetiler>(context);
    written += flushAllPendingGhosts(context, recorder, 6u);
    if (auto* table = Resolve::Surfaces(); table != nullptr) {
        for (const auto& record : table->StaleOverlapping(MirrorGuestBase(), MirrorWindow())) {
            const std::array range{std::pair{record->key.address, record->key.bytes}};
            static_cast<void>(RouteMemory::ConsumeIn(range));
            if (record->retired || table->ChangedSinceWrite(*record)) continue;
            std::string reason;
            if (!surfaceDetiler->WriteBack(recorder, record, reason)) continue;
            noteWrittenBack(record->key.address, record->key.bytes, false, "flush write-backs");
            landWritten(record->key.address, record->key.bytes, recorder.OpenBatchSerial());
            table->MarkWrittenBack(*record);
            ++written;
        }
    }
    for (const auto& record : Images::Depths().Overlapping(MirrorGuestBase(), MirrorWindow())) {
        static_cast<void>(RouteMemory::ConsumeIn(planeRangesOf(*record)));
        const auto overwritten = record->TakePlaneWrites();
        const auto unsaved = record->Initialized() ? record->TakeDrawn() & ~overwritten : VkImageAspectFlags{0};
        if (unsaved == 0u) continue;
        std::vector<std::pair<std::uint64_t, std::uint64_t>> planes;
        std::string reason;
        if (!surfaceDetiler->WriteBackDepth(recorder, record, planes, reason, unsaved)) continue;
        for (const auto& [begin, size] : planes) {
            noteWrittenBack(begin, size, false, "depth flush write-backs");
            landWritten(begin, size, recorder.OpenBatchSerial());
        }
        ++written;
    }
    return written;
}

inline void DrawRecorder::LandWrittenBack() {
    std::lock_guard lock(mutex);
    landWrites();
}

inline void DrawRecorder::scheduleLandings(const Context& context) {
    if (!landsInCompletions() || context.recorder == nullptr) return;
    auto& landings = batchLandings();
    {
        std::lock_guard lock(landings.retryMutex);
        for (auto& written : landings.retry) pendingDiffs.push_back(std::move(written));
        landings.retry.clear();
    }
    std::vector<KnownWrite> due;
    for (auto it = knownWrites.begin(); it != knownWrites.end();) {
        if (it->before == nullptr) {
            ++it;
            continue;
        }
        due.push_back(std::move(*it));
        it = knownWrites.erase(it);
    }
    auto& recorder = *context.recorder;
    if (due.empty()) {
        if (!MemoryCore::Get().HasHotPages()) return;
        if (openLanding != nullptr && openLandingRecorder == recorder.Id() && openLandingSerial != 0u && recorder.OpenBatchSerial() == openLandingSerial) return;
        auto held = std::make_shared<BatchedWrites>();
        landWritesAfterBatch(recorder, held);
        openLanding = std::move(held);
        openLandingRecorder = recorder.Id();
        openLandingSerial = recorder.OpenBatchSerial();
        return;
    }
    if (openLanding != nullptr && openLandingRecorder == recorder.Id() && openLandingSerial != 0u && recorder.OpenBatchSerial() == openLandingSerial) {
        std::lock_guard lock(openLanding->mutex);
        for (auto& written : due) openLanding->writes.push_back(std::move(written));
        totals.landingsJoined++;
        return;
    }
    auto held = std::make_shared<BatchedWrites>();
    held->writes = std::move(due);
    landWritesAfterBatch(recorder, held);
    openLanding = std::move(held);
    openLandingRecorder = recorder.Id();
    openLandingSerial = recorder.OpenBatchSerial();
}

inline void DrawRecorder::landWrites() {
    if (!pendingDiffs.empty()) {
        const auto diffs = std::move(pendingDiffs);
        pendingDiffs.clear();
        landDiffs(diffs);
    }
    if (landing.empty()) return;
    const auto written = std::move(landing);
    const auto serials = std::move(landingSerials);
    landing.clear();
    landingSerials.clear();
    landOwned(written, serials);
    std::vector<std::pair<std::uint64_t, std::uint64_t>> ends;
    ends.reserve(written.size());
    for (const auto& [begin, size] : written) ends.emplace_back(begin, begin + size);
    Events::NoteRanges(ends, 0, "landed writes");
}

inline void DrawRecorder::landOwned(const std::vector<std::pair<std::uint64_t, std::uint64_t>>& written, const std::vector<std::uint64_t>& serials) {
    auto& core = MemoryCore::Get();
    std::vector<std::pair<std::uint64_t, std::uint64_t>> eager;
    std::vector<std::uint64_t> eagerSerials;
    for (std::size_t index = 0; index < written.size(); ++index) {
        const auto [begin, size] = written[index];
        const auto serial = index < serials.size() ? serials[index] : 0u;
        const auto mark = core.NoteGpuWrite(begin, size, serial, false);
        for (const auto& range : mark.owned) totals.ownedBytes += range.size;
        for (const auto& range : mark.open) {
            eager.emplace_back(range.address, range.size);
            eagerSerials.push_back(serial);
        }
    }
    if (eager.empty()) return;
    for (const auto& [begin, size] : eager) {
        Downgrades::NoteGuestWrite("a landed GPU write", begin, size);
        totals.openLandedBytes += size;
    }
    RouteMemory::LandGpuWrites(eager, eagerSerials);
    for (std::size_t index = 0; index < eager.size(); ++index) core.NoteLandedGpuWrite(eager[index].first, eager[index].second, eagerSerials[index]);
}

inline void DrawRecorder::landWritten(std::uint64_t begin, std::uint64_t size, std::uint64_t serial) {
    for (auto at = begin; at < begin + size;) {
        const auto chunk = at & ~(ChunkBytes - 1u);
        const auto next = std::min(begin + size, chunk + ChunkBytes);
        landing.emplace_back(at, next - at);
        landingSerials.push_back(serial);
        totals.writtenLate++;
        at = next;
    }
}

inline void DrawRecorder::landKnownWrites(std::uint64_t completed) {
    while (!knownWrites.empty() && knownWrites.front().serial <= completed) {
        auto written = std::move(knownWrites.front());
        knownWrites.pop_front();
        if (written.before != nullptr) {
            pendingDiffs.push_back(std::move(written));
            continue;
        }
        landWritten(written.address, written.bytes, written.serial);
        totals.knownWriteBytes += written.bytes;
    }
}

inline void DrawRecorder::landDiffs(const std::vector<KnownWrite>& diffs) {
    std::vector<std::pair<std::uint64_t, std::uint64_t>> ranges;
    ranges.reserve(diffs.size());
    for (const auto& written : diffs) ranges.emplace_back(written.address, written.bytes);
    std::vector<PendingUpload> pieces;
    {
        std::unique_lock<Loop::RecordMutexType> recordLock(Loop::RecordMutex(), std::defer_lock);
        if (!GuestMemory::GpuMutex().HeldByThisThread() && !Loop::RecordMutex().HeldByThisThread() && !ResidencyService::Get().ReadsOffGpuMutex()) recordLock.lock();
        pieces = ResidencyService::Get().ReadBack(ranges);
    }
    auto& core = MemoryCore::Get();
    for (const auto& written : diffs) {
        std::vector<std::byte> after(static_cast<std::size_t>(written.bytes));
        std::uint64_t covered = 0;
        for (const auto& piece : pieces) {
            const auto begin = std::max(piece.guest, written.address);
            const auto end = std::min(piece.guest + piece.bytes.size(), written.address + written.bytes);
            if (begin >= end) continue;
            std::memcpy(after.data() + (begin - written.address), piece.bytes.data() + (begin - piece.guest), static_cast<std::size_t>(end - begin));
            covered += end - begin;
        }
        if (covered < written.bytes) {
            landWritten(written.address, written.bytes, written.serial);
            totals.knownWriteBytes += written.bytes;
            continue;
        }
        core.LandDiff(written.address, *written.before, after, written.serial, written.pipelined);
        totals.edgeDiffBytes += written.bytes;
    }
}

inline std::uint64_t DrawRecorder::mirrorKnownWrite(std::uint64_t address, std::uint64_t bytes, std::uint64_t serial, std::uint64_t noteAddress, std::uint64_t noteBytes) {
    if (bytes > DrawInputs::KnownBufferLimitBytes) return 0u;
    if (noteAddress < address || noteAddress + noteBytes > address + bytes || noteBytes == 0u) {
        noteAddress = address;
        noteBytes = bytes;
    }
    auto& residency = ResidencyService::Get();
    const auto removals = residency.Removals();
    auto& spanEntry = mirrorSpanCache[static_cast<std::size_t>(((address * 11400714819323198485ull) ^ (bytes * 14029467366897019727ull)) >> 52u) & (mirrorSpanCache.size() - 1u)];
    std::uint64_t spanAddress = 0u;
    if (spanEntry.mapped != 0u && spanEntry.address == address && spanEntry.bytes == bytes && spanEntry.removals == removals) {
        spanAddress = spanEntry.mapped;
    } else {
        const auto span = residency.MirrorSpan(address, bytes);
        if (!span) return 0u;
        spanAddress = span->address;
        spanEntry = {address, bytes, removals, spanAddress};
    }
    auto& entry = notedWriteCache[static_cast<std::size_t>(((noteAddress * 11400714819323198485ull) ^ (noteBytes * 14029467366897019727ull)) >> 51u) & (notedWriteCache.size() - 1u)];
    if (entry.address == noteAddress && entry.bytes == noteBytes) {
        const bool stillGpuOnly = entry.gpuOnly && entry.allocGen == GuestAllocations::GuestAllocationsGeneration_nid_postfix();
        const bool stillOwned = !entry.gpuOnly && entry.serial == serial && MemoryCore::Get().Pages().GpuOwnedQuiet(noteAddress, noteBytes);
        if (stillGpuOnly || stillOwned) {
            totals.knownWriteNotesSkipped++;
            totals.mirrorWriteBytes += noteBytes;
            return spanAddress;
        }
    }
    const auto mark = MemoryCore::Get().NoteGpuWrite(noteAddress, noteBytes, serial);
    const bool hadEarlierWrite = mark.hadEarlierWrite;
    if (mark.upload.empty() && mark.open.empty() && mark.owned.empty()) {
        entry = {noteAddress, noteBytes, serial, GuestAllocations::GuestAllocationsGeneration_nid_postfix(), true};
    } else if (MemoryCore::Get().Pages().GpuOwnedQuiet(noteAddress, noteBytes)) {
        entry = {noteAddress, noteBytes, serial, 0u, false};
    }
    if (Downgrades::Watching()) {
        for (const auto& range : mark.upload) Downgrades::WatchTouch("a range queued for upload before a known-buffer write", range.address, range.size);
    }
    if (!mark.upload.empty()) residency.NoteDirty(mark.upload);
    for (const auto& range : mark.owned) totals.ownedBytes += range.size;
    for (const auto& range : mark.open) {
        if (!knownWrites.empty() && knownWrites.back().serial == serial && knownWrites.back().address == range.address && knownWrites.back().bytes == range.size) continue;
        auto& openEntry = notedOpenWriteCache[static_cast<std::size_t>(((range.address * 11400714819323198485ull) ^ (range.size * 14029467366897019727ull)) >> 56u) & (notedOpenWriteCache.size() - 1u)];
        if (openEntry.serial == serial && openEntry.address == range.address && openEntry.bytes == range.size) continue;
        openEntry = {range.address, range.size, serial};
        std::shared_ptr<const std::vector<std::byte>> before;
        const auto* view = Mirror::PatientView(range.address, static_cast<std::size_t>(range.size));
        if (view != nullptr && range.size <= DrawInputs::KnownBufferLimitBytes) {
            auto& core = MemoryCore::Get();
            const auto stamp = core.UploadReadStamp(range.address, range.size);
            auto held = std::make_shared<std::vector<std::byte>>(view, view + range.size);
            core.SettleCardRead(range.address, *held, stamp);
            before = std::move(held);
            totals.edgeSnapshotBytes += range.size;
        }
        knownWrites.push_back({serial, range.address, range.size, std::move(before), hadEarlierWrite});
    }
    totals.mirrorWriteBytes += noteBytes;
    return spanAddress;
}

}

}
