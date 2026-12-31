#include "prx/libSceAgcDriver/Unified/src/RecordLoop/Runner.hpp"

namespace AgcDriver::Unified::Loop {

namespace {

void reportGap() {
    const auto limit = longFrameNanoseconds();
    if (limit == 0u) return;
    static const auto started = TickClock::now();
    auto& gap = gapStages();
    const auto now = TickClock::now();
    const auto spent = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(now - gap.lastFlip).count());
    const auto draws = totals().draws.load(std::memory_order_relaxed);
    const auto dispatches = totals().dispatches.load(std::memory_order_relaxed);
    const auto waits = totals().waits.load(std::memory_order_relaxed);
    if (spent >= limit) {
        std::ranges::sort(gap.spent, [](const auto& left, const auto& right) { return left.second > right.second; });
        std::string line;
        char text[128];
        for (const auto& [name, stageSpent] : gap.spent) {
            if (stageSpent < 1000000u) continue;
            std::snprintf(text, sizeof(text), "%s%s %.0f ms", line.empty() ? "" : ", ", name, static_cast<double>(stageSpent) / 1e6);
            line += text;
        }
        std::fprintf(stderr, "[recode-long-frame] %.0f ms between flips at %.1f s: %s; draws %llu, dispatches %llu, waits %llu (parked %.0f ms in all, %llu over 50 ms, longest %.0f ms on queue 0x%x at %s0x%llx for 0x%llx, %s, submission %llu)\n", static_cast<double>(spent) / 1e6, std::chrono::duration<double>(now - started).count(), line.c_str(), static_cast<unsigned long long>(draws - gap.draws), static_cast<unsigned long long>(dispatches - gap.dispatches), static_cast<unsigned long long>(waits - gap.waits), static_cast<double>(gap.parkedNanoseconds) / 1e6, static_cast<unsigned long long>(gap.longWaits), static_cast<double>(gap.longestWait) / 1e6, gap.longestQueue, gap.longestAddress == 0u ? "rendering " : "", static_cast<unsigned long long>(gap.longestAddress), static_cast<unsigned long long>(gap.longestValue), gap.longestFromTable ? "label table" : "guest memory", static_cast<unsigned long long>(gap.longestSubmission));
    }
    gap.parkedNanoseconds = 0;
    gap.longWaits = 0;
    gap.longestWait = 0;
    gap.spent.clear();
    gap.lastFlip = now;
    gap.draws = draws;
    gap.dispatches = dispatches;
    gap.waits = waits;
}

inline void Runner::handle(const Item& item) {
    RouteMemory::DrainMappingChanges();
    if (item.operation.submission != tracedSubmission) {
        tracedSubmission = item.operation.submission;
        FrameTimeline::Trace(FrameTimeline::Event::RecordBegins, tracedSubmission, queue);
    }
    if (item.operation.kind != OpKind::Draw && item.operation.kind != OpKind::DrawIndirect && item.operation.kind != OpKind::Marker && !(item.operation.function == 0u && (item.operation.plainRelease || (!item.words.empty() && Pm4::PlainRelease(item.words))))) {
        const bool stores = item.operation.kind == OpKind::SampleDump || (item.operation.kind == OpKind::LabelStore && item.operation.function == 0u && item.operation.size != 0u);
        if (!stores || !Record::StorePassesChains(item.operation.address, item.operation.size)) Record::BreakDrawChain();
        if (!IsDispatch(item.operation.kind)) Record::BreakDispatchChain();
    }
    if (Record::RunNotesPending()) {
        const auto kind = item.operation.kind;
        const bool operation = item.resolved != nullptr && item.guards.empty() && (kind == OpKind::Draw || kind == OpKind::DrawIndirect || kind == OpKind::Dispatch || kind == OpKind::DispatchIndirect);
        Record::NoteLoopItem(item.operation.queue, item.operation.structure.run, operation);
    }
    if (item.operation.predicated && item.guards.empty()) totals().predicated.fetch_add(1, std::memory_order_relaxed);
    if (item.operation.kind == OpKind::SubmissionEnd) {
        sendCounters();
        FrameTimeline::Trace(FrameTimeline::Event::RecordEnds, item.operation.submission, queue);
        if (const auto* hook = completionHook.load(std::memory_order_acquire); hook != nullptr && hook->hook != nullptr) hook->hook(hook->owner, item.operation.submission, nullptr);
        return;
    }
    if (item.operation.kind == OpKind::RenderingWait) {
        stage("waiting for rendering");
        parkNext = !renderingReady(item) && !renderingStopped;
        return;
    }
    if (item.operation.kind == OpKind::Flip) {
        releaseFlip(item);
        return;
    }
    const auto device = Resolve::AttachedDevice();
    if (device == nullptr) {
        if (item.operation.kind != OpKind::Wait && item.operation.kind != OpKind::Flip && item.operation.kind != OpKind::Marker && item.operation.kind != OpKind::SubmissionEnd && item.operation.kind != OpKind::RenderingWait) Record::RefuseUnrecorded("loop operation", 0, "the recode has no device yet");
        return;
    }
    switch (item.operation.kind) {
        case OpKind::Draw:
        case OpKind::DrawIndirect:
            stage("recording a draw");
            draw(*device, item);
            return;
        case OpKind::Dispatch:
        case OpKind::DispatchIndirect:
            stage("recording a dispatch");
            dispatch(*device, item);
            return;
        case OpKind::LabelStore:
        case OpKind::Copy:
        case OpKind::Fill:
            stage("storing");
            store(*device, item);
            if (item.operation.kind == OpKind::Copy || item.operation.kind == OpKind::Fill) MemoryCore::Get().BumpStateEpoch();
            return;
        case OpKind::SampleDump:
            stage("dumping a counter");
            store(*device, item);
            return;
        case OpKind::Wait:
            stage("waiting on memory");
            wait(*device, item);
            return;
        case OpKind::Flip:
        case OpKind::SubmissionEnd:
            return;
        case OpKind::RenderingWait: return;
        case OpKind::Marker:
            stage("sealing pass writes");
            sealPassWrites(*device);
            return;
    }
}

inline bool Runner::guardsPass(const Item& item) {
    totals().guarded.fetch_add(1, std::memory_order_relaxed);
    for (const auto& guard : item.guards) {
        const auto known = std::find_if(decided.begin(), decided.end(), [&](const Decided& entry) { return entry.submission == guard.submission && entry.start == guard.start && entry.condition == guard.condition; });
        const bool passes = known != decided.end() ? known->passes : evaluate(guard);
        if (known == decided.end()) decided[decidedNext++ % decided.size()] = {guard.submission, guard.start, guard.condition, passes};
        if (!passes) {
            totals().skipped.fetch_add(1, std::memory_order_relaxed);
            noteGuard(item, guard, false);
            return false;
        }
    }
    if (!item.guards.empty()) noteGuard(item, item.guards.front(), true);
    return true;
}

inline void Runner::noteGuard(const Item& item, const OperationGuard& guard, bool passes) const {
    static const bool noted = std::getenv("APS5_RECODE_HANG_PROGRAMS") != nullptr;
    if (!noted) return;
    static const auto origin = TickClock::now();
    const auto address = guard.condition ? (static_cast<std::uint64_t>(guard.words[1]) | (static_cast<std::uint64_t>(guard.words[2]) << 32u)) : guard.predication.address;
    auto& history = waitHistory();
    std::lock_guard lock(history.mutex);
    auto& [ring, next] = history.rings[queue];
    ring[next++ % ring.size()] = {item.operation.submission, static_cast<std::uint32_t>(item.operation.packetOffset), address, static_cast<std::uint64_t>(item.operation.opcode), 0u, guard.condition ? 100u : 101u, 0u, passes ? 'r' : 's', 0.0, std::chrono::duration<double>(TickClock::now() - origin).count()};
}

inline void Runner::settle(VulkanDevice& device, const char* why) {
    stage(why);
    for (;;) {
        bool idle = true;
        std::uint64_t submitted = 0;
        Graphics::Recorder* recorder = nullptr;
        {
            std::lock_guard lock(RecordMutex());
            recorder = device.graphicsContextRef().recorder;
            if (recorder != nullptr && !recorder->Idle()) {
                submitRecorder(*recorder, SubmitCause::Settled);
                static_cast<void>(recorder->Reap());
                idle = recorder->Idle();
                submitted = recorder->Submissions();
            }
        }
        if (idle) break;
        if (recorder == nullptr || submitted == 0u || recorder->TimelineValue() == 0u) std::this_thread::sleep_for(std::chrono::microseconds(50));
        else recorder->WaitSerial(submitted);
    }
    Record::DrainHostCopies();
}

inline void Runner::awaitLandings(VulkanDevice& device, std::uint64_t address, std::uint64_t bytes) {
    if (!MemoryCore::Get().LandsLater(address, bytes)) return;
    stage("waiting for landings");
    {
        std::lock_guard lock(RecordMutex());
        if (auto* recorder = device.graphicsContextRef().recorder; recorder != nullptr) static_cast<void>(recorder->Reap());
    }
    Record::WaitForPriorHostCopies();
}

inline bool Runner::evaluate(const OperationGuard& guard) {
    totals().conditionsRead.fetch_add(1, std::memory_order_relaxed);
    const auto conditionAddress = guard.condition ? (static_cast<std::uint64_t>(guard.words[1]) | (static_cast<std::uint64_t>(guard.words[2]) << 32u)) : guard.predication.address;
    const auto conditionBytes = guard.condition ? 4u : Pm4::PredicationBytes(guard.predication);
    if (const auto device = Resolve::AttachedDevice(); device != nullptr && (guard.predication.operation == 1u || MemoryCore::Get().GpuWritesPending(conditionAddress, conditionBytes) || LabelsPending(conditionAddress, conditionBytes))) settle(*device, guard.predication.operation == 1u ? "settling for a Z-pass condition" : MemoryCore::Get().GpuWritesPending(conditionAddress, conditionBytes) ? "settling for a GPU-written condition" : "settling for a label condition");
    else if (device != nullptr) awaitLandings(*device, conditionAddress, conditionBytes);
    stage("reading a condition");
    if (guard.condition) {
        const auto address = static_cast<std::uint64_t>(guard.words[1]) | (static_cast<std::uint64_t>(guard.words[2]) << 32u);
        MemoryCore::Get().FlushGpuWrites(address, 4u);
        const auto value = Pm4::ReadCondition(guard.words);
        return value != 0u;
    }
    static FastTls<QueueState> probeTls;
    auto& probe = probeTls.Get();
    probe.predication = guard.predication;
    probe.sampleDumpBlocks = guard.sampleDumpBlocks;
    MemoryCore::Get().FlushGpuWrites(guard.predication.address, Pm4::PredicationBytes(guard.predication));
    const bool passes = Pm4::PredicationPasses(probe);
    std::uint64_t first = 0;
    if (GuestMemory::Accessible(reinterpret_cast<const void*>(static_cast<std::uintptr_t>(guard.predication.address)), 16u)) std::memcpy(&first, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(guard.predication.address + 8u)), 8u);
    return passes;
}

inline void Runner::releaseFlip(const Item& item) {
    openList.reset();
    stage("releasing a flip");
    FrameTimeline::Note(FrameTimeline::Point::RecordFlip);
    FrameTimeline::Trace(FrameTimeline::Event::FlipRecorded, item.operation.submission);
    Record::NoteRecordFrame();
    totals().flips.fetch_add(1, std::memory_order_relaxed);
    auto& shared = flipHandOver();
    const FlipKey key{item.operation.queue, item.operation.submission, item.operation.packetOffset};
    std::function<void()> release;
    {
        std::lock_guard lock(shared.mutex);
        const auto found = shared.handed.find(key);
        if (found == shared.handed.end()) {
            shared.reached.insert(key);
            return;
        }
        release = std::move(found->second);
        shared.handed.erase(found);
    }
    totals().flipsReleased.fetch_add(1, std::memory_order_relaxed);
    Downgrades::NoteFrame();
    runFlipRelease(release);
    reportGap();
}

}

}
