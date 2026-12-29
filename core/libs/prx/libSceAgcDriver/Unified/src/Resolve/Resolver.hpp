#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_SRC_RESOLVE_RESOLVER_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_SRC_RESOLVE_RESOLVER_HPP

#include "prx/libSceAgcDriver/Unified/src/Resolve/Builders.hpp"

namespace AgcDriver::Unified::Resolve {

namespace {

class Resolver {
public:
    void Attach(const std::shared_ptr<VulkanDevice>& device);
    static DrawOffsets frontOffsets(const ProgramSet& programs);
    static std::optional<Graphics::DepthExpandPass> depthExpandOf(const QueueState& state);
    static Loop::Item loopItem(const Operation& operation, std::shared_ptr<const ResolvedDraw> resolved, const ResolveInput& state);
    void applyTableUpdate(const Operation& operation, const ResolveInput& state);

    struct PlanAttempt {
        std::shared_ptr<const ResolvedDraw> resolved;
        DrawPacks::Reference packed;
        bool learn = false;
        std::vector<PatchWord> patch;
    };
    void awaitTurn(std::uint32_t queue);
    [[nodiscard]] SharedBanks& banksFor(std::uint32_t queue);
    [[nodiscard]] std::shared_ptr<BuiltDrawJob> newJob(std::uint32_t queue);
    std::shared_ptr<BuiltDrawJob> dispatchJob(const Operation& operation, const ResolveInput& state);
    std::shared_ptr<BuiltDrawJob> drawJob(const Operation& operation, const ResolveInput& state);

    static bool poolsReplays(std::uint32_t queue) {
        return queue == 0u && pooledReplayBatch() != 0u && Plans::Enabled();
    }

    void holdDraw(const Operation& operation, const ResolveInput& state);
    bool holdMarker(const Operation& operation, const ResolveInput& state);
    void pushBehindBuilds(const Operation& operation, Loop::Item item);
    void sendHeldDraws(std::uint32_t queue);
    static bool replayHeld(void* resolver, BuiltDrawJob& job);
    std::shared_ptr<EarlyDispatch> earlyDispatch(const Operation& operation, const ResolveInput& state);
    PlanAttempt attemptDispatch(const Operation& operation, const ResolveInput& state, EarlyDispatch* early);
    bool EarlyHolds(const Loop::Item& item);
    void renewDispatch(BuiltDrawJob& job, EarlyDispatch& early);
    void Consume(const Operation& operation, const ResolveInput& state);
    void ConsumeFailed(const Operation& operation, const char* what);

    std::shared_ptr<VulkanDevice> AttachedDevice() {
        return attachedShared.load(std::memory_order_acquire);
    }

    PacketTable<ResolvedDraw>& Table() { return handoff; }
    PacketTable<ResolvedDraw>& DispatchTable() { return dispatchHandoff; }
    const Heap::VulkanHeapDevice* Device() const { return published.load(std::memory_order_acquire); }
    SurfaceAccess TrySurfaces();

    Images::SurfaceTable* SurfaceTableOf() const { return publishedSurfaces.load(std::memory_order_acquire); }

    struct DecodedSpanEntry {
        std::array<std::uint32_t, 8> words{};
        Heap::Span span{};
        bool valid = false;
    };
    static std::optional<Heap::Span> decodedSpanCached(const std::array<std::uint32_t, 8>& words);
    std::optional<Heap::Span> storageWrittenRead(const Heap::SlotRequest& request);
    std::shared_ptr<Images::Surface> BindDeferredRecord(const Heap::SlotRequest& request, std::uint32_t& slot);
    static bool StorageRecordShape(const Heap::SlotRequest& request);
    std::shared_ptr<Images::Surface> BindRecordSlot(const Heap::SlotRequest& request, std::shared_ptr<Images::Surface> record, std::uint32_t& slot, std::uint32_t layer = 0, std::uint32_t reserveSlots = 0u, bool* heapFull = nullptr);
    bool StorageHeapPressure() const noexcept;
    bool SampledHeapPressure() const noexcept;
    std::size_t SweepStorageHeap();

    void NoteStorageHeapFull() {
        static_cast<void>(noteRecordRefusal("image heap full"));
    }

private:

public:
    bool BindViewSlot(const Heap::SlotRequest& request, std::uint64_t view, std::uint32_t layout, std::shared_ptr<const void> owner, std::uint32_t& slot, std::shared_ptr<const void> viewOwner = {});
    bool BindImageSlot(const Heap::SlotRequest& request, std::uint32_t& slot, std::shared_ptr<const void>& owner);
    bool BindSamplerSlot(const Heap::SlotRequest& request, std::uint32_t& slot, std::shared_ptr<const void>& owner);

private:

    std::shared_ptr<Images::Surface> storageRecordFor(const Heap::SlotRequest& request);

