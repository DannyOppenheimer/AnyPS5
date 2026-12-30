#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_MULTIENCODER_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_MULTIENCODER_HPP

#include "prx/libSceAgcDriver/Execution/include/Driver/Queues/WorkerAffinity.hpp"
#include "prx/libSceAgcDriver/Unified/include/CpuCacheProfile.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <mutex>
#include <span>
#include <thread>
#include <vector>

#include <vulkan/vulkan.h>

namespace AgcDriver::Unified::MultiEncoder {

constexpr std::uint32_t MaxWorkers = 3u;
constexpr std::uint64_t SplitUpNs = 12'000'000ull;
constexpr std::uint64_t FuseDownNs = 8'000'000ull;
constexpr std::uint64_t Scale3UpNs = 20'000'000ull;
constexpr std::uint64_t Scale2DownNs = 15'000'000ull;

enum class Mode : std::uint8_t {
    Auto = 0,
    Off = 1,
    Fuse = 2,
    Fixed = 3,
};

struct Config {
    Mode mode = Mode::Auto;
    std::uint32_t fixedWorkers = 1u;
};

[[nodiscard]] inline Config ParseConfig(const char* value) noexcept {
    if (value == nullptr || *value == '\0' || std::strcmp(value, "auto") == 0) {
        return {Mode::Auto, 1u};
    }
    if (std::strcmp(value, "0") == 0 || std::strcmp(value, "off") == 0) {
        return {Mode::Off, 1u};
    }
    if (std::strcmp(value, "fuse") == 0) {
        return {Mode::Fuse, 0u};
    }
    char* end = nullptr;
    const unsigned long parsed = std::strtoul(value, &end, 10);
    if (end != value && *end == '\0' && parsed >= 1ul) {
        const auto clamped = static_cast<std::uint32_t>(std::min<unsigned long>(parsed, MaxWorkers));
        return {Mode::Fixed, clamped};
    }
    return {Mode::Auto, 1u};
}

[[nodiscard]] inline Config Configured() noexcept {
    static const Config config = ParseConfig(std::getenv("APS5_RECODE_MULTI_ENCODER"));
    return config;
}

[[nodiscard]] inline const char* ModeName(Mode mode) noexcept {
    switch (mode) {
        case Mode::Auto: return "auto";
        case Mode::Off: return "off";
        case Mode::Fuse: return "fuse";
        case Mode::Fixed: return "fixed";
    }
    return "auto";
}

[[nodiscard]] inline bool ShouldSpin(const CpuCacheProfile::Profile& profile) noexcept {
    return profile.pCoreCount >= 8u;
}

[[nodiscard]] inline std::uint32_t MaxWorkersFor(const CpuCacheProfile::Profile& profile) noexcept {
    if (profile.pCoreCount < 8u) return 1u;
    return MaxWorkers;
}

class AdaptivePolicy {
public:
    AdaptivePolicy() {
        Reset(CpuCacheProfile::Current(), Configured());
    }

    AdaptivePolicy(const CpuCacheProfile::Profile& profile, Config config) {
        Reset(profile, config);
    }

    void Reset(const CpuCacheProfile::Profile& profile, Config config) noexcept {
        mode = config.mode;
        fuseDefault = profile.fuseEncoderByDefault;
        maxWorkers = MaxWorkersFor(profile);
        ewmaNs.store(0u, std::memory_order_relaxed);
        transitions.store(0u, std::memory_order_relaxed);
        std::uint32_t initial = 1u;
        if (mode == Mode::Off) {
            initial = 1u;
        } else if (mode == Mode::Fuse) {
            initial = 0u;
        } else if (mode == Mode::Fixed) {
            initial = std::clamp(config.fixedWorkers, 1u, MaxWorkers);
        } else {
            initial = fuseDefault ? 0u : 1u;
        }
        workers.store(initial, std::memory_order_release);
    }

    std::uint32_t ObserveBatch(std::uint64_t encodeNs) noexcept {
        auto currentEwma = ewmaNs.load(std::memory_order_relaxed);
        const auto nextEwma = currentEwma == 0u ? encodeNs : (currentEwma * 7u + encodeNs) / 8u;
        ewmaNs.store(nextEwma, std::memory_order_relaxed);
        const auto current = workers.load(std::memory_order_relaxed);
        if (mode != Mode::Auto) return current;

        std::uint32_t next = current;
        if (fuseDefault) {
            if (current == 0u && nextEwma >= SplitUpNs) next = 1u;
            else if (current >= 1u && nextEwma < FuseDownNs) next = 0u;
        } else {
            if (current <= 1u) {
                if (nextEwma >= Scale3UpNs && maxWorkers >= 3u) next = 3u;
                else if (nextEwma >= SplitUpNs && maxWorkers >= 2u) next = 2u;
                else next = 1u;
            } else if (current == 2u) {
                if (nextEwma >= Scale3UpNs && maxWorkers >= 3u) next = 3u;
                else if (nextEwma < FuseDownNs) next = 1u;
            } else {
                if (nextEwma < FuseDownNs) next = 1u;
                else if (nextEwma < Scale2DownNs) next = 2u;
            }
        }
        if (next != current) {
            workers.store(next, std::memory_order_release);
            transitions.fetch_add(1u, std::memory_order_relaxed);
        }
        return next;
    }

