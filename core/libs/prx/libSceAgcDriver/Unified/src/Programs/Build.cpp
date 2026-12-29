#include "prx/libSceAgcDriver/Unified/src/Programs/Shared.hpp"

namespace AgcDriver::Unified::Resolve {

namespace {

using Role = ShaderRecompiler::ProgramRole;

ShaderMemory::PendingWrite nothingPending(std::uint64_t, std::size_t, std::span<std::byte>) {
    return ShaderMemory::PendingWrite::None;
}

constexpr std::size_t CaptureReadLimitBytes = 64u << 10u;

void appendMaterializedReads(std::span<const ShaderRecompiler::MemoryRegion> memory, std::size_t from, std::vector<std::pair<std::uint64_t, std::uint64_t>>& reads) {
    for (std::size_t index = from; index < memory.size(); ++index) {
        const auto& region = memory[index];
        if (region.guestAddress == 0u || region.bytes.empty() || region.bytes.size() > CaptureReadLimitBytes) continue;
        reads.emplace_back(region.guestAddress, static_cast<std::uint64_t>(region.bytes.size()));
    }
}

bool readOnlyDepthBoundsCompare() {
    static const bool enabled = [] {
        const auto* value = std::getenv("APS5_READONLY_DEPTH_BOUNDS_COMPARE");
        return value != nullptr && std::string_view(value) == "1";
    }();
    return enabled;
}

std::atomic<std::uint64_t>& laneFlips() {
    static std::atomic<std::uint64_t> flips{0};
    return flips;
}

}

std::pair<std::uint64_t, std::uint64_t> KnownBufferSpan(const ShaderRecompiler::KnownBuffer& known, const ShaderRecompiler::DescriptorValue& value) {
    if (known.Pointer()) {
        if (value.dwordCount < 2u) return {0u, 0u};
        return {value.dwords[0] | (static_cast<std::uint64_t>(value.dwords[1]) << 32u), known.pointerBytes};
    }
    if (value.dwordCount < 4u || (value.dwords[0] & value.dwords[1] & value.dwords[2] & value.dwords[3]) == 0xffffffffu) return {0u, 0u};
    const ShaderRecompiler::ShaderBufferResource descriptor{{value.dwords[0], value.dwords[1] & ~0x40000000u, value.dwords[2], value.dwords[3]}};
    return {descriptor.Base48(), descriptor.GetSize()};
}

std::pair<std::uint64_t, std::uint64_t> KnownWriteSpan(const ShaderRecompiler::KnownBuffer& known, const ShaderRecompiler::DescriptorValue& value, std::uint64_t address, std::uint64_t bytes) {
    if (!known.written || known.Pointer() || !known.WriteBounded() || value.dwordCount < 4u || address == 0u) return {address, bytes};
    const bool swizzled = (value.dwords[1] >> 31u) != 0u && ((value.dwords[1] >> 16u) & 0x3fffu) != 0u;
    const bool addsThread = ((value.dwords[3] >> 23u) & 1u) != 0u;
    if (swizzled || addsThread || known.writeBegin >= bytes) return {address, bytes};
    return {address + known.writeBegin, std::min<std::uint64_t>(known.writeEnd, bytes) - known.writeBegin};
}

ShaderRecompiler::SpirvTarget HeapTarget(const ShaderRecompiler::SpirvTarget& device) {
    auto target = device;
    target.directResources = true;
    return target;
}

bool DecodePrograms(const ProgramInputs& inputs, DriverDetail::DrawDecode& decode, std::string& reason) {
    const auto& queue = inputs.queue;
    decode.state = Graphics::DecodeState(queue, DriverDetail::VertexWorkgroupRequired(queue, inputs.registry));
    DriverDetail::DecodeGraphicsPrograms(decode, queue, inputs.registry, false, true);
    auto& state = decode.state;
    const bool meshOnly = state.stages.mesh && !state.stages.tessellation && !state.stages.tessellationGeometry && inputs.context.meshShader;
    const bool tessellationOnly = state.stages.tessellation && !state.stages.tessellationGeometry && !state.stages.mesh && inputs.context.tessellationShader;
    if (static std::atomic<std::uint32_t> lines{0}; (state.stages.mesh || state.stages.tessellation) && Downgrades::Active() && lines.fetch_add(1, std::memory_order_relaxed) < 4u) std::fprintf(stderr, "[recode-mesh] decoded: mesh %d tessellation %d with geometry %d, device mesh %d, path %d, roles %zu\n", state.stages.mesh ? 1 : 0, state.stages.tessellation ? 1 : 0, state.stages.tessellationGeometry ? 1 : 0, inputs.context.meshShader ? 1 : 0, static_cast<int>(state.stages.path), decode.roles.size());
    if (!meshOnly && !tessellationOnly && (state.stages.mesh || state.stages.tessellation || state.stages.tessellationGeometry)) {
        reason = state.stages.tessellationGeometry ? "mesh or tessellation stages: tessellation with geometry" : state.stages.tessellation ? "mesh or tessellation stages: tessellation" : "mesh or tessellation stages: mesh without device support";
        if (Downgrades::Active()) {
            static std::mutex mutex;
            static std::vector<std::uint64_t> seen;
            std::lock_guard lock(mutex);
            for (const auto& color : state.colors) {
                if (color.address == 0 || std::ranges::find(seen, color.address) != seen.end() || seen.size() >= 64u) continue;
                seen.push_back(color.address);
                std::fprintf(stderr, "[recode-refused-target] %s draw writes colour 0x%llx %ux%u format %d\n", reason.c_str(), static_cast<unsigned long long>(color.address), color.extent.width, color.extent.height, static_cast<int>(color.format));
            }
        }
        return false;
    }
    if (std::ranges::any_of(decode.roles, [](Role role) { return role == Role::GeometryBack; })) {
        reason = "geometry stage";
        return false;
    }
    if (state.sampleLocationGrid && (inputs.context.sampleLocationGridSampleCounts & state.samples) == 0u) {
        reason = "sample location grid";
        return false;
    }
    if (std::ranges::any_of(decode.programs, [](const DriverDetail::DrawProgram& program) { return program.binary.codeAddress == DriverDetail::DepthCopyPixelProgramAddress(true) || program.binary.codeAddress == DriverDetail::StencilCopyPixelProgramAddress(true); })) {
        reason = "depth or stencil copy program";
        return false;
    }
    std::span<const std::byte> fragmentHeader;
    for (const auto& program : decode.programs) {
        if (program.binary.stage != Stage::Fragment) continue;
        fragmentHeader = program.binary.header;
        break;
    }
    auto& pixel = decode.pixel;
    pixel = Graphics::DecodePixelStageInfo(queue.context, Graphics::ExportMappings(state), Graphics::PixelProgramSkipped(queue), fragmentHeader);
    Graphics::NormalizeUnusedViewportDepth(state, pixel);
    Graphics::ApplyViewportIndex(inputs.context, state);
    Graphics::ApplyDepthRemap(inputs.context, state);
    Graphics::ApplyDepthBoundsEmulation(inputs.context, state, pixel);
    Graphics::ApplyReadOnlyDepthBoundsComparison(state, pixel, readOnlyDepthBoundsCompare());
    pixel.targetExportPacking = Graphics::ExportPackings(state);
    pixel.dualSourceBlend = state.dualSourceBlend;
    pixel.reversedBlend = state.reversedBlend;
    pixel.targetMerges = Graphics::ExportTargetMerges(state);
    pixel.alphaToCoverage = state.alphaToCoverage;
    pixel.quadPixelMask = Graphics::QuadPixelMask(state);
    pixel.quadSampleMask = Graphics::QuadSampleMasks(state, pixel.sampleOrder);
    if (pixel.stencilRefExportEnable && Graphics::StencilReferenceUnused(state)) {
        const auto& capabilities = inputs.target.supportedCapabilities;
        if (std::ranges::find(capabilities, static_cast<std::uint32_t>(spv::CapabilityStencilExportEXT)) == capabilities.end()) pixel.stencilRefExportEnable = false;
    }
    if (pixel.ancillary) pixel.rasterPrimitive = Graphics::RasterPrimitiveOf(state);
    if (pixel.ancillary) pixel.layerExported = state.layerExports != 0;
    pixel.ditheredAlphaToCoverage = state.ditheredAlphaToCoverage;
    pixel.ditheredAlphaSamples = state.ditheredAlphaSamples;
    pixel.iteratesSamples = state.perSampleShading;
    pixel.sampleLocations = Graphics::PixelSampleLocations(state, pixel);
    return true;
}

void shareSupplies() {
    static const bool shared = [] {
        ShaderMemory::SetSharedSupplies(true);
        return true;
    }();
    static_cast<void>(shared);
}

void comparesWrittenPages() {
    static const bool compared = [] {
        ShaderMemory::SetPageCompare(ShaderMemory::PageCompare::On);
        return true;
    }();
    static_cast<void>(compared);
}

bool BuildPrograms(const ProgramInputs& inputs, const DrawFacts& facts, ProgramSet& out, std::string& reason) try {
    shareSupplies();
    comparesWrittenPages();
    out.stages.clear();
    out.memory.clear();
    out.decodeReads.clear();
    out.nanoseconds = {};
    auto mark = std::chrono::steady_clock::now();
    const auto lap = [&](ProgramPhase phase) {
        const auto now = std::chrono::steady_clock::now();
        out.nanoseconds[phase] += static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(now - mark).count());
        mark = now;
    };
    const bool decoded = DecodePrograms(inputs, out.decode, reason);
    lap(PhaseDecode);
    if (!decoded) return false;
    if (out.decode.state.stages.mesh) {
        if (static std::atomic<std::uint32_t> lines{0}; Downgrades::Active() && lines.fetch_add(1, std::memory_order_relaxed) < 4u) std::fprintf(stderr, "[recode-mesh] program set decoded: %zu programs, first user sgpr %u, %zu user words, indices %u size %u indexed %d indirect %d\n", out.decode.programs.size(), out.decode.programs.front().firstUserSgpr, out.decode.programs.front().userData.size(), facts.indexCount, facts.indexSize, facts.indexed ? 1 : 0, facts.indirect ? 1 : 0);
        auto& words = out.decode.programs.front().userData;
        if (out.decode.programs.front().firstUserSgpr != 0u || words.size() < ShaderRecompiler::MeshIndexBufferUserWord + 4u) {
            reason = "mesh program lacks the hidden user words";
            return false;
        }
        const Pm4::DrawParameters parameters{facts.indexAddress, facts.indirect ? std::max(facts.indexCount, 1u) : facts.indexCount, facts.indexSize, facts.indirect ? 1u : facts.instanceCount, 0u, facts.indexed};
        const auto descriptor = Graphics::MeshIndexBufferDescriptor(parameters);
        std::copy(descriptor.begin(), descriptor.end(), words.begin() + ShaderRecompiler::MeshIndexBufferUserWord);
    }
    const auto& decode = out.decode;
    const auto& programs = decode.programs;
    const auto& state = decode.state;
    auto& memory = out.memory;
    memory.reserve(2 * programs.size() + 32);
    DriverDetail::AppendProgramMemory(memory, programs);
    const auto initialMemory = memory.size();
    std::vector<ShaderRecompiler::LinkedProgram> linked;
    linked.reserve(programs.size());
    for (std::size_t i = 0; i < programs.size(); ++i) linked.push_back({decode.roles[i], programs[i].binary, programs[i].userDataBase, programs[i].firstUserSgpr, programs[i].userData});
    std::vector<std::optional<ShaderRecompiler::ShaderVertexStageInfo>> vertexInfos(programs.size());
    std::vector<Graphics::DecodeRead> reads;
    for (std::size_t i = 0; i < programs.size(); ++i) {
        const auto& program = programs[i];
        if (program.binary.stage == Stage::Fragment) continue;
        reads.clear();
        auto info = DriverDetail::DecodeOrderedVertexStageInfo(program.binary.header, program.binary.headerAddress, program.userData, reads, 8u - program.firstUserSgpr);
        for (const auto& read : reads) {
            if (read.address != 0u && read.size != 0u) out.decodeReads.emplace_back(read.address, static_cast<std::uint64_t>(read.size));
        }
        info.paClVsOutCntl = DriverDetail::PositionExportLayout(program.snapshot.get(), program.codeOffset, program.binary.code, DriverDetail::readRegister(inputs.queue.context, 0x207), program.tailContinuation.get()) | state.layerExports | state.viewportExports;
        info.depthRemapMode = state.depthRemap.mode;
        Graphics::ApplyPointSize(state, info);
        vertexInfos[i] = info;
    }
    ShaderMemory shaderMemory(memory, &nothingPending, nullptr, nullptr, &nothingPending);
    const bool hasFragment = std::ranges::any_of(programs, [](const DriverDetail::DrawProgram& program) { return program.binary.stage == Stage::Fragment; });
    std::uint32_t pushCursor = 0;
    for (std::size_t i = 0; i < programs.size(); ++i) {
        const auto& program = programs[i];
        const auto stage = program.binary.stage;
        if (program.snapshot == nullptr) {
            reason = "program without a snapshot";
            return false;
        }
        pushCursor = Graphics::StagePushOffset(pushCursor, stage, inputs.fixedSlots);
        if (pushCursor > Graphics::PushBlockBytes(inputs.fixedSlots)) {
            reason = "push offset past the push block";
            return false;
        }
        const auto budget = Graphics::StagePushBudget(Graphics::StagePushLimit(state.stages, pushCursor, state.depthRemap.mode != 0u), pushCursor, stage, inputs.fixedSlots, hasFragment);
        ShaderRecompiler::RecompileRequest request{
            program.binary,
            {Graphics::StageWaveSize(state.stages, stage), program.firstUserSgpr, program.userData, std::nullopt, stage == Stage::Fragment ? std::optional(decode.pixel) : std::nullopt, vertexInfos[i], memory, DriverDetail::RegisteredFloatMode(*program.snapshot)},
            inputs.target,
            {0, 0, pushCursor, budget},
            ShaderRecompiler::GraphicsCompileContext{program.firstUserSgpr, linked, Graphics::StageMeshConfiguration(state.stages, stage), state.stages.tessellation, {facts.indexAddress, facts.indexCount, facts.indexSize, facts.instanceCount}, std::nullopt},
        };
        lap(PhaseDecode);
        StageProgram built;
        if (!materializeStage(inputs, request, *program.snapshot, program.codeOffset, budget, shaderMemory, out, lap, built, reason)) return false;
        const auto& result = built.result;
        std::vector<ShaderRecompiler::VertexAttribute> attributes = result->vertexAttributes;
        for (auto& attribute : attributes) {
            const auto& live = vertexInfos[i];
            if (!live.has_value() || attribute.location >= live->resources.size()) {
                reason = "vertex attribute without live vertex info";
                return false;
            }
            const auto& fields = live->resources[attribute.location].fields;
            if (fields[3] != attribute.resource.fields[3] || (fields[1] >> 16u) != (attribute.resource.fields[1] >> 16u)) {
                reason = "vertex format differs from the template";
                return false;
            }
            attribute.resource = live->resources[attribute.location];
        }
        built.stage = stage;
        built.codeAddress = program.binary.codeAddress;
        built.pushOffset = result->pushConstants.empty() ? 0u : pushCursor;
        built.vertexAttributes = std::move(attributes);
        built.vertexKey = vertexInfos[i].has_value() ? VertexFormatHash(*vertexInfos[i]) : 0u;
        FormGpuKeys(built, request.context.userData);
        out.stages.push_back(std::move(built));
        pushCursor += static_cast<std::uint32_t>(out.stages.back().result->pushConstants.size());
    }
    captureBorderColors(inputs.queue, out);
    appendMaterializedReads(out.memory, initialMemory, out.decodeReads);
    if (static std::atomic<std::uint32_t> lines{0}; state.stages.mesh && Downgrades::Active() && lines.fetch_add(1, std::memory_order_relaxed) < 4u) std::fprintf(stderr, "[recode-mesh] program set built: mesh %016llx\n", static_cast<unsigned long long>(Downgrades::ProgramHash(out.stages.front().codeAddress)));
    return true;
} catch (const std::exception& error) {
    reason = error.what();
    return false;
}

