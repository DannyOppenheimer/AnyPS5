#include "prx/libSceAgcDriver/Unified/src/RecordLoop/Runner.hpp"

namespace AgcDriver::Unified::Loop {

namespace {

inline void Runner::startAhead(VulkanDevice& device) {
    aheadScanned = 0;
    aheadPending = 0;
    prebuildDrawsAhead(device);
}

inline void Runner::prebuildDrawsAhead(VulkanDevice& device) {
    constexpr std::size_t aheadLimit = 512;
    static FastTls<std::vector<std::pair<bool, std::shared_ptr<const Resolve::ResolvedDraw>>>> aheadTls;
    auto& ahead = aheadTls.Get();
    ahead.clear();
    aheadScanned += QueueFor(queue).CollectLeadingPipelineOps(aheadScanned, aheadLimit, ahead);
    for (const auto& [isDispatch, next] : ahead) {
        if (isDispatch) Record::PrebuildDispatch(device.graphicsContextRef(), device, *next);
        else if (Record::RecordDrawPipelinePending(device.graphicsContextRef(), *next)) ++aheadPending;
    }
    ahead.clear();
}

inline bool Runner::drawChained(VulkanDevice& device, const Item& item) {
    const auto& context = device.graphicsContextRef();
    if (!Record::DrawChainOpen() || context.recorder == nullptr || item.offsetRefusal || (!context.drawIndirectFirstInstance && Resolve::NeedsIndirectFirstInstance(*item.parameters))) return false;
    auto& waiting = QueueFor(queue);
    std::array<const Item*, Record::MostRunDraws> items{&item};
    const auto count = 1u + (item.pack != nullptr && item.guards.empty() ? waiting.Following(item, std::span(items).subspan(1u), true) : std::size_t{0});
    std::array<Record::RunDraw, Record::MostRunDraws> run;
    for (std::size_t index = 0; index < count; ++index) run[index] = {&items[index]->resolved, &*items[index]->parameters, items[index]->pack.get(), items[index]->packDraw};
    const auto prefetches = [&waiting](std::size_t index) {
        if (!Touches::Enabled()) return;
        Touches::Upcoming upcoming;
        waiting.LookAhead(upcoming, index);
        Touches::Prefetch(upcoming);
    };
    std::lock_guard lock(RecordMutex());
    std::size_t recorded = 0;
    {
        EncoderBatchGuard encoderBatch(!parkable);
        stage("recording a chained draw");
        recorded = Record::RecordChainedRun(context, std::span(run).first(count), prefetches);
        if (recorded == 0u) return false;
        totals().draws.fetch_add(recorded, std::memory_order_relaxed);
        drawnSinceSeal = true;
    }
    context.recorder->BoundKeptBytes();
    if (recorded > 1u) {
        reached = items[recorded - 1u];
        opsSinceKeep += static_cast<std::uint32_t>(recorded - 1u);
        waiting.Skip(recorded - 1u);
    }
    return true;
}

inline void Runner::draw(VulkanDevice& device, const Item& item) {
    if (item.colorMetadataPass || item.depthExpandPass) Record::BreakDrawChain();
    if (item.colorMetadataPass) {
        std::lock_guard lock(RecordMutex());
        stage("recording a metadata pass");
        std::string reason;
        if (Record::RecordColorMetadataPass(device.graphicsContextRef(), *item.colorMetadataPass, reason)) totals().draws.fetch_add(1, std::memory_order_relaxed);
        else {
            Record::RefuseUnrecorded("metadata pass", 0, reason);
            totals().refused.fetch_add(1, std::memory_order_relaxed);
        }
        return;
    }
    if (item.depthExpandPass) {
        std::string reason;
        if (!item.parameters) reason = "draw parameters not decoded";
        else if (item.parameters->indirect) reason = "indirect DB expand";
        else if (item.parameters->indexCount == 0u || item.parameters->instanceCount == 0u) return;
        std::lock_guard lock(RecordMutex());
        stage("recording a depth expand pass");
        if (reason.empty() && Record::RecordDepthExpandPass(device.graphicsContextRef(), *item.depthExpandPass, reason)) totals().draws.fetch_add(1, std::memory_order_relaxed);
        else {
            Record::RefuseUnrecorded("depth expand pass", 0, reason);
            totals().refused.fetch_add(1, std::memory_order_relaxed);
        }
        return;
    }
    if (item.resolved == nullptr || !item.parameters) {
        Record::RefuseUnrecorded("draw", codeOf(item), item.resolved == nullptr ? "" : "draw parameters not decoded");
        totals().refused.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    if (drawChained(device, item)) return;
    std::string reason;
    stage("draw precheck");
    if (item.offsetRefusal) reason = item.offsetRefusal;
    else if (!device.graphicsContextRef().drawIndirectFirstInstance && Resolve::NeedsIndirectFirstInstance(*item.parameters)) reason = "indirect draw: the device takes no first instance";
    if (!reason.empty() || !Record::RecordPrecheck(*item.resolved, *item.parameters, reason)) {
        Record::RefuseUnrecorded("draw", codeOf(item), reason);
        totals().refused.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    stage("building a draw pipeline");
    if (parkable) {
        if (item.resolved->aheadPipeline.Get() == nullptr && Record::RecordDrawPipelinePending(device.graphicsContextRef(), *item.resolved, true)) {
            parkNext = true;
            parkedForPipeline = true;
            setPipelineHostStall(true);
            StoryQueueParked_nid_no_patch(queue, true);
            startAhead(device);
            return;
        }
    } else {
        const HostStall::ClockPauseScope clockPause;
        Record::PrebuildDraw(device.graphicsContextRef(), *item.resolved);
    }
    std::lock_guard lock(RecordMutex());
    {
        EncoderBatchGuard encoderBatch(!parkable);
        stage("recording a draw");
        const auto& drawContext = device.graphicsContextRef();
        const bool passOpen = drawContext.recorder != nullptr && drawContext.recorder->RenderPassOpen();
        const bool selfNeedsPrepatch = Record::NeedsIndirectPrepatch(drawContext, *item.resolved, *item.parameters);
        if ((selfNeedsPrepatch || (!passOpen && QueueFor(queue).IndirectWithin(65u))) && item.resolved->state != nullptr) {
            const auto hasNonTargetWrite = [](const Resolve::ResolvedDraw& resolved) {
                return Record::DrawHasNonTargetWrite(resolved);
            };
            const auto samePassTargets = [](const Graphics::State& a, const Graphics::State& b) {
                if (a.colors.size() != b.colors.size() || a.depth.has_value() != b.depth.has_value()) return false;
                for (std::size_t index = 0; index < a.colors.size(); ++index) {
                    if (a.colors[index].address != b.colors[index].address || a.colors[index].format != b.colors[index].format) return false;
                }
                if (a.depth.has_value() && a.depth->address != b.depth->address) return false;
                return true;
            };
            if (!hasNonTargetWrite(*item.resolved)) {
                static FastTls<std::vector<Record::IndirectPrepatchItem>> batchTls;
                auto& batch = batchTls.Get();
                batch.clear();
                if (selfNeedsPrepatch) batch.push_back({item.resolved.get(), &*item.parameters});
                static FastTls<std::vector<std::pair<std::uint64_t, std::uint64_t>>> writtenTargetsTls;
                auto& writtenTargets = writtenTargetsTls.Get();
                writtenTargets.clear();
                const auto collectTargets = [&](const Resolve::ResolvedDraw& resolved) {
                    for (std::size_t index = resolved.targetBegin; index < resolved.targetEnd && index < resolved.uses.size(); ++index) {
                        if (resolved.uses[index].size != 0u) writtenTargets.emplace_back(resolved.uses[index].address, resolved.uses[index].address + resolved.uses[index].size);
                    }
                };
                const auto overlapsTargets = [&](std::uint64_t address, std::uint64_t bytes) {
                    if (address == 0u || bytes == 0u) return false;
                    const auto end = address + bytes;
                    for (const auto& [tBegin, tEnd] : writtenTargets) {
                        if (address < tEnd && tBegin < end) return true;
                    }
                    return false;
                };
                collectTargets(*item.resolved);
                const std::size_t scanLimit = selfNeedsPrepatch ? 256u : 64u;
                std::size_t scanned = 0u;
                QueueFor(queue).ForEachLeading([&](const Item& next) -> bool {
                    if (batch.size() >= 256u || ++scanned > scanLimit) return false;
                    if (next.operation.kind != OpKind::Draw && next.operation.kind != OpKind::DrawIndirect) return false;
                    if (next.ReplacesDraw() || !next.guards.empty() || next.resolved == nullptr || next.resolved->state == nullptr || !next.parameters.has_value()) return false;
                    if (next.operation.submission != item.operation.submission) return false;
                    if ((passOpen || !selfNeedsPrepatch) && !samePassTargets(*item.resolved->state, *next.resolved->state)) return false;
                    if (hasNonTargetWrite(*next.resolved)) return false;
                    if (next.parameters->indirect.has_value()) {
                        if (next.offsetRefusal || (!drawContext.drawIndirectFirstInstance && Resolve::NeedsIndirectFirstInstance(*next.parameters))) return false;
                        const auto& ind = *next.parameters->indirect;
                        const auto indBytes = std::max<std::uint64_t>(static_cast<std::uint64_t>(ind.count) * ind.stride, ind.recordBytes);
                        if (overlapsTargets(ind.arguments, indBytes)) return false;
                        if (ind.countIndirect && overlapsTargets(ind.countAddress, 4u)) return false;
                        if (Record::NeedsIndirectPrepatch(drawContext, *next.resolved, *next.parameters)) {
                            batch.push_back({next.resolved.get(), &*next.parameters});
                        }
                    }
                    collectTargets(*next.resolved);
                    return true;
                });
                if (!batch.empty() && (batch.size() >= 2u || !passOpen)) Record::PrepatchIndirectArguments(drawContext, batch);
            }
        }
        if (Record::RecordResolved(device.graphicsContextRef(), item.resolved, *item.parameters, reason)) totals().draws.fetch_add(1, std::memory_order_relaxed);
        drawnSinceSeal = true;
    }
    if (auto* recorder = device.graphicsContextRef().recorder; recorder != nullptr) recorder->BoundKeptBytes();
}

inline void Runner::sealPassWrites(VulkanDevice& device) {
    if (queue != 0u || !std::exchange(drawnSinceSeal, false)) return;
    std::lock_guard lock(RecordMutex());
    device.SealPassWriteOnly();
    totals().seals.fetch_add(1, std::memory_order_relaxed);
}

inline void Runner::parkForBuild(VulkanDevice& device) {
    setDispatchPipelineWait(true);
    parkNext = true;
    parkedForPipeline = true;
    setPipelineHostStall(true);
    StoryQueueParked_nid_no_patch(queue, true);
    startAhead(device);
}

inline Record::DispatchesAhead Runner::dispatchesAhead(const Item& item) {
    return [this, &item](const Record::DispatchVisitor& visit) {
        std::size_t scanned = 0;
        static_cast<void>(QueueFor(queue).TryForEachLeading([&](const Item& next) {
            if (++scanned > Record::ArgumentChecks::Limit || !IsDispatch(next.operation.kind) || !next.guards.empty() || next.resolved == nullptr) return false;
            if (next.operation.submission != item.operation.submission || next.operation.barrierEpoch != item.operation.barrierEpoch) return false;
            return visit(*next.resolved);
        }));
    };
}

inline bool Runner::shortDispatch(const Graphics::Context& context, const Item& item) {
    if (item.pack == nullptr || context.recorder == nullptr) return false;
    std::lock_guard lock(RecordMutex());
    {
        EncoderBatchGuard encoderBatch(!parkable);
        stage("recording a short dispatch");
        if (!Record::RecordShortDispatch(context, item.resolved, item.groups, *item.pack, item.packDraw, dispatchesAhead(item))) return false;
    }
    totals().dispatches.fetch_add(1, std::memory_order_relaxed);
    context.recorder->BoundKeptBytes();
    return true;
}

inline void Runner::dispatch(VulkanDevice& device, const Item& item) {
    if (item.early != nullptr && !Resolve::EarlyHolds(item)) {
        parkForBuild(device);
        return;
    }
    if (item.resolved == nullptr) {
        Record::RefuseUnrecorded("dispatch", 0, "");
        totals().refused.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    const auto& context = device.graphicsContextRef();
    std::string reason;
    if (!item.resolved->readHashes.empty()) {
        static std::atomic<std::uint32_t> changedLines{0};
        const auto& uses = item.resolved->uses;
        for (std::size_t index = 0; index < uses.size() && index < item.resolved->readHashes.size(); ++index) {
            const auto before = item.resolved->readHashes[index];
            if (before == 0u) continue;
            const auto now = Resolve::HashGuestRange(uses[index].address, uses[index].size);
            if (now == before || changedLines.fetch_add(1, std::memory_order_relaxed) >= 200u) continue;
            std::fprintf(stderr, "[recode-read-check] queue 0x%x submission %llu program %016llx: read 0x%llx+0x%llx changed between resolve and record\n", queue, static_cast<unsigned long long>(item.operation.submission), static_cast<unsigned long long>(Downgrades::ProgramHash(item.resolved->stages.empty() ? 0u : item.resolved->stages.front().program.codeAddress)), static_cast<unsigned long long>(uses[index].address), static_cast<unsigned long long>(uses[index].size));
        }
    }
    if (shortDispatch(context, item)) return;
    if (parkable && Record::RecordDispatchPipelinePending(context, device, *item.resolved)) {
        parkForBuild(device);
        return;
    }
    stage("dispatch precheck");
    {
        const HostStall::ClockPauseScope clockPause(!parkable);
        if (!Record::RecordDispatchPrecheck(context, device, *item.resolved, reason)) {
            Record::RefuseUnrecorded("dispatch", codeOf(item), reason);
            totals().refused.fetch_add(1, std::memory_order_relaxed);
            return;
        }
    }
    std::lock_guard lock(RecordMutex());
    {
        EncoderBatchGuard encoderBatch(!parkable);
        stage("recording a dispatch");
        if (Record::RecordDispatch(device.graphicsContextRef(), *item.resolved, item.groups, reason, dispatchesAhead(item))) totals().dispatches.fetch_add(1, std::memory_order_relaxed);
    }
    if (auto* recorder = device.graphicsContextRef().recorder; recorder != nullptr) recorder->BoundKeptBytes();
}

}

}
