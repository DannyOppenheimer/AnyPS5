#include "prx/libSceAgcDriver/Unified/include/ShaderStages.hpp"
#include <cstdio>

using namespace AgcDriver::Unified;

namespace {

int failures = 0;

void Expect(bool condition, const char* what) {
    if (condition) return;
    std::fprintf(stderr, "FAIL: %s\n", what);
    ++failures;
}

constexpr VkPipelineStageFlags AlwaysThere = VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
constexpr VkPipelineStageFlags Tessellation = VK_PIPELINE_STAGE_TESSELLATION_CONTROL_SHADER_BIT | VK_PIPELINE_STAGE_TESSELLATION_EVALUATION_SHADER_BIT;

void testEveryStageADeviceRunsIsNamed() {
    Expect(ShaderStages(true, false, false) == (AlwaysThere | Tessellation), "a barrier leaves out a tessellation stage");
    Expect(ShaderStages(false, true, false) == (AlwaysThere | VK_PIPELINE_STAGE_GEOMETRY_SHADER_BIT), "a barrier leaves out the geometry stage");
    Expect(ShaderStages(false, false, true) == (AlwaysThere | VK_PIPELINE_STAGE_MESH_SHADER_BIT_EXT), "a barrier leaves out the mesh stage");
    Expect(ShaderStages(true, true, true) == (AlwaysThere | Tessellation | VK_PIPELINE_STAGE_GEOMETRY_SHADER_BIT | VK_PIPELINE_STAGE_MESH_SHADER_BIT_EXT), "a barrier leaves out a stage when a device has them all");
}

void testAStageWithoutItsFeatureIsNotNamed() {
    Expect(ShaderStages(false, false, false) == AlwaysThere, "a barrier names a stage the device does not have");
}

void testBothFormsOfAMaskNameTheSameStages() {
    Expect((ShaderStages(true, true, true) & VK_PIPELINE_STAGE_2_TESSELLATION_EVALUATION_SHADER_BIT) != 0u, "the tessellation bit differs between the two forms");
    Expect((ShaderStages(true, true, true) & VK_PIPELINE_STAGE_2_MESH_SHADER_BIT_EXT) != 0u, "the mesh bit differs between the two forms");
    Expect((ShaderStages(true, true, true) & VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT) != 0u, "the compute bit differs between the two forms");
}

}

int main() {
    testEveryStageADeviceRunsIsNamed();
    testAStageWithoutItsFeatureIsNotNamed();
    testBothFormsOfAMaskNameTheSameStages();
    if (failures != 0) return 1;
    std::printf("shader stage tests passed\n");
    return 0;
}
