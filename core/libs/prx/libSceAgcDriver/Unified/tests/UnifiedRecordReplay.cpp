#include "prx/libSceAgcDriver/Unified/include/Events.hpp"
#include "prx/libSceAgcDriver/Unified/include/Images.hpp"
#include "prx/libSceAgcDriver/Unified/include/RecordPlans.hpp"
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <optional>
#include <random>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

using namespace AgcDriver::Unified;
using namespace AgcDriver::Unified::RecordPlans;

namespace {

int failures = 0;

void Expect(bool condition, const std::string& what) {
    if (condition) return;
    std::fprintf(stderr, "FAIL: %s\n", what.c_str());
    ++failures;
}

struct Lane {
    int id = 0;
};

Plan makePlan(const std::shared_ptr<const Lane>& lane, std::uint32_t position, const Generations& generations, std::uint64_t pipeline = 0xabc0u) {
    Plan plan;
    plan.key = {reinterpret_cast<std::uintptr_t>(lane.get()), 0u, 0u, position};
    plan.lanePlan = lane;
    plan.generations = generations;
    plan.pipelineHash = pipeline;
    return plan;
}

void testLearnThenReplay() {
    Store store;
    auto lane = std::make_shared<const Lane>();
    const Generations generations{2u, 7u};
    auto learned = makePlan(lane, 3u, generations);
    const auto key = learned.key;
    store.Learn(std::move(learned), 1u);
    Expect(store.Size() == 1u, "one plan is live after learning");
    auto* found = store.Find(key, 2u);
    Expect(found != nullptr, "the learned plan is found on the next frame");
    if (found == nullptr) return;
    Expect(Check(*found, generations) == Miss::None, "an unchanged plan passes its checks");
    Expect(found->pipelineHash == 0xabc0u && found->generations == generations, "it holds what was learned");
    Expect(found->used == 2u, "finding a plan stamps its use");
    Expect(store.Find({key.lanePlan, 1u, key.prefix, key.position}, 2u) == nullptr, "another queue has no plan");
}

void testGenerationFallback() {
    Store store;
    auto lane = std::make_shared<const Lane>();
    const Generations before{4u, 9u};
    for (std::uint32_t position = 0; position < 4u; ++position) store.Learn(makePlan(lane, position, before), 1u);
    const Generations heapChanged{4u, 10u};
    const Generations epochChanged{6u, 9u};
    std::uint32_t replayed = 0;
    std::uint32_t fellBack = 0;
    for (std::uint32_t position = 0; position < 4u; ++position) {
        auto* plan = store.Find({reinterpret_cast<std::uintptr_t>(lane.get()), 0u, 0u, position}, 2u);
        Expect(plan != nullptr, "every position keeps its plan");
        if (plan == nullptr) continue;
        const auto& now = position == 2u ? heapChanged : position == 3u ? epochChanged : before;
        const auto miss = Check(*plan, now);
        if (miss == Miss::None) ++replayed;
        else {
            Expect(miss == Miss::Generation, "a changed input generation is a generation miss");
            ++fellBack;
            store.Learn(makePlan(lane, position, now), 2u);
        }
    }
    Expect(replayed == 2u && fellBack == 2u, "only the operations whose generation changed fall back");
    auto* relearned = store.Find({reinterpret_cast<std::uintptr_t>(lane.get()), 0u, 0u, 2u}, 3u);
    Expect(relearned != nullptr && Check(*relearned, heapChanged) == Miss::None, "a fallen-back operation replays after relearning");
}

class SeenPrefixes {
public:
    void NextFrame() {
        previous.swap(current);
        current.clear();
    }
    [[nodiscard]] bool Seen(const Runs::Place& place) {
        current.insert(place.prefix);
        return previous.contains(place.prefix);
    }

private:
    std::set<std::uint64_t> previous;
    std::set<std::uint64_t> current;
};

void testPassOrTargetChange() {
    Runs runs;
    SeenPrefixes prefixes;
    const auto frame = [&](std::uint64_t firstRun, const std::vector<std::vector<std::uint64_t>>& keys, std::vector<std::vector<bool>>& matches) {
        matches.clear();
        prefixes.NextFrame();
        for (std::uint32_t ordinal = 0; ordinal < keys.size(); ++ordinal) {
            matches.emplace_back();
            for (std::uint32_t position = 0; position < keys[ordinal].size(); ++position) matches.back().push_back(prefixes.Seen(runs.Note(0u, firstRun + ordinal, position, keys[ordinal][position])));
        }
    };
    std::vector<std::vector<bool>> matches;
    frame(10u, {{1u, 2u, 3u}, {4u, 5u}}, matches);
    Expect(std::ranges::none_of(matches[0], [](bool value) { return value; }), "the first frame has no run to match");
    frame(20u, {{1u, 2u, 3u}, {4u, 5u}}, matches);
    Expect(std::ranges::all_of(matches[0], [](bool value) { return value; }) && std::ranges::all_of(matches[1], [](bool value) { return value; }), "an unchanged frame matches every run");
    frame(30u, {{1u, 9u, 3u}, {4u, 5u}}, matches);
    Expect(matches[0][0] && !matches[0][1] && !matches[0][2], "a changed pass breaks its run from the changed operation on");
    Expect(matches[1][0] && matches[1][1], "a pass change leaves the other runs matching");
    Store store;
    auto lane = std::make_shared<const Lane>();
    const auto key = makePlan(lane, 0u, {}).key;
    store.Learn(makePlan(lane, 0u, {}), 1u);
    lane.reset();
    Expect(store.Find(key, 2u) == nullptr, "a target change that evicts the lane plan drops its record plan");
    Expect(store.Size() == 0u, "the dropped plan is no longer live");
}

void testMergedNotes() {
    std::mt19937_64 random(11u);
    static const char* sources[] = {"draw writes", "dispatch writes"};
    std::vector<NoteRange> perOperation;
    for (int index = 0; index < 300; ++index) {
        const auto begin = 0x1000u + (random() % 0x10000u);
        perOperation.push_back({begin, begin + 1u + (random() % 0x400u), static_cast<std::uintptr_t>(random() % 3u), sources[random() % 2u]});
    }
    perOperation.push_back({0x500u, 0x500u, 0u, sources[0]});
    auto merged = perOperation;
    MergeNotes(merged);
    Expect(merged.size() < perOperation.size(), "merging folds overlapping notes");
    using Owner = std::tuple<std::uintptr_t, const char*>;
    const auto bytesOf = [](const std::vector<NoteRange>& notes) {
        std::map<Owner, std::set<std::uint64_t>> bytes;
        for (const auto& note : notes) {
            for (auto at = note.begin; at < note.end; ++at) bytes[{note.owner, note.source}].insert(at);
        }
        return bytes;
    };
    Expect(bytesOf(merged) == bytesOf(perOperation), "merged notes cover the same bytes per owner and source as the per-operation notes");
    bool disjoint = true;
    for (std::size_t index = 1; index < merged.size(); ++index) {
        const auto& left = merged[index - 1u];
        const auto& right = merged[index];
        if (left.owner == right.owner && left.source == right.source && right.begin <= left.end) disjoint = false;
    }
    Expect(disjoint, "merged notes of one owner and source neither overlap nor touch");
    Expect(Overlaps(merged, perOperation[3].begin, 1u), "a noted byte overlaps the merged notes");
    Expect(!Overlaps(merged, 0x900000u, 16u), "an unnoted range does not overlap");
}

void testLifetime() {
    Store store;
    auto lane = std::make_shared<const Lane>();
    const auto key = makePlan(lane, 0u, {}).key;
    store.Learn(makePlan(lane, 0u, {}), 1u);
    Expect(store.EndFrame(1u + IdleFrames) == 0u, "a plan used within the idle window stays");
    Expect(store.EndFrame(2u + IdleFrames) == 1u, "an idle plan is dropped");
    Expect(store.Find(key, 3u + IdleFrames) == nullptr, "a dropped plan is gone");
}

class FakeSurface final : public Images::DeviceSurface {
public:
    std::uint64_t View(const Images::ViewKey&, std::uint32_t, std::string&) override { return 1u; }
    std::uint32_t Layout() const override { return 0u; }
};

class FakeDevice final : public Images::SurfaceDevice {
public:
    std::shared_ptr<Images::DeviceSurface> Create(const Images::SurfaceKey&, std::span<const std::uint32_t, 8>, std::string&) override { return std::make_shared<FakeSurface>(); }
};

const std::array<std::uint32_t, 8> noWords{};

Images::SurfaceKey surfaceKey(std::uint64_t address, std::uint64_t bytes, std::uint32_t format = 10u) {
    Images::SurfaceKey key;
    key.address = address;
    key.bytes = bytes;
    key.format = format;
    key.width = 64u;
    key.height = 64u;
    key.mips = 1u;
    return key;
}

struct TableFixture {
    FakeDevice device;
    Events::ChangeLog shared;
    Events::ChangeLog writes;
    Images::SurfaceTable table{device, shared, writes};