    static constexpr std::size_t StaticRefusalAtomic = 0;
    static constexpr std::size_t StaticRefusalShape = 1;
    static constexpr std::size_t StaticRefusalOtherOwner = 2;
    static constexpr std::size_t StaticRefusalCount = 3;
    std::shared_ptr<Images::Surface> noteStaticRecordRefusal(std::size_t slot, const char* why);
    std::shared_ptr<Images::Surface> noteRecordRefusal(const std::string& why);

    std::array<std::atomic<std::uint64_t>, StaticRefusalCount> staticRefusalCounts{};

    std::array<std::atomic<std::uint64_t>, SampledClassCount> sampledAhead{};
    std::array<std::atomic<std::uint64_t>, SampledClassCount> sampledAtRecord{};
    std::array<std::atomic<std::uint64_t>, ChoiceCount> viewChoices{};
    SrwMutex refusalMutex;
    std::string lastRefusal;
    std::set<std::string> thrown;
    SrwMutex recordMutex;
    std::uint64_t storageRecords = 0;
    std::uint64_t storageRecordRefusals = 0;
    std::map<std::string, std::uint64_t> recordRefusalReasons;

    std::uint64_t parallelChecks = 0;
    std::uint64_t parallelMismatches = 0;
    std::uint64_t parallelMismatchesReported = 0;
    std::uint64_t dispatchMismatchesReported = 0;
    std::map<std::string, std::uint64_t> parallelMismatchKinds;
    std::chrono::steady_clock::time_point parallelReported = std::chrono::steady_clock::now();
    void checkBuiltDraw(BuiltDrawJob& job);
    std::shared_ptr<const ResolvedDraw> finishBuiltDispatch(BuiltDrawJob& job, std::vector<Plans::StageLearn>* learned = nullptr);
    std::shared_ptr<const ResolvedDraw> finishBuiltDraw(BuiltDrawJob& job, std::vector<Plans::StageLearn>* learned = nullptr);

    std::array<Plans::HeldBatch<BuiltDrawJob>, LaneQueues> heldDraws;
    std::array<Plans::Recycled<BuiltDrawJob, 2u * PendingLimit>, LaneQueues> laneJobs;
    std::array<SharedBanks, LaneQueues> sharedBanks;
    std::array<std::uint64_t, LaneQueues> tableAwaited{};
    std::array<std::uint64_t, LaneQueues> tableMissed{};
    std::array<std::optional<std::pair<std::uint64_t, std::uint32_t>>, LaneQueues> orderingWaits{};

    static std::shared_ptr<const DriverDetail::ShaderSnapshot> lookupProgram(const void* registry, std::uint64_t address, std::uint8_t type) {
        return DriverDetail::ProgramSnapshot(*static_cast<const DriverDetail::ShaderRegistry*>(registry), address, {type});
    }

    PlanAttempt attemptReplay(const Operation& operation, const ResolveInput& state, bool dispatch, bool repeated = false, const Pm4::DrawParameters* packs = nullptr);
    static void takeAttempt(BuiltDrawJob& job, PlanAttempt attempt);
    void finishReplayed(const Operation& operation, const ResolvedDraw& draw, bool dispatch);

    void pushReplayed(const Operation& operation, const ResolveInput& state, std::shared_ptr<const ResolvedDraw> resolved, bool dispatch, std::shared_ptr<EarlyDispatch> early = nullptr, DrawPacks::Reference packed = {});
    void learnPlan(const BuiltDrawJob& job, const ResolvedDraw& draw);
    bool deferBehindBuilds(const Operation& operation, const ResolveInput& state);
    void askCommit(std::uint32_t queue);
    void commitLoop();
    SrwMutex& commitMutexFor(std::uint32_t queue);
    std::shared_ptr<BuiltDrawJob> takeReady(std::uint32_t queue, std::size_t keepLimit, std::shared_ptr<BuiltDrawJob>& waitFor);

    struct LaneWaitTally {
        std::uint64_t jobs = 0;
        std::uint64_t waited = 0;
        std::uint64_t queued = 0;
        std::uint64_t build = 0;
        std::uint64_t delay = 0;
        std::uint64_t parked = 0;
        std::uint64_t slow = 0;
        std::array<std::uint64_t, PhaseCount> phases{};
        std::uint64_t readBack = 0;
        MemoryCore::FlushCosts flush;
    };
    void noteLaneWait(const BuiltDrawJob& job, std::uint64_t codeAddress);

