#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_SRC_RESOLVE_JOBS_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_SRC_RESOLVE_JOBS_HPP

#include "prx/libSceAgcDriver/Unified/src/Resolve/Shared.hpp"

namespace AgcDriver::Unified::Resolve {

namespace {

const char* swapLaneStage(std::uint32_t queue, const char* stage) {
    auto& watch = laneWatch(queue);
    watch.queue.store(queue, std::memory_order_relaxed);
    watch.since.store(watchNow(), std::memory_order_relaxed);
    return watch.stage.exchange(stage, std::memory_order_relaxed);
}

class LaneStage {
public:
    LaneStage(std::uint32_t queue, const char* stage) : queue(queue), previous(swapLaneStage(queue, stage)), stage(stage), started(FrameTimeline::Tracing() ? FrameTimeline::SteadyNow() : 0) {}
    ~LaneStage() {
        swapLaneStage(queue, previous);
        if (started == 0 || stage[0] != 'a') return;
        constexpr std::int64_t LongWait = 50000;
        if (const auto waited = FrameTimeline::SteadyNow() - started; waited >= LongWait) FrameTimeline::TraceNamed(FrameTimeline::Event::LaneWaited, static_cast<std::uint64_t>(waited), queue, stage);
    }
    LaneStage(const LaneStage&) = delete;
    LaneStage& operator=(const LaneStage&) = delete;

private:
    std::uint32_t queue;
    const char* previous;
    const char* stage;
    std::int64_t started;
};

struct SharedBank {
    std::uint64_t version = 0;
    std::shared_ptr<const Registers> registers;
    Plans::Recycled<Registers> copies;

    [[nodiscard]] std::shared_ptr<const Registers> Of(const Registers& live, std::uint64_t now) {
        if (now == 0u) return std::make_shared<const Registers>(live);
        if (registers == nullptr || version != now) {
            registers.reset();
            auto copy = copies.Take();
            *copy = live;
            registers = std::move(copy);
            version = now;
        }
        return registers;
    }
};

struct SharedBanks {
    SharedBank context;
    SharedBank userConfig;
};

class JobState {
public:
    void Take(const QueueState& live, const BankVersions& versions, SharedBanks& shared) {
        whole.reset();
        shader.CopyValues(live.shader);
        context = shared.context.Of(live.context, versions.context);
        userConfig = shared.userConfig.Of(live.userConfig, versions.userConfig);
        indexBase = live.indexBase;
        drawIndirectBase = live.drawIndirectBase;
        dispatchIndirectBase = live.dispatchIndirectBase;
        indexBufferSize = live.indexBufferSize;
        indexType = live.indexType;
        instanceCount = live.instanceCount;
        predication = live.predication;
        sampleDumpBlocks = live.sampleDumpBlocks;
        splitRenderExtent = live.splitRenderExtent;
        splitPrepare = live.splitPrepare;
    }

    void Release() {
        context.reset();
        userConfig.reset();
        whole.reset();
    }

    [[nodiscard]] const Registers& Shader() const { return shader; }

