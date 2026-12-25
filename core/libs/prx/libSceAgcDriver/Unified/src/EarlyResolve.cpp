#include "prx/libSceAgcDriver/Unified/include/EarlyResolve.hpp"
#include "prx/libSceAgcDriver/Unified/include/Downgrades.hpp"
#include "prx/libSceAgcDriver/Unified/include/MemoryCore.hpp"
#include "prx/libSceAgcDriver/Unified/include/TableUpdates.hpp"
#include <array>
#include <cstdio>
#include <cstdlib>
#include <string_view>

namespace AgcDriver::Unified::EarlyResolve {

namespace {

constexpr std::uint64_t ForcedEvery = 16;

struct Totals {
    std::atomic<std::uint64_t> early{0};
    std::atomic<std::uint64_t> checked{0};
    std::array<std::atomic<std::uint64_t>, static_cast<std::size_t>(Verdict::Count)> verdicts{};
};

Totals& totals() {
    static auto& held = *new Totals();
    return held;
}

std::string_view mode() {
    static const char* value = std::getenv("APS5_RECODE_EARLY_COMPUTE");
    return value == nullptr ? std::string_view{} : std::string_view(value);
}

bool forcesRenewals() {
    static const bool forced = mode() == "renew";
    return forced;
}

Follow followed(std::uint64_t address, std::uint64_t bytes) {
    if (!TableUpdates::Enabled() || !TableUpdates::Tracks(address, bytes)) return Follow::None;
    if (TableUpdates::Stamp(address, bytes) != 0u) return Follow::All;
    if (bytes > Witness::MaxBytes) return Follow::Part;
    std::vector<std::byte> content(static_cast<std::size_t>(bytes));
    const auto cover = TableUpdates::Read(address, bytes, content);
    return cover == TableUpdates::Cover::All ? Follow::All : cover == TableUpdates::Cover::Some ? Follow::Part : Follow::None;
}

bool copy(std::uint64_t address, std::span<std::byte> out) {
    return MemoryCore::TryCopyGuest(address, out.data(), out.size());
}

bool gpuWritten(std::uint64_t address, std::uint64_t bytes) {
    auto& core = MemoryCore::Get();
    return core.Written().Any(address, bytes) || !core.Pages().NoGpuOwnedIn(address, bytes);
}

const char* nameOf(Verdict verdict) {
    switch (verdict) {
        case Verdict::Changed: return "memory changed";
        case Verdict::GpuWritten: return "written by the GPU";
        case Verdict::Unsure: return "not known when it was decoded";
        case Verdict::TableDropped: return "followed table dropped";
        case Verdict::Holds:
        case Verdict::Forced:
        case Verdict::Count: break;
    }
    return "";
}

}

bool Enabled() {
    static const bool on = mode() != "0";
    return on;
}

const Access& GuestAccess() {
    static constexpr Access access{&followed, &copy, &gpuWritten, &TableUpdates::Drops};
    return access;
}

TurnKeepers& Keepers() {
    static auto& held = *new TurnKeepers();
    return held;
}

Verdict CheckAtRecord(const Witness& witness) {
    const auto checked = totals().checked.fetch_add(1, std::memory_order_relaxed);
    const auto verdict = witness.Check(GuestAccess());
    return verdict == Verdict::Holds && forcesRenewals() && checked % ForcedEvery == 0u ? Verdict::Forced : verdict;
}

void NoteEarly() {
    totals().early.fetch_add(1, std::memory_order_relaxed);
}

void NoteRenewed(std::uint64_t program, Verdict verdict) {
    totals().verdicts[static_cast<std::size_t>(verdict)].fetch_add(1, std::memory_order_relaxed);
    if (verdict == Verdict::Forced || !Keepers().Add(program)) return;
    std::fprintf(stderr, "[recode-early-compute] program %016llx keeps its turn from now on: %s\n", static_cast<unsigned long long>(Downgrades::ProgramHash(program)), nameOf(verdict));
}

std::string Line() {
    const auto& all = totals();
    const auto of = [](const std::atomic<std::uint64_t>& value) { return static_cast<unsigned long long>(value.load(std::memory_order_relaxed)); };
    const auto verdict = [&](Verdict which) { return of(all.verdicts[static_cast<std::size_t>(which)]); };
    char text[320];
    std::snprintf(text, sizeof(text), "[recode-early-compute] decoded early %llu, checked %llu; decoded again: %llu changed, %llu written by the GPU, %llu not known, %llu table dropped, %llu forced; programs keeping their turn %zu", of(all.early), of(all.checked), verdict(Verdict::Changed), verdict(Verdict::GpuWritten), verdict(Verdict::Unsure), verdict(Verdict::TableDropped), verdict(Verdict::Forced), Keepers().Size());
    return text;
}

}
