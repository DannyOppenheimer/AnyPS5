#include "prx/libSceAgcDriver/Unified/src/Resolve/Resolver.hpp"

namespace AgcDriver::Unified::Resolve {

namespace {

inline void Resolver::checkBuiltDraw(BuiltDrawJob& job) {
    ProgramSet serial;
    std::string reason;
    const auto& targets = *job.targets;
    const ProgramInputs inputs{job.state.Whole(), *job.submission->shaders, *targets.context, targets.graphics, targets.fixedSlots, targets.templates};
    bool built = false;
    try {
        if (job.dispatch) {
            ProgramInputs computeInputs = inputs;
            computeInputs.computeWave32 = &targets.wave32;
            computeInputs.computeWave64 = &targets.wave64;
            built = BuildComputeProgram(computeInputs, job.operation.dispatch, serial, reason);
        } else {
            built = BuildPrograms(inputs, job.operation.draw, serial, reason);
        }
    } catch (const std::exception& error) {
        built = false;
        reason = error.what();
    }
    parallelChecks++;
    std::string difference;
    if (built != job.built) difference = built ? "only the serial build succeeded" : "only the pool's build succeeded";
    else if (built) difference = ProgramSetDifference(job.Programs(), serial);
    if (!difference.empty()) {
        parallelMismatches++;
        const auto program = job.Programs().stages.empty() ? (serial.stages.empty() ? 0u : serial.stages.back().codeAddress) : job.Programs().stages.back().codeAddress;
        auto kind = difference;
        if (const auto word = kind.find(" word "); word != std::string::npos) kind = kind.substr(0, word);
        if (const auto reads = kind.find("decode reads "); reads != std::string::npos) kind = kind.substr(0, reads + 12u);
        if (job.dispatch) kind = "dispatch " + kind;
        parallelMismatchKinds[kind.substr(0, 120)]++;
        const bool readsOnly = difference.rfind("decode reads", 0) == 0;
        const bool reported = job.dispatch ? !readsOnly && dispatchMismatchesReported < 40u : parallelMismatchesReported < 60u;
        if (reported) {
            if (job.dispatch) dispatchMismatchesReported++;
            else parallelMismatchesReported++;
            std::fprintf(stderr, "[recode-parallel-check] queue 0x%x submission %llu offset %u program %016llx: %s\n", job.operation.queue, static_cast<unsigned long long>(job.operation.submission), job.operation.packetOffset, static_cast<unsigned long long>(Downgrades::ProgramHash(program)), difference.c_str());
        }
    }
    job.Programs() = std::move(serial);
    job.built = built;
    job.reason = std::move(reason);
    const auto now = std::chrono::steady_clock::now();
    if (now - parallelReported < std::chrono::seconds(10)) return;
    parallelReported = now;
    std::string kinds;
    for (const auto& [name, count] : parallelMismatchKinds) kinds += " [" + name + "] " + std::to_string(count) + ";";
    std::fprintf(stderr, "[recode-parallel-check] %llu pool builds rebuilt serially, %llu differed:%s\n", static_cast<unsigned long long>(parallelChecks), static_cast<unsigned long long>(parallelMismatches), kinds.c_str());
}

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
    auto resolved = resolveStages(dispatchTotals, std::move(dispatch), job.Programs(), job.state.Whole(), beforeTargets, slotsStarted, learned);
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
        TargetUses(job.state.Whole(), targets);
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
    draw.state = std::make_shared<const Graphics::State>(job.Programs().decode.state);
    draw.offsets = frontOffsets(job.Programs());
    return resolveStages(totals, std::move(draw), job.Programs(), job.state.Whole(), beforeTargets, slotsStarted, learned);
}

}

}
