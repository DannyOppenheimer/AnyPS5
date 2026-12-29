#include "prx/libSceAgcDriver/Unified/src/Resolve/Resolver.hpp"

namespace AgcDriver::Unified::Resolve {

namespace {

constexpr std::uint64_t FastSweepMisses = 4096;

class KnownBufferAnalyzer {
public:
    static KnownBufferAnalyzer& Get() {
        static auto* analyzer = new KnownBufferAnalyzer;
        return *analyzer;
    }

    void Submit(const ShaderRecompiler::SharedSpirv& spirv, std::uint32_t knownDword, std::uint32_t knownCount, std::vector<Unified::KnownBufferGuestBase> guestBases) {
        std::lock_guard lock(mutex);
        if (!started) {
            std::thread([this] {
                AgcDriver::DriverDetail::NameDriverThread("rc analysis");
                run();
            }).detach();
            started = true;
        }
        queue.push_back({spirv, knownDword, knownCount, std::move(guestBases)});
        cv.notify_one();
    }

private:
    struct Job {
        ShaderRecompiler::SharedSpirv spirv;
        std::uint32_t knownDword = 0;
        std::uint32_t knownCount = 0;
        std::vector<Unified::KnownBufferGuestBase> guestBases;
    };

    void run() {
        for (;;) {
            std::optional<Job> job;
            {
                std::unique_lock lock(mutex);
                cv.wait(lock, [&] { return !queue.empty(); });
                job.emplace(std::move(queue.front()));
                queue.pop_front();
            }
            try {
                static_cast<void>(Unified::ShaderAnalyzeKnownBuffers(job->spirv, job->knownDword, job->knownCount, job->guestBases));
            } catch (const std::exception& error) {
                std::fprintf(stderr, "[recode-resolve] shader analysis ahead failed: %s\n", error.what());
            }
        }
    }

