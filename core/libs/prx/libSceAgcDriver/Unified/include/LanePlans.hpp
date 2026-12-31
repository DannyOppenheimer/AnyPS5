#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_LANEPLANS_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_INCLUDE_LANEPLANS_HPP

#include "prx/libSceAgcDriver/Unified/include/Resolve.hpp"
#include "prx/libSceAgcDriver/Unified/include/Heap.hpp"
#include "prx/libSceAgcDriver/Unified/include/PickedTables.hpp"
#include "prx/libSceAgcDriver/Unified/include/ReadLists.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace AgcDriver::DriverDetail {
struct ShaderSnapshot;
}

namespace AgcDriver::Unified::Resolve::Plans {

enum class Miss : std::uint8_t {
    None,
    NoPlan,
    KeyChanged,
    ImageMoved,
    GpuOwned,
    Unreadable,
    Unsafe,
    ShortUserData,
    Allocations,
    Check,
    GpuWritten,
    Sync,
    Unplanned,
    TargetOverlap,
    Count,
};

enum class Check : std::uint8_t {
    Patch,
    Program,
    UserData,
    Vertex,
    PartialThreads,
    Images,
    Owners,
    Slots,
    Threw,
    TargetBits,
    TargetMemory,
    Tables,
    Count,
};

inline constexpr std::size_t PlansPerChoice = 32;
inline constexpr std::size_t PlansPerKey = 1024;
inline constexpr std::uint64_t SweepFrames = 16;
inline constexpr std::uint64_t IdleFrames = 120;
inline constexpr std::uint64_t RefusalFrames = 60;
inline constexpr std::size_t PlanCap = 32768;
inline constexpr std::uint32_t NoWord = ~0u;
inline constexpr std::size_t TargetBases = 37;
inline constexpr std::uint32_t AddressKeyBits = 0xffu;

[[nodiscard]] bool Enabled();
[[nodiscard]] bool IsIndirectDraw(const Operation& operation);
[[nodiscard]] std::uint64_t Frame();
void NoteFlip();

struct AtomicStamps {
    std::atomic<std::uint64_t> shared{0};
    std::atomic<std::uint64_t> images{0};
    AtomicStamps() = default;
    AtomicStamps(Heap::Stamps value) : shared(value.shared), images(value.images) {}
    AtomicStamps(const AtomicStamps& other) : shared(other.shared.load(std::memory_order_relaxed)), images(other.images.load(std::memory_order_relaxed)) {}
    AtomicStamps& operator=(const AtomicStamps& other) {
        shared.store(other.shared.load(std::memory_order_relaxed), std::memory_order_relaxed);
        images.store(other.images.load(std::memory_order_relaxed), std::memory_order_relaxed);
        return *this;
    }
    AtomicStamps& operator=(Heap::Stamps value) {
        shared.store(value.shared, std::memory_order_relaxed);
        images.store(value.images, std::memory_order_relaxed);
        return *this;
    }
    [[nodiscard]] Heap::Stamps Load() const noexcept {
        return {shared.load(std::memory_order_acquire), images.load(std::memory_order_acquire)};
    }
    void Store(Heap::Stamps value) noexcept {
        shared.store(value.shared, std::memory_order_release);
        images.store(value.images, std::memory_order_release);
    }
    void Advance(Heap::Stamps value) noexcept {
        auto cur = shared.load(std::memory_order_relaxed);
        while (value.shared > cur && !shared.compare_exchange_weak(cur, value.shared, std::memory_order_release, std::memory_order_relaxed)) {}
        auto curImg = images.load(std::memory_order_relaxed);
        while (value.images > curImg && !images.compare_exchange_weak(curImg, value.images, std::memory_order_release, std::memory_order_relaxed)) {}
    }
};

struct StageLearn {
    bool plannable = false;
    const char* refusal = nullptr;
    mutable AtomicStamps stamps{};
    std::uint64_t storageWrittenVersion = 0;
    std::vector<std::weak_ptr<const void>> owners;
    std::vector<Heap::ImageUse> imageUses;
    std::vector<Heap::ImageUse> tableUses;
    std::vector<Heap::Span> imageSpans;
    std::vector<std::pair<std::uint32_t, const char*>> samplerDowngrades;
};

struct StageSource {
    std::shared_ptr<const DriverDetail::ShaderSnapshot> snapshot;
    std::uint64_t address = 0;
    std::uint8_t type = 0;
    std::uint32_t resourceRegister = 0;
    std::uint32_t userDataBase = 0;
    std::uint32_t hiddenUserWords = 0;
    bool compute = false;
    bool nullPixel = false;
    bool decodesVertex = false;
    std::uint32_t mergedPointer = 0;
    bool mergedPointerRequired = false;
    bool readsIndices = false;
    bool wordsKnown = false;
    std::uint32_t wordsAt = 0;
    std::uint32_t wordCount = 0;
    std::uint32_t pointerAt = NoWord;
};

struct AtomicPointer {
    std::atomic<const void*> value{nullptr};
    AtomicPointer() = default;
    explicit AtomicPointer(const void* ptr) : value(ptr) {}
    AtomicPointer(const AtomicPointer& other) : value(other.value.load(std::memory_order_relaxed)) {}
    AtomicPointer& operator=(const AtomicPointer& other) {
        value.store(other.value.load(std::memory_order_relaxed), std::memory_order_relaxed);
        return *this;
    }
    [[nodiscard]] const void* Load() const noexcept { return value.load(std::memory_order_acquire); }
    void Store(const void* ptr) noexcept { value.store(ptr, std::memory_order_release); }
};

struct PlanStage {
    StageSource source;
    StageProgram program;
    std::vector<std::uint32_t> slots;
    std::vector<Heap::DeferredImage> deferredImages;
    StageLearn learn;
    std::shared_ptr<const Tables::Mirror> tableMap;
    bool allDirectImagesDeferred = false;
    std::vector<std::uint16_t> deferredImageIndex;
    std::vector<std::uint16_t> deferredUseIndex;
    mutable AtomicPointer gpuImagesRegistered{};
};

struct ImagePlaces {
    std::vector<std::uint16_t> images;
    std::vector<std::uint16_t> uses;
};

struct AddressWord {
    std::uint32_t position = 0;
    std::uint32_t keyMask = 0;
    PatchWord learned;
};

struct ClearWord {
    std::uint32_t position = 0;
    std::uint32_t slot = 0;
    std::uint32_t word = 0;
};

struct TargetBase {
    std::uint32_t low = NoWord;
    std::uint32_t high = NoWord;
    std::uint64_t learned = 0;
};

struct ChosenWord {
    std::uint8_t stage = 0;
    std::uint8_t word = 0;
    bool zero = false;
    std::uint32_t mask = 0;
    bool operator==(const ChosenWord&) const = default;
};

struct Choice {
    std::vector<ChosenWord> words;
    std::vector<std::pair<std::uint32_t, std::uint32_t>> patched;
    std::uint32_t vertexStages = 0;
    bool operator==(const Choice&) const = default;
};

struct Plan {
    std::uint64_t key = 0;
    Choice choice;
    std::uint64_t chosen = 0;
    bool dispatch = false;
    const char* refusal = nullptr;
    std::uint64_t until = 0;
    std::vector<PlanStage> stages;
    std::vector<std::pair<std::uint32_t, PatchWord>> compared;
    std::vector<AddressWord> addresses;
    std::vector<ClearWord> clears;
    std::array<TargetBase, TargetBases> bases{};
    std::vector<std::uint32_t> overlaps;
    std::uint32_t patchCount = 0;
    std::vector<GuestUse> targetUses;
    Bindings::Layout layout;
    std::shared_ptr<const Graphics::State> state;
    std::optional<ShaderRecompiler::ShaderComputeStageInfo> compute;
    std::array<std::uint32_t, 3> partialThreads{};
    std::uint32_t instancePatches = 0;
    std::size_t bytes = 0;
    RecordAhead::PipelineSlot pipeline;
    alignas(64) mutable std::atomic<std::uint64_t> used{0};
    mutable std::atomic<std::uint64_t> lastAccess{0};
    mutable std::atomic<bool> sleepersAsked{false};
};

struct PlanGroup {
    Choice choice;
    std::vector<std::pair<std::uint64_t, std::shared_ptr<const Plan>>> plans;
};

struct KeyPlans {
    std::vector<PlanGroup> groups;
    std::shared_ptr<const Plan> refusal;
    [[nodiscard]] std::size_t Count() const;
};

struct Found {
    std::shared_ptr<const KeyPlans> held;
    [[nodiscard]] const Plan* Refusal() const { return held != nullptr ? held->refusal.get() : nullptr; }
    [[nodiscard]] std::size_t Count() const { return held != nullptr ? held->Count() : 0u; }
};

struct Candidate {
    std::uint64_t access = 0;
    const std::shared_ptr<const Plan>* plan = nullptr;
};

using Candidates = std::vector<Candidate>;

[[nodiscard]] Found Lookup(std::uint64_t key, std::uint64_t frame);
void Choose(Plan& plan);
void Touch(const Plan& plan, std::uint64_t frame);
void Store(std::shared_ptr<const Plan> plan, std::uint64_t frame);
void EndFrame(std::uint64_t frame);
void Clear();
[[nodiscard]] std::size_t PlanCount();
[[nodiscard]] std::size_t PlanBytes();
[[nodiscard]] std::size_t EstimateBytes(const Plan& plan);
[[nodiscard]] bool SameLists(const Plan& left, const Plan& right);

using ProgramLookup = std::shared_ptr<const DriverDetail::ShaderSnapshot> (*)(const void* registry, std::uint64_t address, std::uint8_t type);
using BufferUseFunction = void (*)(const std::shared_ptr<const ShaderRecompiler::CompiledVariant>& variant, const std::shared_ptr<const ShaderRecompiler::IrResourcePlan>& plan, const ShaderRecompiler::ResourceSnapshot& snapshot, std::vector<GuestUse>& uses, std::vector<KnownBufferMemo>* knownMemo);

using ImageSpanFunction = std::optional<Heap::Span> (*)(const std::array<std::uint32_t, 8>& words);
using PickedTableFunction = Tables::PickedTable (*)(void* context, const StageProgram& program, const ReadLists::ReadList& list, std::span<const ReadLists::PickedEntry> entries);

struct StageInputs {
    std::uint64_t address = 0;
    std::uint8_t type = 0;
    std::uint32_t resourceRegister = 0;
    std::uint32_t userDataBase = 0;
    std::uint32_t hiddenUserWords = 0;
    std::uint32_t mergedPointer = 0;
    bool compute = false;
    bool nullPixel = false;
    bool countRefused = false;
    bool decoded = false;
    std::shared_ptr<const DriverDetail::ShaderSnapshot> snapshot;
    std::vector<std::uint32_t> userData;
    ShaderRecompiler::ShaderVertexStageInfo vertex;
    std::uint64_t vertexFormat = 0;
    std::vector<Graphics::DecodeRead> reads;
};

class DrawInputs {
public:
    void Begin(const DrawFacts* drawn = nullptr) {
        count = 0;
        facts = drawn;
    }
    [[nodiscard]] std::uint32_t Of(const StageSource& source, const Registers* shader, std::span<const PatchWord> patch, const void* registry, ProgramLookup lookup);
    [[nodiscard]] StageInputs& At(std::uint32_t index) { return held[index]; }
    static void DecodeVertex(StageInputs& inputs);

private:
    std::vector<StageInputs> held;
    std::uint32_t count = 0;
    const DrawFacts* facts = nullptr;
};

struct Live {
    const Operation* operation = nullptr;
    std::span<const PatchWord> patch;
    const Registers* shader = nullptr;
    const void* registry = nullptr;
    ProgramLookup lookup = nullptr;
    BufferUseFunction bufferUses = nullptr;
    ImageSpanFunction imageSpan = nullptr;
    PickedTableFunction pickedTable = nullptr;
    void* tables = nullptr;
    ReadLists::Reader reader;
    ReadLists::GuestPageCache* cache = nullptr;
    DrawInputs* inputs = nullptr;
    std::uint64_t allocationsGeneration = 0;
    std::uint64_t storageWrittenVersion = 0;
    Heap::Stamps now{};
};

[[nodiscard]] bool IsTargetAddress(std::uint32_t contextOffset);
[[nodiscard]] std::uint32_t InstancePatches(const Graphics::State& state, const DrawFacts& facts);
void LearnPatch(Plan& plan, std::span<const PatchWord> patch);
void LearnUserWords(StageSource& source, std::span<const PatchWord> patch, std::uint32_t count);
[[nodiscard]] std::optional<ImagePlaces> PlaceImages(std::span<const Heap::DeferredImage> deferred, std::span<const Heap::ImageUse> uses, std::size_t imageCount, bool writtenMove);
[[nodiscard]] bool ReadsRegisters(const Found& found);
void OverlapPattern(const ResolvedDraw& draw, std::vector<std::uint32_t>& pattern);
[[nodiscard]] Miss Gate(const Operation& operation, std::size_t patchWords, bool indirectPlans = true);
void Select(const Found& found, const Live& live, Candidates& out);
[[nodiscard]] Miss Replay(const Plan& plan, const Live& live, ResolvedDraw& out, Check& check, bool* targetsMoved = nullptr);
[[nodiscard]] Miss MissOf(ReadLists::Outcome outcome);

template <typename LockMutex, typename Enqueue, typename Push>
bool PushInOrder(LockMutex& commit, bool (*pending)(void*), void* context, const Enqueue& enqueue, const Push& push) {
    std::unique_lock lock(commit, std::try_to_lock);
    if (!lock.owns_lock() || pending(context)) {
        if (lock.owns_lock()) lock.unlock();
        enqueue();
        return false;
    }
    push();
    return true;
}

template <typename Job>
class HeldBatch {
public:
    struct Taken {
        std::vector<std::shared_ptr<Job>> ordered;
        std::vector<std::shared_ptr<Job>> work;
    };

