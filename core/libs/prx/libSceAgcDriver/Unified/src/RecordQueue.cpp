#include "prx/libSceAgcDriver/Unified/include/RecordQueue.hpp"
#include "prx/libSceAgcDriver/Unified/include/RecordAhead.hpp"
#include "prx/libSceAgcDriver/Unified/include/RouteDefaults.hpp"
#include "prx/libSceAgcDriver/Unified/include/Waits.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdlib>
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

constexpr std::size_t ItemAhead = 5;
constexpr std::size_t DrawAhead = 3;
constexpr std::size_t ListAhead = 1;

[[nodiscard]] bool takesArguments(const Item& item) { return item.parameters.has_value() && item.parameters->indirect.has_value(); }

WakeSignal& wakeSignal() {
    static auto& signal = *new WakeSignal();
    return signal;
}

bool takesAllWaiting() {
    static const bool all = [] {
        const char* value = std::getenv("APS5_RECODE_QUEUE_CHUNKS");
        return value == nullptr || std::string_view(value) != "0";
    }();
    return all;
}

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
        passed.push_back(std::move(taken));
        taken = std::deque<Item>{};
        cursor = 0u;
    }
    if (takesAllWaiting()) {
        taken.swap(items);
    } else if (!items.empty()) {
        taken.push_back(std::move(items.front()));
        items.pop_front();
    }
    left.store(taken.size(), std::memory_order_relaxed);
    if (taken.empty()) {
        hasFront.store(false, std::memory_order_release);
    } else {
        frontSubmission.store(taken.front().operation.submission, std::memory_order_relaxed);
        hasFront.store(true, std::memory_order_release);
    }
}

void RecordQueue::noteTaken(std::size_t count) {
    left.store(taken.size() - cursor, std::memory_order_relaxed);
    const auto total = popped.load(std::memory_order_relaxed) + count;
    popped.store(total, std::memory_order_release);
    if (ahead != nullptr) ahead->NotePopped(total);
}

Item& RecordQueue::takeNext() {
    auto& item = taken[cursor++];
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
        frontSubmission.store(taken[cursor].operation.submission, std::memory_order_relaxed);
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
    if (taken.size() > from + ItemAhead) upcoming.item = &taken[from + ItemAhead];
    if (taken.size() > from + DrawAhead) upcoming.draw = taken[from + DrawAhead].resolved.get();
    if (taken.size() > from + ListAhead) upcoming.listed = taken[from + ListAhead].resolved.get();
}

std::size_t RecordQueue::Following(const Item& first, std::span<const Item*> out, bool crosses) const {
    std::size_t count = 0;
    for (auto at = cursor; at < taken.size() && count < out.size(); ++at, ++count) {
        const auto& item = taken[at];
        const auto& operation = item.operation;
        if (item.pack == nullptr || (!crosses && (item.pack != first.pack || item.packDraw != first.packDraw + count + 1u))) break;
        if (operation.kind != OpKind::Draw || operation.predicated || operation.submission != first.operation.submission) break;
        if (item.offsetRefusal != nullptr || !item.guards.empty() || item.ReplacesDraw() || item.resolved == nullptr || !item.parameters.has_value() || item.parameters->indirect.has_value()) break;
        out[count] = &item;
    }
    return count;
}

bool RecordQueue::IndirectWithin(std::size_t count) const {
    static const bool always = [] {
        const char* value = std::getenv("APS5_RECODE_INDIRECT_POSITIONS");
        return value != nullptr && std::string_view(value) == "0";
    }();
    const auto next = nextIndirect.load(std::memory_order_relaxed);
    return always || (next != NoSubmission && next < popped.load(std::memory_order_relaxed) + count);
}

void RecordQueue::Skip(std::size_t count) {
    if (count == 0u) return;
    cursor += count;
    noteTaken(count);
    if (cursor != taken.size()) {
        frontSubmission.store(taken[cursor].operation.submission, std::memory_order_relaxed);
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

void RecordQueue::feedAheadLocked(const Item& item) {
    const auto kind = item.operation.kind;
    if (kind == OpKind::RenderingWait || (kind == OpKind::Wait && !RecordAhead::PassesWaits())) ahead->Push({nullptr, counts.pushed, item.operation.submission, true});
    else if (item.resolved != nullptr && !item.prepared && !item.ReplacesDraw() && (IsDraw(kind) || IsDispatch(kind))) ahead->Push({item.resolved, counts.pushed, item.operation.submission, false});
}

void RecordQueue::HoldAhead(bool hold) {
    if (ahead != nullptr) ahead->Hold(hold);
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

void RecordQueue::Push(Item item) {
    bool notify = false;
    {
        std::lock_guard lock(mutex);
        if (ahead != nullptr) feedAheadLocked(item);
        if (!hasFront.load(std::memory_order_relaxed)) frontSubmission.store(item.operation.submission, std::memory_order_relaxed);
        if (takesArguments(item)) {
            if (indirects.empty()) nextIndirect.store(counts.pushed, std::memory_order_relaxed);
            indirects.push_back(counts.pushed);
        }
        items.push_back(std::move(item));
        counts.pushed++;
        counts.deepest = std::max(counts.deepest, items.size() + left.load(std::memory_order_relaxed));
        hasFront.store(true, std::memory_order_release);
        notify = popWaiters != 0u;
    }
    if (notify) ready.notify_one();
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
    if (!std::all_of(taken.begin() + static_cast<std::ptrdiff_t>(cursor), taken.end(), visitor)) return;
    std::lock_guard lock(mutex);
    static_cast<void>(std::ranges::all_of(items, visitor));
}

bool RecordQueue::TryForEachLeading(const std::function<bool(const Item&)>& visitor) const {
    if (!hasFront.load(std::memory_order_acquire) || !std::all_of(taken.begin() + static_cast<std::ptrdiff_t>(cursor), taken.end(), visitor)) return true;
    std::unique_lock lock(mutex, std::try_to_lock);
    if (!lock.owns_lock()) return false;
    static_cast<void>(std::ranges::all_of(items, visitor));
    return true;
}

template <typename Visit>
std::size_t RecordQueue::collectLeading(std::size_t skip, std::size_t limit, Visit&& visit) const {
    if (!hasFront.load(std::memory_order_acquire)) return 0u;
    std::size_t looked = 0;
    const auto look = [&](const std::deque<Item>& from, std::size_t start) {
        const auto first = std::min(skip, from.size() - start);
        skip -= first;
        for (auto at = start + first; at < from.size() && looked < limit; ++at, ++looked) visit(from[at]);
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
        held->items.FeedAhead(RecordAhead::Attach());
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
    static const bool owns = [] {
        const char* value = std::getenv("APS5_RECODE_OWN_LOOP");
        if (value != nullptr) return std::string_view(value) != "0";
        const char* route = RouteValue("APS5_RECODE_DRAW");
        return route != nullptr && std::string_view(route) == "record";
    }();
    return owns;
}

bool QueuesFlipsFirst() {
    static const bool queues = [] {
        const char* value = std::getenv("APS5_RECODE_QUEUE_FLIPS_FIRST");
        return value != nullptr ? std::string_view(value) != "0" : OwnsLoop();
    }();
    return queues;
}

}
