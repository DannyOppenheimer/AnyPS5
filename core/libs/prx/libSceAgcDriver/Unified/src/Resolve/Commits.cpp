#include "prx/libSceAgcDriver/Unified/src/Resolve/Resolver.hpp"

namespace AgcDriver::Unified::Resolve {

namespace {

inline void Resolver::askCommit(std::uint32_t queue) {
    {
        std::lock_guard lock(commitThreadMutex);
        commitAsked.insert(queue);
        if (!commitThreadStarted) {
            commitThreadStarted = true;
            std::thread([this] {
                AgcDriver::DriverDetail::NameDriverThread("rc commit");
                commitLoop();
            }).detach();
        }
    }
    commitThreadCv.notify_one();
}

inline void Resolver::commitLoop() {
    for (;;) {
        std::set<std::uint32_t> queues;
        {
            std::unique_lock lock(commitThreadMutex);
            commitThreadCv.wait(lock, [&] { return !commitAsked.empty(); });
            queues.swap(commitAsked);
        }
        for (const auto queue : queues) commitReady(queue);
    }
}

inline SrwMutex& Resolver::commitMutexFor(std::uint32_t queue) {
    std::lock_guard pendingLock(pendingMutex);
    auto& slot = commitMutexes[queue];
    if (slot == nullptr) slot = std::make_unique<SrwMutex>();
    return *slot;
}

inline std::shared_ptr<BuiltDrawJob> Resolver::takeReady(std::uint32_t queue, std::size_t keepLimit, std::shared_ptr<BuiltDrawJob>& waitFor) {
    std::lock_guard pendingLock(pendingMutex);
    auto found = pendingBuilds.find(queue);
    if (found == pendingBuilds.end() || found->second.size() <= keepLimit) return nullptr;
    if (!found->second.front()->done.load(std::memory_order_acquire)) {
        waitFor = found->second.front();
        return nullptr;
    }
    auto job = std::move(found->second.front());
    found->second.pop_front();
    if (queue < FastQueueCounts) noteRoom(pendingQueueCounts[queue].fetch_sub(1u, std::memory_order_seq_cst) - 1u);
    return job;
}

inline void Resolver::noteLaneWait(const BuiltDrawJob& job, std::uint64_t codeAddress) {
    std::lock_guard lock(laneWaitMutex);
    auto& all = laneWaitTotals;
    all.jobs++;
    all.build += job.buildNanoseconds;
    static const JobCosts none;
    const auto& costs = job.costs != nullptr ? *job.costs : none;
    all.parked += costs.parked;
    if (job.buildNanoseconds >= 200'000u) all.slow++;
    const auto started = job.startedAt.load(std::memory_order_relaxed);
    if (started > job.submittedAt) all.delay += static_cast<std::uint64_t>(started - job.submittedAt);
    const auto waited = costs.waitedQueued + costs.waitedBuilding;
    if (waited != 0u) {
        auto& entry = laneWaits[Downgrades::ProgramHash(codeAddress)];
        entry.jobs++;
        entry.waited += waited;
        entry.queued += costs.waitedQueued;
        entry.build += job.buildNanoseconds;
        entry.parked += costs.parked;
        for (std::size_t phase = 0; phase < PhaseCount && job.programSet != nullptr; ++phase) entry.phases[phase] += job.programSet->nanoseconds[phase];
        entry.readBack += costs.readBack;
        entry.flush.lockWait += costs.flush.lockWait;
        entry.flush.staged += costs.flush.staged;
        entry.flush.protect += costs.flush.protect;
        all.waited += waited;
        all.queued += costs.waitedQueued;
    }
    const auto now = watchNow();
    if (laneWaitReported == 0) laneWaitReported = now;
    if (now - laneWaitReported < 10'000'000'000ll) return;
    laneWaitReported = now;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> order;
    for (const auto& [hash, entry] : laneWaits) order.emplace_back(entry.waited, hash);
    std::sort(order.begin(), order.end(), std::greater<>());
    std::string line;
    for (std::size_t index = 0; index < order.size() && index < 12u; ++index) {
        const auto& entry = laneWaits[order[index].second];
        const auto each = [&](std::uint64_t value) { return entry.jobs != 0u ? value / 1e3 / static_cast<double>(entry.jobs) : 0.0; };
        char text[640];
        std::snprintf(text, sizeof(text), "; %016llx %llu jobs waited %.1f ms (queued %.1f), build %.0f us each (parked %.0f; decode %.0f, prepare %.0f, capture %.0f, materialize %.0f, variant %.0f; read back %.0f, lock wait %.0f, staged %.0f, protect %.0f)",static_cast<unsigned long long>(order[index].second), static_cast<unsigned long long>(entry.jobs), entry.waited / 1e6, entry.queued / 1e6, each(entry.build), each(entry.parked), each(entry.phases[PhaseDecode]), each(entry.phases[PhasePrepare]), each(entry.phases[PhaseCapture]), each(entry.phases[PhaseMaterialize]), each(entry.phases[PhaseVariant]), each(entry.readBack), each(entry.flush.lockWait), each(entry.flush.staged), each(entry.flush.protect));
        line += text;
    }
    std::fprintf(stderr, "[recode-lane-waits] 10 s: %llu jobs (%llu of them built in 200 us or more, %.1f ms parked in all), build %.0f us and start delay %.0f us each; lane waited %.1f ms on %zu programs (%.1f ms on jobs not yet started)%s\n", static_cast<unsigned long long>(all.jobs), static_cast<unsigned long long>(all.slow), all.parked / 1e6, all.jobs != 0u ? all.build / 1e3 / static_cast<double>(all.jobs) : 0.0, all.jobs != 0u ? all.delay / 1e3 / static_cast<double>(all.jobs) : 0.0, all.waited / 1e6, laneWaits.size(), all.queued / 1e6, line.c_str());
    laneWaits.clear();
    laneWaitTotals = {};
}

inline void Resolver::commitJob(std::uint32_t queue, BuiltDrawJob& job) {
    if (job.passthrough) {
        if (job.replayed && job.item.resolved != nullptr) finishReplayed(job.operation, *job.item.resolved, job.dispatch);
        Loop::QueueFor(queue).Push(std::move(job.item));
        notePushed(job.operation);
        return;
    }
    StageCosts::Note(StageCosts::Stage::Resolve, 0u, 1u);
    std::shared_ptr<const ResolvedDraw> draw;
    std::shared_ptr<VulkanDevice> device;
    const Graphics::Context* bound = nullptr;
    {
        std::lock_guard lock(mutex);
        auto* learned = job.learn ? &job.learned : nullptr;
        draw = job.dispatch ? finishBuiltDispatch(job, learned) : finishBuiltDraw(job, learned);
        device = attached;
        bound = context.get();
    }
    if (job.learn && draw != nullptr) learnPlan(job, *draw);
    noteWriters(job.operation, draw.get());
    if (draw != nullptr && device != nullptr && bound != nullptr) {
        if (job.dispatch) Record::PrebuildDispatch(*bound, *device, *draw);
        else static_cast<void>(Record::RecordDrawPipelinePending(*bound, *draw, false));
    }
    if (!job.dispatch && draw != nullptr && job.item.parameters) {
        auto packed = DrawPacks::Add(*draw, *job.item.parameters);
        job.item.pack = std::move(packed.pack);
        job.item.packDraw = packed.index;
        job.item.offsetRefusal = ApplyDrawOffsets(*draw, *job.item.parameters);
    }
    if (job.dispatch && draw != nullptr) {
        auto packed = DrawPacks::AddDispatch(*draw);
        job.item.pack = std::move(packed.pack);
        job.item.packDraw = packed.index;
    }
    job.item.resolved = std::move(draw);
    if (!job.dispatch && job.item.resolved != nullptr) {
        job.item.prepared = Record::PrepareOnBuilder(*job.item.resolved, job.operation.submission);
        if (job.item.parameters && job.item.offsetRefusal == nullptr) job.item.follows = DrawPacks::NoteCall({job.item.pack, job.item.packDraw}, job.item.resolved, *job.item.parameters);
    }
    Loop::QueueFor(queue).Push(std::move(job.item));
    notePushed(job.operation);
}

inline void Resolver::commitReady(std::uint32_t queue) {
    auto& commitMutex = commitMutexFor(queue);
    std::lock_guard commitLock(commitMutex);
    const auto previous = currentResolvingQueue();
    setResolvingQueue(queue);
    for (;;) {
        std::shared_ptr<BuiltDrawJob> waitFor;
        auto job = takeReady(queue, 0u, waitFor);
        if (job == nullptr) break;
        const InFlightRelease release{this, queue};
        try {
            commitJob(queue, *job);
        } catch (const std::exception& error) {
            std::fprintf(stderr, "[recode-resolve] commit on a builder threw: %s\n", error.what());
            job->item.resolved = nullptr;
            Loop::QueueFor(queue).Push(std::move(job->item));
            notePushed(job->operation);
        }
        job->Release();
    }
    setResolvingQueue(previous);
}

inline void Resolver::awaitRoom(std::uint32_t queue, std::size_t keepLimit) {
    constexpr auto LongestWait = std::chrono::milliseconds(1);
    const LaneStage watched(queue, "awaiting room for more builds");
    std::unique_lock lock(roomMutex);
    roomWaiters.fetch_add(1u, std::memory_order_seq_cst);
    roomCv.wait_for(lock, LongestWait, [&] { return pendingQueueCounts[queue].load(std::memory_order_seq_cst) <= keepLimit; });
    roomWaiters.fetch_sub(1u, std::memory_order_seq_cst);
}

inline void Resolver::noteRoom(std::size_t pending) {
    if (pending > PendingLimit || roomWaiters.load(std::memory_order_seq_cst) == 0u) return;
    { std::lock_guard lock(roomMutex); }
    roomCv.notify_all();
}

inline bool Resolver::lockForCommit(std::unique_lock<SrwMutex>& commitLock, std::uint32_t queue, std::size_t keepLimit) {
    if (keepLimit != 0u && queue < FastQueueCounts) {
        constexpr auto SpinLimit = std::chrono::microseconds(100);
        const auto started = std::chrono::steady_clock::now();
        while (!commitLock.try_lock()) {
            if (pendingQueueCounts[queue].load(std::memory_order_acquire) <= keepLimit) return false;
            if (std::chrono::steady_clock::now() - started >= SpinLimit) {
                awaitRoom(queue, keepLimit);
                continue;
            }
            Waits::Pause();
        }
        return true;
    }
    commitLock.lock();
    return true;
}

inline void Resolver::drainQueue(std::uint32_t queue, std::size_t keepLimit, bool onlyReady, const char* why) {
    if (queue < FastQueueCounts) {
        if (onlyReady) {
            if (pendingQueueCounts[queue].load(std::memory_order_acquire) == 0u) return;
        } else if (keepLimit == 0u) {
            if (inFlightQueueCounts[queue].load(std::memory_order_acquire) == 0u) return;
        } else {
            if (pendingQueueCounts[queue].load(std::memory_order_acquire) <= keepLimit) return;
        }
    }
    auto& commitMutex = commitMutexFor(queue);
    for (;;) {
        std::shared_ptr<BuiltDrawJob> waitFor;
        {
            std::unique_lock commitLock(commitMutex, std::defer_lock);
            if (onlyReady) {
                if (!commitLock.try_lock()) return;
            } else if (!lockForCommit(commitLock, queue, keepLimit)) {
                return;
            }
            for (;;) {
                auto job = takeReady(queue, keepLimit, waitFor);
                if (job == nullptr) break;
                const InFlightRelease release{this, queue};
                commitJob(queue, *job);
                job->Release();
            }
        }
        if (waitFor == nullptr || onlyReady) return;
        const auto wallStarted = std::chrono::steady_clock::now();
        {
            const LaneStage watched(queue, why != nullptr ? why : waitFor->dispatch ? "awaiting a pooled dispatch build" : "awaiting a pooled draw build");
            static_cast<void>(Waits::Enabled() && Waits::Spin(Waits::Kind::Lane, [&] { return waitFor->done.load(std::memory_order_acquire); }));
            std::unique_lock doneLock(waitFor->doneMutex);
            waitFor->doneCv.wait(doneLock, [&] { return waitFor->done.load(std::memory_order_acquire); });
        }
        StageCosts::Note(StageCosts::Stage::Resolve, elapsed(wallStarted), 0u);
    }
}

inline void Resolver::drainAllQueues() {
    std::vector<std::uint32_t> queues;
    {
        std::lock_guard pendingLock(pendingMutex);
        for (const auto& [queue, list] : pendingBuilds) {
            if (!list.empty()) queues.push_back(queue);
        }
    }
    for (const auto queue : queues) drainQueue(queue);
}

inline void Resolver::pushPendingLocked(std::uint32_t queue, std::shared_ptr<BuiltDrawJob> job) {
    pendingBuilds[queue].push_back(std::move(job));
    if (queue < FastQueueCounts) {
        pendingQueueCounts[queue].fetch_add(1u, std::memory_order_release);
        inFlightQueueCounts[queue].fetch_add(1u, std::memory_order_release);
    }
}

}

}
