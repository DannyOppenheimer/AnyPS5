#include "prx/libSceAgcDriver/Unified/src/Resolve/Resolver.hpp"

namespace AgcDriver::Unified::Resolve {

namespace {

struct QueueLoad {
    static constexpr std::size_t Slots = 8;
    struct Slot {
        std::atomic<std::uint32_t> queue{0};
        std::atomic<std::uint64_t> operations{0};
        std::atomic<std::uint64_t> dispatches{0};
        std::atomic<std::uint64_t> waitNanoseconds{0};
        std::atomic<std::uint64_t> heldNanoseconds{0};
    };
    std::array<Slot, Slots> slots;
    std::atomic<std::int64_t> reported{0};
};

QueueLoad& queueLoad() {
    static auto& held = *new QueueLoad();
    return held;
}

void reportQueueLoad(std::chrono::steady_clock::time_point now) {
    auto& load = queueLoad();
    const auto ticks = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count();
    auto last = load.reported.load(std::memory_order_relaxed);
    if (last == 0) {
        load.reported.compare_exchange_strong(last, ticks, std::memory_order_relaxed);
        return;
    }
    if (ticks - last < 10000 || !load.reported.compare_exchange_strong(last, ticks, std::memory_order_relaxed)) return;
    std::string line = "[recode-resolve-queues] (10 s) per queue: operations (dispatches), resolver lock wait and held ms:";
    for (auto& slot : load.slots) {
        const auto operations = slot.operations.exchange(0, std::memory_order_relaxed);
        const auto dispatches = slot.dispatches.exchange(0, std::memory_order_relaxed);
        const auto wait = slot.waitNanoseconds.exchange(0, std::memory_order_relaxed);
        const auto held = slot.heldNanoseconds.exchange(0, std::memory_order_relaxed);
        if (operations == 0u) continue;
        char text[160];
        std::snprintf(text, sizeof(text), " 0x%x %llu (%llu), wait %.0f, held %.0f;", slot.queue.load(std::memory_order_relaxed), static_cast<unsigned long long>(operations), static_cast<unsigned long long>(dispatches), static_cast<double>(wait) / 1e6, static_cast<double>(held) / 1e6);
        line += text;
    }
    std::fprintf(stderr, "%s\n", line.c_str());
}

class QueueLoadScope {
public:
    QueueLoadScope(std::uint32_t queue, bool dispatch, std::chrono::steady_clock::time_point waitStarted) : queue(queue), dispatch(dispatch), waitStarted(waitStarted) {
        if (waitStarted != std::chrono::steady_clock::time_point{}) acquired = std::chrono::steady_clock::now();
    }
    ~QueueLoadScope() {
        if (waitStarted == std::chrono::steady_clock::time_point{}) return;
        const auto now = std::chrono::steady_clock::now();
        auto& slot = queueLoad().slots[(queue >> 3u) & (QueueLoad::Slots - 1u)];
        slot.queue.store(queue, std::memory_order_relaxed);
        slot.operations.fetch_add(1, std::memory_order_relaxed);
        if (dispatch) slot.dispatches.fetch_add(1, std::memory_order_relaxed);
        slot.waitNanoseconds.fetch_add(static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(acquired - waitStarted).count()), std::memory_order_relaxed);
        slot.heldNanoseconds.fetch_add(static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(now - acquired).count()), std::memory_order_relaxed);
        reportQueueLoad(now);
    }
    QueueLoadScope(const QueueLoadScope&) = delete;
    QueueLoadScope& operator=(const QueueLoadScope&) = delete;

private:
    std::uint32_t queue;
    bool dispatch;
    std::chrono::steady_clock::time_point waitStarted;
    std::chrono::steady_clock::time_point acquired{};
};

std::chrono::steady_clock::time_point queueLoadStart() {
    return std::chrono::steady_clock::time_point{};
}

