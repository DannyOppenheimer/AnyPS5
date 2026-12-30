#include "prx/libkernel/include/Api.hpp"
#include "prx/libkernel/Time/include/SleepWake.hpp"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <random>
#include <thread>
#include <vector>

namespace {

int failures = 0;

void Expect(bool condition, const char* what) {
    if (condition) return;
    std::fprintf(stderr, "FAIL: %s\n", what);
    ++failures;
}

std::int64_t now() {
    return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

std::vector<std::int64_t> latencies(int rounds, std::int64_t shortest, std::int64_t longest, bool wakes) {
    std::vector<std::int64_t> late(static_cast<std::size_t>(rounds));
    std::atomic<int> posted{0};
    std::atomic<int> seen{0};
    std::atomic<std::int64_t> postedAt{0};
    std::thread poller([&] {
        for (int round = 1; round <= rounds; ++round) {
            while (posted.load(std::memory_order_acquire) != round) scePthreadYield();
            late[static_cast<std::size_t>(round - 1)] = now() - postedAt.load(std::memory_order_relaxed);
            seen.store(round, std::memory_order_release);
        }
    });
    std::mt19937 random(20261230u);
    for (int round = 1; round <= rounds; ++round) {
        const auto due = now() + shortest + static_cast<std::int64_t>(random() % static_cast<std::uint32_t>(longest - shortest + 1));
        while (now() < due) std::this_thread::yield();
        postedAt.store(now(), std::memory_order_relaxed);
        posted.store(round, std::memory_order_release);
        if (wakes) KernelWakeSleepers_nid_no_patch();
        while (seen.load(std::memory_order_acquire) != round) std::this_thread::yield();
    }
    poller.join();
    std::ranges::sort(late);
    return late;
}

void testResultsWakeAPollingThread() {
    const auto slow = latencies(300, 2000, 3500, false);
    const auto quick = latencies(300, 2000, 3500, true);
    std::printf("a polling thread sees a result after %lld us (median), %lld us when it is woken\n", static_cast<long long>(slow[150]), static_cast<long long>(quick[150]));
#ifdef _WIN32
    Expect(quick[150] < 300, "a result wakes the thread that polls for it");
#endif
    Expect(slow[299] < 20000, "a thread nobody wakes looks again by itself");
}

void testNoWakeIsLost() {
    const auto late = latencies(20000, 0, 90, true);
    const auto lost = std::ranges::count_if(late, [](std::int64_t each) { return each > 900; });
    std::printf("%lld of 20000 results were seen later than 0.9 ms\n", static_cast<long long>(lost));
    Expect(lost < 100, "a result that arrives while the thread falls asleep is not missed");
}

}

int main() {
    testResultsWakeAPollingThread();
    testNoWakeIsLost();
    if (failures != 0) {
        std::fprintf(stderr, "%d failure(s)\n", failures);
        return 1;
    }
    std::printf("unified polling sleep tests passed\n");
    return 0;
}
