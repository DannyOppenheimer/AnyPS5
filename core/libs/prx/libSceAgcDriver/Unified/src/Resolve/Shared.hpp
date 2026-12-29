#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_SRC_RESOLVE_SHARED_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_SRC_RESOLVE_SHARED_HPP

#include "prx/libSceAgcDriver/Unified/include/KnownBuffers.hpp"
#include "prx/libSceAgcDriver/Unified/include/Resolve.hpp"
#include "prx/libSceAgcDriver/Unified/include/EarlyResolve.hpp"
#include "prx/libSceAgcDriver/Unified/include/FrameTimeline.hpp"
#include "prx/libSceAgcDriver/Unified/include/TableUpdates.hpp"
#include "prx/libSceAgcDriver/Unified/include/TickClock.hpp"
#include "prx/libSceAgcDriver/Unified/include/Rectangles.hpp"
#include "prx/libSceAgcDriver/Graphics/include/DepthSurface.hpp"
#include "prx/libSceAgcDriver/Unified/include/LanePlans.hpp"
#include "prx/libSceAgcDriver/Unified/include/ReadLists.hpp"
#include "prx/libSceAgcDriver/Unified/include/RecordPlans.hpp"
#include "prx/libc/include/GuestAllocations.hpp"
#include "prx/libSceAgcDriver/Execution/include/WorkerSampler.hpp"
#include "prx/libSceAgcDriver/Unified/include/RouteDefaults.hpp"
#include "prx/libSceAgcDriver/Unified/include/MemoryCore.hpp"
#include "prx/libSceAgcDriver/Unified/include/RecordLoop.hpp"
#include "prx/libSceAgcDriver/Unified/include/RecordQueue.hpp"
#include "prx/libSceAgcDriver/Unified/include/ResidencyService.hpp"
#include "prx/libSceAgcDriver/Unified/include/Downgrades.hpp"
#include "prx/libSceAgcDriver/Unified/include/DrawChain.hpp"
#include "prx/libSceAgcDriver/Unified/include/DrawPacks.hpp"
#include "prx/libSceAgcDriver/Unified/include/DrawRecorder.hpp"
#include "prx/libSceAgcDriver/Execution/include/Driver/Diagnostics.hpp"
#include "prx/libSceAgcDriver/Execution/include/Driver/Driver.hpp"
#include "prx/libSceAgcDriver/Execution/include/Driver/Queues/WorkerAffinity.hpp"
#include "prx/libSceAgcDriver/Execution/include/GuestMemory.hpp"
#include "prx/libSceAgcDriver/Execution/include/HostStall.hpp"
#include "prx/libSceAgcDriver/Execution/include/VulkanDevice.hpp"
#include "prx/libSceAgcDriver/Graphics/include/GuestTextureResource.hpp"
#include "prx/libSceAgcDriver/Graphics/include/Sampler.hpp"
#include "prx/libSceAgcDriver/Graphics/include/ShaderResources.hpp"
#include "prx/libSceAgcDriver/Graphics/include/Texture.hpp"
#include "prx/libSceAgcDriver/Graphics/include/TextureTiling.hpp"
#include "prx/libSceAgcDriver/Unified/include/Events.hpp"
#include "prx/libSceAgcDriver/Unified/include/FastLock.hpp"
#include "prx/libSceAgcDriver/Unified/include/GpuImages.hpp"
#include "prx/libSceAgcDriver/Unified/include/Refill.hpp"
#include "prx/libSceAgcDriver/Unified/include/SlotPatch.hpp"
#include "prx/libSceAgcDriver/Unified/include/TableMirror.hpp"
#include "prx/libSceAgcDriver/Unified/include/BuildBudget.hpp"
#include "prx/libSceAgcDriver/Unified/include/TableResolutions.hpp"
#include "prx/libSceAgcDriver/Unified/include/Targets.hpp"
#include "prx/libSceAgcDriver/Unified/include/VulkanImages.hpp"
#include "prx/libSceAgcDriver/Unified/include/VulkanHeap.hpp"
#include "prx/libSceAgcDriver/Unified/include/StageCosts.hpp"
#include "prx/libSceAgcDriver/Unified/include/Waits.hpp"
#include "Optimization/ShaderStageInputInfo.hpp"
#include "ImageTableAbi.hpp"
#include "Recompiler.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <functional>
#include <iterator>
#include <limits>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <shared_mutex>
#include <span>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace AgcDriver::Unified::Resolve {

