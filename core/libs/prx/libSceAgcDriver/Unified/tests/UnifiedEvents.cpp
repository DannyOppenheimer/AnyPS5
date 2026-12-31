#include "prx/libSceAgcDriver/Unified/include/Events.hpp"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <random>
#include <thread>
#include <vector>

using namespace AgcDriver::Unified::Events;

namespace {

int failures = 0;

void Expect(bool condition, const char* what) {
    if (condition) return;
    std::fprintf(stderr, "FAIL: %s\n", what);
    ++failures;
}

constexpr std::uint64_t Base = 0x200000000ull;

void testWriteMovesItsBucketOnly() {
    ChangeLog log;
    const auto stamp = log.Serial();
    log.Note(Base + 0x100, 0x10);
    Expect(log.ChangedSince(Base, BucketBytes, stamp), "a write is seen over its own bucket");
    Expect(!log.ChangedSince(Base + BucketBytes, BucketBytes, stamp), "a neighbouring bucket in the same region is unchanged");
    Expect(!log.ChangedSince(Base + RegionBytes, BucketBytes, stamp), "another region is skipped as unchanged");
    Expect(!log.ChangedSince(Base, BucketBytes, log.Serial()), "a stamp taken after the write sees no change");
    Expect(log.Counts().regionSkips >= 1, "a quiet region is answered from its region epoch");
}

void testWriteSpanningBuckets() {
    ChangeLog log;
    const auto stamp = log.Serial();
    log.Note(Base + BucketBytes - 4, 8);
    Expect(log.ChangedSince(Base + BucketBytes, 4, stamp), "a write crossing into the next bucket moves it too");
    Expect(log.ChangedSince(Base + BucketBytes - 8, 4, stamp), "and the bucket it starts in");
}

void testOwnerRule() {
    ChangeLog log;
    const std::uintptr_t image = 0x1234;
    const std::uintptr_t other = 0x5678;
    const auto stamp = log.Serial();
    log.Note(Base, 0x1000, image);
    Expect(!log.ChangedSince(Base, 0x1000, stamp, image), "an owner's own writes do not invalidate it");
    Expect(log.ChangedSince(Base, 0x1000, stamp), "a reader without an owner sees the write");
    Expect(log.ChangedSince(Base, 0x1000, stamp, other), "another owner sees the write");
    log.Note(Base, 0x1000, other);
    log.Note(Base, 0x1000, image);
    Expect(log.ChangedSince(Base, 0x1000, stamp, image), "a foreign write between the owner's writes is not hidden by the owner rule");
    const auto later = log.Serial();
    log.Note(Base, 0x1000, image);
    Expect(!log.ChangedSince(Base, 0x1000, later, image), "after the foreign write is older than the stamp, the owner is exempt again");
    log.Note(Base, 0x1000);
    Expect(log.ChangedSince(Base, 0x1000, later, image), "a CPU write is never exempt for an image");
}

void testPlacesFarApartAreToldApart() {
    ChangeLog log;
    const auto stamp = log.Serial();
    std::vector<std::uint32_t> regions;
    ChangeLog::AppendRegions(Base, 0x10, regions);
    for (const auto distance : {WindowBytes, WidestLook, WidestLook * 3u, WidestLook * 31u}) {
        static_cast<void>(log.Note(Base + distance, 0x10));
        Expect(log.ChangedSince(Base + distance, 0x10, stamp), "the written address itself is changed");
        Expect(!log.ChangedSince(Base, RegionBytes, stamp) && !log.RegionsChangedSince(regions, stamp), "a write at a distance that once shared the bucket is no change here");
        Expect(!log.ChangedSince(Base + distance + BucketBytes, 0x10, stamp), "another bucket of the written region is unchanged");
    }
    Expect(log.ChangedSince(Base + WindowBytes - BucketBytes, BucketBytes * 2u, stamp), "a range over the edge of a window sees a write behind the edge");
    static_cast<void>(log.Note(Base + 3u * WindowBytes - BucketBytes, 40u * BucketBytes, 0x40));
    Expect(log.ChangedSince(Base + 3u * WindowBytes - 4u, 4, stamp) && log.ChangedSince(Base + 3u * WindowBytes + 38u * BucketBytes, 4, stamp) && !log.ChangedSince(Base + 3u * WindowBytes + 39u * BucketBytes, 4, stamp), "a write over the edge of a window counts on both sides and ends where it ends");
    Expect(log.ChangedSince(Base, WidestLook + BucketBytes, stamp) && !log.ChangedSince(Base, WidestLook + BucketBytes, log.Serial()), "a very wide range is changed whenever anything moved");
    const auto later = log.Serial();
    static_cast<void>(log.Note(0x1000, WidestLook * 2u));
    Expect(log.ChangedSince(Base, 4, later) && log.ChangedSincePrecise(Base, 4, later, 0u) && log.RegionsChangedSince(regions, later), "a very wide write counts everywhere");
    Expect(!log.ChangedSincePrecise(Base + WidestLook * 5u, 4, later, 0u), "and the list of notes still knows where it ended");
}

void testMoreWindowsThanPlaces() {
    ChangeLog log;
    constexpr std::uint64_t Far = 0x200000000000ull;
    constexpr std::uint64_t Used = WindowCount + 40u;
    bool good = true;
    for (std::uint64_t window = 0; window < Used; ++window) {
        const auto stamp = log.Serial();
        const auto address = Far + window * WindowBytes + (window % 7u) * BucketBytes;
        static_cast<void>(log.Note(address, 0x100, 0x40));
        good = good && log.ChangedSince(address, 0x100, stamp) && !log.ChangedSince(address, 0x100, stamp, 0x40) && !log.ChangedSince(address, 0x100, log.Serial());
    }
    Expect(good, "windows that no longer get marks of their own share marks and lose no write");
    Expect(log.Counts().windows <= WindowCount, "the number of windows is bounded");
}

void testLargeWritesStampBlocks() {
    ChangeLog log;
    const auto blockBytes = BucketBytes * BucketsPerBlock;
    const auto start = Base + blockBytes - BucketBytes;
    const auto stamp = log.Serial();
    log.Note(start, blockBytes * 3 + BucketBytes * 2, 0x40);
    Expect(log.ChangedSince(start, 4, stamp), "the leading partial bucket of a large write is changed");
    Expect(log.ChangedSince(Base + blockBytes * 2 + 0x100, 4, stamp), "a bucket inside a whole block of a large write is changed");
    Expect(log.ChangedSince(Base + blockBytes * 4, 4, stamp), "the trailing partial bucket of a large write is changed");
    Expect(!log.ChangedSince(Base + blockBytes * 4 + BucketBytes, 4, stamp), "the bucket after a large write is unchanged");
    Expect(!log.ChangedSince(Base, 4, stamp), "a bucket before a large write in its first block is unchanged");
    Expect(!log.ChangedSince(Base + blockBytes * 2, BucketBytes, stamp, 0x40), "the owner of a block write is exempt");
    Expect(log.ChangedOwner(Base + blockBytes * 2, BucketBytes, stamp) == 0x40, "a block write reports its owner");
    log.Note(Base + blockBytes * 2 + 0x100, 4, 0x80);
    log.Note(Base + blockBytes * 2, blockBytes, 0x40);
    Expect(log.ChangedSince(Base + blockBytes * 2, BucketBytes, stamp, 0x40), "a foreign bucket write under an owner's block write is not hidden");
    const auto later = log.Serial();
    log.Note(Base + blockBytes * 2, blockBytes, 0x40);
    Expect(!log.ChangedSince(Base + blockBytes * 2, blockBytes, later, 0x40), "an owner's later block write over an old foreign bucket write is exempt");
    Expect(log.ChangedSince(Base + blockBytes * 2, blockBytes, later), "a reader without an owner sees the later block write");
    log.Note(Base + blockBytes * 2 + BucketBytes * 3, 4);
    Expect(log.ChangedSince(Base + blockBytes * 2, blockBytes, later, 0x40), "a CPU bucket write inside an owner's block is seen");
    Expect(log.ChangedOwner(Base + blockBytes * 2 + BucketBytes * 3, 4, later) == 0, "the later bucket write's owner is reported over the block's");
}

void testConcurrentWritersAndReaders() {
    ChangeLog log;
    const auto stamp = log.Serial();
    std::atomic<bool> stop{false};
    std::atomic<std::uint64_t> answers{0};
    std::atomic<std::uint64_t> noted{0};
    const auto patience = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    std::vector<std::thread> writers;
    for (int writer = 0; writer < 4; ++writer) {
        writers.emplace_back([&, writer] {
            std::uint64_t round = 0;
            for (; round < 20000u || (answers.load() == 0u && std::chrono::steady_clock::now() < patience); ++round) log.Note(Base + static_cast<std::uint64_t>(writer) * BucketBytes, 0x100, static_cast<std::uintptr_t>(writer + 1));
            noted.fetch_add(round);
        });
    }
    std::thread reader([&] {
        while (!stop.load()) {
            static_cast<void>(log.ChangedSince(Base, BucketBytes * 4, stamp));
            answers.fetch_add(1);
        }
    });
    for (auto& writer : writers) writer.join();
    stop.store(true);
    reader.join();
    Expect(log.Serial() == stamp + noted.load(), "every note takes one serial");
    Expect(log.ChangedSince(Base, BucketBytes * 4, stamp), "all writes are visible after the writers finish");
    Expect(answers.load() > 0, "a reader runs beside the writers without blocking");
    Expect(!log.ChangedSince(Base, BucketBytes * 4, log.Serial()), "a stamp after the last write sees no change");
}

}

