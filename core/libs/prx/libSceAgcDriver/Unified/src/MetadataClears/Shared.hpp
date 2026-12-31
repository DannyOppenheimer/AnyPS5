#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_SRC_METADATACLEARS_SHARED_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_SRC_METADATACLEARS_SHARED_HPP

#include "prx/libSceAgcDriver/Unified/include/MetadataClears.hpp"
#include "prx/libSceAgcDriver/Execution/include/GuestMemory.hpp"
#include "prx/libSceAgcDriver/Graphics/include/DccMetadata.hpp"
#include "prx/libSceAgcDriver/Graphics/include/Pipeline.hpp"
#include "prx/libSceAgcDriver/Graphics/include/Recorder.hpp"
#include "prx/libSceAgcDriver/Graphics/include/Resources.hpp"
#include "prx/libSceAgcDriver/Graphics/include/TextureDetiler.hpp"
#include "prx/libSceAgcDriver/Graphics/include/TextureFormat.hpp"
#include "prx/libSceAgcDriver/Unified/include/CommandEncoder.hpp"
#include "prx/libSceAgcDriver/Unified/include/RouteMemory.hpp"
#include "prx/libSceAgcDriver/Unified/include/ShaderStages.hpp"
#include "prx/libSceAgcDriver/Unified/include/Sync2.hpp"
#include "prx/libSceAgcDriver/Unified/include/VulkanImages.hpp"
#include "prx/libSceAgcDriver/Unified/shaders/CmaskColorClearFloatFrag_spv.h"
#include "prx/libSceAgcDriver/Unified/shaders/CmaskColorClearSintFrag_spv.h"
#include "prx/libSceAgcDriver/Unified/shaders/CmaskColorClearUintFrag_spv.h"
#include "prx/libSceAgcDriver/Unified/shaders/CmaskColorClearVert_spv.h"
#include "prx/libSceAgcDriver/Unified/shaders/DccClear_spv.h"
#include "prx/libSceAgcDriver/Unified/shaders/DccClearVolume_spv.h"
#include "prx/libSceAgcDriver/Unified/shaders/DccColorClearFloatFrag_spv.h"
#include "prx/libSceAgcDriver/Unified/shaders/DccColorClearSintFrag_spv.h"
#include "prx/libSceAgcDriver/Unified/shaders/DccColorClearUintFrag_spv.h"
#include "prx/libSceAgcDriver/Unified/shaders/DccColorClearVert_spv.h"
#include "prx/libSceAgcDriver/Unified/shaders/DccScan_spv.h"
#include "prx/libSceAgcDriver/Unified/shaders/DccSingleExpand_spv.h"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <shared_mutex>
#include <string_view>
#include <utility>

namespace AgcDriver::Unified::Images {

namespace {

constexpr std::uint32_t MaxOptimalSlices = 16;
constexpr std::array<VkDynamicState, 2> OptimalDynamicStates{VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};

struct Push {
    std::uint32_t base = 0;
    std::uint32_t count = 0;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint32_t mode = 0;
    std::uint32_t slices = 1;
    std::uint32_t overExpanded = 0;
    std::uint32_t reserved = 0;
    std::uint32_t patterns[5][4]{};
};

struct DccScanPush {
    std::uint32_t base = 0;
    std::uint32_t count = 0;
    std::uint32_t overExpanded = 0;
    std::uint32_t diag = 0;
};

struct DccSingleExpandPush {
    std::uint32_t dccBase = 0;
    std::uint32_t blockCount = 0;
    std::uint32_t surfaceWordBase = 0;
    std::uint32_t elementBytes = 0;
};

struct DccOptPush {
    std::uint32_t base = 0;
    std::uint32_t count = 0;
    std::uint32_t overExpanded = 0;
    std::uint32_t diag = 0;
    std::uint32_t patterns[5][4]{};
};

struct CmaskOptPush {
    std::uint32_t base = 0;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint32_t blocksPerRow = 0;
    std::uint32_t slice = 0;
    std::uint32_t pad0 = 0;
    std::uint32_t pad1 = 0;
    std::uint32_t pad2 = 0;
    std::uint32_t clearBits[4]{};
};

VkFormat linearAttachFormat(VkFormat format) {
    switch (format) {
        case VK_FORMAT_R8G8B8A8_SRGB: return VK_FORMAT_R8G8B8A8_UNORM;
        case VK_FORMAT_B8G8R8A8_SRGB: return VK_FORMAT_B8G8R8A8_UNORM;
        case VK_FORMAT_A8B8G8R8_SRGB_PACK32: return VK_FORMAT_A8B8G8R8_UNORM_PACK32;
        case VK_FORMAT_R8_SRGB: return VK_FORMAT_R8_UNORM;
        case VK_FORMAT_R8G8_SRGB: return VK_FORMAT_R8G8_UNORM;
        default: return format;
    }
}

}

struct MetadataClears::PoolCache {
    VkDevice device = VK_NULL_HANDLE;
    PFN_vkDestroyDescriptorPool destroyPool = nullptr;
    PFN_vkResetDescriptorPool resetPool = nullptr;
    SrwMutex mutex;
    std::vector<VkDescriptorPool> freePools;
    bool alive = true;

    ~PoolCache() {
        for (const auto handle : freePools) {
            if (handle != VK_NULL_HANDLE) destroyPool(device, handle, nullptr);
        }
    }

    void Close() {
        std::vector<VkDescriptorPool> leftover;
        {
            std::lock_guard lock(mutex);
            alive = false;
            leftover = std::move(freePools);
        }
        for (const auto handle : leftover) {
            if (handle != VK_NULL_HANDLE) destroyPool(device, handle, nullptr);
        }
    }

    VkDescriptorPool Take() {
        std::lock_guard lock(mutex);
        if (freePools.empty()) return VK_NULL_HANDLE;
        const auto handle = freePools.back();
        freePools.pop_back();
        return handle;
    }

    void Recycle(VkDescriptorPool handle, bool discarded) {
        if (handle == VK_NULL_HANDLE) return;
        {
            std::lock_guard lock(mutex);
            if (alive && freePools.size() < 16u) {
                const auto result = discarded ? resetPool(device, handle, 0u) : CommandEncoder::ResetCompletedDescriptorPool(device, handle, 0u, resetPool);
                if (result == VK_SUCCESS) {
                    freePools.push_back(handle);
                    return;
                }
            }
        }
        destroyPool(device, handle, nullptr);
    }

    struct Holder {
        std::shared_ptr<PoolCache> cache;
        VkDescriptorPool pool = VK_NULL_HANDLE;
        bool discarded = false;

        ~Holder() {
            if (cache != nullptr) cache->Recycle(pool, discarded);
        }
    };
};

namespace {

VkPipelineStageFlags shaderConsumers(const Graphics::Context& context) {
    return GuestShaderStages(context) | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT;
}

std::string notResident(const char* what, std::uint64_t address, std::uint64_t bytes) {
    std::uint64_t committed = 0;
    for (const auto& [begin, end] : GuestMemory::CommittedRanges(address, static_cast<std::size_t>(bytes))) committed += end - begin;
    char text[160];
    std::snprintf(text, sizeof(text), "%s memory not resident (0x%llx+0x%llx, 0x%llx bytes committed)", what, static_cast<unsigned long long>(address), static_cast<unsigned long long>(bytes), static_cast<unsigned long long>(committed));
    return text;
}

bool unpackAttachmentColor(VkFormat attachFormat, std::span<const std::byte> texel, std::uint32_t (&out)[4], std::uint32_t& kindIndex);

}

}

#endif