    [[nodiscard]] const QueueState& Whole() {
        if (whole != nullptr) return *whole;
        whole = std::make_unique<QueueState>();
        auto& into = *whole;
        into.shader = shader;
        into.context = *context;
        into.userConfig = *userConfig;
        into.indexBase = indexBase;
        into.drawIndirectBase = drawIndirectBase;
        into.dispatchIndirectBase = dispatchIndirectBase;
        into.indexBufferSize = indexBufferSize;
        into.indexType = indexType;
        into.instanceCount = instanceCount;
        into.predication = predication;
        into.sampleDumpBlocks = sampleDumpBlocks;
        into.splitRenderExtent = splitRenderExtent;
        into.splitPrepare = splitPrepare;
        return into;
    }

private:
    Registers shader;
    std::shared_ptr<const Registers> context;
    std::shared_ptr<const Registers> userConfig;
    std::unique_ptr<QueueState> whole;
    std::uint64_t indexBase = 0;
    std::uint64_t drawIndirectBase = 0;
    std::uint64_t dispatchIndirectBase = 0;
    std::optional<std::uint32_t> indexBufferSize;
    std::uint32_t indexType = 0;
    std::uint32_t instanceCount = 1;
    Predication predication;
    std::uint32_t sampleDumpBlocks = AllSampleDumpBlocks;
    std::optional<std::array<std::uint32_t, 2>> splitRenderExtent;
    bool splitPrepare = false;
};

constexpr std::size_t PendingLimit = 6144;

std::size_t poolWorkers() {
    static const std::size_t workers = [] {
        return static_cast<std::size_t>(std::clamp(std::thread::hardware_concurrency() / 2u, 4u, 8u));
    }();
    return workers;
}

std::size_t pooledReplayBatch() {
    static const std::size_t batch = [] {
        return std::thread::hardware_concurrency() >= 8u ? std::size_t{16} : std::size_t{0};
    }();
    return batch;
}

struct CatchUp {
    SrwMutex mutex;
    std::map<std::uint32_t, std::pair<std::uint64_t, std::uint32_t>> lastPushed;
    std::atomic<std::uint64_t> waits{0}, timeouts{0};
};

CatchUp& catchUp() {
    static auto& state = *new CatchUp();
    return state;
}

constexpr std::uint32_t LaneQueues = 64;

bool orderingWait(const Operation& operation) {
    if (operation.kind != OpKind::Wait || operation.address == 0u || operation.function == 0u) return false;
    return operation.function != 5u || operation.value != 0u;
}

void notePushed(const Operation& operation) {
    if (operation.queue == 0u || !orderingWait(operation)) return;
    auto& state = catchUp();
    std::lock_guard lock(state.mutex);
    state.lastPushed[operation.queue] = {operation.submission, operation.packetOffset};
}

template <typename Stages, typename Program>
std::vector<EarlyResolve::Range> readsOf(const std::vector<EarlyResolve::Range>& decoded, const Stages& stages, Program program) {
    auto reads = decoded;
    for (const auto& stage : stages) {
        const StageProgram& built = program(stage);
        if (built.capture != nullptr) reads.insert(reads.end(), built.capture->snapshot.tables.ranges.begin(), built.capture->snapshot.tables.ranges.end());
    }
    return reads;
}

std::vector<EarlyResolve::Range> readsOf(const ProgramSet& programs) {
    return readsOf(programs.decodeReads, programs.stages, [](const StageProgram& stage) -> const StageProgram& { return stage; });
}

std::vector<EarlyResolve::Range> readsOf(const ResolvedDraw& resolved) {
    return readsOf(resolved.decodeReads, resolved.stages, [](const ResolvedStage& stage) -> const StageProgram& { return stage.program; });
}

struct BuildTargets {
    const Graphics::Context* context = nullptr;
    ShaderRecompiler::SpirvTarget graphics;
    ShaderRecompiler::SpirvTarget wave32;
    ShaderRecompiler::SpirvTarget wave64;
    TemplateTable* templates = nullptr;
    bool fixedSlots = false;
};

struct JobCosts {
    std::uint64_t waitedQueued = 0;
    std::uint64_t waitedBuilding = 0;
    std::uint64_t parked = 0;
    std::uint64_t readBack = 0;
    MemoryCore::FlushCosts flush;
};

struct BuiltDrawJob;

struct JobFacts {
    const DriverDetail::Submission* submission = nullptr;
    const BuildTargets* targets = nullptr;
    std::shared_ptr<EarlyDispatch> early;
    std::function<void(BuiltDrawJob&)> renew;
    bool (*replay)(void*, BuiltDrawJob&) = nullptr;
    void* replayer = nullptr;
    std::vector<std::shared_ptr<BuiltDrawJob>> followers;
    std::vector<Plans::StageLearn> learned;
    std::unique_ptr<ProgramSet> programSet;
    std::unique_ptr<JobCosts> costs;
    std::string reason;
    std::uint64_t buildNanoseconds = 0;
    std::int64_t submittedAt = 0;
    bool dispatch = false;
    bool passthrough = false;
    bool replayed = false;
    bool learn = false;
    bool built = false;
};

struct BuiltDrawJob : JobFacts {
    Loop::Item item;
    Operation& operation = item.operation;
    JobState state;
    std::vector<PatchWord> patch;
    std::atomic<std::int64_t> startedAt{0};
    std::atomic<bool> done{false};
    SrwMutex doneMutex;
    SrwCondVar doneCv;

    BuiltDrawJob() = default;
    BuiltDrawJob(const BuiltDrawJob&) = delete;
    BuiltDrawJob& operator=(const BuiltDrawJob&) = delete;

    void Renew() {
        static_cast<JobFacts&>(*this) = JobFacts{};
        patch.clear();
        startedAt.store(0, std::memory_order_relaxed);
        done.store(false, std::memory_order_relaxed);
    }

    void Release() {
        state.Release();
        early.reset();
        programSet.reset();
        learned.clear();
    }

    [[nodiscard]] ProgramSet& Programs() {
        if (programSet == nullptr) programSet = std::make_unique<ProgramSet>();
        return *programSet;
    }
    [[nodiscard]] const ProgramSet& Programs() const { return *programSet; }
};

}

struct EarlyDispatch {
    std::uint64_t program = 0;
    EarlyResolve::Witness witness;
    std::shared_ptr<BuiltDrawJob> again;
    std::shared_ptr<const ResolvedDraw> renewed;
    std::atomic<bool> done{false};
};

}

#endif