bool BuildComputeProgram(const ProgramInputs& inputs, const DispatchFacts& facts, ProgramSet& out, std::string& reason) try {
    shareSupplies();
    comparesWrittenPages();
    out.stages.clear();
    out.memory.clear();
    out.decodeReads.clear();
    out.nanoseconds = {};
    auto mark = std::chrono::steady_clock::now();
    const auto lap = [&](ProgramPhase phase) {
        const auto now = std::chrono::steady_clock::now();
        out.nanoseconds[phase] += static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(now - mark).count());
        mark = now;
    };
    const auto& shader = inputs.queue.shader;
    const auto address = (static_cast<std::uint64_t>(DriverDetail::readRegister(shader, 0x20c)) << 8u) | (static_cast<std::uint64_t>(DriverDetail::readRegister(shader, 0x20d) & 0xffu) << 40u);
    if (DriverDetail::SkippedShader(address) || DriverDetail::RefusedDispatch(address)) {
        reason = "skipped or refused compute program";
        return false;
    }
    auto snapshot = DriverDetail::RegisteredProgram(inputs.registry, address, {0});
    if (snapshot == nullptr) snapshot = DriverDetail::ReadRawShader(address);
    if (snapshot == nullptr || snapshot->type != 0) {
        reason = "compute program without a compute shader";
        return false;
    }
    const auto userCount = (DriverDetail::readRegister(shader, 0x213) >> 1u) & 0x1fu;
    std::vector<std::uint32_t> userData;
    userData.reserve(userCount);
    for (std::uint32_t index = 0; index < userCount; ++index) userData.push_back(DriverDetail::readUserData(shader, 0x240 + index));
    auto compute = Graphics::DecodeComputeStageInfo(shader, snapshot->header);
    const auto codeOffset = static_cast<std::size_t>((address - snapshot->codeAddress) / sizeof(std::uint32_t));
    out.computeSnapshot = snapshot;
    out.compute = compute;
    ApplyPartialThreads(compute, facts, shader);
    if (facts.indirect && (facts.initiator & 0x20u) != 0u) {
        reason = "indirect dispatch in thread units";
        return false;
    }
    std::vector<ShaderRecompiler::MemoryRegion>& memory = out.memory;
    memory.push_back({snapshot->codeAddress, std::as_bytes(std::span(snapshot->code))});
    if (!snapshot->header.empty()) memory.push_back({snapshot->headerAddress, snapshot->header});
    const auto initialMemory = memory.size();
    const auto waveSize = (facts.initiator & 0x8000u) != 0u ? 32u : 64u;
    const auto* target = waveSize == 32u ? inputs.computeWave32 : inputs.computeWave64;
    if (target == nullptr) {
        reason = "no compute target";
        return false;
    }
    constexpr std::uint32_t budget = 128u;
    ShaderRecompiler::RecompileRequest request{
        {Stage::Compute, address, std::span(snapshot->code).subspan(codeOffset), snapshot->headerAddress, snapshot->header},
        {waveSize, 0, userData, compute, std::nullopt, std::nullopt, memory, DriverDetail::DispatchFloatMode(*snapshot, shader)},
        *target,
        {0, 0, 0, budget},
    };
    lap(PhaseDecode);
    ShaderMemory shaderMemory(memory, &nothingPending, nullptr, nullptr, &nothingPending);
    StageProgram built;
    if (!materializeStage(inputs, request, *snapshot, codeOffset, budget, shaderMemory, out, lap, built, reason)) return false;
    built.stage = Stage::Compute;
    built.codeAddress = address;
    built.pushOffset = 0u;
    FormGpuKeys(built, request.context.userData);
    out.stages.push_back(std::move(built));
    captureBorderColors(inputs.queue, out);
    appendMaterializedReads(out.memory, initialMemory, out.decodeReads);
    return true;
} catch (const std::exception& error) {
    reason = error.what();
    return false;
}

