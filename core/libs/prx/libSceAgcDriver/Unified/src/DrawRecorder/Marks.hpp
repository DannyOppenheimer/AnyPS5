#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_SRC_DRAWRECORDER_MARKS_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_SRC_DRAWRECORDER_MARKS_HPP

#include "prx/libc/include/StoryFrame.hpp"
#include "prx/libSceAgcDriver/Unified/include/KnownBuffers.hpp"
#include "prx/libSceAgcDriver/Unified/include/BuildNotes.hpp"
#include "prx/libSceAgcDriver/Unified/include/CpuCacheProfile.hpp"
#include "prx/libSceAgcDriver/Unified/include/TickClock.hpp"
#include "prx/libSceAgcDriver/Unified/include/CommandEncoder.hpp"
#include "prx/libSceAgcDriver/Unified/include/DrawChain.hpp"
#include "prx/libSceAgcDriver/Unified/include/DrawInputs.hpp"
#include "prx/libSceAgcDriver/Unified/include/DrawPacks.hpp"
#include "prx/libSceAgcDriver/Unified/include/EncodedDraws.hpp"
#include "prx/libSceAgcDriver/Unified/include/DrawRecorder.hpp"
#include "prx/libSceAgcDriver/Unified/include/RecordLoop.hpp"
#include "prx/libSceAgcDriver/Unified/include/GdsMemory.hpp"
#include "prx/libSceAgcDriver/Unified/include/GpuImages.hpp"
#include "prx/libSceAgcDriver/Unified/include/HelperMerges.hpp"
#include "prx/libSceAgcDriver/Unified/include/SpillCheck.hpp"
#include "prx/libSceAgcDriver/Unified/include/ImagePool.hpp"
#include "prx/libSceAgcDriver/Unified/include/KnownReads.hpp"
#include "prx/libSceAgcDriver/Unified/include/LanePlans.hpp"
#include "prx/libSceAgcDriver/Unified/include/RecordPlans.hpp"
#include "prx/libSceAgcDriver/Unified/include/RecordQueue.hpp"
#include "prx/libSceAgcDriver/Unified/include/Waits.hpp"
#include "prx/libSceAgcDriver/Graphics/include/RuntimeSwitches.hpp"
#include "prx/libc/include/GuestAllocations.hpp"
#include "prx/libSceAgcDriver/Unified/include/RouteDefaults.hpp"
#include "prx/libkernel/include/Api.hpp"
#include "prx/libSceAgcDriver/Execution/include/GuestMemory.hpp"
#include "prx/libSceAgcDriver/Execution/include/Pm4.hpp"
#include "prx/libSceAgcDriver/Execution/include/VulkanDevice.hpp"
#include "prx/libSceAgcDriver/Execution/include/WorkerSampler.hpp"
#include "prx/libSceAgcDriver/Execution/include/Driver/Queues/WorkerAffinity.hpp"
#include "prx/libSceAgcDriver/Graphics/include/BdaResources.hpp"
#include "prx/libSceAgcDriver/Graphics/include/DepthSurface.hpp"
#include "prx/libSceAgcDriver/Graphics/include/Draw.hpp"
#include "prx/libSceAgcDriver/Graphics/include/GuestBufferMemory.hpp"
#include "prx/libSceAgcDriver/Graphics/include/Pipeline.hpp"
#include "prx/libSceAgcDriver/Graphics/include/PipelineCache.hpp"
#include "prx/libSceAgcDriver/Graphics/include/PipelineSpecialization.hpp"
#include "prx/libSceAgcDriver/Graphics/include/Recorder.hpp"
#include "prx/libSceAgcDriver/Graphics/include/Resources.hpp"
#include "prx/libSceAgcDriver/Graphics/include/ShaderResources.hpp"
#include "prx/libSceAgcDriver/Graphics/include/Shaders.hpp"
#include "prx/libSceAgcDriver/Graphics/include/Texture.hpp"
#include "prx/libSceAgcDriver/Graphics/include/TextureFormat.hpp"
#include "prx/libSceAgcDriver/Graphics/include/VertexInput.hpp"
#include "prx/libSceAgcDriver/Unified/include/BuildBudget.hpp"
#include "prx/libSceAgcDriver/Unified/include/DepthExpand.hpp"
#include "prx/libSceAgcDriver/Unified/include/DepthRecords.hpp"
#include "prx/libSceAgcDriver/Unified/include/LabelImports.hpp"
#include "prx/libSceAgcDriver/Unified/include/StageCosts.hpp"
#include "prx/libSceAgcDriver/Unified/include/StructKey.hpp"
#include "prx/libSceAgcDriver/Unified/include/ReadLists.hpp"
#include "prx/libSceAgcDriver/Unified/include/DataRing.hpp"
#include "prx/libSceAgcDriver/Unified/include/Downgrades.hpp"
#include "prx/libSceAgcDriver/Unified/include/Events.hpp"
#include "prx/libSceAgcDriver/Unified/include/FaultSites.hpp"
#include "prx/libSceAgcDriver/Unified/include/ImageDetile.hpp"
#include "prx/libSceAgcDriver/Unified/include/IndirectArguments.hpp"
#include "prx/libSceAgcDriver/Unified/include/MemoryCore.hpp"
#include "prx/libSceAgcDriver/Unified/include/MirrorHost.hpp"
#include "prx/libSceAgcDriver/Unified/include/Releases.hpp"
#include "prx/libSceAgcDriver/Unified/include/HtileClears.hpp"
#include "prx/libSceAgcDriver/Unified/include/HostWrites.hpp"
#include "prx/libSceAgcDriver/Unified/include/MetadataClears.hpp"
#include "prx/libSceAgcDriver/Unified/include/ResidencyService.hpp"
#include "prx/libSceAgcDriver/Unified/include/SlotPatch.hpp"
#include "prx/libSceAgcDriver/Unified/include/RouteMemory.hpp"
#include "prx/libSceAgcDriver/Unified/include/ShaderStages.hpp"
#include "prx/libSceAgcDriver/Unified/include/TableChanges.hpp"
#include "prx/libSceAgcDriver/Unified/include/TableMirror.hpp"
#include "prx/libSceAgcDriver/Unified/include/Targets.hpp"
#include "prx/libSceAgcDriver/Unified/include/VulkanHeap.hpp"
#include "RdnaDecoder/RdnaInstructionDecoder.hpp"
#include "ShaderCacheDirectory.hpp"
#include "prx/libSceAgcDriver/Unified/include/VulkanImages.hpp"
#include "prx/libc/include/GuestArena.hpp"
#include "Optimization/ShaderStageInputInfo.hpp"
#include "BdaAbi.hpp"
#include "LoopGuard.hpp"
#include "ShaderDiskCache.hpp"
#include "RuntimeAbi.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <exception>
#include <filesystem>
#include <functional>
#include <future>
#include <iterator>
#include <map>
#include <mutex>
#include <numeric>
#include <optional>
#include <set>
#include <limits>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <thread>