    SrwMutex laneWaitMutex;
    std::unordered_map<std::uint64_t, LaneWaitTally> laneWaits;
    LaneWaitTally laneWaitTotals;
    std::int64_t laneWaitReported = 0;
    void commitJob(std::uint32_t queue, BuiltDrawJob& job);
    void commitReady(std::uint32_t queue);
    void awaitRoom(std::uint32_t queue, std::size_t keepLimit);
    void noteRoom(std::size_t pending);
    bool lockForCommit(std::unique_lock<SrwMutex>& commitLock, std::uint32_t queue, std::size_t keepLimit);
    void drainQueue(std::uint32_t queue, std::size_t keepLimit = 0u, bool onlyReady = false, const char* why = nullptr);
    void drainAllQueues();
    std::shared_ptr<const ResolvedDraw> resolve(const Operation& operation, const ResolveInput& state);
    std::shared_ptr<const ResolvedDraw> resolveDispatch(const Operation& operation, const ResolveInput& state);
    static void prepareAnalysis(const StageProgram& stage);
    void prepareTables(ProgramSet& programs);
    std::shared_ptr<const ResolvedDraw> resolveStages(Totals& counts, ResolvedDraw draw, ProgramSet& programs, const QueueState& queue, std::size_t beforeTargets, std::chrono::steady_clock::time_point slotsStarted, std::vector<Plans::StageLearn>* learned = nullptr);

public:
    std::string Line();

private:

    static std::uint64_t translateKnownRead(std::uint64_t address, std::uint64_t bytes, std::uint64_t removals);
    static void bufferUses(const std::shared_ptr<const ShaderRecompiler::CompiledVariant>& variantShared, const std::shared_ptr<const ShaderRecompiler::IrResourcePlan>& planShared, const ShaderRecompiler::ResourceSnapshot& snapshot, std::vector<GuestUse>& uses, std::vector<KnownBufferMemo>* knownMemo = nullptr);
    static std::uint64_t surfaceBudget(const Graphics::Context& context);
    static std::uint64_t templateBudget();

    static std::uint64_t elapsed(std::chrono::steady_clock::time_point from) {
        return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - from).count());
    }

    static void noteProgram(std::uint64_t& total, std::chrono::steady_clock::time_point from);

    template <typename Counts>
    static void noteSlots(Counts& counts, std::chrono::steady_clock::time_point from);
    void noteRefusal(const std::string& reason);

public:
    std::string TakeRefusal();

private:
    void refuse(Totals& counts, const std::string& reason);
    std::optional<Heap::ResolvedImage> image(const Heap::SlotRequest& request);
    std::optional<Heap::ResolvedImage> deferredImage(const Heap::SlotRequest& request);

    bool ownedByRecord(const Heap::SlotRequest& request) const {
        return decodedSpanCached(request.words).has_value();
    }

    void noteTargetWrites(std::span<const GuestUse> uses);
    void noteSurfaceReason(const std::string& why);
    std::optional<Heap::ResolvedImage> storageImage(const Heap::SlotRequest& request);
    std::optional<Heap::ResolvedImage> surfaceImage(const Heap::SlotRequest& request, bool& fallback);
    std::optional<Heap::ResolvedSampler> sampler(const Heap::SlotRequest& request);