std::string ProgramSetDifference(const ProgramSet& left, const ProgramSet& right) {
    if (left.stages.size() != right.stages.size()) return "stage count";
    std::string out;
    const auto add = [&](std::size_t stage, const char* what) {
        out += "stage ";
        out += std::to_string(stage);
        out += ' ';
        out += what;
        out += "; ";
    };
    for (std::size_t index = 0; index < left.stages.size(); ++index) {
        const auto& a = left.stages[index];
        const auto& b = right.stages[index];
        if (a.codeAddress != b.codeAddress) {
            add(index, "code");
            continue;
        }
        if ((a.capture == nullptr) != (b.capture == nullptr)) {
            add(index, "capture presence");
        } else if (a.capture != nullptr && a.capture != b.capture) {
            const auto partsA = missParts(a.capture->snapshot);
            const auto partsB = missParts(b.capture->snapshot);
            for (std::size_t part = 0; part < partsA.size(); ++part) {
                if (partsA[part] != partsB[part]) add(index, MissPartNames[part]);
            }
            if (a.capture->snapshot.userData != b.capture->snapshot.userData) add(index, "captured user data");
        }
        if (a.words.pushConstants != b.words.pushConstants) add(index, "push constants");
        if (a.words.bindings.size() != b.words.bindings.size()) {
            add(index, "binding count");
        } else {
            for (std::size_t binding = 0; binding < a.words.bindings.size(); ++binding) {
                const auto& [positionA, wordsA] = a.words.bindings[binding];
                const auto& [positionB, wordsB] = b.words.bindings[binding];
                if (positionA != positionB || wordsA.size() != wordsB.size()) {
                    add(index, "binding shape");
                    break;
                }
                for (std::size_t word = 0; word < wordsA.size(); ++word) {
                    if (wordsA[word] == wordsB[word]) continue;
                    char text[96];
                    std::snprintf(text, sizeof(text), "binding %u word %zu 0x%08x/0x%08x", positionA, word, wordsA[word], wordsB[word]);
                    add(index, text);
                    break;
                }
            }
        }
        if (a.result != nullptr && b.result != nullptr && a.result != b.result && !(a.result->spirv.ContentHash() == b.result->spirv.ContentHash())) add(index, "module");
    }
    if (left.decodeReads != right.decodeReads) {
        std::size_t first = 0;
        while (first < left.decodeReads.size() && first < right.decodeReads.size() && left.decodeReads[first] == right.decodeReads[first]) ++first;
        char text[224];
        const auto at = [](const std::vector<std::pair<std::uint64_t, std::uint64_t>>& reads, std::size_t index) { return index < reads.size() ? reads[index] : std::pair<std::uint64_t, std::uint64_t>{0u, 0u}; };
        const auto a = at(left.decodeReads, first);
        const auto b = at(right.decodeReads, first);
        std::snprintf(text, sizeof(text), "decode reads %zu/%zu, first differing #%zu 0x%llx+0x%llx/0x%llx+0x%llx; ", left.decodeReads.size(), right.decodeReads.size(), first, static_cast<unsigned long long>(a.first), static_cast<unsigned long long>(a.second), static_cast<unsigned long long>(b.first), static_cast<unsigned long long>(b.second));
        out += text;
    }
    return out;
}

