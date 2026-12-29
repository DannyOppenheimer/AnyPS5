#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_CONSUMETICKETS_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_CONSUMETICKETS_HPP

#include "prx/libSceAgcDriver/Unified/include/FastLock.hpp"
#include "prx/libSceAgcDriver/Unified/include/Waits.hpp"
#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

namespace AgcDriver::Unified {

class ConsumeTickets {
public:
    [[nodiscard]] std::uint64_t Take(bool endsFrame = false) {
        if (!endsFrame) return taken.fetch_add(1u, std::memory_order_acq_rel) + 1u;
        std::lock_guard lock(frameEndsMutex);
        frameEnds.push_back(taken.fetch_add(1u, std::memory_order_acq_rel) + 1u);
        return frameEnds.back();
    }

    template <typename TConsume, typename TEndFrames>
    bool Cover(std::uint64_t ticket, TConsume&& consume, TEndFrames&& endFrames) {
        if (Covered() >= ticket) return false;
        {
            std::lock_guard lock(mutex);
            if (covered.load(std::memory_order_relaxed) >= ticket) return false;
            const auto through = taken.load(std::memory_order_acquire);
            std::forward<TConsume>(consume)();
            std::forward<TEndFrames>(endFrames)(takeFrameEnds(through));
            covered.store(through, std::memory_order_seq_cst);
        }
        if (waiting.load(std::memory_order_seq_cst) != 0u) {
            { std::lock_guard lock(waitMutex); }
            advanced.notify_all();
        }
        return true;
    }

    template <typename TConsume>
    bool Cover(std::uint64_t ticket, TConsume&& consume) {
        return Cover(ticket, std::forward<TConsume>(consume), [](std::size_t) {});
    }

    void Await(std::uint64_t ticket) {
        const auto reached = [&] { return covered.load(std::memory_order_seq_cst) >= ticket; };
        if (reached() || Waits::Spin(Waits::Kind::Publish, reached)) return;
        const auto sleptAt = Waits::Now();
        waiting.fetch_add(1u, std::memory_order_seq_cst);
        {
            std::unique_lock lock(waitMutex);
            advanced.wait(lock, reached);
        }
        waiting.fetch_sub(1u, std::memory_order_relaxed);
        Waits::NoteSleep(Waits::Kind::Publish, sleptAt);
    }

    [[nodiscard]] std::uint64_t Covered() const noexcept { return covered.load(std::memory_order_acquire); }

private:
    std::size_t takeFrameEnds(std::uint64_t through) {
        std::lock_guard lock(frameEndsMutex);
        const auto later = std::ranges::upper_bound(frameEnds, through);
        const auto count = static_cast<std::size_t>(later - frameEnds.begin());
        frameEnds.erase(frameEnds.begin(), later);
        return count;
    }

    std::atomic<std::uint64_t> taken{0};
    std::atomic<std::uint64_t> covered{0};
    SrwMutex mutex;
    SrwMutex frameEndsMutex;
    std::vector<std::uint64_t> frameEnds;
    SrwMutex waitMutex;
    SrwCondVar advanced;
    std::atomic<std::uint32_t> waiting{0};
};

template <typename TItem>
class HeldForTickets {
public:
    [[nodiscard]] bool Early(std::uint64_t ticket) const noexcept { return ticket > covered; }
    void Hold(std::uint64_t ticket, TItem item) { held.emplace_back(ticket, std::move(item)); }

    template <typename TGive>
    std::size_t Cover(std::uint64_t ticket, TGive&& give) {
        covered = std::max(covered, ticket);
        std::size_t kept = 0;
        for (auto& entry : held) {
            if (entry.first <= covered) {
                give(std::move(entry.second));
                continue;
            }
            if (auto& place = held[kept++]; &place != &entry) place = std::move(entry);
        }
        const auto given = held.size() - kept;
        held.resize(kept);
        return given;
    }

private:
    std::uint64_t covered = 0;
    std::vector<std::pair<std::uint64_t, TItem>> held;
};

class ConsumeAhead {
public:
    ConsumeAhead(std::function<void(std::uint64_t ticket)> cover, std::function<void()> starts) : cover(std::move(cover)), thread([this, starts = std::move(starts)] {
        if (starts) starts();
        run();
    }) {}
    ~ConsumeAhead() {
        stops.store(true, std::memory_order_seq_cst);
        signal.fetch_add(1u, std::memory_order_seq_cst);
        signal.notify_one();
        thread.join();
    }
    ConsumeAhead(const ConsumeAhead&) = delete;
    ConsumeAhead& operator=(const ConsumeAhead&) = delete;

    void Want(std::uint64_t ticket) {
        auto seen = wanted.load(std::memory_order_relaxed);
        while (seen < ticket && !wanted.compare_exchange_weak(seen, ticket, std::memory_order_seq_cst)) {
        }
        if (seen >= ticket || !sleeps.load(std::memory_order_seq_cst)) return;
        signal.fetch_add(1u, std::memory_order_seq_cst);
        signal.notify_one();
    }

private:
    void run() {
        std::uint64_t done = 0;
        while (!stops.load(std::memory_order_acquire)) {
            if (const auto ticket = wanted.load(std::memory_order_acquire); ticket > done) {
                cover(ticket);
                done = ticket;
                continue;
            }
            if (Waits::Spin(Waits::Kind::Publish, [&] { return wanted.load(std::memory_order_acquire) > done || stops.load(std::memory_order_acquire); })) continue;
            const auto seen = signal.load(std::memory_order_seq_cst);
            sleeps.store(true, std::memory_order_seq_cst);
            if (wanted.load(std::memory_order_seq_cst) <= done && !stops.load(std::memory_order_seq_cst)) signal.wait(seen, std::memory_order_seq_cst);
            sleeps.store(false, std::memory_order_seq_cst);
        }
    }

    std::function<void(std::uint64_t ticket)> cover;
    std::atomic<std::uint64_t> wanted{0};
    std::atomic<std::uint32_t> signal{0};
    std::atomic<bool> sleeps{false};
    std::atomic<bool> stops{false};
    std::thread thread;
};

}

#endif
