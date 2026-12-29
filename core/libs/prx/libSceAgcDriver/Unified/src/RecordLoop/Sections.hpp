#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_SRC_RECORDLOOP_SECTIONS_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_SRC_RECORDLOOP_SECTIONS_HPP

#include "prx/libSceAgcDriver/Unified/src/RecordLoop/Labels.hpp"

namespace AgcDriver::Unified::Loop {

namespace {

void deliverInterrupt(std::uint32_t queue, std::uint32_t context) {
    const auto* held = interruptHook.load(std::memory_order_acquire);
    if (held == nullptr || held->hook == nullptr) return;
    held->hook(held->owner, queue, context);
    totals().interrupts.fetch_add(1, std::memory_order_relaxed);
}

std::atomic<std::uint64_t>& submitRequest() {
    static std::atomic<std::uint64_t> requested{0};
    return requested;
}

struct GpuSection {
    void (*run)(void*) = nullptr;
    void* context = nullptr;
    std::exception_ptr error;
    bool finished = false;
};

struct GpuSections {
    std::mutex mutex;
    std::condition_variable changed;
    GpuSection* pending = nullptr;
    std::atomic<bool> waiting{false};
    std::uint64_t onLoop = 0;
    std::uint64_t onCaller = 0;
    double waitedMs = 0.0;
    double maxWaitedMs = 0.0;
    TickClock::time_point reported = TickClock::now();
};

GpuSections& gpuSections() {
    static auto& shared = *new GpuSections();
    return shared;
}

void runPendingGpuSection() {
    auto& sections = gpuSections();
    GpuSection* section = nullptr;
    {
        std::lock_guard lock(sections.mutex);
        section = std::exchange(sections.pending, nullptr);
        sections.waiting.store(false, std::memory_order_relaxed);
    }
    if (section == nullptr) return;
    sections.changed.notify_all();
    try {
        GuestMemory::TagGpuLockSite(GuestMemory::GpuLockSite::Present);
        std::lock_guard gpu(GuestMemory::GpuMutex());
        section->run(section->context);
    } catch (...) {
        section->error = std::current_exception();
    }
    {
        std::lock_guard lock(sections.mutex);
        section->finished = true;
    }
    sections.changed.notify_all();
}

struct WaitNote {
    std::uint64_t submission = 0;
    std::uint32_t offset = 0;
    std::uint64_t address = 0;
    std::uint64_t reference = 0;
    std::uint64_t mask = 0;
    std::uint32_t function = 0;
    std::uint64_t guest = 0;
    char source = ' ';
    double seconds = 0.0;
    double at = 0.0;
};

struct WaitHistory {
    std::mutex mutex;
    std::map<std::uint32_t, std::pair<std::array<WaitNote, 64>, std::size_t>> rings;
};

struct ParkSite {
    std::uint64_t parks = 0;
    std::uint64_t nanoseconds = 0;
    std::uint64_t late = 0;
    std::uint64_t missed = 0;
    std::uint32_t function = 0;
};

WaitHistory& waitHistory() {
    static WaitHistory history;
    return history;
}

struct SparseFailure {
    std::uint64_t submission;
    VkResult result;
};

void requireResidency(std::uint64_t submission = 0) {
    const auto result = ResidencyService::Get().BindFailure();
    if (result != VK_SUCCESS) throw SparseFailure{submission, result};
}

void submitRecorder(Graphics::Recorder& recorder, SubmitCause cause) {
    requireResidency();
    totals().submitCauses[static_cast<std::size_t>(cause)][recorder.RenderPassOpen() ? 1u : 0u].fetch_add(1, std::memory_order_relaxed);
    recorder.Submit();
}

}

}

#endif
