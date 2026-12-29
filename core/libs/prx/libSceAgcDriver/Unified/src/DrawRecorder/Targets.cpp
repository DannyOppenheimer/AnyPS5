#include "prx/libSceAgcDriver/Unified/src/DrawRecorder/Recorder.hpp"

namespace AgcDriver::Unified::Record {

namespace {

std::uint64_t crossPassTargetFingerprint(const Graphics::State& state) {
    std::uint64_t hash = state.colors.size() * 11400714819323198485ull;
    if (!state.colors.empty()) hash ^= state.colors[0].address * 14029467366897019727ull;
    if (state.depth) {
        hash ^= state.depth->address * 1609587929392839161ull;
        hash ^= state.depth->htileAddress * 9650029242287828579ull;
    }
    return hash;
}

inline bool DrawRecorder::refusesTargetMemo(std::size_t why) {
    totals.targetMemoRefusals[why]++;
    return false;
}

inline bool DrawRecorder::recordTargetsFromMemo(Graphics::Recorder& recorder, const Graphics::State& state, std::vector<VkImageView>& views, std::vector<std::shared_ptr<void>>& owners, std::vector<std::shared_ptr<Images::Surface>>& targetRecords, std::shared_ptr<Images::DepthRecord>& depthRecord) {
    const auto& memo = recordTargetMemo;
    if (recorder.Id() != memo.recorder || !recorder.RenderPassOpen() || recorder.RenderPassGeneration() != memo.generation) return refusesTargetMemo(1);
    if (frameCapture().ops != 0u || dumpsRecords()) return refusesTargetMemo(2);
    if (metadataClears != nullptr && metadataClears->AnyPending()) {
        for (const auto& record : memo.targetRecords) {
            if (record != nullptr && metadataClears->Pending(record->key.address, record->key.bytes)) return refusesTargetMemo(3);
        }
    }
    auto* table = Resolve::Surfaces();
    if (table == nullptr || table->Retirements() != memo.surfaceRetirements) return refusesTargetMemo(4);
    if (state.colors.size() != memo.colors.size() || !std::equal(state.colors.begin(), state.colors.end(), memo.colors.begin())) return refusesTargetMemo(5);
    if (state.depth.has_value() != memo.depth.has_value()) return refusesTargetMemo(6);
    if (state.depth && (!(*state.depth == *memo.depth) || state.depthWrite != memo.depthWrite || state.stencilTest != memo.stencilTest || writesStencil(state) != memo.stencilWritten || memo.depthRecord == nullptr || Images::Depths().Generation() != memo.depthGeneration || memo.depthRecord->HasPendingUpdates())) return refusesTargetMemo(6);
    for (const auto& record : memo.targetRecords) {
        if (record == nullptr || record->retired || record->device == nullptr) return refusesTargetMemo(7);
    }
    views = memo.views;
    targetRecords = memo.targetRecords;
    owners.clear();
    owners.reserve(targetRecords.size());
    for (const auto& record : targetRecords) owners.push_back(record->device);
    if (state.depth) {
        depthRecord = memo.depthRecord;
        depthRecord->MarkDrawn();
        views.push_back(memo.depthView);
    } else {
        depthRecord.reset();
    }
    return true;
}

inline void DrawRecorder::rememberRecordTargets(const Graphics::Recorder& recorder, const Graphics::State& state, std::span<const VkImageView> views, const std::vector<std::shared_ptr<Images::Surface>>& targetRecords, const std::shared_ptr<Images::DepthRecord>& depthRecord) {
    auto* table = Resolve::Surfaces();
    if (table == nullptr || !recorder.RenderPassOpen() || views.size() != targetRecords.size() + (state.depth ? 1u : 0u)) return;
    if (targetRecords.empty() && depthRecord == nullptr) return;
    auto& memo = recordTargetMemo;
    ++recordTargetMemoEpoch;
    memo.valid = true;
    memo.recorder = recorder.Id();
    memo.generation = recorder.RenderPassGeneration();
    memo.surfaceRetirements = table->Retirements();
    memo.depthGeneration = Images::Depths().Generation();
    memo.colors.assign(state.colors.begin(), state.colors.end());
    memo.targetRecords = targetRecords;
    memo.views.assign(views.begin(), views.begin() + static_cast<std::ptrdiff_t>(targetRecords.size()));
    memo.depth = state.depth;
    memo.depthWrite = state.depthWrite;
    memo.stencilTest = state.stencilTest;
    memo.stencilWritten = state.depth ? writesStencil(state) : false;
    memo.depthRecord = depthRecord;
    memo.depthView = state.depth ? views.back() : VK_NULL_HANDLE;
    if (frameCapture().ops == 0u && !dumpsRecords()) {
        const auto fp = crossPassTargetFingerprint(state);
        const auto frame = ResidencyService::Get().Frame();
        bool hasMeta = false;
        for (const auto& color : state.colors) {
            if (color.dccAddress != 0u || (color.cmaskAddress != 0u && color.cmaskFastClear)) {
                hasMeta = true;
                break;
            }
        }
        CrossPassTargetMemo* slot = nullptr;
        for (auto& entry : crossPassTargets) {
            if (entry.valid && entry.fingerprint == fp && entry.colors.size() == state.colors.size() && entry.depth.has_value() == state.depth.has_value() && std::equal(state.colors.begin(), state.colors.end(), entry.colors.begin()) && (!state.depth || *state.depth == *entry.depth)) {
                slot = &entry;
                break;
            }
        }
        if (slot == nullptr) slot = &crossPassTargets[crossPassTargetNext++ & (crossPassTargets.size() - 1u)];
        slot->valid = true;
        slot->hasMetadata = hasMeta;
        slot->fingerprint = fp;
        slot->surfaceRetirements = memo.surfaceRetirements;
        slot->depthGeneration = memo.depthGeneration;
        slot->frame = frame;
        slot->colors.assign(state.colors.begin(), state.colors.end());
        slot->targetRecords = targetRecords;
        slot->views.assign(views.begin(), views.begin() + static_cast<std::ptrdiff_t>(targetRecords.size()));
        slot->depth = state.depth;
        slot->depthRecord = depthRecord;
        slot->depthView = state.depth ? views.back() : VK_NULL_HANDLE;
    }
}

inline bool DrawRecorder::crossPassTargetsFromCache(const Context& context, Graphics::Recorder& recorder, const Graphics::State& state, std::vector<VkImageView>& views, std::vector<std::shared_ptr<void>>& owners, std::vector<std::shared_ptr<Images::Surface>>& targetRecords, std::shared_ptr<Images::DepthRecord>& depthRecord) {
    if (frameCapture().ops != 0u || dumpsRecords()) return false;
    auto* table = Resolve::Surfaces();
    if (table == nullptr) return false;
    const auto fp = crossPassTargetFingerprint(state);
    for (auto& entry : crossPassTargets) {
        if (!entry.valid) continue;
        if (entry.depthRecord != nullptr && entry.depthRecord->Retired()) {
            entry = {};
            continue;
        }
        bool anyRetired = false;
        for (const auto& record : entry.targetRecords) {
            if (record == nullptr || record->retired || !record->seeded) {
                anyRetired = true;
                break;
            }
        }
        if (anyRetired) {
            entry = {};
            continue;
        }
        if (entry.fingerprint != fp || entry.colors.size() != state.colors.size() || entry.depth.has_value() != state.depth.has_value()) continue;
        if (!std::equal(state.colors.begin(), state.colors.end(), entry.colors.begin())) continue;
        if (state.depth && (!(*state.depth == *entry.depth) || entry.depthRecord == nullptr)) continue;
        if (entry.hasMetadata) {
            if (metadataClears == nullptr) metadataClears = std::make_unique<Images::MetadataClears>(context);
            for (const auto& color : state.colors) metadataClears->NoteTarget(color);
        }
        const auto frame = ResidencyService::Get().Frame();
        for (std::size_t idx = 0; idx < entry.targetRecords.size(); ++idx) {
            auto record = entry.targetRecords[idx];
            if (record == nullptr || record->retired || record->device == nullptr) {
                entry = {};
                return false;
            }
            if (entry.frame != frame) table->Touch(*record);
            if (!record->gpuNewer && !record->mirrorStale && table->RefreshIfChanged(record)) {
                totals.recordsRefreshed++;
                drainSurfaces(context, recorder);
            }
            const auto genBefore = record->generation;
            if (metadataClears != nullptr && metadataClears->AnyPending()) applyMetadataClear(context, record, recordingProgram, Images::MetadataAccess::Target);
            if (record->retired || record->generation != genBefore || !entry.valid) {
                entry = {};
                return false;
            }
        }
        entry.frame = frame;
        views = entry.views;
        targetRecords = entry.targetRecords;
        owners.clear();
        owners.reserve(targetRecords.size());
        for (const auto& r : targetRecords) owners.push_back(r->device);
        if (!targetRecords.empty()) totals.recordTargetDraws++;
        if (state.depth) {
            depthRecord = entry.depthRecord;
            prepareDepth(context, recorder, depthRecord, *state.depth, recordingProgram);
            maybeDumpDepth(context, recorder, depthRecord, Downgrades::ProgramHash(recordingProgram));
            depthRecord->MarkDrawn();
            views.push_back(entry.depthView);
            recorder.Keep(depthRecord);
            totals.depthRecordDraws++;
        } else {
            depthRecord.reset();
        }
        return true;
    }
    return false;
}

}

}
