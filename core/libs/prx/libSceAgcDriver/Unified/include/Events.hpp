#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_EVENTS_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_EVENTS_HPP

#include "prx/libSceAgcDriver/Unified/include/FastLock.hpp"
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <span>
#include <utility>
#include <vector>

namespace AgcDriver::Unified {

class PageTable;

}

namespace AgcDriver::Unified::Events {

inline constexpr std::uint64_t BucketBytes = 0x10000;
inline constexpr std::uint64_t BucketsPerBlock = 16;
inline constexpr std::uint64_t RegionBytes = 0x400000;
inline constexpr std::uint64_t BucketsPerRegion = RegionBytes / BucketBytes;
inline constexpr std::uint64_t WindowBytes = std::uint64_t{64} << 20u;
inline constexpr std::size_t WindowBuckets = WindowBytes / BucketBytes;
inline constexpr std::size_t WindowRegions = WindowBytes / RegionBytes;
inline constexpr std::size_t WindowCount = 1024;
inline constexpr std::size_t RegionCount = WindowRegions * WindowCount;
inline constexpr std::uint64_t WidestLook = std::uint64_t{1} << 34u;
inline constexpr std::size_t WriterStripes = 256;

class alignas(64) StripeLock {
public:
    void lock() noexcept {
        while (held.exchange(true, std::memory_order_acquire)) {
            while (held.load(std::memory_order_relaxed)) __builtin_ia32_pause();
        }
    }
    void unlock() noexcept { held.store(false, std::memory_order_release); }

private:
    std::atomic<bool> held{false};
};

class StripedCount {
public:
    static constexpr std::size_t Stripes = 64;

    void Add() noexcept { Add(Stripe()); }
    void Add(std::size_t stripe) noexcept {
        if (stripe < Stripes) {
            auto& value = slots[stripe].value;
            value.store(value.load(std::memory_order_relaxed) + 1u, std::memory_order_relaxed);
        } else {
            slots[0].value.fetch_add(1u, std::memory_order_relaxed);
        }
    }
    [[nodiscard]] std::uint64_t Sum() const noexcept;
    static inline std::size_t Stripe() noexcept {
        static std::atomic<std::uint64_t> next{1};
        static FastTlsScalar cached;
        auto& slot = cached.Get();
        if (slot == 0u) {
            const auto assigned = next.fetch_add(1u, std::memory_order_relaxed);
            slot = assigned < Stripes ? assigned : Stripes;
        }
        return static_cast<std::size_t>(slot);
    }

private:
    struct alignas(64) Slot {
        std::atomic<std::uint64_t> value{0};
    };
    std::array<Slot, Stripes> slots;
};

struct ChangeLogCounts {
    std::uint64_t knownExactly = 0;
    std::uint64_t searched = 0;
    std::uint64_t compared = 0;
    std::uint64_t missedChanges = 0;
    std::uint64_t inventedChanges = 0;
    std::uint64_t windows = 0;
    std::uint64_t notes = 0;
    std::uint64_t queries = 0;
    std::uint64_t regionSkips = 0;
    std::uint64_t changed = 0;
    std::uint64_t ownerExempt = 0;
};

class ChangeLog {
public:
    explicit ChangeLog(bool answersExactly = true);
    ~ChangeLog();
    ChangeLog(const ChangeLog&) = delete;
    ChangeLog& operator=(const ChangeLog&) = delete;

