#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_SRC_RESOLVE_BUILDERS_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_SRC_RESOLVE_BUILDERS_HPP

#include "prx/libSceAgcDriver/Unified/src/Resolve/Jobs.hpp"

namespace AgcDriver::Unified::Resolve {

namespace {

class ProgramBuilderPool {
public:

    void Submit(std::shared_ptr<BuiltDrawJob> job, const std::function<void(std::uint32_t)>& onDone, const std::function<void(ProgramSet&)>& onBuilt) {
        job->submittedAt = watchNow();
        std::unique_lock lock(mutex);
        if (!started) {
            committed = onDone;
            prepare = onBuilt;
            started = true;
            for (std::size_t i = 0; i < poolWorkers(); ++i) std::thread([this, i] {
                char name[16];
                std::snprintf(name, sizeof(name), "rc builder %zu", i);
                AgcDriver::DriverDetail::NameDriverThread(name);
                CpuCacheProfile::PinBuilderWorker(name);
                HostStall::MarkGuestBlockingThread();
                if (i == 0u) StartBuilderSampler();
                worker();
            }).detach();
        }
        if (const auto ticket = job->memoryTicket; early.Early(ticket)) {
            early.Hold(ticket, std::move(job));
            return;
        }
        if (job->renew) queue.push_front(std::move(job));
        else queue.push_back(std::move(job));
        const bool wakes = noteWaiting();
        lock.unlock();
        if (wakes) cv.notify_one();
    }

    void NoteMemoryCollected(std::uint64_t ticket) {
        std::unique_lock lock(mutex);
        if (early.Cover(ticket, [&](std::shared_ptr<BuiltDrawJob> job) { queue.push_back(std::move(job)); }) == 0u) return;
        const bool wakes = noteWaiting();
        lock.unlock();
        if (wakes) cv.notify_all();
    }

private:
    static constexpr std::size_t MostWatching = 2;
    static constexpr std::int64_t WatchNanoseconds = 50000;

    [[nodiscard]] bool noteWaiting() {
        waiting.store(queue.size(), std::memory_order_release);
        return sleeping != 0u && queue.size() > watching;
    }

    [[nodiscard]] bool watch() const {
        const auto until = Waits::Now() + WatchNanoseconds;
        do {
            for (int round = 0; round < 32; ++round) {
                if (waiting.load(std::memory_order_acquire) != 0u) return true;
                Waits::Pause();
            }
        } while (Waits::Now() < until);
        return false;
    }

    std::shared_ptr<BuiltDrawJob> take() {
        const std::size_t maxWatching = CpuCacheProfile::Current().builderMostWatching;
        std::unique_lock lock(mutex);
        while (queue.empty()) {
            if (watching < maxWatching && Waits::Enabled()) {
                ++watching;
                lock.unlock();
                const bool found = watch();
                lock.lock();
                --watching;
                if (found) continue;
            }
            if (!queue.empty()) break;
            ++sleeping;
            cv.wait(lock, [&] { return !queue.empty(); });
            --sleeping;
        }
        auto job = std::move(queue.front());
        queue.pop_front();
        const bool wakes = noteWaiting();
        lock.unlock();
        if (wakes) cv.notify_one();
        return job;
    }

    static void build(BuiltDrawJob& job) {
        const auto& targets = *job.targets;
        ProgramInputs inputs{job.Whole(), *job.submission->shaders, *targets.context, targets.graphics, targets.fixedSlots, targets.templates};
        if (job.dispatch) {
            inputs.computeWave32 = &targets.wave32;
            inputs.computeWave64 = &targets.wave64;
            job.built = BuildComputeProgram(inputs, job.Op().dispatch, job.Programs(), job.reason);
        } else {
            job.built = BuildPrograms(inputs, job.Op().draw, job.Programs(), job.reason);
        }
    }

    static void buildWitnessed(BuiltDrawJob& job) {
        constexpr std::uint32_t Rounds = 3;
        auto& witness = job.early->witness;
        witness = EarlyResolve::Witness::Unknown();
        build(job);
        for (std::uint32_t round = 0; round < Rounds && job.built; ++round) {
            auto taken = EarlyResolve::Witness::Take(readsOf(job.Programs()), EarlyResolve::GuestAccess());
            job.programSet.reset();
            build(job);
            if (!job.built || !taken.Covers(readsOf(job.Programs()))) continue;
            witness = std::move(taken);
            return;
        }
    }

    void worker() {
        for (;;) {
            const auto job = take();
            const auto followers = std::move(job->followers);
            const auto resolvingQueue = job->Op().queue;
            const bool batched = !followers.empty();
            bool asks = run(job, batched);
            for (const auto& follower : followers) asks = run(follower, true) || asks;
            DrawPacks::Close();
            if (asks && committed) committed(resolvingQueue);
        }
    }

    bool run(const std::shared_ptr<BuiltDrawJob>& job, bool batched) {
        const auto startedAt = std::chrono::steady_clock::now();
        bool replayed = false;
        const auto resolvingQueue = job->Op().queue;
        setResolvingQueue(resolvingQueue);
        const TableUpdates::PointScope tablePoint({resolvingQueue, job->Op().submission, job->Op().packetOffset});
        try {
            replayed = job->replay != nullptr && job->replay(job->resolver, *job);
            if (replayed) job->built = false;
            else if (job->early != nullptr) buildWitnessed(*job);
            else build(*job);
            if (job->built && prepare) prepare(job->Programs());
            job->buildNanoseconds = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - startedAt).count());
            if (!replayed && job->finish != nullptr) job->finish(job->resolver, *job);
        } catch (const std::exception& error) {
            job->built = false;
            job->reason = error.what();
        }
        setResolvingQueue(~0u);
        job->done.store(true, std::memory_order_release);
        std::atomic_thread_fence(std::memory_order_seq_cst);
        if (job->doneWaiters.load(std::memory_order_acquire) != 0u) {
            std::lock_guard doneLock(job->doneMutex);
            job->doneCv.notify_all();
        }
        if (job->renew) {
            job->renew(*job);
            return false;
        }
        if (batched && !replayed && committed) {
            committed(resolvingQueue);
            return false;
        }
        return true;
    }

    SrwMutex mutex;
    SrwCondVar cv;
    std::deque<std::shared_ptr<BuiltDrawJob>> queue;
    HeldForTickets<std::shared_ptr<BuiltDrawJob>> early;
    alignas(64) std::atomic<std::size_t> waiting{0};
    std::size_t watching = 0;
    std::size_t sleeping = 0;
    std::function<void(std::uint32_t)> committed;
    std::function<void(ProgramSet&)> prepare;
    bool started = false;
};

}

}

#endif