void TakeReadList(const ReadLists::ReadList& list, const ReadLists::RunState& state, StageProgram& stage, std::vector<std::pair<std::uint64_t, std::uint64_t>>& decodeReads) {
    takeReadList(list, state, stage, decodeReads);
}

void FormGpuKeys(StageProgram& stage, std::span<const std::uint32_t> userData) {
    stage.gpuKeys.reset();
    if (!GpuImages::Current().keys || GpuImages::Installed() == nullptr) return;
    if (stage.capture == nullptr || stage.capture->plan == nullptr || stage.variant == nullptr || !stage.capture->snapshot.tables.tables.empty() || !GpuImages::Served(stage.result.get(), stage.variant->info)) return;
    stage.gpuKeys = GpuImages::StageKeys(*stage.capture->plan, stage.variant->info, stage.capture->snapshot, userData, stage.codeAddress);
}

std::uint64_t VertexFormatHash(const ShaderRecompiler::ShaderVertexStageInfo& vertex) {
    std::uint64_t vertexHash = 14695981039346656037ull;
    const auto mix = [&](std::uint64_t value) {
        vertexHash ^= value;
        vertexHash *= 1099511628211ull;
    };
    mix(vertex.resources.size());
    for (const auto& resource : vertex.resources) {
        mix(resource.fields[3]);
        mix(resource.fields[1] >> 16u);
    }
    return vertexHash;
}

void ApplyPartialThreads(ShaderRecompiler::ShaderComputeStageInfo& compute, const DispatchFacts& facts, const Registers& shader) {
    const std::array<std::uint32_t, 3> groups{facts.groupsX, facts.groupsY, facts.groupsZ};
    if (!facts.indirect && (facts.initiator & 0x20u) != 0u) {
        for (std::uint32_t axis = 0; axis < 3; ++axis) {
            if (groups[axis] % compute.numThreads[axis] != 0u) compute.partialThreads = groups;
        }
    }
    if (!facts.indirect && (facts.initiator & 0x2u) != 0u) {
        const auto partial = Pm4::PartialGroupThreads(groups, {DriverDetail::readRegister(shader, 0x207), DriverDetail::readRegister(shader, 0x208), DriverDetail::readRegister(shader, 0x209)});
        if (partial != std::array<std::uint32_t, 3>{}) compute.partialThreads = partial;
    }
}

void NoteLaneFlip() {
    laneFlips().fetch_add(1, std::memory_order_relaxed);
}

}
