#include "prx/libSceAgcDriver/Unified/src/Resolve/Resolver.hpp"

namespace AgcDriver::Unified::Resolve {

namespace {

ResolveInput viewOf(const DecodeState& state, const Operation& operation) {
    ResolveInput input;
    input.state = std::shared_ptr<const QueueState>(std::shared_ptr<const QueueState>{}, &state.Live());
    input.versions = state.Versions();
    input.held = state.Held();
    input.submission = state.CurrentSubmission();
    input.guards = &state.Guards();
    input.decodedDraw = state.LastDrawParameters(operation.sequence);
    if (plansOperation(operation)) input.patch = state.Patch(operation);
    return input;
}

Resolver& shared() {
    static auto* resolver = new Resolver();
    return *resolver;
}

}

bool Active() {
    return RouteOn();
}

void Attach(const std::shared_ptr<VulkanDevice>& device) {
    if (!RouteOn()) return;
    ShaderRecompiler::SetSrtAllBranches(true);
    ReadLists::SetAllBranches(true);
    shared().Attach(device);
}

namespace {

void consumeInput(const Operation& operation, const ResolveInput& input) {
    try {
        shared().Consume(operation, input);
    } catch (const std::exception& error) {
        shared().ConsumeFailed(operation, error.what());
    }
}

struct ResolveJobs {
    static constexpr std::size_t Bound = 4096;
    SrwMutex mutex;
    SrwCondVar ready;
    SrwCondVar room;
    std::deque<std::pair<Operation, ResolveInput>> jobs;
    bool started = false;
    std::uint64_t done = 0;
    std::uint64_t busyNanoseconds = 0;
    std::size_t deepest = 0;
    std::chrono::steady_clock::time_point reported = std::chrono::steady_clock::now();
};

ResolveJobs& resolveJobs() {
    static auto& jobs = *new ResolveJobs();
    return jobs;
}

void resolveLoop() {
    AgcDriver::DriverDetail::NameDriverThread("rc resolve");
    HostStall::MarkGuestBlockingThread();
    auto& jobs = resolveJobs();
    std::unique_lock lock(jobs.mutex);
    for (;;) {
        jobs.ready.wait(lock, [&] { return !jobs.jobs.empty(); });
        auto job = std::move(jobs.jobs.front());
        jobs.jobs.pop_front();
        jobs.room.notify_one();
        lock.unlock();
        const auto started = std::chrono::steady_clock::now();
        consumeInput(job.first, job.second);
        const auto finished = std::chrono::steady_clock::now();
        lock.lock();
        jobs.done++;
        jobs.busyNanoseconds += static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(finished - started).count());
        if (finished - jobs.reported >= std::chrono::seconds(10)) {
            std::fprintf(stderr, "[recode-resolve-thread] stage (10 s): %llu operations, busy %.0f ms, deepest queue %zu\n", static_cast<unsigned long long>(jobs.done), static_cast<double>(jobs.busyNanoseconds) / 1e6, jobs.deepest);
            jobs.reported = finished;
            jobs.done = 0;
            jobs.busyNanoseconds = 0;
            jobs.deepest = 0;
        }
    }
}

}

void Consume(const Operation& operation, const DecodeState& state) {
    consumeInput(operation, viewOf(state, operation));
    return;
}

std::string LaneLine() {
    std::string line;
    const auto now = watchNow();
    for (const auto& watch : laneWatches()) {
        const auto queue = watch.queue.load(std::memory_order_relaxed);
        if (queue == ~0u) continue;
        char text[256];
        std::snprintf(text, sizeof(text), "%sq0x%x %s for %.1f s (submission %llu offset %u kind %u)", line.empty() ? "" : "; ", queue, watch.stage.load(std::memory_order_relaxed), static_cast<double>(now - watch.since.load(std::memory_order_relaxed)) / 1e9, static_cast<unsigned long long>(watch.submission.load(std::memory_order_relaxed)), watch.offset.load(std::memory_order_relaxed), watch.kind.load(std::memory_order_relaxed));
        line += text;
    }
    return line;
}

std::string Line() {
    return shared().Line();
}

std::string TakeRefusal() {
    return shared().TakeRefusal();
}

std::uint64_t HashGuestRange(std::uint64_t address, std::uint64_t bytes) {
    const auto* data = reinterpret_cast<const std::byte*>(static_cast<std::uintptr_t>(address));
    if (bytes == 0u || !GuestMemory::Accessible(data, static_cast<std::size_t>(bytes), false)) return 0u;
    std::uint64_t hash = 0xcbf29ce484222325ull;
    for (std::uint64_t index = 0; index < bytes; ++index) {
        hash ^= static_cast<std::uint64_t>(data[index]);
        hash *= 0x100000001b3ull;
    }
    return hash == 0u ? 1u : hash;
}

bool EarlyHolds(const Loop::Item& item) {
    return shared().EarlyHolds(item);
}

bool TakeRenewed(Loop::Item& item) {
    if (item.early == nullptr || item.early->again != nullptr) return true;
    if (!item.early->done.load(std::memory_order_acquire)) return false;
    item.resolved = std::move(item.early->renewed);
    item.pack.reset();
    item.early.reset();
    return true;
}

const Heap::VulkanHeapDevice* HeapDevice() {
    return shared().Device();
}

std::shared_ptr<VulkanDevice> AttachedDevice() {
    return shared().AttachedDevice();
}

SurfaceAccess TrySurfaces() {
    return shared().TrySurfaces();
}

Images::SurfaceTable* Surfaces() {
    return shared().SurfaceTableOf();
}

std::shared_ptr<Images::Surface> BindDeferredRecord(const Heap::SlotRequest& request, std::uint32_t& slot) {
    return shared().BindDeferredRecord(request, slot);
}

std::shared_ptr<Images::Surface> BindRecordSlot(const Heap::SlotRequest& request, std::shared_ptr<Images::Surface> record, std::uint32_t& slot, std::uint32_t layer, std::uint32_t reserveSlots, bool* heapFull) {
    return shared().BindRecordSlot(request, std::move(record), slot, layer, reserveSlots, heapFull);
}

bool StorageHeapPressure() {
    return shared().StorageHeapPressure();
}

bool SampledHeapPressure() {
    return shared().SampledHeapPressure();
}

std::size_t SweepStorageHeap() {
    return shared().SweepStorageHeap();
}

void NoteStorageHeapFull() {
    shared().NoteStorageHeapFull();
}

bool StorageRecordShape(const Heap::SlotRequest& request) {
    return Resolver::StorageRecordShape(request);
}

bool BindViewSlot(const Heap::SlotRequest& request, std::uint64_t view, std::uint32_t layout, std::shared_ptr<const void> owner, std::uint32_t& slot, std::shared_ptr<const void> viewOwner) {
    return shared().BindViewSlot(request, view, layout, std::move(owner), slot, std::move(viewOwner));
}

bool BindImageSlot(const Heap::SlotRequest& request, std::uint32_t& slot, std::shared_ptr<const void>& owner) {
    return shared().BindImageSlot(request, slot, owner);
}

bool BindSamplerSlot(const Heap::SlotRequest& request, std::uint32_t& slot, std::shared_ptr<const void>& owner) {
    return shared().BindSamplerSlot(request, slot, owner);
}

}
