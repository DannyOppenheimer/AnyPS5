#include "prx/libSceAgcDriver/Unified/src/DrawRecorder/Recorder.hpp"

namespace AgcDriver::Unified::Record {

namespace {

constexpr std::uint64_t SleepScanBytes = 64ull << 10u;

inline bool DrawRecorder::readsUnknownAddresses(const Resolve::ResolvedDraw& operation) {
    if (std::ranges::none_of(operation.layout.bindings, [](const auto& binding) { return binding.source == Bindings::Source::PageTable; })) return false;
    return std::ranges::any_of(operation.stages, [this](const Resolve::ResolvedStage& stage) { return shaderHasUnattributedBdaAccess(stage); });
}

inline void DrawRecorder::sleepingAt(const PageTable& pages, std::span<const std::byte> bytes) {
    for (std::size_t offset = 0; offset + 8u <= bytes.size(); offset += 4u) {
        std::uint64_t value = 0;
        std::memcpy(&value, bytes.data() + offset, sizeof(value));
        const auto address = value & 0xffffffffffffull;
        const auto base = pages.SleepingHalf(address);
        if (base == 0u || std::ranges::find(describedStarts, address) != describedStarts.end()) continue;
        if (std::ranges::find(sleepingHalves, base) == sleepingHalves.end()) sleepingHalves.push_back(base);
    }
}

inline void DrawRecorder::wakePointed(PageTable& pages, const Resolve::ResolvedDraw& operation) {
    sleepingHalves.clear();
    describedStarts.clear();
    for (const auto& stage : operation.stages) {
        for (const auto& known : stage.knownBuffers) {
            if (!known.pointer && known.address != 0u) describedStarts.push_back(known.address);
        }
    }
    if (!operation.stages.empty()) {
        for (const auto& attribute : operation.stages.front().program.vertexAttributes) describedStarts.push_back(DrawInputs::VertexAddress(attribute));
    }
    for (const auto& stage : operation.stages) {
        if (stage.program.capture == nullptr) continue;
        sleepingAt(pages, std::as_bytes(std::span(stage.program.capture->snapshot.userData)));
        sleepingAt(pages, std::as_bytes(std::span(stage.program.capture->snapshot.flattenedSrt)));
    }
    auto budget = SleepScanBytes;
    const auto submission = operation.operation.submission;
    const auto stamp = Events::Shared().SettledSerial();
    const auto generation = pages.SleepGeneration();
    for (const auto& [address, size] : operation.decodeReads) {
        if (address == 0u || size == 0u || budget == 0u) continue;
        const auto bytes = std::min(size, budget);
        auto& memo = sleepScans[static_cast<std::size_t>(((address * 11400714819323198485ull) ^ (bytes * 14029467366897019727ull)) >> 55u) & (sleepScans.size() - 1u)];
        if (memo.address == address && memo.bytes == bytes && memo.generation == generation && (memo.submission == submission || !Events::Shared().ChangedSince(address, bytes, memo.stamp))) {
            memo.submission = submission;
            continue;
        }
        if (!rangeReadableCached(address, bytes) || !pages.NoGpuOwnedIn(address, bytes)) continue;
        budget -= bytes;
        const auto before = sleepingHalves.size();
        sleepingAt(pages, std::span(reinterpret_cast<const std::byte*>(address), static_cast<std::size_t>(bytes)));
        if (sleepingHalves.size() == before) memo = {address, bytes, stamp, generation, submission};
    }
    for (const auto base : sleepingHalves) {
        pages.KeepAwake(base);
        sleepingSpans.emplace_back(base, HalfRegionBytes);
    }
}

inline bool DrawRecorder::copiedIfChanged(const Resolve::ResolvedDraw& operation, const GuestUse& use) {
    if (use.write) return false;
    std::size_t copies = 0;
    if (use.size <= DrawInputs::KnownCopyLimitBytes) {
        for (const auto& stage : operation.stages) {
            copies += static_cast<std::size_t>(std::ranges::count_if(stage.knownBuffers, [&](const auto& known) { return known.address == use.address && known.bytes == use.size && !known.written; }));
        }
    }
    const bool decodes = std::ranges::any_of(operation.layout.bindings, [](const auto& binding) { return binding.source == Bindings::Source::PageTable; });
    if (!decodes) copies += static_cast<std::size_t>(std::ranges::count(operation.decodeReads, std::pair{use.address, use.size}));
    if (copies == 0u) return false;
    const auto same = [&](const GuestUse& other) { return other.address == use.address && other.size == use.size; };
    if (static_cast<std::size_t>(std::ranges::count_if(operation.uses, same)) > copies) return false;
    const auto& pages = MemoryCore::Get().Pages();
    return pages.NoGpuOwnedIn(use.address, use.size) && !pages.GpuWrittenIn(use.address, use.size);
}

inline bool DrawRecorder::wakeFor(const Resolve::ResolvedDraw& operation) {
    auto& pages = MemoryCore::Get().Pages();
    if (!pages.AnySleeping()) return false;
    sleepingSpans.clear();
    for (const auto& use : operation.uses) {
        if (use.size != 0u && pages.SleepingIn(use.address, use.size) && !copiedIfChanged(operation, use)) sleepingSpans.emplace_back(use.address, use.size);
    }
    if (readsUnknownAddresses(operation)) wakePointed(pages, operation);
    if (sleepingSpans.empty()) return false;
    static_cast<void>(RouteMemory::ConsumeIn(sleepingSpans));
    return true;
}

}

}
