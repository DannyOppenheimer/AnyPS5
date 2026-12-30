#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_SRC_DRAWRECORDER_TABLES_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_SRC_DRAWRECORDER_TABLES_HPP

#include "prx/libSceAgcDriver/Unified/src/DrawRecorder/Marks.hpp"

namespace AgcDriver::Unified::Record {

namespace {

constexpr std::uint64_t RingBytes = 128ull << 20u;

struct PackedDraw {
    const DrawPacks::Pack* pack = nullptr;
    std::uint32_t index = 0;
    const std::shared_ptr<const DrawPacks::Pack>* owner = nullptr;
};

constexpr std::uint32_t PoolSets = 2048;
constexpr std::uint32_t PoolBuffers = 16384;
constexpr std::uint32_t StaticPoolSets = 4096;

constexpr std::size_t TableImagesExpiredSweepMin = 256;

enum class TableCheck { Off, On, Compare };

TableCheck tableCheckOf(const char* name) {
    const char* value = std::getenv(name);
    if (value == nullptr || *value == '\0') return TableCheck::On;
    return std::strcmp(value, "0") == 0 ? TableCheck::Off : std::strncmp(value, "compare", 7) == 0 ? TableCheck::Compare : TableCheck::On;
}

TableCheck tableTailsPatched() {
    static const auto chosen = tableCheckOf("APS5_RECODE_TABLE_TAILS");
    return chosen;
}

struct MapBuffer {
    std::shared_ptr<Graphics::Buffer> buffer;
    std::uint64_t serial = 0;
    std::uint64_t lastUse = 0;
};

struct TableElement {
    const Images::Surface* indexed = nullptr;
    std::uint64_t overwritten = 0;
    std::uint32_t slot = 0;
};

struct TableImages {
    std::uint64_t lineage = 0;
    std::uint64_t holder = 0;
    bool taken = false;
    std::weak_ptr<const Tables::Mirror> base;
    const Tables::Mirror* basePtr = nullptr;
    std::uint64_t baseId = 0;
    std::shared_ptr<const Tables::Mirror> bound;
    std::uint64_t depths = 0;
    std::uint64_t sharedStamp = 0;
    std::uint64_t imagesStamp = 0;
    std::uint64_t sharedNoted = 0;
    std::uint64_t imagesNoted = 0;
    std::uint64_t comparedStamp = 0;
    std::uint64_t retirements = 0;
    std::uint64_t lastUse = 0;
    std::chrono::steady_clock::time_point usedAt{};
    std::uint64_t lastBatchSerial = 0;
    Tables::ElementIndex index;
    Tables::SharedList<Heap::DeferredImage> elements;
    Tables::SharedColumn<TableElement> rows;
    Tables::SharedColumn<std::shared_ptr<const void>> owners;
    Tables::OwnerRuns ownerRuns;
    Tables::SharedColumn<std::shared_ptr<Images::Surface>> records;
    std::shared_ptr<const std::vector<std::uint32_t>> tail;
    std::uint64_t tailBase = 0;
    std::vector<std::size_t> storagePositions;
    bool reportsStores = false;
    std::vector<std::size_t> depthPositions;
    std::uint64_t feedbackDepth = 0;
    std::uint64_t feedbackStencil = 0;
    std::vector<std::size_t> retiredPositions;
    bool retiredScanAll = false;
    std::vector<std::uint32_t> unbound;
    bool unboundKnown = false;
    bool hasUnowned = false;
    bool anyOverwritten = false;

    void SetSlot(std::size_t position, std::uint32_t slot) {
        if (rows[position].slot != slot) rows.At(position).slot = slot;
    }
    void SetIndexed(std::size_t position, const Images::Surface* surface) {
        if (position < rows.size() && rows[position].indexed != surface) rows.At(position).indexed = surface;
    }
    [[nodiscard]] std::uint64_t Overwritten(std::size_t position) const { return anyOverwritten && position < rows.size() ? rows[position].overwritten : 0u; }
    void SetOverwritten(std::size_t position, std::uint64_t serial) {
        if (position >= rows.size() || rows[position].overwritten == serial) return;
        rows.At(position).overwritten = serial;
        if (serial != 0u) anyOverwritten = true;
    }
    void ClearOverwritten() {
        for (std::size_t position = 0; anyOverwritten && position < rows.size(); ++position) SetOverwritten(position, 0u);
        anyOverwritten = false;
    }
};

struct TableFamily {
    struct Member {
        std::uint64_t key = 0;
        TableImages* table = nullptr;
    };

    void Join(std::uint64_t key, TableImages& table) {
        const auto held = std::ranges::find(members, key, &Member::key);
        if (held == members.end()) members.push_back({key, &table});
        else held->table = &table;
    }
    void Leave(std::uint64_t key) {
        std::erase_if(members, [&](const Member& member) { return member.key == key; });
        if (last == key) last = 0;
    }