namespace {

std::shared_ptr<const Tables::Mirror> servedTableMap() {
    static const auto map = [] {
        auto mirror = std::make_shared<Tables::Mirror>();
        mirror->id = ~std::uint64_t{0} - 1u;
        mirror->lineage = mirror->id;
        const std::vector<std::uint32_t> header(ShaderRecompiler::ImageTableAbi::HeaderWords, 0u);
        mirror->map = Tables::MirrorMap(header, {});
        return std::shared_ptr<const Tables::Mirror>(std::move(mirror));
    }();
    return map;
}

constexpr std::uint32_t StorageShapes = 7u;

enum SampledClass : std::size_t { SampledView, SampledCopy, SampledSnapshot, SampledClassCount };

SampledClass sampledClass(const Graphics::Texture& texture) {
    if (texture.CopyKind() != Graphics::Texture::PerUseCopy::None) return SampledCopy;
    return texture.ViewsStorageImage() ? SampledView : SampledSnapshot;
}

VkImageViewType wantedViewType(std::uint32_t kind) {
    constexpr std::array<VkImageViewType, 7> types{VK_IMAGE_VIEW_TYPE_1D, VK_IMAGE_VIEW_TYPE_1D_ARRAY, VK_IMAGE_VIEW_TYPE_2D, VK_IMAGE_VIEW_TYPE_2D_ARRAY, VK_IMAGE_VIEW_TYPE_2D, VK_IMAGE_VIEW_TYPE_2D_ARRAY, VK_IMAGE_VIEW_TYPE_3D};
    return types[(kind - ShaderRecompiler::RuntimeAbi::FirstImageBinding) % types.size()];
}

enum SampledChoice : std::size_t { ChoicePlain, ChoiceFirstLayer, ChoiceArray, ChoiceMismatch, ChoiceCount };

VkImageView sampledView(const Graphics::Texture& texture, std::uint32_t kind, SampledChoice& choice) {
    const auto wanted = wantedViewType(kind);
    choice = ChoicePlain;
    if (texture.SampledViewRange(false).type == wanted) return texture.View();
    choice = ChoiceMismatch;
    if (wanted == VK_IMAGE_VIEW_TYPE_2D && texture.FirstLayerView() != VK_NULL_HANDLE && texture.SampledViewRange(true).type == wanted) {
        choice = ChoiceFirstLayer;
        return texture.FirstLayerView();
    }
    if (wanted == VK_IMAGE_VIEW_TYPE_2D_ARRAY && texture.HasArrayView()) {
        choice = ChoiceArray;
        return texture.ArrayView();
    }
    return texture.View();
}

void noteViewMismatch(const Graphics::Texture& texture, const Heap::SlotRequest& request) {
    char text[96];
    std::snprintf(text, sizeof(text), "slot wants view type %d, the cache texture has %d", static_cast<int>(wantedViewType(request.kind)), static_cast<int>(texture.SampledViewRange(false).type));
    Downgrades::NoteCurrent(Downgrades::Kind::ViewMismatch, request.kind, text);
}

struct Totals {
    std::uint64_t draws = 0;
    std::uint64_t resolved = 0;
    std::uint64_t refused = 0;
    std::uint64_t noDevice = 0;
    std::uint64_t stages = 0;
    std::uint64_t slots = 0;
    std::uint64_t programNanoseconds = 0;
    std::uint64_t slotNanoseconds = 0;
    std::uint64_t bufferNanoseconds = 0;
    std::uint64_t requestNanoseconds = 0;
    std::uint64_t fillNanoseconds = 0;
    std::uint64_t tableNanoseconds = 0;
    std::uint64_t mirrorNanoseconds = 0;
    std::uint64_t tableMissNanoseconds = 0;
    std::uint64_t tableMisses = 0;
    std::uint64_t mirrorUnchangedNanoseconds = 0;
    std::uint64_t mirrorInPlaceNanoseconds = 0;
    std::uint64_t layoutNanoseconds = 0;
    std::uint64_t uses = 0;
    std::uint64_t incomplete = 0;
    std::uint64_t indirect = 0;
    std::uint64_t targetUses = 0;
    std::uint64_t bufferUses = 0;
    std::uint64_t imageUses = 0;
    std::uint64_t placeholderDraws = 0;
    std::uint64_t tableStages = 0;
    std::uint64_t tableUses = 0;
    std::uint64_t tableTargetHolds = 0;
    std::uint64_t tablePlaceholders = 0;
    std::uint64_t surfaceRefusals = 0;
    std::uint64_t fastStageHits = 0;
    std::uint64_t fastStageMisses = 0;
    std::array<std::uint64_t, 8> fastStageWhy{};
    Bindings::SourceCounts sources;
    std::map<std::string, std::uint64_t> reasons;
    std::array<std::uint64_t, PhaseCount> phases{};
};

struct ResolveInput {
    std::shared_ptr<const QueueState> state;
    std::shared_ptr<const DriverDetail::Submission> held;
    const DriverDetail::Submission* submission = nullptr;
    std::vector<OperationGuard> ownedGuards;
    const std::vector<OperationGuard>* guards = nullptr;
    std::span<const PatchWord> patch;
    std::vector<PatchWord> ownedPatch;
    bool patchOwned = false;
    const Pm4::DrawParameters* decodedDraw = nullptr;
    std::optional<Pm4::DrawParameters> ownedDecodedDraw;
    const Registers* shader = nullptr;
    BankVersions versions;