void testChangesWithoutAnOwnerAreToldApart() {
    ChangeLog log;
    const std::uintptr_t record = 0x1001;
    const auto start = log.Serial();
    static_cast<void>(log.Note(0x70000000, 0x2000, record));
    Expect(log.ChangedSince(0x70000000, 0x1000, start) && !log.ChangedWithoutOwnerSince(0x70000000, 0x2000, start), "a note with an owner is not a change without one");
    const auto owned = log.Serial();
    static_cast<void>(log.Note(0x70001000, 0x10));
    Expect(log.ChangedWithoutOwnerSince(0x70000000, 0x2000, owned) && !log.ChangedWithoutOwnerSince(0x70100000, 0x1000, start), "a note without an owner is found in its bucket only");
    const auto plain = log.Serial();
    static_cast<void>(log.Note(0x70000000, 0x2000, record));
    Expect(!log.ChangedWithoutOwnerSince(0x70000000, 0x2000, plain) && log.ChangedWithoutOwnerSince(0x70000000, 0x2000, owned), "a later owned note does not hide or renew the change without an owner");
    static_cast<void>(log.Note(0x71000000, 32 * BucketBytes));
    Expect(log.ChangedWithoutOwnerSince(0x71000000 + 20 * BucketBytes, 0x100, plain), "a wide note without an owner is found through its block");
}