    [[nodiscard]] std::uint32_t Workers() const noexcept {
        return workers.load(std::memory_order_acquire);
    }

    [[nodiscard]] bool Fused() const noexcept {
        return Workers() == 0u;
    }

    [[nodiscard]] std::uint64_t EwmaNs() const noexcept {
        return ewmaNs.load(std::memory_order_relaxed);
    }

    [[nodiscard]] std::uint64_t Transitions() const noexcept {
        return transitions.load(std::memory_order_relaxed);
    }

    [[nodiscard]] Mode ActiveMode() const noexcept {
        return mode;
    }

private:
    Mode mode = Mode::Auto;
    bool fuseDefault = false;
    std::uint32_t maxWorkers = 1u;
    alignas(64) std::atomic<std::uint32_t> workers{1u};
    std::atomic<std::uint64_t> ewmaNs{0u};
    std::atomic<std::uint64_t> transitions{0u};
};

struct ChunkFunctions {
    PFN_vkCreateCommandPool createCommandPool = nullptr;
    PFN_vkDestroyCommandPool destroyCommandPool = nullptr;
    PFN_vkResetCommandPool resetCommandPool = nullptr;
    PFN_vkAllocateCommandBuffers allocateCommandBuffers = nullptr;
    PFN_vkBeginCommandBuffer beginCommandBuffer = nullptr;
    PFN_vkEndCommandBuffer endCommandBuffer = nullptr;

    [[nodiscard]] bool Valid() const noexcept {
        return createCommandPool != nullptr
            && destroyCommandPool != nullptr
            && resetCommandPool != nullptr
            && allocateCommandBuffers != nullptr
            && beginCommandBuffer != nullptr
            && endCommandBuffer != nullptr;
    }
};

struct ChunkJob {
    std::function<void(VkCommandBuffer, std::uint32_t)> record;
};

struct ChunkResult {
    VkCommandBuffer commandBuffer = VK_NULL_HANDLE;
    VkCommandPool pool = VK_NULL_HANDLE;
    std::thread::id threadId{};
    VkResult status = VK_SUCCESS;
};

class ParallelChunkPool {
public:
    ParallelChunkPool() = default;
    ParallelChunkPool(const ParallelChunkPool&) = delete;
    ParallelChunkPool& operator=(const ParallelChunkPool&) = delete;

    ~ParallelChunkPool() {
        Shutdown();
    }

    bool Init(VkDevice targetDevice, std::uint32_t targetQueueFamily, const ChunkFunctions& funcs, std::uint32_t workerCount = MaxWorkers) {
        Shutdown();
        if (targetDevice == VK_NULL_HANDLE || !funcs.Valid()) return false;
        device = targetDevice;
        queueFamily = targetQueueFamily;
        fn = funcs;
        const auto count = std::clamp(workerCount, 1u, MaxWorkers);
        workers.reserve(count);
        for (std::uint32_t i = 0; i < count; ++i) {
            auto worker = std::make_unique<Worker>();
            worker->index = i;
            VkCommandPoolCreateInfo poolInfo{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
            poolInfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT | VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
            poolInfo.queueFamilyIndex = queueFamily;
            if (fn.createCommandPool(device, &poolInfo, nullptr, &worker->pool) != VK_SUCCESS || worker->pool == VK_NULL_HANDLE) {
                Shutdown();
                return false;
            }
            worker->thread = std::thread([this, ptr = worker.get()] { workerMain(*ptr); });
            workers.push_back(std::move(worker));
        }
        return true;
    }

    void Shutdown() {
        for (auto& worker : workers) {
            if (!worker) continue;
            {
                std::lock_guard lock(worker->mutex);
                worker->stop = true;
            }
            worker->cv.notify_one();
        }
        for (auto& worker : workers) {
            if (!worker) continue;
            if (worker->thread.joinable()) worker->thread.join();
            if (worker->pool != VK_NULL_HANDLE && device != VK_NULL_HANDLE && fn.destroyCommandPool != nullptr) {
                fn.destroyCommandPool(device, worker->pool, nullptr);
                worker->pool = VK_NULL_HANDLE;
            }
        }
        workers.clear();
        device = VK_NULL_HANDLE;
    }

    VkResult ResetGeneration() {
        for (auto& worker : workers) {
            if (!worker || worker->pool == VK_NULL_HANDLE) continue;
            const auto res = fn.resetCommandPool(device, worker->pool, 0u);
            if (res != VK_SUCCESS) return res;
            worker->nextBuffer = 0u;
        }
        return VK_SUCCESS;
    }

    [[nodiscard]] std::uint32_t WorkerCount() const noexcept {
        return static_cast<std::uint32_t>(workers.size());
    }

    std::vector<ChunkResult> RecordChunks(std::span<const ChunkJob> jobs, std::uint32_t requestedWorkers, std::vector<VkCommandBufferSubmitInfo>& outSubmits) {
        outSubmits.clear();
        if (jobs.empty() || workers.empty()) return {};
        const auto active = std::clamp(requestedWorkers, 1u, static_cast<std::uint32_t>(std::min<std::size_t>(workers.size(), jobs.size())));
        std::vector<ChunkResult> results(active);
        outSubmits.resize(active);

        if (active == 1u) {
            results[0] = recordSlice(*workers[0], jobs, 0u, static_cast<std::uint32_t>(jobs.size()));
            outSubmits[0] = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, nullptr, results[0].commandBuffer, 0u};
            return results;
        }

        const auto total = static_cast<std::uint32_t>(jobs.size());
        const auto base = total / active;
        const auto rem = total % active;
        std::uint32_t cursor = 0u;
        for (std::uint32_t w = 0; w < active; ++w) {
            const auto len = base + (w < rem ? 1u : 0u);
            auto& worker = *workers[w];
            {
                std::lock_guard lock(worker.mutex);
                worker.jobs = jobs;
                worker.begin = cursor;
                worker.end = cursor + len;
                worker.result = &results[w];
                worker.done = false;
                worker.hasWork = true;
            }
            worker.cv.notify_one();
            cursor += len;
        }

        for (std::uint32_t w = 0; w < active; ++w) {
            auto& worker = *workers[w];
            std::unique_lock lock(worker.mutex);
            worker.doneCv.wait(lock, [&] { return worker.done; });
            outSubmits[w] = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, nullptr, results[w].commandBuffer, 0u};
        }
        return results;
    }

private:
    struct alignas(64) Worker {
        std::uint32_t index = 0u;
        VkCommandPool pool = VK_NULL_HANDLE;
        std::vector<VkCommandBuffer> buffers;
        std::size_t nextBuffer = 0u;
        std::mutex mutex;
        std::condition_variable cv;
        std::condition_variable doneCv;
        std::span<const ChunkJob> jobs;
        std::uint32_t begin = 0u;
        std::uint32_t end = 0u;
        ChunkResult* result = nullptr;
        bool hasWork = false;
        bool done = false;
        bool stop = false;
        std::thread thread;
    };

