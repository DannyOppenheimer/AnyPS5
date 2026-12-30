#include "prx/libSceAgcDriver/Unified/src/DrawRecorder/Recorder.hpp"

namespace AgcDriver::Unified::Record {

bool RecordActive() {
    return RouteOn();
}

bool LandingsPending() {
    if (batchLandings().pending.load(std::memory_order_acquire) == 0u) return false;
    Releases::NoteLabelBehindLandings();
    return true;
}

bool IdleStores() {
    static const bool idle = !RecordActive();
    return idle;
}

bool DrawHasNonTargetWrite(const Resolve::ResolvedDraw& draw) {
    return shared().DrawHasNonTargetWrite(draw);
}

bool NeedsIndirectPrepatch(const Context& context, const Resolve::ResolvedDraw& draw, const Pm4::DrawParameters& parameters) {
    return shared().NeedsIndirectPrepatch(context, draw, parameters);
}

void PrepatchIndirectArguments(const Context& context, std::span<const IndirectPrepatchItem> items) {
    shared().PrepatchIndirectArguments(context, items);
}

bool RecordPrecheck(const Resolve::ResolvedDraw& draw, const Pm4::DrawParameters& parameters, std::vector<std::pair<std::uint64_t, std::uint64_t>>& reads, std::string& reason) {
    return shared().Precheck(draw, parameters, &reads, reason);
}

bool RecordPrecheck(const Resolve::ResolvedDraw& draw, const Pm4::DrawParameters& parameters, std::string& reason) {
    return shared().Precheck(draw, parameters, nullptr, reason);
}

bool RecordChained(const Context& context, const std::shared_ptr<const Resolve::ResolvedDraw>& draw, const Pm4::DrawParameters& parameters, const DrawPacks::Pack* pack, std::uint32_t packDraw) {
    return shared().RecordChained(context, draw, parameters, {pack, packDraw});
}

std::uint64_t FollowedDraws() {
    return shared().FollowedDraws();
}

std::uint64_t DrawsLeftToEncoder() {
    return shared().DrawsLeftToEncoder();
}

std::uint64_t PassesBegun() {
    return shared().PassesBegun();
}

std::uint64_t PassesTakenUp() {
    return shared().PassesTakenUp();
}

std::uint64_t PassesStarted() {
    return shared().PassesStarted();
}

std::uint64_t ShortDispatchesRecorded() {
    return shared().ShortDispatchesRecorded();
}

std::size_t RecordChainedRun(const Context& context, std::span<const RunDraw> run, RunSteps& steps) {
    return shared().RecordChainedRun(context, run, steps);
}

bool StartsPasses() {
    return DrawRecorder::startsPasses();
}

bool DrawChainOpen() {
    return drawChainOpen().load(std::memory_order_acquire);
}

bool ImagesBesideCopy(const Context& context, const Pm4::MemoryCopy& copy) {
    return shared().ImagesBesideCopy(context, copy);
}

std::uint64_t StoresPassed() {
    return shared().StoresPassed();
}

bool StorePassesChains(std::uint64_t address, std::uint64_t bytes) {
    return shared().StorePassesChains(address, bytes);
}

void BreakDrawChain() {
    drawChainBreaks().fetch_add(1u, std::memory_order_acq_rel);
}

void BreakDispatchChain() {
    dispatchChainBreaks().fetch_add(1u, std::memory_order_acq_rel);
}

bool RecordShortDispatch(const Context& context, const std::shared_ptr<const Resolve::ResolvedDraw>& dispatch, const std::array<std::uint32_t, 3>& groups, const DrawPacks::Pack& pack, std::uint32_t packDraw, const DispatchesAhead& ahead) {
    const auto started = TickClock::now();
    if (!shared().RecordShortDispatch(context, dispatch, groups, {&pack, packDraw}, ahead)) return false;
    StageCosts::Note(StageCosts::Stage::Record, elapsed(started));
    return true;
}

bool RecordResolved(const Context& context, const Resolve::ResolvedDraw& draw, const Pm4::DrawParameters& parameters, std::string& reason) {
    return shared().Record(context, draw, parameters, reason, nullptr);
}

bool RecordResolved(const Context& context, const std::shared_ptr<const Resolve::ResolvedDraw>& draw, const Pm4::DrawParameters& parameters, std::string& reason) {
    return shared().Record(context, *draw, parameters, reason, &draw);
}

bool RecordColorMetadataPass(const Context& context, const Graphics::ColorMetadataPass& pass, std::string& reason) {
    return shared().RecordColorMetadataPass(context, pass, reason);
}

bool RecordDepthExpandPass(const Context& context, const Graphics::DepthExpandPass& pass, std::string& reason) {
    return shared().RecordDepthExpandPass(context, pass, reason);
}

void NoteRecordFrame() {
    if (!RecordPlans::Enabled()) return;
    shared().NoteRecordFrame();
}

bool RunNotesPending() {
    return pendingRunNotes().load(std::memory_order_acquire);
}

void NoteLoopItem(std::uint32_t queue, std::uint64_t run, bool operation) {
    if (!RunNotesPending()) return;
    shared().NoteLoopItem(queue, run, operation);
}

void FlushRunNotes() {
    if (!RunNotesPending()) return;
    shared().FlushRunNotes();
}

void PrebuildDraw(const Context& context, const Resolve::ResolvedDraw& draw) {
    shared().PrebuildDraw(context, draw);
}

bool RecordDrawPipelinePending(const Context& context, const Resolve::ResolvedDraw& draw, bool prioritize) {
    return shared().DrawPipelinePending(context, draw, prioritize);
}

static RecordAhead::Prepared prepareAhead(const Resolve::ResolvedDraw& work, std::uint64_t submission, std::uint64_t floor, bool again, bool waits) {
    RecordAhead::Prepared prepared;
    prepared.ranges = DrawRecorder::ConsumeReadsAhead(work, submission, floor, prepared.busy, waits);
    if (again || !IsDraw(work.operation.kind)) return prepared;
    if (const auto device = Resolve::AttachedDevice(); device != nullptr) prepared.pipeline = shared().FindPipelineAhead(device->graphicsContextRef(), work);
    return prepared;
}

RecordAhead::Prepared PrepareAhead(const Resolve::ResolvedDraw& work, std::uint64_t submission, std::uint64_t floor, bool again) {
    return prepareAhead(work, submission, floor, again, true);
}

bool PrepareOnBuilder(const Resolve::ResolvedDraw& work, std::uint64_t submission) {
    if (!RecordAhead::OnBuilders()) return false;
    const auto prepared = prepareAhead(work, submission, 0u, false, false);
    return prepared.pipeline && !prepared.busy;
}

void AnswerOnBuilder(const std::shared_ptr<const DrawPacks::Pack>& pack, std::uint32_t draw, std::uint64_t submission) {
    if (pack == nullptr) return;
    const MemoryCore::RecordingSubmission recording(submission);
    static_cast<void>(DrawPacks::AnswerMemory({pack, draw}));
}

bool RecordDispatchPrecheck(const Context& context, VulkanDevice& owner, const Resolve::ResolvedDraw& dispatch, std::string& reason) {
    return shared().DispatchPrecheck(context, owner, dispatch, reason);
}

bool RecordDispatchPipelinePending(const Context& context, VulkanDevice& owner, const Resolve::ResolvedDraw& dispatch) {
    return shared().DispatchPipelinePending(context, owner, dispatch);
}

void BeginDispatchPipelineWait() {
    shared().BeginDispatchPipelineWait();
}

void EndDispatchPipelineWait() {
    shared().EndDispatchPipelineWait();
}

bool RecordDispatch(const Context& context, const Resolve::ResolvedDraw& dispatch, const std::array<std::uint32_t, 3>& groups, std::string& reason, const DispatchesAhead& ahead) {
    const auto started = TickClock::now();
    const bool recorded = shared().RecordDispatch(context, dispatch, groups, reason, ahead);
    if (recorded && StoryEnabled_nid_no_patch()) {
        bool counts = true;
        for (const auto& use : dispatch.uses) {
            // Ranges wider than 256 MiB are whole-heap bindings: they would claim every display buffer.
            if (!use.write || use.size == 0u || use.size > (256u << 20u)) continue;
            storyWrite(StoryWriter::Dispatch, dispatch, use.address, use.size, counts);
            counts = false;
        }
        if (counts) storyWrite(StoryWriter::Dispatch, dispatch, 0, 0, true);
    }
    StageCosts::Note(StageCosts::Stage::Record, elapsed(started));
    return recorded;
}

void PrebuildDispatch(const Context& context, VulkanDevice& owner, const Resolve::ResolvedDraw& dispatch) {
    shared().Prebuild(context, owner, dispatch);
}

void RefuseUnrecorded(std::string_view work, std::uint64_t codeAddress, std::string_view reason) {
    StorySkipped_nid_no_patch(work == "dispatch" ? "recode refused a dispatch" : "recode refused a draw", true);
    if (!reason.empty()) {
        Downgrades::RefuseExistingPath(codeAddress, work, reason);
        return;
    }
    const auto refusal = Resolve::TakeRefusal();
    if (refusal == "no device" || (refusal.empty() && Resolve::Surfaces() == nullptr)) return;
    Downgrades::RefuseExistingPath(codeAddress, work, refusal.empty() ? std::string("not resolved in time") : "resolve refused it: " + refusal);
}

std::string RecordLine() {
    return shared().Line();
}

}