void testWritesFoundLateAreToldApart() {
    ChangeLog log;
    const std::uint64_t base = 0x72000000;
    const auto start = log.Serial();
    static_cast<void>(log.NoteCpuFound(base, 0x2000, "found"));
    Expect(log.ChangedSince(base, 0x100, start) && log.ChangedByCpuSince(base, 0x100, start), "a write that is found late is a change by the CPU");
    Expect(!log.StoredSince(base, 0x100, start), "a write that is found late is no new store");
    static_cast<void>(log.NoteCpuFound(base, 32 * BucketBytes, "found"));
    Expect(!log.StoredSince(base, 32 * BucketBytes, start), "a wide one isn't either");
    const auto found = log.Serial();
    static_cast<void>(log.Note(base + 0x1000, 8, 0x1001));
    Expect(log.StoredSince(base + 0x1800, 0x100, found) && !log.StoredSince(base, 0x1000, found) && !log.StoredSince(base + 0x2000, 0x1000, found), "a store counts on its page only");
    const auto stored = log.Serial();
    static_cast<void>(log.NoteCpuFound(base, 0x2000, "found"));
    Expect(log.StoredSince(base + 0x1000, 0x100, found) && !log.StoredSince(base, 0x2000, stored), "a later find doesn't hide or renew a store");
    static_cast<void>(log.NoteCpu(base + 40 * BucketBytes, 64, "landed"));
    Expect(log.StoredSince(base + 40 * BucketBytes, 64, stored), "a landed copy counts as a store");
    static_cast<void>(log.Note(base + 64 * BucketBytes, 32 * BucketBytes));
    Expect(log.StoredSince(base + 80 * BucketBytes, 0x100, stored), "a wide store is found through its block");
    Expect(!log.StoredSince(base, 0, 0) && !log.StoredSince(base, 0x100, log.Serial()), "no bytes and no time hold no store");
}