    VkCommandBuffer acquireBuffer(Worker& worker, VkResult& status) {
        if (worker.nextBuffer < worker.buffers.size()) {
            status = VK_SUCCESS;
            return worker.buffers[worker.nextBuffer++];
        }
        VkCommandBufferAllocateInfo alloc{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        alloc.commandPool = worker.pool;
        alloc.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        alloc.commandBufferCount = 1u;
        VkCommandBuffer cmd = VK_NULL_HANDLE;
        status = fn.allocateCommandBuffers(device, &alloc, &cmd);
        if (status != VK_SUCCESS) return VK_NULL_HANDLE;
        worker.buffers.push_back(cmd);
        ++worker.nextBuffer;
        return cmd;
    }

    ChunkResult recordSlice(Worker& worker, std::span<const ChunkJob> jobs, std::uint32_t begin, std::uint32_t end) {
        ChunkResult out{};
        out.pool = worker.pool;
        out.threadId = std::this_thread::get_id();
        out.commandBuffer = acquireBuffer(worker, out.status);
        if (out.status != VK_SUCCESS || out.commandBuffer == VK_NULL_HANDLE) return out;
        VkCommandBufferBeginInfo beginInfo{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        beginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        out.status = fn.beginCommandBuffer(out.commandBuffer, &beginInfo);
        if (out.status != VK_SUCCESS) return out;
        for (std::uint32_t i = begin; i < end; ++i) {
            if (jobs[i].record) jobs[i].record(out.commandBuffer, worker.index);
        }
        out.status = fn.endCommandBuffer(out.commandBuffer);
        return out;
    }

    void workerMain(Worker& worker) {
        AgcDriver::DriverDetail::NameDriverThread("rc enc worker");
        CpuCacheProfile::PinBuilderWorker("rc enc worker");
        for (;;) {
            std::span<const ChunkJob> jobs;
            std::uint32_t begin = 0u;
            std::uint32_t end = 0u;
            ChunkResult* result = nullptr;
            {
                std::unique_lock lock(worker.mutex);
                worker.cv.wait(lock, [&] { return worker.stop || worker.hasWork; });
                if (worker.stop) return;
                jobs = worker.jobs;
                begin = worker.begin;
                end = worker.end;
                result = worker.result;
                worker.hasWork = false;
            }
            const auto recorded = recordSlice(worker, jobs, begin, end);
            {
                std::lock_guard lock(worker.mutex);
                if (result != nullptr) *result = recorded;
                worker.done = true;
            }
            worker.doneCv.notify_one();
        }
    }

    VkDevice device = VK_NULL_HANDLE;
    std::uint32_t queueFamily = 0u;
    ChunkFunctions fn{};
    std::vector<std::unique_ptr<Worker>> workers;
};

}

#endif
