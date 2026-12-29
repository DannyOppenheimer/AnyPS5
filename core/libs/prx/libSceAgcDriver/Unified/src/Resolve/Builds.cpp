#include "prx/libSceAgcDriver/Unified/src/Resolve/Resolver.hpp"

namespace AgcDriver::Unified::Resolve {

namespace {

inline std::shared_ptr<const ResolvedDraw> Resolver::finishBuiltDispatch(BuiltDrawJob& job, std::vector<Plans::StageLearn>* learned) {
    dispatchTotals.draws++;
    if (refill == nullptr) {
        dispatchTotals.noDevice++;
        noteRefusal("no device");
        return nullptr;
    }
    for (std::size_t phase = 0; phase < PhaseCount; ++phase) dispatchTotals.phases[phase] += job.Programs().nanoseconds[phase];
    dispatchTotals.programNanoseconds += job.buildNanoseconds;
    if (!job.built) {
        refuse(dispatchTotals, job.reason);
        return nullptr;
    }
    const auto slotsStarted = std::chrono::steady_clock::now();
    ResolvedDraw dispatch{job.operation, {}, {}, true};
    const auto& facts = job.operation.dispatch;
    if (facts.indirect) {
        dispatchTotals.indirect++;
        if (facts.indirectAddress != 0u) dispatch.uses.push_back({facts.indirectAddress, 3u * sizeof(std::uint32_t), false});
        else dispatch.complete = false;
    }
    dispatch.decodeReads = job.Programs().decodeReads;
    for (const auto& [address, size] : dispatch.decodeReads) {
        if (address != 0u && size != 0u) dispatch.uses.push_back({address, size, false});
    }
    const auto beforeTargets = dispatch.uses.size();
    auto resolved = resolveStages(dispatchTotals, std::move(dispatch), job.Programs(), job.Whole(), beforeTargets, slotsStarted, learned);
    return resolved;
}

inline std::shared_ptr<const ResolvedDraw> Resolver::finishBuiltDraw(BuiltDrawJob& job, std::vector<Plans::StageLearn>* learned) {
    totals.draws++;
    if (refill == nullptr) {
        totals.noDevice++;
        noteRefusal("no device");
        return nullptr;
    }
    for (std::size_t phase = 0; phase < PhaseCount; ++phase) totals.phases[phase] += job.Programs().nanoseconds[phase];
    totals.programNanoseconds += job.buildNanoseconds;
    if (!job.built) {
        std::vector<GuestUse> targets;
        TargetUses(job.Whole(), targets);
        noteTargetWrites(targets);
        refuse(totals, job.reason);
        return nullptr;
    }
    const auto slotsStarted = std::chrono::steady_clock::now();
    if (!firstBuilt) {
        firstBuilt = true;
        std::fprintf(stderr, "[recode-resolve] first program set: %zu stages\n", job.Programs().stages.size());
    }
    ResolvedDraw draw{job.operation, {}, {}, true};
    const auto& facts = job.operation.draw;
    if (facts.indexed && facts.indexAddress != 0u) draw.uses.push_back({facts.indexAddress, static_cast<std::uint64_t>(facts.indexCount) * facts.indexSize, false});
    if (facts.indirect) {
        totals.indirect++;
        if (facts.indirectAddress != 0u && facts.indirectBytes != 0u) draw.uses.push_back({facts.indirectAddress, facts.indirectBytes, false});
        else draw.complete = false;
        if (facts.countAddress != 0u) draw.uses.push_back({facts.countAddress, sizeof(std::uint32_t), false});
    }
    draw.decodeReads = job.Programs().decodeReads;
    for (const auto& [address, size] : draw.decodeReads) {
        if (address != 0u && size != 0u) draw.uses.push_back({address, size, false});
    }
    const auto beforeTargets = draw.uses.size();
    TargetUses(job.Programs().decode.state, draw.uses);
    noteTargetWrites(std::span<const GuestUse>(draw.uses).subspan(beforeTargets));
    totals.targetUses += draw.uses.size() - beforeTargets;
    draw.targetBegin = beforeTargets;
    draw.targetEnd = draw.uses.size();
    auto state = std::make_shared<Graphics::State>(job.Programs().decode.state);
    state->passShape = DrawChain::PassShapeOf(*state);
    draw.state = std::move(state);
    draw.offsets = frontOffsets(job.Programs());
    return resolveStages(totals, std::move(draw), job.Programs(), job.Whole(), beforeTargets, slotsStarted, learned);
}

}

}
