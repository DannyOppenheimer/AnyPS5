#include "prx/libSceAgcDriver/Unified/src/Programs/Shared.hpp"

namespace AgcDriver::Unified::Resolve {

namespace {

int readListMissRank(ReadLists::Count count) {
    switch (count) {
        case ReadLists::Count::GpuOwned: return 6;
        case ReadLists::Count::Unreadable: return 5;
        case ReadLists::Count::ImageMoved: return 4;
        case ReadLists::Count::Allocations: return 3;
        case ReadLists::Count::KeyChanged: return 2;
        case ReadLists::Count::Ineligible: return 1;
        default: return 0;
    }
}

bool runReadLists(const ReadLists::StageKey& key, std::span<const std::uint32_t> userData, ReadListHit& hit) {
    const auto start = std::chrono::steady_clock::now();
    const auto finish = [&](ReadLists::Count count) {
        ReadLists::Note(count);
        ReadLists::NoteRun(static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count()));
    };
    ReadLists::Note(ReadLists::Count::Stages);
    auto& found = hit.found;
    ReadLists::Lookup(key, userData, found);
    auto miss = found.refused ? ReadLists::Count::Ineligible : found.other ? ReadLists::Count::KeyChanged : ReadLists::Count::NoList;
    bool guardChanged = false;
    ReadLists::GuestPageCache cache;
    const auto reader = ReadLists::GuestReader(&cache);
    for (const auto& [used, list] : found.lists) {
        auto cause = ReadLists::Count::Ineligible;
        if (list->registeredImages && list->allocationsGeneration != GuestAllocations::GuestAllocationsGeneration_nid_postfix()) {
            cause = ReadLists::Count::Allocations;
        } else {
            cache = {};
            const auto outcome = ReadLists::Run(*list, userData, reader, hit.state, true);
            if (outcome == ReadLists::Outcome::Hit) {
                ReadLists::Touch(*list);
                hit.list = list;
                if (hit.state.changed) ReadLists::Note(ReadLists::Count::PatchedHits);
                finish(ReadLists::Count::Hits);
                return true;
            }
            cause = ReadLists::CountOf(outcome);
            guardChanged = guardChanged || (outcome == ReadLists::Outcome::KeyChanged && hit.state.guardChanged);
        }
        if (readListMissRank(cause) > readListMissRank(miss)) miss = cause;
    }
    if (miss == ReadLists::Count::KeyChanged && guardChanged) ReadLists::Note(ReadLists::Count::GuardChanged);
    finish(miss);
    return false;
}

void takeReadList(const ReadLists::ReadList& list, const ReadLists::RunState& state, StageProgram& stage, std::vector<std::pair<std::uint64_t, std::uint64_t>>& decodeReads) {
    if (state.changed) {
        auto capture = std::make_shared<ShaderRecompiler::ResourceCapture>();
        capture->plan = list.capture->plan;
        capture->source = list.capture->source;
        capture->snapshot = list.capture->snapshot;
        capture->userDataUse.asBase = list.capture->userDataUse.asBase;
        capture->userDataUse.asValue = list.capture->userDataUse.asValue;
        capture->userDataUse.asComputed = list.capture->userDataUse.asComputed;
        ReadLists::Apply(list, state, capture->snapshot);
        ShaderRecompiler::RefillTemplate(*list.templateShape, capture->snapshot, stage.words);
        stage.capture = std::move(capture);
    } else {
        stage.capture = list.capture;
        stage.words = list.words;
    }
    stage.result = list.result;
    stage.variant = list.variant;
    stage.shape = list.templateShape;
    stage.targetMerges = list.targetMerges;
    ReadLists::AppendReads(list, state, decodeReads);
}

const char* readListDifference(const StageProgram& listed, const StageProgram& full) {
    if (listed.capture == nullptr || full.capture == nullptr) return "capture presence";
    const auto& a = listed.capture->snapshot;
    const auto& b = full.capture->snapshot;
    if (a.buffers != b.buffers) return "buffer descriptors";
    if (a.knownBuffers != b.knownBuffers) return "known buffers";
    if (a.images != b.images) return "image descriptors";
    if (a.samplers != b.samplers) return "sampler descriptors";
    if (a.flattenedSrt != b.flattenedSrt) return "flattened resource table";
    if (a.userData != b.userData) return "user data";
    if (a.registeredImages != b.registeredImages) return "registered images";
    if (!(a.uniformFill == b.uniformFill)) return "uniform fill";
    if (a.srtPoison.size() != b.srtPoison.size() || a.nullRootReads != b.nullRootReads) return "poisoned reads";
    if (!(a.tables == b.tables)) return "image tables";
    if (listed.result != full.result && (listed.result == nullptr || full.result == nullptr || !(listed.result->spirv.ContentHash() == full.result->spirv.ContentHash()))) return "module";
    if (listed.words.pushConstants != full.words.pushConstants) return "push constants";
    if (listed.words.bindings != full.words.bindings) return "binding words";
    if (listed.words.poisonedSrtReads != full.words.poisonedSrtReads) return "poisoned SRT reads";
    if (listed.targetMerges != full.targetMerges) return "target merges";
    return nullptr;
}

std::shared_ptr<const ReadLists::ReadList> learnReadList(const ReadLists::StageKey& key, const std::shared_ptr<const ShaderRecompiler::ResourceCapture>& capture, std::span<const ShaderRecompiler::MemoryRegion> memory, const StageProgram& stage, std::uint64_t capturedSerial) {
    const auto refuse = [&](const char* reason, bool compiled) -> std::shared_ptr<const ReadLists::ReadList> {
        if (compiled) ReadLists::NoteCompileRefused(reason);
        else ReadLists::NoteIneligible(reason);
        ReadLists::Store(key, std::make_shared<ReadLists::ReadList>());
        return nullptr;
    };
    if (stage.shape == nullptr || !stage.shape->refillable) return refuse("template not refillable", false);
    if (const auto* reason = ReadLists::Ineligible(capture->snapshot); reason != nullptr) return refuse(reason, false);
    const char* refusal = nullptr;
    const bool gpuTables = stage.variant != nullptr && capture->snapshot.tables.tables.empty() && GpuImages::Served(stage.result.get(), stage.variant->info);
    const auto shape = ReadLists::ShapeFor(capture->plan, static_cast<std::uint32_t>(capture->snapshot.userData.size()), refusal, gpuTables);
    if (shape == nullptr) return refuse(refusal, false);
    auto list = ReadLists::Compile(shape, capture->snapshot.userData, memory, &capture->snapshot, refusal, capturedSerial);
    if (list == nullptr) return refuse(refusal, true);
    list->variant = stage.variant;
    list->capture = capture;
    list->result = stage.result;
    list->templateShape = stage.shape;
    list->words = stage.words;
    list->targetMerges = stage.targetMerges;
    if (!capture->snapshot.registeredImages.empty()) list->registeredImages = true;
    list->allocationsGeneration = capture->snapshot.imageAllocationGeneration;
    ReadLists::Note(ReadLists::Count::Compiles);
    if (!shape->graph.blocks.empty()) ReadLists::Note(ReadLists::Count::Guarded);
    if (gpuTables) {
        if (auto* table = GpuImages::Installed(); table != nullptr) table->NoteEligible(true, false);
    }
    std::shared_ptr<const ReadLists::ReadList> learned = std::move(list);
    ReadLists::Store(key, learned);
    return learned;
}

}

}