    void AskAbout(const PageTable* pages) noexcept { sleepers.store(pages, std::memory_order_release); }
    void Watch(std::uint64_t address, std::uint64_t bytes) const noexcept;
    [[nodiscard]] std::uint64_t Serial() const { return state.load(std::memory_order_acquire) >> WriterBits; }
    [[nodiscard]] std::uint64_t StoredSerial() const noexcept { return storedSerial.load(std::memory_order_acquire); }
    [[nodiscard]] std::uint64_t SettledSerial() const;
    std::uint64_t Note(std::uint64_t address, std::uint64_t bytes, std::uintptr_t owner = 0, const char* source = nullptr);
    [[nodiscard]] const char* SourceWithoutOwner(std::uint64_t address, std::uint64_t bytes, std::uint64_t stamp) const;
    [[nodiscard]] bool ChangedSincePrecise(std::uint64_t address, std::uint64_t bytes, std::uint64_t stamp, std::uintptr_t owner, std::uintptr_t* changedOwner = nullptr) const;
    [[nodiscard]] bool ChangedSince(std::uint64_t address, std::uint64_t bytes, std::uint64_t stamp, std::uintptr_t owner = 0, bool* exempted = nullptr) const;
    [[nodiscard]] bool RecordChangedSince(std::uint64_t address, std::uint64_t bytes, std::uint64_t stamp, std::uintptr_t owner) const;
    [[nodiscard]] bool ChangedRangesSince(std::uint64_t address, std::uint64_t bytes, std::uint64_t stamp, std::uintptr_t owner, std::vector<std::pair<std::uint64_t, std::uint64_t>>& ranges) const;
    [[nodiscard]] ChangeLogCounts Counts() const;
    [[nodiscard]] std::uintptr_t ChangedOwner(std::uint64_t address, std::uint64_t bytes, std::uint64_t stamp) const;
    [[nodiscard]] bool ChangedWithoutOwnerSince(std::uint64_t address, std::uint64_t bytes, std::uint64_t stamp) const;
    [[nodiscard]] bool LatestHasOwnerlessWrite(std::uint64_t address, std::uint64_t bytes) const;
    std::uint64_t NoteCpu(std::uint64_t address, std::uint64_t bytes, const char* source);
    std::uint64_t NoteCpuFound(std::uint64_t address, std::uint64_t bytes, const char* source);
    [[nodiscard]] bool StoredSince(std::uint64_t address, std::uint64_t bytes, std::uint64_t stamp) const;
    [[nodiscard]] bool ChangedByCpuSince(std::uint64_t address, std::uint64_t bytes, std::uint64_t stamp) const;
    [[nodiscard]] bool RegionsChangedSince(std::span<const std::uint32_t> regionIndices, std::uint64_t stamp) const;
    [[nodiscard]] bool RegionChangedSince(std::uint32_t regionIndex, std::uint64_t stamp) const noexcept {
        return regions[regionIndex & (RegionCount - 1u)].load(std::memory_order_acquire) > stamp;
    }
    struct Noted {
        std::uint64_t begin = 0;
        std::uint64_t end = 0;
    };
    enum class NoteRead { Read, Busy, Lost };
    static constexpr std::uint64_t NotesKept = std::uint64_t{1} << 15u;
    [[nodiscard]] bool KeepsNotes() const { return recent != nullptr; }
    [[nodiscard]] std::uint64_t NotesTaken() const { return recentNext.load(std::memory_order_acquire); }
    [[nodiscard]] NoteRead NoteAt(std::uint64_t position, Noted& note) const;
    static void AppendRegions(std::uint64_t address, std::uint64_t bytes, std::vector<std::uint32_t>& regionIndices);

private:
    struct alignas(64) Bucket {
        std::atomic<std::uint32_t> version{0};
        std::atomic<std::uint64_t> epoch{0};
        std::atomic<std::uintptr_t> owner{0};
        std::atomic<std::uint64_t> epochByOthers{0};
        std::atomic<std::uint64_t> epochWithoutOwner{0};
        std::atomic<std::uint64_t> epochCpu{0};
        std::atomic<std::uint64_t> epochStored{0};
    };
    using PageNotes = std::array<std::atomic<std::uint32_t>, 16>;
    struct alignas(64) Parts {
        std::array<std::atomic<std::uint64_t>, 8> notes{};
        PageNotes pages{};
        PageNotes stored{};
    };
    struct Part {
        std::uint64_t epoch = 0;
        std::uint32_t first = 0;
        std::uint32_t last = 0;
        std::uint32_t owner = 0;
    };
    struct Wanted {
        std::uint32_t first = 0;
        std::uint32_t last = 0;
        std::uint32_t wholeBegin = 0;
        std::uint32_t wholeEnd = 0;
        std::uint32_t owner = 0;
    };
    struct Window {
        Window(bool keepsParts, bool tracksSources);

