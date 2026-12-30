#include "prx/libSceAgcDriver/Unified/include/CommandEncoder.hpp"
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

using namespace AgcDriver::Unified;

namespace {

int failures = 0;

void Expect(bool condition, const char* what) {
    if (condition) return;
    std::fprintf(stderr, "FAIL: %s\n", what);
    ++failures;
}

struct Bias {
    float constant = 0.0f;
    float clamp = 0.0f;
    float slope = 0.0f;
    VkDepthBiasRepresentationEXT representation = VK_DEPTH_BIAS_REPRESENTATION_MAX_ENUM_EXT;
    VkBool32 exact = VK_FALSE;
    bool shaped = false;
    std::thread::id thread;
    VkCommandBuffer commands = VK_NULL_HANDLE;
};

std::vector<Bias> seen;

VKAPI_ATTR void VKAPI_CALL takeBias(VkCommandBuffer commands, const VkDepthBiasInfoEXT* info) {
    Bias bias{info->depthBiasConstantFactor, info->depthBiasClamp, info->depthBiasSlopeFactor};
    bias.commands = commands;
    bias.thread = std::this_thread::get_id();
    if (const auto* shape = static_cast<const VkDepthBiasRepresentationInfoEXT*>(info->pNext); shape != nullptr && shape->sType == VK_STRUCTURE_TYPE_DEPTH_BIAS_REPRESENTATION_INFO_EXT) {
        bias.shaped = true;
        bias.representation = shape->depthBiasRepresentation;
        bias.exact = shape->depthBiasExact;
    }
    seen.push_back(bias);
}

VKAPI_ATTR void VKAPI_CALL takeWidth(VkCommandBuffer, float) {
}

VKAPI_ATTR VkResult VKAPI_CALL makePool(VkDevice, const VkCommandPoolCreateInfo*, const VkAllocationCallbacks*, VkCommandPool* pool) {
    *pool = reinterpret_cast<VkCommandPool>(std::uintptr_t{0x10});
    return VK_SUCCESS;
}

struct Submit2Seen {
    VkQueue queue = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    VkCommandBuffer command = VK_NULL_HANDLE;
    std::uint64_t waitValue = 0;
    std::uint64_t signalValue = 0;
    std::thread::id thread;
};

std::vector<Submit2Seen> submits2;
struct PushSeen {
    VkCommandBuffer commands = VK_NULL_HANDLE;
    VkPipelineLayout layout = VK_NULL_HANDLE;
    std::uint32_t set = 0;
    std::uint32_t binding = 0;
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceSize offset = 0;
    VkDeviceSize range = 0;
    std::thread::id thread;
};
std::vector<PushSeen> pushesSeen;
std::atomic<std::uint32_t> allocCalls{0};
std::atomic<std::uint32_t> sparseCalls{0};
std::atomic<std::uint32_t> fenceWaits{0};
std::atomic<std::uint32_t> destroyCalls{0};
std::atomic<bool> blockWork{false};
std::atomic<bool> workEntered{false};

VKAPI_ATTR VkResult VKAPI_CALL takeSubmit2(VkQueue queue, std::uint32_t count, const VkSubmitInfo2* submits, VkFence fence) {
    for (std::uint32_t i = 0; i < count; ++i) {
        Submit2Seen entry;
        entry.queue = queue;
        entry.fence = fence;
        entry.thread = std::this_thread::get_id();
        if (submits[i].commandBufferInfoCount != 0u) entry.command = submits[i].pCommandBufferInfos[0].commandBuffer;
        if (submits[i].waitSemaphoreInfoCount != 0u) entry.waitValue = submits[i].pWaitSemaphoreInfos[0].value;
        if (submits[i].signalSemaphoreInfoCount != 0u) entry.signalValue = submits[i].pSignalSemaphoreInfos[0].value;
        submits2.push_back(entry);
    }
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL takeAlloc(VkDevice, const VkMemoryAllocateInfo*, const VkAllocationCallbacks*, VkDeviceMemory* memory) {
    allocCalls.fetch_add(1u, std::memory_order_acq_rel);
    *memory = reinterpret_cast<VkDeviceMemory>(std::uintptr_t{0x99});
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL takeSparse(VkQueue, std::uint32_t, const VkBindSparseInfo*, VkFence) {
    sparseCalls.fetch_add(1u, std::memory_order_acq_rel);
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL takeWaitFences(VkDevice, std::uint32_t, const VkFence*, VkBool32, std::uint64_t) {
    fenceWaits.fetch_add(1u, std::memory_order_acq_rel);
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL takeDestroyBuffer(VkDevice, VkBuffer, const VkAllocationCallbacks*) {
    destroyCalls.fetch_add(1u, std::memory_order_acq_rel);
}

VKAPI_ATTR void VKAPI_CALL takePushDescriptorSet(VkCommandBuffer commands, VkPipelineBindPoint, VkPipelineLayout layout, std::uint32_t set, std::uint32_t count, const VkWriteDescriptorSet* writes) {
    for (std::uint32_t i = 0; i < count; ++i) {
        PushSeen entry;
        entry.commands = commands;
        entry.layout = layout;
        entry.set = set;
        entry.binding = writes[i].dstBinding;
        if (writes[i].pBufferInfo != nullptr) {
            entry.buffer = writes[i].pBufferInfo->buffer;
            entry.offset = writes[i].pBufferInfo->offset;
            entry.range = writes[i].pBufferInfo->range;
        }
        entry.thread = std::this_thread::get_id();
        pushesSeen.push_back(entry);
    }
}

void blockingWork(std::byte*) {
    workEntered.store(true, std::memory_order_release);
    while (blockWork.load(std::memory_order_acquire)) std::this_thread::yield();
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL deviceProc(VkDevice, const char* name) {
    if (std::strcmp(name, "vkCmdSetDepthBias2EXT") == 0) return reinterpret_cast<PFN_vkVoidFunction>(&takeBias);
    if (std::strcmp(name, "vkCmdSetLineWidth") == 0) return reinterpret_cast<PFN_vkVoidFunction>(&takeWidth);
    if (std::strcmp(name, "vkCreateCommandPool") == 0) return reinterpret_cast<PFN_vkVoidFunction>(&makePool);
    if (std::strcmp(name, "vkQueueSubmit2") == 0 || std::strcmp(name, "vkQueueSubmit2KHR") == 0) return reinterpret_cast<PFN_vkVoidFunction>(&takeSubmit2);
    if (std::strcmp(name, "vkAllocateMemory") == 0) return reinterpret_cast<PFN_vkVoidFunction>(&takeAlloc);
    if (std::strcmp(name, "vkQueueBindSparse") == 0) return reinterpret_cast<PFN_vkVoidFunction>(&takeSparse);
    if (std::strcmp(name, "vkWaitForFences") == 0) return reinterpret_cast<PFN_vkVoidFunction>(&takeWaitFences);
    if (std::strcmp(name, "vkDestroyBuffer") == 0) return reinterpret_cast<PFN_vkVoidFunction>(&takeDestroyBuffer);
    if (std::strcmp(name, "vkCmdPushDescriptorSetKHR") == 0) return reinterpret_cast<PFN_vkVoidFunction>(&takePushDescriptorSet);
    return nullptr;
}

struct Noted {
    std::uint32_t value = 0;
    std::size_t before = 0;
    std::thread::id thread;
};

std::vector<Noted> noted;

void takeWork(std::byte* payload) {
    Noted note;
    std::memcpy(&note.value, payload, sizeof(note.value));
    note.before = seen.size();
    note.thread = std::this_thread::get_id();
    noted.push_back(note);
}

bool says(const std::string& line, const char* text) {
    return line.find(text) != std::string::npos;
}

}

int main() {
    const auto device = reinterpret_cast<VkDevice>(std::uintptr_t{0x20});
    const auto commands = reinterpret_cast<VkCommandBuffer>(std::uintptr_t{0x30});
    if (!CommandEncoder::Enabled()) {
        std::puts("skipped, the command encoder is off");
        return 77;
    }
    const auto encoded = CommandEncoder::Install(device, &deviceProc, 0u);
    CommandEncoder::AttachThisThread();
    static_cast<void>(CommandEncoder::Line());
    const auto setBias = reinterpret_cast<PFN_vkCmdSetDepthBias2EXT>(encoded(device, "vkCmdSetDepthBias2EXT"));
    {
        const VkDepthBiasRepresentationInfoEXT shape{VK_STRUCTURE_TYPE_DEPTH_BIAS_REPRESENTATION_INFO_EXT, nullptr, VK_DEPTH_BIAS_REPRESENTATION_LEAST_REPRESENTABLE_VALUE_FORCE_UNORM_EXT, VK_TRUE};
        const VkDepthBiasInfoEXT info{VK_STRUCTURE_TYPE_DEPTH_BIAS_INFO_EXT, &shape, 1.5f, 0.25f, -2.0f};
        setBias(commands, &info);
    }
    {
        const VkDepthBiasInfoEXT info{VK_STRUCTURE_TYPE_DEPTH_BIAS_INFO_EXT, nullptr, 3.0f, 0.0f, 4.0f};
        setBias(commands, &info);
    }
    CommandEncoder::Flush();
    CommandEncoder::Drain();
    Expect(seen.size() == 2u, "both depth biases arrive");
    if (seen.size() == 2u) {
        const auto& first = seen[0];
        const auto& second = seen[1];
        Expect(first.commands == commands && first.constant == 1.5f && first.clamp == 0.25f && first.slope == -2.0f, "a depth bias keeps its factors");
        Expect(first.shaped && first.representation == VK_DEPTH_BIAS_REPRESENTATION_LEAST_REPRESENTABLE_VALUE_FORCE_UNORM_EXT && first.exact == VK_TRUE, "a depth bias keeps its representation");
        Expect(!second.shaped && second.constant == 3.0f && second.slope == 4.0f, "a depth bias without a representation gets none");
        Expect(first.thread != std::this_thread::get_id() && second.thread == first.thread, "a depth bias is made on the encoder thread");
    }
    Expect(says(CommandEncoder::Line(), "direct on the record thread 0 (most none 0)"), "a depth bias does not stop the record thread");
    {
        const VkDepthBiasInfoEXT info{VK_STRUCTURE_TYPE_DEPTH_BIAS_INFO_EXT, nullptr, 7.0f, 0.0f, 8.0f};
        Expect(CommandEncoder::OnRecordThread(), "the attached thread is the record thread");
        for (std::uint32_t value = 1; value <= 300000u; ++value) {
            if (value == 150000u) setBias(commands, &info);
            std::memcpy(CommandEncoder::BeginWork(&takeWork, 100u), &value, sizeof(value));
            CommandEncoder::EndWork(64u);
        }
        CommandEncoder::Drain();
        bool ordered = noted.size() == 300000u && seen.size() == 3u;
        for (std::size_t index = 0; index < noted.size() && ordered; ++index) ordered = noted[index].value == index + 1u && noted[index].thread == seen.front().thread && noted[index].before == (index + 1u < 150000u ? 2u : 3u);
        Expect(ordered, "work for the encoder thread keeps its place among the commands");
    }
    const auto setWidth = reinterpret_cast<PFN_vkCmdSetLineWidth>(encoded(device, "vkCmdSetLineWidth"));
    setWidth(commands, 1.0f);
    setWidth(commands, 2.0f);
    Expect(says(CommandEncoder::Line(), "direct on the record thread 2 (most vkCmdSetLineWidth 2)"), "a command that stops the record thread is named");
    {
        const auto gfxQueue = reinterpret_cast<VkQueue>(std::uintptr_t{0x40});
        const auto sparseQueue = reinterpret_cast<VkQueue>(std::uintptr_t{0x41});
        const auto fence = reinterpret_cast<VkFence>(std::uintptr_t{0x50});
        const auto sem = reinterpret_cast<VkSemaphore>(std::uintptr_t{0x60});
        const auto buffer = reinterpret_cast<VkBuffer>(std::uintptr_t{0x70});
        CommandEncoder::SetGraphicsQueue(gfxQueue);
        const auto submit2Fn = reinterpret_cast<PFN_vkQueueSubmit2>(encoded(device, "vkQueueSubmit2"));
        const auto allocFn = reinterpret_cast<PFN_vkAllocateMemory>(encoded(device, "vkAllocateMemory"));
        const auto sparseFn = reinterpret_cast<PFN_vkQueueBindSparse>(encoded(device, "vkQueueBindSparse"));
        const auto waitFencesFn = reinterpret_cast<PFN_vkWaitForFences>(encoded(device, "vkWaitForFences"));
        const auto destroyBufFn = reinterpret_cast<PFN_vkDestroyBuffer>(encoded(device, "vkDestroyBuffer"));
        VkSemaphoreSubmitInfo waitInfo{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, nullptr, sem, 11u, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, 0u};
        VkCommandBufferSubmitInfo cmdInfo{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, nullptr, commands, 0u};
        VkSemaphoreSubmitInfo signalInfo{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, nullptr, sem, 22u, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, 0u};
        VkSubmitInfo2 submit{VK_STRUCTURE_TYPE_SUBMIT_INFO_2, nullptr, 0u, 1u, &waitInfo, 1u, &cmdInfo, 1u, &signalInfo};
        Expect(submit2Fn(gfxQueue, 1u, &submit, fence) == VK_SUCCESS, "vkQueueSubmit2 succeeds");
        Expect(waitFencesFn(device, 1u, &fence, VK_TRUE, 1000u) == VK_SUCCESS, "vkWaitForFences drains deferred vkQueueSubmit2");
        Expect(submits2.size() == 1u && submits2[0].queue == gfxQueue && submits2[0].fence == fence && submits2[0].command == commands && submits2[0].waitValue == 11u && submits2[0].signalValue == 22u && submits2[0].thread != std::this_thread::get_id(), "vkQueueSubmit2 replays on encoder thread with all fields");
        static_cast<void>(CommandEncoder::Line());
        blockWork.store(true, std::memory_order_release);
        workEntered.store(false, std::memory_order_release);
        static_cast<void>(CommandEncoder::BeginWork(&blockingWork, 16u));
        CommandEncoder::EndWork();
        CommandEncoder::Flush();
        while (!workEntered.load(std::memory_order_acquire)) std::this_thread::yield();
        VkDeviceMemory mem = VK_NULL_HANDLE;
        VkMemoryAllocateInfo allocInfo{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        VkBindSparseInfo bindInfo{VK_STRUCTURE_TYPE_BIND_SPARSE_INFO};
        std::thread other([&] {
            Expect(allocFn(device, &allocInfo, nullptr, &mem) == VK_SUCCESS, "vkAllocateMemory runs without draining");
            Expect(sparseFn(sparseQueue, 1u, &bindInfo, VK_NULL_HANDLE) == VK_SUCCESS, "dedicated sparse queue runs without draining");
            Expect(waitFencesFn(device, 1u, &fence, VK_TRUE, 1000u) == VK_SUCCESS, "vkWaitForFences does not drain when no submit is queued");
            destroyBufFn(device, buffer, nullptr);
        });
        other.join();
        Expect(allocCalls.load() == 1u && sparseCalls.load() == 1u && destroyCalls.load() == 1u, "non-draining calls all executed while encoder was busy");
        const auto summary = CommandEncoder::Line();
        Expect(says(summary, "drains 0") && says(summary, "direct 1"), "cross-thread alloc, sparse bind, fence wait, and destroy never drained the encoder");
        blockWork.store(false, std::memory_order_release);
        CommandEncoder::Drain();
        static_cast<void>(CommandEncoder::Line());
        const auto pushFn = reinterpret_cast<PFN_vkCmdPushDescriptorSetKHR>(encoded(device, "vkCmdPushDescriptorSetKHR"));
        const auto layout = reinterpret_cast<VkPipelineLayout>(std::uintptr_t{0x88});
        const VkDescriptorBufferInfo bufInfo{buffer, 128u, 4096u};
        VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        write.dstBinding = 61u;
        write.descriptorCount = 1u;
        write.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        write.pBufferInfo = &bufInfo;
        pushFn(commands, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0u, 1u, &write);
        CommandEncoder::Flush();
        CommandEncoder::Drain();
        Expect(pushesSeen.size() == 1u && pushesSeen[0].commands == commands && pushesSeen[0].layout == layout && pushesSeen[0].binding == 61u && pushesSeen[0].buffer == buffer && pushesSeen[0].offset == 128u && pushesSeen[0].range == 4096u && pushesSeen[0].thread != std::this_thread::get_id(), "vkCmdPushDescriptorSetKHR defers and replays on encoder thread");
        Expect(says(CommandEncoder::Line(), "direct on the record thread 0 (most none 0)"), "vkCmdPushDescriptorSetKHR does not drain the record thread");
    }
    if (failures == 0) std::puts("unified command encoder: all checks passed");
    return failures == 0 ? 0 : 1;
}
