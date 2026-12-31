#include "prx/libSceAgcDriver/Unified/src/Resolve/Resolver.hpp"

namespace AgcDriver::Unified::Resolve {

namespace {

inline void Resolver::Consume(const Operation& operation, const ResolveInput& state) {
    const TableUpdates::Point tablePoint{operation.queue, operation.submission, operation.packetOffset};
    const TableUpdates::PointScope tableScope(tablePoint);
    if (operation.kind == OpKind::SubmissionEnd) TableUpdates::NoteDecoded(operation.queue, operation.submission);
    else if (operation.kind == OpKind::Copy || operation.kind == OpKind::Fill || operation.kind == OpKind::SampleDump) TableUpdates::Drop(operation.address, operation.size);
    else if (IsDraw(operation.kind) || IsDispatch(operation.kind)) {
        if (operation.queue < tableAwaited.size() && std::exchange(tableAwaited[operation.queue], operation.submission) != operation.submission && !TableUpdates::AwaitEarlier(tablePoint)) tableMissed[operation.queue] = operation.submission;
        if (operation.kind == OpKind::Dispatch) applyTableUpdate(operation, state);
    }
    auto& watch = laneWatch(operation.queue);
    watch.submission.store(operation.submission, std::memory_order_relaxed);
    watch.offset.store(operation.packetOffset, std::memory_order_relaxed);
    watch.kind.store(static_cast<std::uint32_t>(operation.kind), std::memory_order_relaxed);
    std::optional<LaneStage> watched;
    if (!IsDraw(operation.kind)) watched.emplace(operation.queue, "resolving");
    const bool holdsDispatch = IsDispatch(operation.kind) && poolsReplays(operation.queue) && canResolve(state);
    if (!IsDraw(operation.kind) && !holdsDispatch && !StaysAmongDraws(operation)) sendHeldDraws(operation.queue);
    if (operation.kind == OpKind::Flip) {
        NoteLaneFlip();
        if (Plans::Enabled()) Plans::NoteFlip();
    }
    if (holdsDispatch) return holdDispatch(operation, state);
    if (IsDispatch(operation.kind)) {
        if (canResolve(state)) {
            awaitMemory(operation, state);
            auto early = earlyDispatch(operation, state);
            auto attempt = attemptDispatch(operation, state, early.get());
            if (attempt.resolved != nullptr) {
                Record::WakeOnBuilder(*attempt.resolved);
                Record::AnswerOnBuilder(attempt.packed.pack, attempt.packed.index, operation.submission);
                pushReplayed(operation, state, std::move(attempt.resolved), true, std::move(early), std::move(attempt.packed));
                return;
            }
            auto job = dispatchJob(operation, state, false);
            job->Item().early = early;
            job->early = std::move(early);
            takeAttempt(*job, std::move(attempt));
            {
                std::lock_guard pendingLock(pendingMutex);
                pushPendingLocked(operation.queue, job);
            }
            builderPool.Submit(job, [this](std::uint32_t queue) { askCommit(queue); }, [this](ProgramSet& programs) { prepareTables(programs); });
            drainQueue(operation.queue, PendingLimit, false, "awaiting builds: pending limit at a dispatch");
            drainQueue(operation.queue, 0u, true);
            return;
        }
        drainQueue(operation.queue, 0u, false, "awaiting builds: before a dispatch without a device");
        noteNoDevice(true);
        Loop::QueueFor(operation.queue).Push(loopItem(operation, nullptr, state));
        notePushed(operation);
        return;
    }
    if (!IsDraw(operation.kind)) {
        if (holdMarker(operation, state)) return;
        if (operation.kind == OpKind::LabelStore && operation.queue == 0u && operation.address != 0u && operation.size != 0u) {
            laneLabelStores[static_cast<std::size_t>((operation.address >> 3u) & (LaneLabelStoreSlots - 1u))] = {
                operation.address, operation.size, operation.submission, operation.packetOffset};
        }
        Operation stamped = operation;
        if (stamped.kind == OpKind::Wait && stamped.queue == 0u && stamped.address != 0u && (stamped.size == 4u || stamped.size == 8u) && stamped.function != 0u) {
            const auto bytes = static_cast<std::size_t>(stamped.size);
            const auto& laneStore = laneLabelStores[static_cast<std::size_t>((stamped.address >> 3u) & (LaneLabelStoreSlots - 1u))];
            const bool laneStorePending = laneStore.submission != 0u
                && laneStore.address < stamped.address + bytes
                && stamped.address < laneStore.address + laneStore.bytes
                && !Loop::Passed(0u, laneStore.submission, laneStore.offset);
            if (!laneStorePending
                && !Loop::LabelPending(stamped.address, bytes)
                && GuestMemory::Accessible(reinterpret_cast<const void*>(static_cast<std::uintptr_t>(stamped.address)), bytes)
                && MemoryCore::Get().WriterAwaited(stamped.address) == 0u) {
                const auto latest = Labels::Table().Latest(stamped.address, bytes);
                const auto guest = Pm4::LoadLabel(stamped.address, bytes);
                if (Pm4::WaitCompares(stamped.function, stamped.value, stamped.mask, guest)) {
                    stamped.earlyWaitValue = guest;
                    stamped.earlyWaitLabelStamp = latest ? latest->stamp : 0u;
                    stamped.earlyWaitSharedStamp = Events::Shared().SettledSerial();
                    const auto quietFloor = MemoryCore::Get().QuietWaitFloor(stamped.submission, stamped.address, bytes, latest ? latest->floor : 0u, true);
                    stamped.earlyWaitFloor = quietFloor != 0u ? quietFloor : MemoryCore::Get().BumpCheckEpoch();
                    if (quietFloor == 0u) static_cast<void>(Intake::CollectedFor(stamped.earlyWaitFloor));
                }
            }
        }
        const bool ordering = orderingWait(stamped);
        if (ordering && stamped.queue < LaneQueues) orderingWaits[stamped.queue].emplace(stamped.submission, stamped.packetOffset);
        if ((!ordering || stamped.queue < LaneQueues) && deferBehindBuilds(stamped, state)) return;
        drainQueue(stamped.queue, 0u, false, "awaiting builds: before a non-draw");
        Loop::QueueFor(stamped.queue).Push(loopItem(stamped, nullptr, state));
        notePushed(stamped);
        return;
    }
    if (operation.resolved) {
        const auto contextVersion = operation.queue < LaneQueues ? state.versions.context : 0u;
        const bool skipColorMeta = contextVersion != 0u && noColorMetaContext[operation.queue] == contextVersion;
        if (const auto metadata = skipColorMeta ? std::optional<Graphics::ColorMetadataPass>{} : Graphics::DecodeColorMetadataPass(state.Live())) {
            if (poolsReplays(operation.queue)) {
                auto item = loopItem(operation, nullptr, state);
                item->colorMetadataPass = std::make_shared<Graphics::ColorMetadataPass>(*metadata);
                pushBehindBuilds(operation, std::move(item));
                return;
            }
            sendHeldDraws(operation.queue);
            drainQueue(operation.queue, 0u, false, "awaiting builds: before a color metadata pass");
            auto item = loopItem(operation, nullptr, state);
            item->colorMetadataPass = std::make_shared<Graphics::ColorMetadataPass>(*metadata);
            Loop::QueueFor(operation.queue).Push(std::move(item));
            notePushed(operation);
            return;
        }
        if (contextVersion != 0u && !skipColorMeta) noColorMetaContext[operation.queue] = contextVersion;
        if (operation.kind == OpKind::Draw) {
            const bool skipDepthExpand = contextVersion != 0u && noDepthExpandContext[operation.queue] == contextVersion;
            if (auto expand = skipDepthExpand ? std::optional<Graphics::DepthExpandPass>{} : depthExpandOf(state.Live())) {
                if (poolsReplays(operation.queue)) {
                    auto item = loopItem(operation, nullptr, state);
                    item->depthExpandPass = std::make_shared<Graphics::DepthExpandPass>(*expand);
                    pushBehindBuilds(operation, std::move(item));
                    return;
                }
                sendHeldDraws(operation.queue);
                drainQueue(operation.queue, 0u, false, "awaiting builds: before a depth expand pass");
                auto item = loopItem(operation, nullptr, state);
                item->depthExpandPass = std::make_shared<Graphics::DepthExpandPass>(*expand);
                Loop::QueueFor(operation.queue).Push(std::move(item));
                notePushed(operation);
                return;
            }
            if (contextVersion != 0u && !skipDepthExpand) noDepthExpandContext[operation.queue] = contextVersion;
        }
    }
    if (operation.resolved && canResolve(state)) {
        if (poolsReplays(operation.queue)) {
            holdDraw(operation, state);
            return;
        }
        awaitMemory(operation, state);
        awaitTurn(operation.queue);
        auto attempt = Plans::Enabled() ? attemptReplay(operation, state, false) : PlanAttempt{};
        if (attempt.resolved != nullptr) {
            pushReplayed(operation, state, std::move(attempt.resolved), false);
            return;
        }
        auto job = drawJob(operation, state);
        takeAttempt(*job, std::move(attempt));
        {
            std::lock_guard pendingLock(pendingMutex);
            pushPendingLocked(operation.queue, job);
        }
        builderPool.Submit(job, [this](std::uint32_t queue) { askCommit(queue); }, [this](ProgramSet& programs) { prepareTables(programs); });
        drainQueue(operation.queue, PendingLimit, false, "awaiting builds: pending limit at a draw");
        drainQueue(operation.queue, 0u, true);
        return;
    }
    sendHeldDraws(operation.queue);
    drainQueue(operation.queue, 0u, false, "awaiting builds: before a draw without a device");
    if (operation.resolved) noteNoDevice(false);
    Loop::QueueFor(operation.queue).Push(loopItem(operation, nullptr, state));
    notePushed(operation);
}

inline void Resolver::ConsumeFailed(const Operation& operation, const char* what) {
    const std::string reason = std::string("resolve threw: ") + what;
    {
        std::lock_guard lock(refusalMutex);
        lastRefusal = reason;
        if (thrown.insert(reason.substr(0, 80)).second) std::fprintf(stderr, "[recode-resolve] first exception while resolving: %s\n", what);
    }
    auto failed = Loop::NewItem();
    failed->operation = operation;
    Loop::QueueFor(operation.queue).Push(std::move(failed));
}

}

}