    std::vector<Member> members;
    std::uint64_t last = 0;
    std::uint32_t keeps = 0;
    Tables::RecentIds bound;
};

struct WaitingElement {
    std::uint64_t group = 0;
    std::uint64_t holder = 0;
    std::uint32_t position = 0;
    std::uint64_t shape = 0;
    Images::SurfaceKey key;

    [[nodiscard]] bool SamePlace(const WaitingElement& other) const { return group == other.group && holder == other.holder && position == other.position && shape == other.shape; }
};

struct TouchedElement {
    std::uint32_t position = 0;
    std::uint64_t notedAt = 0;
};

class TableReaper {
public:
    struct RetiredBatch {
        std::vector<TableImages> tables;
        std::vector<std::shared_ptr<const void>> owners;
        std::vector<std::shared_ptr<Images::Surface>> records;
        std::shared_ptr<const Tables::Mirror> bound;
        std::vector<std::shared_ptr<const Tables::Mirror>> bounds;
    };

    void Enqueue(RetiredBatch&& batch) {
        if (batch.tables.empty() && batch.owners.empty() && batch.records.empty() && batch.bound == nullptr && batch.bounds.empty()) return;
        std::lock_guard lock(mutex);
        if (!started) {
            started = true;
            std::thread([this] { run(); }).detach();
        }
        pending.push_back(std::move(batch));
        if (pending.size() >= 64u) cv.notify_one();
    }

    void Flush() {
        std::vector<RetiredBatch> local;
        {
            std::lock_guard lock(mutex);
            if (pending.empty()) return;
            local.reserve(pending.size());
            while (!pending.empty()) {
                local.push_back(std::move(pending.front()));
                pending.pop_front();
            }
        }
    }

private:
    void run() {
        AgcDriver::DriverDetail::NameDriverThread("rc table reaper");
        for (;;) {
            std::vector<RetiredBatch> local;
            {
                std::unique_lock lock(mutex);
                while (pending.empty()) cv.wait_for(lock, std::chrono::milliseconds(4));
                local.reserve(pending.size());
                while (!pending.empty()) {
                    local.push_back(std::move(pending.front()));
                    pending.pop_front();
                }
            }
        }
    }

    std::mutex mutex;
    std::condition_variable cv;
    std::deque<RetiredBatch> pending;
    bool started = false;
    const bool blocks = Waits::Enabled();
};

TableReaper& tableReaper() {
    static auto* reaper = new TableReaper();
    return *reaper;
}

void retireTableBatch(Graphics::Recorder* recorder, TableReaper::RetiredBatch&& batch) {
    if (batch.tables.empty() && batch.owners.empty() && batch.records.empty() && batch.bound == nullptr && batch.bounds.empty()) return;
    if (recorder == nullptr) {
        tableReaper().Enqueue(std::move(batch));
        return;
    }
    auto* raw = new TableReaper::RetiredBatch(std::move(batch));
    std::shared_ptr<void> holder(raw, [](void* ptr) {
        auto* owned = static_cast<TableReaper::RetiredBatch*>(ptr);
        TableReaper::RetiredBatch moved = std::move(*owned);
        delete owned;
        tableReaper().Enqueue(std::move(moved));
    });
    if (!recorder->KeepWithOutstanding(holder)) recorder->Keep(std::move(holder));
}

struct FaultBuffer {
    std::shared_ptr<Graphics::Buffer> buffer;
    std::uint64_t serial = 0;
    enum class WatchState { Pending, Discarded, Observed };
    std::shared_ptr<std::atomic<WatchState>> watch = nullptr;

    void Watch(auto& recorder, auto read) {
        if (watch && watch->load() != WatchState::Discarded) return;
        auto state = std::make_shared<std::atomic<WatchState>>(WatchState::Pending);
        recorder.OweHostRead();
        recorder.OnDiscard([state] { state->store(WatchState::Discarded); });
        recorder.OnValidated([state, read = std::move(read)] {
            read();
            state->store(WatchState::Observed);
        });
        watch = std::move(state);
    }

