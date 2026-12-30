#include "prx/libSceAgcDriver/Unified/src/DrawRecorder/Recorder.hpp"
#include "prx/libkernel/Time/include/SleepWake.hpp"

namespace AgcDriver::Unified::Record {

namespace {

std::vector<std::pair<std::uint64_t, std::uint64_t>> buildLandingRanges(const std::vector<KnownWrite>& writes, const MemoryCore::AheadPages& ahead) {
    std::vector<std::pair<std::uint64_t, std::uint64_t>> ranges;
    ranges.reserve(writes.size() + ahead.pages.size());
    for (const auto& written : writes) ranges.emplace_back(written.address, written.bytes);
    for (const auto page : ahead) {
        if (!ranges.empty() && ranges.back().first + ranges.back().second == page) ranges.back().second += PageBytes;
        else ranges.emplace_back(page, PageBytes);
    }
    return ranges;
}

void applyLandedMirrorPieces(const std::vector<KnownWrite>& writes, const MemoryCore::AheadPages& ahead, std::span<const MemoryCore::MirrorPiece> pieces) {
    auto& landings = batchLandings();
    auto& core = MemoryCore::Get();
    for (const auto& written : writes) {
        const MemoryCore::MirrorPiece* single = nullptr;
        for (const auto& piece : pieces) {
            if (piece.address <= written.address && piece.address + piece.bytes.size() >= written.address + written.bytes) {
                single = &piece;
                break;
            }
        }
        if (single != nullptr) {
            core.LandDiff(written.address, *written.before, single->bytes.subspan(static_cast<std::size_t>(written.address - single->address), static_cast<std::size_t>(written.bytes)), written.serial, written.pipelined);
            landings.landedBytes.fetch_add(written.bytes, std::memory_order_relaxed);
            continue;
        }
        std::vector<std::byte> after(static_cast<std::size_t>(written.bytes));
        std::uint64_t covered = 0;
        for (const auto& piece : pieces) {
            const auto begin = std::max(piece.address, written.address);
            const auto end = std::min(piece.address + piece.bytes.size(), written.address + written.bytes);
            if (begin >= end) continue;
            std::memcpy(after.data() + (begin - written.address), piece.bytes.data() + (begin - piece.address), static_cast<std::size_t>(end - begin));
            covered += end - begin;
        }
        if (covered < written.bytes) {
            std::lock_guard lock(landings.retryMutex);
            landings.retry.push_back(written);
            landings.retried.fetch_add(1, std::memory_order_relaxed);
            continue;
        }
        core.LandDiff(written.address, *written.before, after, written.serial, written.pipelined);
        landings.landedBytes.fetch_add(written.bytes, std::memory_order_relaxed);
    }
    if (!ahead.pages.empty() && !pieces.empty()) core.ApplyLandAhead(ahead, pieces);
    KernelWakeSleepers_nid_no_patch();
    landings.ran.fetch_add(1, std::memory_order_relaxed);
}

void applyLandedPieces(const std::vector<KnownWrite>& writes, const MemoryCore::AheadPages& ahead, std::span<const PendingUpload> pieces) {
    std::vector<MemoryCore::MirrorPiece> mirrorPieces;
    mirrorPieces.reserve(pieces.size());
    for (const auto& piece : pieces) mirrorPieces.push_back({piece.guest, piece.bytes});
    applyLandedMirrorPieces(writes, ahead, mirrorPieces);
}

void applyLandedInline(const std::vector<KnownWrite>& writes, const MemoryCore::AheadPages& ahead, ResidencyService::InlineReadBack& readBack, bool alreadyInvalidated = false) {
    auto& residency = ResidencyService::Get();
    if (!alreadyInvalidated) residency.CompleteInlineReadBack(readBack);
    std::vector<MemoryCore::MirrorPiece> mirrorPieces;
    if (readBack.staging != nullptr) {
        const auto bytes = readBack.staging->Bytes();
        mirrorPieces.reserve(readBack.pieces.size());
        for (const auto& piece : readBack.pieces) mirrorPieces.push_back({piece.guest, bytes.subspan(piece.stagingOffset, piece.size)});
    }
    try {
        applyLandedMirrorPieces(writes, ahead, mirrorPieces);
    } catch (...) {
        residency.ReleaseInlineReadBack(readBack);
        throw;
    }
    residency.ReleaseInlineReadBack(readBack);
}

void landInCompletionWith(const std::vector<KnownWrite>& writes, const MemoryCore::AheadPages& ahead, std::span<const std::pair<std::uint64_t, std::uint64_t>> ranges) {
    const auto pieces = ResidencyService::Get().ReadBack(ranges);
    applyLandedPieces(writes, ahead, pieces);
}

void landInCompletion(const std::vector<KnownWrite>& writes) {
    const auto ahead = MemoryCore::Get().TakeLandAheadPages();
    const auto ranges = buildLandingRanges(writes, ahead);
    landInCompletionWith(writes, ahead, ranges);
}

void hostCopyLoop() {
    AgcDriver::DriverDetail::NameDriverThread("rc host copy");
    CpuCacheProfile::PinBackgroundThread("rc host copy");
    onHostCopyThreadTls.Get() = 1u;
    StartHostCopySampler();
    auto& copies = hostCopies();
    std::deque<HostCopyItem> batch;
    struct InFlightLanding {
        ResidencyService::AsyncReadBack ticket;
        std::vector<KnownWrite> writes;
        MemoryCore::AheadPages ahead;
        std::size_t itemCount = 0;
    };
    std::deque<InFlightLanding> inFlight;
    const auto drainInFlight = [&](bool waitAll, bool waitOne) {
        while (!inFlight.empty()) {
            const bool shouldWait = waitAll || waitOne;
            if (!ResidencyService::Get().PollReadBack(inFlight.front().ticket, shouldWait)) break;
            auto done = std::move(inFlight.front());
            inFlight.pop_front();
            try {
                applyLandedPieces(done.writes, done.ahead, done.ticket.pieces);
            } catch (const std::exception& error) {
                std::fprintf(stderr, "[recode-landings] a landing after its batch failed: %s\n", error.what());
            }
            if (done.itemCount > 1u) batchLandings().ran.fetch_add(done.itemCount - 1u, std::memory_order_relaxed);
            batchLandings().pending.fetch_sub(done.itemCount, std::memory_order_acq_rel);
            if (waitOne && !waitAll) break;
        }
    };
    std::unique_lock lock(copies.mutex);
    for (;;) {
        copies.wake.wait(lock, [&] { return !copies.queue.empty() || !inFlight.empty(); });
        if (copies.queue.empty()) {
            copies.running = true;
            lock.unlock();
            const auto started = TickClock::now();
            drainInFlight(true, false);
            const auto finished = TickClock::now();
            const auto spent = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(finished - started).count());
            StageCosts::Note(StageCosts::Stage::HostCopy, spent);
            lock.lock();
            copies.busyNanoseconds += spent;
            copies.running = !inFlight.empty();
            if (copies.queue.empty() && inFlight.empty()) copies.drained.notify_all();
            continue;
        }
        batch.swap(copies.queue);
        copies.running = true;
        copies.deepest = std::max(copies.deepest, batch.size());
        lock.unlock();
        const auto started = TickClock::now();
        const auto count = batch.size();
        std::size_t retiredNow = 0;
        drainInFlight(false, false);
        for (std::size_t i = 0; i < batch.size();) {
            if (batch[i].writes != nullptr) {
                bool isInline = false;
                {
                    std::lock_guard heldLock(batch[i].writes->mutex);
                    isInline = batch[i].writes->inlineRecorded;
                }
                if (isInline) {
                    auto held = std::move(batch[i].writes);
                    std::vector<KnownWrite> writes;
                    MemoryCore::AheadPages ahead;
                    std::optional<ResidencyService::InlineReadBack> readBack;
                    bool invalidated = false;
                    {
                        std::lock_guard heldLock(held->mutex);
                        writes = std::move(held->writes);
                        ahead = std::move(held->inlineAhead);
                        readBack = std::move(held->inlineReadBack);
                        invalidated = held->inlineInvalidated;
                    }
                    if (readBack.has_value()) {
                        try {
                            applyLandedInline(writes, ahead, *readBack, invalidated);
                        } catch (const std::exception& error) {
                            std::fprintf(stderr, "[recode-landings] a landing after its batch failed: %s\n", error.what());
                        }
                    }
                    retiredNow += 1u;
                    ++i;
                    continue;
                }
                std::size_t j = i;
                std::vector<KnownWrite> merged;
                while (j < batch.size() && batch[j].writes != nullptr) {
                    {
                        std::lock_guard heldLock(batch[j].writes->mutex);
                        if (batch[j].writes->inlineRecorded) break;
                        for (auto& written : batch[j].writes->writes) merged.push_back(std::move(written));
                        batch[j].writes->writes.clear();
                    }
                    batch[j].writes.reset();
                    ++j;
                }
                const auto groupCount = j - i;
                if (ResidencyService::Get().ReadsOffGpuMutex()) {
                    if (inFlight.size() >= 8u) drainInFlight(false, true);
                    auto ahead = MemoryCore::Get().TakeLandAheadPages();
                    const auto ranges = buildLandingRanges(merged, ahead);
                    if (auto ticket = ResidencyService::Get().SubmitReadBack(ranges)) {
                        if (ticket->slot == ~std::uint32_t{0}) {
                            try {
                                applyLandedPieces(merged, ahead, ticket->pieces);
                            } catch (const std::exception& error) {
                                std::fprintf(stderr, "[recode-landings] a landing after its batch failed: %s\n", error.what());
                            }
                            if (groupCount > 1u) batchLandings().ran.fetch_add(groupCount - 1u, std::memory_order_relaxed);
                            retiredNow += groupCount;
                        } else {
                            inFlight.push_back({std::move(*ticket), std::move(merged), std::move(ahead), groupCount});
                        }
                    } else {
                        drainInFlight(false, false);
                        try {
                            landInCompletionWith(merged, ahead, ranges);
                        } catch (const std::exception& error) {
                            std::fprintf(stderr, "[recode-landings] a landing after its batch failed: %s\n", error.what());
                        }
                        if (groupCount > 1u) batchLandings().ran.fetch_add(groupCount - 1u, std::memory_order_relaxed);
                        retiredNow += groupCount;
                    }
                } else {
                    try {
                        landInCompletion(merged);
                    } catch (const std::exception& error) {
                        std::fprintf(stderr, "[recode-landings] a landing after its batch failed: %s\n", error.what());
                    }
                    if (groupCount > 1u) batchLandings().ran.fetch_add(groupCount - 1u, std::memory_order_relaxed);
                    retiredNow += groupCount;
                }
                i = j;
            } else {
                drainInFlight(true, false);
                try {
                    batch[i].action();
                } catch (const std::exception& error) {
                    std::fprintf(stderr, "[recode-landings] a landing after its batch failed: %s\n", error.what());
                }
                retiredNow += 1u;
                ++i;
            }
        }
        batch.clear();
        drainInFlight(false, false);
        const auto finished = TickClock::now();
        const auto spent = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(finished - started).count());
        StageCosts::Note(StageCosts::Stage::HostCopy, spent);
        if (retiredNow != 0u) batchLandings().pending.fetch_sub(retiredNow, std::memory_order_acq_rel);
        lock.lock();
        copies.running = !inFlight.empty();
        copies.landings += count;
        copies.busyNanoseconds += spent;
        if (finished - copies.reported >= std::chrono::seconds(10)) {
            std::fprintf(stderr, "[recode-host-copy] stage (10 s): %llu landings, busy %.0f ms, deepest queue %zu\n", static_cast<unsigned long long>(copies.landings), static_cast<double>(copies.busyNanoseconds) / 1e6, copies.deepest);
            copies.reported = finished;
            copies.landings = 0;
            copies.busyNanoseconds = 0;
            copies.deepest = 0;
        }
        if (copies.queue.empty() && inFlight.empty()) copies.drained.notify_all();
    }
}

