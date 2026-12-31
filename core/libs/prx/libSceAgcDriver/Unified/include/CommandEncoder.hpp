#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_COMMANDENCODER_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_COMMANDENCODER_HPP

#include <cstddef>
#include <cstdint>
#include <string>

#include <vulkan/vulkan.h>

namespace AgcDriver::Unified::CommandEncoder {

[[nodiscard]] bool Enabled();
[[nodiscard]] PFN_vkGetDeviceProcAddr Install(VkDevice device, PFN_vkGetDeviceProcAddr inner, std::uint32_t queueFamily);
void SetGraphicsQueue(VkQueue queue);
void RegisterIndependentPool(VkCommandPool pool);
void AttachThisThread();
void BeginBatch();
void EndBatch();
void Flush();
void Drain();

using Work = void (*)(std::byte* payload);

struct DrawCalls {
    PFN_vkCmdBindDescriptorSets bindDescriptorSets = nullptr;
    PFN_vkCmdPushConstants pushConstants = nullptr;
    PFN_vkCmdBindVertexBuffers bindVertexBuffers = nullptr;
    PFN_vkCmdBindIndexBuffer bindIndexBuffer = nullptr;
    PFN_vkCmdDraw draw = nullptr;
    PFN_vkCmdDrawIndexed drawIndexed = nullptr;
};

[[nodiscard]] bool OnRecordThread();
[[nodiscard]] bool IsFused();
[[nodiscard]] std::uint32_t ActiveWorkers();
void SetModeForTest(const char* modeText);
[[nodiscard]] std::byte* BeginWork(Work work, std::size_t bytes);
void EndWork(std::size_t weight = 0u);
[[nodiscard]] const DrawCalls& DirectCalls();
VkResult ResetCompletedDescriptorPool(VkDevice device, VkDescriptorPool pool, VkDescriptorPoolResetFlags flags, PFN_vkResetDescriptorPool fallback = nullptr);
[[nodiscard]] std::string Line();

}

#endif
