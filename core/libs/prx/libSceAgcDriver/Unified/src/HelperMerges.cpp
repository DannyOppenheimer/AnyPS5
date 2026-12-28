#include "prx/libSceAgcDriver/Unified/include/HelperMerges.hpp"
#include "prx/libSceAgcDriver/Execution/include/Driver/Queues/WorkerAffinity.hpp"
#include "prx/libSceAgcDriver/Unified/include/CpuCacheProfile.hpp"
#include <algorithm>
#include <cstdlib>
#include <optional>
#include <set>
#include <spirv/unified1/spirv.hpp>

#ifdef _WIN32
#include <windows.h>
#else
#include <sys/resource.h>
#endif

namespace AgcDriver::Unified::HelperMerges {

namespace {

constexpr std::uint32_t NvidiaVendorId = 0x10de;
constexpr std::uint32_t NvidiaMajorShift = 22;
constexpr std::uint32_t FirstNvidiaMajor = 617;
constexpr std::uint32_t MostThreads = 32;
constexpr std::size_t HeaderWords = 5;
constexpr std::size_t FunctionWords = 5;
constexpr std::size_t FunctionControlWord = 3;
constexpr std::size_t ResultWord = 2;
constexpr std::size_t OperandWord = 3;

std::optional<std::uint32_t> requestedThreads() {
    static const auto requested = []() -> std::optional<std::uint32_t> {
        const char* value = std::getenv("APS5_RECODE_HELPER_MERGES");
        if (value == nullptr || *value < '0' || *value > '9') return std::nullopt;
        return static_cast<std::uint32_t>(std::min<unsigned long>(std::strtoul(value, nullptr, 10), MostThreads));
    }();
    return requested;
}

template<typename Visit>
bool visitMergeable(std::span<const std::uint32_t> words, const Visit& visit) {
    if (words.size() < HeaderWords || words[0] != spv::MagicNumber) return false;
    std::set<std::uint32_t> volumeTypes;
    std::set<std::uint32_t> volumes;
    std::size_t separate = 0u;
    for (std::size_t offset = HeaderWords; offset < words.size();) {
        const std::size_t count = words[offset] >> spv::WordCountShift;
        if (count == 0u || count > words.size() - offset) return false;
        const auto op = words[offset] & spv::OpCodeMask;
        const auto control = offset + FunctionControlWord;
        if (op == spv::OpFunction) separate = count >= FunctionWords && (words[control] & spv::FunctionControlDontInlineMask) != 0u ? control : 0u;
        if (op == spv::OpTypeImage && count > OperandWord && words[offset + OperandWord] == spv::Dim3D) volumeTypes.insert(words[offset + 1u]);
        if (op == spv::OpLoad && count > OperandWord && volumeTypes.contains(words[offset + 1u])) volumes.insert(words[offset + ResultWord]);
        if (op == spv::OpImageQueryLevels && count > OperandWord && volumes.contains(words[offset + OperandWord])) separate = 0u;
        if (op == spv::OpFunctionEnd && separate != 0u) visit(separate);
        offset += count;
    }
    return true;
}

void lowerPriority() {
#ifdef _WIN32
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);
#else
    static_cast<void>(setpriority(PRIO_PROCESS, 0, 10));
#endif
}

}

bool MergesByDefault(std::uint32_t vendorId, std::uint32_t driverVersion) {
    return vendorId == NvidiaVendorId && driverVersion >> NvidiaMajorShift >= FirstNvidiaMajor;
}

std::uint32_t Threads(std::uint32_t vendorId, std::uint32_t driverVersion) {
    if (const auto requested = requestedThreads()) return *requested;
    return MergesByDefault(vendorId, driverVersion) ? 1u : 0u;
}

bool Separate(std::span<const std::uint32_t> words) {
    bool separate = false;
    const bool parsed = visitMergeable(words, [&](std::size_t) { separate = true; });
    return parsed && separate;
}

std::vector<std::uint32_t> Merged(std::span<const std::uint32_t> words) {
    std::vector<std::uint32_t> merged(words.begin(), words.end());
    if (!visitMergeable(words, [&](std::size_t control) { merged[control] &= ~static_cast<std::uint32_t>(spv::FunctionControlDontInlineMask); })) merged.assign(words.begin(), words.end());
    return merged;
}

Queue::~Queue() {
    {
        std::lock_guard lock(mutex);
        stopping = true;
        jobs.clear();
    }
    ready.notify_all();
    for (auto& worker : workers) worker.join();
}

void Queue::Push(std::uint64_t cost, std::uint32_t threads, std::function<void()> work) {
    std::lock_guard lock(mutex);
    jobs.emplace(cost, std::move(work));
    while (workers.size() < std::min<std::size_t>(threads, jobs.size() + running)) workers.emplace_back([this] { run(); });
    ready.notify_one();
}

void Queue::Drop() {
    std::unique_lock lock(mutex);
    jobs.clear();
    idle.wait(lock, [&] { return running == 0u; });
}

std::size_t Queue::Waiting() const {
    std::lock_guard lock(mutex);
    return jobs.size() + running;
}

void Queue::run() {
    AgcDriver::DriverDetail::NameDriverThread("rc cs merges");
    CpuCacheProfile::PinPipelineBuilder("rc cs merges");
    lowerPriority();
    std::unique_lock lock(mutex);
    for (;;) {
        ready.wait(lock, [&] { return stopping || !jobs.empty(); });
        if (stopping) return;
        auto work = std::move(jobs.begin()->second);
        jobs.erase(jobs.begin());
        ++running;
        lock.unlock();
        work();
        work = nullptr;
        lock.lock();
        if (--running == 0u) idle.notify_all();
    }
}

}