        std::array<Bucket, WindowBuckets> buckets;
        std::array<Bucket, WindowBuckets / BucketsPerBlock> blocks;
        std::unique_ptr<Parts[]> parts;
        std::unique_ptr<std::atomic<const char*>[]> sources;
    };
    struct Mark {
        const Window& window;
        const Bucket& bucket;
        std::uint64_t index = 0;
        bool isBlock = false;
    };
    enum class Exact { Unchanged, Changed, Unknown };
    enum class PartsMode { Off, On, Compare };
    static constexpr std::uint64_t PartBytes = BucketBytes / 256u;
    static constexpr std::uint32_t PartsPerPage = 16;
    static constexpr std::uint64_t ExactBytes = std::uint64_t{64} << 20u;
    struct Seen {
        std::uint64_t epoch = 0;
        std::uintptr_t owner = 0;
        std::uint64_t epochByOthers = 0;
    };
    static bool isWide(std::uint64_t address, std::uint64_t bytes) { return (address + bytes - 1u) / BucketBytes - address / BucketBytes >= WidestLook / BucketBytes; }
    static std::uint32_t ownerTag(std::uintptr_t owner) { return owner == 0u ? 0u : static_cast<std::uint32_t>((owner * 0x9e3779b97f4a7c15ull) >> 32u) % 255u + 1u; }
    static std::uint64_t packed(const Part& part) { return part.epoch << 24u | part.first << 16u | part.last << 8u | part.owner; }
    static Part unpacked(std::uint64_t word) { return {word >> 24u, static_cast<std::uint32_t>(word >> 16u & 0xffu), static_cast<std::uint32_t>(word >> 8u & 0xffu), static_cast<std::uint32_t>(word & 0xffu)}; }
    static Part partIn(std::uint64_t bucket, std::uint64_t begin, std::uint64_t end);
    static Wanted wantedIn(std::uint64_t bucket, std::uint64_t begin, std::uint64_t end, std::uintptr_t owner);
    static void keepPart(Parts& held, const Part& part, bool found);
    static bool pagesUntouched(const PageNotes& pages, const Wanted& wanted, std::uint64_t newest, std::uint64_t stamp);
    [[nodiscard]] static bool storedIn(const Mark& mark, const Wanted& wanted, std::uint64_t stamp);
    static void noteBucket(Bucket& bucket, std::uint64_t epoch, std::uintptr_t owner, bool isCpu, bool found, Parts* parts, const Part& part);
    static void raise(std::atomic<std::uint64_t>& held, std::uint64_t epoch);
    [[nodiscard]] Window& windowAt(std::size_t slot);
    template <typename Look>
    bool anyIn(std::uint64_t address, std::uint64_t bytes, std::uint64_t stamp, Look&& look) const;
    [[nodiscard]] Exact exactIn(const Bucket& bucket, const Parts& held, const Wanted& wanted, std::uint64_t stamp) const;
    [[nodiscard]] Exact exactSince(std::uint64_t address, std::uint64_t bytes, std::uint64_t stamp, std::uintptr_t owner) const;
    void compareWithNotes(std::uint64_t address, std::uint64_t bytes, std::uint64_t stamp, std::uintptr_t owner, bool answer, std::uint64_t before, std::uint64_t settled) const;
    std::uint64_t noteImpl(std::uint64_t address, std::uint64_t bytes, std::uintptr_t owner, const char* source, bool isCpu, bool found = false);
    [[nodiscard]] bool sleptIn(std::uint64_t address, std::uint64_t bytes) const noexcept;
    [[nodiscard]] bool changedSince(std::uint64_t address, std::uint64_t bytes, std::uint64_t stamp, std::uintptr_t owner, bool* exempted) const;
    std::atomic<const PageTable*> sleepers{nullptr};
    static bool moved(const Seen& seen, std::uint64_t stamp, std::uintptr_t owner, bool& exempted);
    Seen read(const Bucket& bucket) const;

