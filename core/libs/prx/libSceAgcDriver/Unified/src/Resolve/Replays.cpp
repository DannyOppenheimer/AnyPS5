#include "prx/libSceAgcDriver/Unified/src/Resolve/Resolver.hpp"

namespace AgcDriver::Unified::Resolve {

namespace {

inline Resolver::PlanAttempt Resolver::attemptReplay(const Operation& operation, const ResolveInput& state, bool dispatch, bool repeated, const Pm4::DrawParameters* packs) {
    PlanAttempt attempt;
    const auto started = std::chrono::steady_clock::now();
    const auto frame = Plans::Frame();
    const auto patch = state.Patch();
    auto miss = Plans::Miss::NoPlan;
    auto check = Plans::Check::Count;
    std::shared_ptr<const Plans::Plan> used;
    if (const auto gate = Plans::Gate(operation, patch.size()); gate != Plans::Miss::None) {
        miss = gate;
    } else {
        const auto found = Plans::Lookup(operation.structure.key, frame);
        if (found.poisoned) {
            miss = Plans::Miss::Poisoned;
        } else if (found.Refusal() != nullptr) {
            miss = Plans::Miss::Unplanned;
        } else {
            attempt.learn = true;
            if (found.held != nullptr && memo != nullptr) {
                struct SharedInputs {
                    Plans::DrawInputs inputs;
                    ReadLists::WordMemo words;
                    Plans::Candidates candidates;
                };
                static FastTls<SharedInputs> sharedInputs;
                auto& shared = sharedInputs.Get();
                shared.inputs.Begin(&operation.draw);
                shared.words.Begin();
                ReadLists::GuestPageCache cache;
                cache.memo = &shared.words;
                Plans::Live live;
                live.inputs = &shared.inputs;
                live.operation = &operation;
                live.patch = patch;
                live.shader = &state.Shader();
                live.registry = state.CurrentSubmission()->shaders.get();
                live.lookup = &Resolver::lookupProgram;
                live.bufferUses = &Resolver::bufferUses;
                live.imageSpan = &Resolver::decodedSpanCached;
                live.reader = ReadLists::GuestReader(&cache);
                live.cache = &cache;
                live.allocationsGeneration = GuestAllocations::GuestAllocationsGeneration_nid_postfix();
                live.storageWrittenVersion = storageWrittenVersion.load(std::memory_order_relaxed);
                live.now = memo->Now();
                Plans::Select(found, live, shared.candidates);
                for (std::size_t index = 0; index < shared.candidates.size(); ++index) {
                    const auto& plan = *shared.candidates[index].plan;
                    ResolvedDraw out;
                    auto failed = Plans::Check::Count;
                    bool moved = false;
                    const auto result = Plans::Replay(*plan, live, out, failed, &moved);
                    if (result == Plans::Miss::None) {
                        if (moved) Plans::Note(Plans::Count::TargetsMoved);
                        if (RecordPlans::Enabled()) out.lanePlan = plan;
                        if (!dispatch || DrawPacks::TakesDispatch(out)) DrawChain::CollectReadPages(out);
                        if (packs != nullptr) attempt.packed = DrawPacks::Add(out, *packs);
                        else if (dispatch) attempt.packed = DrawPacks::AddDispatch(out);
                        if (Touches::Enabled()) {
                            if (attempt.packed) DrawPacks::CollectTouches(attempt.packed, out);
                            else Touches::Collect(out);
                        }
                        attempt.resolved = std::make_shared<const ResolvedDraw>(std::move(out));
                        used = plan;
                        miss = Plans::Miss::None;
                        break;
                    }
                    if (index == 0u) {
                        miss = result;
                        check = failed;
                    }
                }
            }
        }
    }
    if (attempt.resolved != nullptr) {
        attempt.learn = false;
        Plans::Touch(*used, frame);
        if (Downgrades::Active()) {
            for (const auto& stage : used->stages) {
                if (stage.learn.samplerDowngrades.empty()) continue;
                const Downgrades::ProgramScope programScope(stage.program.codeAddress);
                for (const auto& [code, message] : stage.learn.samplerDowngrades) Downgrades::NoteCurrent(Downgrades::Kind::SamplerMode, code, message);
            }
        }
    } else if (miss == Plans::Miss::GpuOwned) {
        attempt.learn = false;
    }
    if (miss == Plans::Miss::Check && check != Plans::Check::Count) Plans::NoteCheck(check);
    if (attempt.learn) attempt.patch.assign(patch.begin(), patch.end());
    if (repeated && miss == Plans::Miss::None) return attempt;
    if (miss != Plans::Miss::GpuWritten && Plans::IsIndirectDraw(operation)) Plans::Note(miss == Plans::Miss::None ? Plans::Count::IndirectReplayed : Plans::Count::IndirectMissed);
    Plans::Note(miss);
    StageCosts::Note(StageCosts::Stage::Replay, elapsed(started), miss == Plans::Miss::None ? 1u : 0u);
    return attempt;
}

inline void Resolver::takeAttempt(BuiltDrawJob& job, PlanAttempt attempt) {
    job.learn = attempt.learn;
    job.patch = std::move(attempt.patch);
}

inline void Resolver::finishReplayed(const Operation& operation, const ResolvedDraw& draw, bool dispatch) {
    if (!dispatch) noteTargetWrites(std::span<const GuestUse>(draw.uses).subspan(draw.targetBegin, draw.targetEnd - draw.targetBegin));
    noteWriters(operation, &draw);
    const auto device = attachedShared.load(std::memory_order_acquire);
    const auto* bound = context.get();
    if (device == nullptr || bound == nullptr) return;
    if (dispatch) Record::PrebuildDispatch(*bound, *device, draw);
    else static_cast<void>(Record::RecordDrawPipelinePending(*bound, draw, false));
}

inline void Resolver::pushReplayed(const Operation& operation, const ResolveInput& state, std::shared_ptr<const ResolvedDraw> resolved, bool dispatch, std::shared_ptr<EarlyDispatch> early, DrawPacks::Reference packed) {
    const auto queue = operation.queue;
    auto item = loopItem(operation, resolved, state);
    item.early = std::move(early);
    item.pack = std::move(packed.pack);
    item.packDraw = packed.index;
    if (queue < FastQueueCounts && inFlightQueueCounts[queue].load(std::memory_order_acquire) == 0u) {
        finishReplayed(operation, *resolved, dispatch);
        Loop::QueueFor(queue).Push(std::move(item));
        notePushed(operation);
        return;
    }
    struct Pending {
        Resolver* resolver;
        std::uint32_t queue;
    } pending{this, queue};
    const auto builds = [](void* raw) {
        auto& self = *static_cast<Pending*>(raw);
        if (self.queue < FastQueueCounts) return self.resolver->pendingQueueCounts[self.queue].load(std::memory_order_acquire) != 0u;
        std::lock_guard pendingLock(self.resolver->pendingMutex);
        const auto found = self.resolver->pendingBuilds.find(self.queue);
        return found != self.resolver->pendingBuilds.end() && !found->second.empty();
    };
    Plans::PushInOrder(commitMutexFor(queue), +builds, &pending, [&] {
        auto job = newJob(queue);
        job->passthrough = true;
        job->replayed = true;
        job->dispatch = dispatch;
        job->item = std::move(item);
        job->done.store(true, std::memory_order_release);
        {
            std::lock_guard pendingLock(pendingMutex);
            pushPendingLocked(queue, std::move(job));
        }
        askCommit(queue);
    }, [&] {
        finishReplayed(operation, *resolved, dispatch);
        Loop::QueueFor(queue).Push(std::move(item));
        notePushed(operation);
    });
}

inline void Resolver::learnPlan(const BuiltDrawJob& job, const ResolvedDraw& draw) {
    const auto frame = Plans::Frame();
    const auto key = job.operation.structure.key;
    const auto refuse = [&](const char* reason) {
        Plans::Note(Plans::Count::Refused);
        Plans::NoteRefusal(reason);
        auto marker = std::make_shared<Plans::Plan>();
        marker->key = key;
        marker->dispatch = job.dispatch;
        marker->refusal = reason;
        marker->until = frame + Plans::RefusalFrames;
        marker->bytes = sizeof(Plans::Plan);
        Plans::Store(std::move(marker), frame);
    };
    if (!draw.complete) return refuse("incomplete");
    if (job.learned.size() != draw.stages.size() || draw.stages.empty()) return refuse("stages not learned");
    if (job.patch.size() != job.operation.structure.patchCount) return refuse("patch truncated");
    auto plan = std::make_shared<Plans::Plan>();
    plan->key = key;
    plan->dispatch = job.dispatch;
    plan->patchCount = static_cast<std::uint32_t>(job.patch.size());
    Plans::LearnPatch(*plan, job.patch);
    std::vector<Plans::StageSource> sources;
    if (job.dispatch) {
        if (draw.stages.size() != 1u || job.Programs().computeSnapshot == nullptr || !job.Programs().compute.has_value()) return refuse("dispatch without its program");
        plan->compute = job.Programs().compute;
        auto applied = *job.Programs().compute;
        ApplyPartialThreads(applied, job.operation.dispatch, job.state.Shader());
        plan->partialThreads = applied.partialThreads;
        Plans::StageSource source;
        source.snapshot = job.Programs().computeSnapshot;
        source.address = draw.stages.front().program.codeAddress;
        source.type = 0u;
        source.resourceRegister = 0x213u;
        source.userDataBase = 0x240u;
        source.compute = true;
        sources.push_back(std::move(source));
    } else {
        const auto& decode = job.Programs().decode;
        const auto& stages = decode.state.stages;
        if (stages.tessellationGeometry) return refuse("tessellation with geometry");
        if (decode.programs.size() != draw.stages.size()) return refuse("program count");
        for (const auto& program : decode.programs) {
            if (program.snapshot == nullptr) return refuse("program without a snapshot");
            if (program.merged && !stages.tessellation && !stages.mesh) return refuse("merged program");
            if (program.tailContinuation != nullptr) return refuse("user data tail continuation");
            const auto stage = program.binary.stage;
            const bool tessellates = stages.tessellation && (stage == ShaderRecompiler::ShaderStage::Local || stage == ShaderRecompiler::ShaderStage::TessellationControl || stage == ShaderRecompiler::ShaderStage::TessellationEvaluation);
            const bool meshes = stages.mesh && stage == ShaderRecompiler::ShaderStage::Mesh;
            if (!tessellates && !meshes && stage != ShaderRecompiler::ShaderStage::Vertex && stage != ShaderRecompiler::ShaderStage::Fragment) return refuse("stage kind");
            Plans::StageSource source;
            source.snapshot = program.snapshot;
            source.address = program.binary.codeAddress;
            source.type = tessellates || meshes ? program.snapshot->type : stage == ShaderRecompiler::ShaderStage::Fragment ? 1u : 2u;
            source.resourceRegister = program.resourceRegister;
            source.userDataBase = program.userDataBase;
            source.hiddenUserWords = 8u - std::min(program.firstUserSgpr, 8u);
            source.nullPixel = program.nullPixel;
            source.mergedPointer = program.merged ? program.mergedPointer : 0u;
            source.mergedPointerRequired = program.merged && program.mergedPointerRequired;
            source.readsIndices = meshes;
            source.decodesVertex = stage != ShaderRecompiler::ShaderStage::Fragment;
            if (job.submission == nullptr || job.submission->shaders == nullptr || lookupProgram(job.submission->shaders.get(), source.address, source.type) != program.snapshot) return refuse("program snapshot not stable");
            sources.push_back(std::move(source));
        }
        if (draw.state == nullptr) return refuse("no state");
        plan->targetUses.assign(draw.uses.begin() + static_cast<std::ptrdiff_t>(draw.targetBegin), draw.uses.begin() + static_cast<std::ptrdiff_t>(draw.targetEnd));
        plan->state = draw.state;
        plan->instancePatches = Plans::InstancePatches(*draw.state, job.operation.draw);
        Plans::OverlapPattern(draw, plan->overlaps);
    }
    for (std::size_t index = 0; index < draw.stages.size(); ++index) {
        const auto& resolved = draw.stages[index];
        const auto& learned = job.learned[index];
        if (!learned.plannable) return refuse(learned.refusal != nullptr ? learned.refusal : "stage not plannable");
        if (resolved.program.readList == nullptr) return refuse("stage without a read list");
        const bool servedTable = resolved.tableMap != nullptr && resolved.tableMap == servedTableMap();
        if (resolved.tableMap != nullptr && !servedTable) return refuse("image tables");
        if (!resolved.program.targetMerges.empty()) return refuse("target merges");
        if (resolved.program.capture == nullptr || resolved.program.variant == nullptr || resolved.program.result == nullptr) return refuse("stage without its program");
        if (resolved.program.stage != (job.dispatch ? ShaderRecompiler::ShaderStage::Compute : job.Programs().decode.programs[index].binary.stage) || resolved.program.codeAddress != sources[index].address) return refuse("stage order");
        bool allDirectImagesDeferred = learned.owners.empty() && !resolved.deferredImages.empty();
        std::vector<std::uint16_t> deferredImageIndex;
        std::vector<std::uint16_t> deferredUseIndex;
        if (allDirectImagesDeferred) {
            const auto imageCount = resolved.program.capture->snapshot.images.size();
            deferredImageIndex.reserve(resolved.deferredImages.size());
            deferredUseIndex.reserve(resolved.deferredImages.size());
            std::vector<std::uint8_t> useClaimed(learned.imageUses.size(), 0u);
            for (const auto& deferred : resolved.deferredImages) {
                if ((deferred.request.flags & Heap::RequestFlag::Written) != 0u || deferred.request.resource >= imageCount || deferred.request.resource > 0xfffeu) {
                    allDirectImagesDeferred = false;
                    break;
                }
                deferredImageIndex.push_back(static_cast<std::uint16_t>(deferred.request.resource));
                std::uint16_t matchedUse = 0xffffu;
                try {
                    const auto baseAddr = Graphics::DecodeTextureResource(deferred.request.words).baseAddress;
                    if (baseAddr != 0u) {
                        const bool isWrite = (deferred.request.flags & Heap::RequestFlag::Written) != 0u;
                        for (std::size_t u = 0; u < learned.imageUses.size() && u <= 0xfffeu; ++u) {
                            if (useClaimed[u] == 0u && learned.imageUses[u].memory.address == baseAddr && learned.imageUses[u].write == isWrite) {
                                useClaimed[u] = 1u;
                                matchedUse = static_cast<std::uint16_t>(u);
                                break;
                            }
                        }
                    }
                } catch (const std::exception&) {
                }
                if (matchedUse == 0xffffu) {
                    allDirectImagesDeferred = false;
                    break;
                }
                deferredUseIndex.push_back(matchedUse);
            }
            if (allDirectImagesDeferred && !std::ranges::all_of(useClaimed, [](std::uint8_t claimed) { return claimed != 0u; })) {
                allDirectImagesDeferred = false;
            }
            if (!allDirectImagesDeferred) {
                deferredImageIndex.clear();
                deferredUseIndex.clear();
            }
        }
        plan->stages.push_back({std::move(sources[index]), resolved.program, resolved.slots, resolved.deferredImages, learned, resolved.tableMap, allDirectImagesDeferred, std::move(deferredImageIndex), std::move(deferredUseIndex)});
    }
    plan->layout = draw.layout;
    Plans::Choose(*plan);
    plan->bytes = Plans::EstimateBytes(*plan);
    Plans::Note(Plans::Count::Learned);
    if (Plans::IsIndirectDraw(job.operation)) Plans::Note(Plans::Count::IndirectLearned);
    Plans::Store(std::move(plan), frame);
}

inline bool Resolver::deferBehindBuilds(const Operation& operation, const ResolveInput& state) {
    if (operation.queue < FastQueueCounts && pendingQueueCounts[operation.queue].load(std::memory_order_acquire) == 0u) return false;
    {
        std::lock_guard pendingLock(pendingMutex);
        auto found = pendingBuilds.find(operation.queue);
        if (found == pendingBuilds.end() || found->second.empty()) return false;
    }
    auto job = newJob(operation.queue);
    job->passthrough = true;
    job->done.store(true, std::memory_order_release);
    job->item = loopItem(operation, nullptr, state);
    {
        std::lock_guard pendingLock(pendingMutex);
        pushPendingLocked(operation.queue, std::move(job));
    }
    askCommit(operation.queue);
    return true;
}

}

}
