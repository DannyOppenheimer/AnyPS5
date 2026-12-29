#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_HELPERCREW_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_HELPERCREW_HPP

#include "prx/libSceAgcDriver/Unified/include/FastLock.hpp"
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

namespace AgcDriver::Unified {

class HelperCrew {
public:
    using Work = std::function<void(std::size_t part)>;

    explicit HelperCrew(std::size_t helpers, std::function<void(std::size_t helper)> starts = {}) {
        threads.reserve(helpers);
        for (std::size_t helper = 0; helper < helpers; ++helper) threads.emplace_back([this, helper, starts] {
            if (starts) starts(helper);
            serve();
        });
    }
    ~HelperCrew() {
        {
            std::lock_guard lock(mutex);
            stops = true;
        }
        changed.notify_all();
        for (auto& thread : threads) thread.join();
    }
    HelperCrew(const HelperCrew&) = delete;
    HelperCrew& operator=(const HelperCrew&) = delete;

    void Run(std::size_t parts, const Work& work) {
        std::unique_lock alone(running, std::try_to_lock);
        if (!alone || threads.empty() || parts < 2u) {
            for (std::size_t part = 0; part < parts; ++part) work(part);
            return;
        }
        {
            std::lock_guard lock(mutex);
            next.store(0u, std::memory_order_relaxed);
            total = parts;
            current = &work;
            ++round;
        }
        changed.notify_all();
        const Leaving leaving{*this};
        takeParts(work, parts);
    }

private:
    struct Leaving {
        HelperCrew& crew;
        ~Leaving() {
            std::unique_lock lock(crew.mutex);
            crew.current = nullptr;
            crew.left.wait(lock, [&] { return crew.inside == 0u; });
        }
    };

    void takeParts(const Work& work, std::size_t parts) {
        for (auto part = next.fetch_add(1u, std::memory_order_relaxed); part < parts; part = next.fetch_add(1u, std::memory_order_relaxed)) work(part);
    }

    void serve() {
        std::uint64_t seen = 0;
        std::unique_lock lock(mutex);
        for (;;) {
            changed.wait(lock, [&] { return stops || (current != nullptr && round != seen); });
            if (stops) return;
            seen = round;
            const auto& work = *current;
            const auto parts = total;
            ++inside;
            lock.unlock();
            takeParts(work, parts);
            lock.lock();
            if (--inside == 0u) left.notify_all();
        }
    }

    SrwMutex running;
    SrwMutex mutex;
    SrwCondVar changed;
    SrwCondVar left;
    const Work* current = nullptr;
    std::size_t total = 0;
    std::size_t inside = 0;
    std::uint64_t round = 0;
    bool stops = false;
    std::atomic<std::size_t> next{0};
    std::vector<std::thread> threads;
};

}

#endif
