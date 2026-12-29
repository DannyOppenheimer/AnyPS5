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
    if (!IsDraw(operation.kind) && !StaysAmongDraws(operation)) sendHeldDraws(operation.queue);
    if (operation.kind == OpKind::Flip) {
        NoteLaneFlip();
        if (Plans::Enabled()) Plans::NoteFlip();
    }
    if (IsDispatch(operation.kind)) {
        if (attachedDevice.load(std::memory_order_acquire) != nullptr && hasRefill.load(std::memory_order_acquire) && state.CurrentSubmission() != nullptr && state.CurrentSubmission()->shaders != nullptr) {
            if (poolsDispatch(operation, state)) {
                poolDispatch(operation, state);
                return;
            }
            awaitMemory(operation, state);
            auto early = earlyDispatch(operation, state);
            auto attempt = attemptDispatch(operation, state, early.get());
            if (attempt.resolved != nullptr) {
                pushReplayed(operation, state, std::move(attempt.resolved), true, std::move(early), std::move(attempt.packed));
                return;
            }
            auto job = dispatchJob(operation, state);
            job->held = loopItem(operation, nullptr, state);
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
        awaitMemory(operation, state);
        drainQueue(operation.queue, 0u, false, "awaiting builds: before a serial dispatch");
        std::shared_ptr<const ResolvedDraw> dispatch;
        std::shared_ptr<VulkanDevice> device;
        const Graphics::Context* bound = nullptr;
        awaitTurn(operation.queue);
        {
            std::lock_guard lock(mutex);
            setResolvingQueue(operation.queue);
            dispatch = resolveDispatch(operation, state);
            setResolvingQueue(~0u);
            device = attached;
            bound = context.get();
        }
        noteWriters(operation, dispatch.get());
        if (dispatch != nullptr && device != nullptr && bound != nullptr) Record::PrebuildDispatch(*bound, *device, *dispatch);
        Loop::QueueFor(operation.queue).Push(loopItem(operation, std::move(dispatch), state));
        notePushed(operation);
        return;
    }
    if (!IsDraw(operation.kind)) {
        if (holdMarker(operation, state)) return;
        const bool ordering = orderingWait(operation);
        if (ordering && operation.queue < LaneQueues) orderingWaits[operation.queue].emplace(operation.submission, operation.packetOffset);
        if ((!ordering || operation.queue < LaneQueues) && deferBehindBuilds(operation, state)) return;
        drainQueue(operation.queue, 0u, false, "awaiting builds: before a non-draw");
        Loop::QueueFor(operation.queue).Push(loopItem(operation, nullptr, state));
        notePushed(operation);
        return;
    }
    if (operation.resolved) {
        if (const auto metadata = Graphics::DecodeColorMetadataPass(state.Live())) {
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
        } else if (operation.kind == OpKind::Draw) {
            if (auto expand = depthExpandOf(state.Live())) {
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
        }
    }
    if (operation.resolved && attachedDevice.load(std::memory_order_acquire) != nullptr && hasRefill.load(std::memory_order_acquire) && state.CurrentSubmission() != nullptr && state.CurrentSubmission()->shaders != nullptr) {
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
    awaitMemory(operation, state);
    drainQueue(operation.queue, 0u, false, "awaiting builds: before a serial draw");
    std::shared_ptr<const ResolvedDraw> draw;
    std::shared_ptr<VulkanDevice> device;
    const Graphics::Context* bound = nullptr;
    if (operation.resolved) {
        awaitTurn(operation.queue);
        std::lock_guard lock(mutex);
        setResolvingQueue(operation.queue);
        draw = resolve(operation, state);
        setResolvingQueue(~0u);
        device = attached;
        bound = context.get();
    }
    noteWriters(operation, draw.get());
    if (draw != nullptr && device != nullptr && bound != nullptr) static_cast<void>(Record::RecordDrawPipelinePending(*bound, *draw, false));
    Loop::QueueFor(operation.queue).Push(loopItem(operation, std::move(draw), state));
    notePushed(operation);
    return;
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
