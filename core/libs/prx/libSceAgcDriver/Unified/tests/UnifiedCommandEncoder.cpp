#include "prx/libSceAgcDriver/Unified/include/CommandEncoder.hpp"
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

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL deviceProc(VkDevice, const char* name) {
    if (std::strcmp(name, "vkCmdSetDepthBias2EXT") == 0) return reinterpret_cast<PFN_vkVoidFunction>(&takeBias);
    if (std::strcmp(name, "vkCmdSetLineWidth") == 0) return reinterpret_cast<PFN_vkVoidFunction>(&takeWidth);
    if (std::strcmp(name, "vkCreateCommandPool") == 0) return reinterpret_cast<PFN_vkVoidFunction>(&makePool);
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
    if (failures == 0) std::puts("unified command encoder: all checks passed");
    return failures == 0 ? 0 : 1;
}
