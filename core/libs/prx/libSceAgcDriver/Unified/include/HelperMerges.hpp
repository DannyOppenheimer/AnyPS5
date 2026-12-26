#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_HELPERMERGES_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_HELPERMERGES_HPP

#include <condition_variable>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <span>
#include <thread>
#include <vector>

namespace AgcDriver::Unified::HelperMerges {

inline constexpr std::uint64_t AtOnceBytes = 80'000u;
inline constexpr std::uint32_t RuleRevision = 3u;

[[nodiscard]] bool MergesByDefault(std::uint32_t vendorId, std::uint32_t driverVersion);
[[nodiscard]] std::uint32_t Threads(std::uint32_t vendorId, std::uint32_t driverVersion);
[[nodiscard]] bool Separate(std::span<const std::uint32_t> words);
[[nodiscard]] std::vector<std::uint32_t> Merged(std::span<const std::uint32_t> words);

class Queue {
public:
    Queue() = default;
    Queue(const Queue&) = delete;
    Queue& operator=(const Queue&) = delete;
    ~Queue();

    void Push(std::uint64_t cost, std::uint32_t threads, std::function<void()> work);
    void Drop();
    [[nodiscard]] std::size_t Waiting() const;

private:
    void run();

    mutable std::mutex mutex;
    std::condition_variable ready;
    std::condition_variable idle;
    std::multimap<std::uint64_t, std::function<void()>> jobs;
    std::vector<std::thread> workers;
    std::uint32_t running = 0;
    bool stopping = false;
};

}

#endif