namespace AgcDriver::Graphics {
void WriteCheckpointMarker(const Context& context, VkCommandBuffer commands, std::uint64_t token, std::uint32_t queue);
void WriteNvCheckpointToken(const Context& context, VkCommandBuffer commands, std::uint64_t token, std::uint32_t queue);
}

namespace AgcDriver::Unified::Record {

namespace {

using Graphics::Context;

constexpr std::uint64_t DrawTimingKey = Graphics::Recorder::DrawTimingFlag;
constexpr std::uint64_t DispatchTimingKey = 0x7ec0de04;
constexpr std::uint32_t RefusedIndirectDispatchGroups = 1u << 24u;

bool writesFaultTokens() {
    static const bool writes = std::getenv("APS5_GPU_CHECKPOINTS") != nullptr;
    return writes;
}

thread_local std::string knownPaths;

struct HangMarks {
    static constexpr std::uint32_t Slots = 1u << 16u;
    static constexpr std::uint32_t Snapshots = 256u;
    static constexpr std::uint32_t Inputs = 12u;
    static constexpr std::uint32_t InputBytes = 64u;
    struct Snapshot {
        std::array<std::uint64_t, Inputs> addresses{};
        std::array<std::uint32_t, Inputs> sizes{};
        std::array<std::array<std::byte, InputBytes>, Inputs> guest{};
        std::array<std::uint32_t, Inputs> writtenPieces{};
        std::array<std::uint64_t, Inputs> writtenSerial{};
        std::array<std::uint32_t, Inputs> pageState{};
        std::uint64_t completed = 0;
        std::string known;
    };
    std::mutex mutex;
    std::shared_ptr<Graphics::Buffer> buffer;
    std::shared_ptr<Graphics::Buffer> mirrorCopies;
    std::array<std::pair<std::uint64_t, std::uint64_t>, Slots> programs{};
    std::array<std::uint64_t, Slots> batches{};
    std::array<Snapshot, Snapshots> snapshots{};
    std::uint64_t detileRecords = 0;
    std::uint64_t detilePixels = 0;
    std::uint64_t detileAddress = 0;
    std::string detileKey;
    std::uint32_t next = 0;
};

std::string hangInputs(HangMarks& marks, std::uint32_t sequence) {
    const auto slot = sequence % HangMarks::Snapshots;
    const auto& snapshot = marks.snapshots[slot];
    std::string line = " | known buffers:" + snapshot.known;
    marks.mirrorCopies->Invalidate();
    const auto* mirror = marks.mirrorCopies->Bytes().data() + static_cast<std::size_t>(slot) * HangMarks::Inputs * HangMarks::InputBytes;
    char text[128];
    std::string history = "\n";
    for (std::uint32_t input = 0; input < HangMarks::Inputs; ++input) {
        if (snapshot.sizes[input] == 0u) continue;
        history += Downgrades::WatchHistory(snapshot.addresses[input], snapshot.sizes[input]);
        std::snprintf(text, sizeof(text), "\n | 0x%llx page %u, %u pieces, serial %llu/%llu guest", static_cast<unsigned long long>(snapshot.addresses[input]), snapshot.pageState[input], snapshot.writtenPieces[input], static_cast<unsigned long long>(snapshot.writtenSerial[input]), static_cast<unsigned long long>(snapshot.completed));
        line += text;
        for (std::uint32_t at = 0; at + 8u <= snapshot.sizes[input]; at += 8u) {
            std::uint64_t value = 0;
            std::memcpy(&value, snapshot.guest[input].data() + at, sizeof(value));
            std::snprintf(text, sizeof(text), " %llx", static_cast<unsigned long long>(value));
            line += text;
        }
        line += " mirror";
        for (std::uint32_t at = 0; at + 8u <= snapshot.sizes[input]; at += 8u) {
            std::uint64_t value = 0;
            std::memcpy(&value, mirror + input * HangMarks::InputBytes + at, sizeof(value));
            std::snprintf(text, sizeof(text), " %llx", static_cast<unsigned long long>(value));
            line += text;
        }
    }
    return line + history;
}

HangMarks& hangMarks() {
    static auto& marks = *new HangMarks();
    return marks;
}

void watchHangMarks() {
    auto& marks = hangMarks();
    std::uint32_t shown = 0;
    std::uint32_t still = 0;
    for (;;) {
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
        std::uint32_t seen = 0;
        std::pair<std::uint64_t, std::uint64_t> program{};
        std::string inputs;
        {
            std::lock_guard lock(marks.mutex);
            if (marks.buffer == nullptr) continue;
            marks.buffer->Invalidate();
            std::memcpy(&seen, marks.buffer->Bytes().data(), sizeof(seen));
            program = marks.programs[seen % HangMarks::Slots];
            if (seen == shown && still == 3u) inputs = hangInputs(marks, seen);
        }
        if (seen == shown) {
            if (++still == 4u) {
                std::uint32_t finished = 0;
                std::uint32_t phase = 0;
                std::uint64_t batch = 0;
                const auto completed = MemoryCore::Get().CompletedSerial();
                {
                    std::lock_guard lock(marks.mutex);
                    batch = marks.batches[seen % HangMarks::Slots];
                    std::memcpy(&finished, marks.buffer->Bytes().data() + 4, sizeof(finished));
                    std::memcpy(&phase, marks.buffer->Bytes().data() + 8, sizeof(phase));
                }
                static constexpr std::array<const char*, 10> phases{"none", "before the store flush", "before the owned uploads", "after the stores following a dispatch", "at the next item's start (before its write-backs and hand-overs)", "after the next item's write-backs for readers", "after the next item's hand-overs for writers", "before a detile batch of new records", "after a detile batch of new records", "after the owned uploads before a detile batch"};
                std::uint64_t detileRecords = 0;
                std::uint64_t detilePixels = 0;
                std::uint64_t detileAddress = 0;
                std::string detileKey;
                {
                    std::lock_guard lock(marks.mutex);
                    detileRecords = marks.detileRecords;
                    detilePixels = marks.detilePixels;
                    detileAddress = marks.detileAddress;
                    detileKey = marks.detileKey;
                }
                std::fprintf(stderr, "[recode-hang-mark] batch %llu, GPU completed through batch %llu (%s); last detile batch: %llu records, %llu pixels, first at 0x%llx%s\n", static_cast<unsigned long long>(batch), static_cast<unsigned long long>(completed), completed >= batch ? "that batch finished: the GPU waits at a later batch's start" : "that batch did not finish: the stall is inside it", static_cast<unsigned long long>(detileRecords), static_cast<unsigned long long>(detilePixels), static_cast<unsigned long long>(detileAddress), detileKey.c_str());
                std::fprintf(stderr, "[recode-hang-mark] the GPU has not passed dispatch %u for 1 s (%s; last phase mark: item %u %s): program %016llx, %llu groups%s\n", seen, finished == seen ? "that dispatch finished, the stall is in later work" : "that dispatch did not finish", phase >> 4u, phases[std::min<std::uint32_t>(phase & 15u, 9u)], static_cast<unsigned long long>(program.first), static_cast<unsigned long long>(program.second), inputs.c_str());
                std::fflush(stderr);
            }
            continue;
        }
        shown = seen;
        still = 0;
    }
}

bool hangMarking() {
    static const bool marking = std::getenv("APS5_RECODE_HANG_MARKS") != nullptr;
    return marking;
}

struct BatchWork {
    std::string item;
    const std::byte* arguments = nullptr;
    std::shared_ptr<const void> keep;
};

struct OpenBatch {
    TickClock::time_point opened;
    std::vector<BatchWork> work;
    bool shown = false;
};

bool watchesBatchPrograms() {
    static const bool watching = std::getenv("APS5_RECODE_HANG_PROGRAMS") != nullptr || std::getenv("APS5_RECODE_HANG_EXIT") != nullptr;
    return watching;
}

void markHangPhase(const Context& context, Graphics::Recorder& recorder, std::uint32_t phase) {
    if (!hangMarking()) return;
    auto& marks = hangMarks();
    std::uint32_t value = 0;
    std::shared_ptr<Graphics::Buffer> buffer;
    {
        std::lock_guard lock(marks.mutex);
        value = (marks.next << 4u) | phase;
        buffer = marks.buffer;
    }
    if (buffer == nullptr) return;
    const auto commands = recorder.Commands();
    Graphics::RecordMemoryBarrier(context, commands, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
    context.Function<PFN_vkCmdFillBuffer>("vkCmdFillBuffer")(commands, buffer->Handle(), 8, 4, value);
}

void markHang(const Context& context, Graphics::Recorder& recorder, VkCommandBuffer commands, std::uint64_t hash, std::uint64_t groups, const Resolve::ResolvedDraw& work) {
    static const bool marking = std::getenv("APS5_RECODE_HANG_MARKS") != nullptr;
    if (!marking) return;
    auto& marks = hangMarks();
    std::uint32_t sequence = 0;
    std::vector<std::pair<std::uint32_t, DeviceSpan>> copies;
    {
        std::lock_guard lock(marks.mutex);
        if (marks.buffer == nullptr) {
            marks.buffer = std::make_shared<Graphics::Buffer>(context, 256u, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
            std::memset(marks.buffer->Bytes().data(), 0, 256u);
            const auto snapshotBytes = static_cast<std::size_t>(HangMarks::Snapshots) * HangMarks::Inputs * HangMarks::InputBytes;
            marks.mirrorCopies = std::make_shared<Graphics::Buffer>(context, snapshotBytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
            std::memset(marks.mirrorCopies->Bytes().data(), 0, snapshotBytes);
            std::thread(watchHangMarks).detach();
        }
        sequence = ++marks.next;
        marks.programs[sequence % HangMarks::Slots] = {hash, groups};
        marks.batches[sequence % HangMarks::Slots] = recorder.OpenBatchSerial();
        auto& snapshot = marks.snapshots[sequence % HangMarks::Snapshots];
        snapshot = {};
        snapshot.known = std::move(knownPaths);
        knownPaths.clear();
        std::uint32_t input = 0;
        for (std::size_t index = 0; index < work.uses.size() && index < work.imageBegin && input < HangMarks::Inputs; ++index) {
            const auto& use = work.uses[index];
            if (use.write || use.size == 0u) continue;
            const auto shown = std::min<std::uint64_t>(use.size, HangMarks::InputBytes);
            snapshot.addresses[input] = use.address;
            snapshot.sizes[input] = static_cast<std::uint32_t>(shown);
            auto& core = MemoryCore::Get();
            const auto pieces = core.Written().In(use.address, use.size);
            snapshot.writtenPieces[input] = static_cast<std::uint32_t>(pieces.size());
            for (const auto& piece : pieces) snapshot.writtenSerial[input] = std::max(snapshot.writtenSerial[input], piece.serial);
            snapshot.pageState[input] = static_cast<std::uint32_t>(core.Pages().StateOf(use.address & ~(PageBytes - 1u)));
            snapshot.completed = recorder.CompletedThrough();
            if (Protector::Readable(use.address) && Protector::Readable(use.address + shown - 1u)) std::memcpy(snapshot.guest[input].data(), reinterpret_cast<const void*>(static_cast<std::uintptr_t>(use.address)), static_cast<std::size_t>(shown));
            if (const auto span = ResidencyService::Get().MirrorSpan(use.address, shown); span && span->handle != 0u) copies.emplace_back(input, *span);
            ++input;
        }
    }
    recorder.Keep(marks.buffer);
    recorder.Keep(marks.mirrorCopies);
    const auto slot = sequence % HangMarks::Snapshots;
    const auto copy = context.Function<PFN_vkCmdCopyBuffer>("vkCmdCopyBuffer");
    for (const auto& [input, span] : copies) {
        const VkBufferCopy region{span.offset, (static_cast<VkDeviceSize>(slot) * HangMarks::Inputs + input) * HangMarks::InputBytes, std::min<VkDeviceSize>(span.bytes, HangMarks::InputBytes)};
        copy(commands, reinterpret_cast<VkBuffer>(static_cast<std::uintptr_t>(span.handle)), marks.mirrorCopies->Handle(), 1, &region);
    }
    context.Function<PFN_vkCmdFillBuffer>("vkCmdFillBuffer")(commands, marks.buffer->Handle(), 0, 4, sequence);
}

void noteFaultToken(const Context& context, Graphics::Recorder& recorder, VkCommandBuffer commands, std::span<const Resolve::ResolvedStage> stages, FaultStage stage, const char* kind, std::uint32_t count, std::uint32_t instances) {
    try {
        if (!writesFaultTokens()) return;
        auto& ring = FaultTokenRing::Instance();
        const auto token = ring.Claim();
        FaultTokenEntry entry;
        std::uint64_t hashes[2] = {};
        std::uint64_t address = 0;
        std::uint64_t variant = 0;
        for (const auto& one : stages) {
            if (one.program.result == nullptr) continue;
            const auto hash = Downgrades::ProgramHash(one.program.codeAddress) >> 32u;
            const bool fragment = one.program.stage == ShaderRecompiler::ShaderStage::Fragment;
            hashes[fragment ? 1 : 0] = hash;
            if (variant == 0 || fragment) {
                variant = one.program.result->variantId;
                address = one.program.codeAddress;
            }
        }
        entry.submitSerial = recorder.OpenSerial();
        entry.programAddress = address;
        entry.variantId = variant;
        entry.stage = static_cast<std::uint32_t>(stage);
        entry.queue = 0;
        entry.recorderId = recorder.Id();
        FaultSites::WriteLabel(entry.desc, kind, static_cast<std::uint32_t>(hashes[0]), static_cast<std::uint32_t>(hashes[1]), count, instances);
        recorder.NoteFaultToken(token);
        if (!ring.Publish(token, entry)) return;
        if (!recorder.RenderPassOpen()) Graphics::WriteCheckpointMarker(context, commands, token, 0);
        Graphics::WriteNvCheckpointToken(context, commands, token, 0);
    } catch (...) {
    }
}

}

}

#endif
