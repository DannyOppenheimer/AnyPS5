#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_SRC_RESIDENCYSERVICE_SHARED_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_SRC_RESIDENCYSERVICE_SHARED_HPP

#include "prx/libSceAgcDriver/Unified/include/ResidencyService.hpp"
#include "prx/libSceAgcDriver/Unified/include/CpuCacheProfile.hpp"
#include "prx/libSceAgcDriver/Unified/include/MemoryCore.hpp"
#include "prx/libSceAgcDriver/Unified/include/Downgrades.hpp"
#include "prx/libSceAgcDriver/Unified/include/RecordLoop.hpp"
#include "prx/libSceAgcDriver/Unified/include/RouteDefaults.hpp"
#include "prx/libSceAgcDriver/Execution/include/GuestMemory.hpp"
#include "prx/libSceAgcDriver/Graphics/include/Recorder.hpp"
#include "prx/libSceAgcDriver/Graphics/include/Resources.hpp"
#include "BdaAbi.hpp"
#include <algorithm>
#include <array>
#include <bit>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <limits>
#include <stdexcept>
#include <string>

namespace AgcDriver::Unified {

namespace {

constexpr VkAccessFlags ResidentAccess = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_UNIFORM_READ_BIT | VK_ACCESS_INDEX_READ_BIT | VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT | VK_ACCESS_INDIRECT_COMMAND_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
constexpr VkAccessFlags ResidentWrites = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
constexpr VkPipelineStageFlags ResidentStages = VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT | VK_PIPELINE_STAGE_VERTEX_INPUT_BIT | VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT;

VkBuffer bufferOf(std::uint64_t handle) {
    return reinterpret_cast<VkBuffer>(static_cast<std::uintptr_t>(handle));
}

namespace Abi = ShaderRecompiler::BdaAbi;

constexpr unsigned UseGranuleShift = 21;

}

struct ResidencyService::BindLock {
    enum class Work { Prepare, Submit };
    std::unique_lock<Loop::RecordMutexType> recorder{Loop::RecordMutex(), std::defer_lock};
    std::unique_lock<SrwMutex> residency;

    BindLock(ResidencyService& service, Work work) : residency(service.mutex) {
        if (!service.context || (work == Work::Prepare && service.batchedBinds)) return;
        if (service.context->sparseQueue != VK_NULL_HANDLE && service.context->sparseQueueMutex != nullptr) return;
        if (GuestMemory::GpuMutex().HeldByThisThread() || Loop::RecordMutex().HeldByThisThread()) return;
        if (recorder.try_lock()) return;
        residency.unlock();
        recorder.lock();
        residency.lock();
    }
};

}

#endif
