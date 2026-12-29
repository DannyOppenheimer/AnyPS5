#include "prx/libSceAgcDriver/Unified/src/DrawRecorder/Recorder.hpp"

namespace AgcDriver::Unified::Record {

namespace {

inline bool DrawRecorder::record(const Context& context, const Resolve::ResolvedDraw& draw, const Pm4::DrawParameters& parameters, std::string& reason) {
    passBase.open = false;
    pauseChains();
    chainNotes = Events::ThreadNotes();
    noteDrawTargets(draw);
    writtenRecords.clear();
    stageStorageImages.clear();
    const bool plainImages = std::ranges::all_of(draw.stages, [](const Resolve::ResolvedStage& stage) { return stage.deferredImages.empty() && !tableImagesDeferred(stage); });
    if (planned.tape) {
        if (tapeReadsPending(draw, &parameters)) flushRunNotes(RecordPlans::Flush::Reader);
        else if (!plainImages) flushRunNotes(RecordPlans::Flush::Images);
    }
    guardStream(draw);
    if (!pendingGhosts.empty() && context.recorder != nullptr) {
        auto& drawReadRanges = drawReadRangesScratch;
        drawReadRanges.clear();
        if (!draw.stages.empty()) {
            for (const auto& attribute : draw.stages.front().program.vertexAttributes) {
                const auto address = DrawInputs::VertexAddress(attribute);
                const auto extent = Graphics::VertexBufferExtent(attribute);
                if (address != 0u && extent != 0u) drawReadRanges.emplace_back(address, extent);
            }
        }
        if (parameters.indirect.has_value()) {
            const auto argBytes = parameters.indirect->RangeBytes();
            if (parameters.indirect->arguments != 0u && argBytes != 0u) drawReadRanges.emplace_back(parameters.indirect->arguments, argBytes);
            if (parameters.indirect->countIndirect && parameters.indirect->countAddress != 0u) drawReadRanges.emplace_back(parameters.indirect->countAddress, sizeof(std::uint32_t));
        }
        if (parameters.indexed && parameters.indexAddress != 0u && parameters.indexCount != 0u && parameters.indexSize != 0u) {
            drawReadRanges.emplace_back(parameters.indexAddress, static_cast<std::uint64_t>(parameters.indexCount) * parameters.indexSize);
        }
        if (!drawReadRanges.empty()) flushPendingGhostsIn(context, *context.recorder, drawReadRanges);
    }
    auto preMark = TickClock::now();
    if (planned.tape && tapePreClear(context, draw) && tapeTargetsClear(context, draw)) {
        noteMetadataWritesRanges(tapeWritersScratch);
        totals.preSplit[0] += elapsed(preMark);
    } else {
        if (planned.tape) {
            planned.partial = true;
            planned.emitting = false;
            flushRunNotes(RecordPlans::Flush::Partial);
        }
        const bool collectedWriters = writeBackForReaders(context, draw, true);
        if (hangMarking() && context.recorder != nullptr) markHangPhase(context, *context.recorder, 5u);
        totals.preSplit[0] += elapsed(preMark);
        preMark = TickClock::now();
        handOverForWriters(context, draw, collectedWriters);
        if (hangMarking() && context.recorder != nullptr) markHangPhase(context, *context.recorder, 6u);
        totals.preSplit[1] += elapsed(preMark);
    }
    if (draw.state != nullptr && !draw.state->colors.empty()) {
        if (auto* surfaceTable = Resolve::Surfaces(); surfaceTable != nullptr) {
            const bool anyMetaPending = metadataClears != nullptr && metadataClears->AnyPending();
            const auto metaGen = metadataClears != nullptr ? metadataClears->PendingGeneration() : std::uint64_t{0};
            bool anyColorRead = false;
            for (const auto& color : draw.state->colors) {
                if (color.address == 0u || color.bytes == 0u) continue;
                const auto colorEnd = color.address + color.bytes;
                for (std::size_t idx = 0; idx < draw.uses.size(); ++idx) {
                    if (idx >= draw.targetBegin && idx < draw.targetEnd) continue;
                    const auto& use = draw.uses[idx];
                    if (!use.write && use.size != 0u && use.address < colorEnd && color.address < use.address + use.size) {
                        anyColorRead = true;
                        break;
                    }
                }
                if (anyColorRead) break;
            }
            const auto creations = surfaceTable->Creations();
            bool skipPromoteCheck = !anyMetaPending && !anyColorRead;
            if (!skipPromoteCheck && !anyColorRead && anyMetaPending && draw.state->colors.size() <= colorPromoteKeys.size() && creations == colorPromoteCreations && metaGen == colorPromoteMetaGen && draw.state->colors.size() == colorPromoteCount) {
                skipPromoteCheck = true;
                for (std::size_t ci = 0; ci < draw.state->colors.size(); ++ci) {
                    const auto& c = draw.state->colors[ci];
                    if (colorPromoteKeys[ci].address != c.address || colorPromoteKeys[ci].bytes != c.bytes || colorPromoteKeys[ci].format != c.format) {
                        skipPromoteCheck = false;
                        break;
                    }
                }
            }
            if (!skipPromoteCheck) {
                for (const auto& color : draw.state->colors) {
                    if (color.address == 0u || color.bytes == 0u) continue;
                    const auto colorEnd = color.address + color.bytes;
                    bool colorRead = false;
                    for (std::size_t idx = 0; idx < draw.uses.size(); ++idx) {
                        if (idx >= draw.targetBegin && idx < draw.targetEnd) continue;
                        const auto& use = draw.uses[idx];
                        if (!use.write && use.size != 0u && use.address < colorEnd && color.address < use.address + use.size) {
                            colorRead = true;
                            break;
                        }
                    }
                    if (!colorRead && !anyMetaPending) continue;
                    surfaceTable->OverlappingInto(color.address, color.bytes, colorOverlapScratch);
                    for (const auto& overlap : colorOverlapScratch) {
                        if (overlap == nullptr || overlap->retired || overlap->device == nullptr) continue;
                        auto* vulkan = dynamic_cast<Images::VulkanSurface*>(overlap->device.get());
                        if (vulkan == nullptr || (vulkan->SupportsStorage() && vulkan->AllowsAllFormats())) continue;
                        const bool needsFormatPromote = !vulkan->AllowsFormat(color.format);
                        const bool needsMetaPromote = anyMetaPending && metadataClears->Pending(overlap->key.address, overlap->key.bytes) && !metadataClears->CanApplyOptimal(overlap->key.address, *vulkan);
                        if (colorRead || needsFormatPromote || needsMetaPromote) {
                            promoteSurfaceToStorage(context, overlap, colorRead ? 1u : needsFormatPromote ? 2u : 0u);
                        }
                    }
                }
                if (!anyColorRead && draw.state->colors.size() <= colorPromoteKeys.size()) {
                    colorPromoteCreations = creations;
                    colorPromoteMetaGen = metaGen;
                    colorPromoteCount = static_cast<std::uint8_t>(draw.state->colors.size());
                    for (std::size_t ci = 0; ci < draw.state->colors.size(); ++ci) {
                        const auto& c = draw.state->colors[ci];
                        colorPromoteKeys[ci] = {c.address, c.bytes, c.format};
                    }
                }
            }
        }
    }
    if (plainImages) {
        if (!recordWithSlots(context, draw, draw.stages, parameters, reason)) return false;
        learnRecords({});
        return true;
    }
    preMark = TickClock::now();
    emitDerived(RecordPlans::Piece::Images);
    const StageOverrideScope overrides(*this, draw.stages.size());
    auto& written = writtenTexturesScratch;
    written.clear();
    struct ClearWrittenTextures {
        std::vector<std::shared_ptr<Graphics::StorageTexture>>& written;
        ~ClearWrittenTextures() { written.clear(); }
    } clearWritten{written};
    auto& writtenRanges = writtenRangesScratch;
    writtenRanges.clear();
    constexpr auto storageWrite = Heap::RequestFlag::Storage | Heap::RequestFlag::Written;
    const auto [feedbackDepthAddress, feedbackStencilAddress] = depthFeedbackOf(draw);
    for (std::size_t index = 0; index < draw.stages.size(); ++index) {
        const auto& stage = draw.stages[index];
        if (stage.deferredImages.empty()) continue;
        if (!bindDeferredImages(context, stage, stageOverridesScratch[index], written, reason, feedbackDepthAddress, feedbackStencilAddress)) return false;
        for (const auto& deferred : stage.deferredImages) {
            if ((deferred.request.flags & storageWrite) != storageWrite) continue;
            try {
                const auto resource = Graphics::DecodeTextureResource(deferred.request.words);
                writtenRanges.emplace_back(resource.baseAddress, resource.baseAddress + Graphics::SurfaceGuestBytes(resource));
            } catch (const std::exception&) {
            }
        }
    }
    for (std::size_t index = 0; index < draw.stages.size(); ++index) {
        const auto& stage = draw.stages[index];
        if (!bindTableImages(context, stage, stageOverridesScratch[index].tableMap, reason, feedbackDepthAddress, feedbackStencilAddress)) return false;
    }
    totals.deferredReads++;
    totals.preSplit[2] += elapsed(preMark);
    if (!recordWithSlots(context, draw, draw.stages, parameters, reason)) return false;
    if (planned.tape && (!written.empty() || !writtenRecords.empty())) flushRunNotes(RecordPlans::Flush::Records);
    if (!written.empty() || !writtenRecords.empty()) {
        noteStorageWrites(context, *context.recorder, written);
        totals.drawStorageWrites += written.size() + writtenRecords.size();
    }
    auto ownRecords = std::exchange(writtenRecords, {});
    if (Downgrades::Watching()) {
        for (const auto& [begin, end] : writtenRanges) Downgrades::WatchTouch("a draw storage write outside its records", begin, end - begin);
    }
    learnRecords(ownRecords);
    if (!writtenRanges.empty()) {
        if (planned.tape && ownRecords.empty() && written.empty()) {
            deferRunNotes(writtenRanges, "draw writes");
        } else {
            if (planned.tape) RecordPlans::Note(RecordPlans::Count::NotesImmediate, writtenRanges.size());
            Events::NoteRanges(writtenRanges, 0, "draw writes");
        }
    }
    restampOwnRecords(ownRecords, writtenRanges);
    return true;
}

inline void DrawRecorder::restampOwnRecords(const std::vector<std::shared_ptr<Images::Surface>>& records, const std::vector<std::pair<std::uint64_t, std::uint64_t>>& ranges) {
    auto* table = Resolve::Surfaces();
    if (table == nullptr || records.empty() || ranges.empty()) return;
    for (const auto& record : records) {
        if (record == nullptr || record->retired || !record->gpuNewer) continue;
        const auto begin = record->key.address;
        const auto end = begin + record->key.bytes;
        if (std::ranges::none_of(ranges, [&](const auto& range) { return range.first < end && range.second > begin; })) continue;
        table->MarkGpuWritten(*record);
        totals.ownRecordsRestamped++;
    }
}

inline void DrawRecorder::noteDrawWritten(const Context& context, Graphics::Recorder& recorder, const Graphics::State& state, std::span<const Resolve::ResolvedStage> stages, const std::shared_ptr<Images::DepthRecord>& depthRecord, const std::vector<std::shared_ptr<Images::Surface>>& targetRecords, bool sameNotedPass, std::uint64_t serial) {
    const auto writesSettled = Events::GpuWrites().SettledSerial();
    const auto sharedSettled = Events::Shared().SettledSerial();
    const auto writeSerialBeforeDepth = Events::GpuWrites().Serial();
    const auto sharedSerialBeforeDepth = Events::Shared().Serial();
    const auto* notedTable = Resolve::Surfaces();
    const auto creations = notedTable != nullptr ? notedTable->Creations() : 0u;
    const auto retirements = notedTable != nullptr ? notedTable->Retirements() : 0u;
    const bool looksCloser = sameNotedPass && creations == lastNotedCreations && retirements == lastNotedRetirements;
    const auto untouched = [&](std::uint64_t address, std::uint64_t bytes, std::uint64_t writes, std::uint64_t shared, std::uintptr_t owner) {
        return !Events::GpuWrites().ChangedSince(address, bytes, writes, owner) && !Events::Shared().ChangedSince(address, bytes, shared, owner);
    };
    const auto planesUntouched = [&](VkImageAspectFlags aspects) {
        const auto planes = planeRangesOf(*depthRecord);
        const auto free = [&](std::size_t plane, VkImageAspectFlags aspect) {
            return (aspects & depthRecord->Aspects() & aspect) == 0u || planes[plane].first == 0u || planes[plane].second == 0u || untouched(planes[plane].first, planes[plane].second, lastNotedDepthWrites, lastNotedDepthShared, 0u);
        };
        return free(0, VK_IMAGE_ASPECT_DEPTH_BIT) && free(1, VK_IMAGE_ASPECT_STENCIL_BIT);
    };
    VkImageAspectFlags notedDepthAspects = sameNotedPass && lastNotedDepthRecord == depthRecord.get() ? lastNotedDepthAspects : VkImageAspectFlags{0};
    if (depthRecord != nullptr && state.depth) {
        const VkImageAspectFlags writtenDepthAspects = (state.depthWrite ? VK_IMAGE_ASPECT_DEPTH_BIT : 0u) | ((state.stencilTest && writesStencil(state)) ? VK_IMAGE_ASPECT_STENCIL_BIT : 0u);
        if (writtenDepthAspects != 0u) {
            const bool skipDepthRetire = sameNotedPass && lastNotedDepthRecord == depthRecord.get() && (lastNotedDepthAspects & writtenDepthAspects) == writtenDepthAspects && ((writeSerialBeforeDepth == lastNotedWriteSerial && sharedSerialBeforeDepth == lastNotedSharedSerial) || (looksCloser && planesUntouched(writtenDepthAspects)));
            if (!skipDepthRetire) {
                retireSurfacesUnderDepthWrite(context, *depthRecord, writtenDepthAspects);
                notedDepthAspects |= writtenDepthAspects;
            }
            lastNotedDepthWrites = skipDepthRetire ? writesSettled : Events::GpuWrites().SettledSerial();
            lastNotedDepthShared = skipDepthRetire ? sharedSettled : Events::Shared().SettledSerial();
        }
    }
    if (depthRecord != nullptr && (!sameNotedPass || lastNotedDepthRecord != depthRecord.get())) recorder.Keep(depthRecord);
    if (!targetRecords.empty()) {
        auto* surfaceTable = Resolve::Surfaces();
        const bool diagnosticsOn = nanCensus().draws != 0u || frameCapture().ops != 0u || dumpsRecords();
        const bool canCoalesceTargets = sameNotedPass && !diagnosticsOn;
        const auto writeSerialNow = Events::GpuWrites().Serial();
        const auto sharedSerialNow = Events::Shared().Serial();
        const auto depthGenNow = Images::Depths().Generation();
        const bool skipEvents = canCoalesceTargets && writeSerialNow == lastNotedWriteSerial && sharedSerialNow == lastNotedSharedSerial;
        const bool skipMarkBase = skipEvents && depthGenNow == lastNotedDepthGen && !censusWatched().any.load(std::memory_order_acquire);
        bool allNoted = !skipEvents;
        for (std::size_t index = 0; index < targetRecords.size(); ++index) {
            const auto& record = targetRecords[index];
            record->rawWritten = false;
            const auto owner = Images::OwnerOf(*record);
            const bool isMarked = record->gpuNewer && record->mirrorStale && !record->retired && record->state == Images::State::Ready && !record->refreshing;
            const bool stillNoted = !skipEvents && canCoalesceTargets && looksCloser && isMarked && depthGenNow == lastNotedDepthGen && !censusWatched().any.load(std::memory_order_acquire) &&
                record->stamp >= lastNotedTargetShared && record->imageStamp >= lastNotedTargetWrites && untouched(record->key.address, record->key.bytes, lastNotedWritesSettled, lastNotedSharedSettled, owner);
            if (!skipEvents && !stillNoted) {
                static_cast<void>(Events::GpuWrites().Note(record->key.address, record->key.bytes, owner));
                static_cast<void>(Events::Shared().Note(record->key.address, record->key.bytes, owner));
            }
            if (surfaceTable != nullptr) {
                const bool stampHolds = record->stamp >= lastNotedTargetShared && record->imageStamp >= lastNotedTargetWrites;
                allNoted = allNoted && !stillNoted;
                if (stillNoted || (skipMarkBase && isMarked && stampHolds)) {
                    record->lastWriter = Downgrades::ProgramHash(recordingProgram);
                } else {
                    markRecordWritten(recorder, *surfaceTable, *record);
                }
                if (record->key.tileMode == static_cast<std::uint32_t>(Graphics::TextureTileMode::kLinear)) {
                    record->targetGeneration = GuestAllocations::GuestAllocationsGeneration_nid_postfix();
                    record->published.clear();
                }
            }
            if (diagnosticsOn) {
                if (nanCensus().draws != 0u && (censusReads().empty() || !censusWriters().empty())) censusRecord(context, recorder, record, stages.empty() ? std::uint64_t{0} : Downgrades::ProgramHash(stages.back().program.codeAddress));
                if (frameCapture().ops != 0u) captureRecord(context, recorder, record, stages.empty() ? std::uint64_t{0} : Downgrades::ProgramHash(stages.back().program.codeAddress), false);
                if (dumpsRecords()) maybeDumpRecord(context, recorder, record, stages.empty() ? std::uint64_t{0} : Downgrades::ProgramHash(stages.back().program.codeAddress), index < state.colors.size() ? state.colors[index].mip : 0u);
            }
            if (!canCoalesceTargets && record->device != nullptr) recorder.Keep(record->device);
        }
        if (allNoted) {
            lastNotedTargetWrites = writeSerialNow + 1u;
            lastNotedTargetShared = sharedSerialNow + 1u;
        }
    }
    if (recorder.RenderPassOpen()) {
        lastNotedPassRecorder = recorder.Id();
        lastNotedPassGen = recorder.RenderPassGeneration();
        lastNotedPassSerial = serial;
        lastNotedWriteSerial = Events::GpuWrites().Serial();
        lastNotedSharedSerial = Events::Shared().Serial();
        lastNotedWritesSettled = writesSettled;
        lastNotedSharedSettled = sharedSettled;
        lastNotedCreations = notedTable != nullptr ? notedTable->Creations() : 0u;
        lastNotedRetirements = notedTable != nullptr ? notedTable->Retirements() : 0u;
        lastNotedDepthGen = Images::Depths().Generation();
        lastNotedDepthRecord = depthRecord.get();
        lastNotedDepthAspects = depthRecord != nullptr ? notedDepthAspects : VkImageAspectFlags{0};
    } else {
        lastNotedPassGen = 0;
        lastNotedDepthRecord = nullptr;
        lastNotedDepthAspects = 0;
    }
}

}

}