    [[nodiscard]] bool Empty() const { return ordered.empty(); }
    [[nodiscard]] bool Full(std::size_t limit) const { return places.size() >= limit || ordered.size() >= 8u * limit; }
    [[nodiscard]] bool HasGroup() const { return hasGroup; }
    [[nodiscard]] bool SameGroup(bool dispatch, std::uint64_t key) const { return !hasGroup || (groupDispatch == dispatch && groupKey == key); }

    void Hold(std::shared_ptr<Job> job, bool works, bool dispatch = false, std::uint64_t key = 0u) {
        if (ordered.capacity() == 0u) ordered.reserve(Room);
        if (works) {
            if (!hasGroup) {
                hasGroup = true;
                groupDispatch = dispatch;
                groupKey = key;
            }
            places.push_back(ordered.size());
        }
        ordered.push_back(std::move(job));
    }

    [[nodiscard]] Taken Take() {
        Taken taken{std::exchange(ordered, {}), {}};
        taken.work.reserve(places.size());
        for (const auto place : places) taken.work.push_back(taken.ordered[place]);
        places.clear();
        hasGroup = false;
        groupDispatch = false;
        groupKey = 0u;
        return taken;
    }

private:
    static constexpr std::size_t Room = 128;

    std::vector<std::shared_ptr<Job>> ordered;
    std::vector<std::size_t> places;
    bool hasGroup = false;
    bool groupDispatch = false;
    std::uint64_t groupKey = 0u;
};

template <typename Object, std::size_t Most = 4096u>
class Recycled {
public:
    Recycled() = default;
    explicit Recycled(std::size_t most) : most(most) {}

