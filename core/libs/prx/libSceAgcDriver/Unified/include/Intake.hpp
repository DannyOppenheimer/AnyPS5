#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_INTAKE_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_INTAKE_HPP

#include "prx/libSceAgcDriver/Execution/include/Driver/Queues/Submission.hpp"
#include "prx/libc/include/GuestAllocations.hpp"
#include "prx/libSceAgcDriver/Unified/include/Front.hpp"
#include <cstdint>
#include <memory>
#include <span>
#include <utility>
#include <vector>

typedef struct VkCommandBuffer_T* VkCommandBuffer;

namespace AgcDriver::Graphics {
struct Context;
}

namespace AgcDriver {
class VulkanDevice;
}

namespace AgcDriver::Unified::Intake {

bool Takes();
[[nodiscard]] bool MemoryCollected(std::uint64_t ticket);
void AwaitMemory(std::uint64_t ticket);
[[nodiscard]] bool CollectedFor(std::uint64_t epoch);
Front& Lanes();
void AttachDevice(const std::shared_ptr<VulkanDevice>& device);
std::shared_ptr<DriverDetail::Submission> Copy(const DriverDetail::Submission& submission);
void Submit(const DriverDetail::Submission& submission);
void Submit(DriverDetail::Submission&& submission);

}

#endif
