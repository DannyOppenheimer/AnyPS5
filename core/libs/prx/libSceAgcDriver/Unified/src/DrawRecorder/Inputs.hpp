#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_SRC_DRAWRECORDER_INPUTS_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_SRC_DRAWRECORDER_INPUTS_HPP

#include "prx/libSceAgcDriver/Unified/src/DrawRecorder/Sampling.hpp"

namespace AgcDriver::Unified::Record {

namespace {

bool mirrorPart(const char* part) {
    static const char* const parts = "writes,args";
    return std::strstr(parts, part) != nullptr;
}

bool gpuPending(std::uint64_t address, std::uint64_t bytes) {
    return MemoryCore::Get().Written().Any(address, bytes);
}

std::optional<DrawInput> mirrorInput(std::uint64_t address, std::uint64_t bytes) {
    const auto span = ResidencyService::Get().MirrorSpan(address, bytes);
    if (!span) return std::nullopt;
    return DrawInput{reinterpret_cast<VkBuffer>(static_cast<std::uintptr_t>(span->handle)), static_cast<VkDeviceSize>(span->offset)};
}

std::atomic<std::uint64_t>& inputConsumes() {
    static std::atomic<std::uint64_t> count{0};
    return count;
}

std::optional<DrawInput> drawInput(const Context& context, std::uint64_t address, std::uint64_t bytes, InputSource& source, bool vertex = false) {
    source = InputSource::Refused;
    auto& pages = MemoryCore::Get().Pages();
    struct DrawInputCacheEntry {
        std::uint64_t address = 0;
        std::uint64_t bytes = 0;
        std::uint64_t removals = 0;
        std::uint64_t frame = 0;
        std::uint64_t allocGen = 0;
        VkDevice device = VK_NULL_HANDLE;
        VkBuffer buffer = VK_NULL_HANDLE;
        VkDeviceSize offset = 0;
    };
    static FastTls<std::array<DrawInputCacheEntry, 4096>> cacheTls;
    auto& cache = cacheTls.Get();
    std::optional<DrawInput> input;
    std::uint64_t removals = 0;
    std::uint64_t frame = 0;
    std::uint64_t allocGen = 0;
    std::size_t cacheSlot = 0;
    bool cacheHit = false;
    const auto& residency = ResidencyService::Get();
    removals = residency.Removals();
    frame = residency.Frame();
    allocGen = GuestAllocations::GuestAllocationsGeneration_nid_postfix();
    cacheSlot = static_cast<std::size_t>(((address * 11400714819323198485ull) ^ (bytes * 14029467366897019727ull)) >> 52u) & (cache.size() - 1u);
    const auto& entry = cache[cacheSlot];
    if (entry.buffer != VK_NULL_HANDLE && entry.device == context.device && entry.address == address && entry.bytes == bytes && entry.removals == removals && entry.frame == frame && entry.allocGen == allocGen) {
        input = DrawInput{entry.buffer, entry.offset};
        cacheHit = true;
    }
    if (!cacheHit) {
        if (DirectMemoryAliased_nid_postfix(static_cast<std::uintptr_t>(address), static_cast<std::size_t>(bytes))) {
            source = InputSource::Aliased;
            return std::nullopt;
        }
        RouteMemory::OwnedSpan span;
        const bool served = RouteMemory::ServeOwned(context, address, bytes, &span);
        if (served && span.handle != 0u && address >= span.origin) {
            input = DrawInput{reinterpret_cast<VkBuffer>(static_cast<std::uintptr_t>(span.handle)), static_cast<VkDeviceSize>(address - span.origin)};
            cache[cacheSlot] = {address, bytes, removals, frame, allocGen, context.device, input->buffer, input->offset};
        } else {
            input = mirrorInput(address, bytes);
        }
    }
    if (!input) return std::nullopt;
    const bool quiet = pages.QuietIn(address, bytes);
    if (quiet) {
        source = InputSource::Mirrored;
        return input;
    }
    if (!quiet && bytes > DrawInputs::InputCopyLimitBytes) {
        auto& core = MemoryCore::Get();
        const auto busyFloor = core.BusyCheckFloor();
        const std::array<std::pair<std::uint64_t, std::uint64_t>, 1> checkSpan{{{address, bytes}}};
        if (busyFloor != 0u && pages.AlreadyCheckedIn(checkSpan, busyFloor, 262144u) && core.BusyCheckFloor() == busyFloor) {
            source = InputSource::Mirrored;
            return input;
        }
    }
    const bool liveGpu = (!quiet && !pages.NoGpuOwnedIn(address, bytes)) || gpuPending(address, bytes) ||
        (context.recorder != nullptr && context.recorder->PendingWriteOverlaps(address, static_cast<std::size_t>(bytes)));
    const bool gpu = liveGpu || pages.GpuWrittenIn(address, bytes);
    if (gpu && !liveGpu && !quiet) {
        const std::array<std::pair<std::uint64_t, std::uint64_t>, 1> dirtySpan{{{address, bytes}}};
        if (!pages.NoDirtyIn(dirtySpan, 32768u)) {
            static_cast<void>(RouteMemory::ConsumeIn(dirtySpan, nullptr, MemoryCore::Get().BusyCheckFloor()));
        }
    }
    const bool dirty = !gpu && !quiet;
    if (!gpu && dirty && bytes <= DrawInputs::InputCopyLimitBytes) {
        source = InputSource::Written;
        return input;
    }
    if (dirty) {
        const std::array range{std::pair<std::uint64_t, std::uint64_t>{address, bytes}};
            VertexPageHashes* hashes = nullptr;
#ifdef __linux__
            static const bool reuse = [] {
                const auto* value = std::getenv("APS5_RECODE_VERTEX_HASH_REUSE");
                return value != nullptr && std::string_view(value) == "1";
            }();
            if (reuse && vertex && context.recorder && address <= UINT64_MAX - bytes &&
                !DirectMemoryAliased_nid_postfix(static_cast<std::uintptr_t>(address), static_cast<std::size_t>(bytes))) {
                static thread_local VertexPageHashes cache;
                cache.generation = {GuestAllocations::GuestAllocationsMapGeneration_nid_postfix(), allocGen, removals};
                hashes = &cache;
            }
#else
            static_cast<void>(vertex);
#endif
            static_cast<void>(RouteMemory::ConsumeIn(range, hashes, MemoryCore::Get().BusyCheckFloor()));
            inputConsumes().fetch_add(1, std::memory_order_relaxed);
    }
    source = InputSource::Mirrored;
    return input;
}

struct InputRange {
    std::uint64_t begin = 0;
    std::uint64_t end = 0;
    std::size_t merged = 0;
};

bool writesStencil(const Graphics::State& state) {
    const auto keeps = [](const VkStencilOpState& face) {
        return face.writeMask == 0u || (face.failOp == VK_STENCIL_OP_KEEP && face.passOp == VK_STENCIL_OP_KEEP && face.depthFailOp == VK_STENCIL_OP_KEEP);
    };
    return state.stencilTest && (!keeps(state.stencilFront) || !keeps(state.stencilBack));
}

void keepRetiredSurfaceBytes(Graphics::Recorder* recorder, const std::shared_ptr<Images::Surface>& surface) {
    if (recorder == nullptr || surface == nullptr || surface->device == nullptr || surface->key.bytes == 0u) return;
    recorder->KeepBytes(surface->device.get(), static_cast<std::size_t>(surface->key.bytes));
}

std::optional<Graphics::State> maskedOutputs(const Graphics::State& state, std::uint32_t outputs) {
    std::optional<Graphics::State> masked;
    for (std::size_t index = 0; index < state.blends.size(); ++index) {
        if ((index < 32u && ((outputs >> index) & 1u) != 0u) || state.blends[index].colorWriteMask == 0u) continue;
        if (!masked.has_value()) masked = state;
        masked->blends[index].colorWriteMask = 0;
    }
    return masked;
}

bool supportedSampleCount(std::uint32_t samples) {
    return samples == 1u || samples == 2u || samples == 4u || samples == 8u;
}

bool supportedTargetSamples(const Graphics::ColorTarget& color) {
    if (color.samples == 1u) return true;
    return supportedSampleCount(color.samples) && color.eqaaFragments == 0u && !color.volume && color.layers == 1u &&
           color.arraySlice == 0u && color.mipCount == 1u && color.mip == 0u && !Graphics::ColorTileModeIsLinear(color.tileMode);
}

Graphics::GuestTextureResource targetSurfaceResource(const Graphics::ColorTarget& color) {
    auto resource = Graphics::SurfaceForTarget(color);
    if (color.samples > 1u) {
        resource.samples = color.samples;
        resource.dimension = Graphics::TextureDimension::k2DMsaa;
        resource.depthOrLastArray = 0u;
        resource.baseArray = 0u;
        resource.mipCount = 1u;
        resource.allocatedMipCount = 1u;
        resource.baseLevel = 0u;
        resource.lastLevel = 0u;
    }
    return resource;
}

}

}

#endif