    [[nodiscard]] std::shared_ptr<Object> Take() {
        for (std::size_t tried = 0; tried < std::min(MostPassed, kept.size()); ++tried) {
            if (next >= kept.size()) {
                next = 0;
                if (++wraps >= ShrinkEveryWraps) {
                    wraps = 0;
                    shrink();
                    if (kept.empty()) break;
                }
            }
            if (next + 4u < kept.size()) __builtin_prefetch(reinterpret_cast<const void*>(reinterpret_cast<std::uintptr_t>(kept[next + 4u].get()) - 16u), 0, 0);
            if (isFree(next)) return kept[next++];
            ++next;
        }
        if (kept.size() >= most) return std::make_shared<Object>();
        next = std::min(next, kept.size());
        kept.push_back(std::make_shared<Object>());
        std::swap(kept[next], kept.back());
        return kept[next++];
    }

    [[nodiscard]] std::size_t Kept() const { return kept.size(); }

private:
    static constexpr std::size_t LeastKept = 64;
    static constexpr std::size_t MostPassed = 4;
    static constexpr std::uint32_t ShrinkEveryWraps = 64;

    void shrink() {
        const auto size = kept.size();
        if (size <= LeastKept * 4u) return;
        const auto begin = size / 2u;
        const auto count = size / 4u;
        std::size_t idleCount = 0;
        for (std::size_t i = begin; i < begin + count; ++i) {
            if (kept[i].use_count() == 1) ++idleCount;
        }
        if (idleCount * 8u < count * 7u) return;
        std::size_t end = size;
        for (std::size_t i = begin + count; i > begin;) {
            --i;
            if (kept[i].use_count() == 1) {
                --end;
                if (i != end) kept[i] = std::move(kept[end]);
            }
        }
        kept.resize(end);
    }

    [[nodiscard]] bool isFree(std::size_t index) const {
        if (index >= kept.size() || kept[index].use_count() != 1) return false;
        std::atomic_thread_fence(std::memory_order_acquire);
        return true;
    }

    std::vector<std::shared_ptr<Object>> kept;
    std::size_t next = 0;
    std::size_t most = Most;
    std::uint32_t wraps = 0;
};

}

#endif
