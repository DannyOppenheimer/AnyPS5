#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_ROUTEMEMORY_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_ROUTEMEMORY_HPP

#include "prx/libSceAgcDriver/Execution/include/Driver/Queues/Submission.hpp"
#include "prx/libc/include/GuestAllocations.hpp"
#include "prx/libSceAgcDriver/Unified/include/Ranges.hpp"
#include <atomic>
#include <cstddef>
#include <functional>
#include <string>
#include <cstdint>
#include <memory>
#include <optional>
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

namespace AgcDriver::Unified {
struct VertexPageHashes;
}

namespace AgcDriver::Unified::RouteMemory {

struct Totals {
    std::atomic<std::uint64_t> registrations{0};
    std::atomic<std::uint64_t> registeredBytes{0};
    std::atomic<std::uint64_t> outsideArena{0};
    std::atomic<std::uint64_t> accesses{0};
    std::atomic<std::uint64_t> unknownAccesses{0};
    std::atomic<std::uint64_t> consumes{0};
    std::atomic<std::uint64_t> consumesSkipped{0};
    std::atomic<std::uint64_t> consumesCovered{0};
    std::atomic<std::uint64_t> consumesAhead{0};
    std::atomic<std::uint64_t> ranges{0};
    std::atomic<std::uint64_t> dirtyBytes{0};
    std::atomic<std::uint64_t> consumeNanoseconds{0};
    std::atomic<std::uint64_t> maxConsumeNanoseconds{0};
    std::atomic<std::uint64_t> ownedServes{0};
    std::atomic<std::uint64_t> ownedWalks{0};
    std::atomic<std::uint64_t> ownedKept{0};
    std::atomic<std::uint64_t> ownedWalkNanoseconds{0};
    std::atomic<std::uint64_t> ownedRecords{0};
    std::atomic<std::uint64_t> ownedRecordNanoseconds{0};
    std::atomic<std::uint64_t> frames{0};
};

struct OwnedSpan {
    std::uint64_t handle = 0;
    std::uint64_t address = 0;
    std::uint64_t origin = 0;
};

using GuestRanges = std::span<const std::pair<std::uint64_t, std::uint64_t>>;

bool Active();
bool DrawScope();
bool Installed();
bool Refused();
Totals& Counts();
void RegisterUses(std::span<const GuestUse> uses);
[[nodiscard]] bool SleepsUnread();
void WakeFor(std::uint64_t address, std::uint64_t bytes);
void RegisterMapping(const GuestAllocations::Mapped& ranges);
void NoteMappingChanged(std::uint64_t address, std::uint64_t bytes);
void DrainMappingChanges();
void RegisterAccess(GuestRanges reads, GuestRanges writes, bool unknown);
bool ServesOwned();
bool FindServed(std::uint64_t address, std::uint64_t size, OwnedSpan* span);
bool ServeOwned(const Graphics::Context& context, std::uint64_t address, std::uint64_t size, OwnedSpan* span);
[[nodiscard]] std::vector<std::pair<std::uint64_t, std::uint64_t>> OwnedServedSince(std::uint64_t frame);
void ServeFaultPages(std::span<const std::uint64_t> pages);
void LandGpuWrites(GuestRanges ranges, std::span<const std::uint64_t> serials = {});
bool ResidentDrawInputs();
void NoteDriverStore(std::uint64_t address, std::uint64_t bytes);
void NoteGpuWrites(GuestRanges ranges);
bool UploadsPending();
bool UploadsPendingBeside(GuestRanges ranges);
void StartGpuContent(std::span<const std::pair<std::uint64_t, std::uint64_t>> spans);
[[nodiscard]] bool TakeCpuWritesIn(std::uint64_t address, std::uint64_t bytes);
bool PublishesInFlight();
[[nodiscard]] bool PublishesSettled();
[[nodiscard]] bool PublishesCovered();
void AwaitPublishes();
void AwaitPublishesOver(GuestRanges ranges);
bool UploadsPendingNow();
[[nodiscard]] bool UploadsAnnounced();
bool UploadsPendingNowOverlappingRanges(GuestRanges ranges, const std::function<bool(std::uint64_t, std::uint64_t)>& extra = {}, std::uint64_t* probes = nullptr);
void ConsumeNow();
void ConsumeInSlices();
std::size_t ConsumeIn(std::span<const std::pair<std::uint64_t, std::uint64_t>> spans, VertexPageHashes* vertex = nullptr, std::uint64_t busyFloor = 0u);
[[nodiscard]] std::optional<std::size_t> TryConsumeIn(std::span<const std::pair<std::uint64_t, std::uint64_t>> spans, std::uint64_t busyFloor = 0u);
std::size_t RecordUploads(VkCommandBuffer commands, std::vector<std::shared_ptr<void>>& kept);
std::size_t RecordPendingUploads(VkCommandBuffer commands, std::vector<std::shared_ptr<void>>& kept);
void AdvanceFrame();
std::string WriteAuditLine();

}

#endif
