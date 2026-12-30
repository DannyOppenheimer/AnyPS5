#include "prx/libSceAgcDriver/Unified/src/Resolve/Resolver.hpp"

namespace AgcDriver::Unified::Resolve {

namespace {

ResolveInput viewOf(const DecodeState& state, const Operation& operation) {
    ResolveInput input;
    input.state = std::shared_ptr<const QueueState>(std::shared_ptr<const QueueState>{}, &state.Live());
    input.versions = state.Versions();
    input.shaderBase = IsDraw(operation.kind) ? state.DrawShaderBase() : 0u;
    input.held = state.Held();
    input.submission = state.CurrentSubmission();
    input.guards = &state.Guards();
    input.memoryTicket = state.MemoryTicket();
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

}

void Consume(const Operation& operation, const DecodeState& state) {
    consumeInput(operation, viewOf(state, operation));
}

std::size_t PickedTableCount() {
    return shared().PickedTableCount();
}

void NoteMemoryCollected(std::uint64_t ticket) {
    shared().NoteMemoryCollected(ticket);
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
