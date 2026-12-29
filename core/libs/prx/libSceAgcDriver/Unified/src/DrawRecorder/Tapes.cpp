#include "prx/libSceAgcDriver/Unified/src/DrawRecorder/Recorder.hpp"

namespace AgcDriver::Unified::Record {

namespace {

template <typename THandle>
inline std::uint64_t DrawRecorder::handleBits(THandle handle) {
    return static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(handle));
}

template <typename THandle>
inline THandle DrawRecorder::handleFrom(std::uint64_t bits) {
    return reinterpret_cast<THandle>(static_cast<std::uintptr_t>(bits));
}

inline RecordPlans::Generations DrawRecorder::plannedGenerations() const {
    const auto* heap = Resolve::HeapDevice();
    const std::uint64_t wide = Graphics::RuntimeSwitches::Set(Graphics::RuntimeSwitch::WideLibraryKeys) ? 1u : 0u;
    const auto heapBits = heap != nullptr ? (handleBits(heap) * 0x9e3779b97f4a7c15ull) ^ handleBits(heap->Layout()) : 0u;
    return {(recordEpoch << 1u) | wide, heapBits};
}

inline void DrawRecorder::plannedMiss(RecordPlans::Miss miss) {
    emitFallback(miss == RecordPlans::Miss::Targets ? RecordPlans::EmitMiss::Pass : miss == RecordPlans::Miss::Records ? RecordPlans::EmitMiss::Records : RecordPlans::EmitMiss::Objects);
    planned.replay = false;
    planned.plan = nullptr;
    planned.miss = miss;
    planned.learn = true;
}

inline void DrawRecorder::notePlannedDraw(const Graphics::PipelineSetLayouts& sets, const std::shared_ptr<Graphics::Pipeline>& pipeline, std::uint64_t storeHash, const Graphics::VertexInputLayout& vertexInput, const std::optional<Graphics::State>& masked) {
    planned.mainLayout = handleBits(sets.main);
    planned.fragmentLayout = sets.split ? handleBits(sets.fragment) : 0u;
    planned.drawPipeline = pipeline;
    planned.pipelineHash = storeHash;
    planned.vertexInput = std::make_shared<const Graphics::VertexInputLayout>(vertexInput);
    planned.masked = std::make_shared<const std::optional<Graphics::State>>(masked);
}

inline void DrawRecorder::beginPlanned(const Resolve::ResolvedDraw& work, bool dispatch) {
    if (!RecordPlans::Enabled()) return;
    decidePlanned(work, dispatch);
    if (planned.replay && planned.plan != nullptr) beginTape(work, *planned.plan);
    planned.tapping = planned.learn && (dispatch || drawTapes(work)) && !tapeDiagnostics();
    if (planned.tapping) learnedInputs.clear();
    beginEmit();
    if (!planned.tape) flushRunNotes(RecordPlans::Flush::Fallback);
}

inline bool DrawRecorder::tapeDiagnostics() {
    static const bool fixed = frameCapture().ops != 0u || nanCensus().draws != 0u || dumpsRecords() || hangMarking() || watchesBatchPrograms() || Images::WatchesRecords();
    return fixed || Downgrades::Watching();
}

inline RecordPlans::RunStamp DrawRecorder::tapeStamp() const {
    RecordPlans::RunStamp stamp;
    stamp.heap = reinterpret_cast<std::uintptr_t>(Resolve::HeapDevice());
    stamp.tapeEpoch = RecordPlans::TapeEpoch();
    stamp.mapRetireEpoch = mapRetireEpoch;
    stamp.depthGeneration = Images::Depths().Generation();
    const auto& residency = ResidencyService::Get();
    stamp.removals = residency.Removals();
    stamp.residencyFrame = residency.Frame();
    stamp.consumeEpoch = MemoryCore::Get().ConsumeEpoch();
    stamp.allocations = GuestAllocations::GuestAllocationsGeneration_nid_postfix();
    stamp.diagnostics = tapeDiagnostics();
    return stamp;
}

inline void DrawRecorder::flushRunNotes(RecordPlans::Flush cause) {
    if (!runNotes.Pending()) return;
    const auto started = TickClock::now();
    static_cast<void>(runNotes.Drain(cause, Events::Shared()));
    RecordPlans::Note(RecordPlans::Count::Epilogues);
    pendingRunNotes().store(false, std::memory_order_release);
    StageCosts::Note(StageCosts::Stage::RunEpilogue, elapsed(started), 1u);
}

inline void DrawRecorder::openTapeRun(std::uint32_t queue, std::uint64_t run) {
    if (tapeRun.open && tapeRun.queue == queue && tapeRun.run == run) {
        const auto consumeEpoch = MemoryCore::Get().ConsumeEpoch();
        const auto residencyFrame = ResidencyService::Get().Frame();
        if (consumeEpoch == tapeRun.stamp.consumeEpoch && residencyFrame == tapeRun.stamp.residencyFrame) return;
        flushRunNotes(RecordPlans::Flush::Frame);
        tapeRun.stamp = tapeStamp();
        return;
    }
    flushRunNotes(RecordPlans::Flush::RunEnd);
    tapeRun.open = true;
    tapeRun.queue = queue;
    tapeRun.run = run;
    tapeRun.stamp = tapeStamp();
    runNotes.Open(queue, run);
}

inline void DrawRecorder::beginTape(const Resolve::ResolvedDraw& work, RecordPlans::Plan& plan) {
    openTapeRun(planned.queue, work.operation.structure.run);
    if (!planned.dispatch && (!drawTapes(work) || (plan.taped && !RecordPlans::TapesIndirect(plan.pass.indirect)))) {
        planned.tapeMiss = RecordPlans::Miss::Ineligible;
        return;
    }
    if (!plan.taped) {
        plannedMiss(RecordPlans::Miss::NoRecordPlan);
        return;
    }
    const auto check = RecordPlans::CheckRun(plan.stamp, tapeRun.stamp);
    if (check != RecordPlans::RunCheck::None) RecordPlans::NoteRunCheck(check);
    if (check == RecordPlans::RunCheck::Diagnostics) {
        planned.tapeMiss = RecordPlans::Miss::RunCheck;
        return;
    }
    if (check != RecordPlans::RunCheck::None) {
        plannedMiss(RecordPlans::Miss::RunCheck);
        return;
    }
    if (!RecordPlans::RecordsCurrent(plan.records)) {
        RecordPlans::NoteEmitMiss(RecordPlans::EmitMiss::Records);
        plannedMiss(RecordPlans::Miss::Records);
        return;
    }
    if (runNotes.Operations() >= RecordPlans::RunNoteOperations) {
        flushRunNotes(RecordPlans::Flush::Limit);
        runNotes.Open(planned.queue, work.operation.structure.run);
    }
    runNotes.NoteOperation();
    planned.tape = true;
}

inline void DrawRecorder::tapeUseRanges(const Resolve::ResolvedDraw& work, bool all) {
    auto& readers = tapeReadersScratch;
    auto& writers = tapeWritersScratch;
    readers.clear();
    writers.clear();
    for (std::size_t index = 0; index < work.uses.size(); ++index) {
        const auto& use = work.uses[index];
        if (use.size == 0u) continue;
        if (!all && (index >= work.imageBegin || (index >= work.targetBegin && index < work.targetEnd))) continue;
        (use.write ? writers : readers).emplace_back(use.address, use.size);
    }
}

inline void DrawRecorder::refreshTapeDepth() {
    if (Images::Depths().Generation() != tapeRun.depthGeneration) {
        tapeRun.depthGeneration = Images::Depths().ExtentSpans(tapeDepthScratch);
        tapeRun.depth.Assign(tapeDepthScratch);
    }
}

inline bool DrawRecorder::tapePreClear(const Context& context, const Resolve::ResolvedDraw& work) {
    auto* table = Resolve::Surfaces();
    if (table == nullptr || context.recorder == nullptr) return true;
    tapeUseRanges(work, false);
    if (!pendingGhosts.empty()) {
        if (pendingGhostsOverlap(tapeReadersScratch, tapeWritersScratch) || (!work.decodeReads.empty() && pendingGhostsOverlap(work.decodeReads))) return false;
        if (!work.complete) return false;
        bool anyBindless = false;
        for (const auto& stage : work.stages) {
            const auto access = shaderUnattributedBdaAccess(stage);
            if (access.reads || access.stores) return false;
            if (access.bindlessRead) anyBindless = true;
        }
        if (anyBindless && pendingGhostsOverlapGpuImages(GpuImages::Installed())) return false;
    }
    refreshTapeDepth();
    return RecordPlans::PreClear(*table, tapeRun.depth, tapeReadersScratch, tapeWritersScratch);
}

inline bool DrawRecorder::tapeReadsPending(const Resolve::ResolvedDraw& work, const Pm4::DrawParameters* parameters) {
    if (!runNotes.Pending()) return false;
    if (!work.complete || std::ranges::any_of(work.stages, [&](const Resolve::ResolvedStage& stage) { return shaderHasUnattributedBdaAccess(stage); })) return true;
    tapeUseRanges(work, true);
    auto& known = tapeKnownScratch;
    auto& inputs = tapeInputsScratch;
    known.clear();
    inputs.clear();
    for (const auto& stage : work.stages) {
        for (const auto& buffer : stage.knownBuffers) known.emplace_back(buffer.address, buffer.bytes);
    }
    if (parameters == nullptr) {
        if (work.operation.dispatch.indirect) inputs.emplace_back(work.operation.dispatch.indirectAddress, 3u * sizeof(std::uint32_t));
    } else {
        if (!work.stages.empty()) {
            for (const auto& attribute : work.stages.front().program.vertexAttributes) {
                if (const auto address = DrawInputs::VertexAddress(attribute); address != 0u) inputs.emplace_back(address, Graphics::VertexBufferExtent(attribute));
            }
        }
        if (parameters->indexed && parameters->indexAddress != 0u) inputs.emplace_back(parameters->indexAddress, static_cast<std::uint64_t>(parameters->indexCount) * parameters->indexSize);
        if (parameters->indirect.has_value()) {
            inputs.emplace_back(parameters->indirect->arguments, parameters->indirect->RangeBytes());
            if (parameters->indirect->countIndirect) inputs.emplace_back(parameters->indirect->countAddress, sizeof(std::uint32_t));
        }
    }
    const RecordPlans::OperationReads reads{tapeReadersScratch, tapeWritersScratch, work.decodeReads, known, inputs};
    if (RecordPlans::ReadsPending(runNotes, reads)) return true;
    if (auto* table = Resolve::Surfaces(); table != nullptr && table->HasWork()) return true;
    return false;
}

inline void DrawRecorder::deferRunNotes(std::span<const std::pair<std::uint64_t, std::uint64_t>> ranges, const char* source) {
    for (const auto& [begin, end] : ranges) runNotes.Add(begin, end, 0u, source);
    RouteMemory::NoteGpuWrites(ranges);
    if (runNotes.Pending()) pendingRunNotes().store(true, std::memory_order_release);
}

inline std::uint32_t DrawRecorder::tapStage(const Resolve::ResolvedStage& stage) const {
    if (planned.work == nullptr) return 0u;
    const auto& stages = planned.work->stages;
    if (stages.empty() || &stage < stages.data() || &stage >= stages.data() + stages.size()) return 0u;
    return static_cast<std::uint32_t>(&stage - stages.data()) << 16u;
}

inline RecordPlans::PassId DrawRecorder::tapePassId(Graphics::Recorder& recorder) {
    const auto* table = Resolve::Surfaces();
    return {recorder.Id(), recorder.RenderPassGeneration(), recorder.OpenBatchSerial(), table != nullptr ? table->Retirements() : 0u, Images::Depths().Generation(), Graphics::DepthSurfacesReleased()};
}

inline bool DrawRecorder::passMemoCurrent(Graphics::Recorder& recorder, const Graphics::State& state) {
    const auto& memo = recordTargetMemo;
    if (!memo.valid || !tapePass.Current(tapePassId(recorder))) return false;
    if (state.colors.size() != memo.colors.size() || !std::equal(state.colors.begin(), state.colors.end(), memo.colors.begin())) return false;
    if (state.depth.has_value() != memo.depth.has_value() || (state.depth && !(*state.depth == *memo.depth))) return false;
    return std::ranges::none_of(memo.targetRecords, [](const std::shared_ptr<Images::Surface>& record) { return record == nullptr || record->retired; });
}

inline bool DrawRecorder::tapeTargetsClear(const Context& context, const Resolve::ResolvedDraw& draw) {
    auto* table = Resolve::Surfaces();
    if (table == nullptr || context.recorder == nullptr || draw.state == nullptr) return true;
    auto& targets = tapeTargetsScratch;
    targets.clear();
    for (std::size_t index = draw.targetBegin; index < draw.targetEnd && index < draw.uses.size(); ++index) {
        const auto& use = draw.uses[index];
        if (use.size != 0u) targets.emplace_back(use.address, use.size);
    }
    if (targets.empty()) return true;
    if (!pendingGhosts.empty() && pendingGhostsOverlap(targets)) return false;
    if (!passMemoCurrent(*context.recorder, *draw.state)) return RecordPlans::TargetsClear(*table, targets, {});
    auto& own = tapeOwnScratch;
    own.clear();
    for (const auto& record : recordTargetMemo.targetRecords) own.push_back(record.get());
    return tapePass.TargetsClearFor(*table, targets, own);
}

inline void DrawRecorder::passFactsOf(const Graphics::State& state, std::span<const std::shared_ptr<Images::Surface>> targetRecords, const std::shared_ptr<Images::DepthRecord>& depthRecord, RecordPlans::PassFacts& out) {
    out.colors.clear();
    for (std::size_t index = 0; index < state.colors.size(); ++index) {
        const auto& color = state.colors[index];
        const auto* record = index < targetRecords.size() ? targetRecords[index].get() : nullptr;
        RecordPlans::TargetFact fact;
        fact.format = static_cast<std::uint32_t>(color.format);
        fact.samples = color.samples;
        fact.viewClass = record != nullptr ? record->key.format | (record->key.dimension << 16u) | (color.layers > 1u ? 1u << 24u : 0u) | (color.volume ? 1u << 25u : 0u) : ~std::uint32_t{0};
        fact.metadata = color.dccAddress != 0u || color.cmaskAddress != 0u || color.fmaskAddress != 0u;
        out.colors.push_back(fact);
    }
    out.hasDepth = state.depth.has_value();
    out.depth = {};
    if (state.depth) {
        out.depth.format = static_cast<std::uint32_t>(state.depth->format);
        out.depth.samples = state.depth->samples;
        out.depth.viewClass = (state.depth->stencilAddress != 0u ? 1u : 0u) | (state.depth->htileStencil ? 2u : 0u) | (state.depth->lastSlice != state.depth->firstSlice ? 4u : 0u) | (depthRecord != nullptr ? 8u : 0u);
        out.depth.metadata = state.depth->htileAddress != 0u;
    }
    out.shape = (static_cast<std::uint64_t>(state.colors.size()) << 8u) | (state.depth ? 1u : 0u);
    for (const auto& color : state.colors) out.shape = out.shape * 0x100000001b3ull ^ (static_cast<std::uint64_t>(color.exportIndex) | (static_cast<std::uint64_t>(color.slot) << 8u));
}

inline RecordPlans::IndirectRules DrawRecorder::indirectRulesOf(const Pm4::DrawParameters& parameters, RecordPlans::Indirect indirect, bool checked) {
    RecordPlans::IndirectRules rules;
    rules.indirect = indirect;
    if (!parameters.indirect.has_value()) return rules;
    using Rule = Pm4::DrawParameters::IndirectDraw::Rule;
    const auto& args = *parameters.indirect;
    rules.indexed = parameters.indexed;
    rules.checked = checked;
    rules.recordBytes = args.recordBytes;
    rules.stride = args.stride;
    rules.vertexConstant = args.vertexRule == Rule::Constant;
    rules.instanceConstant = args.instanceRule == Rule::Constant;
    return rules;
}

inline void DrawRecorder::learnRecords(const std::vector<std::shared_ptr<Images::Surface>>& ownRecords) {
    if (!planned.tapping) return;
    planned.records.clear();
    for (const auto& record : ownRecords) {
        if (record != nullptr) planned.records.push_back({record, record->generation});
    }
}

inline void DrawRecorder::endTape(const Resolve::ResolvedDraw& work, bool recorded) {
    const auto kind = planned.dispatch ? RecordPlans::Kind::Dispatch : RecordPlans::Kind::Draw;
    const auto indirect = planned.dispatch ? RecordPlans::Indirect::None : planned.indirect.indirect;
    if (planned.tape && recorded && planned.tapeMiss == RecordPlans::Miss::None) {
        const auto hit = planned.partial ? RecordPlans::Hit::Partial : RecordPlans::Hit::Full;
        RecordPlans::NoteHit(kind, hit);
        if (indirect != RecordPlans::Indirect::None) RecordPlans::NoteIndirect(indirect, hit);
        return;
    }
    if (planned.tape) flushRunNotes(RecordPlans::Flush::Fallback);
    auto miss = planned.tapeMiss != RecordPlans::Miss::None ? planned.tapeMiss : planned.miss;
    if (miss == RecordPlans::Miss::None) miss = RecordPlans::Miss::Ineligible;
    RecordPlans::NoteHit(kind, RecordPlans::Hit::Miss, miss);
    if (indirect != RecordPlans::Indirect::None) RecordPlans::NoteIndirect(indirect, RecordPlans::Hit::Miss, miss);
    static_cast<void>(work);
}

inline void DrawRecorder::decidePlanned(const Resolve::ResolvedDraw& work, bool dispatch) {
    planned = {};
    RecordPlans::Note(RecordPlans::Count::Operations);
    const auto& facts = work.operation.structure;
    planned.active = true;
    planned.dispatch = dispatch;
    planned.work = &work;
    planned.queue = work.operation.queue;
    const auto opKey = facts.Present() ? facts.key : reinterpret_cast<std::uintptr_t>(work.lanePlan.get());
    const auto place = RecordPlans::SharedRuns().Note(planned.queue, facts.run, facts.ordinal, facts.position, opKey);
    planned.key = {reinterpret_cast<std::uintptr_t>(work.lanePlan.get()), work.operation.queue, place.prefix, facts.position};
    const auto frame = RecordPlans::Frame();
    auto& store = RecordPlans::Shared();
    if (work.lanePlan == nullptr) {
        planned.miss = RecordPlans::Miss::NoLanePlan;
        return;
    }
    if (!facts.Present()) {
        planned.miss = RecordPlans::Miss::Ineligible;
        return;
    }
    planned.generations = plannedGenerations();
    auto* plan = store.Find(planned.key, frame);
    const auto miss = RecordPlans::Admit(plan, dispatch, planned.generations);
    if (miss != RecordPlans::Miss::None) {
        planned.miss = miss;
        planned.learn = plan != nullptr || store.TakesKey(planned.key, frame);
        return;
    }
    planned.plan = plan;
    planned.replay = true;
}

inline void DrawRecorder::endPlanned(const Resolve::ResolvedDraw& work, bool recorded, std::uint64_t spent) {
    if (!planned.active) return;
    auto& runs = RecordPlans::SharedRuns();
    const auto frame = RecordPlans::Frame();
    endTape(work, recorded);
    if (recorded && planned.replay) {
        RecordPlans::Note(RecordPlans::Count::Replayed);
        runs.Outcome(planned.queue, RecordPlans::Miss::None);
        StageCosts::Note(StageCosts::Stage::RecordReplay, spent, 1u);
        if (planned.emitted && planned.emitting) {
            RecordPlans::NoteEmit(planned.dispatch ? RecordPlans::Kind::Dispatch : RecordPlans::Kind::Draw);
            StageCosts::Note(StageCosts::Stage::RecordEmit, spent, 1u);
        } else if (planned.relearnList && planned.listing && planned.plan != nullptr && !emitList.Empty()) {
            planned.plan->list = std::move(emitList);
            emitList.Clear();
            planned.plan->emitShape = planned.emitShape;
            mergeKnownPaths(*planned.plan);
        }
        planned = {};
        return;
    }
    const auto miss = planned.miss == RecordPlans::Miss::None ? RecordPlans::Miss::Ineligible : planned.miss;
    RecordPlans::NoteMiss(miss);
    runs.Outcome(planned.queue, miss);
    if (recorded && planned.learn) learnPlanned(work, frame);
    planned = {};
}

inline void DrawRecorder::emitFallback(RecordPlans::EmitMiss miss) {
    if (!planned.emitting) return;
    planned.emitting = false;
    planned.relearnList = true;
    RecordPlans::NoteEmitMiss(miss);
}

inline void DrawRecorder::beginEmit() {
    planned.listing = planned.tape || planned.tapping;
    planned.emitting = false;
    emitList.Clear();
    emitBatch.fill(0u);
    emitPatch.fill(0u);
    if (!planned.tape || !planned.replay || planned.plan == nullptr) return;
    planned.emitting = true;
    const bool objectsLive = planned.dispatch ? planned.plan->pipeline != nullptr : !planned.plan->drawPipeline.expired();
    if (planned.plan->list.Empty()) emitFallback(RecordPlans::EmitMiss::NoList);
    else if (!objectsLive) emitFallback(RecordPlans::EmitMiss::Objects);
}

inline std::optional<std::uint64_t> DrawRecorder::learnedInput(const RecordPlans::Plan& plan, RecordPlans::InputKind kind, std::uint32_t index) {
    for (const auto& input : plan.inputs) {
        if (input.kind == kind && input.index == index) return input.source;
    }
    return std::nullopt;
}

inline bool DrawRecorder::replaysInput(const Context& context, RecordPlans::InputKind kind, std::uint32_t index, std::uint64_t address, std::uint64_t bytes, InputSource& outSource, std::optional<DrawInput>& outInput) {
    if (!planned.emitting || planned.plan == nullptr) return false;
    const auto learned = learnedInput(*planned.plan, kind, index);
    if (!learned.has_value()) {
        emitFallback(RecordPlans::EmitMiss::InputClass);
        return false;
    }
    if (*learned == static_cast<std::uint64_t>(InputSource::Mirrored)) {
        InputSource resolved = InputSource::Refused;
        auto candidate = drawInput(context, address, bytes, resolved, kind == RecordPlans::InputKind::Vertex);
        if (candidate && resolved == InputSource::Mirrored) {
            outSource = InputSource::Mirrored;
            outInput = std::move(candidate);
            return true;
        }
        emitFallback(RecordPlans::EmitMiss::InputClass);
        return false;
    }
    if (*learned != static_cast<std::uint64_t>(InputSource::Written)) {
        emitDerived(RecordPlans::Piece::Input);
        return false;
    }
    if (DirectMemoryAliased_nid_postfix(static_cast<std::uintptr_t>(address), static_cast<std::size_t>(bytes))) {
        emitFallback(RecordPlans::EmitMiss::InputClass);
        return false;
    }
    auto& pages = MemoryCore::Get().Pages();
    RecordPlans::InputNow now;
    now.bytes = bytes;
    now.copyLimit = DrawInputs::InputCopyLimitBytes;
    if (bytes != 0u && now.copyLimit != 0u) {
        now.copyLimit = DrawInputs::InputCopyLimitBytes;
        now.noGpuOwned = pages.NoGpuOwnedIn(address, bytes);
        now.gpuPending = gpuPending(address, bytes) || (context.recorder != nullptr && context.recorder->PendingWriteOverlaps(address, static_cast<std::size_t>(bytes)));
        now.gpuWritten = pages.GpuWrittenIn(address, bytes);
    }
    if (RecordPlans::ReplaysInput(*learned, static_cast<std::uint64_t>(InputSource::Written), now)) {
        outSource = InputSource::Written;
        outInput = DrawInput{};
        return true;
    }
    emitFallback(RecordPlans::EmitMiss::InputClass);
    return false;
}

template <typename TIssue>
inline bool DrawRecorder::issueCommand(TIssue& issue, RecordPlans::Op op, std::span<const RecordPlans::Operand> operands, std::span<const std::byte> bytes) {
    if (operands.size() > emitValues.size()) return false;
    if (planned.listing && !emitList.Add(op, operands)) planned.listing = false;
    for (std::size_t index = 0; index < operands.size(); ++index) emitValues[index] = operands[index].value;
    return issue(RecordPlans::Issued{op, std::span<const std::uint64_t>(emitValues.data(), operands.size()), bytes});
}

inline void DrawRecorder::setsOperands(VkPipelineBindPoint point, VkPipelineLayout layout, std::uint32_t first, std::uint16_t batchSlot, VkDescriptorSet set, std::span<const std::uint32_t> offsets, std::uint16_t patchSlot) {
    emitOperands.clear();
    emitOperands.push_back(fixedOperand(static_cast<std::uint64_t>(point)));
    emitOperands.push_back(fixedOperand(handleBits(layout)));
    emitOperands.push_back(fixedOperand(first));
    emitOperands.push_back(batchOperand(batchSlot, handleBits(set)));
    emitOperands.push_back(fixedOperand(offsets.size()));
    for (std::size_t index = 0; index < offsets.size(); ++index) emitOperands.push_back(patchOperand(static_cast<std::uint16_t>(patchSlot + index), offsets[index]));
    emitBatch[batchSlot] = handleBits(set);
    for (std::size_t index = 0; index < offsets.size(); ++index) emitPatch[patchSlot + index] = offsets[index];
}

inline bool DrawRecorder::bindSets(PFN_vkCmdBindDescriptorSets bind, VkCommandBuffer commands, std::uint64_t serial, bool passOpen, std::span<const std::uint64_t> values) {
    if (values.size() < 5u || values.size() != 5u + values[4] || values[4] > 16u) return false;
    const auto point = static_cast<VkPipelineBindPoint>(values[0]);
    const auto layout = handleFrom<VkPipelineLayout>(values[1]);
    const auto first = static_cast<std::uint32_t>(values[2]);
    const auto set = handleFrom<VkDescriptorSet>(values[3]);
    const auto count = static_cast<std::uint32_t>(values[4]);
    if (point == VK_PIPELINE_BIND_POINT_GRAPHICS) {
        if (!passOpen || commands != lastGraphicsHeapCmd || serial != lastGraphicsHeapSerial || layout != lastGraphicsHeapLayout) {
            lastGraphicsHeapCmd = commands;
            lastGraphicsHeapSerial = serial;
            lastGraphicsHeapLayout = VK_NULL_HANDLE;
            lastGraphicsHeapSet = VK_NULL_HANDLE;
        }
        if (first == ShaderRecompiler::RuntimeAbi::DirectHeapSet && count == 0u) {
            if (passOpen && layout == lastGraphicsHeapLayout && set == lastGraphicsHeapSet) return true;
            lastGraphicsHeapLayout = layout;
            lastGraphicsHeapSet = set;
        }
    }
    std::array<std::uint32_t, 16> offsets{};
    for (std::uint32_t index = 0; index < count; ++index) offsets[index] = static_cast<std::uint32_t>(values[5u + index]);
    bind(commands, point, layout, first, 1, &set, count, count != 0u ? offsets.data() : nullptr);
    return true;
}

inline void DrawRecorder::mergeKnownPaths(RecordPlans::Plan& plan) const {
    for (const auto& [index, path] : planned.knownPaths) {
        const auto found = std::ranges::find_if(plan.knownPaths, [&](const auto& entry) { return entry.first == index; });
        if (found != plan.knownPaths.end()) found->second = path;
        else plan.knownPaths.emplace_back(index, path);
    }
}

inline void DrawRecorder::learnPlanned(const Resolve::ResolvedDraw& work, std::uint64_t frame) {
    const bool complete = planned.dispatch ? planned.pipeline != nullptr : planned.pipelineHash != 0u && !planned.drawPipeline.expired() && planned.vertexInput != nullptr && planned.masked != nullptr;
    if (!complete || work.lanePlan == nullptr) return;
    RecordPlans::Plan plan;
    plan.key = planned.key;
    plan.lanePlan = work.lanePlan;
    plan.dispatch = planned.dispatch;
    plan.generations = planned.generations;
    plan.pipeline = std::move(planned.pipeline);
    plan.drawPipeline = planned.drawPipeline;
    plan.vertexInput = std::move(planned.vertexInput);
    plan.vertexAlignments = planned.vertexAlignments;
    plan.vertexAlignmentCount = planned.vertexAlignmentCount;
    plan.vertexAlignmentsValid = planned.vertexAlignmentsValid;
    plan.vertexZeroNullMask = planned.vertexZeroNullMask;
    plan.vertexFormatKey = planned.vertexFormatKey;
    plan.pipelineHash = planned.pipelineHash;
    plan.mainLayout = planned.mainLayout;
    plan.fragmentLayout = planned.fragmentLayout;
    plan.masked = std::move(planned.masked);
    plan.indirect = planned.indirect;
    if (planned.listing && !emitList.Empty()) {
        plan.list = std::move(emitList);
        emitList.Clear();
        plan.emitShape = planned.emitShape;
        plan.knownPaths = planned.knownPaths;
    }
    if (planned.tapping) {
        plan.taped = true;
        plan.stamp = tapeStamp();
        plan.records = std::move(planned.records);
        plan.inputs = learnedInputs;
        if (!planned.dispatch) {
            if (planned.facts == nullptr) return;
            plan.targets = *planned.facts;
            plan.targetsValue = planned.factsValue;
            plan.keyShape = planned.keyShape;
            plan.passInputs = planned.passInputs;
            plan.pass = planned.pass;
        }
    }
    static_cast<void>(RecordPlans::Shared().Learn(std::move(plan), frame));
}

}

}