void testStoredPagesAnswerLikeAllNotes() {
    struct Kept {
        std::uint64_t begin = 0;
        std::uint64_t end = 0;
        std::uint64_t epoch = 0;
    };
    constexpr std::uint64_t PageBytes = 4096;
    constexpr int Rounds = 40000;
    std::mt19937 random(75u);
    auto log = std::make_unique<ChangeLog>();
    std::vector<Kept> stores;
    std::size_t storedAnswers = 0;
    std::size_t asked = 0;
    bool good = true;
    for (int round = 0; round < Rounds && good; ++round) {
        if (round % (Rounds / 4) == 0) {
            log = std::make_unique<ChangeLog>();
            stores.clear();
        }
        const auto begin = (random() % 3u) * (std::uint64_t{20} << 30u) + 0x200000000ull + random() % (8u * BucketBytes);
        const auto bytes = std::uint64_t{1} + random() % (random() % 4u == 0u ? 3u * BucketBytes : 512u);
        if (random() % 3u == 0u) {
            static_cast<void>(log->NoteCpuFound(begin, bytes, "found"));
        } else {
            const auto epoch = random() % 2u == 0u ? log->Note(begin, bytes, random() % 3u) : log->NoteCpu(begin, bytes, "stored");
            stores.push_back({begin, begin + bytes, epoch});
        }
        const auto from = (random() % 3u) * (std::uint64_t{20} << 30u) + 0x200000000ull + random() % (8u * BucketBytes);
        const auto size = std::uint64_t{1} + random() % (2u * PageBytes);
        const auto newest = log->Serial();
        const auto stamp = newest - std::min<std::uint64_t>(newest, random() % 40u);
        const auto first = from / PageBytes;
        const auto last = (from + size - 1u) / PageBytes;
        const bool expected = std::ranges::any_of(stores, [&](const Kept& kept) { return kept.epoch > stamp && kept.begin / PageBytes <= last && first <= (kept.end - 1u) / PageBytes; });
        const bool answer = log->StoredSince(from, size, stamp);
        good = answer == expected;
        ++asked;
        storedAnswers += answer ? 1u : 0u;
    }
    Expect(good, "stores are told apart page by page like a search through all of them");
    Expect(asked == static_cast<std::size_t>(Rounds) && storedAnswers > asked / 100u && storedAnswers < asked / 2u, "the questions about stores hit both answers");
}

void testPartsAnswerLikeAllNotes() {
    struct Kept {
        std::uint64_t begin = 0;
        std::uint64_t end = 0;
        std::uint64_t epoch = 0;
        std::uintptr_t owner = 0;
    };
    constexpr std::uint64_t Unit = 256;
    constexpr int Rounds = 80000;
    std::mt19937 random(57u);
    auto log = std::make_unique<ChangeLog>();
    std::vector<Kept> notes;
    std::size_t asked = 0;
    std::size_t changedAnswers = 0;
    std::size_t closeCalls = 0;
    bool good = true;
    for (int round = 0; round < Rounds && good; ++round) {
        if (round % (Rounds / 4) == 0) {
            log = std::make_unique<ChangeLog>();
            notes.clear();
        }
        auto& changes = *log;
        const bool isAligned = random() % 4u != 0u;
        const auto place = Base + (random() % 3u) * WidestLook + (random() % 24u) * 0x8000u + (random() % 128u) * Unit + (isAligned ? 0u : random() % Unit);
        const auto length = random() % 40u == 0u ? 0x180000u : (1u + random() % (random() % 8u == 0u ? 400u : 12u)) * static_cast<std::uint32_t>(Unit) - (isAligned ? 0u : static_cast<std::uint32_t>(random() % Unit));
        const std::uintptr_t owner = random() % 3u == 0u ? 0u : 1000u + random() % 5u;
        if (random() % 2u == 0u) {
            const auto epoch = changes.Note(place, length, owner);
            notes.push_back({place, place + length, epoch, owner});
            continue;
        }
        const auto now = changes.Serial();
        const auto stamp = now - std::min<std::uint64_t>(now, random() % (random() % 4u == 0u ? 3000u : 40u));
        bool wanted = false;
        for (auto note = notes.rbegin(); note != notes.rend() && note->epoch > stamp; ++note) wanted = wanted || (note->begin < place + length && place < note->end && (owner == 0u || note->owner != owner));
        const bool answer = changes.ChangedSincePrecise(place, length, stamp, owner);
        good = answer == wanted && (!wanted || changes.ChangedSince(place, length, stamp, owner));
        ++asked;
        if (wanted) ++changedAnswers;
        else if (changes.ChangedSince(place, length, stamp, owner)) ++closeCalls;
    }
    Expect(good, "the exact parts answer like a search through all notes");
    Expect(asked > 20000u && changedAnswers > 5000u && closeCalls > 500u, "the search covers changed ranges and ranges with a change right beside them");
    Expect(log->Counts().knownExactly > log->Counts().searched, "most answers come from the parts");
}

