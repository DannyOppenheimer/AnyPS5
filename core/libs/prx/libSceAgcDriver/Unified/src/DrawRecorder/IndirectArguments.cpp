#include "prx/libSceAgcDriver/Unified/src/DrawRecorder/Recorder.hpp"

namespace AgcDriver::Unified::Record {

namespace {

inline bool DrawRecorder::prepatchPagesSafe(std::uint64_t address, std::uint64_t bytes) {
    if (bytes == 0u) return false;
    const auto& pages = MemoryCore::Get().Pages();
    const std::array<std::pair<std::uint64_t, std::uint64_t>, 1> span{{{address, bytes}}};
    if (!pages.NoDirtyIn(span, 32768u)) return false;
    const auto first = address & ~(PageBytes - 1u);
    const auto end = address + bytes;
    for (auto page = first; page < end; page += PageBytes) {
        const auto state = pages.StateOf(page);
        if (state == PageState::CpuDirty || state == PageState::Reserved) return false;
    }
    return true;
}

inline bool DrawRecorder::NeedsIndirectPrepatch(const Context& context, const Resolve::ResolvedDraw& draw, const Pm4::DrawParameters& parameters) {
    if (context.recorder == nullptr || !parameters.indirect || draw.state == nullptr || draw.state->stages.mesh.has_value()) return false;
    const auto& args = *parameters.indirect;
    const auto rangeBytes = args.RangeBytes();
    if (args.countIndirect || rangeBytes == 0u || !PatchableArguments(args)) return false;
    using Rule = Pm4::DrawParameters::IndirectDraw::Rule;
    const bool rewritten = args.vertexRule == Rule::Constant || args.instanceRule == Rule::Constant;
    if (!rewritten) return false;
    if (!prepatchPagesSafe(args.arguments, rangeBytes)) return false;
    if (context.recorder->QueuedStoreOverlaps(args.arguments, static_cast<std::size_t>(rangeBytes)) || context.recorder->QueuedKeyStoreOverlaps(args.arguments, static_cast<std::size_t>(rangeBytes))) return false;
    if (auto* table = Resolve::Surfaces(); table != nullptr && !table->StaleOverlapping(args.arguments, rangeBytes).empty()) return false;
    std::lock_guard lock(mutex);
    if (!pendingGhosts.empty()) {
        const std::pair<std::uint64_t, std::uint64_t> range{args.arguments, rangeBytes};
        if (pendingGhostsOverlap(std::span(&range, 1))) return false;
    }
    const auto serial = context.recorder->OpenBatchSerial();
    const PrepatchedArgumentKey key{draw.operation.queue, draw.operation.submission, draw.operation.packetOffset};
    if (const auto found = prepatchedArguments.find(key); found != prepatchedArguments.end() && found->second.serial == serial) return false;
    return true;
}

inline void DrawRecorder::PrepatchIndirectArguments(const Context& context, std::span<const IndirectPrepatchItem> items) {
    if (context.recorder == nullptr || items.empty()) return;
    std::lock_guard lock(mutex);
    std::string attachReason;
    if (!attach(context, attachReason) || ring == nullptr || !space.has_value() || ringAddress == 0u) return;
    auto* recorder = context.recorder;
    const auto commands = recorder->Commands();
    if (RouteMemory::UploadsPending()) {
        std::vector<std::shared_ptr<void>> kept;
        if (RouteMemory::RecordUploads(commands, kept) != 0u) totals.residencyLands++;
        for (auto& object : kept) recorder->Keep(std::move(object));
    }
    const auto serial = recorder->OpenBatchSerial();
    const auto completed = recorder->CompletedThrough();
    if (prepatchedSerial != serial) {
        prepatchedArguments.clear();
        prepatchedSerial = serial;
    }
    bool anyPatched = false;
    using Rule = Pm4::DrawParameters::IndirectDraw::Rule;
    auto& gpuBatch = gpuBatchScratch;
    gpuBatch.clear();
    auto* surfaceTable = Resolve::Surfaces();
    for (const auto& item : items) {
        if (item.draw == nullptr || item.parameters == nullptr || !item.parameters->indirect.has_value() || item.draw->state == nullptr || item.draw->state->stages.mesh.has_value()) continue;
        const auto& args = *item.parameters->indirect;
        const auto bytes = static_cast<std::size_t>(args.RangeBytes());
        if (bytes == 0u || args.countIndirect || !PatchableArguments(args)) continue;
        const bool rewritten = args.vertexRule == Rule::Constant || args.instanceRule == Rule::Constant;
        if (!rewritten) continue;
        if (!prepatchPagesSafe(args.arguments, bytes)) continue;
        if (recorder->QueuedStoreOverlaps(args.arguments, bytes) || recorder->QueuedKeyStoreOverlaps(args.arguments, bytes)) continue;
        if (surfaceTable != nullptr && !surfaceTable->StaleOverlapping(args.arguments, bytes).empty()) continue;
        if (!pendingGhosts.empty()) {
            const std::pair<std::uint64_t, std::uint64_t> range{args.arguments, bytes};
            if (pendingGhostsOverlap(std::span(&range, 1))) continue;
        }
        const PrepatchedArgumentKey key{item.draw->operation.queue, item.draw->operation.submission, item.draw->operation.packetOffset};
        if (const auto found = prepatchedArguments.find(key); found != prepatchedArguments.end() && found->second.serial == serial) continue;
        if (!mirrorPart("args")) continue;
        const auto argumentInput = mirrorInput(args.arguments, bytes);
        if (!argumentInput) continue;
        const bool needsGpuPatch = rewritten && !args.countIndirect && ringAddress != 0u && PatchableArguments(args);
        const auto mirrored = needsGpuPatch ? ResidencyService::Get().MirrorSpan(args.arguments, bytes) : std::nullopt;
        const VkDeviceAddress sourceDevice = mirrored.has_value() && mirrored->handle == reinterpret_cast<std::uintptr_t>(argumentInput->buffer) && mirrored->offset == argumentInput->offset ? mirrored->address : 0u;
        if (!(rewritten || sourceDevice != 0u)) continue;
        const auto placed = space->Allocate(bytes, serial, completed);
        if (!placed.has_value()) break;
        const std::uint32_t maxWork = 0xffffffffu;
        const Graphics::Recorder::DrawArgumentRules rules{args.count, args.stride / 4u, args.recordBytes / 4u, maxWork, args.vertexRule == Rule::Constant ? 1u : 0u, args.VertexDwordOffset() / 4u, args.vertexConstant, (args.instanceRule == Rule::Constant ? 1u : 0u) | 0u, args.InstanceDwordOffset() / 4u, args.instanceConstant};
        if (sourceDevice != 0u) {
            gpuBatch.push_back({sourceDevice, ringAddress + *placed, rules, 0u, 0u});
        } else {
            PatchIndirectArguments(context, commands, args, argumentInput->buffer, argumentInput->offset, ring->Handle(), *placed);
        }
        recorder->NotePendingRead(args.arguments, bytes, Graphics::Recorder::ReadKind::Indirect);
        prepatchedArguments.insert_or_assign(key, PrepatchedArgument{*placed, bytes, serial});
        totals.patchedArguments++;
        anyPatched = true;
    }
    if (!gpuBatch.empty()) {
        std::optional<std::uint64_t> batchPlaced;
        if (gpuBatch.size() > 1u) {
            const auto batchBytes = std::as_bytes(std::span(gpuBatch));
            batchPlaced = ringWrite(batchBytes, serial, completed);
        }
        Graphics::RecordMemoryBarrier(context, commands, GuestShaderStages(context) | VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_HOST_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_HOST_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
        bool dispatchedBatch = false;
        if (batchPlaced.has_value()) {
            dispatchedBatch = recorder->RecordDrawArgumentsBatch(commands, ringAddress + *batchPlaced, static_cast<std::uint32_t>(gpuBatch.size()), false);
        }
        if (dispatchedBatch) {
        } else {
            for (const auto& entry : gpuBatch) {
                static_cast<void>(recorder->RecordDrawArguments(commands, entry.source, entry.arguments, entry.rules, false));
            }
        }
    }
    if (anyPatched) Graphics::RecordMemoryBarrier(context, commands, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT, VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_INDIRECT_COMMAND_READ_BIT);
}

inline void DrawRecorder::readIndirectGroups(const Context& context, Graphics::Recorder& recorder, VkCommandBuffer commands, VkBuffer arguments, VkDeviceSize offset, std::uint64_t codeAddress) {
    constexpr std::uint32_t Slots = 4096;
    constexpr VkDeviceSize SlotBytes = 16;
    if (captureManifest == nullptr || !Downgrades::Active()) return;
    if (groupReads == nullptr) groupReads = std::make_shared<Graphics::Buffer>(context, Slots * SlotBytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
    const auto slot = nextGroupRead++ % Slots;
    Graphics::RecordMemoryBarrier(context, commands, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
    const VkBufferCopy region{offset, slot * SlotBytes, 3u * sizeof(std::uint32_t)};
    context.Function<PFN_vkCmdCopyBuffer>("vkCmdCopyBuffer")(commands, arguments, groupReads->Handle(), 1, &region);
    Graphics::RecordMemoryBarrier(context, commands, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT);
    recorder.Keep(groupReads);
    const auto capturedOp = captureManifest != nullptr && captureOp < frameCapture().ops ? static_cast<std::int64_t>(captureOp) : std::int64_t{-1};
    recorder.OnComplete([buffer = groupReads, slot, codeAddress, capturedOp] {
        std::uint32_t counts[3] = {};
        std::memcpy(counts, buffer->Bytes().data() + slot * SlotBytes, sizeof(counts));
        Downgrades::NoteGroups(codeAddress, static_cast<std::uint64_t>(counts[0]) * counts[1] * counts[2]);
        if (capturedOp >= 0) NoteCaptureEvent("indirect groups of op " + std::to_string(capturedOp) + " program " + std::to_string(Downgrades::ProgramHash(codeAddress)) + ": " + std::to_string(counts[0]) + "x" + std::to_string(counts[1]) + "x" + std::to_string(counts[2]));
    });
}

inline bool DrawRecorder::willProbeDrawArguments(const Pm4::DrawParameters::IndirectDraw& args, std::uint64_t codeAddress) const {
    if (!Downgrades::Active() || args.count == 0u || args.recordBytes > 24u) return false;
    const auto found = argumentProbes.find(codeAddress);
    const auto seen = (found != argumentProbes.end() ? found->second : 0u) + 1u;
    return seen <= 2u || seen % 200u == 0u;
}

inline void DrawRecorder::probeDrawArguments(const Context& context, Graphics::Recorder& recorder, VkCommandBuffer commands, const Pm4::DrawParameters::IndirectDraw& args, bool indexed, const char* source, VkBuffer arguments, VkDeviceSize offset, const std::optional<DrawInput>& count, std::uint64_t codeAddress, VkBuffer original, VkDeviceSize originalOffset) {
    constexpr std::uint32_t Slots = 1024;
    constexpr VkDeviceSize SlotBytes = 64;
    constexpr VkDeviceSize CountOffset = 24;
    constexpr VkDeviceSize OriginalOffset = 32;
    if (!Downgrades::Active() || args.count == 0u || args.recordBytes > CountOffset) return;
    const auto seen = ++argumentProbes[codeAddress];
    if (seen > 2u && seen % 200u != 0u) return;
    if (argumentReads == nullptr) argumentReads = std::make_shared<Graphics::Buffer>(context, Slots * SlotBytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
    const auto slot = nextArgumentRead++ % Slots;
    Graphics::RecordMemoryBarrier(context, commands, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
    Graphics::CopyBuffer(context, commands, arguments, offset, argumentReads->Handle(), slot * SlotBytes, args.recordBytes);
    if (count) Graphics::CopyBuffer(context, commands, count->buffer, count->offset, argumentReads->Handle(), slot * SlotBytes + CountOffset, sizeof(std::uint32_t));
    const bool copiesOriginal = original != VK_NULL_HANDLE;
    if (copiesOriginal) Graphics::CopyBuffer(context, commands, original, originalOffset, argumentReads->Handle(), slot * SlotBytes + OriginalOffset, args.recordBytes);
    Graphics::RecordMemoryBarrier(context, commands, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT);
    recorder.Keep(argumentReads);
    recorder.OnComplete([buffer = argumentReads, slot, codeAddress, indexed, source, seen, records = args.count, guest = args.arguments, counted = count.has_value(), copiesOriginal] {
        std::uint32_t words[8] = {};
        std::memcpy(words, buffer->Bytes().data() + slot * SlotBytes, sizeof(words));
        std::uint32_t originalWords[2] = {};
        std::memcpy(originalWords, buffer->Bytes().data() + slot * SlotBytes + OriginalOffset, sizeof(originalWords));
        if (copiesOriginal && words[1] != originalWords[1]) std::fprintf(stderr, "[recode-arguments] %016llx indirect draw %u: the check changed the first record from %u elements x %u instances\n", static_cast<unsigned long long>(Downgrades::ProgramHash(codeAddress)), seen, originalWords[0], originalWords[1]);
        char counter[48] = "";
        if (counted) std::snprintf(counter, sizeof(counter), ", count buffer holds %u", words[6]);
        if (indexed) std::fprintf(stderr, "[recode-arguments] %016llx indirect draw %u (%s, %u records at 0x%llx%s): first record indices %u instances %u first index %u vertex offset %d first instance %u\n", static_cast<unsigned long long>(Downgrades::ProgramHash(codeAddress)), seen, source, records, static_cast<unsigned long long>(guest), counter, words[0], words[1], words[2], static_cast<std::int32_t>(words[3]), words[4]);
        else std::fprintf(stderr, "[recode-arguments] %016llx indirect draw %u (%s, %u records at 0x%llx%s): first record vertices %u instances %u first vertex %u first instance %u\n", static_cast<unsigned long long>(Downgrades::ProgramHash(codeAddress)), seen, source, records, static_cast<unsigned long long>(guest), counter, words[0], words[1], words[2], words[3]);
    });
}

inline bool DrawRecorder::checkDispatchArguments(Graphics::Recorder& recorder, VkCommandBuffer commands, std::uint64_t serial, std::uint64_t completed, VkDeviceAddress source, VkBuffer& buffer, VkDeviceSize& offset, std::uint32_t maxTotal, bool leadingBarrier, bool trailingBarrier) {
    if (ringAddress == 0u || source == 0u) return false;
    constexpr std::array<std::byte, 3u * sizeof(std::uint32_t)> cleared{};
    const auto placed = ringWrite(std::span<const std::byte>(cleared), serial, completed);
    if (!placed.has_value() || !recorder.RecordDispatchArguments(commands, source, ringAddress + *placed, nullptr, maxTotal, leadingBarrier, trailingBarrier)) return false;
    buffer = ring->Handle();
    offset = *placed;
    return true;
}

inline void DrawRecorder::checkArgumentsAhead(const Context& context, Graphics::Recorder& recorder, VkCommandBuffer commands, std::uint64_t serial, std::uint64_t completed, const ArgumentCheck& own) {
    if (dispatchesAhead == nullptr || !mirrorPart("args")) return;
    constexpr std::size_t bytes = 3u * sizeof(std::uint32_t);
    auto& wanted = argumentsAheadScratch;
    wanted.clear();
    (*dispatchesAhead)([&](const Resolve::ResolvedDraw& next) {
        if (!sharesRun(next, false)) return false;
        if (next.operation.dispatch.indirect) wanted.push_back(next.operation.dispatch.indirectAddress);
        return true;
    });
    if (wanted.empty()) return;
    std::size_t recorded = 0;
    const auto check = [&](ArgumentCheck entry) {
        VkBuffer buffer = VK_NULL_HANDLE;
        VkDeviceSize offset = 0;
        if (argumentChecks.Full() || !checkDispatchArguments(recorder, commands, serial, completed, entry.source, buffer, offset, entry.maxTotal, false, false)) return false;
        entry.buffer = handleBits(buffer);
        entry.offset = offset;
        argumentChecks.Add(entry);
        ++recorded;
        return true;
    };
    if (own.source != 0u && !check(own)) return;
    for (const auto address : wanted) {
        if (!prepatchPagesSafe(address, bytes)) continue;
        const auto span = ResidencyService::Get().MirrorSpan(address, bytes);
        if (!span || argumentChecks.Find(address, span->address, RefusedIndirectDispatchGroups) != nullptr) continue;
        if (!check({address, span->address, RefusedIndirectDispatchGroups, 0u, 0u, true})) break;
        totals.argumentChecksAhead++;
    }
    if (recorded != 0u) Graphics::RecordMemoryBarrier(context, commands, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_INDIRECT_COMMAND_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT);
}

inline bool DrawRecorder::placeDispatchArguments(const Context& context, Graphics::Recorder& recorder, std::uint64_t address, std::uint64_t serial, std::uint64_t completed, VkBuffer& buffer, VkDeviceSize& offset, VkDeviceAddress& device, std::uint32_t maxTotal, bool& cpuChecked, std::string& reason) {
    constexpr std::size_t bytes = 3u * sizeof(std::uint32_t);
    const auto* source = reinterpret_cast<const std::byte*>(address);
    device = 0u;
    cpuChecked = false;
    const auto mirrorDevice = [&] {
        const auto span = ResidencyService::Get().MirrorSpan(address, bytes);
        return span.has_value() && span->handle == reinterpret_cast<std::uintptr_t>(buffer) && span->offset == offset ? span->address : 0u;
    };
    if (watchesBatchPrograms()) {
        lastArgumentsAddress = address;
        lastArgumentsCpu = {};
        const auto* record = reinterpret_cast<const std::byte*>(address & ~std::uint64_t{31});
        if (GuestMemory::Accessible(record, 32u, false)) std::memcpy(lastArgumentsCpu.data(), record, 32u);
        lastArgumentsGpu = MemoryCore::Get().Pages().GpuWrittenIn(address, bytes) || gpuPending(address, bytes);
    }
    const auto consumeCpuArg = [&] {
        const auto& pages = MemoryCore::Get().Pages();
        if (pages.GpuWrittenIn(address, bytes) || !pages.NoGpuOwnedIn(address, bytes) || gpuPending(address, bytes)) return;
        const std::array<std::pair<std::uint64_t, std::uint64_t>, 1> argSpan{{{address, static_cast<std::uint64_t>(bytes)}}};
        if (!pages.NoDirtyIn(argSpan, 32768u)) static_cast<void>(RouteMemory::ConsumeIn(argSpan));
    };
    if (mirrorPart("args")) {
        consumeCpuArg();
        if (const auto input = mirrorInput(address, bytes)) {
            buffer = input->buffer;
            offset = input->offset;
            device = mirrorDevice();
            totals.mirrorArguments++;
            return true;
        }
    }
    if (!Graphics::Recorder::SnapshotWriteOverlaps(address, bytes) && recorder.PendingLeaseSerial(address, bytes) == 0u && !MemoryCore::Get().Pages().GpuWrittenIn(address, bytes) && !gpuPending(address, bytes) && MemoryCore::Get().Pages().GpuOwnedIn(address, bytes).empty() && GuestMemory::Accessible(source, bytes, false)) {
        std::array<std::uint32_t, 3> counts{};
        std::memcpy(counts.data(), source, bytes);
        const auto* limit = context.limits.maxComputeWorkGroupCount;
        bool ok = counts[0] <= limit[0] && counts[1] <= limit[1] && counts[2] <= limit[2];
        if (ok && maxTotal != 0u) {
            const std::uint64_t xy = static_cast<std::uint64_t>(counts[0]) * static_cast<std::uint64_t>(counts[1]);
            if (xy > maxTotal || (counts[2] != 0u && xy > maxTotal / counts[2])) ok = false;
        }
        if (!ok) counts = {0u, 0u, 0u};
        const auto placed = ringWrite(std::as_bytes(std::span(counts)), serial, completed);
        if (!placed.has_value()) {
            reason = "ring full";
            return false;
        }
        buffer = ring->Handle();
        offset = *placed;
        device = ringAddress != 0u ? ringAddress + *placed : 0u;
        cpuChecked = true;
        totals.snapshotArguments++;
        return true;
    }
    if (mirrorPart("args")) {
        consumeCpuArg();
        if (const auto input = mirrorInput(address, bytes)) {
            buffer = input->buffer;
            offset = input->offset;
            device = mirrorDevice();
            totals.mirrorArguments++;
            return true;
        }
        if (gpuPending(address, bytes)) {
            reason = "indirect arguments with pending GPU bytes not in the mirror";
            return false;
        }
    }
    reason = "indirect arguments not in the mirror";
    return false;
}

}

}
