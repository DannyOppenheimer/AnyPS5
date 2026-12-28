#pragma once

#include "prx/libSceAgcDriver/Graphics/include/Context.hpp"

namespace AgcDriver::Unified {

constexpr VkPipelineStageFlags ShaderStages(bool tessellation, bool geometry, bool mesh) {
    VkPipelineStageFlags stages = VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
    if (tessellation) stages |= VK_PIPELINE_STAGE_TESSELLATION_CONTROL_SHADER_BIT | VK_PIPELINE_STAGE_TESSELLATION_EVALUATION_SHADER_BIT;
    if (geometry) stages |= VK_PIPELINE_STAGE_GEOMETRY_SHADER_BIT;
    if (mesh) stages |= VK_PIPELINE_STAGE_MESH_SHADER_BIT_EXT;
    return stages;
}

inline VkPipelineStageFlags GuestShaderStages(const Graphics::Context& context) {
    return ShaderStages(context.tessellationShader, context.geometryShader, context.meshShader);
}

inline VkPipelineStageFlags2 GuestShaderStages2(const Graphics::Context& context) {
    return static_cast<VkPipelineStageFlags2>(GuestShaderStages(context));
}

}
