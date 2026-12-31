#include "prx/libSceAgcDriver/Unified/src/MetadataClears/Shared.hpp"

namespace AgcDriver::Unified::Images {

void MetadataClears::createPipeline() {
    std::array<VkDescriptorSetLayoutBinding, 3> bindings{};
    for (std::uint32_t index = 0; index < bindings.size(); ++index) {
        bindings[index].binding = index;
        bindings[index].descriptorType = index == 2 ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        bindings[index].descriptorCount = 1;
        bindings[index].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    }
    VkDescriptorSetLayoutCreateInfo layoutInfo{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    layoutInfo.bindingCount = static_cast<std::uint32_t>(bindings.size());
    layoutInfo.pBindings = bindings.data();
    Graphics::Check(context.Function<PFN_vkCreateDescriptorSetLayout>("vkCreateDescriptorSetLayout")(context.device, &layoutInfo, nullptr, &setLayout), "vkCreateDescriptorSetLayout recode DCC clear");
    const VkPushConstantRange pushRange{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(Push)};
    VkPipelineLayoutCreateInfo pipelineLayoutInfo{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pipelineLayoutInfo.setLayoutCount = 1;
    pipelineLayoutInfo.pSetLayouts = &setLayout;
    pipelineLayoutInfo.pushConstantRangeCount = 1;
    pipelineLayoutInfo.pPushConstantRanges = &pushRange;
    Graphics::Check(context.Function<PFN_vkCreatePipelineLayout>("vkCreatePipelineLayout")(context.device, &pipelineLayoutInfo, nullptr, &pipelineLayout), "vkCreatePipelineLayout recode DCC clear");
    const auto build = [&](const std::uint32_t* words, std::size_t bytes, VkPipeline& made) {
        const auto module = Graphics::CreateShaderModule(context, words, bytes, "vkCreateShaderModule recode DCC clear");
        VkComputePipelineCreateInfo pipelineInfo{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        pipelineInfo.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
        pipelineInfo.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        pipelineInfo.stage.module = module;
        pipelineInfo.stage.pName = "main";
        pipelineInfo.layout = pipelineLayout;
        VkResult created;
        {
            auto pipelineCacheLock = context.LockPipelineCacheForUse();
            created = context.Function<PFN_vkCreateComputePipelines>("vkCreateComputePipelines")(context.device, context.pipelineCache, 1, &pipelineInfo, nullptr, &made);
        }
        context.Function<PFN_vkDestroyShaderModule>("vkDestroyShaderModule")(context.device, module, nullptr);
        Graphics::Check(created, "vkCreateComputePipelines recode DCC clear");
    };
    build(DCC_CLEAR_SPV, sizeof(DCC_CLEAR_SPV), pipeline);
    build(DCC_CLEAR_VOLUME_SPV, sizeof(DCC_CLEAR_VOLUME_SPV), volumePipeline);
}

void MetadataClears::createOptimalShared() {
    const auto createSetLayout = context.Function<PFN_vkCreateDescriptorSetLayout>("vkCreateDescriptorSetLayout");
    const auto createPipelineLayout = context.Function<PFN_vkCreatePipelineLayout>("vkCreatePipelineLayout");
    std::array<VkDescriptorSetLayoutBinding, 2> dccBindings{};
    for (std::uint32_t index = 0; index < dccBindings.size(); ++index) {
        dccBindings[index].binding = index;
        dccBindings[index].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        dccBindings[index].descriptorCount = 1;
        dccBindings[index].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT | VK_SHADER_STAGE_VERTEX_BIT;
    }
    VkDescriptorSetLayoutCreateInfo layoutInfo{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    layoutInfo.bindingCount = static_cast<std::uint32_t>(dccBindings.size());
    layoutInfo.pBindings = dccBindings.data();
    Graphics::Check(createSetLayout(context.device, &layoutInfo, nullptr, &dccOptSetLayout), "vkCreateDescriptorSetLayout recode optimal DCC clear");
    VkDescriptorSetLayoutBinding cmaskBinding{};
    cmaskBinding.binding = 0;
    cmaskBinding.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    cmaskBinding.descriptorCount = 1;
    cmaskBinding.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    layoutInfo.bindingCount = 1;
    layoutInfo.pBindings = &cmaskBinding;
    Graphics::Check(createSetLayout(context.device, &layoutInfo, nullptr, &cmaskOptSetLayout), "vkCreateDescriptorSetLayout recode optimal CMASK clear");
    const VkPushConstantRange scanRange{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(DccScanPush)};
    VkPipelineLayoutCreateInfo plInfo{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    plInfo.setLayoutCount = 1;
    plInfo.pSetLayouts = &dccOptSetLayout;
    plInfo.pushConstantRangeCount = 1;
    plInfo.pPushConstantRanges = &scanRange;
    Graphics::Check(createPipelineLayout(context.device, &plInfo, nullptr, &dccScanLayout), "vkCreatePipelineLayout recode optimal DCC scan");
    const VkPushConstantRange singleRange{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(DccSingleExpandPush)};
    plInfo.pPushConstantRanges = &singleRange;
    Graphics::Check(createPipelineLayout(context.device, &plInfo, nullptr, &dccSingleLayout), "vkCreatePipelineLayout recode DCC single expand");
    const VkPushConstantRange dccClearRange{VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(DccOptPush)};
    plInfo.pPushConstantRanges = &dccClearRange;
    Graphics::Check(createPipelineLayout(context.device, &plInfo, nullptr, &dccOptClearLayout), "vkCreatePipelineLayout recode optimal DCC clear");
    const VkPushConstantRange cmaskClearRange{VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(CmaskOptPush)};
    plInfo.pSetLayouts = &cmaskOptSetLayout;
    plInfo.pPushConstantRanges = &cmaskClearRange;
    Graphics::Check(createPipelineLayout(context.device, &plInfo, nullptr, &cmaskOptClearLayout), "vkCreatePipelineLayout recode optimal CMASK clear");
    const auto scanMod = Graphics::CreateShaderModule(context, DCC_SCAN_SPV, sizeof(DCC_SCAN_SPV), "vkCreateShaderModule recode optimal DCC scan");
    VkComputePipelineCreateInfo scanPipeInfo{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    scanPipeInfo.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
    scanPipeInfo.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    scanPipeInfo.stage.module = scanMod;
    scanPipeInfo.stage.pName = "main";
    scanPipeInfo.layout = dccScanLayout;
    VkResult created;
    {
        auto pipelineCacheLock = context.LockPipelineCacheForUse();
        created = context.Function<PFN_vkCreateComputePipelines>("vkCreateComputePipelines")(context.device, context.pipelineCache, 1, &scanPipeInfo, nullptr, &dccScanPipeline);
    }
    context.Function<PFN_vkDestroyShaderModule>("vkDestroyShaderModule")(context.device, scanMod, nullptr);
    Graphics::Check(created, "vkCreateComputePipelines recode optimal DCC scan");
    const auto singleMod = Graphics::CreateShaderModule(context, DCC_SINGLE_EXPAND_SPV, sizeof(DCC_SINGLE_EXPAND_SPV), "vkCreateShaderModule recode DCC single expand");
    scanPipeInfo.stage.module = singleMod;
    scanPipeInfo.layout = dccSingleLayout;
    {
        auto pipelineCacheLock = context.LockPipelineCacheForUse();
        created = context.Function<PFN_vkCreateComputePipelines>("vkCreateComputePipelines")(context.device, context.pipelineCache, 1, &scanPipeInfo, nullptr, &dccSinglePipeline);
    }
    context.Function<PFN_vkDestroyShaderModule>("vkDestroyShaderModule")(context.device, singleMod, nullptr);
    Graphics::Check(created, "vkCreateComputePipelines recode DCC single expand");
    dccOptVert = Graphics::CreateShaderModule(context, DCC_COLOR_CLEAR_VERT_SPV, sizeof(DCC_COLOR_CLEAR_VERT_SPV), "vkCreateShaderModule recode optimal DCC vert");
    dccOptFrags[0] = Graphics::CreateShaderModule(context, DCC_COLOR_CLEAR_FLOAT_FRAG_SPV, sizeof(DCC_COLOR_CLEAR_FLOAT_FRAG_SPV), "vkCreateShaderModule recode optimal DCC float frag");
    dccOptFrags[1] = Graphics::CreateShaderModule(context, DCC_COLOR_CLEAR_UINT_FRAG_SPV, sizeof(DCC_COLOR_CLEAR_UINT_FRAG_SPV), "vkCreateShaderModule recode optimal DCC uint frag");
    dccOptFrags[2] = Graphics::CreateShaderModule(context, DCC_COLOR_CLEAR_SINT_FRAG_SPV, sizeof(DCC_COLOR_CLEAR_SINT_FRAG_SPV), "vkCreateShaderModule recode optimal DCC sint frag");
    cmaskOptVert = Graphics::CreateShaderModule(context, CMASK_COLOR_CLEAR_VERT_SPV, sizeof(CMASK_COLOR_CLEAR_VERT_SPV), "vkCreateShaderModule recode optimal CMASK vert");
    cmaskOptFrags[0] = Graphics::CreateShaderModule(context, CMASK_COLOR_CLEAR_FLOAT_FRAG_SPV, sizeof(CMASK_COLOR_CLEAR_FLOAT_FRAG_SPV), "vkCreateShaderModule recode optimal CMASK float frag");
    cmaskOptFrags[1] = Graphics::CreateShaderModule(context, CMASK_COLOR_CLEAR_UINT_FRAG_SPV, sizeof(CMASK_COLOR_CLEAR_UINT_FRAG_SPV), "vkCreateShaderModule recode optimal CMASK uint frag");
    cmaskOptFrags[2] = Graphics::CreateShaderModule(context, CMASK_COLOR_CLEAR_SINT_FRAG_SPV, sizeof(CMASK_COLOR_CLEAR_SINT_FRAG_SPV), "vkCreateShaderModule recode optimal CMASK sint frag");
}

VkPipeline MetadataClears::createOptimalGraphicsPipeline(VkRenderPass renderPass, VkPipelineLayout layout, VkShaderModule vert, VkShaderModule frag, std::uint32_t samples) {
    std::array<VkPipelineShaderStageCreateInfo, 2> stages{};
    stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    stages[0].module = vert;
    stages[0].pName = "main";
    stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    stages[1].module = frag;
    stages[1].pName = "main";
    VkPipelineVertexInputStateCreateInfo vertexInput{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo assembly{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    assembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkPipelineViewportStateCreateInfo viewport{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    viewport.viewportCount = 1;
    viewport.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo rasterization{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rasterization.polygonMode = VK_POLYGON_MODE_FILL;
    rasterization.cullMode = VK_CULL_MODE_NONE;
    rasterization.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
    rasterization.lineWidth = 1.0f;
    VkPipelineMultisampleStateCreateInfo multisample{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    multisample.rasterizationSamples = samples == 2u ? VK_SAMPLE_COUNT_2_BIT : samples == 4u ? VK_SAMPLE_COUNT_4_BIT : samples == 8u ? VK_SAMPLE_COUNT_8_BIT : VK_SAMPLE_COUNT_1_BIT;
    VkPipelineDepthStencilStateCreateInfo depthStencil{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    VkPipelineColorBlendAttachmentState blendAttachment{};
    blendAttachment.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
    VkPipelineColorBlendStateCreateInfo colorBlend{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    colorBlend.attachmentCount = 1;
    colorBlend.pAttachments = &blendAttachment;
    VkPipelineDynamicStateCreateInfo dynamic{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    dynamic.dynamicStateCount = static_cast<std::uint32_t>(OptimalDynamicStates.size());
    dynamic.pDynamicStates = OptimalDynamicStates.data();
    VkGraphicsPipelineCreateInfo pipelineInfo{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    pipelineInfo.stageCount = static_cast<std::uint32_t>(stages.size());
    pipelineInfo.pStages = stages.data();
    pipelineInfo.pVertexInputState = &vertexInput;
    pipelineInfo.pInputAssemblyState = &assembly;
    pipelineInfo.pViewportState = &viewport;
    pipelineInfo.pRasterizationState = &rasterization;
    pipelineInfo.pMultisampleState = &multisample;
    pipelineInfo.pDepthStencilState = &depthStencil;
    pipelineInfo.pColorBlendState = &colorBlend;
    pipelineInfo.pDynamicState = &dynamic;
    pipelineInfo.layout = layout;
    pipelineInfo.renderPass = renderPass;
    VkPipeline made = VK_NULL_HANDLE;
    VkResult created;
    {
        auto pipelineCacheLock = context.LockPipelineCacheForUse();
        created = context.Function<PFN_vkCreateGraphicsPipelines>("vkCreateGraphicsPipelines")(context.device, context.pipelineCache, 1, &pipelineInfo, nullptr, &made);
    }
    Graphics::Check(created, "vkCreateGraphicsPipelines recode optimal metadata clear");
    return made;
}

}
