#include "prx/libSceAgcDriver/Unified/include/SampleFold.hpp"
#include "prx/libSceAgcDriver/Graphics/include/Pipeline.hpp"
#include "prx/libSceAgcDriver/Graphics/include/Resources.hpp"
#include "prx/libSceAgcDriver/Unified/shaders/SampleFold_spv.h"
#include <algorithm>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <string_view>

namespace AgcDriver::Unified {

namespace {

constexpr std::uint32_t SumPhase = 3;
constexpr std::uint32_t DumpPhases = 3;

struct Push {
    SampleFold::Range range;
    std::uint32_t phase = 0;
};

constexpr std::uint32_t PushBytes = offsetof(Push, phase) + sizeof(std::uint32_t);

}

bool SampleFold::SlotsApart(std::span<std::uint64_t> targets) {
    std::ranges::sort(targets);
    for (std::size_t at = 0; at < targets.size(); ++at) {
        for (auto next = at + 1u; next < targets.size() && targets[next] - targets[at] < DumpReach; ++next) {
            if ((targets[next] - targets[at]) % SlotStride != SlotBytes) return false;
        }
    }
    return true;
}

std::unique_ptr<SampleFold> SampleFold::Make(const Graphics::Context& context) {
    if (const char* const text = std::getenv("APS5_RECODE_SAMPLE_FOLD"); text != nullptr && std::string_view(text) == "0") return nullptr;
    try {
        return std::make_unique<SampleFold>(context);
    } catch (const std::exception& error) {
        std::fprintf(stderr, "[recode-record] occlusion counters are added up one after the other: %s\n", error.what());
        return nullptr;
    }
}

SampleFold::SampleFold(const Graphics::Context& context) : context(context) {
    VkShaderModule module = VK_NULL_HANDLE;
    try {
        const VkPushConstantRange push{VK_SHADER_STAGE_COMPUTE_BIT, 0, PushBytes};
        VkPipelineLayoutCreateInfo layoutInfo{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        layoutInfo.pushConstantRangeCount = 1;
        layoutInfo.pPushConstantRanges = &push;
        Graphics::Check(context.Function<PFN_vkCreatePipelineLayout>("vkCreatePipelineLayout")(context.device, &layoutInfo, nullptr, &layout), "vkCreatePipelineLayout sample fold");
        module = Graphics::CreateShaderModule(context, SAMPLE_FOLD_SPV, sizeof(SAMPLE_FOLD_SPV), "vkCreateShaderModule sample fold");
        VkComputePipelineCreateInfo info{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        info.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
        info.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        info.stage.module = module;
        info.stage.pName = "main";
        info.layout = layout;
        {
            auto pipelineCacheLock = context.LockPipelineCacheForUse();
            Graphics::Check(context.Function<PFN_vkCreateComputePipelines>("vkCreateComputePipelines")(context.device, context.pipelineCache, 1, &info, nullptr, &pipeline), "vkCreateComputePipelines sample fold");
        }
        context.Function<PFN_vkDestroyShaderModule>("vkDestroyShaderModule")(context.device, module, nullptr);
    } catch (...) {
        if (module != VK_NULL_HANDLE) context.Function<PFN_vkDestroyShaderModule>("vkDestroyShaderModule")(context.device, module, nullptr);
        release();
        throw;
    }
}

SampleFold::~SampleFold() {
    release();
}

void SampleFold::release() noexcept {
    if (pipeline != VK_NULL_HANDLE) context.Function<PFN_vkDestroyPipeline>("vkDestroyPipeline")(context.device, pipeline, nullptr);
    if (layout != VK_NULL_HANDLE) context.Function<PFN_vkDestroyPipelineLayout>("vkDestroyPipelineLayout")(context.device, layout, nullptr);
}

void SampleFold::Record(VkCommandBuffer commands, const Range& range) const {
    context.BindComputePipeline(commands, pipeline);
    const auto run = [&](std::uint32_t phase, std::uint32_t groups) {
        const Push push{range, phase};
        context.Function<PFN_vkCmdPushConstants>("vkCmdPushConstants")(commands, layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, PushBytes, &push);
        context.Function<PFN_vkCmdDispatch>("vkCmdDispatch")(commands, groups, 1, 1);
    };
    run(SumPhase, 1u);
    if (range.dumps == 0u) return;
    for (std::uint32_t phase = 0; phase < DumpPhases; ++phase) {
        Graphics::RecordMemoryBarrier(context, commands, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_HOST_BIT, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_HOST_READ_BIT);
        run(phase, (range.dumps + DumpsEach - 1u) / DumpsEach);
    }
}

}