    [[nodiscard]] const QueueState& Live() const { return *state; }
    [[nodiscard]] const Registers& Shader() const { return shader != nullptr ? *shader : state->shader; }
    [[nodiscard]] const DriverDetail::Submission* CurrentSubmission() const { return submission; }
    [[nodiscard]] const std::shared_ptr<const DriverDetail::Submission>& Held() const { return held; }
    [[nodiscard]] const std::vector<OperationGuard>& Guards() const { return guards != nullptr ? *guards : ownedGuards; }
    [[nodiscard]] std::span<const PatchWord> Patch() const { return patchOwned ? std::span<const PatchWord>(ownedPatch) : patch; }
    [[nodiscard]] const Pm4::DrawParameters* DecodedDraw() const { return ownedDecodedDraw.has_value() ? &*ownedDecodedDraw : decodedDraw; }
};

bool plansOperation(const Operation& operation) {
    return Plans::Enabled() && (IsDraw(operation.kind) || IsDispatch(operation.kind));
}

ResolveInput copyOf(const DecodeState& state, const Operation& operation) {
    ResolveInput input;
    input.state = std::make_shared<const QueueState>(state.Live());
    input.held = state.Held();
    input.submission = state.CurrentSubmission();
    input.ownedGuards = state.Guards();
    if (const auto* draw = state.LastDrawParameters(operation.sequence); draw != nullptr) input.ownedDecodedDraw = *draw;
    if (plansOperation(operation)) {
        const auto patch = state.Patch(operation);
        input.ownedPatch.assign(patch.begin(), patch.end());
        input.patchOwned = true;
    }
    return input;
}

struct PendingWriter {
    std::uint32_t queue = 0;
    std::uint64_t submission = 0;
    std::uint32_t packetOffset = 0;
    std::uint64_t begin = 0;
    std::uint64_t end = 0;
};

struct QueueWrites {
    std::deque<PendingWriter> entries;
    std::deque<PendingWriter> large;
    std::unordered_map<std::uint64_t, std::uint32_t> pages;
};

struct PendingWriters {
    static constexpr std::size_t Bound = 4096;
    static constexpr std::uint64_t CapturedGrain = 0x10000;
    SrwMutex mutex;
    std::deque<PendingWriter> writers;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> captured;
    std::map<std::uint32_t, QueueWrites> queues;
    std::atomic<std::uint64_t> waits{0};
    std::atomic<std::uint64_t> timeouts{0};
};

PendingWriters& pendingWriters() {
    static auto& writers = *new PendingWriters();
    return writers;
}

FastTlsScalar resolvingQueueTls;

std::uint32_t currentResolvingQueue() noexcept {
    return static_cast<std::uint32_t>(resolvingQueueTls.Get() ^ ~std::uint64_t{0});
}

void setResolvingQueue(std::uint32_t queue) noexcept {
    resolvingQueueTls.Get() = static_cast<std::uint64_t>(queue) ^ ~std::uint64_t{0};
}

bool capturedOverlaps(const PendingWriters& all, std::uint64_t begin, std::uint64_t end) {
    return std::ranges::any_of(all.captured, [&](const auto& range) { return range.first < end && begin < range.second; });
}

bool passed(const PendingWriter& writer) {
    return Loop::Passed(writer.queue, writer.submission, writer.packetOffset);
}

void pruneQueueWrites(QueueWrites& writes) {
    while (!writes.entries.empty() && passed(writes.entries.front())) {
        const auto& entry = writes.entries.front();
        for (auto page = entry.begin / PendingWriters::CapturedGrain; page * PendingWriters::CapturedGrain < entry.end; ++page) {
            if (const auto found = writes.pages.find(page); found != writes.pages.end() && --found->second == 0u) writes.pages.erase(found);
        }
        writes.entries.pop_front();
    }
    while (!writes.large.empty() && passed(writes.large.front())) writes.large.pop_front();
}

void dropTableUpdates(const Operation& operation, const ResolvedDraw& resolved) {
    const auto program = resolved.stages.empty() ? 0u : resolved.stages.back().program.codeAddress;
    for (const auto& use : resolved.uses) {
        if (use.write) TableUpdates::NoteWrite({operation.queue, operation.submission, operation.packetOffset}, use.address, use.size, program);
    }
}

void noteWriters(const Operation& operation, const ResolvedDraw* resolved) {
    if (resolved != nullptr) dropTableUpdates(operation, *resolved);
}

struct LaneWatch {
    std::atomic<const char*> stage{"idle"};
    std::atomic<std::uint64_t> submission{0};
    std::atomic<std::uint32_t> offset{0};
    std::atomic<std::uint32_t> kind{0};
    std::atomic<std::uint32_t> queue{~0u};
    std::atomic<std::int64_t> since{0};
};

constexpr std::size_t LaneWatches = 13;

std::array<LaneWatch, LaneWatches>& laneWatches() {
    static std::array<LaneWatch, LaneWatches> watches;
    return watches;
}

std::int64_t watchNow() {
    return TickClock::now().time_since_epoch().count();
}

LaneWatch& laneWatch(std::uint32_t queue) {
    return laneWatches()[queue % LaneWatches];
}

}

}

#endif
