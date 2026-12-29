#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_CONSUMETICKETS_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_CONSUMETICKETS_HPP

#include "prx/libSceAgcDriver/Unified/include/FastLock.hpp"
#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <thread>
#include <utility>

namespace AgcDriver::Unified {

class ConsumeTickets {
public:
    [[nodiscard]] std::uint64_t Take() noexcept { return taken.fetch_add(1u, std::memory_order_acq_rel) + 1u; }

    template <typename TConsume>
    bool Cover(std::uint64_t ticket, TConsume&& consume) {
        if (covered.load(std::memory_order_acquire) >= ticket) return false;
        std::lock_guard lock(mutex);
        if (covered.load(std::memory_order_relaxed) >= ticket) return false;
        const auto through = taken.load(std::memory_order_acquire);
        std::forward<TConsume>(consume)();
        covered.store(through, std::memory_order_release);
        return true;
    }

    [[nodiscard]] std::uint64_t Covered() const noexcept { return covered.load(std::memory_order_acquire); }

private:
    std::atomic<std::uint64_t> taken{0};
    std::atomic<std::uint64_t> covered{0};
    SrwMutex mutex;
};

class ConsumeAhead {
public:
    ConsumeAhead(ConsumeTickets& tickets, std::function<void()> consume, std::function<void()> starts) : tickets(tickets), consume(std::move(consume)), thread([this, starts = std::move(starts)] {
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
                static_cast<void>(tickets.Cover(ticket, consume));
                done = ticket;
                continue;
            }
            const auto seen = signal.load(std::memory_order_seq_cst);
            sleeps.store(true, std::memory_order_seq_cst);
            if (wanted.load(std::memory_order_seq_cst) <= done && !stops.load(std::memory_order_seq_cst)) signal.wait(seen, std::memory_order_seq_cst);
            sleeps.store(false, std::memory_order_seq_cst);
        }
    }

    ConsumeTickets& tickets;
    std::function<void()> consume;
    std::atomic<std::uint64_t> wanted{0};
    std::atomic<std::uint32_t> signal{0};
    std::atomic<bool> sleeps{false};
    std::atomic<bool> stops{false};
    std::thread thread;
};

}

#endif
