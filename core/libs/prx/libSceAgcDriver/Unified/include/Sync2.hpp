#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_SYNC2_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_SYNC2_HPP

#include "prx/libSceAgcDriver/Graphics/include/Context.hpp"

#include <cstdint>
#include <span>
#include <vector>

#include <vulkan/vulkan.h>

namespace AgcDriver::Unified::Sync2 {

inline void RecordMemoryBarrier(const Graphics::Context& context, VkCommandBuffer commands, VkPipelineStageFlags2 srcStage, VkAccessFlags2 srcAccess, VkPipelineStageFlags2 dstStage, VkAccessFlags2 dstAccess) {
    if (context.synchronization2) {
        VkMemoryBarrier2 barrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
        barrier.srcStageMask = srcStage;
        barrier.srcAccessMask = srcAccess;
        barrier.dstStageMask = dstStage;
        barrier.dstAccessMask = dstAccess;
        VkDependencyInfo info{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        info.memoryBarrierCount = 1u;
        info.pMemoryBarriers = &barrier;
        context.Resolved(&Graphics::DeviceFunctions::cmdPipelineBarrier2, "vkCmdPipelineBarrier2KHR")(commands, &info);
        return;
    }
    const VkMemoryBarrier barrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER, nullptr, static_cast<VkAccessFlags>(srcAccess), static_cast<VkAccessFlags>(dstAccess)};
    context.Resolved(&Graphics::DeviceFunctions::cmdPipelineBarrier, "vkCmdPipelineBarrier")(commands, static_cast<VkPipelineStageFlags>(srcStage), static_cast<VkPipelineStageFlags>(dstStage), 0u, 1u, &barrier, 0u, nullptr, 0u, nullptr);
}

inline void RecordImageBarrier(const Graphics::Context& context, VkCommandBuffer commands, const VkImageMemoryBarrier2& barrier) {
    if (context.synchronization2) {
        VkDependencyInfo info{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        info.imageMemoryBarrierCount = 1u;
        info.pImageMemoryBarriers = &barrier;
        context.Resolved(&Graphics::DeviceFunctions::cmdPipelineBarrier2, "vkCmdPipelineBarrier2KHR")(commands, &info);
        return;
    }
    VkImageMemoryBarrier legacy{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    legacy.srcAccessMask = static_cast<VkAccessFlags>(barrier.srcAccessMask);
    legacy.dstAccessMask = static_cast<VkAccessFlags>(barrier.dstAccessMask);
    legacy.oldLayout = barrier.oldLayout;
    legacy.newLayout = barrier.newLayout;
    legacy.srcQueueFamilyIndex = barrier.srcQueueFamilyIndex;
    legacy.dstQueueFamilyIndex = barrier.dstQueueFamilyIndex;
    legacy.image = barrier.image;
    legacy.subresourceRange = barrier.subresourceRange;
    const auto srcStage = static_cast<VkPipelineStageFlags>(barrier.srcStageMask);
    const auto dstStage = static_cast<VkPipelineStageFlags>(barrier.dstStageMask);
    context.Resolved(&Graphics::DeviceFunctions::cmdPipelineBarrier, "vkCmdPipelineBarrier")(commands, srcStage != 0u ? srcStage : VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, dstStage != 0u ? dstStage : VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0u, 0u, nullptr, 0u, nullptr, 1u, &legacy);
}

inline void RecordImageBarriers(const Graphics::Context& context, VkCommandBuffer commands, std::span<const VkImageMemoryBarrier2> barriers, const VkMemoryBarrier2* memory = nullptr) {
    if (barriers.empty() && memory == nullptr) return;
    if (context.synchronization2) {
        VkDependencyInfo info{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        if (memory != nullptr) {
            info.memoryBarrierCount = 1u;
            info.pMemoryBarriers = memory;
        }
        info.imageMemoryBarrierCount = static_cast<std::uint32_t>(barriers.size());
        info.pImageMemoryBarriers = barriers.empty() ? nullptr : barriers.data();
        context.Resolved(&Graphics::DeviceFunctions::cmdPipelineBarrier2, "vkCmdPipelineBarrier2KHR")(commands, &info);
        return;
    }
    VkPipelineStageFlags srcStages = 0u;
    VkPipelineStageFlags dstStages = 0u;
    VkMemoryBarrier legacyMem{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    if (memory != nullptr) {
        srcStages |= static_cast<VkPipelineStageFlags>(memory->srcStageMask);
        dstStages |= static_cast<VkPipelineStageFlags>(memory->dstStageMask);
        legacyMem.srcAccessMask = static_cast<VkAccessFlags>(memory->srcAccessMask);
        legacyMem.dstAccessMask = static_cast<VkAccessFlags>(memory->dstAccessMask);
    }
    std::vector<VkImageMemoryBarrier> legacy;
    legacy.reserve(barriers.size());
    for (const auto& barrier : barriers) {
        srcStages |= static_cast<VkPipelineStageFlags>(barrier.srcStageMask);
        dstStages |= static_cast<VkPipelineStageFlags>(barrier.dstStageMask);
        VkImageMemoryBarrier one{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        one.srcAccessMask = static_cast<VkAccessFlags>(barrier.srcAccessMask);
        one.dstAccessMask = static_cast<VkAccessFlags>(barrier.dstAccessMask);
        one.oldLayout = barrier.oldLayout;
        one.newLayout = barrier.newLayout;
        one.srcQueueFamilyIndex = barrier.srcQueueFamilyIndex;
        one.dstQueueFamilyIndex = barrier.dstQueueFamilyIndex;
        one.image = barrier.image;
        one.subresourceRange = barrier.subresourceRange;
        legacy.push_back(one);
    }
    context.Resolved(&Graphics::DeviceFunctions::cmdPipelineBarrier, "vkCmdPipelineBarrier")(commands, srcStages != 0u ? srcStages : VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, dstStages != 0u ? dstStages : VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0u, memory != nullptr ? 1u : 0u, memory != nullptr ? &legacyMem : nullptr, 0u, nullptr, static_cast<std::uint32_t>(legacy.size()), legacy.empty() ? nullptr : legacy.data());
}

}

#endif
