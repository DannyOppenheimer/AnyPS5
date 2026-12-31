#include "prx/libSceAgcDriver/Unified/include/RecordQueue.hpp"
#include "prx/libSceAgcDriver/Unified/include/RouteDefaults.hpp"
#include "prx/libSceAgcDriver/Unified/include/Waits.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <map>
#include <string_view>

namespace AgcDriver::Unified::Loop {

namespace {

struct WakeSignal {
    SrwMutex mutex;
    SrwCondVar changed;
    std::atomic<std::uint64_t> serial{0};
    std::atomic<std::uint32_t> waiters{0};
};

constexpr std::size_t Room = 256;
constexpr std::size_t ItemAhead = 5;
constexpr std::size_t DrawAhead = 3;
constexpr std::size_t ListAhead = 1;
constexpr std::size_t PackAhead = 4;
constexpr std::size_t AskedAhead = 2;

[[nodiscard]] bool takesArguments(const Item& item) { return item.parameters.has_value() && item.parameters->indirect.has_value(); }

WakeSignal& wakeSignal() {
    static auto& signal = *new WakeSignal();
    return signal;
}

struct SpareItems {
    static constexpr std::size_t Most = 16384;
    static constexpr std::size_t Handful = 64;

    SrwMutex mutex;
    std::vector<ItemPtr> held;
};

SpareItems& spareItems() {
    static auto& spare = *new SpareItems();
    return spare;
}

struct FinishedItems {
    SrwMutex mutex;
    std::deque<std::vector<ItemPtr>> batches;
};

FinishedItems& finishedItems() {
    static auto& finished = *new FinishedItems();
    return finished;
}

void takeFinished(std::vector<ItemPtr>& out, std::size_t most) {
    auto& finished = finishedItems();
    std::vector<ItemPtr> emptied;
    std::lock_guard lock(finished.mutex);
    if (finished.batches.empty()) return;
    auto& batch = finished.batches.front();
    const auto first = batch.end() - static_cast<std::ptrdiff_t>(std::min(batch.size(), most));
    out.assign(std::make_move_iterator(first), std::make_move_iterator(batch.end()));
    batch.erase(first, batch.end());
    if (!batch.empty()) return;
    emptied.swap(batch);
    finished.batches.pop_front();
}

}

void Item::Reset() {
    constexpr std::size_t KeptPayload = 4096;
    resolved.reset();
    submission.reset();
    parameters.reset();
    groups = {};
    words.clear();
    guards.clear();
    sampleDumpBlocks = 0;
    if (payload.capacity() > KeptPayload) payload = {};
    else payload.clear();
    colorMetadataPass.reset();
    offsetRefusal = nullptr;
    follows = false;
    depthExpandPass.reset();
    early.reset();
    pack.reset();
    packDraw = 0;
}

ItemPtr NewItem() {
    static FastTls<std::vector<ItemPtr>> ownTls;
    auto& own = ownTls.Get();
    if (own.empty()) {
        auto& spare = spareItems();
        std::lock_guard lock(spare.mutex);
        const auto count = std::min(spare.held.size(), SpareItems::Handful);
        const auto first = spare.held.end() - static_cast<std::ptrdiff_t>(count);
        own.assign(std::make_move_iterator(first), std::make_move_iterator(spare.held.end()));
        spare.held.erase(first, spare.held.end());
    }
    if (own.empty()) {
        takeFinished(own, SpareItems::Handful);
        std::erase(own, nullptr);
        for (const auto& item : own) item->Reset();
    }
    if (own.empty()) return std::make_unique<Item>();
    auto item = std::move(own.back());
    own.pop_back();
    return item;
}

void KeepFinished(std::vector<std::vector<ItemPtr>>& batches) {
    auto& finished = finishedItems();
    {
        std::lock_guard lock(finished.mutex);
        for (auto& batch : batches) {
            if (!batch.empty()) finished.batches.push_back(std::move(batch));
        }
    }
    batches.clear();
}

bool AnyFinished() {
    auto& finished = finishedItems();
    std::lock_guard lock(finished.mutex);
    return !finished.batches.empty();
}

bool RetireFinished() {
    static FastTls<std::vector<ItemPtr>> batchTls;
    auto& batch = batchTls.Get();
    takeFinished(batch, FinishedTogether);
    if (batch.empty()) return false;
    RetireItems(batch);
    return true;
}

void RetireItems(std::vector<ItemPtr>& batch) {
    for (const auto& item : batch) {
        if (item != nullptr) item->Reset();
    }
    std::erase(batch, nullptr);
    {
        auto& spare = spareItems();
        std::lock_guard lock(spare.mutex);
        const auto count = std::min(batch.size(), SpareItems::Most - std::min(spare.held.size(), SpareItems::Most));
        spare.held.insert(spare.held.end(), std::make_move_iterator(batch.begin()), std::make_move_iterator(batch.begin() + static_cast<std::ptrdiff_t>(count)));
    }
    batch.clear();
}

std::uint64_t WakeSerial() {
    return wakeSignal().serial.load(std::memory_order_acquire);
}

void Wake() {
    auto& signal = wakeSignal();
    signal.serial.fetch_add(1, std::memory_order_seq_cst);
    if (signal.waiters.load(std::memory_order_seq_cst) == 0u) return;
    if (Waits::Enabled()) Waits::NoteWake(Waits::Kind::Record);
    { std::lock_guard lock(signal.mutex); }
    signal.changed.notify_all();
}

void WaitForWake(std::uint64_t seen, std::chrono::microseconds limit) {
    auto& signal = wakeSignal();
    const auto changed = [&] { return signal.serial.load(std::memory_order_seq_cst) != seen; };
    if (!Waits::Enabled()) {
        std::unique_lock lock(signal.mutex);
        signal.waiters.fetch_add(1, std::memory_order_seq_cst);
        signal.changed.wait_for(lock, limit, changed);
        signal.waiters.fetch_sub(1, std::memory_order_seq_cst);
        return;
    }
    if (Waits::Spin(Waits::Kind::Record, changed)) return;
    const auto sleptAt = Waits::Now();
    bool woken = true;
    {
        std::unique_lock lock(signal.mutex);
        signal.waiters.fetch_add(1, std::memory_order_seq_cst);
        if (limit == std::chrono::microseconds::max()) signal.changed.wait(lock, changed);
        else woken = signal.changed.wait_for(lock, limit, changed);
        signal.waiters.fetch_sub(1, std::memory_order_seq_cst);
    }
    Waits::NoteSleep(Waits::Kind::Record, sleptAt, !woken);
}

void RecordQueue::takeWaitingLocked() {
    if (cursor != 0u) {
        passed.push_back(std::exchange(taken, {}));
        cursor = 0u;
    }
    taken.swap(items);
    left.store(taken.size(), std::memory_order_relaxed);
    if (taken.empty()) {
        hasFront.store(false, std::memory_order_release);
    } else {
        frontSubmission.store(taken.front()->operation.submission, std::memory_order_relaxed);
        hasFront.store(true, std::memory_order_release);
    }
}

void RecordQueue::noteTaken(std::size_t count) {
    left.store(taken.size() - cursor, std::memory_order_relaxed);
    popped.store(popped.load(std::memory_order_relaxed) + count, std::memory_order_release);
}

Item& RecordQueue::takeNext() {
    auto& item = *taken[cursor++];
    noteTaken(1u);
    if (takesArguments(item)) {
        std::lock_guard lock(mutex);
        indirects.pop_front();
        nextIndirect.store(indirects.empty() ? NoSubmission : indirects.front(), std::memory_order_relaxed);
    }
    if (item.operation.kind == OpKind::SubmissionEnd) {
        std::lock_guard lock(mutex);
        noteTakenLocked(item);
    }
    if (cursor != taken.size()) {
        frontSubmission.store(taken[cursor]->operation.submission, std::memory_order_relaxed);
    } else {
        std::lock_guard lock(mutex);
        takeWaitingLocked();
    }
    return item;
}

Item* RecordQueue::Next(Touches::Upcoming* upcoming) {
    if (!hasFront.load(std::memory_order_acquire)) return nullptr;
    if (cursor == taken.size()) {
        std::lock_guard lock(mutex);
        takeWaitingLocked();
    }
    if (cursor == taken.size()) return nullptr;
    auto& item = takeNext();
    if (upcoming != nullptr) LookAhead(*upcoming, 0u);
    return &item;
}

void RecordQueue::LookAhead(Touches::Upcoming& upcoming, std::size_t skip) const {
    const auto from = cursor + skip;
    if (taken.size() > from + ItemAhead) upcoming.item = taken[from + ItemAhead].get();
    if (taken.size() > from + DrawAhead) upcoming.draw = taken[from + DrawAhead]->resolved.get();
    if (taken.size() > from + ListAhead && !taken[from + ListAhead]->follows) upcoming.listed = taken[from + ListAhead]->resolved.get();
    const auto beginning = [&](std::size_t at) { return at < taken.size() && taken[at]->packDraw == 0u ? taken[at]->pack.get() : nullptr; };
    upcoming.pack = beginning(from + PackAhead);
    upcoming.asked = beginning(from + AskedAhead);
}

bool RecordQueue::StaysInRow(const Item& item) {
    const auto& operation = item.operation;
    if (operation.predicated || !item.guards.empty()) return false;
    if (operation.kind == OpKind::Marker || operation.kind == OpKind::SampleDump) return true;
    if (operation.kind == OpKind::LabelStore && operation.rowLabel) return true;
    if (operation.kind != OpKind::LabelStore || operation.function != 0u || operation.size == 0u || item.words.size() < 3u) return false;
    const auto interrupt = (item.words[2] >> 24u) & 7u;
    return operation.opcode == 0x37u || (operation.opcode == 0x49u && (interrupt == 0u || interrupt == 3u));
}

std::size_t RecordQueue::Following(const Item& first, std::span<const Item*> out, bool crosses, std::span<std::uint32_t> places) const {
    std::size_t count = 0;
    const auto end = std::min(taken.size(), cursor + MostInRow);
    for (auto at = cursor; at < end && count < out.size(); ++at) {
        const auto& item = *taken[at];
        const auto& operation = item.operation;
        if (!places.empty() && operation.submission == first.operation.submission && StaysInRow(item)) continue;
        if (item.pack == nullptr || (!crosses && (item.pack != first.pack || item.packDraw != first.packDraw + count + 1u))) break;
        if (operation.kind != OpKind::Draw || operation.predicated || operation.submission != first.operation.submission) break;
        if (item.offsetRefusal != nullptr || !item.guards.empty() || item.ReplacesDraw() || item.resolved == nullptr || !item.parameters.has_value() || item.parameters->indirect.has_value()) break;
        if (!places.empty()) places[count] = static_cast<std::uint32_t>(at - cursor);
        out[count++] = &item;
    }
    return count;
}

bool RecordQueue::IndirectWithin(std::size_t count) const {
    const auto next = nextIndirect.load(std::memory_order_relaxed);
    return next != NoSubmission && next < popped.load(std::memory_order_relaxed) + count;
}

void RecordQueue::Skip(std::size_t count) {
    if (count == 0u) return;
    cursor += count;
    noteTaken(count);
    if (cursor != taken.size()) {
        frontSubmission.store(taken[cursor]->operation.submission, std::memory_order_relaxed);
    } else {
        std::lock_guard lock(mutex);
        takeWaitingLocked();
    }
}

bool EarlierWork::Holds(std::uint64_t awaited, std::chrono::steady_clock::time_point now) {
    if (awaited != awaiting) {
        awaiting = awaited;
        spent = std::chrono::microseconds{0};
        since.reset();
    }
    if (spent >= limit) return false;
    if (!since) {
        since = now;
        ++holds;
        return true;
    }
    spent += std::chrono::duration_cast<std::chrono::microseconds>(now - *since);
    since = now;
    if (spent < limit) return true;
    ++givenUp;
    return false;
}

void RecordQueue::syncExpectedLocked() {
    expectedSubmission.store(expected.empty() ? NoSubmission : expected.front(), std::memory_order_release);
}

void RecordQueue::noteTakenLocked(const Item& item) {
    if (item.operation.kind != OpKind::SubmissionEnd || expected.empty()) return;
    while (!expected.empty() && expected.front() <= item.operation.submission) expected.pop_front();
    syncExpectedLocked();
}

void RecordQueue::Expect(std::uint64_t submission) {
    std::lock_guard lock(mutex);
    expected.push_back(submission);
    syncExpectedLocked();
}

std::optional<std::uint64_t> RecordQueue::ExpectedSubmission() const {
    const auto submission = expectedSubmission.load(std::memory_order_acquire);
    if (submission == NoSubmission) return std::nullopt;
    return submission;
}

void RecordQueue::pushLocked(ItemPtr item) {
    if (!hasFront.load(std::memory_order_relaxed)) frontSubmission.store(item->operation.submission, std::memory_order_relaxed);
    if (takesArguments(*item)) {
        if (indirects.empty()) nextIndirect.store(counts.pushed, std::memory_order_relaxed);
        indirects.push_back(counts.pushed);
    }
    if (items.capacity() == 0u) items.reserve(Room);
    items.push_back(std::move(item));
    counts.pushed++;
    counts.deepest = std::max(counts.deepest, items.size() + left.load(std::memory_order_relaxed));
    hasFront.store(true, std::memory_order_release);
}

void RecordQueue::Push(ItemPtr item) {
    bool notify = false;
    {
        std::lock_guard lock(mutex);
        pushLocked(std::move(item));
        notify = popWaiters != 0u;
    }
    if (notify) ready.notify_one();
    Wake();
}

void RecordQueue::Push(std::vector<ItemPtr>& batch) {
    if (batch.empty()) return;
    bool notify = false;
    {
        std::lock_guard lock(mutex);
        for (auto& item : batch) pushLocked(std::move(item));
        notify = popWaiters != 0u;
    }
    batch.clear();
    if (notify) ready.notify_all();
    Wake();
}

std::optional<Item> RecordQueue::TryPop(Touches::Upcoming* upcoming) {
    auto* next = Next(upcoming);
    if (next == nullptr) return std::nullopt;
    std::optional<Item> item(std::move(*next));
    passed.clear();
    return item;
}

void RecordQueue::ForEachLeading(const std::function<bool(const Item&)>& visitor) const {
    if (!hasFront.load(std::memory_order_acquire)) return;
    const auto visits = [&](const ItemPtr& item) { return visitor(*item); };
    if (!std::all_of(taken.begin() + static_cast<std::ptrdiff_t>(cursor), taken.end(), visits)) return;
    std::lock_guard lock(mutex);
    static_cast<void>(std::ranges::all_of(items, visits));
}

bool RecordQueue::TryForEachLeading(const std::function<bool(const Item&)>& visitor) const {
    const auto visits = [&](const ItemPtr& item) { return visitor(*item); };
    if (!hasFront.load(std::memory_order_acquire) || !std::all_of(taken.begin() + static_cast<std::ptrdiff_t>(cursor), taken.end(), visits)) return true;
    std::unique_lock lock(mutex, std::try_to_lock);
    if (!lock.owns_lock()) return false;
    static_cast<void>(std::ranges::all_of(items, visits));
    return true;
}

template <typename Visit>
std::size_t RecordQueue::collectLeading(std::size_t skip, std::size_t limit, Visit&& visit) const {
    if (!hasFront.load(std::memory_order_acquire)) return 0u;
    std::size_t looked = 0;
    const auto look = [&](const std::vector<ItemPtr>& from, std::size_t start) {
        const auto first = std::min(skip, from.size() - start);
        skip -= first;
        for (auto at = start + first; at < from.size() && looked < limit; ++at, ++looked) visit(*from[at]);
    };
    look(taken, cursor);
    if (looked == limit) return looked;
    std::lock_guard lock(mutex);
    look(items, 0u);
    return looked;
}

std::size_t RecordQueue::CollectLeadingDraws(std::size_t skip, std::size_t limit, std::vector<std::shared_ptr<const Resolve::ResolvedDraw>>& out) const {
    return collectLeading(skip, limit, [&](const Item& item) {
        if (IsDraw(item.operation.kind) && item.resolved != nullptr && !item.ReplacesDraw()) out.push_back(item.resolved);
    });
}

std::size_t RecordQueue::CollectLeadingPipelineOps(std::size_t skip, std::size_t limit, std::vector<std::pair<bool, std::shared_ptr<const Resolve::ResolvedDraw>>>& out) const {
    return collectLeading(skip, limit, [&](const Item& item) {
        if (item.resolved == nullptr) return;
        if (IsDraw(item.operation.kind) && !item.ReplacesDraw()) out.emplace_back(false, item.resolved);
        else if (IsDispatch(item.operation.kind)) out.emplace_back(true, item.resolved);
    });
}

std::optional<Item> RecordQueue::Pop(std::chrono::milliseconds wait) {
    if (cursor == taken.size()) {
        std::unique_lock lock(mutex);
        if (items.empty() && !closed) {
            counts.waited++;
            ++popWaiters;
            ready.wait_for(lock, wait, [&] { return !items.empty() || closed; });
            --popWaiters;
        }
        takeWaitingLocked();
    }
    if (cursor == taken.size()) return std::nullopt;
    std::optional<Item> item(std::move(takeNext()));
    passed.clear();
    return item;
}

void RecordQueue::Close() {
    {
        std::lock_guard lock(mutex);
        closed = true;
    }
    ready.notify_all();
}

std::size_t RecordQueue::Size() const {
    std::lock_guard lock(mutex);
    return items.size() + left.load(std::memory_order_relaxed);
}

std::optional<std::uint64_t> RecordQueue::FrontSubmission() const {
    if (!hasFront.load(std::memory_order_acquire)) return std::nullopt;
    const auto submission = frontSubmission.load(std::memory_order_relaxed);
    if (!hasFront.load(std::memory_order_acquire)) return std::nullopt;
    return submission;
}

std::uint64_t RecordQueue::Popped() const {
    return popped.load(std::memory_order_acquire);
}

QueueCounts RecordQueue::Counts() const {
    std::lock_guard lock(mutex);
    auto now = counts;
    now.popped = popped.load(std::memory_order_acquire);
    return now;
}

RecordQueue& QueueFor(std::uint32_t queue) {
    struct Entry {
        std::uint32_t id = 0;
        RecordQueue items;
    };
    static constexpr std::size_t KnownQueues = 64u;
    static SrwMutex queuesMutex;
    static std::map<std::uint32_t, std::unique_ptr<Entry>> queues;
    static std::array<std::atomic<Entry*>, KnownQueues> known{};
    const auto first = static_cast<std::size_t>((queue * 0x9e3779b9u) >> 26u);
    for (std::size_t step = 0; step < KnownQueues; ++step) {
        auto* entry = known[(first + step) % KnownQueues].load(std::memory_order_acquire);
        if (entry == nullptr) break;
        if (entry->id == queue) return entry->items;
    }
    std::lock_guard lock(queuesMutex);
    auto& held = queues[queue];
    if (held == nullptr) {
        held = std::make_unique<Entry>();
        held->id = queue;
        for (std::size_t step = 0; step < KnownQueues; ++step) {
            auto& slot = known[(first + step) % KnownQueues];
            if (slot.load(std::memory_order_relaxed) != nullptr) continue;
            slot.store(held.get(), std::memory_order_release);
            break;
        }
    }
    return held->items;
}

bool OwnsLoop() {
    return RouteOn();
}

bool QueuesFlipsFirst() {
    return RouteOn();
}

bool ReleasesRecordedFlips() {
    static const bool on = [] {
        const char* const value = std::getenv("APS5_RECODE_RELEASE_RECORDED_FLIPS");
        return value == nullptr || std::strcmp(value, "0") != 0;
    }();
    return on && RouteOn();
}

}