void queueHostCopyWrites(std::shared_ptr<BatchedWrites> held) {
    auto& copies = hostCopies();
    {
        std::lock_guard lock(copies.mutex);
        copies.queue.push_back(HostCopyItem{{}, std::move(held)});
        if (!copies.started) {
            copies.started = true;
            std::thread(hostCopyLoop).detach();
        }
    }
    copies.wake.notify_one();
}

void landWritesAfterBatch(Graphics::Recorder& recorder, std::shared_ptr<BatchedWrites> held) {
    auto& landings = batchLandings();
    landings.pending.fetch_add(1, std::memory_order_acq_rel);
    landings.scheduled.fetch_add(1, std::memory_order_relaxed);
    {
        const auto batchSerial = recorder.OpenBatchSerial();
        recorder.OnBeforeSubmit([held, batchSerial](const Graphics::Context& ctx, VkCommandBuffer commands) {
            std::lock_guard lock(held->mutex);
            held->inlineChecked = true;
            held->inlineAhead = MemoryCore::Get().TakeHotPagesForBatch(batchSerial);
            if (held->writes.empty() && held->inlineAhead.pages.empty()) return;
            const auto ranges = buildLandingRanges(held->writes, held->inlineAhead);
            if (ranges.empty()) return;
            if (auto recorded = ResidencyService::Get().RecordInlineReadBack(ctx, commands, ranges)) {
                held->inlineReadBack = std::move(*recorded);
                held->inlineRecorded = true;
            }
        });
    }
    if (usesHostCopyThread()) {
        recorder.OnComplete([held = std::move(held)]() mutable {
            bool emptySkip = false;
            bool runAhead = false;
            bool writesEmpty = false;
            MemoryCore::AheadPages ahead;
            std::optional<ResidencyService::InlineReadBack> onlyReadBack;
            {
                std::lock_guard heldLock(held->mutex);
                if (held->inlineChecked && !held->inlineRecorded && held->writes.empty()) {
                    emptySkip = true;
                } else if (held->inlineRecorded && !held->inlineAhead.pages.empty() && held->inlineReadBack.has_value()) {
                    runAhead = true;
                    ahead = std::move(held->inlineAhead);
                    held->inlineAhead.pages.clear();
                    writesEmpty = held->writes.empty();
                    if (writesEmpty) {
                        onlyReadBack = std::move(held->inlineReadBack);
                        held->inlineReadBack.reset();
                    }
                }
            }
            if (emptySkip) {
                batchLandings().pending.fetch_sub(1, std::memory_order_acq_rel);
                return;
            }
            if (runAhead) {
                auto& residency = ResidencyService::Get();
                auto& rb = writesEmpty ? *onlyReadBack : *held->inlineReadBack;
                residency.CompleteInlineReadBack(rb);
                if (!writesEmpty) {
                    std::lock_guard heldLock(held->mutex);
                    held->inlineInvalidated = true;
                }
                if (rb.staging != nullptr) {
                    const auto bytes = rb.staging->Bytes();
                    std::vector<MemoryCore::MirrorPiece> mirrorPieces;
                    mirrorPieces.reserve(rb.pieces.size());
                    for (const auto& piece : rb.pieces) mirrorPieces.push_back({piece.guest, bytes.subspan(piece.stagingOffset, piece.size)});
                    if (!mirrorPieces.empty()) MemoryCore::Get().ApplyLandAhead(ahead, mirrorPieces);
                }
                if (writesEmpty) {
                    residency.ReleaseInlineReadBack(rb);
                    batchLandings().ran.fetch_add(1, std::memory_order_relaxed);
                    batchLandings().pending.fetch_sub(1, std::memory_order_acq_rel);
                    return;
                }
            }
            queueHostCopyWrites(std::move(held));
        });
        return;
    }
    recorder.OnComplete([held = std::move(held)] {
        runLanding([held] {
            bool inlineRecorded = false;
            bool inlineChecked = false;
            std::vector<KnownWrite> writes;
            MemoryCore::AheadPages ahead;
            std::optional<ResidencyService::InlineReadBack> readBack;
            {
                std::lock_guard heldLock(held->mutex);
                inlineRecorded = held->inlineRecorded;
                inlineChecked = held->inlineChecked;
                writes = std::move(held->writes);
                if (inlineRecorded) {
                    ahead = std::move(held->inlineAhead);
                    readBack = std::move(held->inlineReadBack);
                }
            }
            if (inlineRecorded && readBack.has_value()) {
                applyLandedInline(writes, ahead, *readBack);
                return;
            }
            if (inlineChecked && writes.empty()) return;
            landInCompletion(writes);
        });
    });
}

}

}
