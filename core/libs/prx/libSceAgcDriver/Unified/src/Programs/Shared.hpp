#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_SRC_PROGRAMS_SHARED_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_SRC_PROGRAMS_SHARED_HPP

#include "prx/libSceAgcDriver/Unified/include/Programs.hpp"
#include "prx/libSceAgcDriver/Unified/include/TableUpdates.hpp"
#include "prx/libSceAgcDriver/Unified/include/DrawRecorder.hpp"
#include "prx/libSceAgcDriver/Unified/include/GpuImages.hpp"
#include "prx/libSceAgcDriver/Unified/include/InterfaceHistory.hpp"
#include "prx/libSceAgcDriver/Unified/include/RouteDefaults.hpp"
#include "prx/libc/include/GuestAllocations.hpp"
#include "prx/libSceAgcDriver/Unified/include/Downgrades.hpp"
#include "prx/libSceAgcDriver/Unified/include/Events.hpp"
#include "prx/libSceAgcDriver/Unified/include/MemoryCore.hpp"
#include "prx/libSceAgcDriver/Unified/include/ReadLists.hpp"
#include "prx/libSceAgcDriver/Unified/include/Resolve.hpp"
#include "prx/libSceAgcDriver/Execution/include/Driver/Diagnostics.hpp"
#include "prx/libSceAgcDriver/Execution/include/Driver/Draw/RelocationRuns.hpp"
#include "prx/libSceAgcDriver/Execution/include/Driver/Driver.hpp"
#include "prx/libSceAgcDriver/Execution/include/Driver/Shaders/ShaderRegistry.hpp"
#include "prx/libSceAgcDriver/Execution/include/GuestMemory.hpp"
#include "prx/libSceAgcDriver/Execution/include/HostStall.hpp"
#include "prx/libSceAgcDriver/Execution/include/Pm4.hpp"
#include "prx/libSceAgcDriver/Execution/include/ShaderMemory.hpp"
#include "prx/libSceAgcDriver/Graphics/include/Draw.hpp"
#include "prx/libSceAgcDriver/Graphics/include/GuestTextureResource.hpp"
#include "prx/libSceAgcDriver/Graphics/include/ShaderInputState.hpp"
#include "prx/libSceAgcDriver/Graphics/include/Shaders.hpp"
#include "prx/libSceAgcDriver/Graphics/include/State.hpp"
#include "Optimization/ResourceMaterializer.hpp"
#include "Optimization/ShaderStageInputInfo.hpp"
#include "RdnaDecoder/RdnaInstructionDecoder.hpp"
#include "ControlFlow/RequestSerializer.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <set>
#include <stdexcept>
#include <spirv/unified1/spirv.hpp>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace AgcDriver::Unified::Resolve {

namespace {

using Stage = ShaderRecompiler::ShaderStage;

constexpr std::array<const char*, 18> MissPartNames{"buffers", "image addresses in descriptors", "samplers", "image records", "image addresses", "image descriptors", "table bases", "table words", "table pointers and codes", "uniform fill", "srt and user-data sizes", "other image descriptor words", "table counts and flags", "table read ranges", "table ranges", "registered image extents and access", "partial threads", "push offset and pixel state"};

struct CaptureMemoKey {
    const void* artifact = nullptr;
    std::uint64_t codeAddress = 0;
    std::uint32_t stage = 0;
    std::uint32_t pushOffset = 0;
    std::uint32_t pushBudget = 0;
    std::uint32_t firstUserSgpr = 0;
    std::uint32_t waveSize = 0;
    std::uint32_t userDataCount = 0;
    std::uint64_t userDataMask = 0;
    std::array<std::uint32_t, 64> userData{};
    std::uint64_t pixelHash = 0;
    std::uint64_t floatModeBits = 0;
    std::uint64_t vertexHash = 0;
    std::uint64_t computeHash = 0;

    bool operator==(const CaptureMemoKey&) const = default;
};

struct SpanDigest {
    std::uint64_t lo = 0;
    std::uint64_t hi = 0;
    bool operator==(const SpanDigest&) const = default;
};

struct WatchedSpan {
    std::uint64_t address = 0;
    std::uint64_t size = 0;
    SpanDigest digest{};
    std::int8_t baseWord = -1;
    std::uint32_t baseValue = 0;
};

struct SpanMark {
    std::atomic<std::uint64_t> mark{0};
    std::atomic<std::uint64_t> link{0};

    [[nodiscard]] static std::uint64_t Of(std::uint64_t stamp, std::uint64_t address) {
        const auto mixed = (stamp ^ (address * 0x9e3779b97f4a7c15ull)) * 0xbf58476d1ce4e5b9ull;
        return mixed != 0u ? mixed : 1u;
    }

    void Set(std::uint64_t stamp, std::uint64_t address) {
        const auto made = stamp != 0u ? Of(stamp, address) : 0u;
        link.store(address ^ made, std::memory_order_relaxed);
        mark.store(made, std::memory_order_relaxed);
    }
};

struct CaptureMemoBody {
    std::uint64_t allocationsGeneration = 0;
    std::uint64_t relocatableMask = 0;
    std::uint64_t patchWords = 0;
    std::uint64_t templateKey = 0;
    std::vector<WatchedSpan> watched;
    std::unique_ptr<SpanMark[]> marks;
    mutable std::atomic<std::uint64_t> verifiedSerial{0};
    mutable std::atomic<std::uint64_t> used{0};
    mutable std::atomic<std::uint32_t> hitCount{0};
    std::uint64_t listTried = 0;
    std::shared_ptr<const ShaderRecompiler::ResourceCapture> capture;
    std::shared_ptr<const ShaderRecompiler::RecompileResult> result;
    std::shared_ptr<const ShaderRecompiler::ResultTemplate> shape;
    ShaderRecompiler::TemplateWords words;
    std::vector<std::array<std::uint32_t, 8>> targetMerges;
};

struct CaptureMemoEntry {
    CaptureMemoKey key;
    std::size_t watchedBytes = 0;
    std::shared_ptr<const CaptureMemoBody> body;