    SrwMutex mutex;
    SrwCondVar cv;
    std::deque<Job> queue;
    bool started = false;
};

inline std::shared_ptr<const ResolvedDraw> Resolver::resolve(const Operation& operation, const ResolveInput& state) {
    totals.draws++;
    const auto* submission = state.CurrentSubmission();
    if (refill == nullptr || submission == nullptr || submission->shaders == nullptr) {
        totals.noDevice++;
        noteRefusal("no device");
        return nullptr;
    }
    const auto started = std::chrono::steady_clock::now();
    std::string reason;
    ProgramSet programs;
    const ProgramInputs inputs{state.Live(), *submission->shaders, *context, target, fixedSlots, &templates};
    const bool built = BuildPrograms(inputs, operation.draw, programs, reason);
    for (std::size_t phase = 0; phase < PhaseCount; ++phase) totals.phases[phase] += programs.nanoseconds[phase];
    if (!built) {
        std::vector<GuestUse> targets;
        TargetUses(state.Live(), targets);
        noteTargetWrites(targets);
        refuse(totals, reason);
        noteProgram(totals.programNanoseconds, started);
        return nullptr;
    }
    const auto slotsStarted = std::chrono::steady_clock::now();
    noteProgram(totals.programNanoseconds, started);
    if (!firstBuilt) {
        firstBuilt = true;
        std::fprintf(stderr, "[recode-resolve] first program set: %zu stages\n", programs.stages.size());
    }
    ResolvedDraw draw{operation, {}, {}, true};
    const auto& facts = operation.draw;
    if (facts.indexed && facts.indexAddress != 0u) draw.uses.push_back({facts.indexAddress, static_cast<std::uint64_t>(facts.indexCount) * facts.indexSize, false});
    if (facts.indirect) {
        totals.indirect++;
        if (facts.indirectAddress != 0u && facts.indirectBytes != 0u) draw.uses.push_back({facts.indirectAddress, facts.indirectBytes, false});
        else draw.complete = false;
        if (facts.countAddress != 0u) draw.uses.push_back({facts.countAddress, sizeof(std::uint32_t), false});
    }
    draw.decodeReads = programs.decodeReads;
    for (const auto& [address, size] : draw.decodeReads) {
        if (address != 0u && size != 0u) draw.uses.push_back({address, size, false});
    }
    const auto beforeTargets = draw.uses.size();
    TargetUses(programs.decode.state, draw.uses);
    noteTargetWrites(std::span<const GuestUse>(draw.uses).subspan(beforeTargets));
    totals.targetUses += draw.uses.size() - beforeTargets;
    draw.targetBegin = beforeTargets;
    draw.targetEnd = draw.uses.size();
    draw.state = std::make_shared<const Graphics::State>(programs.decode.state);
    draw.offsets = frontOffsets(programs);
    return resolveStages(totals, std::move(draw), programs, inputs.queue, beforeTargets, slotsStarted);
}

inline std::shared_ptr<const ResolvedDraw> Resolver::resolveDispatch(const Operation& operation, const ResolveInput& state) {
    dispatchTotals.draws++;
    const auto* submission = state.CurrentSubmission();
    if (refill == nullptr || submission == nullptr || submission->shaders == nullptr) {
        dispatchTotals.noDevice++;
        noteRefusal("no device");
        return nullptr;
    }
    const auto started = std::chrono::steady_clock::now();
    std::string reason;
    ProgramSet programs;
    ProgramInputs inputs{state.Live(), *submission->shaders, *context, target, fixedSlots, &templates};
    inputs.computeWave32 = &computeWave32;
    inputs.computeWave64 = &computeWave64;
    const bool built = BuildComputeProgram(inputs, operation.dispatch, programs, reason);
    for (std::size_t phase = 0; phase < PhaseCount; ++phase) dispatchTotals.phases[phase] += programs.nanoseconds[phase];
    noteProgram(dispatchTotals.programNanoseconds, started);
    if (!built) {
        refuse(dispatchTotals, reason);
        return nullptr;
    }
    const auto slotsStarted = std::chrono::steady_clock::now();
    ResolvedDraw dispatch{operation, {}, {}, true};
    const auto& facts = operation.dispatch;
    if (facts.indirect) {
        dispatchTotals.indirect++;
        if (facts.indirectAddress != 0u) dispatch.uses.push_back({facts.indirectAddress, 3u * sizeof(std::uint32_t), false});
        else dispatch.complete = false;
    }
    dispatch.decodeReads = programs.decodeReads;
    for (const auto& [address, size] : dispatch.decodeReads) {
        if (address != 0u && size != 0u) dispatch.uses.push_back({address, size, false});
    }
    const auto beforeTargets = dispatch.uses.size();
    auto resolved = resolveStages(dispatchTotals, std::move(dispatch), programs, inputs.queue, beforeTargets, slotsStarted);
    return resolved;
}

inline void Resolver::prepareAnalysis(const StageProgram& stage) {
    if (stage.result == nullptr || stage.variant == nullptr) return;
    struct Prepared {
        const void* result = nullptr;
        const void* variant = nullptr;
        const void* plan = nullptr;
    };
    static FastTls<std::array<Prepared, 1024>> preparedTls;
    const auto* plan = stage.capture != nullptr ? stage.capture->plan.get() : nullptr;
    const auto mixed = (static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(stage.result.get())) * 0x9e3779b97f4a7c15ull) ^ (static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(stage.variant.get())) * 0xbf58476d1ce4e5b9ull) ^ (static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(plan)) * 0x94d049bb133111ebull);
    auto& entry = preparedTls.Get()[static_cast<std::size_t>(mixed >> 54u)];
    if (entry.result == stage.result.get() && entry.variant == stage.variant.get() && entry.plan == plan) return;
    const auto& bindings = stage.variant->info.bindings;
    KnownBufferAnalyzer::Get().Submit(stage.result->spirv, bindings.KnownBufferDword(), bindings.knownBufferCount, Unified::CollectKnownBufferGuestBases(stage.variant->info, plan));
    entry = {stage.result.get(), stage.variant.get(), plan};
}

inline void Resolver::prepareTables(ProgramSet& programs) {
    for (const auto& stage : programs.stages) prepareAnalysis(stage);
    for (auto& stage : programs.stages) {
        if (stage.capture == nullptr || stage.variant == nullptr || stage.result == nullptr || !stage.result->directHeap) continue;
        const auto memoKey = stage.variant->artifact.variantId;
        const auto& snapshot = stage.capture->snapshot;
        if (memoKey == 0u || snapshot.tables.tables.empty()) continue;
        if (std::ranges::none_of(stage.result->bindings, [](const ShaderRecompiler::DescriptorBinding& binding) { return binding.role == ShaderRecompiler::DescriptorRole::ImageTableMap; })) continue;
        try {
            const auto& info = stage.variant->info.info;
            auto found = resolutions.FindPrepared(info, snapshot, memoKey, [&] { return ShaderRecompiler::ResourceMaterializer::ResolveImageTablesShared(info, snapshot, memoKey); }, Tables::PrepareTables);
            stage.tables = std::move(found.tables);
            stage.preparedTables = std::move(found.prepared);
        } catch (const std::exception&) {
            stage.tables = nullptr;
            stage.preparedTables = nullptr;
        }
    }
}

