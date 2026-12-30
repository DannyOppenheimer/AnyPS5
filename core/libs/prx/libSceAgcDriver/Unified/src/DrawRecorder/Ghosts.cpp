#include "prx/libSceAgcDriver/Unified/src/DrawRecorder/Recorder.hpp"

namespace AgcDriver::Unified::Record {

namespace {

inline void DrawRecorder::dropPendingGhost(const PendingGhost& ghost) {
    totals.pendingGhostsDropped++;
    totals.pendingGhostsSavedBytes += ghost.bytes - std::min(ghost.bytes, ghost.written);
}

inline void DrawRecorder::holdPendingGhost(PendingGhost&& ghost) {
    pendingGhostBytes += ghost.bytes;
    if (EpochView::Enabled()) ghostAttention.Mark(ghost.begin, ghost.begin + ghost.bytes);
    pendingGhosts.push_back(std::move(ghost));
    pendingGhostCount.store(pendingGhosts.size(), std::memory_order_release);
}

inline bool DrawRecorder::pendingGhostsOverlap(std::span<const std::pair<std::uint64_t, std::uint64_t>> a, std::span<const std::pair<std::uint64_t, std::uint64_t>> b) const {
    if (pendingGhosts.empty()) return false;
    const bool useAttention = EpochView::Enabled() && !ghostAttention.Empty();
    const auto hits = [&](std::span<const std::pair<std::uint64_t, std::uint64_t>> ranges) {
        for (const auto& [address, size] : ranges) {
            if (size == 0u) continue;
            const auto end = address + size;
            if (useAttention && !ghostAttention.MayOverlap(address, end)) continue;
            for (const auto& ghost : pendingGhosts) {
                if (address >= ghost.begin + ghost.bytes || ghost.begin >= end) continue;
                for (const auto& [liveBegin, liveEnd] : ghost.live) {
                    if (address < liveEnd && liveBegin < end) return true;
                }
            }
        }
        return false;
    };
    return hits(a) || hits(b);
}

inline DrawRecorder::PendingGhost DrawRecorder::takePendingGhostAt(std::size_t index) {
    PendingGhost taken = std::move(pendingGhosts[index]);
    pendingGhostBytes -= taken.bytes;
    if (index + 1u < pendingGhosts.size()) pendingGhosts[index] = std::move(pendingGhosts.back());
    pendingGhosts.pop_back();
    if (pendingGhosts.empty()) ghostAttention.Clear();
    pendingGhostCount.store(pendingGhosts.size(), std::memory_order_release);
    return taken;
}

inline void DrawRecorder::clobberPendingGhosts(std::span<const std::pair<std::uint64_t, std::uint64_t>> ranges) {
    if (pendingGhosts.empty()) return;
    for (std::size_t index = 0; index < pendingGhosts.size();) {
        auto& ghost = pendingGhosts[index];
        for (const auto& [address, size] : ranges) {
            if (size != 0u && address < ghost.begin + ghost.bytes && ghost.begin < address + size) {
                subtractRange(ghost.live, address, address + size);
            }
        }
        if (ghost.live.empty()) {
            dropPendingGhost(ghost);
            static_cast<void>(takePendingGhostAt(index));
            continue;
        }
        ++index;
    }
}

inline void DrawRecorder::clobberPendingGhostsBounded(const Context& context, Graphics::Recorder& recorder, std::span<const std::pair<std::uint64_t, std::uint64_t>> ranges) {
    if (pendingGhosts.empty()) return;
    for (std::size_t index = 0; index < pendingGhosts.size();) {
        auto& ghost = pendingGhosts[index];
        const auto maxBound = std::max(ghost.bytes * 2u, ghost.bytes + 65536u);
        bool needsFlush = false;
        for (const auto& [address, size] : ranges) {
            if (size == 0u || address >= ghost.begin + ghost.bytes || ghost.begin >= address + size) continue;
            if (size > maxBound) {
                needsFlush = true;
                break;
            }
        }
        if (needsFlush) {
            flushPendingGhostAt(context, recorder, index, 2u);
            continue;
        }
        for (const auto& [address, size] : ranges) {
            if (size != 0u && address < ghost.begin + ghost.bytes && ghost.begin < address + size) {
                subtractRange(ghost.live, address, address + size);
            }
        }
        if (ghost.live.empty()) {
            dropPendingGhost(ghost);
            static_cast<void>(takePendingGhostAt(index));
            continue;
        }
        ++index;
    }
}

inline bool DrawRecorder::trimPendingGhost(PendingGhost& ghost) {
    const auto now = Events::Shared().Serial();
    const auto since = ghost.checked;
    ghost.checked = ghost.checkedNext;
    ghost.checkedNext = now;
    if (Events::Shared().ChangedSince(ghost.begin, ghost.bytes, since)) {
        std::vector<std::pair<std::uint64_t, std::uint64_t>> changed;
        if (!Events::Shared().ChangedRangesSince(ghost.begin, ghost.bytes, since, 0u, changed)) return false;
        for (const auto& [cBegin, cEnd] : changed) subtractRange(ghost.live, cBegin, cEnd);
        if (ghost.live.empty()) return false;
    }
    if (auto* table = Resolve::Surfaces(); table != nullptr) {
        for (const auto& other : table->Overlapping(ghost.begin, ghost.bytes)) {
            if (other == nullptr || other->retired || !other->gpuNewer || other->stamp <= ghost.stamp) continue;
            subtractRange(ghost.live, other->key.address, other->key.address + other->key.bytes);
        }
        if (ghost.live.empty()) return false;
    }
    std::array<std::pair<std::uint64_t, std::uint64_t>, 1> span{{{ghost.begin, ghost.bytes}}};
    for (const auto& depth : Images::Depths().OverlappingIn(span)) {
        if (depth == nullptr || depth->Retired() || !depth->Initialized() || !depth->Drawn()) continue;
        if (depth->PlaneBytes() != 0u) subtractRange(ghost.live, depth->Key().address, depth->Key().address + depth->PlaneBytes());
        if (depth->Key().stencilAddress != 0u && depth->StencilBytes() != 0u) subtractRange(ghost.live, depth->Key().stencilAddress, depth->Key().stencilAddress + depth->StencilBytes());
    }
    if (ghost.live.empty()) return false;
    return true;
}

inline bool DrawRecorder::flushPendingGhostAt(const Context& context, Graphics::Recorder& recorder, std::size_t index, std::uint32_t cause, std::span<const std::pair<std::uint64_t, std::uint64_t>> asked) {
    if (runNotes.Pending()) flushRunNotes(RecordPlans::Flush::Fallback);
    PendingGhost ghost = takePendingGhostAt(index);
    if (ghost.record == nullptr || ghost.live.empty()) return false;
    if (!trimPendingGhost(ghost)) {
        dropPendingGhost(ghost);
        return false;
    }
    std::vector<std::pair<std::uint64_t, std::uint64_t>> rest;
    if (!asked.empty()) {
        auto left = ghost.live;
        auto taken = Images::TakeAskedBlocks(left, asked);
        if (left.size() <= PendingGhostMaxPieces) {
            rest = std::move(left);
            ghost.live = std::move(taken);
        }
        if (ghost.live.empty()) {
            ghost.live = std::move(rest);
            holdPendingGhost(std::move(ghost));
            return false;
        }
    }
    if (surfaceDetiler == nullptr) surfaceDetiler = std::make_unique<Images::SurfaceDetiler>(context);
    std::string reason;
    if (!surfaceDetiler->WriteBackRanges(recorder, ghost.record, ghost.live, reason)) {
        totals.writeBacksUnserved++;
        return false;
    }
    std::uint64_t liveBytes = 0;
    for (const auto& [liveBegin, liveEnd] : ghost.live) {
        const auto len = liveEnd - liveBegin;
        liveBytes += len;
        noteWrittenBack(liveBegin, len, ghost.writesBackAnyway, "ghost write-backs");
    }
    if (auto* table = Resolve::Surfaces(); table != nullptr) {
        for (const auto& [liveBegin, liveEnd] : ghost.live) {
            for (const auto& other : table->Overlapping(liveBegin, liveEnd - liveBegin)) {
                if (other->retired || !other->gpuNewer || other->stamp <= ghost.stamp) continue;
                table->MarkGpuWritten(*other);
                totals.writeBackNewerRestamps++;
            }
        }
    }
    totals.pendingGhostsFlushed++;
    totals.pendingGhostsFlushedBytes += liveBytes;
    if (cause < totals.pendingGhostsFlushCount.size()) {
        totals.pendingGhostsFlushCount[cause]++;
        totals.pendingGhostsFlushBytes[cause] += liveBytes;
    }
    totals.writeBacks++;
    totals.writeBackBytes += liveBytes;
    if (!rest.empty()) {
        ghost.written += liveBytes;
        ghost.live = std::move(rest);
        totals.pendingGhostsKept++;
        for (const auto& [restBegin, restEnd] : ghost.live) totals.pendingGhostsKeptBytes += restEnd - restBegin;
        holdPendingGhost(std::move(ghost));
    }
    return true;
}

inline void DrawRecorder::agePendingGhosts(const Context& context, Graphics::Recorder& recorder) {
    if (pendingGhosts.empty()) return;
    const auto frame = ResidencyService::Get().Frame();
    if (frame == pendingGhostFrame) return;
    pendingGhostFrame = frame;
    for (std::size_t index = 0; index < pendingGhosts.size();) {
        if (pendingGhosts[index].frame + 2u < frame) {
            static_cast<void>(flushPendingGhostAt(context, recorder, index, 5u));
            continue;
        }
        ++index;
    }
}

inline void DrawRecorder::flushPendingGhostsIn(const Context& context, Graphics::Recorder& recorder, std::span<const std::pair<std::uint64_t, std::uint64_t>> ranges, std::uint32_t cause) {
    if (pendingGhosts.empty()) return;
    const auto isNear = [&](const PendingGhost& ghost) { return std::ranges::any_of(ranges, [&](const auto& range) { return range.first < ghost.begin + ghost.bytes && ghost.begin < range.first + range.second; }); };
    if (surfaceDetiler == nullptr) surfaceDetiler = std::make_unique<Images::SurfaceDetiler>(context);
    Images::SurfaceDetiler::WriteBackScope wbScope(surfaceDetiler.get(), &recorder);
    if (!recorder.RenderPassOpen()) agePendingGhosts(context, recorder);
    for (std::size_t index = 0; index < pendingGhosts.size();) {
        bool hit = false;
        if (!isNear(pendingGhosts[index])) {
            ++index;
            continue;
        }
        for (const auto& [liveBegin, liveEnd] : pendingGhosts[index].live) {
            for (const auto& [address, size] : ranges) {
                if (size != 0u && address < liveEnd && liveBegin < address + size) {
                    hit = true;
                    break;
                }
            }
            if (hit) break;
        }
        if (hit) {
            static_cast<void>(flushPendingGhostAt(context, recorder, index, cause, ranges));
            continue;
        }
        ++index;
    }
}

inline bool DrawRecorder::pendingGhostsOverlapGpuImages(const GpuImages::DeviceTable* gpuTable) const {
    if (pendingGhosts.empty()) return false;
    if (gpuTable == nullptr) return true;
    for (const auto& ghost : pendingGhosts) {
        for (const auto& [liveBegin, liveEnd] : ghost.live) {
            if (gpuTable->OverlapsLive(liveBegin, liveEnd)) return true;
        }
    }
    return false;
}

inline void DrawRecorder::flushPendingGhostsOverlappingGpuImages(const Context& context, Graphics::Recorder& recorder, const GpuImages::DeviceTable& gpuTable, std::uint32_t cause) {
    if (pendingGhosts.empty()) return;
    if (surfaceDetiler == nullptr) surfaceDetiler = std::make_unique<Images::SurfaceDetiler>(context);
    Images::SurfaceDetiler::WriteBackScope wbScope(surfaceDetiler.get(), &recorder);
    if (!recorder.RenderPassOpen()) agePendingGhosts(context, recorder);
    for (std::size_t index = 0; index < pendingGhosts.size();) {
        bool hit = false;
        for (const auto& [liveBegin, liveEnd] : pendingGhosts[index].live) {
            if (gpuTable.OverlapsLive(liveBegin, liveEnd)) {
                hit = true;
                break;
            }
        }
        if (hit) {
            static_cast<void>(flushPendingGhostAt(context, recorder, index, cause));
            continue;
        }
        ++index;
    }
}

inline std::uint64_t DrawRecorder::flushAllPendingGhosts(const Context& context, Graphics::Recorder& recorder, std::uint32_t cause) {
    if (pendingGhosts.empty()) return 0u;
    if (surfaceDetiler == nullptr) surfaceDetiler = std::make_unique<Images::SurfaceDetiler>(context);
    Images::SurfaceDetiler::WriteBackScope wbScope(surfaceDetiler.get(), &recorder);
    std::uint64_t flushed = 0;
    while (!pendingGhosts.empty()) {
        if (flushPendingGhostAt(context, recorder, 0u, cause)) ++flushed;
    }
    return flushed;
}

inline bool DrawRecorder::deferGhost(const Context& context, Images::SurfaceTable& table, const std::shared_ptr<Images::Surface>& record, std::span<const std::pair<std::uint64_t, std::uint64_t>> clobberSpans) {
    if (context.recorder == nullptr || record == nullptr) return false;
    if (runNotes.Pending()) flushRunNotes(RecordPlans::Flush::Fallback);
    Images::RaiseGeneration(*record);
    applyMetadataClear(context, record, recordingProgram);
    const bool changed = record->gpuNewer && table.ChangedSinceWrite(*record);
    const bool writesBackAnyway = changed && table.ChangedOnlyByLiveRecords(*record);
    if (writesBackAnyway) totals.writtenBackUnderLive++;
    if (changed && !writesBackAnyway) {
        totals.staleShapes++;
        noteOverwrittenShape(record->key, markHandedToWrite(*record));
        keepRetiredSurfaceBytes(context.recorder, record);
        table.Retire(record, "dropped stale at deferred hand-over");
        totals.shapesHandedOver++;
        return true;
    }
    if (!record->gpuNewer) {
        noteOverwrittenShape(record->key, markHandedToWrite(*record));
        keepRetiredSurfaceBytes(context.recorder, record);
        table.Retire(record, "retired clean at deferred hand-over");
        totals.shapesHandedOver++;
        return true;
    }
    writeBackOlderFirst(context, table, record);
    const auto writtenStamp = record->stamp;
    noteOverwrittenShape(record->key, markHandedToWrite(*record));
    keepRetiredSurfaceBytes(context.recorder, record);
    table.Retire(record, "deferred as ghost");
    totals.shapesHandedOver++;
    PendingGhost ghost;
    ghost.record = record;
    ghost.begin = record->key.address;
    ghost.bytes = record->key.bytes;
    ghost.stamp = writtenStamp;
    ghost.checked = writtenStamp;
    ghost.checkedNext = writtenStamp;
    ghost.frame = ResidencyService::Get().Frame();
    ghost.writesBackAnyway = writesBackAnyway;
    ghost.live.emplace_back(ghost.begin, ghost.begin + ghost.bytes);
    for (const auto& [address, size] : clobberSpans) {
        if (size != 0u) subtractRange(ghost.live, address, address + size);
    }
    totals.pendingGhostsDeferred++;
    if (ghost.live.empty()) {
        dropPendingGhost(ghost);
        return true;
    }
    while (!pendingGhosts.empty() && (pendingGhosts.size() >= PendingGhostMaxEntries || pendingGhostBytes + ghost.bytes > PendingGhostMaxBytes)) {
        static_cast<void>(flushPendingGhostAt(context, *context.recorder, 0u, 4u));
    }
    holdPendingGhost(std::move(ghost));
    return true;
}

inline bool DrawRecorder::handOverPartialAndDeferGhost(const Context& context, Images::SurfaceTable& table, const std::shared_ptr<Images::Surface>& record, std::span<const std::pair<std::uint64_t, std::uint64_t>> overlapIntervals, std::string& reason) {
    if (context.recorder == nullptr || record == nullptr || overlapIntervals.empty()) return false;
    if (runNotes.Pending()) flushRunNotes(RecordPlans::Flush::Fallback);
    Images::RaiseGeneration(*record);
    applyMetadataClear(context, record, recordingProgram);
    const bool changed = record->gpuNewer && table.ChangedSinceWrite(*record);
    const bool writesBackAnyway = changed && table.ChangedOnlyByLiveRecords(*record);
    if (writesBackAnyway) totals.writtenBackUnderLive++;
    if (changed && !writesBackAnyway) {
        totals.staleShapes++;
        noteOverwrittenShape(record->key, markHandedToWrite(*record));
        keepRetiredSurfaceBytes(context.recorder, record);
        table.Retire(record, "dropped stale at partial hand-over");
        totals.shapesHandedOver++;
        return true;
    }
    if (!record->gpuNewer) {
        noteOverwrittenShape(record->key, markHandedToWrite(*record));
        keepRetiredSurfaceBytes(context.recorder, record);
        table.Retire(record, "retired clean at partial hand-over");
        totals.shapesHandedOver++;
        return true;
    }
    writeBackOlderFirst(context, table, record);
    if (surfaceDetiler == nullptr) surfaceDetiler = std::make_unique<Images::SurfaceDetiler>(context);
    if (!surfaceDetiler->WriteBackRanges(*context.recorder, record, overlapIntervals, reason)) {
        return false;
    }
    const auto writtenStamp = record->stamp;
    std::uint64_t writtenBytes = 0;
    for (const auto& [lo, hi] : overlapIntervals) {
        const auto len = hi - lo;
        writtenBytes += len;
        noteWrittenBack(lo, len, writesBackAnyway, "partial writer hand-over");
        for (const auto& other : table.Overlapping(lo, len)) {
            if (other.get() == record.get() || other->retired || !other->gpuNewer || other->stamp <= writtenStamp) continue;
            table.MarkGpuWritten(*other);
            totals.writeBackNewerRestamps++;
        }
    }
    totals.writeBacks++;
    totals.writeBackBytes += writtenBytes;
    noteOverwrittenShape(record->key, markHandedToWrite(*record));
    keepRetiredSurfaceBytes(context.recorder, record);
    table.Retire(record, "partial hand-over deferred as ghost");
    totals.shapesHandedOver++;
    PendingGhost ghost;
    ghost.record = record;
    ghost.begin = record->key.address;
    ghost.bytes = record->key.bytes;
    ghost.stamp = writtenStamp;
    ghost.checked = writtenStamp;
    ghost.checkedNext = writtenStamp;
    ghost.frame = ResidencyService::Get().Frame();
    ghost.writesBackAnyway = writesBackAnyway;
    ghost.live.emplace_back(ghost.begin, ghost.begin + ghost.bytes);
    for (const auto& [lo, hi] : overlapIntervals) subtractRange(ghost.live, lo, hi);
    totals.pendingGhostsDeferred++;
    if (ghost.live.empty()) {
        dropPendingGhost(ghost);
        return true;
    }
    while (!pendingGhosts.empty() && (pendingGhosts.size() >= PendingGhostMaxEntries || pendingGhostBytes + ghost.bytes > PendingGhostMaxBytes)) {
        static_cast<void>(flushPendingGhostAt(context, *context.recorder, 0u, 4u));
    }
    holdPendingGhost(std::move(ghost));
    return true;
}

inline void DrawRecorder::FlushPendingGhosts(const Context& context, Graphics::Recorder& recorder, std::uint64_t address, std::uint64_t bytes) {
    if (bytes == 0u || pendingGhostCount.load(std::memory_order_acquire) == 0u) return;
    std::lock_guard lock(mutex);
    if (pendingGhosts.empty() || device != context.device) return;
    const std::pair<std::uint64_t, std::uint64_t> range{address, bytes};
    flushPendingGhostsIn(context, recorder, std::span<const std::pair<std::uint64_t, std::uint64_t>>(&range, 1u), 6u);
}

inline bool DrawRecorder::ImagesBesideCopy(const Context& context, const Pm4::MemoryCopy& copy) {
    std::lock_guard lock(mutex);
    auto* table = Resolve::Surfaces();
    if (table == nullptr || context.recorder == nullptr || device != context.device) return false;
    if (runNotes.Pending()) flushRunNotes(RecordPlans::Flush::Reader);
    const std::array<std::pair<std::uint64_t, std::uint64_t>, 2> ranges{{{copy.source, copy.bytes}, {copy.destination, copy.bytes}}};
    const std::span both(ranges);
    if (table->HasStaleOverlapping(both.first(1)) || table->HasGpuNewerOverlapping(both.last(1)) || pendingGhostsOverlap(both)) return true;
    return !Images::Depths().OverlappingIn(both).empty();
}

inline void DrawRecorder::YieldToCopy(const Context& context, const Pm4::MemoryCopy& copy) {
    std::lock_guard lock(mutex);
    if (context.recorder == nullptr || device != context.device) return;
    Resolve::ResolvedDraw work;
    work.operation.kind = OpKind::Dispatch;
    work.uses = {{copy.source, copy.bytes}, {copy.destination, copy.bytes, true, true}};
    work.imageBegin = work.uses.size();
    drawTargets.clear();
    if (runNotes.Pending()) flushRunNotes(RecordPlans::Flush::Reader);
    const bool writersReady = writeBackForReaders(context, work, true);
    handOverForWriters(context, work, writersReady);
}

inline void DrawRecorder::ClobberPendingGhosts(std::uint64_t address, std::uint64_t bytes) {
    if (bytes == 0u || pendingGhostCount.load(std::memory_order_acquire) == 0u) return;
    std::lock_guard lock(mutex);
    if (pendingGhosts.empty()) return;
    const std::pair<std::uint64_t, std::uint64_t> range{address, bytes};
    clobberPendingGhosts(std::span<const std::pair<std::uint64_t, std::uint64_t>>(&range, 1u));
}

}

}