    static constexpr std::uint32_t WriterBits = 12;
    static constexpr std::uint64_t OneNote = std::uint64_t{1} << WriterBits;

    static constexpr std::size_t WriterSlots = 256;
    static std::size_t writerSlot();

    alignas(64) std::atomic<std::uint64_t> state{0};
    alignas(64) std::array<std::atomic<std::uint64_t>, WriterSlots> writing{};
    StripeLock lateWriters;
    PartsMode partsMode = PartsMode::Off;
    bool tracksSources = false;
    std::array<std::atomic<Window*>, WindowCount> windows{};
    std::mutex makingWindows;
    std::atomic<std::uint64_t> widest{0};
    alignas(64) std::atomic<std::uint64_t> storedSerial{0};
    std::unique_ptr<std::atomic<std::uint64_t>[]> regions;
    struct alignas(64) Recent {
        std::atomic<std::uint64_t> sequence{0};
        std::atomic<std::uint64_t> begin{0};
        std::atomic<std::uint64_t> end{0};
        std::atomic<std::uint64_t> epoch{0};
        std::atomic<std::uintptr_t> owner{0};
    };
    struct RecentEntry {
        std::uint64_t begin = 0;
        std::uint64_t end = 0;
        std::uint64_t epoch = 0;
        std::uintptr_t owner = 0;
    };
    enum class RecentRead { Read, Busy, Overwritten };
    enum class Walk { Stopped, Ended, Lost };
    RecentRead readRecent(std::uint64_t index, RecentEntry& out) const;
    template <typename Visit>
    Walk walkNotes(std::uint64_t next, std::uint64_t stamp, Visit&& visit) const;
    static constexpr std::size_t RecentCount = NotesKept;
    std::unique_ptr<Recent[]> recent;
    std::atomic<std::uint64_t> recentNext{0};
    std::array<StripeLock, WriterStripes> stripes;
    std::array<StripeLock, WriterStripes> blockStripes;
    mutable StripedCount notes;
    mutable StripedCount queries;
    mutable StripedCount regionSkips;
    mutable StripedCount changed;
    mutable StripedCount ownerExempt;
    mutable StripedCount knownExactly;
    mutable StripedCount searched;
    mutable StripedCount compared;
    mutable StripedCount missedChanges;
    mutable StripedCount inventedChanges;
};

inline constexpr std::uintptr_t ImageSetOwner = 2;
inline constexpr std::uintptr_t TargetOwner = 4;

inline std::uintptr_t ResourceOwner(const void* resources) {
    return reinterpret_cast<std::uintptr_t>(resources) | 1u;
}

ChangeLog& Shared();
ChangeLog& Images();
ChangeLog& GpuWrites();
inline constexpr std::size_t ThreadNotesKept = 1024;
std::uint64_t ThreadNotes();
[[nodiscard]] bool ThreadNotesSince(std::uint64_t count, std::vector<std::pair<std::uint64_t, std::uint64_t>>& ranges);

class StoreOwner {
public:
    explicit StoreOwner(std::uintptr_t owner);
    ~StoreOwner();
    StoreOwner(const StoreOwner&) = delete;
    StoreOwner& operator=(const StoreOwner&) = delete;

private:
    std::uintptr_t previous;
};
void NoteRanges(std::span<const std::pair<std::uint64_t, std::uint64_t>> ranges, std::uintptr_t owner = 0, const char* source = nullptr);

}

#endif