    SrwMutex mutex;
    Mutex attachmentMutex;
    std::shared_ptr<VulkanDevice> attached;
    std::atomic<const VulkanDevice*> attachedDevice{nullptr};
    std::atomic<std::shared_ptr<VulkanDevice>> attachedShared;
    std::unique_ptr<Graphics::Context> context;
    ShaderRecompiler::SpirvTarget target;
    ShaderRecompiler::SpirvTarget computeWave32;
    ShaderRecompiler::SpirvTarget computeWave64;
    bool fixedSlots = false;
    std::vector<std::unique_ptr<const BuildTargets>> allTargets;
    std::atomic<const BuildTargets*> buildTargets{nullptr};
    std::unique_ptr<GpuImages::DeviceTable> gpuImages;
    std::unique_ptr<Heap::VulkanHeapDevice> heap;
    std::atomic<const Heap::VulkanHeapDevice*> published{nullptr};
    std::atomic<Heap::SlotTable*> publishedTable{nullptr};
    std::unique_ptr<Images::VulkanSurfaceDevice> surfaceDevice;
    std::unique_ptr<Images::SurfaceTable> surfaces;
    std::atomic<Images::SurfaceTable*> publishedSurfaces{nullptr};
    std::unique_ptr<Images::TargetViews> targetViews;
    std::unique_ptr<Heap::SlotTable> table;
    std::unique_ptr<Heap::Memo> memo;
    std::unique_ptr<Heap::Refill> refill;
    std::atomic<bool> hasRefill{false};
    static constexpr std::size_t FastQueueCounts = 64u;
    std::array<std::atomic<std::size_t>, FastQueueCounts> pendingQueueCounts{};
    std::array<std::atomic<std::size_t>, FastQueueCounts> inFlightQueueCounts{};
    struct InFlightRelease {
        Resolver* resolver;
        std::uint32_t queue;
        ~InFlightRelease() {
            if (queue < FastQueueCounts) resolver->inFlightQueueCounts[queue].fetch_sub(1u, std::memory_order_release);
        }
    };
    void pushPendingLocked(std::uint32_t queue, std::shared_ptr<BuiltDrawJob> job);
    SrwMutex pendingMutex;
    std::map<std::uint32_t, std::deque<std::shared_ptr<BuiltDrawJob>>> pendingBuilds;
    std::map<std::uint32_t, std::unique_ptr<SrwMutex>> commitMutexes;
    SrwMutex roomMutex;
    SrwCondVar roomCv;
    std::atomic<std::uint32_t> roomWaiters{0};
    SrwMutex commitThreadMutex;
    SrwCondVar commitThreadCv;
    std::set<std::uint32_t> commitAsked;
    bool commitThreadStarted = false;
    ProgramBuilderPool builderPool;
    std::unique_ptr<Tables::TableMirror> mirror;
    static std::size_t tableMemoBudgetBytes();
    Tables::TableResolutions resolutions{tableMemoBudgetBytes(), true, Tables::ResolutionIdleFinds};
    struct FastTableEntry {
        std::weak_ptr<const ShaderRecompiler::ResourceCapture> capture;
        const ShaderRecompiler::ResourceCapture* capturePtr = nullptr;
        const void* variantPtr = nullptr;
        std::uint64_t memoKey = 0;
        std::shared_ptr<const ShaderRecompiler::ResolvedImageTables> tables;
    };
    std::array<FastTableEntry, 256> fastTables{};
    std::uint64_t fastMisses = 0;
    struct FastLayoutEntry {
        std::uint32_t count = 0;
        std::array<decltype(StageProgram::stage), 4> stages{};
        std::array<const ShaderRecompiler::RecompileResult*, 4> results{};
        std::array<std::weak_ptr<const ShaderRecompiler::RecompileResult>, 4> owners{};
        Bindings::Layout layout;
    };
    Rectangles rectangles;
    std::array<FastLayoutEntry, 256> fastLayouts{};
    struct FastStageEntry {
        std::weak_ptr<const ShaderRecompiler::ResourceCapture> capture;
        std::weak_ptr<const ShaderRecompiler::CompiledVariant> variant;
        std::weak_ptr<const ShaderRecompiler::RecompileResult> result;
        const ShaderRecompiler::ResourceCapture* capturePtr = nullptr;
        const ShaderRecompiler::CompiledVariant* variantPtr = nullptr;
        const ShaderRecompiler::RecompileResult* resultPtr = nullptr;
        bool allowStorage = false;
        bool hasTableMap = false;
        bool gpuServed = false;
        Heap::Stamps stamps{};
        std::uint64_t storageWrittenVersion = 0;
        std::vector<GuestUse> bufferUses;
        std::vector<KnownBufferMemo> knownBuffers;
        std::vector<std::uint32_t> slots;
        std::vector<std::weak_ptr<const void>> owners;
        std::vector<Heap::DeferredImage> deferredImages;
        std::vector<Heap::ImageUse> imageUses;
        std::vector<Heap::Span> nonDeferredImageSpans;
        std::shared_ptr<const ShaderRecompiler::ResolvedImageTables> tables;
        std::vector<std::pair<std::uint32_t, const char*>> samplerDowngrades;
    };
    std::array<FastStageEntry, 2048> fastStages{};
    std::vector<Heap::ImageUse> imageUsesScratch;
    std::vector<Heap::ImageUse> tableUsesScratch;
    std::vector<Heap::SlotRequest> requestsScratch;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> heldScratch;
    TemplateTable templates{templateBudget()};
    PacketTable<ResolvedDraw> handoff;
    PacketTable<ResolvedDraw> dispatchHandoff;
    Totals totals;
    Totals dispatchTotals;
    std::set<std::string> seenReasons;
    std::set<std::string> seenSurfaceReasons;
    struct RangePairHash {
        std::size_t operator()(const std::pair<std::uint64_t, std::uint64_t>& range) const noexcept {
            const auto h = range.first * 0x9e3779b97f4a7c15ull ^ (range.second * 0xc2b2ae3d27d4eb4full);
            return static_cast<std::size_t>(h ^ (h >> 32u));
        }
    };
    SrwMutex writtenTargetsMutex;
    std::unordered_set<std::pair<std::uint64_t, std::uint64_t>, RangePairHash> writtenTargets;
    SrwMutex storageWrittenMutex;
    std::map<std::uint64_t, std::uint64_t> storageWritten;
    std::atomic<std::uint64_t> storageWrittenVersion{0};
    std::map<std::string, std::uint64_t> surfaceReasons;
    bool firstBuilt = false;
    bool firstImage = false;
};

}

}

#endif
