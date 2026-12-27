#include "prx/libSceAgcDriver/Unified/include/ArgumentChecks.hpp"
#include "prx/libSceAgcDriver/Unified/include/DepthExpand.hpp"
#include "prx/libSceAgcDriver/Unified/include/RecordAhead.hpp"
#include "prx/libSceAgcDriver/Unified/include/RecordQueue.hpp"
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <thread>
#include <vector>

using namespace AgcDriver::Unified;

namespace {

int failures = 0;

void Expect(bool condition, const char* what) {
    if (condition) return;
    std::fprintf(stderr, "FAIL: %s\n", what);
    ++failures;
}

Loop::Item itemOf(std::uint64_t sequence, OpKind kind) {
    Loop::Item item;
    item.operation.sequence = sequence;
    item.operation.kind = kind;
    return item;
}

void testDepthBackingAliases() {
    const Images::DepthBacking source{{{0x10000, 0x10000}, {0x30000, 0x10000}, {0x50000, 0x8000}}};
    const Images::DepthBacking separate{{{0x20000, 0x10000}, {0x40000, 0x10000}, {0x58000, 0x8000}}};
    Expect(!Images::AliasesDepth(source, separate), "adjacent depth and metadata ranges remain distinct");
    for (const auto& plane : source) {
        auto alias = separate;
        alias[2].address = plane.address + plane.bytes - 1u;
        Expect(Images::AliasesDepth(source, alias), "a source plane must avoid another record's HTILE");
        Expect(Images::AliasesDepth(alias, source), "source HTILE must avoid another record's planes");
    }
    auto absent = separate;
    absent[2] = {0u, 0x100000};
    Expect(!Images::AliasesDepth(source, absent), "a zero metadata address is absent");
}

void testFailedExpandSeed() {
    struct Source {
        unsigned pending = 0;
        bool initialized = false;
        bool usable = true;
        bool CanExpand() const { return usable; }
        unsigned Aspects() const { return 3u; }
        bool Initialized() const { return initialized; }
        unsigned TakePlaneWrites() {
            const auto mask = pending;
            pending = 0;
            return mask;
        }
        void NotePlaneWrites(unsigned mask) { pending |= mask; }
        bool HasPendingUpdates() const { return pending != 0u; }
    } source;
    unsigned calls = 0;
    const auto fail = [&](unsigned mask) {
        ++calls;
        Expect(mask == 3u, "a fresh plane needs both aspects");
        return false;
    };
    Expect(!Images::SeedForExpand(source, fail) && !source.initialized && source.pending == 3u, "a refused fresh seed cannot create a clear");
    Expect(!Images::SeedForExpand(source, fail) && calls == 2, "a second expand retries a refused fresh seed");
    source.initialized = true;
    source.pending = 1;
    const auto refuseUpdate = [&](unsigned mask) {
        ++calls;
        Expect(mask == 1u, "only the pending plane is reseeded");
        return false;
    };
    Expect(!Images::SeedForExpand(source, refuseUpdate) && source.pending == 1u, "a failed reseed preserves its pending aspect");
    Expect(!Images::SeedForExpand(source, refuseUpdate) && calls == 4, "an initialized stale image cannot pass on reuse");
    Expect(!Images::SeedForExpand(source, [&](unsigned) {
        source.NotePlaneWrites(2u);
        return false;
    }) && source.pending == 3u, "retry retains concurrent writes to other aspects");
    Expect(!Images::SeedForExpand(source, [&](unsigned mask) {
        Expect(mask == 3u, "retry covers both writes");
        source.NotePlaneWrites(1u);
        return true;
    }), "a new write during a seed blocks the expand");
    Expect(Images::SeedForExpand(source, [](unsigned mask) { return mask == 1u; }), "a fresh retry permits expansion");
    source.usable = false;
    Expect(!Images::SeedForExpand(source, fail) && calls == 4, "a prior failed owner transfer blocks reuse");
}

void testArgumentChecksEndWithTheirRun() {
    Record::ArgumentChecks checks;
    checks.Enter(4, false);
    Expect(checks.Add({0x1000, 0x9000, 512, 1, 64, true}), "a check is kept for its run");
    checks.Enter(4, true);
    const auto* found = checks.Find(0x1000, 0x9000, 512);
    Expect(found != nullptr && found->buffer == 1 && found->offset == 64 && found->ahead, "a dispatch that joins the run finds the check recorded ahead of it");
    Expect(checks.Find(0x1000, 0x9100, 512) == nullptr, "arguments that moved in the mirror are checked again");
    Expect(checks.Find(0x1000, 0x9000, 256) == nullptr, "another limit is checked again");
    checks.Enter(5, true);
    Expect(checks.Find(0x1000, 0x9000, 512) == nullptr, "a new batch drops the checks");
    checks.Add({0x1000, 0x9000, 512, 1, 64, false});
    checks.Enter(5, false);
    Expect(checks.Find(0x1000, 0x9000, 512) == nullptr, "a dispatch that starts a run finds no check of the run before");
    Expect(!checks.Add({0x1000, 0, 512, 1, 64, false}) && checks.Find(0x1000, 0, 512) == nullptr, "arguments without a device address are never kept");
    for (std::size_t index = 0; index < Record::ArgumentChecks::Limit; ++index) checks.Add({index, 0x9000, 512, 1, 64, false});
    Expect(checks.Full() && !checks.Add({0x2000, 0x9000, 512, 1, 64, false}), "a run keeps a bounded number of checks");
}

void testItemsComeOutInOrder() {
    Loop::RecordQueue queue;
    queue.Push(itemOf(1, OpKind::Draw));
    queue.Push(itemOf(2, OpKind::LabelStore));
    queue.Push(itemOf(3, OpKind::Wait));
    const auto first = queue.Pop(std::chrono::milliseconds(0));
    const auto second = queue.Pop(std::chrono::milliseconds(0));
    const auto third = queue.Pop(std::chrono::milliseconds(0));
    Expect(first && first->operation.sequence == 1 && first->operation.kind == OpKind::Draw, "the first pushed item comes out first");
    Expect(second && second->operation.sequence == 2 && second->operation.kind == OpKind::LabelStore, "the second pushed item comes out second");
    Expect(third && third->operation.sequence == 3 && third->operation.kind == OpKind::Wait, "the third pushed item comes out third");
    Expect(!queue.Pop(std::chrono::milliseconds(0)).has_value(), "an empty queue gives nothing");
    const auto counts = queue.Counts();
    Expect(counts.pushed == 3 && counts.popped == 3 && counts.deepest == 3, "pushes, pops and depth are counted");
}

void testPopWaitsForAPush() {
    Loop::RecordQueue queue;
    std::thread producer([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        queue.Push(itemOf(7, OpKind::Dispatch));
    });
    const auto item = queue.Pop(std::chrono::milliseconds(2000));
    producer.join();
    Expect(item && item->operation.sequence == 7, "a pop waits until an item is pushed");
}

std::shared_ptr<const Resolve::ResolvedDraw> standIn(const int& slot) {
    return std::shared_ptr<const Resolve::ResolvedDraw>(reinterpret_cast<const Resolve::ResolvedDraw*>(&slot), [](const Resolve::ResolvedDraw*) {});
}

void testCollectLeadingDraws() {
    static const int slots[7] = {};
    Loop::RecordQueue queue;
    auto first = itemOf(1, OpKind::Draw);
    first.resolved = standIn(slots[0]);
    auto dispatch = itemOf(2, OpKind::Dispatch);
    dispatch.resolved = standIn(slots[1]);
    auto unresolved = itemOf(3, OpKind::Draw);
    auto metadata = itemOf(4, OpKind::Draw);
    metadata.resolved = standIn(slots[2]);
    metadata.colorMetadataPass = std::shared_ptr<const AgcDriver::Graphics::ColorMetadataPass>(reinterpret_cast<const AgcDriver::Graphics::ColorMetadataPass*>(&slots[3]), [](const AgcDriver::Graphics::ColorMetadataPass*) {});
    auto last = itemOf(5, OpKind::Draw);
    last.resolved = standIn(slots[4]);
    auto expand = itemOf(8, OpKind::Draw);
    expand.resolved = standIn(slots[5]);
    expand.depthExpandPass = std::shared_ptr<const AgcDriver::Graphics::DepthExpandPass>(reinterpret_cast<const AgcDriver::Graphics::DepthExpandPass*>(&slots[6]), [](const AgcDriver::Graphics::DepthExpandPass*) {});
    Loop::RecordQueue expands;
    expands.Push(std::move(expand));
    std::vector<std::shared_ptr<const Resolve::ResolvedDraw>> draws;
    std::vector<std::pair<bool, std::shared_ptr<const Resolve::ResolvedDraw>>> operations;
    Expect(expands.CollectLeadingDraws(0, 16, draws) == 1 && draws.empty() && expands.CollectLeadingPipelineOps(0, 16, operations) == 1 && operations.empty(), "a depth expand pass is not collected as a draw");
    queue.Push(std::move(first));
    queue.Push(std::move(dispatch));
    queue.Push(std::move(unresolved));
    queue.Push(std::move(metadata));
    queue.Push(std::move(last));
    queue.Push(itemOf(6, OpKind::LabelStore));
    std::vector<std::shared_ptr<const Resolve::ResolvedDraw>> found;
    Expect(queue.CollectLeadingDraws(0, 16, found) == 6, "a scan within the limit looks at every queued operation");
    Expect(found.size() == 2 && found[0].get() == reinterpret_cast<const Resolve::ResolvedDraw*>(&slots[0]) && found[1].get() == reinterpret_cast<const Resolve::ResolvedDraw*>(&slots[4]), "only resolved draws that are not metadata passes are collected, in queue order");
    found.clear();
    Expect(queue.CollectLeadingDraws(1, 3, found) == 3 && found.empty(), "a scan starts after the skipped operations and stops at the limit");
    Expect(queue.CollectLeadingDraws(4, 16, found) == 2 && found.size() == 1 && found[0].get() == reinterpret_cast<const Resolve::ResolvedDraw*>(&slots[4]), "a later scan continues where the last one stopped");
    found.clear();
    Expect(queue.CollectLeadingDraws(6, 16, found) == 0 && found.empty(), "a scan past the end looks at nothing");
    auto pushed = itemOf(7, OpKind::DrawIndirect);
    pushed.resolved = standIn(slots[1]);
    queue.Push(std::move(pushed));
    Expect(queue.CollectLeadingDraws(6, 16, found) == 1 && found.size() == 1 && found[0].get() == reinterpret_cast<const Resolve::ResolvedDraw*>(&slots[1]), "an operation pushed after a scan is found by the next one");
    Expect(queue.Counts().popped == 0 && queue.Size() == 7, "scans do not take operations off the queue");
}

void testABurstIsTakenWhileOthersPush() {
    constexpr std::uint64_t Each = 20000;
    Loop::RecordQueue queue;
    std::vector<std::thread> producers;
    for (std::uint64_t producer = 0; producer < 2u; ++producer) {
        producers.emplace_back([&, producer] {
            for (std::uint64_t index = 0; index < Each; ++index) {
                auto item = itemOf(producer * Each + index, OpKind::Draw);
                item.operation.submission = producer;
                queue.Push(std::move(item));
                if (index % 97u == 0u) std::this_thread::yield();
            }
        });
    }
    std::array<std::uint64_t, 2> next{0u, Each};
    std::uint64_t count = 0;
    bool ordered = true;
    bool fronted = true;
    while (count < 2u * Each) {
        const auto front = queue.FrontSubmission();
        const auto item = queue.TryPop();
        if (!item) continue;
        const auto producer = item->operation.submission;
        ordered = ordered && producer < 2u && item->operation.sequence == next[producer];
        fronted = fronted && (!front || *front == producer);
        if (producer < 2u) ++next[producer];
        ++count;
        if (count % 1000u == 0u) {
            std::size_t looked = 0;
            queue.ForEachLeading([&](const Loop::Item&) { return ++looked < 50u; });
            static_cast<void>(queue.Size());
        }
    }
    for (auto& producer : producers) producer.join();
    Expect(ordered, "operations of each producer come out in their order");
    Expect(fronted, "the submission named at the front is that of the next operation");
    Expect(!queue.TryPop().has_value() && !queue.FrontSubmission().has_value() && queue.Size() == 0u && queue.Counts().popped == 2u * Each, "nothing is left or counted twice");
}

void testCloseEndsAWait() {
    Loop::RecordQueue queue;
    std::thread closer([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        queue.Close();
    });
    const auto started = std::chrono::steady_clock::now();
    const auto item = queue.Pop(std::chrono::milliseconds(5000));
    closer.join();
    Expect(!item.has_value() && std::chrono::steady_clock::now() - started < std::chrono::milliseconds(2000), "closing the queue ends a waiting pop");
}

void testExpectedSubmissionsEndInOrder() {
    Loop::RecordQueue queue;
    const auto take = [&](std::uint64_t submission, OpKind kind) {
        auto item = itemOf(0, kind);
        item.operation.submission = submission;
        queue.Push(std::move(item));
        static_cast<void>(queue.TryPop());
    };
    Expect(!queue.ExpectedSubmission().has_value(), "a queue nobody submitted to expects nothing");
    queue.Expect(7);
    queue.Expect(9);
    Expect(queue.ExpectedSubmission() == 7u, "the oldest submission is expected first");
    take(7, OpKind::Dispatch);
    Expect(queue.ExpectedSubmission() == 7u, "a submission stays expected until its end is taken");
    take(7, OpKind::SubmissionEnd);
    Expect(queue.ExpectedSubmission() == 9u, "the end of a submission uncovers the next one");
    take(9, OpKind::SubmissionEnd);
    Expect(!queue.ExpectedSubmission().has_value(), "nothing is expected once every submission ended");
}

void testEarlierWorkIsHeldForABoundedTime() {
    using std::chrono::microseconds;
    const std::chrono::steady_clock::time_point start{};
    Loop::EarlierWork earlier(microseconds(100));
    Expect(earlier.Holds(5, start), "newer work waits for an earlier submission");
    Expect(earlier.Holds(5, start + microseconds(60)), "the wait goes on inside the limit");
    earlier.Clear();
    Expect(earlier.Holds(5, start + microseconds(500)), "time without a wait does not count");
    Expect(!earlier.Holds(5, start + microseconds(540)), "a submission holds others for the limit in all");
    Expect(!earlier.Holds(5, start + microseconds(550)), "a submission given up on holds nobody again");
    Expect(earlier.Holds(6, start + microseconds(560)), "the next submission gets its own limit");
    Expect(earlier.Holding() == 3u && earlier.GivenUp() == 1u, "waits and give-ups are counted");
    Loop::EarlierWork off(microseconds(0));
    Expect(!off.Holds(5, start), "a zero limit never holds");
}


Loop::Item workOf(std::uint64_t submission, OpKind kind, const int& slot) {
    auto item = itemOf(0, kind);
    item.operation.submission = submission;
    item.resolved = standIn(slot);
    return item;
}

void testAheadTakesWorkUpToARenderingWait() {
    static const int slots[4] = {};
    Loop::RecordQueue queue;
    RecordAhead::Feed feed;
    queue.FeedAhead(&feed);
    std::vector<RecordAhead::Entry> taken;
    Expect(feed.Take(taken, 16) == 0 && feed.Stopped() == RecordAhead::Stop::None, "nothing is taken from an empty queue");
    queue.Push(workOf(3, OpKind::Draw, slots[0]));
    queue.Push(itemOf(0, OpKind::LabelStore));
    queue.Push(workOf(4, OpKind::Dispatch, slots[1]));
    auto metadata = workOf(4, OpKind::Draw, slots[2]);
    metadata.colorMetadataPass = std::shared_ptr<const AgcDriver::Graphics::ColorMetadataPass>(reinterpret_cast<const AgcDriver::Graphics::ColorMetadataPass*>(&slots[3]), [](const AgcDriver::Graphics::ColorMetadataPass*) {});
    queue.Push(std::move(metadata));
    queue.Push(itemOf(0, OpKind::RenderingWait));
    queue.Push(workOf(5, OpKind::Draw, slots[2]));
    Expect(feed.Take(taken, 16) == 2 && taken.size() == 2, "resolved draws and dispatches before the rendering wait are taken");
    Expect(taken[0].index == 0 && taken[0].submission == 3 && taken[1].index == 2 && taken[1].submission == 4, "each keeps its place in the queue and its submission");
    Expect(taken[1].work.get() == reinterpret_cast<const Resolve::ResolvedDraw*>(&slots[1]), "the taken work is the queued one");
    taken.clear();
    Expect(feed.Take(taken, 16) == 0 && feed.Stopped() == RecordAhead::Stop::Gate, "work behind a queued rendering wait is not taken");
    for (unsigned index = 0; index < 4u; ++index) static_cast<void>(queue.TryPop());
    Expect(feed.Take(taken, 16) == 0 && feed.Popped() == 4u, "the wait still holds while it is queued");
    static_cast<void>(queue.TryPop());
    queue.HoldAhead(true);
    Expect(feed.Take(taken, 16) == 0 && feed.Stopped() == RecordAhead::Stop::Held, "a parked wait holds the work behind it");
    queue.HoldAhead(false);
    Expect(feed.Take(taken, 16) == 1 && taken.front().index == 5 && taken.front().submission == 5, "the work behind a wait is taken once the wait is over");
}

void testAheadPassesLabelWaits() {
    static const int slots[3] = {};
    Loop::RecordQueue queue;
    RecordAhead::Feed feed;
    queue.FeedAhead(&feed);
    queue.Push(workOf(3, OpKind::Draw, slots[0]));
    queue.Push(itemOf(0, OpKind::Wait));
    queue.Push(workOf(4, OpKind::Dispatch, slots[1]));
    std::vector<RecordAhead::Entry> taken;
    Expect(feed.Take(taken, 16) == 2 && taken[1].index == 2 && taken[1].submission == 4, "work behind a queued label wait is taken with its place in the queue");
    static_cast<void>(queue.TryPop());
    static_cast<void>(queue.TryPop());
    queue.Push(workOf(5, OpKind::Draw, slots[2]));
    taken.clear();
    Expect(feed.Take(taken, 16) == 1 && taken.front().submission == 5, "work queued behind a label wait that is being waited for is taken");
}

void testKeptWorkIsLookedAtOncePerFloor() {
    static const int slot = 0;
    Loop::RecordQueue queue;
    RecordAhead::Feed feed;
    queue.FeedAhead(&feed);
    for (std::uint64_t index = 0; index < 6u; ++index) queue.Push(workOf(index, OpKind::Draw, slot));
    std::vector<RecordAhead::Entry> taken;
    std::vector<RecordAhead::Entry> again;
    Expect(feed.TakeKept(7, again) == 0 && feed.Take(taken, 16) == 6, "nothing is kept at first");
    for (auto& entry : taken) {
        if (entry.index % 2u == 1u) feed.Keep(std::move(entry));
    }
    Expect(feed.TakeKept(7, again) == 0, "kept work rests while the floor stays");
    static_cast<void>(queue.TryPop());
    static_cast<void>(queue.TryPop());
    Expect(feed.TakeKept(8, again) == 2 && again[0].index == 3 && again[1].index == 5, "a raised floor brings back the kept work that is still queued, in queue order");
    Expect(feed.TakeKept(9, again) == 0 && again.size() == 2, "work that was not kept again is gone");
}

void testAFoundPipelineStaysWithItsOperation() {
    const auto make = [](std::uint64_t hash) {
        auto found = std::make_unique<RecordAhead::FoundPipeline>();
        found->hash = hash;
        return found;
    };
    RecordAhead::PipelineSlot slot;
    Expect(slot.Get() == nullptr, "an operation starts without a found pipeline");
    slot.Publish(make(7));
    Expect(slot.Get() != nullptr && slot.Get()->hash == 7, "the published pipeline is found");
    const auto* first = slot.Get();
    slot.Publish(make(9));
    Expect(slot.Get() == first && first->hash == 7, "a second result never replaces one that may be in use");
    const RecordAhead::PipelineSlot copy(slot);
    Expect(copy.Get() == nullptr, "a copied operation looks for its own pipeline");
    auto pipeline = std::make_shared<int>(1);
    auto held = make(3);
    held->pipeline = pipeline;
    RecordAhead::PipelineSlot weak;
    weak.Publish(std::move(held));
    Expect(weak.Get()->pipeline.lock() == pipeline, "the pipeline is reached while it lives");
    pipeline.reset();
    Expect(weak.Get()->pipeline.expired(), "a found pipeline is not kept alive");
}

void testAheadKeepsItsLead() {
    static const int slot = 0;
    constexpr std::uint64_t Lead = RecordAhead::Feed::Lead;
    Loop::RecordQueue queue;
    RecordAhead::Feed feed;
    queue.FeedAhead(&feed);
    for (std::uint64_t index = 0; index < 3u * Lead; ++index) queue.Push(workOf(1, OpKind::Draw, slot));
    std::vector<RecordAhead::Entry> taken;
    while (feed.Take(taken, 16) != 0u) {}
    Expect(taken.size() == Lead && taken.back().index == Lead - 1u && feed.Stopped() == RecordAhead::Stop::Lead, "the helper stops a limited lead in front of the queue");
    for (std::uint64_t index = 0; index < Lead / 2u - 1u; ++index) static_cast<void>(queue.TryPop());
    Expect(feed.Take(taken, 16) == 0, "it goes on only once half the lead is used up");
    static_cast<void>(queue.TryPop());
    while (feed.Take(taken, 16) != 0u) {}
    Expect(taken.size() == Lead + Lead / 2u && taken.back().index == Lead + Lead / 2u - 1u, "then it fills the lead again");
    for (std::uint64_t index = 0; index < 2u * Lead; ++index) static_cast<void>(queue.TryPop());
    taken.clear();
    Expect(feed.Take(taken, 1) == 1 && taken.front().index == 2u * Lead + Lead / 2u && feed.Late() == Lead, "work the queue has given out already is passed over");
}

void testAheadBesideAProducerAndAConsumer() {
    static const int slot = 0;
    constexpr std::uint64_t Items = 200000u;
    Loop::RecordQueue queue;
    RecordAhead::Feed feed;
    queue.FeedAhead(&feed);
    std::atomic<std::uint64_t> openedWaits{0};
    std::atomic<bool> done{false};
    std::thread producer([&] {
        for (std::uint64_t index = 0; index < Items; ++index) queue.Push(index % 97u == 96u ? itemOf(0, OpKind::RenderingWait) : workOf(index / 97u, OpKind::Draw, slot));
    });
    std::thread consumer([&] {
        for (std::uint64_t index = 0; index < Items;) {
            const auto item = queue.TryPop();
            if (!item) {
                std::this_thread::yield();
                continue;
            }
            if (item->operation.kind == OpKind::RenderingWait) openedWaits.fetch_add(1u, std::memory_order_release);
            ++index;
        }
        done.store(true, std::memory_order_release);
    });
    std::vector<RecordAhead::Entry> taken;
    std::uint64_t next = 0;
    std::uint64_t seen = 0;
    bool ordered = true;
    bool placed = true;
    bool behindWaits = true;
    while (!done.load(std::memory_order_acquire)) {
        taken.clear();
        if (feed.Take(taken, 16) == 0u) std::this_thread::yield();
        for (const auto& entry : taken) {
            ordered = ordered && entry.index >= next;
            next = entry.index + 1u;
            placed = placed && entry.submission == entry.index / 97u && entry.index % 97u != 96u;
            behindWaits = behindWaits && openedWaits.load(std::memory_order_acquire) + 1u >= entry.submission;
            ++seen;
        }
    }
    producer.join();
    consumer.join();
    taken.clear();
    while (feed.Take(taken, 16) != 0u) {}
    Expect(ordered && placed, "work comes in queue order with its own submission");
    Expect(behindWaits, "no work is taken from behind a rendering wait that is still queued");
    Expect(seen + taken.size() + feed.Late() == Items - Items / 97u, "every resolved operation is taken or passed over once");
}

}

int main() {
    testDepthBackingAliases();
    testFailedExpandSeed();
    testArgumentChecksEndWithTheirRun();
    testItemsComeOutInOrder();
    testPopWaitsForAPush();
    testABurstIsTakenWhileOthersPush();
    testCloseEndsAWait();
    testCollectLeadingDraws();
    testExpectedSubmissionsEndInOrder();
    testEarlierWorkIsHeldForABoundedTime();
    testAheadTakesWorkUpToARenderingWait();
    testAheadPassesLabelWaits();
    testKeptWorkIsLookedAtOncePerFloor();
    testAFoundPipelineStaysWithItsOperation();
    testAheadKeepsItsLead();
    testAheadBesideAProducerAndAConsumer();
    if (failures != 0) return 1;
    std::printf("agc_unified_record_queue_tests passed\n");
    return 0;
}
