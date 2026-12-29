#include "prx/libSceAgcDriver/Unified/include/ConsumePublishes.hpp"
#include "prx/libSceAgcDriver/Unified/include/ConsumeTickets.hpp"
#include "prx/libSceAgcDriver/Unified/include/HelperCrew.hpp"
#include "prx/libSceAgcDriver/Unified/include/PageTable.hpp"
#include "prx/libSceAgcDriver/Unified/include/Waits.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <thread>
#include <utility>
#include <vector>

using namespace AgcDriver::Unified;

namespace {

int failures = 0;

void Expect(bool condition, const char* what) {
    if (condition) return;
    std::fprintf(stderr, "FAIL: %s\n", what);
    ++failures;
}

using Range = std::pair<std::uint64_t, std::uint64_t>;

constexpr std::uint64_t Base = 0x100000000ull;

Range pagesAt(std::uint64_t first, std::uint64_t count) {
    return {Base + first * PageBytes, Base + (first + count) * PageBytes};
}

template <typename TPublish>
class Publisher {
public:
    explicit Publisher(TPublish publish)
        : thread([this, publish] {
              {
                  ConsumePublishes::Scope scope;
                  publish(scope);
                  announced.store(true, std::memory_order_release);
                  while (!release.load(std::memory_order_acquire)) std::this_thread::yield();
                  queued.store(true, std::memory_order_release);
              }
          }) {
        while (!announced.load(std::memory_order_acquire)) std::this_thread::yield();
    }
    ~Publisher() {
        Release();
        thread.join();
    }
    void Release() { release.store(true, std::memory_order_release); }
    [[nodiscard]] bool Queued() const { return queued.load(std::memory_order_acquire); }

private:
    std::atomic<bool> announced{false};
    std::atomic<bool> release{false};
    std::atomic<bool> queued{false};
    std::thread thread;
};

template <typename TWait>
bool waitsForRelease(auto& publisher, TWait wait) {
    std::atomic<bool> passed{false};
    std::thread waiter([&] {
        wait();
        passed.store(true, std::memory_order_release);
    });
    const auto until = Waits::Now() + 5000000;
    while (Waits::Now() < until && !passed.load(std::memory_order_acquire)) std::this_thread::yield();
    const bool held = !passed.load(std::memory_order_acquire);
    publisher.Release();
    waiter.join();
    return held && publisher.Queued();
}

void testOnlyOverlappingRangesWait() {
    Expect(!ConsumePublishes::InFlight(), "nothing is in flight before a publish");
    const std::array<std::uint64_t, 4> taken{Base / PageBytes + 9u, Base / PageBytes + 4u, Base / PageBytes + 5u, Base / PageBytes + 20u};
    const std::array apart{pagesAt(0u, 4u), pagesAt(6u, 3u), pagesAt(10u, 10u), pagesAt(21u, 100u), Range{Base + 5u * PageBytes, Base + 5u * PageBytes}};
    Publisher publisher([&](ConsumePublishes::Scope& scope) { scope.AnnouncePages(taken); });
    Expect(ConsumePublishes::InFlight(), "a publish on another thread is in flight");
    ConsumePublishes::AwaitOver(apart);
    ConsumePublishes::AwaitOver({});
    Expect(!publisher.Queued(), "ranges beside the announced pages do not wait");
    const std::array across{pagesAt(0u, 1u), Range{Base + 6u * PageBytes - 1u, Base + 7u * PageBytes}};
    Expect(waitsForRelease(publisher, [&] { ConsumePublishes::AwaitOver(across); }), "a range over one byte of an announced page waits for the publish to end");
}

void testLaterAnnouncementsAdd() {
    const std::array<std::uint64_t, 1> first{Base / PageBytes};
    Publisher publisher([&](ConsumePublishes::Scope& scope) {
        scope.AnnouncePages(first);
        const std::array added{DirtyRange{Base + 8u * PageBytes + 0x10u, 0x20u}, DirtyRange{Base + 4u * PageBytes, 0u}};
        scope.Announce(added);
    });
    const std::array between{pagesAt(1u, 7u), pagesAt(9u, 1u)};
    ConsumePublishes::AwaitOver(between);
    Expect(!publisher.Queued(), "pages between two announcements do not wait");
    const std::array later{Range{Base + 8u * PageBytes + 0x800u, Base + 8u * PageBytes + 0x804u}};
    Expect(waitsForRelease(publisher, [&] { ConsumePublishes::AwaitOver(later); }), "a later announcement covers its whole page");
}

void testSpansCoverTheirPages() {
    const std::array spans{Range{Base + 2u * PageBytes + 0x10u, PageBytes}, Range{Base + 9u * PageBytes, 0u}, Range{Base + 6u * PageBytes, 1u}};
    Publisher publisher([&](ConsumePublishes::Scope& scope) { scope.AnnounceSpans(spans); });
    const std::array beside{pagesAt(0u, 2u), pagesAt(4u, 2u), pagesAt(7u, 20u)};
    ConsumePublishes::AwaitOver(beside);
    Expect(!publisher.Queued(), "pages beside announced spans do not wait");
    const std::array last{Range{Base + 4u * PageBytes - 1u, Base + 4u * PageBytes}};
    Expect(waitsForRelease(publisher, [&] { ConsumePublishes::AwaitOver(last); }), "a span given as address and size covers every page it touches");
}

void testFullWaits() {
    const std::array apart{pagesAt(100u, 1u)};
    {
        Publisher publisher([](ConsumePublishes::Scope& scope) { scope.AnnounceEverything(); });
        Expect(waitsForRelease(publisher, [&] { ConsumePublishes::AwaitOver(apart); }), "a publish of everything holds every range");
    }
    {
        Publisher publisher([](ConsumePublishes::Scope&) {});
        ConsumePublishes::AwaitOver(apart);
        Expect(!publisher.Queued(), "a publish that has taken nothing yet holds no range");
        Expect(waitsForRelease(publisher, [] { ConsumePublishes::Await(); }), "a wait without ranges takes every publish in flight");
    }
    ConsumePublishes::AwaitOver(apart);
    ConsumePublishes::Await();
    Expect(!ConsumePublishes::InFlight(), "nothing stays in flight after the publishes end");
}

void testOwnScopeDoesNotWait() {
    const std::array own{pagesAt(0u, 1u)};
    ConsumePublishes::Scope scope;
    scope.AnnounceEverything();
    Expect(!ConsumePublishes::InFlight(), "a thread's own publish is not in flight for it");
    ConsumePublishes::AwaitOver(own);
    ConsumePublishes::Await();
    const std::array<std::uint64_t, 1> taken{Base / PageBytes + 1u};
    Publisher publisher([&](ConsumePublishes::Scope& other) { other.AnnouncePages(taken); });
    Expect(ConsumePublishes::InFlight(), "another thread's publish is in flight beside the own one");
    ConsumePublishes::AwaitOver(own);
    Expect(!publisher.Queued(), "the own publish does not hold a range beside the other's pages");
}

void testMorePublishesThanSlots() {
    const std::array apart{pagesAt(100u, 1u)};
    std::vector<std::unique_ptr<ConsumePublishes::Scope>> own;
    for (unsigned index = 0; index < 16u; ++index) own.push_back(std::make_unique<ConsumePublishes::Scope>());
    Publisher publisher([](ConsumePublishes::Scope&) {});
    Expect(waitsForRelease(publisher, [&] { ConsumePublishes::AwaitOver(apart); }), "a publish without a slot holds every range");
    own.push_back(std::make_unique<ConsumePublishes::Scope>());
    ConsumePublishes::AwaitOver(apart);
    own.clear();
    Expect(!ConsumePublishes::InFlight(), "publishes without a slot end too");
}

void testCleanedPagesAreQueuedAfterTheWait() {
    constexpr std::size_t Pages = 64u;
    constexpr std::uint64_t Rounds = 60000u;
    std::array<std::atomic<std::uint64_t>, Pages> cleaned{};
    std::array<std::atomic<std::uint64_t>, Pages> queued{};
    std::atomic<unsigned> running{2u};
    const auto publish = [&](std::size_t half) {
        std::uint64_t seed = 0x9e3779b97f4a7c15ull * (half + 1u);
        for (std::uint64_t round = 1; round <= Rounds; ++round) {
            seed ^= seed << 13u;
            seed ^= seed >> 7u;
            seed ^= seed << 17u;
            std::array<std::uint64_t, 3> taken{};
            for (std::size_t index = 0; index < taken.size(); ++index) taken[index] = ((seed >> (index * 8u)) % (Pages / 2u)) * 2u + half;
            ConsumePublishes::Scope scope;
            std::array<std::uint64_t, 3> announced{};
            for (std::size_t index = 0; index < taken.size(); ++index) announced[index] = Base / PageBytes + taken[index];
            scope.AnnouncePages(announced);
            for (const auto page : taken) cleaned[page].store(round, std::memory_order_release);
            for (std::uint64_t pause = 0; pause < seed % 64u; ++pause) Waits::Pause();
            for (const auto page : taken) queued[page].store(round, std::memory_order_release);
        }
        running.fetch_sub(1u, std::memory_order_release);
    };
    std::thread even(publish, 0u);
    std::thread odd(publish, 1u);
    std::uint64_t missing = 0;
    std::uint64_t missingAll = 0;
    std::uint64_t checks = 0;
    for (std::size_t page = 0; running.load(std::memory_order_acquire) != 0u; page = (page + 7u) % Pages) {
        const auto before = cleaned[page].load(std::memory_order_acquire);
        const std::array range{pagesAt(page, 1u)};
        ConsumePublishes::AwaitOver(range);
        if (queued[page].load(std::memory_order_acquire) < before) ++missing;
        if (++checks % 64u != 0u) continue;
        const auto beforeAll = cleaned[page].load(std::memory_order_acquire);
        ConsumePublishes::Await();
        if (queued[page].load(std::memory_order_acquire) < beforeAll) ++missingAll;
    }
    even.join();
    odd.join();
    Expect(checks != 0u, "the consumer ran beside the publishers");
    Expect(missing == 0u, "a page seen clean is queued once the wait over its range returns");
    Expect(missingAll == 0u, "a page seen clean is queued once the wait over everything returns");
}

void testTicketsShareAConsume() {
    ConsumeTickets tickets;
    unsigned consumes = 0;
    const auto consume = [&] { ++consumes; };
    const auto first = tickets.Take();
    const auto second = tickets.Take();
    Expect(tickets.Cover(first, consume) && consumes == 1u, "the first submission consumes");
    Expect(!tickets.Cover(second, consume) && consumes == 1u, "a submission made before the consume started is covered by it");
    const auto third = tickets.Take();
    std::uint64_t during = 0;
    Expect(tickets.Cover(third, [&] {
        ++consumes;
        during = tickets.Take();
    }) && consumes == 2u, "a submission made after the consume needs its own");
    Expect(tickets.Cover(during, consume) && consumes == 3u, "a submission made while a consume runs is not covered by it");
}

void testCoveredSubmissionsSeeTheirWrites() {
    constexpr std::uint64_t Rounds = 100000u;
    constexpr std::size_t Lanes = 3u;
    ConsumeTickets tickets;
    std::array<std::atomic<std::uint64_t>, Lanes> written{};
    std::array<std::atomic<std::uint64_t>, Lanes> consumed{};
    std::atomic<std::uint64_t> stale{0};
    std::atomic<std::uint64_t> consumes{0};
    std::vector<std::thread> threads;
    for (std::size_t lane = 0; lane < Lanes; ++lane) {
        threads.emplace_back([&, lane] {
            for (std::uint64_t round = 1; round <= Rounds; ++round) {
                written[lane].store(round, std::memory_order_relaxed);
                const auto ticket = tickets.Take();
                static_cast<void>(tickets.Cover(ticket, [&] {
                    consumes.fetch_add(1u, std::memory_order_relaxed);
                    for (std::size_t index = 0; index < Lanes; ++index) consumed[index].store(written[index].load(std::memory_order_relaxed), std::memory_order_relaxed);
                }));
                if (consumed[lane].load(std::memory_order_relaxed) < round) stale.fetch_add(1u, std::memory_order_relaxed);
            }
        });
    }
    for (auto& thread : threads) thread.join();
    Expect(stale.load() == 0u, "a covered submission's writes were consumed before it goes on");
    Expect(consumes.load() <= Rounds * Lanes, "no submission consumes twice");
}

void testAheadCoversWaitingSubmissions() {
    constexpr std::uint64_t Rounds = 30000u;
    ConsumeTickets tickets;
    std::atomic<std::uint64_t> written{0};
    std::atomic<std::uint64_t> consumed{0};
    const auto consume = [&] { consumed.store(written.load(std::memory_order_acquire), std::memory_order_release); };
    std::uint64_t stale = 0;
    std::uint64_t late = 0;
    {
        ConsumeAhead ahead([&](std::uint64_t ticket) { static_cast<void>(tickets.Cover(ticket, consume)); }, nullptr);
        for (std::uint64_t round = 1; round <= Rounds; ++round) {
            written.store(round, std::memory_order_release);
            const auto ticket = tickets.Take();
            ahead.Want(ticket);
            if (round % 3u == 0u) static_cast<void>(tickets.Cover(ticket, consume));
            const auto limit = std::chrono::steady_clock::now() + std::chrono::seconds(5);
            while (tickets.Covered() < ticket && std::chrono::steady_clock::now() < limit) std::this_thread::yield();
            if (tickets.Covered() < ticket) {
                ++late;
                break;
            }
            if (consumed.load(std::memory_order_acquire) < round) ++stale;
        }
    }
    Expect(late == 0u, "the helper wakes for every submission that waits");
    Expect(stale == 0u, "a consume made ahead sees what was written before the submission");
}

void testFramesEndWithTheirConsume() {
    ConsumeTickets tickets;
    std::vector<std::size_t> ended;
    bool consumedFirst = true;
    bool consumed = false;
    const auto consume = [&] { consumed = true; };
    const auto endFrames = [&](std::size_t frames) {
        consumedFirst = consumedFirst && std::exchange(consumed, false);
        ended.push_back(frames);
    };
    static_cast<void>(tickets.Take());
    const auto last = tickets.Take(true);
    const auto next = tickets.Take();
    Expect(tickets.Cover(last, consume, endFrames) && ended == std::vector<std::size_t>{1u}, "the consume of a frame's last submission ends the frame");
    Expect(!tickets.Cover(next, consume, endFrames) && ended.size() == 1u, "a covered submission ends no frame again");
    const auto third = tickets.Take(true);
    std::uint64_t during = 0;
    Expect(tickets.Cover(third, [&] {
        consume();
        during = tickets.Take(true);
    }, endFrames) && ended.back() == 1u, "a frame that ends while a consume runs is not ended by it");
    Expect(tickets.Cover(during, consume, endFrames) && ended.back() == 1u, "it ends with the next one");
    static_cast<void>(tickets.Take(true));
    static_cast<void>(tickets.Take(true));
    Expect(tickets.Cover(tickets.Take(), consume, endFrames) && ended.back() == 2u, "one consume can end several frames");
    Expect(consumedFirst, "a frame ends after the memory of its last submission was collected");
}

void testWorkWaitsForItsTicket() {
    HeldForTickets<int> held;
    std::vector<int> given;
    const auto give = [&](int item) { given.push_back(item); };
    Expect(!held.Early(0u), "work without a ticket never waits");
    Expect(held.Early(2u), "work waits for a ticket nobody covered");
    held.Hold(2u, 20);
    held.Hold(1u, 10);
    held.Hold(3u, 30);
    held.Hold(2u, 21);
    Expect(held.Cover(2u, give) == 3u && given == std::vector<int>{20, 10, 21}, "covered work goes on in the order it came");
    Expect(!held.Early(2u) && held.Early(3u), "a covered ticket holds nothing back");
    Expect(held.Cover(1u, give) == 0u && !held.Early(2u), "an older ticket changes nothing");
    Expect(held.Cover(9u, give) == 1u && given.back() == 30, "the rest follows its own ticket");
}

void testAwaitedMemoryIsCollected() {
    constexpr std::uint64_t Rounds = 20000u;
    ConsumeTickets tickets;
    std::atomic<std::uint64_t> written{0};
    std::atomic<std::uint64_t> collected{0};
    std::uint64_t stale = 0;
    ConsumeAhead ahead([&](std::uint64_t ticket) { static_cast<void>(tickets.Cover(ticket, [&] { collected.store(written.load(std::memory_order_acquire), std::memory_order_release); })); }, nullptr);
    for (std::uint64_t round = 1; round <= Rounds; ++round) {
        written.store(round, std::memory_order_release);
        const auto ticket = tickets.Take();
        ahead.Want(ticket);
        tickets.Await(ticket);
        if (collected.load(std::memory_order_acquire) < round) ++stale;
        if (round % 1000u == 0u) std::this_thread::sleep_for(std::chrono::microseconds(50));
    }
    Expect(stale == 0u, "whoever waited for a ticket sees the memory collected");
}

void testCrewDoesEveryPartOnce() {
    constexpr std::size_t Most = 40u;
    HelperCrew crew(3u);
    std::atomic<std::uint64_t> wrong{0};
    const auto rounds = [&](std::size_t count) {
        for (std::size_t round = 0; round < count; ++round) {
            std::array<std::atomic<std::uint32_t>, Most> done{};
            const auto parts = round % (Most + 1u);
            crew.Run(parts, [&](std::size_t part) { done[part].fetch_add(1u, std::memory_order_relaxed); });
            for (std::size_t part = 0; part < Most; ++part) {
                if (done[part].load(std::memory_order_relaxed) != (part < parts ? 1u : 0u)) wrong.fetch_add(1u, std::memory_order_relaxed);
            }
        }
    };
    rounds(5000u);
    std::thread other([&] { rounds(3000u); });
    rounds(3000u);
    other.join();
    Expect(wrong.load() == 0u, "a crew does every part once and returns when all are done");
}

void testOneWaitCoversASubmission() {
    const ConsumePublishes::Cover first{1001u, 7u};
    Expect(!ConsumePublishes::Covered(first), "a submission is not covered before its first wait");
    ConsumePublishes::NoteCovered(first);
    Expect(ConsumePublishes::Covered(first), "a wait covers the later operations of its submission");
    Expect(!ConsumePublishes::Covered({1001u, 8u}), "a raised floor needs its own wait");
    Expect(!ConsumePublishes::Covered({1002u, 7u}), "another submission needs its own wait");
    bool elsewhere = true;
    std::thread([&] { elsewhere = ConsumePublishes::Covered(first); }).join();
    Expect(!elsewhere, "a wait covers only the thread that waited");
    ConsumePublishes::NoteCovered({1002u, 7u});
    Expect(ConsumePublishes::Covered(first) && ConsumePublishes::Covered({1002u, 7u}), "interleaved submissions keep their waits");
    ConsumePublishes::NoteCovered({1001u + 64u, 7u});
    Expect(!ConsumePublishes::Covered(first), "a submission that lost its slot waits again");
    ConsumePublishes::NoteCovered({0u, 7u});
    Expect(!ConsumePublishes::Covered({0u, 7u}), "an operation outside a submission always waits");
}

void testCoveredOperationsSeeTheirSubmission() {
    constexpr std::size_t Queues = 2u;
    constexpr std::size_t Pages = 8u;
    constexpr std::uint64_t Rounds = 20000u;
    constexpr std::uint64_t Operations = 6u;
    struct Page {
        std::atomic<std::uint64_t> written{0};
        std::atomic<std::uint64_t> mirrored{0};
        std::atomic<bool> dirty{false};
    };
    std::array<std::array<Page, Pages>, Queues> memory;
    std::array<std::atomic<std::uint64_t>, Queues> ready{};
    std::array<std::atomic<std::uint64_t>, Queues> recorded{};
    ConsumeTickets tickets;
    std::atomic<bool> stop{false};
    const auto take = [&](Page& page, std::uint64_t pause) {
        if (!page.dirty.exchange(false, std::memory_order_acq_rel)) return;
        const auto value = page.written.load(std::memory_order_acquire);
        for (std::uint64_t spin = 0; spin < pause; ++spin) Waits::Pause();
        for (auto seen = page.mirrored.load(std::memory_order_relaxed); seen < value && !page.mirrored.compare_exchange_weak(seen, value, std::memory_order_release, std::memory_order_relaxed);) {
        }
    };
    std::vector<std::thread> threads;
    for (std::size_t queue = 0; queue < Queues; ++queue) {
        threads.emplace_back([&, queue] {
            for (std::uint64_t round = 1; round <= Rounds; ++round) {
                while (recorded[queue].load(std::memory_order_acquire) + 2u < round) std::this_thread::yield();
                for (auto& page : memory[queue]) {
                    page.written.store(round, std::memory_order_release);
                    page.dirty.store(true, std::memory_order_release);
                }
                static_cast<void>(tickets.Cover(tickets.Take(), [&] {
                    ConsumePublishes::Scope scope;
                    scope.AnnounceEverything();
                    for (auto& pages : memory) {
                        for (auto& page : pages) take(page, 0u);
                    }
                }));
                ready[queue].store(round, std::memory_order_release);
            }
        });
    }
    std::thread ahead([&] {
        std::uint64_t seed = 0x9e3779b97f4a7c15ull;
        while (!stop.load(std::memory_order_acquire)) {
            seed ^= seed << 13u;
            seed ^= seed >> 7u;
            seed ^= seed << 17u;
            const auto queue = seed % Queues;
            const auto page = (seed >> 8u) % Pages;
            ConsumePublishes::Scope scope;
            const std::array<std::uint64_t, 1> taken{Base / PageBytes + queue * Pages + page};
            scope.AnnouncePages(taken);
            take(memory[queue][page], (seed >> 16u) % 256u);
        }
    });
    std::uint64_t stale = 0;
    std::uint64_t skipped = 0;
    for (std::uint64_t round = 1; round <= Rounds; ++round) {
        for (std::size_t queue = 0; queue < Queues; ++queue) {
            while (ready[queue].load(std::memory_order_acquire) < round) std::this_thread::yield();
        }
        for (std::uint64_t operation = 0; operation < Operations * Queues; ++operation) {
            const auto queue = operation % Queues;
            const ConsumePublishes::Cover cover{0x10000u + round * Queues + queue, 1u};
            if (ConsumePublishes::Covered(cover)) {
                ++skipped;
            } else {
                ConsumePublishes::Await();
                ConsumePublishes::NoteCovered(cover);
            }
            for (const auto& page : memory[queue]) {
                if (page.mirrored.load(std::memory_order_acquire) < round) ++stale;
            }
        }
        for (auto& done : recorded) done.store(round, std::memory_order_release);
    }
    for (auto& thread : threads) thread.join();
    stop.store(true, std::memory_order_release);
    ahead.join();
    Expect(stale == 0u, "an operation covered by its submission's first wait sees everything written before the submission");
    Expect(skipped == Rounds * Queues * (Operations - 1u), "each submission waits once");
}

struct Notice {
    const PageTable* table = nullptr;
    std::vector<std::uint64_t> pages;
    unsigned calls = 0;
    bool allDirty = true;
};

void testPageTableAnnouncesBeforeItCleans() {
    PageTable table;
    constexpr std::uint64_t Pages = 8u;
    table.Reserve(Base, Pages * PageBytes);
    static_cast<void>(table.MakeResident(Base, Pages * PageBytes));
    Notice notice{&table, {}, 0u, true};
    const TakeNotice taking{&notice, [](void* context, std::span<const std::uint64_t> pages) {
                                auto& seen = *static_cast<Notice*>(context);
                                ++seen.calls;
                                seen.pages.assign(pages.begin(), pages.end());
                                for (const auto page : pages) seen.allDirty = seen.allDirty && seen.table->StateOf(page * PageBytes) == PageState::CpuDirty;
                            }};
    const auto first = Base / PageBytes;
    std::vector<ProtectionChange> changes;
    static_cast<void>(table.ConsumeDirty(changes, {}, taking));
    Expect(notice.calls == 1u && notice.pages.size() == Pages && notice.allDirty, "every dirty page is announced while it is still dirty");
    static_cast<void>(table.ConsumeDirty(changes, {}, taking));
    Expect(notice.calls == 1u, "a consume that takes nothing announces nothing");
    table.AdvanceFrame();
    for (unsigned step = 0; step < PageTable::BusyAfterWrites; ++step) {
        table.AdvanceFrame();
        Expect(table.HandleWrite(Base, changes), "a write reaches the page that turns busy");
        static_cast<void>(table.ConsumeDirty(changes, {}, taking));
    }
    Expect(table.HasBusyIn(Base, PageBytes), "the page written every frame is busy");
    table.AdvanceFrame();
    const PageTable::WriteCheck changed = [](std::uint64_t, bool) { return true; };
    static_cast<void>(table.ConsumeDirty(changes, changed, taking));
    Expect(notice.pages == std::vector<std::uint64_t>{first}, "a frame's first consume announces the busy pages it hashes");
    Expect(table.HandleWrite(Base + 3u * PageBytes, changes), "a write reaches a second page");
    const auto ranges = table.ConsumeDirty(changes, changed, taking);
    if (table.BusyHashDue()) {
        Expect(notice.pages.size() == 2u, "a consume that hashes busy pages announces them");
    } else {
        Expect(notice.pages == std::vector<std::uint64_t>{first + 3u}, "a busy page left for the next frame is not announced");
        Expect(ranges == std::vector<DirtyRange>{{Base + 3u * PageBytes, PageBytes}}, "a busy page left for the next frame is not returned");
    }
}

}

int main() {
    Waits::SetEnabled(true);
    testOnlyOverlappingRangesWait();
    testLaterAnnouncementsAdd();
    testSpansCoverTheirPages();
    testFullWaits();
    testOwnScopeDoesNotWait();
    testMorePublishesThanSlots();
    testCleanedPagesAreQueuedAfterTheWait();
    testTicketsShareAConsume();
    testCoveredSubmissionsSeeTheirWrites();
    testAheadCoversWaitingSubmissions();
    testFramesEndWithTheirConsume();
    testWorkWaitsForItsTicket();
    testAwaitedMemoryIsCollected();
    testCrewDoesEveryPartOnce();
    testOneWaitCoversASubmission();
    testCoveredOperationsSeeTheirSubmission();
    testPageTableAnnouncesBeforeItCleans();
    if (failures != 0) return 1;
    std::printf("agc_unified_consume_publishes_tests passed\n");
    return 0;
}
