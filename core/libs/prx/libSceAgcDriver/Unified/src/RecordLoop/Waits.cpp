#include "prx/libSceAgcDriver/Unified/src/RecordLoop/Runner.hpp"

namespace AgcDriver::Unified::Loop {

namespace {

constexpr auto WaitLongest = std::chrono::microseconds(1000);

void noteGapStage(const char* name, std::uint64_t spent) {
    auto& gap = gapStages();
    const auto found = std::find_if(gap.spent.begin(), gap.spent.end(), [&](const auto& entry) { return entry.first == name; });
    if (found != gap.spent.end()) found->second += spent;
    else gap.spent.emplace_back(name, spent);
}

void awaitLabelChange(std::uint64_t seen, std::chrono::microseconds longest) {
    auto& changes = labelChanges();
    changes.waiters.fetch_add(1);
    {
        std::unique_lock lock(changes.mutex);
        changes.changed.wait_for(lock, longest, [&] { return changes.serial.load() != seen; });
    }
    changes.waiters.fetch_sub(1);
}

inline void Runner::wait(VulkanDevice& device, const Item& item) {
    const auto& operation = item.operation;
    if (operation.address == 0u || (operation.size != 4u && operation.size != 8u) || operation.function == 0u) return;
    totals().waits.fetch_add(1, std::memory_order_relaxed);
    stage("waiting on memory");
    const auto started = TickClock::now();
    if (parkable) {
        if (!probeWait(operation, started)) {
            parkNext = true;
            captureLoopEvent("wait blocked", operation, operation.address, 0u, '-');
        }
        return;
    }
    const StoryWaitScope story("WaitRegMem", reinterpret_cast<const void*>(static_cast<std::uintptr_t>(operation.address)), "gpu label");
    auto warned = started;
    for (;;) {
        const auto seen = labelChanges().serial.load();
        if (probeWait(operation, started)) return;
        totals().waitPolls.fetch_add(1, std::memory_order_relaxed);
        if (const auto now = TickClock::now(); now - lastWaitSubmit >= WaitSubmitInterval) {
            lastWaitSubmit = now;
            std::lock_guard lock(RecordMutex());
            auto* recorder = device.graphicsContextRef().recorder;
            if (recorder != nullptr) {
                submitRecorder(*recorder, SubmitCause::Parked);
                static_cast<void>(recorder->Reap());
            }
        }
        if (const auto now = TickClock::now(); now - warned > WaitReport) {
            warned = now;
            const auto latest = Labels::Table().Latest(operation.address, static_cast<std::size_t>(operation.size));
            std::fprintf(stderr, "[recode-loop] queue 0x%x waits %.1f s at 0x%llx (function %u ref 0x%llx mask 0x%llx; guest 0x%llx, label table %s0x%llx, pending %d, submission %llu)\n", queue, std::chrono::duration<double>(now - started).count(), static_cast<unsigned long long>(operation.address), static_cast<unsigned>(operation.function), static_cast<unsigned long long>(operation.value), static_cast<unsigned long long>(operation.mask), static_cast<unsigned long long>(guestValue(operation)), latest ? "" : "none ", latest ? static_cast<unsigned long long>(latest->value) : 0ull, LabelsPending(operation.address, static_cast<std::size_t>(operation.size)) ? 1 : 0, static_cast<unsigned long long>(operation.submission));
        }
        awaitLabelChange(seen, WaitLongest);
    }
}

inline std::uint64_t Runner::guestValue(const Operation& operation) {
    const auto bytes = static_cast<std::size_t>(operation.size);
    const bool readable = GuestMemory::Accessible(reinterpret_cast<const void*>(static_cast<std::uintptr_t>(operation.address)), bytes);
    return readable && MemoryCore::Get().WriterAwaited(operation.address) == 0u ? Pm4::LoadLabel(operation.address, bytes) : 0u;
}

inline std::optional<Runner::Answer> Runner::findAnswer(const Operation& operation) {
    const auto bytes = static_cast<std::size_t>(operation.size);
    const auto compares = [&](std::uint64_t value) { return Pm4::WaitCompares(operation.function, operation.value, operation.mask, value); };
    if (LabelsPending(operation.address, bytes)) {
        const auto latest = Labels::Table().Latest(operation.address, bytes);
        if (!latest || !compares(latest->value)) return std::nullopt;
        totals().waitsFromTable.fetch_add(1, std::memory_order_relaxed);
        return Answer{latest->floor, latest->value, 't'};
    }
    if (!GuestMemory::Accessible(reinterpret_cast<const void*>(static_cast<std::uintptr_t>(operation.address)), bytes)) return std::nullopt;
    if (const auto writer = MemoryCore::Get().WriterAwaited(operation.address); writer != 0u) {
        RequestSubmit(writer);
        honourSubmitRequest();
        return std::nullopt;
    }
    const auto latest = Labels::Table().Latest(operation.address, bytes);
    const auto guest = Pm4::LoadLabel(operation.address, bytes);
    if (!compares(guest)) {
        if (latest && compares(latest->value) && Labels::Table().StoredSinceSubmitted(operation.submission, latest->stamp)) {
            totals().waitsReachedLate.fetch_add(1, std::memory_order_relaxed);
            return Answer{latest->floor, latest->value, 'l'};
        }
        waitBlocked = true;
        waitSources.Blocked(operation.address, guest, latest);
        return std::nullopt;
    }
    totals().waitsFromGuest.fetch_add(1, std::memory_order_relaxed);
    if (!waitSources.OwnStore(operation.address, guest, latest)) {
        const bool earlyValid = operation.earlyWaitFloor != 0u
            && !waitBlocked
            && guest == operation.earlyWaitValue
            && (!latest || latest->stamp <= operation.earlyWaitLabelStamp)
            && !Events::Shared().ChangedSincePrecise(operation.address, bytes, operation.earlyWaitSharedStamp, 0u);
        std::uint64_t floor = earlyValid ? operation.earlyWaitFloor : 0u;
        if (floor == 0u) floor = MemoryCore::Get().QuietWaitFloor(operation.submission, operation.address, bytes, latest ? latest->floor : 0u, !waitBlocked);
        if (floor == 0u) floor = MemoryCore::Get().BumpCheckEpoch();
        return Answer{floor, guest, 'g'};
    }
    totals().waitsFromOwnStores.fetch_add(1, std::memory_order_relaxed);
    return Answer{latest->floor, guest, 'o'};
}

inline bool Runner::takeOver(const Operation& operation) {
    if (answer->floor <= std::max(handedFloor, MemoryCore::Get().SubmissionEpochOf(operation.submission))) return true;
    if (!Intake::CollectedFor(answer->floor)) {
        if (!std::exchange(answer->heldBack, true)) totals().waitsHeldBack.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    handedFloor = answer->floor;
    totals().waitsHandedOver.fetch_add(1, std::memory_order_relaxed);
    return true;
}

inline bool Runner::probeWait(const Operation& operation, TickClock::time_point started) {
    if (!answer) answer = findAnswer(operation);
    if (!answer || !takeOver(operation)) return false;
    MemoryCore::Get().BumpStateEpoch();
    noteWait(operation, answer->source, answer->value, started);
    answer.reset();
    waitBlocked = false;
    return true;
}

inline void Runner::TraceStep(std::int64_t nanoseconds) const {
    constexpr std::int64_t LongStep = 200000;
    if (nanoseconds >= LongStep) FrameTimeline::TraceNamed(FrameTimeline::Event::LongStep, static_cast<std::uint64_t>(nanoseconds), queue, stageName);
    if (parked) FrameTimeline::Trace(FrameTimeline::Event::QueueParked, parked->operation.address, queue);
}

inline void Runner::captureLoopEvent(const char* what, const Operation& operation, std::uint64_t address, std::uint64_t value, char source) const {
    if (!Record::CapturesLoopEvents()) return;
    char line[256];
    std::snprintf(line, sizeof(line), "q%u submission %llu offset %u %s 0x%llx function %u ref 0x%llx mask 0x%llx value 0x%llx from %c", queue, static_cast<unsigned long long>(operation.submission), static_cast<unsigned>(operation.packetOffset), what, static_cast<unsigned long long>(address), static_cast<unsigned>(operation.function), static_cast<unsigned long long>(operation.value), static_cast<unsigned long long>(operation.mask), static_cast<unsigned long long>(value), source);
    Record::NoteCaptureEvent(line);
}

inline void Runner::noteWait(const auto& operation, char source, std::uint64_t guest, TickClock::time_point started) const {
    captureLoopEvent("wait passed", operation, operation.address, guest, source);
    static const bool noted = std::getenv("APS5_RECODE_HANG_PROGRAMS") != nullptr;
    if (!noted) return;
    static const auto origin = TickClock::now();
    const auto now = TickClock::now();
    auto& history = waitHistory();
    std::lock_guard lock(history.mutex);
    auto& [ring, next] = history.rings[queue];
    ring[next++ % ring.size()] = {operation.submission, static_cast<std::uint32_t>(operation.packetOffset), operation.address, operation.value, operation.mask, static_cast<std::uint32_t>(operation.function), guest, source, std::chrono::duration<double>(now - started).count(), std::chrono::duration<double>(now - origin).count()};
}

inline void Runner::stage(const char* name) {
    if (name == stageName) return;
    settleStage();
    stageName = name;
    if (busy != nullptr) busy->stage.store(name, std::memory_order_relaxed);
}

inline void Runner::settleStage() {
    const auto now = TickClock::now();
    const auto spent = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(now - stageSince).count());
    stageSince = now;
    if (longFrameNanoseconds() != 0u) noteGapStage(stageName, spent);
    for (std::size_t probe = 0, slot = stageSlot(stageName); probe < stageTimes.size(); ++probe, slot = (slot + 1u) % stageTimes.size()) {
        if (stageTimes[slot].first == nullptr) stageTimes[slot].first = stageName;
        if (stageTimes[slot].first != stageName) continue;
        stageTimes[slot].second += spent;
        return;
    }
}

inline std::string Runner::stageLine() {
    settleStage();
    std::ranges::sort(stageTimes, std::ranges::greater{}, &std::pair<const char*, std::uint64_t>::second);
    std::uint64_t total = 0;
    for (const auto& [name, spent] : stageTimes) total += spent;
    std::string line;
    char text[128];
    for (const auto& [name, spent] : stageTimes) {
        if (name == nullptr || spent * 1000u < total) continue;
        std::snprintf(text, sizeof(text), "%s%s %.0f ms", line.empty() ? "" : ", ", name, static_cast<double>(spent) / 1e6);
        line += text;
    }
    stageTimes = {};
    return line;
}

inline void Runner::setDispatchPipelineWait(bool active) {
    if (dispatchPipelineWaitNoted == active) return;
    dispatchPipelineWaitNoted = active;
    if (active) Record::BeginDispatchPipelineWait();
    else Record::EndDispatchPipelineWait();
}

inline void Runner::setPipelineClockPause(bool active) {
    if (pipelineClockPaused == active) return;
    pipelineClockPaused = active;
    if (!HostStall::PauseClockForCompilation()) return;
    if (active) KernelPauseGuestClock_nid_no_patch();
    else KernelResumeGuestClock_nid_no_patch();
}

inline void Runner::setPipelineHostStall(bool active) {
    if (active) {
        if (pipelineHostStall == 0) pipelineHostStall = KernelBeginHostStall_nid_no_patch();
    } else if (pipelineHostStall != 0) {
        KernelEndHostStall_nid_no_patch(pipelineHostStall);
        pipelineHostStall = 0;
    }
}

}

}