inline void Resolver::Consume(const Operation& operation, const ResolveInput& state) {
    const TableUpdates::Point tablePoint{operation.queue, operation.submission, operation.packetOffset};
    const TableUpdates::PointScope tableScope(tablePoint);
    if (operation.kind == OpKind::SubmissionEnd) TableUpdates::NoteDecoded(operation.queue, operation.submission);
    else if (operation.kind == OpKind::Copy || operation.kind == OpKind::Fill) TableUpdates::Drop(operation.address, operation.size);
    else if (IsDraw(operation.kind) || IsDispatch(operation.kind)) {
        if (operation.queue < tableAwaited.size() && std::exchange(tableAwaited[operation.queue], operation.submission) != operation.submission && !TableUpdates::AwaitEarlier(tablePoint)) tableMissed[operation.queue] = operation.submission;
        if (operation.kind == OpKind::Dispatch) applyTableUpdate(operation, state);
    }
    auto& watch = laneWatch(operation.queue);
    watch.submission.store(operation.submission, std::memory_order_relaxed);
    watch.offset.store(operation.packetOffset, std::memory_order_relaxed);
    watch.kind.store(static_cast<std::uint32_t>(operation.kind), std::memory_order_relaxed);
    const LaneStage watched(operation.queue, "resolving");
    if (!IsDraw(operation.kind) && operation.kind != OpKind::Marker) sendHeldDraws(operation.queue);
    if (operation.kind == OpKind::Flip) {
        NoteLaneFlip();
        if (Plans::Enabled()) Plans::NoteFlip();
    }
    if (IsDispatch(operation.kind)) {
        if (attachedDevice.load(std::memory_order_acquire) != nullptr && hasRefill.load(std::memory_order_acquire) && state.CurrentSubmission() != nullptr && state.CurrentSubmission()->shaders != nullptr) {
            auto early = earlyDispatch(operation, state);
            auto attempt = attemptDispatch(operation, state, early.get());
            if (attempt.resolved != nullptr) {
                pushReplayed(operation, state, std::move(attempt.resolved), true, std::move(early), std::move(attempt.packed));
                return;
            }
            auto job = dispatchJob(operation, state);
            job->item = loopItem(operation, nullptr, state);
            job->item.early = early;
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
        drainQueue(operation.queue, 0u, false, "awaiting builds: before a serial dispatch");
        std::shared_ptr<const ResolvedDraw> dispatch;
        std::shared_ptr<VulkanDevice> device;
        const Graphics::Context* bound = nullptr;
        awaitTurn(operation.queue);
        {
            const auto loadStarted = queueLoadStart();
            std::lock_guard lock(mutex);
            const QueueLoadScope loadScope(operation.queue, true, loadStarted);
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
        if (Plans::Enabled()) Plans::Note(Plans::Miss::Sync);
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
                item.colorMetadataPass = std::make_shared<Graphics::ColorMetadataPass>(*metadata);
                pushBehindBuilds(operation, std::move(item));
                return;
            }
            sendHeldDraws(operation.queue);
            drainQueue(operation.queue, 0u, false, "awaiting builds: before a color metadata pass");
            auto item = loopItem(operation, nullptr, state);
            item.colorMetadataPass = std::make_shared<Graphics::ColorMetadataPass>(*metadata);
            Loop::QueueFor(operation.queue).Push(std::move(item));
            notePushed(operation);
            return;
        } else if (operation.kind == OpKind::Draw) {
            if (auto expand = depthExpandOf(state.Live())) {
                if (poolsReplays(operation.queue)) {
                    auto item = loopItem(operation, nullptr, state);
                    item.depthExpandPass = std::make_shared<Graphics::DepthExpandPass>(*expand);
                    pushBehindBuilds(operation, std::move(item));
                    return;
                }
                sendHeldDraws(operation.queue);
                drainQueue(operation.queue, 0u, false, "awaiting builds: before a depth expand pass");
                auto item = loopItem(operation, nullptr, state);
                item.depthExpandPass = std::make_shared<Graphics::DepthExpandPass>(*expand);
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
    drainQueue(operation.queue, 0u, false, "awaiting builds: before a serial draw");
    std::shared_ptr<const ResolvedDraw> draw;
    std::shared_ptr<VulkanDevice> device;
    const Graphics::Context* bound = nullptr;
    if (operation.resolved) {
        awaitTurn(operation.queue);
        const auto loadStarted = queueLoadStart();
        std::lock_guard lock(mutex);
        const QueueLoadScope loadScope(operation.queue, false, loadStarted);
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
    Loop::Item failed;
    failed.operation = operation;
    Loop::QueueFor(operation.queue).Push(std::move(failed));
}

}

}