    std::shared_ptr<Images::Surface> Make(std::uint64_t address, std::uint64_t bytes, std::uint32_t format = 10u) {
        std::string reason;
        return table.Create(surfaceKey(address, bytes, format), noWords, reason);
    }
};

using Ranges = std::vector<std::pair<std::uint64_t, std::uint64_t>>;

void testOccupancy() {
    TableFixture fixture;
    auto& table = fixture.table;
    Expect(!table.Occupied(0x10000000u, 0x100u), "an empty table occupies no block");
    auto small = fixture.Make(0x10008000u, 0x2000u);
    Expect(small != nullptr, "a record is created");
    if (small == nullptr) return;
    Expect(table.Occupied(0x10000000u, 4u), "a use in the record's 64 KiB block is occupied");
    Expect(table.Occupied(0x1000fff0u, 0x20u), "a use crossing into the record's block is occupied");
    Expect(!table.Occupied(0x10010000u, 0x100u), "the next block is free");
    auto large = fixture.Make(0x20000000u, std::uint64_t{24} << 20u, 11u);
    Expect(large != nullptr && table.Occupied(0x20000000u + (std::uint64_t{20} << 20u), 4u), "a large record occupies every block it spans");
    auto same = fixture.Make(0x10004000u, 0x1000u, 12u);
    table.Retire(small, "test");
    Expect(table.Occupied(0x10000000u, 4u), "a block stays occupied while another record holds it");
    table.Retire(same, "test");
    Expect(!table.Occupied(0x10000000u, 0x10000u), "retiring the last record frees its block");
    table.Retire(large, "test");
    Expect(!table.Occupied(0x20000000u, std::uint64_t{24} << 20u), "retiring a large record frees its blocks");
    const std::uint64_t high = Images::OccupancyFlatBlocks * Images::OccupancyBlockBytes + 0x30000u;
    auto far = fixture.Make(high, 0x1000u);
    Expect(far != nullptr && table.Occupied(high - 0x10000u, 0x20000u), "a record above the flat bitmap is found");
    Expect(!table.Occupied(high + 0x10000u, 0x10u), "the block after a record above the flat bitmap is free");
    Expect(table.OccupiedIn(Ranges{{0x1000u, 4u}, {high, 4u}}) && !table.OccupiedIn(Ranges{{0x1000u, 4u}}), "a range list is occupied when any range is");
}

void testPreClearMatchesScans() {
    std::mt19937_64 random(21u);
    for (int round = 0; round < 40; ++round) {
        TableFixture fixture;
        auto& table = fixture.table;
        std::vector<std::shared_ptr<Images::Surface>> records;
        const auto base = 0x40000000ull;
        for (int index = 0; index < 24; ++index) {
            const auto address = base + (random() % 0x2000000u) / 0x1000u * 0x1000u;
            const auto bytes = 0x1000u + (random() % 0x80000u) / 0x1000u * 0x1000u;
            auto record = fixture.Make(address, bytes, 10u + static_cast<std::uint32_t>(index));
            if (record == nullptr) continue;
            static_cast<void>(table.Seed(record));
            if (random() % 2u == 0u) table.MarkGpuWritten(*record);
            records.push_back(record);
        }
        for (std::size_t index = 0; index < records.size(); index += 5u) table.Retire(records[index], "test");
        SpanIndex depth;
        depth.Assign({{base + 0x3000000u, base + 0x3100000u}});
        for (int use = 0; use < 200; ++use) {
            Ranges readers{{base + (random() % 0x3200000u), 4u + random() % 0x20000u}};
            Ranges writers{{base + (random() % 0x3200000u), 4u + random() % 0x20000u}};
            const bool clear = PreClear(table, depth, readers, writers);
            if (!clear) continue;
            const bool acted = !table.StaleOverlappingIn(readers).empty() || !table.GpuNewerOverlappingIn(writers).empty();
            const bool depthActed = depth.Overlaps(readers[0].first, readers[0].second) || depth.Overlaps(writers[0].first, writers[0].second);
            Expect(!acted && !depthActed, "a clear pre-phase check means the write-back and hand-over scans find nothing");
        }
    }
    TableFixture fixture;
    auto written = fixture.Make(0x50000000u, 0x4000u);
    static_cast<void>(fixture.table.Seed(written));
    fixture.table.MarkGpuWritten(*written);
    SpanIndex depth;
    Expect(PreClear(fixture.table, depth, Ranges{{0x5000c000u, 16u}}, {}), "a non-overlapping read in an occupied block stays on the full path");
    Expect(!PreClear(fixture.table, depth, Ranges{{0x50001000u, 16u}}, {}), "a read over a stale written record takes the partial path");
    Expect(!PreClear(fixture.table, depth, {}, Ranges{{0x50001000u, 16u}}), "a write over a gpuNewer record takes the partial path");
    Expect(!fixture.table.StaleOverlappingIn(Ranges{{0x50001000u, 16u}}).empty(), "the partial path's scan finds the written record");
    depth.Assign({{0x60000000u, 0x60100000u}});
    Expect(!PreClear(fixture.table, depth, {}, Ranges{{0x600ff000u, 0x2000u}}), "a write over a depth record takes the partial path");
    Expect(PreClear(fixture.table, depth, Ranges{{0x70000000u, 16u}}, Ranges{{0x70100000u, 16u}}), "uses away from every record take the full path");
}

void testRecordGenerations() {
    TableFixture fixture;
    auto& table = fixture.table;
    std::vector<std::shared_ptr<Images::Surface>> records;
    for (std::uint32_t index = 0; index < 4u; ++index) records.push_back(fixture.Make(0x30000000u + index * 0x100000u, 0x4000u));
    Expect(std::ranges::all_of(records, [](const auto& record) { return record != nullptr; }), "four records are created");
    if (!std::ranges::all_of(records, [](const auto& record) { return record != nullptr; })) return;
    Expect(records[0]->generation != records[1]->generation && records[0]->generation != 0u, "every record starts at its own generation");
    std::vector<std::vector<LearnedRecord>> plans;
    for (const auto& record : records) plans.push_back(std::vector<LearnedRecord>{LearnedRecord{record, record->generation}});
    for (const auto& plan : plans) Expect(RecordsCurrent(plan), "a freshly learned record list is current");
    const auto seeded = records[1]->generation;
    static_cast<void>(table.Seed(records[1]));
    Expect(records[1]->generation != seeded && !Images::Current(*records[1], seeded), "seeding a record raises its generation");
    Images::RaiseGeneration(*records[2]);
    table.Retire(records[3], "test");
    std::uint32_t replayed = 0;
    std::uint32_t fellBack = 0;
    for (const auto& plan : plans) {
        if (RecordsCurrent(plan)) ++replayed;
        else ++fellBack;
    }
    Expect(replayed == 1u && fellBack == 3u, "only the operations whose records were seeded, handed over or retired fall back; the rest of the run replays");
    plans[2] = std::vector<LearnedRecord>{LearnedRecord{records[2], records[2]->generation}};
    Expect(RecordsCurrent(plans[2]), "a fallen-back operation replays after relearning its records");
    const std::weak_ptr<Images::Surface> gone = records[3];
    records[3].reset();
    Expect(!RecordsCurrent(std::vector<LearnedRecord>{LearnedRecord{gone, 1u}}),"a released record is never current");
    const auto before = Counted(Kind::Dispatch, Hit::Miss);
    NoteHit(Kind::Dispatch, Hit::Miss, Miss::Records);
    Expect(Counted(Kind::Dispatch, Hit::Miss) == before + 1u, "a record generation miss is counted for dispatches");
}

void testRunNotes() {
    std::mt19937_64 random(31u);
    Events::ChangeLog perOperation;
    Events::ChangeLog merged;
    const auto perStamp = perOperation.Serial();
    const auto mergedStamp = merged.Serial();
    RunNotes notes;
    notes.Open(0u, 7u);
    Expect(notes.SameRun(0u, 7u) && !notes.SameRun(0u, 8u) && !notes.SameRun(1u, 7u), "run notes belong to one run of one queue");
    const std::uint64_t base = 0x80000000ull;
    std::vector<NoteRange> written;
    for (int operation = 0; operation < 64; ++operation) {
        for (int range = 0; range < 3; ++range) {
            const auto begin = base + (random() % 0x400000u) / 16u * 16u;
            const auto end = begin + 16u + (random() % 0x3000u) / 16u * 16u;
            static_cast<void>(perOperation.Note(begin, end - begin, 0u, "dispatch writes"));
            notes.Add(begin, end, 0u, "dispatch writes");
            written.push_back({begin, end, 0u, "dispatch writes"});
        }
        notes.NoteOperation();
    }
    Expect(notes.Operations() == 64u && notes.Pending(), "a run holds its operations' notes");
    Expect(notes.Touches(written[17].begin + 4u, 4u), "a read of a noted range touches the pending notes");
    Expect(!notes.Touches(base + 0x10000000u, 0x100u) && !notes.Touches(0x1000u, 4u), "a read far from every note does not touch them");
    Expect(notes.TouchesAny(std::vector<std::pair<std::uint64_t, std::uint64_t>>{{0x2000u, 4u}, {written[40].begin, 1u}}), "a range list touches when any range does");
    const auto readers = Counted(Flush::Reader);
    const auto flushedBefore = Counted(Count::NotesFlushed);
    const auto drained = notes.Drain(Flush::Reader, merged);
    Expect(!notes.Pending() && drained > 0u && drained < written.size(), "a flush merges the run's notes into fewer ranges");
    Expect(Counted(Flush::Reader) == readers + 1u && Counted(Count::NotesFlushed) == flushedBefore + drained, "a flush counts its cause and the merged notes");
    Expect(notes.Drain(Flush::RunEnd, merged) == 0u, "an empty flush notes nothing");
    bool same = true;
    bool samePrecise = true;
    for (int query = 0; query < 4000; ++query) {
        const auto address = base - 0x10000u + random() % 0x420000u;
        const auto bytes = 1u + random() % 0x800u;
        if (perOperation.ChangedSince(address, bytes, perStamp) != merged.ChangedSince(address, bytes, mergedStamp)) same = false;
        if (perOperation.ChangedSincePrecise(address, bytes, perStamp, 0u) != merged.ChangedSincePrecise(address, bytes, mergedStamp, 0u)) samePrecise = false;
    }
    Expect(same, "merged run notes change the same buckets as per-operation notes");
    Expect(samePrecise, "merged run notes change the same bytes as per-operation notes");
    const auto causes = std::array{Flush::RunEnd, Flush::Fallback, Flush::Images, Flush::Records, Flush::Partial, Flush::PassFeedback, Flush::Limit, Flush::Frame, Flush::Idle};
    for (const auto cause : causes) {
        const auto counted = Counted(cause);
        notes.Add(base, base + 0x100u, 0u, "dispatch writes");
        static_cast<void>(notes.Drain(cause, merged));
        Expect(Counted(cause) == counted + 1u && !FlushName(cause).empty(), "every flush point drains and counts its cause");
    }
}

void testKnownCopyStamp() {
    Events::ChangeLog log;
    RunNotes notes;
    notes.Open(0u, 1u);
    const std::uint64_t buffer = 0x90000000ull;
    const std::uint64_t bytes = 0x800u;
    const auto copiedAt = log.Serial();
    const auto copyFresh = [&](bool flushFirst) {
        if (flushFirst && notes.Pending() && notes.Touches(buffer, bytes)) static_cast<void>(notes.Drain(Flush::Reader, log));
        return !log.ChangedSince(buffer, bytes, copiedAt);
    };
    Expect(copyFresh(true), "an unwritten known buffer reuses its copy");
    notes.Add(buffer + 0x100u, buffer + 0x200u, 0u, "dispatch writes");
    Expect(copyFresh(false), "without the flush a later reader would reuse a stale copy");
    Expect(!copyFresh(true), "flushing before the copy lookup makes the reader copy the written bytes again");
    Expect(!notes.Pending(), "the reader's flush empties the run notes");
    notes.Add(buffer + 0x100000u, buffer + 0x100100u, 0u, "dispatch writes");
    const auto beforeOther = log.Serial();
    Expect(!copyFresh(true) && log.Serial() == beforeOther && notes.Pending(), "a write elsewhere does not flush the notes");
}

void testRunChecks() {
    RunStamp learned;
    learned.heap = 0x1000u;
    learned.tapeEpoch = 3u;
    learned.mapRetireEpoch = 4u;
    learned.removals = 5u;
    learned.residencyFrame = 6u;
    learned.consumeEpoch = 7u;
    learned.allocations = 8u;
    Expect(CheckRun(learned, learned) == RunCheck::None, "an unchanged run passes");
    auto now = learned;
    now.diagnostics = true;
    Expect(CheckRun(learned, now) == RunCheck::Diagnostics && RunCheckName(RunCheck::Diagnostics) == "diagnostics", "any diagnostic turns the tape off");
    now = learned;
    now.heap = 0x2000u;
    Expect(CheckRun(learned, now) == RunCheck::Heap, "a rebuilt heap fails the run and cuts it");
    now = learned;
    now.tapeEpoch = 4u;
    Expect(CheckRun(learned, now) == RunCheck::TapeEpoch, "a replaced device or cleared pipeline cache fails the run");
    now = learned;
    now.consumeEpoch = 8u;
    now.residencyFrame = 7u;
    Expect(CheckRun(learned, now) == RunCheck::None, "a new frame does not fail the run");
    const auto heapBefore = Counted(RunCheck::Heap);
    const auto epochBefore = Counted(RunCheck::TapeEpoch);
    NoteRunCheck(RunCheck::Heap);
    NoteRunCheck(RunCheck::Heap);
    Expect(Counted(RunCheck::Heap) == heapBefore + 2u && Counted(RunCheck::TapeEpoch) == epochBefore, "failed run checks are counted by cause");
    Expect(RunCheckName(RunCheck::Heap) == "heap" && RunCheckName(RunCheck::TapeEpoch) == "tape epoch", "run check causes are named for the census");
}

PassFacts passFacts(std::uint32_t colors, std::uint32_t format, std::uint32_t samples) {
    PassFacts facts;
    for (std::uint32_t index = 0; index < colors; ++index) facts.colors.push_back({format + index, samples, 0x10000u | index, index == 0u});
    facts.hasDepth = true;
    facts.depth = {40u, samples, 0x3u, true};
    facts.shape = 0x5150u + colors;
    return facts;
}

PassInputs cleanInputs() {
    PassInputs inputs;
    inputs.merges = true;
    inputs.complete = true;
    inputs.fenced = true;
    return inputs;
}

void testDecidePass() {
    const auto inputs = cleanInputs();
    Expect(!DecidePass(inputs).forced && DecidePass(inputs).fenced, "a complete merged pass with depth is fenced and not forced");
    const auto with = [&](auto change) {
        auto changed = inputs;
        change(changed);
        return changed;
    };
    Expect(DecidePass(with([](PassInputs& value) { value.complete = false; })).forced, "an incomplete merge forces the pass");
    Expect(DecidePass(with([](PassInputs& value) { value.storesImages = true; })).forced, "storage image writes force the pass");
    Expect(!DecidePass(with([](PassInputs& value) { value.indirect = true; })).forced, "an indirect draw continues the pass");
    const auto snapshot = DecidePass(with([](PassInputs& value) {
        value.indirect = true;
        value.snapshot = true;
        value.indirectClass = Indirect::Snapshot;
    }));
    Expect(!snapshot.forced && snapshot.snapshot && snapshot.indirect == Indirect::Snapshot, "a snapshotted indirect draw continues the pass");
    Expect(DecidePass(with([](PassInputs& value) { value.argumentPatch = true; })).forced && DecidePass(with([](PassInputs& value) { value.indirectProbe = true; })).forced, "an argument patch and a probe force the pass");
    Expect(TapesIndirect(Indirect::None) && TapesIndirect(Indirect::Snapshot) && TapesIndirect(Indirect::Patched) && TapesIndirect(Indirect::Mirror) && TapesIndirect(Indirect::Prepatched) && !TapesIndirect(Indirect::Count) && !TapesIndirect(Indirect::Mesh), "every kind of argument but counts and mesh draws goes on the tape");
}

void testPassTargets() {
    const auto learned = passFacts(2u, 10u, 1u);
    const auto learnedValue = FactsValue(learned);
    PassTargets pass;
    PassId id{1u, 5u, 9u, 3u, 2u, 1u};
    const auto checked = Counted(Count::PassesChecked);
    pass.Open(id, learned);
    Expect(pass.IsOpen() && pass.Current(id), "an opened pass is current for its id");
    Expect(pass.Check(learned, learnedValue) == PassCheck::None && pass.Check(learned, learnedValue) == PassCheck::None, "a pass with the learned facts passes its check");
    Expect(Counted(Count::PassesChecked) == checked + 1u, "a pass is counted once however many draws check it");
    pass.RememberKey(0xabcu, 0x1111u);
    auto framebuffer = std::make_shared<int>(7);
    pass.RememberFramebuffer(0x40u, 0x0780'0438u, framebuffer);
    Expect(pass.Key(0xabcu) == std::optional<std::uint64_t>{0x1111u} && !pass.Key(0xabdu).has_value(), "the render pass key is kept per pass by key shape");
    Expect(pass.Framebuffer(0x40u, 0x0780'0438u) == framebuffer && pass.Framebuffer(0x41u, 0x0780'0438u) == nullptr, "the framebuffer is kept per pass by pipeline and extent");
    auto retired = id;
    retired.retirements = 4u;
    pass.Follow(retired);
    Expect(pass.Current(retired) && pass.Framebuffer(0x40u, 0x0780'0438u) == framebuffer, "a retirement elsewhere keeps the pass framebuffer");
    auto batch = retired;
    batch.serial = 10u;
    pass.Follow(batch);
    Expect(pass.Framebuffer(0x40u, 0x0780'0438u) == nullptr && pass.Key(0xabcu).has_value(), "a new batch drops the pass framebuffer but keeps the key");
    TableFixture fixture;
    auto color = fixture.Make(0x70000000u, 0x40000u);
    auto depth = fixture.Make(0x71000000u, 0x40000u, 40u);
    auto movedColor = fixture.Make(0x78000000u, 0x40000u);
    auto movedDepth = fixture.Make(0x79000000u, 0x40000u, 40u);
    Expect(color != nullptr && depth != nullptr && movedColor != nullptr && movedDepth != nullptr, "target records are created");
    if (color == nullptr || depth == nullptr || movedColor == nullptr || movedDepth == nullptr) return;
    const auto movedId = PassId{1u, 6u, 10u, 4u, 2u, 1u};
    const auto passes = Counted(Count::PassesChecked);
    pass.Open(movedId, passFacts(2u, 10u, 1u));
    Expect(pass.Check(learned, learnedValue) == PassCheck::None, "a pass whose targets moved keeps its facts and still hits");
    Expect(!pass.Key(0xabcu).has_value() && Counted(Count::PassesChecked) == passes + 1u, "a new pass starts empty and is checked once");
    const std::vector<const Images::Surface*> own{movedColor.get(), movedDepth.get()};
    const Ranges targets{{movedColor->key.address, movedColor->key.bytes}, {movedDepth->key.address, movedDepth->key.bytes}};
    Expect(pass.TargetsClearFor(fixture.table, targets, own), "moved targets holding only their own records are clear");
    const auto formatFailures = Counted(PassCheck::Format);
    pass.Open(PassId{1u, 7u, 10u, 4u, 2u, 1u}, passFacts(2u, 12u, 1u));
    Expect(pass.Check(learned, learnedValue) == PassCheck::Format && pass.Check(learned, learnedValue) == PassCheck::Format, "a pass whose colour format changed fails as format");
    Expect(Counted(PassCheck::Format) == formatFailures + 1u, "a failed pass is counted once by cause");
    const auto sampleFailures = Counted(PassCheck::Samples);
    pass.Open(PassId{1u, 8u, 10u, 4u, 2u, 1u}, passFacts(2u, 10u, 4u));
    Expect(pass.Check(learned, learnedValue) == PassCheck::Samples && Counted(PassCheck::Samples) == sampleFailures + 1u, "a pass whose sample count changed fails as samples");
    Expect(CheckPass(learned, passFacts(3u, 10u, 1u)) == PassCheck::Slots, "a different slot count fails as slots");
    auto shape = learned;
    shape.shape ^= 1u;
    Expect(CheckPass(learned, shape) == PassCheck::Shape, "a different key shape fails as shape");
    auto metadata = learned;
    metadata.depth.metadata = false;
    Expect(CheckPass(learned, metadata) == PassCheck::Metadata && PassCheckName(PassCheck::Metadata) == "metadata", "lost depth metadata fails as metadata");
    auto view = learned;
    view.colors[1].viewClass ^= 0x10000u;
    Expect(CheckPass(learned, view) == PassCheck::ViewClass, "a different view class fails as view class");
    pass.Close();
    Expect(!pass.IsOpen() && !pass.Current(movedId), "a closed pass is not current");
}

void testDrawReadsPending() {
    Events::ChangeLog log;
    const auto stamp = log.Serial();
    RunNotes notes;
    notes.Open(0u, 3u);
    const std::uint64_t vertex = 0xa0000000ull;
    const std::uint64_t index = 0xa0100000ull;
    notes.Add(vertex + 0x400u, vertex + 0x800u, 0u, "dispatch writes");
    const Ranges vertexInputs{{vertex, 0x1000u}};
    const Ranges indexInputs{{index, 0x600u}};
    const Ranges elsewhere{{0xb0000000ull, 0x1000u}};
    OperationReads reads;
    reads.readers = elsewhere;
    Expect(!ReadsPending(notes, reads), "a draw whose reads miss the notes does not flush");
    reads.inputs = vertexInputs;
    Expect(ReadsPending(notes, reads), "a draw reading a vertex buffer with a pending note flushes first");
    const auto readers = Counted(Flush::Reader);
    if (ReadsPending(notes, reads)) static_cast<void>(notes.Drain(Flush::Reader, log));
    Expect(!notes.Pending() && log.ChangedSince(vertex, 0x1000u, stamp) && Counted(Flush::Reader) == readers + 1u, "the flush notes the vertex buffer write before the draw reads it");
    notes.Add(index, index + 0x10u, 0u, "dispatch writes");
    reads.inputs = indexInputs;
    Expect(ReadsPending(notes, reads), "a draw reading an index buffer with a pending note flushes first");
    reads.inputs = vertexInputs;
    Expect(!ReadsPending(notes, reads), "a vertex range away from the index note does not flush");
    reads.known = indexInputs;
    Expect(ReadsPending(notes, reads), "a known buffer read over a pending note flushes");
    static_cast<void>(notes.Drain(Flush::RunEnd, log));
    Expect(!ReadsPending(notes, reads), "nothing pending means nothing to flush");
}

void testPassFeedback() {
    RunNotes notes;
    Events::ChangeLog log;
    notes.Open(0u, 4u);
    const std::vector<std::pair<std::uint64_t, std::uint64_t>> targets{{0xc0000000ull, 0xc0400000ull}};
    const std::vector<std::pair<std::uint64_t, std::uint64_t>> sampled{{0xc0100000ull, 0xc0100100ull}};
    const std::vector<std::pair<std::uint64_t, std::uint64_t>> other{{0xc1000000ull, 0xc1000100ull}};
    Expect(PassFeedback(true, sampled, targets), "a draw sampling an open pass's target is feedback");
    Expect(!PassFeedback(false, sampled, targets) && !PassFeedback(true, other, targets), "a closed pass or a read elsewhere is not feedback");
    notes.Add(0xd0000000ull, 0xd0001000ull, 0u, "dispatch writes");
    const auto feedback = Counted(Flush::PassFeedback);
    if (PassFeedback(true, sampled, targets) && notes.Pending()) static_cast<void>(notes.Drain(Flush::PassFeedback, log));
    Expect(!notes.Pending() && Counted(Flush::PassFeedback) == feedback + 1u, "feedback that ends the pass flushes the pending notes and counts the cause");
}

void testTargetsClear() {
    TableFixture fixture;
    auto& table = fixture.table;
    auto target = fixture.Make(0xe0000000u, 0x20000u);
    Expect(target != nullptr, "a target record is created");
    if (target == nullptr) return;
    const std::vector<const Images::Surface*> own{target.get()};
    const Ranges targets{{0xe0000000u, 0x20000u}};
    Expect(TargetsClear(table, targets, own), "a target block holding only the pass's own record is clear");
    Expect(!TargetsClear(table, targets, {}), "a target block with a record the pass does not own is occupied");
    Expect(TargetsClear(table, Ranges{{0xe1000000u, 0x10000u}}, {}), "an empty target block is clear");
    PassTargets pass;
    pass.Open(PassId{2u, 1u, 1u, 0u, 0u, 0u}, passFacts(1u, 10u, 1u));
    Expect(pass.TargetsClearFor(table, targets, own), "the pass caches a clear target check");
    auto stranger = fixture.Make(0xe0024000u, 0x1000u, 77u);
    Expect(TargetsClear(table, Ranges{{0xe0028000u, 0x4000u}}, own), "a non-overlapping range in the same block stays clear");
    Expect(!TargetsClear(table, Ranges{{0xe0020000u, 0x8000u}}, own), "another record overlapping a target range is not clear");
    Expect(!pass.TargetsClearFor(table, Ranges{{0xe0000000u, 0x28000u}}, own), "a record created inside the pass reruns the cached check and takes the partial path");
    SpanIndex depth;
    Expect(PreClear(table, depth, {}, Ranges{{0xe0024000u, 0x100u}}), "a non-gpuNewer record keeps the pre-check clear");
    static_cast<void>(table.Seed(stranger));
    table.MarkGpuWritten(*stranger);
    Expect(!PreClear(table, depth, {}, Ranges{{0xe0024000u, 0x100u}}), "the partial path's pre-check sees the gpuNewer record");
    table.Retire(stranger, "test");
    Expect(pass.TargetsClearFor(table, Ranges{{0xe0000000u, 0x28000u}}, own), "retiring the stranger clears the target blocks again");
}

constexpr std::uint16_t SetSlot = 0;
constexpr std::uint16_t HeapSlot = 2;
constexpr std::uint16_t DynamicSlot = 0;
constexpr std::uint16_t VertexSlot = 16;
constexpr std::uint16_t VertexOffsetSlot = 48;
constexpr std::uint16_t IndexSlot = 80;
constexpr std::uint16_t ParameterSlot = 83;
constexpr std::uint16_t ArgumentSlot = 88;
constexpr std::uint16_t ArgumentPatchSlot = 90;
constexpr std::size_t PatchCount = 101;

struct DrawFrame {
    std::uint64_t layout = 0x700u;
    std::uint64_t set = 0x9000u;
    std::uint64_t heap = 0x9900u;
    std::vector<std::uint32_t> dynamic{0x100u, 0x340u};
    std::uint64_t pushStages = 0x11u;
    std::vector<std::uint64_t> buffers{0xb000u, 0xb000u};
    std::vector<std::uint64_t> offsets{0x40u, 0x80u};
    std::uint64_t indexBuffer = 0xc000u;
    std::uint64_t indexOffset = 0x200u;
    std::uint64_t indexType = 1u;
    std::uint32_t count = 36u;
    std::uint32_t instances = 1u;
    std::uint32_t firstVertex = 0u;
    std::uint32_t firstInstance = 0u;
    std::array<std::byte, 128> block{};
};

class IssuedLog final : public CommandSink {
public:
    struct Entry {
        Op op = Op::Pass;
        std::size_t first = 0;
        std::size_t count = 0;
        std::vector<std::byte> bytes;

        bool operator==(const Entry&) const = default;
    };

    bool Issue(const Issued& command) override {
        entries.push_back({command.op, values.size(), command.values.size(), {command.bytes.begin(), command.bytes.end()}});
        values.insert(values.end(), command.values.begin(), command.values.end());
        return true;
    }

    bool operator==(const IssuedLog& other) const { return entries == other.entries && values == other.values; }

    std::vector<Entry> entries;
    std::vector<std::uint64_t> values;
};

struct Emitted {
    std::array<std::uint64_t, 4> batch{};
    std::array<std::uint64_t, PatchCount> patch{};
};

Operand fixed(std::uint64_t value) {
    return {Source::Plan, 0u, value};
}

Operand batched(std::uint16_t slot, std::uint64_t value) {
    return {Source::Batch, slot, value};
}

Operand patched(std::uint16_t slot, std::uint64_t value) {
    return {Source::Patched, slot, value};
}

bool issue(CommandList* list, CommandSink& sink, Op op, std::span<const Operand> operands, std::span<const std::byte> bytes = {}) {
    if (list != nullptr && !list->Add(op, operands)) return false;
    std::array<std::uint64_t, EmitOperands> values{};
    for (std::size_t index = 0; index < operands.size(); ++index) values[index] = operands[index].value;
    return sink.Issue(Issued{op, std::span<const std::uint64_t>(values.data(), operands.size()), bytes});
}

bool fullDraw(const DrawFrame& frame, CommandList* list, CommandSink& sink, Emitted& emitted) {
    std::vector<Operand> operands{fixed(0u), fixed(frame.layout), fixed(0u), batched(SetSlot, frame.set), fixed(frame.dynamic.size())};
    for (std::size_t index = 0; index < frame.dynamic.size(); ++index) operands.push_back(patched(static_cast<std::uint16_t>(DynamicSlot + index), frame.dynamic[index]));
    bool ok = issue(list, sink, Op::Sets, operands);
    const std::array heap{fixed(0u), fixed(frame.layout), fixed(2u), batched(HeapSlot, frame.heap), fixed(0u)};
    ok = ok && issue(list, sink, Op::Sets, heap);
    const std::array push{fixed(frame.pushStages)};
    ok = ok && issue(list, sink, Op::Push, push, frame.block);
    operands = {fixed(frame.buffers.size())};
    for (std::size_t index = 0; index < frame.buffers.size(); ++index) operands.push_back(patched(static_cast<std::uint16_t>(VertexSlot + index), frame.buffers[index]));
    for (std::size_t index = 0; index < frame.offsets.size(); ++index) operands.push_back(patched(static_cast<std::uint16_t>(VertexOffsetSlot + index), frame.offsets[index]));
    ok = ok && issue(list, sink, Op::Vertex, operands);
    const std::array index{patched(IndexSlot, frame.indexBuffer), patched(IndexSlot + 1u, frame.indexOffset), patched(IndexSlot + 2u, frame.indexType)};
    ok = ok && issue(list, sink, Op::Index, index);
    const std::array draw{patched(ParameterSlot, frame.count), patched(ParameterSlot + 1u, frame.instances), fixed(0u), patched(ParameterSlot + 2u, frame.firstVertex), patched(ParameterSlot + 3u, frame.firstInstance)};
    ok = ok && issue(list, sink, Op::DrawIndexed, draw);
    emitted.batch[SetSlot] = frame.set;
    emitted.batch[HeapSlot] = frame.heap;
    for (std::size_t slot = 0; slot < frame.dynamic.size(); ++slot) emitted.patch[DynamicSlot + slot] = frame.dynamic[slot];
    for (std::size_t slot = 0; slot < frame.buffers.size(); ++slot) {
        emitted.patch[VertexSlot + slot] = frame.buffers[slot];
        emitted.patch[VertexOffsetSlot + slot] = frame.offsets[slot];
    }
    emitted.patch[IndexSlot] = frame.indexBuffer;
    emitted.patch[IndexSlot + 1u] = frame.indexOffset;
    emitted.patch[IndexSlot + 2u] = frame.indexType;
    emitted.patch[ParameterSlot] = frame.count;
    emitted.patch[ParameterSlot + 1u] = frame.instances;
    emitted.patch[ParameterSlot + 2u] = frame.firstVertex;
    emitted.patch[ParameterSlot + 3u] = frame.firstInstance;
    return ok;
}

struct DispatchFrame {
    std::uint64_t pipeline = 0xa100u;
    std::uint64_t layout = 0x710u;
    std::uint64_t set = 0x9100u;
    std::uint64_t heap = 0x9900u;
    std::vector<std::uint32_t> dynamic{0x600u};
    std::array<std::uint32_t, 3> groups{8u, 4u, 1u};
    bool indirect = false;
    std::uint64_t argumentBuffer = 0xd000u;
    std::uint64_t argumentOffset = 0x30u;
    std::array<std::byte, 128> block{};
};

bool fullDispatch(const DispatchFrame& frame, CommandList* list, CommandSink& sink, Emitted& emitted) {
    const std::array pipeline{fixed(frame.pipeline)};
    bool ok = issue(list, sink, Op::Pipeline, pipeline);
    std::vector<Operand> operands{fixed(1u), fixed(frame.layout), fixed(0u), batched(SetSlot, frame.set), fixed(frame.dynamic.size())};
    for (std::size_t index = 0; index < frame.dynamic.size(); ++index) operands.push_back(patched(static_cast<std::uint16_t>(DynamicSlot + index), frame.dynamic[index]));
    ok = ok && issue(list, sink, Op::Sets, operands);
    const std::array heap{fixed(1u), fixed(frame.layout), fixed(2u), batched(HeapSlot, frame.heap), fixed(0u)};
    ok = ok && issue(list, sink, Op::Sets, heap);
    const std::array push{fixed(frame.layout), fixed(0x20u), fixed(0u), fixed(frame.block.size())};
    ok = ok && issue(list, sink, Op::Push, push, frame.block);
    if (frame.indirect) {
        const std::array arguments{patched(ArgumentSlot, frame.argumentBuffer), patched(ArgumentSlot + 1u, frame.argumentOffset)};
        ok = ok && issue(list, sink, Op::DispatchIndirect, arguments);
    } else {
        const std::array groups{patched(ParameterSlot, frame.groups[0]), patched(ParameterSlot + 1u, frame.groups[1]), patched(ParameterSlot + 2u, frame.groups[2])};
        ok = ok && issue(list, sink, Op::Dispatch, groups);
    }
    emitted.batch[SetSlot] = frame.set;
    emitted.batch[HeapSlot] = frame.heap;
    for (std::size_t slot = 0; slot < frame.dynamic.size(); ++slot) emitted.patch[DynamicSlot + slot] = frame.dynamic[slot];
    for (std::size_t axis = 0; axis < 3u; ++axis) emitted.patch[ParameterSlot + axis] = frame.groups[axis];
    emitted.patch[ArgumentSlot] = frame.argumentBuffer;
    emitted.patch[ArgumentSlot + 1u] = frame.argumentOffset;
    return ok;
}

void writeKnown(std::array<std::byte, 128>& block, std::uint32_t dword, std::uint64_t device, std::uint64_t bytes) {
    std::memcpy(block.data() + dword * sizeof(std::uint32_t), &device, sizeof(device));
    std::memcpy(block.data() + dword * sizeof(std::uint32_t) + sizeof(device), &bytes, sizeof(bytes));
}

void testEmitMatchesFullPath() {
    DrawFrame learnedFrame;
    writeKnown(learnedFrame.block, 4u, 0x7f0000001000ull, 0x400u);
    CommandList list;
    IssuedLog learning;
    Emitted unused;
    Expect(fullDraw(learnedFrame, &list, learning, unused), "the full path issues and learns a draw");
    Expect(list.Size() == 6u, "the learned draw list holds sets, push, vertex, index and the indexed draw");
    DrawFrame moved = learnedFrame;
    moved.set = 0x9a00u;
    moved.dynamic = {0x2000u, 0x2340u};
    moved.buffers = {0xb800u, 0xb800u};
    moved.offsets = {0x1040u, 0x1080u};
    moved.indexBuffer = 0xc800u;
    moved.indexOffset = 0x4400u;
    moved.count = 1024u;
    moved.instances = 3u;
    moved.firstVertex = 12u;
    writeKnown(moved.block, 4u, 0x7f0000009000ull, 0x400u);
    IssuedLog full;
    Emitted values;
    Expect(fullDraw(moved, nullptr, full, values), "the full path issues the moved draw");
    IssuedLog emitted;
    const auto stop = EmitList(list, {values.batch, values.patch, moved.block}, emitted);
    Expect(stop == EmitStop::None, "the learned draw list emits");
    Expect(full == emitted, "the emitted draw equals the full path with moved words, known buffers, counts and targets");
    Expect(emitted.values.size() > 6u && emitted.values[3] == 0x9a00u && emitted.values[5] == 0x2000u, "the emitted set and dynamic offsets come from the batch and patch");
    DispatchFrame dispatch;
    CommandList dispatchList;
    IssuedLog dispatchLearning;
    Expect(fullDispatch(dispatch, &dispatchList, dispatchLearning, unused), "the full path issues and learns a dispatch");
    DispatchFrame movedDispatch = dispatch;
    movedDispatch.set = 0x9300u;
    movedDispatch.dynamic = {0x8800u};
    movedDispatch.groups = {120u, 68u, 1u};
    writeKnown(movedDispatch.block, 0u, 0x7f000000a000ull, 0x80u);
    IssuedLog dispatchFull;
    Emitted dispatchValues;
    Expect(fullDispatch(movedDispatch, nullptr, dispatchFull, dispatchValues), "the full path issues the moved dispatch");
    IssuedLog dispatchEmitted;
    Expect(EmitList(dispatchList, {dispatchValues.batch, dispatchValues.patch, movedDispatch.block}, dispatchEmitted) == EmitStop::None, "the learned dispatch list emits");
    Expect(dispatchFull == dispatchEmitted, "the emitted dispatch equals the full path with moved words, groups and known buffers");
    DispatchFrame indirect = dispatch;
    indirect.indirect = true;
    CommandList indirectList;
    IssuedLog indirectLearning;
    Expect(fullDispatch(indirect, &indirectList, indirectLearning, unused), "the full path learns an indirect dispatch");
    indirect.argumentOffset = 0x9c0u;
    IssuedLog indirectFull;
    Emitted indirectValues;
    static_cast<void>(fullDispatch(indirect, nullptr, indirectFull, indirectValues));
    IssuedLog indirectEmitted;
    Expect(EmitList(indirectList, {indirectValues.batch, indirectValues.patch, indirect.block}, indirectEmitted) == EmitStop::None && indirectFull == indirectEmitted, "an indirect dispatch emits its moved argument offset");
}

void testEmitStops() {
    CommandList list;
    IssuedLog log;
    Expect(EmitList(list, {}, log) == EmitStop::Empty, "an empty list does not emit");
    const std::array operands{batched(3u, 1u), patched(7u, 2u)};
    Expect(list.Add(Op::Sets, operands), "a command is added");
    std::array<std::uint64_t, 2> small{};
    std::array<std::uint64_t, 8> wide{};
    Expect(EmitList(list, {small, wide, {}}, log) == EmitStop::Batch, "a batch slot past the values stops the emit");
    Expect(EmitList(list, {wide, small, {}}, log) == EmitStop::Patch, "a patched slot past the values stops the emit");
    Expect(log.entries.empty(), "a stopped emit issues nothing");
    auto refuse = [](const Issued&) { return false; };
    FunctionSink refusing(refuse);
    Expect(EmitList(list, {wide, wide, {}}, refusing) == EmitStop::Sink, "a refused command stops the emit");
    std::vector<Operand> many(EmitOperands + 1u, fixed(0u));
    Expect(!list.Add(Op::Vertex, many), "a command past the operand limit is not learned");
}

struct IndirectFrame {
    Indirect indirect = Indirect::Patched;
    std::uint64_t layout = 0x720u;
    std::uint64_t set = 0x9200u;
    std::uint64_t heap = 0x9900u;
    std::vector<std::uint32_t> dynamic{0x180u};
    std::uint64_t pushStages = 0x11u;
    std::uint64_t indexBuffer = 0xc000u;
    std::uint64_t indexOffset = 0x200u;
    std::uint64_t source = 0x7100u;
    std::uint64_t sourceOffset = 0x3000u;
    std::uint64_t sourceDevice = 0x7f0000100000ull;
    std::uint64_t ring = 0x7200u;
    std::uint64_t ringOffset = 0x40u;
    std::uint32_t count = 1u;
    std::uint32_t stride = 20u;
    bool vertexConstant = true;
    std::uint32_t vertexValue = 0u;
    std::array<std::byte, 128> block{};
};

IndirectRules rulesOf(const IndirectFrame& frame) {
    IndirectRules rules;
    rules.indirect = frame.indirect;
    rules.indexed = true;
    rules.checked = frame.indirect == Indirect::Patched && frame.sourceDevice != 0u;
    rules.recordBytes = 20u;
    rules.stride = frame.stride;
    rules.vertexConstant = frame.vertexConstant;
    return rules;
}

bool fullIndirectDraw(const IndirectFrame& frame, CommandList* list, CommandSink& prePass, CommandSink& inPass, Emitted& emitted) {
    bool ok = true;
    const bool patches = frame.indirect == Indirect::Patched;
    if (patches) {
        const std::array patch{patched(ArgumentPatchSlot, frame.source), patched(ArgumentPatchSlot + 1u, frame.sourceOffset), patched(ArgumentPatchSlot + 2u, frame.sourceDevice), patched(ArgumentPatchSlot + 3u, frame.ringOffset), patched(ArgumentPatchSlot + 4u, frame.count), patched(ArgumentPatchSlot + 5u, frame.stride), patched(ArgumentPatchSlot + 6u, 20u), patched(ArgumentPatchSlot + 7u, frame.vertexConstant ? 1u : 0u), patched(ArgumentPatchSlot + 8u, frame.vertexValue), patched(ArgumentPatchSlot + 9u, 0u), patched(ArgumentPatchSlot + 10u, 0u), fixed(0u)};
        ok = issue(list, prePass, Op::ArgumentPatch, patch);
        for (std::size_t index = 0; index + 1u < patch.size(); ++index) emitted.patch[ArgumentPatchSlot + index] = patch[index].value;
    }
    std::vector<Operand> operands{fixed(0u), fixed(frame.layout), fixed(0u), batched(SetSlot, frame.set), fixed(frame.dynamic.size())};
    for (std::size_t index = 0; index < frame.dynamic.size(); ++index) operands.push_back(patched(static_cast<std::uint16_t>(DynamicSlot + index), frame.dynamic[index]));
    ok = ok && issue(list, inPass, Op::Sets, operands);
    const std::array heap{fixed(0u), fixed(frame.layout), fixed(2u), batched(HeapSlot, frame.heap), fixed(0u)};
    ok = ok && issue(list, inPass, Op::Sets, heap);
    const std::array push{fixed(frame.pushStages)};
    ok = ok && issue(list, inPass, Op::Push, push, frame.block);
    const std::array index{patched(IndexSlot, frame.indexBuffer), patched(IndexSlot + 1u, frame.indexOffset), patched(IndexSlot + 2u, 1u)};
    ok = ok && issue(list, inPass, Op::Index, index);
    const auto arguments = patches ? frame.ring : frame.source;
    const auto offset = patches ? frame.ringOffset : frame.sourceOffset;
    const std::array draw{patched(ArgumentSlot, arguments), patched(ArgumentSlot + 1u, offset), patched(ParameterSlot, frame.count), patched(ParameterSlot + 1u, frame.stride)};
    ok = ok && issue(list, inPass, Op::DrawIndexedIndirect, draw);
    emitted.batch[SetSlot] = frame.set;
    emitted.batch[HeapSlot] = frame.heap;
    for (std::size_t slot = 0; slot < frame.dynamic.size(); ++slot) emitted.patch[DynamicSlot + slot] = frame.dynamic[slot];
    emitted.patch[IndexSlot] = frame.indexBuffer;
    emitted.patch[IndexSlot + 1u] = frame.indexOffset;
    emitted.patch[IndexSlot + 2u] = 1u;
    emitted.patch[ParameterSlot] = frame.count;
    emitted.patch[ParameterSlot + 1u] = frame.stride;
    emitted.patch[ArgumentSlot] = arguments;
    emitted.patch[ArgumentSlot + 1u] = offset;
    return ok;
}

struct TapedIndirect {
    IssuedLog prePass;
    IssuedLog inPass;
    EmitStop pre = EmitStop::None;
    EmitStop draw = EmitStop::None;
};

TapedIndirect emitIndirect(const Plan& plan, const Emitted& values, const IndirectFrame& frame) {
    TapedIndirect out;
    const auto leading = plan.list.Leading(Op::ArgumentPatch);
    if (leading != 0u) out.pre = EmitList(plan.list, {values.batch, values.patch, {}}, out.prePass, 0u, leading);
    out.draw = EmitList(plan.list, {values.batch, values.patch, frame.block}, out.inPass, leading);
    return out;
}

bool relearnIfMoved(Store& store, Plan*& plan, const IndirectFrame& frame, const std::shared_ptr<const Lane>& lane, std::uint32_t position, std::uint64_t frameNumber) {
    if (plan != nullptr && CheckIndirect(plan->indirect, rulesOf(frame)) == IndirectCheck::Holds) return false;
    auto learned = makePlan(lane, position, {});
    learned.taped = true;
    learned.indirect = rulesOf(frame);
    learned.passInputs.indirectClass = frame.indirect;
    learned.pass.indirect = frame.indirect;
    IssuedLog pre;
    IssuedLog in;
    Emitted unused;
    static_cast<void>(fullIndirectDraw(frame, &learned.list, pre, in, unused));
    plan = &store.Learn(std::move(learned), frameNumber);
    return true;
}

void testIndirectTape() {
    IndirectFrame learnedFrame;
    CommandList list;
    IssuedLog learnPre;
    IssuedLog learnIn;
    Emitted unused;
    Expect(fullIndirectDraw(learnedFrame, &list, learnPre, learnIn, unused), "indirect: the full path issues and learns a patched indirect draw");
    Expect(list.Leading(Op::ArgumentPatch) == 1u && list.Size() == 6u, "indirect: the learned list opens with the argument patch and ends with the indexed indirect draw");
    Plan plan;
    plan.list = list;
    plan.indirect = rulesOf(learnedFrame);
    IndirectFrame moved = learnedFrame;
    moved.sourceOffset = 0x9a40u;
    moved.sourceDevice = 0x7f00002a0000ull;
    moved.ringOffset = 0x1c80u;
    moved.indexOffset = 0x880u;
    moved.dynamic = {0x2240u};
    moved.set = 0x9300u;
    moved.vertexValue = 7u;
    IssuedLog fullPre;
    IssuedLog fullIn;
    Emitted values;
    Expect(fullIndirectDraw(moved, nullptr, fullPre, fullIn, values), "indirect: the full path issues the moved patched draw");
    Expect(CheckIndirect(plan.indirect, rulesOf(moved)) == IndirectCheck::Holds, "indirect: moved arguments, ring offset and constants keep the class and rules");
    auto taped = emitIndirect(plan, values, moved);
    Expect(taped.pre == EmitStop::None && taped.draw == EmitStop::None, "indirect: the taped patch pass and draw emit");
    Expect(fullPre == taped.prePass && fullIn == taped.inPass, "indirect: the taped patch pass and draw equal the full path with moved arguments, ring offset and constants");
    Expect(taped.prePass.entries.size() == 1u && taped.prePass.values[1] == 0x9a40u && taped.prePass.values[3] == 0x1c80u && taped.inPass.values[taped.inPass.entries.back().first + 1u] == 0x1c80u, "indirect: the patch pass reads the moved source and the draw reads the new ring offset");
    IndirectFrame mirror = learnedFrame;
    mirror.indirect = Indirect::Mirror;
    CommandList mirrorList;
    IssuedLog mirrorPre;
    IssuedLog mirrorIn;
    Expect(fullIndirectDraw(mirror, &mirrorList, mirrorPre, mirrorIn, unused) && mirrorList.Leading(Op::ArgumentPatch) == 0u && mirrorPre.entries.empty(), "indirect: an in-place draw learns no patch pass");
    Plan mirrorPlan;
    mirrorPlan.list = mirrorList;
    mirrorPlan.indirect = rulesOf(mirror);
    IndirectFrame mirrorMoved = mirror;
    mirrorMoved.sourceOffset = 0x5f00u;
    mirrorMoved.source = 0x7180u;
    IssuedLog mirrorFullPre;
    IssuedLog mirrorFullIn;
    Emitted mirrorValues;
    static_cast<void>(fullIndirectDraw(mirrorMoved, nullptr, mirrorFullPre, mirrorFullIn, mirrorValues));
    const auto mirrorTaped = emitIndirect(mirrorPlan, mirrorValues, mirrorMoved);
    Expect(mirrorTaped.prePass.entries.empty() && mirrorTaped.draw == EmitStop::None && mirrorFullIn == mirrorTaped.inPass, "indirect: a taped in-place draw reads its moved mirror buffer and offset");
    Expect(CheckIndirect(plan.indirect, rulesOf(mirror)) == IndirectCheck::Class, "indirect: patched to in-place is a class change");
    auto copied = learnedFrame;
    copied.sourceDevice = 0u;
    Expect(CheckIndirect(plan.indirect, rulesOf(copied)) == IndirectCheck::Rules, "indirect: a patch pass without a device source changes the rules");
    auto inPlace = learnedFrame;
    inPlace.vertexConstant = false;
    Expect(CheckIndirect(plan.indirect, rulesOf(inPlace)) == IndirectCheck::Rules, "indirect: another vertex rule changes the rules");
    IssuedLog expectedPatched;
    static_cast<void>(EmitList(plan.list, {mirrorValues.batch, mirrorValues.patch, mirrorMoved.block}, expectedPatched));
    Expect(!(expectedPatched == mirrorFullIn), "indirect: a list without its patch pass is not the same work");
    Store store;
    auto lane = std::make_shared<const Lane>();
    Plan* held = nullptr;
    Expect(relearnIfMoved(store, held, learnedFrame, lane, 5u, 1u) && held != nullptr && held->list.Leading(Op::ArgumentPatch) == 1u, "indirect: the first patched draw learns its plan");
    Expect(!relearnIfMoved(store, held, moved, lane, 5u, 2u), "indirect: a moved patched draw keeps its plan");
    Expect(relearnIfMoved(store, held, mirrorMoved, lane, 5u, 3u) && held != nullptr && held->indirect.indirect == Indirect::Mirror && held->list.Leading(Op::ArgumentPatch) == 0u, "indirect: a class change falls back and relearns the in-place list");
    const auto relearned = emitIndirect(*held, mirrorValues, mirrorMoved);
    Expect(relearned.draw == EmitStop::None && mirrorFullIn == relearned.inPass, "indirect: the relearned plan emits the in-place draw as the full path does");
    Expect(store.Find(held->key, 4u) == held, "indirect: the relearned plan replaces the old one under the same key");
    const auto mirrorFull = CountedIndirect(Indirect::Mirror, Hit::Full);
    const auto patchedPartial = CountedIndirect(Indirect::Patched, Hit::Partial);
    const auto countIneligible = CountedIndirectIneligible(Indirect::Count);
    NoteIndirect(Indirect::Mirror, Hit::Full);
    NoteIndirect(Indirect::Patched, Hit::Partial);
    NoteIndirect(Indirect::Count, Hit::Miss, Miss::Ineligible);
    NoteIndirect(Indirect::Count, Hit::Miss, Miss::IndirectClass);
    Expect(CountedIndirect(Indirect::Mirror, Hit::Full) == mirrorFull + 1u && CountedIndirect(Indirect::Patched, Hit::Partial) == patchedPartial + 1u && CountedIndirectIneligible(Indirect::Count) == countIneligible + 1u, "indirect: the census counts hits per argument class and ineligible draws");
    const auto line = CensusLine();
    Expect(line.find("; indirect draws snapshot full") != std::string::npos && line.find("mirror full 1") != std::string::npos && line.find("count full 0, partial 0, ineligible 1, missed 1") != std::string::npos && line.find("mesh full") != std::string::npos, "indirect: [recode-record-replay] lists indirect draws by class, got " + line);
    Expect(MissName(Miss::IndirectClass) == "indirect class" && IndirectName(Indirect::Patched) == "patched", "indirect: the class miss and class names");
}

void testEmitFallbacks() {
    KnownNow now;
    now.address = 0x1000u;
    now.bytes = 0x100u;
    now.noGpuOwned = true;
    now.copyLimit = 0x1000u;
    Expect(ReplayKnown(KnownPath::Copied, now) == KnownReplay::Copy, "a quiet copied buffer is copied again");
    now.gpuPending = true;
    Expect(ReplayKnown(KnownPath::Copied, now) == KnownReplay::Derive, "a GPU-pending buffer is derived");
    now.gpuPending = false;
    now.noGpuOwned = false;
    Expect(ReplayKnown(KnownPath::Copied, now) == KnownReplay::Derive, "a GPU-owned buffer is derived");
    now.noGpuOwned = true;
    now.written = true;
    Expect(ReplayKnown(KnownPath::Copied, now) == KnownReplay::Derive, "a written buffer is derived");
    now.written = false;
    Expect(ReplayKnown(KnownPath::Owned, now) == KnownReplay::Derive && ReplayKnown(KnownPath::Mapped, now) == KnownReplay::Derive && ReplayKnown(KnownPath::WriteMirror, now) == KnownReplay::Derive, "owned, mapped and write-mirror buffers stay derived");
    Expect(ReplayKnown(KnownPath::Zero, now) == KnownReplay::Derive, "a zero path with a buffer now is derived");
    now.address = 0u;
    Expect(ReplayKnown(KnownPath::Zero, now) == KnownReplay::Zero, "a zero path stays zero");
    InputNow input;
    input.bytes = 0x200u;
    input.noGpuOwned = true;
    input.copyLimit = 0x1000u;
    Expect(ReplaysInput(2u, 2u, input), "a quiet written input is copied again");
    Expect(!ReplaysInput(1u, 2u, input), "a mirrored input stays derived");
    input.gpuWritten = true;
    Expect(!ReplaysInput(2u, 2u, input), "a GPU-written input falls back");
    input.gpuWritten = false;
    input.gpuPending = true;
    Expect(!ReplaysInput(2u, 2u, input), "a GPU-pending input falls back");
    input.gpuPending = false;
    input.copyLimit = 0u;
    Expect(!ReplaysInput(2u, 2u, input), "an input with copies off falls back");
    const LearnedSet set{0x9000u, 0x100u, 0x200u, 0x300u, 3u, SetPageTable | SetFault};
    LearnedSet current{0u, 0x100u, 0x200u, 0x300u, 3u, SetPageTable | SetFault};
    Expect(LearnedSetCurrent(set, current), "a static set over the same ring, page table and fault buffers is reused");
    current.fault = 0x310u;
    Expect(!LearnedSetCurrent(set, current), "a static set over another fault buffer is derived");
    current.fault = 0x300u;
    current.pageTable = 0x110u;
    Expect(!LearnedSetCurrent(set, current), "a static set over another page table is derived");
    current.pageTable = 0x100u;
    current.epoch = 4u;
    Expect(!LearnedSetCurrent(set, current), "a static set from before a residency detach is derived");
    current.epoch = 3u;
    current.ring = 0x101u;
    Expect(!LearnedSetCurrent(set, current), "a static set over another ring is derived");
    current.ring = 0x100u;
    LearnedSet mapped = set;
    mapped.flags |= SetTableMap;
    current.flags = mapped.flags;
    Expect(!LearnedSetCurrent(mapped, current), "a static set with a table map is never reused from the plan");
    current.flags = set.flags;
    Expect(!LearnedSetCurrent(LearnedSet{}, current), "no learned set is never current");
    Plan plan;
    plan.knownPaths = {{0x10002u, KnownPath::Copied}, {0x20000u, KnownPath::Owned}};
    Expect(LearnedKnownPath(plan, 0x10002u) == KnownPath::Copied && LearnedKnownPath(plan, 0x20000u) == KnownPath::Owned && !LearnedKnownPath(plan, 0x10001u).has_value(), "learned known paths are found by stage and index");
    const auto draws = CountedEmit(Kind::Draw);
    const auto staticMisses = Counted(EmitMiss::StaticSet);
    const auto known = Counted(Piece::Known);
    NoteEmit(Kind::Draw);
    NoteEmitMiss(EmitMiss::StaticSet);
    NoteDerived(Piece::Known);
    Expect(CountedEmit(Kind::Draw) == draws + 1u && Counted(EmitMiss::StaticSet) == staticMisses + 1u, "emitted draws and fallbacks are counted");
    Expect(Counted(Piece::Known) == known + 1u, "a derived piece on an emitted operation is counted");
}

struct CountingSink final : CommandSink {
    bool Issue(const Issued& command) override {
        issued += command.values.size() + command.bytes.size();
        return true;
    }
    std::uint64_t issued = 0;
};

void testContentShiftReplays() {
    Runs runs;
    SeenPrefixes prefixes;
    Store store;
    const auto l0 = std::make_shared<const Lane>(Lane{1});
    const auto l1 = std::make_shared<const Lane>(Lane{2});
    const auto l2 = std::make_shared<const Lane>(Lane{3});
    const auto lExtra = std::make_shared<const Lane>(Lane{99});
    const Generations generations{1u, 1u};
    const std::array<std::pair<std::shared_ptr<const Lane>, std::uint64_t>, 2> runA{{{l0, 0x101u}, {l1, 0x102u}}};
    const std::array<std::pair<std::shared_ptr<const Lane>, std::uint64_t>, 1> runB{{{l2, 0x201u}}};
    for (std::uint32_t pos = 0; pos < runA.size(); ++pos) {
        const auto place = runs.Note(0u, 10u, pos, runA[pos].second);
        Expect(!prefixes.Seen(place), "shift: frame 1 run A does not match yet");
        auto plan = makePlan(runA[pos].first, pos, generations);
        plan.key.prefix = place.prefix;
        store.Learn(std::move(plan), 1u);
    }
    for (std::uint32_t pos = 0; pos < runB.size(); ++pos) {
        const auto place = runs.Note(0u, 11u, pos, runB[pos].second);
        Expect(!prefixes.Seen(place), "shift: frame 1 run B does not match yet");
        auto plan = makePlan(runB[pos].first, pos, generations);
        plan.key.prefix = place.prefix;
        store.Learn(std::move(plan), 1u);
    }
    prefixes.NextFrame();
    const auto extraPlace = runs.Note(0u, 20u, 0u, 0x999u);
    Expect(!prefixes.Seen(extraPlace), "shift: inserted run at ordinal 0 misses");
    for (std::uint32_t pos = 0; pos < runA.size(); ++pos) {
        const auto place = runs.Note(0u, 21u, pos, runA[pos].second);
        Expect(prefixes.Seen(place), "shift: run A shifted to ordinal 1 still matches");
        const Key key{reinterpret_cast<std::uintptr_t>(runA[pos].first.get()), 0u, place.prefix, pos};
        Expect(store.Find(key, 2u) != nullptr, "shift: run A shifted to ordinal 1 hits its plan");
    }
    for (std::uint32_t pos = 0; pos < runB.size(); ++pos) {
        const auto place = runs.Note(0u, 22u, pos, runB[pos].second);
        Expect(prefixes.Seen(place), "shift: run B shifted to ordinal 2 still matches");
        const Key key{reinterpret_cast<std::uintptr_t>(runB[pos].first.get()), 0u, place.prefix, pos};
        Expect(store.Find(key, 2u) != nullptr, "shift: run B shifted to ordinal 2 hits its plan");
    }
}

void testContentChangeAtK() {
    Runs runs;
    SeenPrefixes prefixes;
    Store store;
    const auto l0 = std::make_shared<const Lane>(Lane{10});
    const auto l1 = std::make_shared<const Lane>(Lane{11});
    const auto l2 = std::make_shared<const Lane>(Lane{12});
    const Generations generations{1u, 1u};
    const std::array<std::shared_ptr<const Lane>, 3> lanes{l0, l1, l2};
    const std::array<std::uint64_t, 3> keys1{0x11u, 0x22u, 0x33u};
    for (std::uint32_t pos = 0; pos < 3u; ++pos) {
        const auto place = runs.Note(0u, 1u, pos, keys1[pos]);
        static_cast<void>(prefixes.Seen(place));
        auto plan = makePlan(lanes[pos], pos, generations);
        plan.key.prefix = place.prefix;
        store.Learn(std::move(plan), 1u);
    }
    prefixes.NextFrame();
    const std::array<std::uint64_t, 3> keys2{0x11u, 0x99u, 0x33u};
    const auto p0 = runs.Note(0u, 2u, 0u, keys2[0]);
    const auto p1 = runs.Note(0u, 2u, 1u, keys2[1]);
    const auto p2 = runs.Note(0u, 2u, 2u, keys2[2]);
    Expect(prefixes.Seen(p0) && !prefixes.Seen(p1) && !prefixes.Seen(p2), "change at k: positions before k match and from k onward miss");
    Expect(store.Find({reinterpret_cast<std::uintptr_t>(l0.get()), 0u, p0.prefix, 0u}, 2u) != nullptr, "change at k: position 0 hits its plan");
    Expect(store.Find({reinterpret_cast<std::uintptr_t>(l1.get()), 0u, p1.prefix, 1u}, 2u) == nullptr, "change at k: position 1 misses its plan");
    Expect(store.Find({reinterpret_cast<std::uintptr_t>(l2.get()), 0u, p2.prefix, 2u}, 2u) == nullptr, "change at k: position 2 misses its plan");
}

void testFollowedOperationsCount() {
    Runs runs;
    SeenPrefixes prefixes;
    constexpr std::uint32_t Operations = 12;
    const auto frame = [&](std::uint64_t run, std::uint32_t changed) {
        std::vector<bool> matches;
        prefixes.NextFrame();
        for (std::uint32_t position = 0; position < Operations; ++position) {
            const std::uint64_t key = position == changed ? 999u : 100u + position;
            if (position % 4u == 3u) matches.push_back(prefixes.Seen(runs.Note(0u, run, position, key)));
            else runs.Follow(0u, run, position, key);
        }
        return matches;
    };
    Expect(frame(1u, Operations) == std::vector<bool>{false, false, false}, "a first frame matches nothing");
    Expect(frame(2u, Operations) == std::vector<bool>{true, true, true}, "operations between followed ones match those of the frame before");
    Expect(frame(3u, 5u) == std::vector<bool>{true, false, false}, "a followed operation that changed breaks its run for the operations after it");
    Expect(frame(4u, 5u) == std::vector<bool>{true, true, true}, "and is the known one in the next frame");
}

void testContentAlternatingRuns() {
    Runs runs;
    Store store;
    const auto lane = std::make_shared<const Lane>(Lane{20});
    const Generations generations{1u, 1u};
    const auto odd = runs.Note(0u, 1u, 0u, 0x71u);
    auto plan = makePlan(lane, 0u, generations);
    plan.key.prefix = odd.prefix;
    const bool dispatch = plan.dispatch;
    store.Learn(std::move(plan), 1u);
    static_cast<void>(runs.Note(0u, 2u, 0u, 0x72u));
    const auto again = runs.Note(0u, 3u, 0u, 0x71u);
    Expect(again.prefix == odd.prefix, "alternate: a run of two frames before has the same key");
    const auto* held = store.Find({reinterpret_cast<std::uintptr_t>(lane.get()), 0u, again.prefix, 0u}, 3u);
    Expect(held != nullptr, "alternate: the plan of two frames before is held");
    Expect(Admit(held, dispatch, generations) == Miss::None, "alternate: a plan keyed by content replays without the frame before");
    Expect(Admit(held, !dispatch, generations) == Miss::Ineligible, "alternate: a plan of the other kind is refused");
    Expect(Admit(held, dispatch, Generations{2u, 1u}) == Miss::Generation, "alternate: another device generation is refused");
    Expect(Admit(nullptr, dispatch, generations) == Miss::NoRecordPlan, "alternate: no plan is a miss");
}

void testStoreAtItsLimit() {
    constexpr std::size_t Cap = 256;
    Store store(Cap);
    const auto lane = std::make_shared<const Lane>(Lane{20});
    const Generations generations{1u, 1u};
    for (std::uint32_t position = 0; position < Cap; ++position) static_cast<void>(store.Learn(makePlan(lane, position, generations), position < Cap / 2u ? 1u : 10u));
    Expect(store.Size() == Cap, "limit: the store fills up");
    static_cast<void>(store.Learn(makePlan(lane, Cap, generations), 10u));
    Expect(store.Size() <= Cap && store.Size() + 2u * EvictBatch >= Cap, "limit: one more plan drops a few, never all");
    std::size_t kept = 0;
    for (std::uint32_t position = Cap / 2u; position < Cap; ++position) kept += store.Find(makePlan(lane, position, generations).key, 10u) != nullptr ? 1u : 0u;
    Expect(kept == Cap / 2u, "limit: plans in use stay while idle ones are left");
    for (std::uint32_t position = Cap + 1u; position < 4u * Cap; ++position) {
        auto& learned = store.Learn(makePlan(lane, position, generations), 10u);
        Expect(learned.key.position == position && store.Size() <= Cap, "limit: a new plan always fits");
    }
}

void testSeenKeys() {
    Store store;
    const auto lane = std::make_shared<const Lane>(Lane{20});
    const auto first = makePlan(lane, 1u, {1u, 1u}).key;
    const auto second = makePlan(lane, 2u, {1u, 1u}).key;
    Expect(!store.SeenBefore(first) && !store.SeenBefore(second), "seen keys: a new key is not known");
    Expect(store.SeenBefore(first) && store.SeenBefore(second), "seen keys: it is known the second time");
    const auto keyAt = [&](std::uint32_t position) { return makePlan(lane, position, {1u, 1u}).key; };
    std::uint32_t taken = 0;
    for (std::uint32_t position = 10u; position < 10u + 2u * NewKeysAFrame; ++position) taken += store.TakesKey(keyAt(position), 5u) ? 1u : 0u;
    Expect(taken == NewKeysAFrame, "seen keys: a frame takes a limited number of new keys");
    Expect(store.TakesKey(keyAt(9u + 2u * NewKeysAFrame), 5u), "seen keys: a refused key is taken when it comes back");
    Expect(store.TakesKey(keyAt(5000u), 6u), "seen keys: the next frame takes new keys again");
}

void testContentSharedPlans() {
    Runs runs;
    Store store;
    const auto lane = std::make_shared<const Lane>(Lane{20});
    const Generations generations{1u, 1u};
    const auto p0 = runs.Note(0u, 1u, 0u, 0xaaaau);
    const auto p1 = runs.Note(0u, 1u, 1u, 0xbbbbu);
    auto plan0 = makePlan(lane, 0u, generations);
    plan0.key.prefix = p0.prefix;
    store.Learn(std::move(plan0), 1u);
    auto plan1 = makePlan(lane, 1u, generations);
    plan1.key.prefix = p1.prefix;
    store.Learn(std::move(plan1), 1u);
    const auto q0 = runs.Note(0u, 2u, 0u, 0xaaaau);
    const auto q1 = runs.Note(0u, 2u, 1u, 0xbbbbu);
    Expect(q0.prefix == p0.prefix && q1.prefix == p1.prefix, "shared plans: identical runs produce identical prefix hashes");
    Expect(store.Find({reinterpret_cast<std::uintptr_t>(lane.get()), 0u, q0.prefix, 0u}, 1u) != nullptr, "shared plans: second run in same frame shares plan 0");
    Expect(store.Find({reinterpret_cast<std::uintptr_t>(lane.get()), 0u, q1.prefix, 1u}, 1u) != nullptr, "shared plans: second run in same frame shares plan 1");
}

}

int main() {
#ifdef _WIN32
    _putenv_s("APS5_RECODE_RECORD_REPLAY", "1");
#else
    setenv("APS5_RECODE_RECORD_REPLAY", "1", 1);
#endif
    testLearnThenReplay();
    testStoreAtItsLimit();
    testSeenKeys();
    testGenerationFallback();
    testPassOrTargetChange();
    testMergedNotes();
    testLifetime();
    testOccupancy();
    testPreClearMatchesScans();
    testRecordGenerations();
    testRunNotes();
    testKnownCopyStamp();
    testRunChecks();
    testDecidePass();
    testPassTargets();
    testDrawReadsPending();
    testPassFeedback();
    testTargetsClear();
    testEmitMatchesFullPath();
    testEmitStops();
    testIndirectTape();
    testEmitFallbacks();
    testContentShiftReplays();
    testContentChangeAtK();
    testFollowedOperationsCount();
    testContentAlternatingRuns();
    testContentSharedPlans();
    if (failures != 0) {
        std::fprintf(stderr, "%d record replay checks failed\n", failures);
        return 1;
    }
    std::printf("record replay checks passed\n");
    return 0;
}