void testABusyNeighbourNeedsNoList() {
    ChangeLog log;
    constexpr std::uint64_t PageBytes = 0x1000;
    static_cast<void>(log.Note(Base + 3u * PageBytes, 0x100));
    const auto stamp = log.Serial();
    for (std::uint32_t round = 0; round < 1000u; ++round) static_cast<void>(log.Note(Base + 5u * PageBytes + (round % 16u) * 0x100u, 0x100));
    const auto before = log.Counts().searched;
    Expect(!log.ChangedSincePrecise(Base, 4u * PageBytes, stamp, 0u) && !log.ChangedSincePrecise(Base + 6u * PageBytes, 8u * PageBytes, stamp, 0u), "pages beside a page that is written all the time are unchanged");
    Expect(log.Counts().searched == before, "and nobody looks through the list of notes for it");
    Expect(log.ChangedSincePrecise(Base + 5u * PageBytes, 0x100, stamp, 0u) && !log.ChangedSincePrecise(Base + 5u * PageBytes + 0x100u, 0x100, log.Serial(), 0u), "the busy page itself is changed");
    static_cast<void>(log.Note(Base + 3u * PageBytes, 0x100));
    Expect(log.ChangedSincePrecise(Base, 4u * PageBytes, stamp, 0u), "one write to a quiet page counts");
}

void testALookNeverPassesANote() {
    constexpr std::uint64_t Watched = 0x100000000ull;
    constexpr std::uint64_t WatchedBytes = 0x1000;
    constexpr std::uint32_t Notes = 40000;
    ChangeLog changes;
    std::atomic<bool> stop{false};
    std::atomic<std::uint64_t> looks{0};
    std::atomic<bool> seen{false};
    std::thread reader([&] {
        std::uint64_t stamp = 0;
        while (!stop.load(std::memory_order_acquire)) {
            const auto now = changes.SettledSerial();
            if (changes.ChangedSince(Watched, WatchedBytes, stamp)) seen.store(true, std::memory_order_release);
            stamp = now;
            looks.fetch_add(1u, std::memory_order_acq_rel);
        }
    });
    std::vector<std::thread> others;
    for (std::uint64_t writer = 0; writer < 3u; ++writer) {
        others.emplace_back([&, writer] {
            for (std::uint64_t step = 0; !stop.load(std::memory_order_acquire); ++step) static_cast<void>(changes.Note(0x900000000ull + writer * 0x40000000u + (step % 64u) * 0x100000u, writer == 0u ? 0x8000000u : 0x200000u));
        });
    }
    const auto awaitLooks = [&] {
        const auto from = looks.load(std::memory_order_acquire);
        while (looks.load(std::memory_order_acquire) < from + 2u) __builtin_ia32_pause();
    };
    std::uint32_t lost = 0;
    for (std::uint32_t note = 0; note < Notes; ++note) {
        do {
            seen.store(false, std::memory_order_release);
            awaitLooks();
        } while (seen.load(std::memory_order_acquire));
        static_cast<void>(changes.Note(Watched - (note % 3u) * 0x40000u, WatchedBytes + (note % 3u) * 0x40000u));
        awaitLooks();
        if (!seen.load(std::memory_order_acquire)) ++lost;
    }
    stop.store(true, std::memory_order_release);
    reader.join();
    for (auto& other : others) other.join();
    if (lost != 0u) std::printf("%u of %u notes were never seen\n", lost, Notes);
    Expect(lost == 0u, "a reader that looks and remembers where it stood sees every note");
}