    bool Observed() const { return watch && watch->load() == WatchState::Observed; }
};

struct KnownWrite {
    std::uint64_t serial = 0;
    std::uint64_t address = 0;
    std::uint64_t bytes = 0;
    std::shared_ptr<const std::vector<std::byte>> before;
    bool pipelined = false;
};

struct BatchedWrites {
    std::mutex mutex;
    std::vector<KnownWrite> writes;
    MemoryCore::AheadPages inlineAhead;
    std::optional<ResidencyService::InlineReadBack> inlineReadBack;
    bool inlineRecorded = false;
    bool inlineChecked = false;
    bool inlineInvalidated = false;
};

void landWritesAfterBatch(Graphics::Recorder& recorder, std::shared_ptr<BatchedWrites> held);

struct ShapeHandOverKey {
    bool bufferWrite = false;
    bool sameShape = false;
    const char* origin = "";
    std::uint64_t programHash = 0;
    std::uint64_t address = 0;
    std::uint64_t bytes = 0;
    std::uint64_t heldBytes = 0;
    std::int64_t delta = 0;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint32_t depth = 0;
    std::uint32_t mips = 0;
    std::uint32_t format = 0;
    std::uint32_t dimension = 0;
    std::uint32_t tileMode = 0;
    std::uint32_t pitch = 0;
    std::uint32_t pipeBankXor = 0;
    std::uint32_t heldWidth = 0;
    std::uint32_t heldHeight = 0;
    std::uint32_t heldDepth = 0;
    std::uint32_t heldMips = 0;
    std::uint32_t heldFormat = 0;
    std::uint32_t heldDimension = 0;
    std::uint32_t heldTileMode = 0;
    std::uint32_t heldPitch = 0;
    std::uint32_t heldPipeBankXor = 0;

    bool operator==(const ShapeHandOverKey& other) const {
        return bufferWrite == other.bufferWrite && sameShape == other.sameShape && programHash == other.programHash && address == other.address && bytes == other.bytes && heldBytes == other.heldBytes && delta == other.delta && width == other.width && height == other.height && depth == other.depth && mips == other.mips && format == other.format && dimension == other.dimension && tileMode == other.tileMode && pitch == other.pitch && pipeBankXor == other.pipeBankXor && heldWidth == other.heldWidth && heldHeight == other.heldHeight && heldDepth == other.heldDepth && heldMips == other.heldMips && heldFormat == other.heldFormat && heldDimension == other.heldDimension && heldTileMode == other.heldTileMode && heldPitch == other.heldPitch && heldPipeBankXor == other.heldPipeBankXor && (origin == other.origin || std::strcmp(origin != nullptr ? origin : "", other.origin != nullptr ? other.origin : "") == 0);
    }
};

struct ShapeHandOverKeyHash {
    std::size_t operator()(const ShapeHandOverKey& key) const {
        std::uint64_t hash = key.programHash ^ (key.address * 11400714819323198485ull) ^ (key.bytes * 14029467366897019727ull);
        hash ^= (static_cast<std::uint64_t>(key.width) << 32u) | key.height;
        hash ^= (static_cast<std::uint64_t>(key.heldWidth) << 32u) | key.heldHeight;
        hash ^= (static_cast<std::uint64_t>(key.format) << 16u) | key.heldFormat;
        hash ^= (static_cast<std::uint64_t>(key.bufferWrite) << 1u) | static_cast<std::uint64_t>(key.sameShape);
        return static_cast<std::size_t>(hash ^ (hash >> 32u));
    }
};

struct WriteBackAskKey {
    bool hasAsk = false;
    bool writes = false;
    const char* origin = "";
    std::uint64_t programHash = 0;
    std::int64_t delta = 0;
    std::uint64_t askBytes = 0;
    std::uint64_t recBytes = 0;
    std::uint32_t recWidth = 0;
    std::uint32_t recHeight = 0;
    std::uint32_t recMips = 0;
    std::uint32_t recFormat = 0;
    std::uint32_t askWidth = 0;
    std::uint32_t askHeight = 0;
    std::uint32_t askMips = 0;
    std::uint32_t askFormat = 0;

    bool operator==(const WriteBackAskKey& other) const {
        return hasAsk == other.hasAsk && writes == other.writes && programHash == other.programHash && delta == other.delta && askBytes == other.askBytes && recBytes == other.recBytes && recWidth == other.recWidth && recHeight == other.recHeight && recMips == other.recMips && recFormat == other.recFormat && askWidth == other.askWidth && askHeight == other.askHeight && askMips == other.askMips && askFormat == other.askFormat && (origin == other.origin || std::strcmp(origin != nullptr ? origin : "", other.origin != nullptr ? other.origin : "") == 0);
    }
};

struct WriteBackAskKeyHash {
    std::size_t operator()(const WriteBackAskKey& key) const {
        std::uint64_t hash = key.programHash ^ (key.recBytes * 11400714819323198485ull) ^ (key.askBytes * 14029467366897019727ull);
        hash ^= static_cast<std::uint64_t>(key.delta);
        hash ^= (static_cast<std::uint64_t>(key.recWidth) << 32u) | key.recHeight;
        hash ^= (static_cast<std::uint64_t>(key.askWidth) << 32u) | key.askHeight;
        hash ^= (static_cast<std::uint64_t>(key.recFormat) << 16u) | key.askFormat;
        hash ^= (static_cast<std::uint64_t>(key.hasAsk) << 1u) | static_cast<std::uint64_t>(key.writes);
        return static_cast<std::size_t>(hash ^ (hash >> 32u));
    }
};

}

}

#endif
