#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_SRC_DRAWRECORDER_SAMPLING_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_SRC_DRAWRECORDER_SAMPLING_HPP

#include "prx/libSceAgcDriver/Unified/src/DrawRecorder/Diagnostics.hpp"

namespace AgcDriver::Unified::Record {

namespace {

struct SampledMemoKey {
    std::uint32_t kind = 0;
    std::array<std::uint32_t, 8> words{};
    std::uint32_t flags = 0;

    bool operator==(const SampledMemoKey&) const = default;
};

struct SampledMemoHash {
    std::size_t operator()(const SampledMemoKey& key) const noexcept {
        std::uint64_t hash = 0xcbf29ce484222325ull ^ key.kind ^ (static_cast<std::uint64_t>(key.flags) << 32u);
        for (std::size_t i = 0; i < 8u; i += 2u) {
            const std::uint64_t pair = static_cast<std::uint64_t>(key.words[i]) | (static_cast<std::uint64_t>(key.words[i + 1u]) << 32u);
            hash = (hash ^ pair) * 0x9e3779b97f4a7c15ull;
        }
        return static_cast<std::size_t>(hash ^ (hash >> 29u));
    }
};

struct SampledMemo {
    std::weak_ptr<Images::Surface> record;
    std::uint64_t view = 0;
    std::uint64_t depths = 0;
    std::uint32_t layer = 0;
    std::uint64_t sharedStamp = 0;
    std::uint64_t touchedFrame = 0;
    std::uint32_t slot = Heap::NoSlot;
    const Heap::VulkanHeapDevice* heap = nullptr;
    std::weak_ptr<Images::DepthRecord> depth;
    std::uint64_t depthAddress = 0;
    bool stencil = false;
    std::uint64_t keptSerial = 0;
    VkImage image = VK_NULL_HANDLE;
    std::uint64_t cleanStamp = 0;
    std::uint64_t surfaceGeneration = 0;
    const Images::DeviceSurface* cachedDevice = nullptr;
    Images::VulkanSurface* vulkan = nullptr;
    std::weak_ptr<Images::DepthArray> array;
    bool gathered = false;
    const void* place = nullptr;
};

struct alignas(64) SampledFast {
    SampledMemoKey key;
    SampledMemo* memo = nullptr;
};

struct SampledHoist {
    Images::SurfaceTable* table = nullptr;
    bool memoizes = false;
    bool refreshes = false;
    bool hasSampledHooks = false;
    bool anyMetadataClears = false;
    std::uint64_t depthGeneration = 0;
    std::uint64_t currentFrame = 0;
    std::uint64_t latestShared = 0;
    std::uint64_t currentShared = 0;
    const Heap::VulkanHeapDevice* currentHeap = nullptr;
    std::uint64_t batchSerial = 0;
    bool deferDrain = false;
    bool colorOptimalLayout = false;
};

constexpr std::size_t SampledMemosKept = 65536;

bool dumpsRecords() {
    return recordDumpRequest().width != 0u;
}

std::atomic<bool>& drawChainOpen() {
    static std::atomic<bool> open{false};
    return open;
}

std::atomic<std::uint64_t>& dispatchChainBreaks() {
    alignas(64) static std::atomic<std::uint64_t> breaks{1};
    return breaks;
}

std::atomic<std::uint64_t>& drawChainBreaks() {
    static std::atomic<std::uint64_t> breaks{0};
    return breaks;
}

std::atomic<bool>& pendingRunNotes() {
    static std::atomic<bool> pending{false};
    return pending;
}

enum class InputSource : std::uint8_t { Refused, Written, Mirrored, Aliased };

}

}

#endif