void testAThreadKnowsWhatItNoted() {
    ChangeLog log;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> ranges;
    const auto start = ThreadNotes();
    Expect(ThreadNotesSince(start, ranges) && ranges.empty(), "a thread that noted nothing names nothing");
    static_cast<void>(log.Note(Base, 0x1000));
    static_cast<void>(log.NoteCpuFound(Base + 0x40000u, 0x100, "found"));
    static_cast<void>(log.Note(Base, 0x1000));
    std::thread([&] { static_cast<void>(log.Note(Base + 0x90000u, 0x1000)); }).join();
    Expect(ThreadNotesSince(start, ranges) && ranges.size() == 2u && ranges[0] == std::pair{Base, Base + 0x1000u} && ranges[1] == std::pair{Base + 0x40000u, Base + 0x40100u}, "a thread names each range it noted once and none of another thread");
    const auto later = ThreadNotes();
    Expect(ThreadNotesSince(later, ranges) && ranges.empty(), "a later look starts later");
    static_cast<void>(log.Note(Base + 0x8000u, 0x1000));
    static_cast<void>(log.Note(Base + 0x1000u, 0x800));
    static_cast<void>(log.Note(Base, 0x1000));
    static_cast<void>(log.Note(Base + 0x8800u, 0x1000));
    Expect(ThreadNotesSince(later, ranges) && ranges.size() == 2u && ranges[0] == std::pair{Base, Base + 0x1800u} && ranges[1] == std::pair{Base + 0x8000u, Base + 0x9800u}, "ranges that touch come back as one, lowest first");
    const auto full = ThreadNotes();
    for (std::uint64_t index = 0; index < ThreadNotesKept; ++index) static_cast<void>(log.Note(Base + index * 0x1000u, 0x10));
    Expect(ThreadNotesSince(full, ranges) && ranges.size() == ThreadNotesKept, "a thread names as many ranges as it keeps");
    static_cast<void>(log.Note(Base, 0x10));
    Expect(!ThreadNotesSince(full, ranges), "a thread that noted more than it keeps says so");
}

void testLatestHasOwnerlessWrite() {
    ChangeLog log;
    const std::uintptr_t record = 0x1001;
    const auto blockBytes = BucketBytes * BucketsPerBlock;
    const auto area = Base + 0x10000000ull;
    Expect(!log.LatestHasOwnerlessWrite(area, BucketBytes), "untouched memory has no latest ownerless write");
    static_cast<void>(log.Note(area, 0x1000, record));
    Expect(!log.LatestHasOwnerlessWrite(area, 0x1000), "an owned write alone is not ownerless");
    static_cast<void>(log.Note(area, 0x1000, 0u));
    Expect(log.LatestHasOwnerlessWrite(area, 0x1000), "an ownerless write after an owned write makes raw memory newest");
    static_cast<void>(log.Note(area, 0x1000, record));
    Expect(!log.LatestHasOwnerlessWrite(area, 0x1000), "a later owned write supersedes the earlier ownerless write");

    const auto wide = area + 4u * blockBytes;
    static_cast<void>(log.Note(wide, 2u * blockBytes, record));
    Expect(!log.LatestHasOwnerlessWrite(wide, 2u * blockBytes), "a block-wide owned write is not ownerless");
    static_cast<void>(log.Note(wide, 2u * blockBytes, 0u));
    Expect(log.LatestHasOwnerlessWrite(wide, 2u * blockBytes), "a block-wide ownerless write (such as DMA_FILL) supersedes the owned block write");
    static_cast<void>(log.Note(wide + BucketBytes * 3u, BucketBytes, record));
    Expect(!log.LatestHasOwnerlessWrite(wide + BucketBytes * 3u, BucketBytes), "a later bucket owned write supersedes an older block ownerless write on that bucket");
    Expect(log.LatestHasOwnerlessWrite(wide + BucketBytes * 4u, BucketBytes), "sibling buckets inside the block still see the block ownerless write");
    static_cast<void>(log.Note(wide, 2u * blockBytes, record));
    Expect(!log.LatestHasOwnerlessWrite(wide, 2u * blockBytes), "a later block-wide owned write supersedes the block ownerless write");
    static_cast<void>(log.Note(wide + BucketBytes * 5u, BucketBytes, 0u));
    Expect(log.LatestHasOwnerlessWrite(wide, 2u * blockBytes), "a later bucket ownerless write inside an owned block is detected");
    Expect(!log.LatestHasOwnerlessWrite(wide, 0u), "zero bytes returns false");
}

int main() {
    testLatestHasOwnerlessWrite();
    testALookNeverPassesANote();
    testPartsAnswerLikeAllNotes();
    testStoredPagesAnswerLikeAllNotes();
    testABusyNeighbourNeedsNoList();
    testWritesFoundLateAreToldApart();
    testChangesWithoutAnOwnerAreToldApart();
    testWriteMovesItsBucketOnly();
    testWriteSpanningBuckets();
    testOwnerRule();
    testPlacesFarApartAreToldApart();
    testLargeWritesStampBlocks();
    testConcurrentWritersAndReaders();
    testMoreWindowsThanPlaces();
    testAThreadKnowsWhatItNoted();
    if (failures != 0) {
        std::fprintf(stderr, "%d failure(s)\n", failures);
        return 1;
    }
    std::printf("unified events tests passed\n");
    return 0;
}