    [[nodiscard]] bool Occupied() const { return body != nullptr; }
    [[nodiscard]] std::uint32_t Hits() const { return body->hitCount.load(std::memory_order_relaxed); }
    [[nodiscard]] std::uint64_t Used() const { return body->used.load(std::memory_order_relaxed); }
};

struct CaptureMemoTable {
    static constexpr std::size_t Sets = 8192;
    static constexpr std::size_t Ways = 4;
    static constexpr std::size_t Stripes = 64;
    static constexpr std::size_t MaskSlots = 8192;
    static constexpr std::size_t MaxTotalWatchedBytes = std::size_t{48} << 20u;
    struct ArtifactMask {
        const void* artifact = nullptr;
        std::uint64_t mask = 0;
    };
    std::array<SrwMutex, Stripes> stripes;
    std::array<SrwMutex, Stripes> maskStripes;
    std::array<std::array<CaptureMemoEntry, Ways>, Sets> sets{};
    std::array<ArtifactMask, MaskSlots> artifactMasks{};
    std::array<CaptureMemoKey, MaskSlots> lastArtifactKey{};
    std::array<std::uint64_t, MaskSlots> lastAsBase{};
    std::array<std::uint64_t, MaskSlots> lastAsValue{};
    std::atomic<std::uint64_t> clock{0};
    std::atomic<std::uint64_t> hits{0};
    std::atomic<std::uint64_t> relocatedHits{0};
    std::atomic<std::uint64_t> patchedHits{0};
    std::atomic<std::uint64_t> patchRefused{0};
    std::atomic<std::uint64_t> patchOtherShape{0};
    std::atomic<std::uint64_t> misses{0};
    std::atomic<std::uint64_t> missFirstArtifact{0};
    std::atomic<std::uint64_t> missUserData{0};
    std::atomic<std::uint64_t> missPixelHash{0};
    std::atomic<std::uint64_t> missVertexHash{0};
    std::atomic<std::uint64_t> missComputeHash{0};
    std::atomic<std::uint64_t> missOtherKey{0};
    std::atomic<std::uint64_t> udNonRefillable{0};
    std::atomic<std::uint64_t> udAsValueOnly{0};
    std::atomic<std::uint64_t> udAsBaseAndValue{0};
    std::atomic<std::uint64_t> udRelocDropped{0};
    std::atomic<std::uint64_t> udChgBaseOnly{0};
    std::atomic<std::uint64_t> udChgBaseVal{0};
    std::atomic<std::uint64_t> udChgValOnly{0};
    std::array<std::atomic<std::uint64_t>, 3> stageNanos{};
    std::array<std::atomic<std::uint64_t>, 3> stageCounts{};
    std::atomic<std::uint64_t> invalidated{0};
    std::atomic<std::uint64_t> missAllocGen{0};
    std::atomic<std::uint64_t> missWatched{0};
    std::atomic<std::uint64_t> skipCanMemo{0};
    std::atomic<std::uint64_t> skipRegions{0};
    std::atomic<std::uint64_t> skipCap{0};
    std::atomic<std::size_t> totalWatchedBytes{0};
    std::atomic<std::size_t> evictCursor{0};
    std::atomic<bool> evicting{false};
    std::atomic<std::uint64_t> evicted{0};
    std::atomic<std::chrono::steady_clock::rep> nextReport{0};
};

struct ReadListHit {
    std::shared_ptr<const ReadLists::ReadList> list;
    ReadLists::RunState state;
    ReadLists::Found found;
};

std::array<std::uint64_t, MissPartNames.size()> missParts(const ShaderRecompiler::ResourceSnapshot& snapshot);
void captureBorderColors(const QueueState& queue, ProgramSet& out);
void reportLargeTemplate(const ShaderRecompiler::ResultTemplate& shape);
void reportModuleFork(std::uint64_t codeAddress, const ShaderRecompiler::ResultTemplate& shape, const ShaderRecompiler::ResourceSnapshot& snapshot);
std::uint64_t hashCaptureMemoKey(const CaptureMemoKey& key);
SpanDigest digestBytes(const void* data, std::size_t size);
void evictCaptureMemo(CaptureMemoTable& table, std::size_t targetBytes);
void maybeReportCaptureMemo(CaptureMemoTable& table);
bool runReadLists(const ReadLists::StageKey& key, std::span<const std::uint32_t> userData, ReadListHit& hit);
void takeReadList(const ReadLists::ReadList& list, const ReadLists::RunState& state, StageProgram& stage, std::vector<std::pair<std::uint64_t, std::uint64_t>>& decodeReads);
std::shared_ptr<const ReadLists::ReadList> learnReadList(const ReadLists::StageKey& key, const std::shared_ptr<const ShaderRecompiler::ResourceCapture>& capture, std::span<const ShaderRecompiler::MemoryRegion> memory, const StageProgram& stage, std::uint64_t capturedSerial);
template <typename Lap>
bool materializeStage(const ProgramInputs& inputs, ShaderRecompiler::RecompileRequest& request, const DriverDetail::ShaderSnapshot& snapshot, std::size_t codeOffset, std::uint32_t budget, ShaderMemory& shaderMemory, ProgramSet& out, const Lap& lap, StageProgram& stage, std::string& reason);
const char* readListDifference(const StageProgram& listed, const StageProgram& full);

}

}

#endif