inline std::shared_ptr<const ResolvedDraw> Resolver::resolveStages(Totals& counts, ResolvedDraw draw, ProgramSet& programs, const QueueState& queue, std::size_t beforeTargets, std::chrono::steady_clock::time_point slotsStarted, std::vector<Plans::StageLearn>* learned) {
    if (learned != nullptr) learned->clear();
    std::string reason;
    const auto beforeBuffers = draw.uses.size();
    const auto placeholdersBefore = refill->Counts().placeholders;
    auto& imageUses = imageUsesScratch;
    auto& tableUses = tableUsesScratch;
    imageUses.clear();
    tableUses.clear();
    std::uint64_t tablePlaceholdersHere = 0;
    for (auto& stage : programs.stages) {
        const Downgrades::ProgramScope programScope(stage.codeAddress);
        const auto builtTables = std::exchange(stage.tables, nullptr);
        const auto preparedTables = std::exchange(stage.preparedTables, nullptr);
        const bool canFastStage = programs.borderColors.empty() && stage.targetMerges.empty() && stage.capture != nullptr && stage.variant != nullptr && stage.result != nullptr;
        const auto* capturePtr = stage.capture.get();
        const auto* variantPtr = stage.variant.get();
        const auto* resultPtr = stage.result.get();
        const std::size_t fastStageSlot = ((reinterpret_cast<std::uintptr_t>(capturePtr) >> 6u) ^ (reinterpret_cast<std::uintptr_t>(variantPtr) >> 6u) ^ (reinterpret_cast<std::uintptr_t>(resultPtr) >> 6u)) & (fastStages.size() - 1u);
        if (!canFastStage) counts.fastStageWhy[0]++;
        if (canFastStage) {
            auto& entry = fastStages[fastStageSlot];
            bool fastHit = entry.capturePtr == capturePtr && entry.variantPtr == variantPtr && entry.resultPtr == resultPtr && entry.allowStorage == true && !entry.capture.expired() && !entry.variant.expired() && !entry.result.expired();
            if (entry.capturePtr == nullptr) counts.fastStageWhy[1]++;
            else if (entry.capturePtr != capturePtr && entry.variantPtr == variantPtr && entry.resultPtr == resultPtr) counts.fastStageWhy[2]++;
            else if (entry.capturePtr != capturePtr) counts.fastStageWhy[3]++;
            else if (!fastHit) counts.fastStageWhy[4]++;
            const bool pointersMatched = fastHit;
            if (fastHit && !entry.nonDeferredImageSpans.empty()) {
                if (entry.storageWrittenVersion != storageWrittenVersion.load(std::memory_order_relaxed)) {
                    fastHit = false;
                } else {
                    const auto now = memo->Now();
                    if (now.shared != entry.stamps.shared || now.images != entry.stamps.images) {
                        for (const auto& span : entry.nonDeferredImageSpans) {
                            if (Events::Shared().ChangedSince(span.address, span.bytes, entry.stamps.shared) || Events::Images().ChangedSince(span.address, span.bytes, entry.stamps.images)) {
                                fastHit = false;
                                break;
                            }
                        }
                    }
                }
            }
            std::vector<std::shared_ptr<const void>> lockedOwners;
            if (fastHit) {
                lockedOwners.reserve(entry.owners.size());
                for (const auto& weakOwner : entry.owners) {
                    auto locked = weakOwner.lock();
                    if (locked == nullptr) {
                        fastHit = false;
                        break;
                    }
                    lockedOwners.push_back(std::move(locked));
                }
            }
            if (pointersMatched && !fastHit) counts.fastStageWhy[4]++;
            if (fastHit) {
                counts.fastStageHits++;
                if (Downgrades::Active()) {
                    for (const auto& [code, message] : entry.samplerDowngrades) Downgrades::NoteCurrent(Downgrades::Kind::SamplerMode, code, message);
                }
                draw.uses.insert(draw.uses.end(), entry.bufferUses.begin(), entry.bufferUses.end());
                ResolvedStage resolved{std::move(stage), entry.slots, {}, std::move(lockedOwners), entry.deferredImages, entry.knownBuffers};
                if (!PatchSlots(*resolved.program.result, resolved.slots, resolved.program.words, reason)) {
                    refuse(counts, reason);
                    noteSlots(counts, slotsStarted);
                    return nullptr;
                }
                imageUses.insert(imageUses.end(), entry.imageUses.begin(), entry.imageUses.end());
                counts.slots += resolved.slots.size();
                const auto beforeStageTableUses = tableUses.size();
                std::uint64_t stageTablePlaceholders = 0;
                if (entry.gpuServed) {
                    if (entry.hasTableMap) resolved.tableMap = servedTableMap();
                    counts.tableStages++;
                } else if (entry.hasTableMap) {
                    const auto partStarted = std::chrono::steady_clock::now();
                    const auto tablePlaceholders = refill->Counts().placeholders;
                    const auto mirrorsBefore = mirror->Counts();
                    if (entry.tables != nullptr) resolved.tableMap = mirror->Build(entry.tables, reason, &tableUses);
                    const auto mirrorSpent = elapsed(partStarted);
                    counts.mirrorNanoseconds += mirrorSpent;
                    const auto mirrorsAfter = mirror->Counts();
                    if (mirrorsAfter.unchanged != mirrorsBefore.unchanged) counts.mirrorUnchangedNanoseconds += mirrorSpent;
                    else if (mirrorsAfter.inPlace != mirrorsBefore.inPlace) counts.mirrorInPlaceNanoseconds += mirrorSpent;
                    if (resolved.tableMap == nullptr) {
                        refuse(counts, reason);
                        noteSlots(counts, slotsStarted);
                        return nullptr;
                    }
                    stageTablePlaceholders = refill->Counts().placeholders - tablePlaceholders;
                    tablePlaceholdersHere += stageTablePlaceholders;
                    counts.tableStages++;
                }
                if (learned != nullptr) {
                    Plans::StageLearn learn;
                    const bool badTable = entry.hasTableMap && !entry.gpuServed && (stageTablePlaceholders != 0u || resolved.tableMap == nullptr || !resolved.tableMap->owners.empty());
                    learn.refusal = badTable ? "image table owners" : nullptr;
                    learn.plannable = learn.refusal == nullptr;
                    if (entry.gpuServed && learn.plannable) {
                        if (auto* table = GpuImages::Installed(); table != nullptr) table->NoteEligible(false, true);
                    }
                    learn.stamps = entry.stamps;
                    learn.storageWrittenVersion = entry.storageWrittenVersion;
                    learn.owners = entry.owners;
                    learn.imageUses = entry.imageUses;
                    if (entry.hasTableMap && !entry.gpuServed) learn.tableUses.assign(tableUses.begin() + static_cast<std::ptrdiff_t>(beforeStageTableUses), tableUses.end());
                    learn.imageSpans = entry.nonDeferredImageSpans;
                    learn.samplerDowngrades = entry.samplerDowngrades;
                    learned->push_back(std::move(learn));
                }
                draw.stages.push_back(std::move(resolved));
                continue;
            }
        }
        const auto beforeStageUses = draw.uses.size();
        const auto beforeStageImageUses = imageUses.size();
        const auto stagePlaceholdersBefore = refill->Counts().placeholders;
        const auto beforeStamps = memo->Now();
        const auto beforeStorageVer = storageWrittenVersion.load(std::memory_order_relaxed);
        auto partStarted = std::chrono::steady_clock::now();
        std::vector<KnownBufferMemo> knownMemo;
        bufferUses(stage.variant, stage.capture->plan, stage.capture->snapshot, draw.uses, &knownMemo);
        counts.bufferNanoseconds += elapsed(partStarted);
        partStarted = std::chrono::steady_clock::now();
        auto& requests = requestsScratch;
        requests.clear();
        if (stage.result->directHeap) {
            Heap::SlotStatistics statistics;
            const ShaderRecompiler::ResourceSnapshot* snapshot = &stage.capture->snapshot;
            ShaderRecompiler::ResourceSnapshot merged;
            if (!stage.targetMerges.empty() && snapshot->images.size() + stage.targetMerges.size() == stage.variant->info.info.images.size()) {
                merged = *snapshot;
                for (const auto& words : stage.targetMerges) {
                    ShaderRecompiler::DescriptorValue descriptor;
                    std::ranges::copy(words, descriptor.dwords.begin());
                    descriptor.dwordCount = 8u;
                    descriptor.availableDwordMask = 0xffu;
                    merged.images.push_back(descriptor);
                }
                snapshot = &merged;
            }
            if (!Heap::BuildSlotRequests(stage.variant->info, *snapshot, requests, statistics, reason, true)) {
                refuse(counts, reason);
                noteSlots(counts, slotsStarted);
                return nullptr;
            }
        }
        if (!programs.borderColors.empty()) {
            for (auto& request : requests) {
                if (!(request.flags & Heap::RequestFlag::Sampler)) continue;
                const auto index = Graphics::BorderColorTableIndex(std::span(request.words).first(4));
                if (!index) continue;
                const auto found = std::ranges::find_if(programs.borderColors, [&](const auto& entry) { return entry.first == *index; });
                if (found == programs.borderColors.end()) {
                    refuse(counts, "missing captured border color");
                    noteSlots(counts, slotsStarted);
                    return nullptr;
                }
                request.flags |= Heap::RequestFlag::TableColor;
                std::ranges::copy(found->second, request.words.begin() + 4);
            }
        }
        counts.requestNanoseconds += elapsed(partStarted);
        std::vector<std::pair<std::uint32_t, const char*>> stageSamplerDowngrades;
        if (Downgrades::Active()) {
            for (std::size_t index = 0; index < requests.size(); ++index) {
                const auto& request = requests[index];
                if ((request.flags & Heap::RequestFlag::Sampler) == 0u) continue;
                if (((request.words[0] >> 20u) & 1u) != 0u) {
                    const char* msg = "sampler forces sRGB decoding; its texture is bound without an sRGB view";
                    Downgrades::NoteCurrent(Downgrades::Kind::SamplerMode, static_cast<std::uint32_t>(index), msg);
                    stageSamplerDowngrades.emplace_back(static_cast<std::uint32_t>(index), msg);
                }
                if (((request.words[0] >> 15u) & 1u) != 0u && (request.flags & (Heap::RequestFlag::Unnormalized | Heap::RequestFlag::Scaled)) == 0u) {
                    const char* msg = "sampler uses unnormalized coordinates; bound as normalized";
                    Downgrades::NoteCurrent(Downgrades::Kind::SamplerMode, static_cast<std::uint32_t>(index), msg);
                    stageSamplerDowngrades.emplace_back(static_cast<std::uint32_t>(index), msg);
                }
            }
            std::uint32_t bindingIndex = 0;
            for (const auto& binding : stage.result->bindings) {
                const auto any = [](const ShaderRecompiler::ElementFlags& flags) {
                    for (std::size_t element = 0; element < flags.size(); ++element) {
                        if (flags[element]) return true;
                    }
                    return false;
                };
                bool unnormalizedAcrossLevels = false;
                for (std::size_t element = 0; element < binding.imageUnnormalized.size(); ++element) {
                    if (binding.imageUnnormalized[element] && (element >= binding.imageUnnormalizedBaseLevel.size() || !binding.imageUnnormalizedBaseLevel[element])) unnormalizedAcrossLevels = true;
                }
                if (unnormalizedAcrossLevels) {
                    const char* msg = "image fetched with unnormalized coordinates beyond its base level; bound with all its levels";
                    Downgrades::NoteCurrent(Downgrades::Kind::SamplerMode, 0x100u + bindingIndex, msg);
                    stageSamplerDowngrades.emplace_back(0x100u + bindingIndex, msg);
                }
                if (any(binding.samplerIntegerBorder)) {
                    const char* msg = "sampler with an integer border colour; bound with a float border";
                    Downgrades::NoteCurrent(Downgrades::Kind::SamplerMode, 0x300u + bindingIndex, msg);
                    stageSamplerDowngrades.emplace_back(0x300u + bindingIndex, msg);
                }
                ++bindingIndex;
            }
        }
        partStarted = std::chrono::steady_clock::now();
        ResolvedStage resolved{std::move(stage), {}};
        resolved.knownBuffers = std::move(knownMemo);
        if (!refill->Fill(requests, resolved.slots, reason, &imageUses, &resolved.owners, &resolved.deferredImages) ||!PatchSlots(*resolved.program.result, resolved.slots, resolved.program.words, reason)) {
            refuse(counts, reason);
            noteSlots(counts, slotsStarted);
            return nullptr;
        }
        counts.fillNanoseconds += elapsed(partStarted);
        counts.slots += resolved.slots.size();
        const bool hasTableMap = std::ranges::any_of(resolved.program.result->bindings, [](const ShaderRecompiler::DescriptorBinding& binding) { return binding.role == ShaderRecompiler::DescriptorRole::ImageTableMap; });
        std::shared_ptr<const ShaderRecompiler::ResolvedImageTables> resolvedTables;
        const auto beforeStageTableUses = tableUses.size();
        std::uint64_t stageTablePlaceholders = 0;
        const bool gpuServed = resolved.program.capture != nullptr && resolved.program.variant != nullptr && resolved.program.capture->snapshot.tables.tables.empty() && GpuImages::Served(resolved.program.result.get(), resolved.program.variant->info);
        if (gpuServed) {
            if (hasTableMap) resolved.tableMap = servedTableMap();
            counts.tableStages++;
            if (auto* table = GpuImages::Installed(); table != nullptr) table->Register(GpuImages::UsesOf(resolved.program.variant->info, resolved.program.capture->snapshot));
        } else if (hasTableMap) {
            if (!resolved.program.result->directHeap) {
                refuse(counts, "image tables outside heap mode");
                noteSlots(counts, slotsStarted);
                return nullptr;
            }
            std::shared_ptr<const ShaderRecompiler::ResolvedImageTables> tables;
            partStarted = std::chrono::steady_clock::now();
            const auto resolutionsBefore = ShaderRecompiler::ResourceMaterializer::TableReuse().resolutions;
            const auto* stageCapturePtr = resolved.program.capture.get();
            const void* stageVariantPtr = resolved.program.variant.get();
            const auto memoKey = resolved.program.variant->artifact.variantId;
            const bool useFastTable = memoKey != 0u;
            const std::size_t fastTableSlot = ((reinterpret_cast<std::uintptr_t>(stageCapturePtr) >> 6u) ^ memoKey) & (fastTables.size() - 1u);
            auto& fastTable = fastTables[fastTableSlot];
            if (useFastTable && fastTable.tables != nullptr && fastTable.capturePtr == stageCapturePtr && fastTable.variantPtr == stageVariantPtr && fastTable.memoKey == memoKey && !fastTable.capture.expired()) {
                tables = fastTable.tables;
            } else if (useFastTable && builtTables != nullptr) {
                tables = builtTables;
                fastTable = {resolved.program.capture, stageCapturePtr, stageVariantPtr, memoKey, tables};
            } else {
                if (++fastMisses % FastSweepMisses == 0u) {
                    for (auto& entry : fastTables) {
                        if (entry.tables != nullptr && entry.capture.expired()) entry = {};
                    }
                    for (auto& entry : fastStages) {
                        if (entry.tables != nullptr && (entry.capture.expired() || entry.variant.expired() || entry.result.expired())) entry = {};
                    }
                }
                try {
                    const auto& info = resolved.program.variant->info.info;
                    const auto& snapshot = resolved.program.capture->snapshot;
                    const auto resolveShared = [&] { return ShaderRecompiler::ResourceMaterializer::ResolveImageTablesShared(info, snapshot, memoKey); };
                    tables = useFastTable && !snapshot.tables.tables.empty() ? resolutions.Find(info, snapshot, memoKey, resolveShared) : resolveShared();
                    if (tables != nullptr && useFastTable) fastTable = {resolved.program.capture, stageCapturePtr, stageVariantPtr, memoKey, tables};
                } catch (const std::exception& error) {
                    reason = std::string("image tables: ") + error.what();
                }
            }
            const auto tableSpent = elapsed(partStarted);
            counts.tableNanoseconds += tableSpent;
            if (ShaderRecompiler::ResourceMaterializer::TableReuse().resolutions != resolutionsBefore) {
                counts.tableMisses++;
                counts.tableMissNanoseconds += tableSpent;
            }
            partStarted = std::chrono::steady_clock::now();
            const auto tablePlaceholders = refill->Counts().placeholders;
            const auto mirrorsBefore = mirror->Counts();
            if (tables != nullptr) resolved.tableMap = mirror->Build(tables, reason, &tableUses, tables == builtTables ? preparedTables.get() : nullptr);
            const auto mirrorSpent = elapsed(partStarted);
            counts.mirrorNanoseconds += mirrorSpent;
            const auto mirrorsAfter = mirror->Counts();
            if (mirrorsAfter.unchanged != mirrorsBefore.unchanged) counts.mirrorUnchangedNanoseconds += mirrorSpent;
            else if (mirrorsAfter.inPlace != mirrorsBefore.inPlace) counts.mirrorInPlaceNanoseconds += mirrorSpent;
            if (resolved.tableMap == nullptr) {
                refuse(counts, reason);
                noteSlots(counts, slotsStarted);
                return nullptr;
            }
            resolvedTables = std::move(tables);
            stageTablePlaceholders = refill->Counts().placeholders - tablePlaceholders;
            tablePlaceholdersHere += stageTablePlaceholders;
            counts.tableStages++;
        }
        if (learned != nullptr) {
            Plans::StageLearn learn;
            const bool placeholders = refill->Counts().placeholders != stagePlaceholdersBefore;
            const bool badTable = hasTableMap && !gpuServed && (stageTablePlaceholders != 0u || resolved.tableMap == nullptr || !resolved.tableMap->owners.empty());
            learn.refusal = !canFastStage ? "stage not memoizable" : badTable ? "image table owners" : placeholders ? "placeholders" : nullptr;
            learn.plannable = learn.refusal == nullptr;
            if (gpuServed && learn.plannable) {
                if (auto* table = GpuImages::Installed(); table != nullptr) table->NoteEligible(false, true);
            }
            learn.stamps = beforeStamps;
            learn.storageWrittenVersion = beforeStorageVer;
            for (const auto& owner : resolved.owners) learn.owners.push_back(owner);
            learn.imageUses.assign(imageUses.begin() + static_cast<std::ptrdiff_t>(beforeStageImageUses), imageUses.end());
            if (hasTableMap && !gpuServed) learn.tableUses.assign(tableUses.begin() + static_cast<std::ptrdiff_t>(beforeStageTableUses), tableUses.end());
            if (!resolved.owners.empty()) {
                for (const auto& use : learn.imageUses) {
                    if (use.memory.bytes != 0u) learn.imageSpans.push_back(use.memory);
                }
            }
            learn.samplerDowngrades = stageSamplerDowngrades;
            learned->push_back(std::move(learn));
        }
        counts.fastStageMisses++;
        if (canFastStage && refill->Counts().placeholders != stagePlaceholdersBefore) counts.fastStageWhy[6]++;
        if (canFastStage && refill->Counts().placeholders == stagePlaceholdersBefore) {
            {
                auto& entry = fastStages[fastStageSlot];
                entry.capture = resolved.program.capture;
                entry.variant = resolved.program.variant;
                entry.result = resolved.program.result;
                entry.capturePtr = resolved.program.capture.get();
                entry.variantPtr = resolved.program.variant.get();
                entry.resultPtr = resolved.program.result.get();
                entry.allowStorage = true;
                entry.hasTableMap = hasTableMap;
                entry.gpuServed = gpuServed;
                entry.stamps = beforeStamps;
                entry.storageWrittenVersion = beforeStorageVer;
                entry.bufferUses.assign(draw.uses.begin() + static_cast<std::ptrdiff_t>(beforeStageUses), draw.uses.end());
                entry.knownBuffers = resolved.knownBuffers;
                entry.slots = resolved.slots;
                entry.owners.clear();
                entry.owners.reserve(resolved.owners.size());
                for (const auto& owner : resolved.owners) entry.owners.push_back(owner);
                entry.deferredImages = resolved.deferredImages;
                entry.imageUses.assign(imageUses.begin() + static_cast<std::ptrdiff_t>(beforeStageImageUses), imageUses.end());
                entry.nonDeferredImageSpans.clear();
                if (!resolved.owners.empty()) {
                    for (const auto& use : entry.imageUses) {
                        if (use.memory.bytes != 0u) entry.nonDeferredImageSpans.push_back(use.memory);
                    }
                }
                entry.tables = std::move(resolvedTables);
                entry.samplerDowngrades = std::move(stageSamplerDowngrades);
            }
        }
        draw.stages.push_back(std::move(resolved));
    }
    const auto layoutStarted = std::chrono::steady_clock::now();
    draw.imageBegin = draw.uses.size();
    auto& held = heldScratch;
    held.clear();
    for (auto index = beforeTargets; index < beforeBuffers; ++index) held.emplace_back(draw.uses[index].address, draw.uses[index].address + draw.uses[index].size);
    draw.uses.reserve(draw.uses.size() + tableUses.size() + imageUses.size());
    for (const auto& use : tableUses) {
        const auto useBegin = use.memory.address;
        const auto useEnd = useBegin + use.memory.bytes;
        bool overlapsHeld = false;
        for (const auto& [hBegin, hEnd] : held) {
            if (useBegin < hEnd && hBegin < useEnd) {
                overlapsHeld = true;
                break;
            }
        }
        if (!overlapsHeld) {
            draw.uses.push_back({useBegin, use.memory.bytes, use.write});
            counts.tableUses++;
        } else {
            const auto pieces = Tables::Outside({useBegin, useEnd}, held);
            if (pieces.size() != 1u || pieces.front().second - pieces.front().first != use.memory.bytes) counts.tableTargetHolds++;
            for (const auto& [begin, end] : pieces) {
                draw.uses.push_back({begin, end - begin, use.write});
                counts.tableUses++;
            }
        }
    }
    counts.tablePlaceholders += tablePlaceholdersHere;
    if (draw.state != nullptr && draw.state->rectList) {
        try {
            rectangles.Expand(draw, queue, target);
        } catch (const std::exception& error) {
            refuse(counts, error.what());
            noteSlots(counts, slotsStarted);
            return nullptr;
        }
    }
    if (draw.stages.size() <= 4u) {
        std::size_t layoutHash = draw.stages.size();
        for (const auto& stage : draw.stages) {
            layoutHash = layoutHash * 1315423911u ^ static_cast<std::size_t>(stage.program.stage) ^ (reinterpret_cast<std::uintptr_t>(stage.program.result.get()) >> 5u);
        }
        auto& fastLayout = fastLayouts[layoutHash & (fastLayouts.size() - 1u)];
        bool fastHit = fastLayout.count == draw.stages.size();
        if (fastHit) {
            for (std::size_t i = 0; i < fastLayout.count; ++i) {
                if (fastLayout.stages[i] != draw.stages[i].program.stage || fastLayout.results[i] != draw.stages[i].program.result.get() || fastLayout.owners[i].expired()) {
                    fastHit = false;
                    break;
                }
            }
        }
        if (fastHit) {
            draw.layout = fastLayout.layout;
        } else {
            std::array<Bindings::StageInput, 4> inputsStorage{};
            for (std::size_t i = 0; i < draw.stages.size(); ++i) inputsStorage[i] = {draw.stages[i].program.stage, draw.stages[i].program.result.get()};
            if (!Bindings::Describe(std::span<const Bindings::StageInput>(inputsStorage.data(), draw.stages.size()), draw.layout, reason)) {
                refuse(counts, reason);
                noteSlots(counts, slotsStarted);
                return nullptr;
            }
            fastLayout.count = static_cast<std::uint32_t>(draw.stages.size());
            for (std::size_t i = 0; i < draw.stages.size(); ++i) {
                fastLayout.stages[i] = draw.stages[i].program.stage;
                fastLayout.results[i] = draw.stages[i].program.result.get();
                fastLayout.owners[i] = draw.stages[i].program.result;
            }
            fastLayout.layout = draw.layout;
        }
    } else {
        std::vector<Bindings::StageInput> inputsOfLayout;
        inputsOfLayout.reserve(draw.stages.size());
        for (const auto& stage : draw.stages) inputsOfLayout.push_back({stage.program.stage, stage.program.result.get()});
        if (!Bindings::Describe(inputsOfLayout, draw.layout, reason)) {
            refuse(counts, reason);
            noteSlots(counts, slotsStarted);
            return nullptr;
        }
    }
    Bindings::CountSources(draw.layout, counts.sources);
    counts.bufferUses += draw.uses.size() - beforeBuffers;
    counts.imageUses += imageUses.size();
    for (const auto& use : imageUses) draw.uses.push_back({use.memory.address, use.memory.bytes, use.write});
    if (refill->Counts().placeholders - placeholdersBefore != tablePlaceholdersHere) {
        draw.complete = false;
        counts.placeholderDraws++;
    }
    counts.layoutNanoseconds += elapsed(layoutStarted);
    noteSlots(counts, slotsStarted);
    counts.stages += draw.stages.size();
    counts.uses += draw.uses.size();
    if (!draw.complete) counts.incomplete++;
    counts.resolved++;
    if (draw.state != nullptr || DrawPacks::TakesDispatch(draw)) DrawChain::CollectReadPages(draw);
    if (Touches::Enabled()) Touches::Collect(draw);
    return std::make_shared<const ResolvedDraw>(std::move(draw));
}

}

}
