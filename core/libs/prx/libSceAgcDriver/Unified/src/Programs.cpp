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
using Role = ShaderRecompiler::ProgramRole;

ShaderMemory::PendingWrite nothingPending(std::uint64_t, std::size_t, std::span<std::byte>) {
    return ShaderMemory::PendingWrite::None;
}

constexpr std::array<const char*, 18> MissPartNames{"buffers", "image addresses in descriptors", "samplers", "image records", "image addresses", "image descriptors", "table bases", "table words", "table pointers and codes", "uniform fill", "srt and user-data sizes", "other image descriptor words", "table counts and flags", "table read ranges", "table ranges", "registered image extents and access", "partial threads", "push offset and pixel state"};

std::array<std::uint64_t, MissPartNames.size()> missParts(const ShaderRecompiler::ResourceSnapshot& snapshot) {
    std::array<std::uint64_t, MissPartNames.size()> parts{};
    const auto mix = [](std::uint64_t& hash, std::uint64_t value) {
        hash ^= value;
        hash *= 0x100000001b3ull;
    };
    const auto descriptors = [&](std::uint64_t& hash, const std::vector<ShaderRecompiler::DescriptorValue>& values) {
        mix(hash, values.size());
        for (const auto& value : values) {
            for (std::uint32_t index = 0; index < value.dwordCount && index < value.dwords.size(); ++index) mix(hash, value.dwords[index]);
        }
    };
    descriptors(parts[0], snapshot.buffers);
    mix(parts[11], snapshot.images.size());
    for (const auto& value : snapshot.images) {
        if (value.dwordCount == 0u) continue;
        mix(parts[1], value.dwords[0]);
        mix(parts[1], value.dwords[1] & 0xffu);
        if (value.dwordCount > 1u) mix(parts[11], value.dwords[1] & ~0xffu);
        for (std::uint32_t index = 2; index < value.dwordCount && index < value.dwords.size(); ++index) mix(parts[11], value.dwords[index]);
    }
    descriptors(parts[2], snapshot.samplers);
    for (const auto& view : snapshot.registeredImages) {
        mix(parts[3], view.record);
        mix(parts[3], view.backingSerial);
        mix(parts[4], view.address);
        mix(parts[4], view.rangeAddress);
        mix(parts[4], view.allocationAddress);
        for (const auto word : view.provenance.dwords) mix(parts[5], word);
        for (const auto word : view.effective.dwords) mix(parts[5], word);
        mix(parts[15], view.resource);
        mix(parts[15], view.rangeBytes);
        mix(parts[15], view.allocationBytes);
        mix(parts[15], (view.hasRange ? 1u : 0u) | (view.readable ? 2u : 0u) | (view.writable ? 4u : 0u) | (view.gpu ? 8u : 0u));
    }
    const auto table = [&](const ShaderRecompiler::ImageTableColumnSnapshot& column) {
        mix(parts[6], column.base);
        mix(parts[6], column.size);
        mix(parts[7], column.words.Hash());
        mix(parts[8], column.pointers.Hash());
        mix(parts[8], column.codes.Hash());
        mix(parts[12], column.records);
        mix(parts[12], column.keys);
        mix(parts[12], column.fault);
        mix(parts[12], (column.outside ? 1u : 0u) | (column.nested ? 2u : 0u) | (column.pointerKeyed ? 4u : 0u));
        mix(parts[13], column.readRanges.Hash());
    };
    mix(parts[12], snapshot.tables.shader);
    for (const auto& column : snapshot.tables.tables) table(column);
    for (const auto& column : snapshot.tables.nested) table(column);
    for (const auto& [base, size] : snapshot.tables.ranges) {
        mix(parts[14], base);
        mix(parts[14], size);
    }
    mix(parts[9], static_cast<std::uint64_t>(snapshot.uniformFill.kind));
    mix(parts[9], snapshot.uniformFill.value);
    mix(parts[10], snapshot.flattenedSrt.size());
    mix(parts[10], snapshot.userData.size());
    return parts;
}

void captureBorderColors(const QueueState& queue, ProgramSet& out) {
    out.borderColors.clear();
    for (const auto& stage : out.stages) {
        if (!stage.result->directHeap || stage.capture->snapshot.samplers.empty()) continue;
        const auto& samplers = stage.capture->snapshot.samplers;
        for (const auto& binding : stage.variant->info.bindings.descriptors) {
            if (binding.kind != ShaderRecompiler::DescriptorBindingKind::Samplers) continue;
            for (const auto resource : binding.resources) {
                if (resource >= samplers.size()) continue;
                const auto index = Graphics::BorderColorTableIndex(std::span(samplers[resource].dwords).first(4));
                if (!index || std::ranges::any_of(out.borderColors, [&](const auto& entry) { return entry.first == *index; })) continue;
                const auto base = stage.stage == Stage::Compute
                    ? Graphics::BorderColorTableBase(queue.userConfig, Graphics::ComputeBorderColorBase)
                    : Graphics::BorderColorTableBase(queue.context, Graphics::GraphicsBorderColorBase);
                if (!base) throw std::runtime_error("sampler reads border color table entry " + std::to_string(*index) + ", but the table base register was never written");
                const auto address = Graphics::BorderColorTableEntry(*base, *index);
                Graphics::BorderColor color{};
                const GuestMemory::ReadSiteScope site(GuestMemory::ReadSite::Capture);
                GuestMemory::Read(address, std::as_writable_bytes(std::span(color)), 4);
                out.decodeReads.emplace_back(address, sizeof(color));
                out.borderColors.emplace_back(*index, color);
            }
        }
    }
}

constexpr std::size_t CaptureReadLimitBytes = 64u << 10u;

void appendMaterializedReads(std::span<const ShaderRecompiler::MemoryRegion> memory, std::size_t from, std::vector<std::pair<std::uint64_t, std::uint64_t>>& reads) {
    for (std::size_t index = from; index < memory.size(); ++index) {
        const auto& region = memory[index];
        if (region.guestAddress == 0u || region.bytes.empty() || region.bytes.size() > CaptureReadLimitBytes) continue;
        reads.emplace_back(region.guestAddress, static_cast<std::uint64_t>(region.bytes.size()));
    }
}

bool readOnlyDepthBoundsCompare() {
    static const bool enabled = [] {
        const auto* value = std::getenv("APS5_READONLY_DEPTH_BOUNDS_COMPARE");
        return value != nullptr && std::string_view(value) == "1";
    }();
    return enabled;
}

template <typename T>
std::uint64_t capacityBytes(const std::vector<T>& values) {
    return static_cast<std::uint64_t>(values.capacity()) * sizeof(T);
}

void reportLargeTemplate(const ShaderRecompiler::ResultTemplate& shape) {
    static std::atomic<bool> reported{false};
    const auto bytes = ShaderRecompiler::ResultTemplateBytes(shape);
    if (bytes < (256u << 10u) || reported.exchange(true)) return;
    const auto& result = *shape.result;
    std::uint64_t descriptors = 0;
    std::uint64_t largestBinding = 0;
    for (const auto& binding : result.bindings) {
        descriptors += capacityBytes(binding.guestDescriptor);
        largestBinding = std::max<std::uint64_t>(largestBinding, binding.guestDescriptor.size());
    }
    std::uint64_t readRanges = capacityBytes(result.imageTableReadRanges);
    for (const auto& ranges : result.imageTableReadRanges) readRanges += capacityBytes(ranges);
    std::fprintf(stderr, "[recode-resolve] first large template: %llu bytes; %zu bindings, descriptor words %llu bytes (largest %llu words), push %zu, table poison %llu, table ranges %llu, table read ranges %llu, vertex patches %llu, runtime images %llu, fragment parameters %llu, vertex attributes %llu\n", static_cast<unsigned long long>(bytes), result.bindings.size(), static_cast<unsigned long long>(descriptors), static_cast<unsigned long long>(largestBinding), result.pushConstants.size(), static_cast<unsigned long long>(capacityBytes(result.imageTablePoison)), static_cast<unsigned long long>(capacityBytes(result.imageTableRanges)), static_cast<unsigned long long>(readRanges), static_cast<unsigned long long>(capacityBytes(result.vertexInputPatches)), static_cast<unsigned long long>(capacityBytes(result.runtimeImageResources)), static_cast<unsigned long long>(capacityBytes(result.fragmentParameters)), static_cast<unsigned long long>(capacityBytes(result.vertexAttributes)));
}

struct ForkSeen {
    std::vector<std::uint64_t> modules;
    ShaderRecompiler::ResourceSnapshot last;
};

void appendDescriptorChanges(std::string& line, const char* kind, const std::vector<ShaderRecompiler::DescriptorValue>& before, const std::vector<ShaderRecompiler::DescriptorValue>& after, std::uint32_t& shown) {
    if (before.size() != after.size()) {
        line += " " + std::string(kind) + "s " + std::to_string(before.size()) + "->" + std::to_string(after.size());
        return;
    }
    for (std::size_t index = 0; index < after.size(); ++index) {
        const auto& a = before[index];
        const auto& b = after[index];
        for (std::uint32_t word = 0; word < std::max(a.dwordCount, b.dwordCount) && word < b.dwords.size(); ++word) {
            if (a.dwords[word] == b.dwords[word]) continue;
            if (shown++ >= 8u) return;
            char text[96];
            std::snprintf(text, sizeof(text), " %s%zu.w%u %08x->%08x", kind, index, word, a.dwords[word], b.dwords[word]);
            line += text;
        }
    }
}

void reportModuleFork(std::uint64_t codeAddress, const ShaderRecompiler::ResultTemplate& shape, const ShaderRecompiler::ResourceSnapshot& snapshot) {
    if (!Downgrades::Active() || shape.result == nullptr) return;
    static std::mutex mutex;
    static std::unordered_map<std::uint64_t, ForkSeen> seen;
    static std::uint32_t lines = 0;
    const auto module = shape.result->spirv.ContentHash().low;
    std::lock_guard lock(mutex);
    auto& entry = seen[codeAddress];
    const bool known = std::ranges::find(entry.modules, module) != entry.modules.end();
    if (!known && !entry.modules.empty() && lines < 400u) {
        ++lines;
        std::string line;
        std::uint32_t shown = 0;
        appendDescriptorChanges(line, "image", entry.last.images, snapshot.images, shown);
        appendDescriptorChanges(line, "sampler", entry.last.samplers, snapshot.samplers, shown);
        appendDescriptorChanges(line, "buffer", entry.last.buffers, snapshot.buffers, shown);
        if (entry.last.registeredImages.size() != snapshot.registeredImages.size()) line += " registered " + std::to_string(entry.last.registeredImages.size()) + "->" + std::to_string(snapshot.registeredImages.size());
        if (entry.last.userData != snapshot.userData) line += " userData";
        if (entry.last.flattenedSrt != snapshot.flattenedSrt) line += " flattenedSrt";
        std::fprintf(stderr, "[recode-module-fork] %016llx module %zu %016llx:%s\n", static_cast<unsigned long long>(Downgrades::ProgramHash(codeAddress)), entry.modules.size() + 1u, static_cast<unsigned long long>(module), line.empty() ? " no descriptor word differs" : line.c_str());
    }
    if (!known) entry.modules.push_back(module);
    entry.last = snapshot;
}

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

std::uint64_t hashCaptureMemoKey(const CaptureMemoKey& key) {
    std::uint64_t hash = 14695981039346656037ull;
    const auto mix = [&](std::uint64_t value) {
        hash ^= value;
        hash *= 1099511628211ull;
    };
    mix(reinterpret_cast<std::uintptr_t>(key.artifact));
    mix(key.codeAddress);
    mix((static_cast<std::uint64_t>(key.stage) << 32u) | key.pushOffset);
    mix((static_cast<std::uint64_t>(key.pushBudget) << 32u) | key.firstUserSgpr);
    mix((static_cast<std::uint64_t>(key.waveSize) << 32u) | key.userDataCount);
    mix(key.userDataMask);
    for (std::uint32_t i = 0; i < key.userDataCount; ++i) mix(key.userData[i]);
    mix(key.pixelHash);
    mix(key.floatModeBits);
    mix(key.vertexHash);
    mix(key.computeHash);
    return hash;
}

struct SpanDigest {
    std::uint64_t lo = 0;
    std::uint64_t hi = 0;
    bool operator==(const SpanDigest&) const = default;
};

SpanDigest digestBytes(const void* data, std::size_t size) {
    if (size <= 16u) {
        SpanDigest raw{};
        if (size != 0u) std::memcpy(&raw, data, size);
        return raw;
    }
    const auto* ptr = static_cast<const std::byte*>(data);
    std::uint64_t h0 = 0x9e3779b97f4a7c15ull ^ size;
    std::uint64_t h1 = 0xbf58476d1ce4e5b9ull ^ (size * 0x94d049bb133111ebull);
    std::uint64_t h2 = 0x94d049bb133111ebull ^ (size * 0x9e3779b97f4a7c15ull);
    std::uint64_t h3 = 0x517cc1b727220a95ull ^ (size * 0xbf58476d1ce4e5b9ull);
    std::size_t offset = 0;
    while (offset + 32u <= size) {
        std::uint64_t w0 = 0, w1 = 0, w2 = 0, w3 = 0;
        std::memcpy(&w0, ptr + offset, 8u);
        std::memcpy(&w1, ptr + offset + 8u, 8u);
        std::memcpy(&w2, ptr + offset + 16u, 8u);
        std::memcpy(&w3, ptr + offset + 24u, 8u);
        h0 = (h0 ^ w0) * 0x9e3779b185ebca87ull;
        h1 = (h1 ^ w1) * 0xc2b2ae3d27d4eb4full;
        h2 = (h2 ^ w2) * 0x165667b19e3779f9ull;
        h3 = (h3 ^ w3) * 0x85ebca77c2b2ae63ull;
        offset += 32u;
    }
    while (offset + 8u <= size) {
        std::uint64_t word = 0;
        std::memcpy(&word, ptr + offset, 8u);
        h0 = (h0 ^ word) * 0x9e3779b185ebca87ull;
        offset += 8u;
    }
    if (offset < size) {
        std::uint64_t tail = 0;
        std::memcpy(&tail, ptr + offset, size - offset);
        h1 = (h1 ^ tail) * 0xc2b2ae3d27d4eb4full;
    }
    h0 ^= h2 ^ (h0 >> 29u);
    h1 ^= h3 ^ (h1 >> 31u);
    h0 *= 0xff51afd7ed558ccdull;
    h1 *= 0xbf58476d1ce4e5b9ull;
    h0 ^= h0 >> 33u;
    h1 ^= h1 >> 27u;
    return {h0, h1};
}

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

CaptureMemoTable& captureMemoTable() {
    static auto* table = new CaptureMemoTable();
    return *table;
}

std::uint64_t lookupArtifactMask(CaptureMemoTable& table, const void* artifact, std::uint64_t fallback) {
    const auto maskSlot = static_cast<std::size_t>((reinterpret_cast<std::uintptr_t>(artifact) * 11400714819323198485ull) >> 51u) & (CaptureMemoTable::MaskSlots - 1u);
    std::lock_guard lock(table.maskStripes[maskSlot & (CaptureMemoTable::Stripes - 1u)]);
    const auto& entry = table.artifactMasks[maskSlot];
    return entry.artifact == artifact ? entry.mask : fallback;
}

std::uint64_t updateArtifactMask(CaptureMemoTable& table, const void* artifact, std::uint64_t mask) {
    const auto maskSlot = static_cast<std::size_t>((reinterpret_cast<std::uintptr_t>(artifact) * 11400714819323198485ull) >> 51u) & (CaptureMemoTable::MaskSlots - 1u);
    std::lock_guard lock(table.maskStripes[maskSlot & (CaptureMemoTable::Stripes - 1u)]);
    auto& entry = table.artifactMasks[maskSlot];
    if (entry.artifact == artifact) entry.mask |= mask;
    else entry = {artifact, mask};
    return entry.mask;
}

void evictCaptureMemo(CaptureMemoTable& table, std::size_t targetBytes) {
    if (table.evicting.exchange(true, std::memory_order_acq_rel)) return;
    struct ResetGuard {
        std::atomic<bool>& flag;
        ~ResetGuard() { flag.store(false, std::memory_order_release); }
    } reset{table.evicting};
    for (int pass = 0; pass < 3 && table.totalWatchedBytes.load(std::memory_order_relaxed) > targetBytes; ++pass) {
        const auto nowClock = table.clock.load(std::memory_order_relaxed);
        for (std::size_t step = 0; step < CaptureMemoTable::Stripes && table.totalWatchedBytes.load(std::memory_order_relaxed) > targetBytes; ++step) {
            const auto stripe = table.evictCursor.fetch_add(1u, std::memory_order_relaxed) & (CaptureMemoTable::Stripes - 1u);
            std::size_t freedBytes = 0;
            std::uint64_t freedEntries = 0;
            std::vector<std::shared_ptr<const CaptureMemoBody>> freed;
            const auto release = [&](CaptureMemoEntry& way) {
                freedBytes += way.watchedBytes;
                ++freedEntries;
                freed.push_back(std::move(way.body));
                way = CaptureMemoEntry{};
            };
            {
                std::lock_guard lock(table.stripes[stripe]);
                for (std::size_t slot = stripe; slot < CaptureMemoTable::Sets; slot += CaptureMemoTable::Stripes) {
                    auto& ways = table.sets[slot];
                    if (pass == 0) {
                        for (auto& way : ways) {
                            if (way.Occupied() && way.Hits() == 0u && way.Used() + 8192u < nowClock) release(way);
                        }
                    } else if (pass == 1) {
                        for (auto& way : ways) {
                            if (way.Occupied() && way.Used() + 65536u < nowClock) release(way);
                        }
                    } else {
                        CaptureMemoEntry* victim = nullptr;
                        for (auto& way : ways) {
                            if (!way.Occupied()) continue;
                            if (victim == nullptr || ((way.Hits() == 0u) != (victim->Hits() == 0u) ? (way.Hits() == 0u) : (way.Used() < victim->Used()))) {
                                victim = &way;
                            }
                        }
                        if (victim != nullptr) release(*victim);
                    }
                }
            }
            if (freedBytes != 0u) table.totalWatchedBytes.fetch_sub(freedBytes, std::memory_order_relaxed);
            if (freedEntries != 0u) table.evicted.fetch_add(freedEntries, std::memory_order_relaxed);
        }
    }
}

std::atomic<std::uint64_t>& laneFlips() {
    static std::atomic<std::uint64_t> flips{0};
    return flips;
}

void maybeReportCaptureMemo(CaptureMemoTable& table) {
    const auto now = std::chrono::steady_clock::now().time_since_epoch().count();
    auto due = table.nextReport.load(std::memory_order_relaxed);
    if (now < due || !table.nextReport.compare_exchange_strong(due, now + std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::seconds(10)).count(), std::memory_order_relaxed)) return;
    {
        std::array<double, 3> average{};
        std::array<std::uint64_t, 3> counts{};
        for (std::size_t outcome = 0; outcome < 3; ++outcome) {
            counts[outcome] = table.stageCounts[outcome].exchange(0, std::memory_order_relaxed);
            const auto nanos = table.stageNanos[outcome].exchange(0, std::memory_order_relaxed);
            average[outcome] = counts[outcome] == 0u ? 0.0 : static_cast<double>(nanos) / static_cast<double>(counts[outcome]) / 1000.0;
        }
        std::fprintf(stderr, "[recode-stage-outcomes] since the last report: memo hits %llu at %.1f us, misses %llu at %.1f us, unmemoized %llu at %.1f us per stage\n", static_cast<unsigned long long>(counts[0]), average[0], static_cast<unsigned long long>(counts[1]), average[1], static_cast<unsigned long long>(counts[2]), average[2]);
    }
    std::fprintf(stderr, "[recode-capture-memo] hits %llu (relocated %llu, patched %llu, %llu of them with another template, patch refused %llu) misses %llu invalidated %llu (allocGen %llu watched %llu) evicted %llu skipped (canMemo %llu regions %llu cap %llu) watched %.1f MiB; missWhy (first %llu ud %llu px %llu vx %llu cs %llu other %llu); udStore (nonRefill %llu valOnly %llu baseVal %llu relocDrop %llu); udChg (baseOnly %llu baseVal %llu valOnly %llu)\n", static_cast<unsigned long long>(table.hits.load(std::memory_order_relaxed)), static_cast<unsigned long long>(table.relocatedHits.load(std::memory_order_relaxed)), static_cast<unsigned long long>(table.patchedHits.load(std::memory_order_relaxed)), static_cast<unsigned long long>(table.patchOtherShape.load(std::memory_order_relaxed)), static_cast<unsigned long long>(table.patchRefused.load(std::memory_order_relaxed)), static_cast<unsigned long long>(table.misses.load(std::memory_order_relaxed)), static_cast<unsigned long long>(table.invalidated.load(std::memory_order_relaxed)), static_cast<unsigned long long>(table.missAllocGen.load(std::memory_order_relaxed)), static_cast<unsigned long long>(table.missWatched.load(std::memory_order_relaxed)), static_cast<unsigned long long>(table.evicted.load(std::memory_order_relaxed)), static_cast<unsigned long long>(table.skipCanMemo.load(std::memory_order_relaxed)), static_cast<unsigned long long>(table.skipRegions.load(std::memory_order_relaxed)), static_cast<unsigned long long>(table.skipCap.load(std::memory_order_relaxed)), static_cast<double>(table.totalWatchedBytes.load(std::memory_order_relaxed)) / (1024.0 * 1024.0), static_cast<unsigned long long>(table.missFirstArtifact.load(std::memory_order_relaxed)), static_cast<unsigned long long>(table.missUserData.load(std::memory_order_relaxed)), static_cast<unsigned long long>(table.missPixelHash.load(std::memory_order_relaxed)), static_cast<unsigned long long>(table.missVertexHash.load(std::memory_order_relaxed)), static_cast<unsigned long long>(table.missComputeHash.load(std::memory_order_relaxed)), static_cast<unsigned long long>(table.missOtherKey.load(std::memory_order_relaxed)), static_cast<unsigned long long>(table.udNonRefillable.load(std::memory_order_relaxed)), static_cast<unsigned long long>(table.udAsValueOnly.load(std::memory_order_relaxed)), static_cast<unsigned long long>(table.udAsBaseAndValue.load(std::memory_order_relaxed)), static_cast<unsigned long long>(table.udRelocDropped.load(std::memory_order_relaxed)), static_cast<unsigned long long>(table.udChgBaseOnly.load(std::memory_order_relaxed)), static_cast<unsigned long long>(table.udChgBaseVal.load(std::memory_order_relaxed)), static_cast<unsigned long long>(table.udChgValOnly.load(std::memory_order_relaxed)));
}

ReadLists::StageKey readListKey(const CaptureMemoKey& key) {
    ReadLists::StageKey stageKey;
    stageKey.words = {reinterpret_cast<std::uintptr_t>(key.artifact), key.codeAddress, (static_cast<std::uint64_t>(key.stage) << 32u) | key.pushOffset, (static_cast<std::uint64_t>(key.pushBudget) << 32u) | key.firstUserSgpr, (static_cast<std::uint64_t>(key.waveSize) << 32u) | key.userDataCount, key.pixelHash, key.floatModeBits, key.vertexHash, key.computeHash, 0u, 0u, 0u};
    return stageKey;
}

struct ReadListHit {
    std::shared_ptr<const ReadLists::ReadList> list;
    ReadLists::RunState state;
};

int readListMissRank(ReadLists::Count count) {
    switch (count) {
        case ReadLists::Count::GpuOwned: return 6;
        case ReadLists::Count::Unreadable: return 5;
        case ReadLists::Count::ImageMoved: return 4;
        case ReadLists::Count::Allocations: return 3;
        case ReadLists::Count::KeyChanged: return 2;
        case ReadLists::Count::Ineligible: return 1;
        default: return 0;
    }
}

bool runReadLists(const ReadLists::StageKey& key, std::span<const std::uint32_t> userData, ReadListHit& hit) {
    const auto start = std::chrono::steady_clock::now();
    const auto finish = [&](ReadLists::Count count) {
        ReadLists::Note(count);
        ReadLists::NoteRun(static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count()));
    };
    ReadLists::Note(ReadLists::Count::Stages);
    const auto found = ReadLists::Lookup(key);
    auto miss = ReadLists::Count::NoList;
    bool guardChanged = false;
    ReadLists::GuestPageCache cache;
    const auto reader = ReadLists::GuestReader(&cache);
    for (std::size_t index = 0; index < found.count; ++index) {
        const auto& list = found.lists[index];
        auto cause = ReadLists::Count::Ineligible;
        if (list->shape != nullptr && list->registeredImages && list->allocationsGeneration != GuestAllocations::GuestAllocationsGeneration_nid_postfix()) {
            cause = ReadLists::Count::Allocations;
        } else if (list->shape != nullptr) {
            cache = {};
            const auto outcome = ReadLists::Run(*list, userData, reader, hit.state, true);
            if (outcome == ReadLists::Outcome::Hit) {
                ReadLists::Touch(*list);
                hit.list = list;
                if (hit.state.changed) ReadLists::Note(ReadLists::Count::PatchedHits);
                finish(ReadLists::Count::Hits);
                return true;
            }
            cause = ReadLists::CountOf(outcome);
            guardChanged = guardChanged || (outcome == ReadLists::Outcome::KeyChanged && hit.state.guardChanged);
        }
        if (readListMissRank(cause) > readListMissRank(miss)) miss = cause;
    }
    if (miss == ReadLists::Count::KeyChanged && guardChanged) ReadLists::Note(ReadLists::Count::GuardChanged);
    finish(miss);
    return false;
}

void takeReadList(const ReadLists::ReadList& list, const ReadLists::RunState& state, StageProgram& stage, std::vector<std::pair<std::uint64_t, std::uint64_t>>& decodeReads) {
    if (state.changed) {
        auto capture = std::make_shared<ShaderRecompiler::ResourceCapture>();
        capture->plan = list.capture->plan;
        capture->source = list.capture->source;
        capture->snapshot = list.capture->snapshot;
        capture->userDataUse.asBase = list.capture->userDataUse.asBase;
        capture->userDataUse.asValue = list.capture->userDataUse.asValue;
        capture->userDataUse.asComputed = list.capture->userDataUse.asComputed;
        ReadLists::Apply(list, state, capture->snapshot);
        ShaderRecompiler::RefillTemplate(*list.templateShape, capture->snapshot, stage.words);
        stage.capture = std::move(capture);
    } else {
        stage.capture = list.capture;
        stage.words = list.words;
    }
    stage.result = list.result;
    stage.variant = list.variant;
    stage.shape = list.templateShape;
    stage.targetMerges = list.targetMerges;
    ReadLists::AppendReads(list, state, decodeReads);
}

void takeReadListHit(const ReadListHit& hit, StageProgram& stage, std::vector<std::pair<std::uint64_t, std::uint64_t>>& decodeReads) {
    takeReadList(*hit.list, hit.state, stage, decodeReads);
}

const char* readListDifference(const StageProgram& listed, const StageProgram& full) {
    if (listed.capture == nullptr || full.capture == nullptr) return "capture presence";
    const auto& a = listed.capture->snapshot;
    const auto& b = full.capture->snapshot;
    if (a.buffers != b.buffers) return "buffer descriptors";
    if (a.knownBuffers != b.knownBuffers) return "known buffers";
    if (a.images != b.images) return "image descriptors";
    if (a.samplers != b.samplers) return "sampler descriptors";
    if (a.flattenedSrt != b.flattenedSrt) return "flattened resource table";
    if (a.userData != b.userData) return "user data";
    if (a.registeredImages != b.registeredImages) return "registered images";
    if (!(a.uniformFill == b.uniformFill)) return "uniform fill";
    if (a.srtPoison.size() != b.srtPoison.size() || a.nullRootReads != b.nullRootReads) return "poisoned reads";
    if (!(a.tables == b.tables)) return "image tables";
    if (listed.result != full.result && (listed.result == nullptr || full.result == nullptr || !(listed.result->spirv.ContentHash() == full.result->spirv.ContentHash()))) return "module";
    if (listed.words.pushConstants != full.words.pushConstants) return "push constants";
    if (listed.words.bindings != full.words.bindings) return "binding words";
    if (listed.words.poisonedSrtReads != full.words.poisonedSrtReads) return "poisoned SRT reads";
    if (listed.targetMerges != full.targetMerges) return "target merges";
    return nullptr;
}

void verifyReadList(const ReadListHit& hit, const StageProgram& full, std::uint64_t codeAddress) {
    StageProgram listed;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> reads;
    takeReadListHit(hit, listed, reads);
    ReadLists::Note(ReadLists::Count::VerifyCompared);
    if (const auto* difference = readListDifference(listed, full); difference != nullptr) {
        ReadLists::Note(ReadLists::Count::VerifyMismatches);
        Downgrades::Note(codeAddress, Downgrades::Kind::ReadListMismatch, hit.state.changed ? 1u : 0u, difference);
    }
}

std::shared_ptr<const ReadLists::ReadList> learnReadList(const ReadLists::StageKey& key, const std::shared_ptr<const ShaderRecompiler::ResourceCapture>& capture, std::span<const ShaderRecompiler::MemoryRegion> memory, const StageProgram& stage, std::uint64_t capturedSerial) {
    const auto refuse = [&](const char* reason, bool compiled) -> std::shared_ptr<const ReadLists::ReadList> {
        if (compiled) ReadLists::NoteCompileRefused(reason);
        else ReadLists::NoteIneligible(reason);
        ReadLists::Store(key, std::make_shared<ReadLists::ReadList>());
        return nullptr;
    };
    if (stage.shape == nullptr || !stage.shape->refillable) return refuse("template not refillable", false);
    if (const auto* reason = ReadLists::Ineligible(capture->snapshot); reason != nullptr) return refuse(reason, false);
    const char* refusal = nullptr;
    const bool gpuTables = stage.variant != nullptr && capture->snapshot.tables.tables.empty() && GpuImages::Served(stage.result.get(), stage.variant->info);
    const auto shape = ReadLists::ShapeFor(capture->plan, static_cast<std::uint32_t>(capture->snapshot.userData.size()), refusal, gpuTables);
    if (shape == nullptr) return refuse(refusal, false);
    auto list = ReadLists::Compile(shape, capture->snapshot.userData, memory, &capture->snapshot, refusal, capturedSerial);
    if (list == nullptr) return refuse(refusal, true);
    list->variant = stage.variant;
    list->capture = capture;
    list->result = stage.result;
    list->templateShape = stage.shape;
    list->words = stage.words;
    list->targetMerges = stage.targetMerges;
    if (!capture->snapshot.registeredImages.empty()) list->registeredImages = true;
    list->allocationsGeneration = capture->snapshot.imageAllocationGeneration;
    ReadLists::Note(ReadLists::Count::Compiles);
    if (!shape->graph.blocks.empty()) ReadLists::Note(ReadLists::Count::Guarded);
    if (gpuTables) {
        if (auto* table = GpuImages::Installed(); table != nullptr) table->NoteEligible(true, false);
    }
    std::shared_ptr<const ReadLists::ReadList> learned = std::move(list);
    ReadLists::Store(key, learned);
    return learned;
}

struct PreparedMemoEntry {
    DriverDetail::SharedCode code;
    std::size_t codeOffset = 0;
    std::uint64_t codeAddress = 0;
    ShaderRecompiler::BindingLayout layout;
    std::shared_ptr<const ShaderRecompiler::SourceHandle> handle;
};

std::array<std::atomic<std::uint64_t>, 65536>& preparedSeen() {
    static auto& table = *new std::array<std::atomic<std::uint64_t>, 65536>{};
    return table;
}

bool shaderPreparedBefore(std::uint64_t keyHash) {
    const auto tag = keyHash != 0u ? keyHash : 1u;
    return preparedSeen()[(tag ^ (tag >> 16u)) & 65535u].load(std::memory_order_relaxed) == tag;
}

void noteShaderPrepared(std::uint64_t keyHash) {
    const auto tag = keyHash != 0u ? keyHash : 1u;
    preparedSeen()[(tag ^ (tag >> 16u)) & 65535u].store(tag, std::memory_order_relaxed);
}

std::shared_ptr<const ShaderRecompiler::SourceHandle> prepareShader(const ShaderRecompiler::RecompileRequest& request, const DriverDetail::ShaderSnapshot& snapshot, std::size_t codeOffset, bool probed,
        std::optional<ShaderRecompiler::PreparedShaderInvocation>& invocation, std::shared_ptr<const DriverDetail::PreparedShaderState::UserDataLink>& linking) {
    const auto prepare = [&] {
        if (request.shader.stage == Stage::Compute && DriverDetail::MayContainSwappc(request.shader.code)) {
            invocation = DriverDetail::InvocationFor(snapshot, codeOffset, request, false, &linking);
            return invocation->Source();
        }
        return ShaderRecompiler::PrepareShader(request);
    };
    const auto prepareWithPause = [&](std::uint64_t keyHash) {
        if (shaderPreparedBefore(keyHash)) return prepare();
        const HostStall::ClockPauseScope clockPause;
        auto handle = prepare();
        if (handle != nullptr) noteShaderPrepared(keyHash);
        if (handle != nullptr && !probed) InterfaceHistory::NoteUse(snapshot, codeOffset, request);
        return handle;
    };
    if (probed || !request.useCache || request.shader.code.data() != snapshot.code.data() + codeOffset || request.shader.code.size() != snapshot.code.size() - codeOffset) {
        const std::uint64_t fallbackHash = (request.shader.codeAddress * 0x9e3779b97f4a7c15ull) ^ (static_cast<std::uint64_t>(request.shader.stage) << 56u) ^ (codeOffset * 0x100000001b3ull);
        return prepareWithPause(fallbackHash);
    }
    constexpr std::size_t Slots = 1024;
    struct PreparedMemoCache {
        std::vector<PreparedMemoEntry> entries{Slots};
        std::vector<std::uint64_t> key;
    };
    static FastTls<PreparedMemoCache> memoCacheTls;
    auto& memoCache = memoCacheTls.Get();
    auto& entries = memoCache.entries;
    auto& key = memoCache.key;
    ShaderRecompiler::BuildPreparedShaderKey(request, key);
    std::uint64_t hash = 0xcbf29ce484222325ull ^ reinterpret_cast<std::uintptr_t>(request.shader.code.data());
    for (const auto word : key) hash = (hash ^ word) * 0x100000001b3ull;
    hash = (hash ^ request.layout.pushConstantOffsetBytes ^ (static_cast<std::uint64_t>(request.layout.pushConstantSizeBytes) << 32u)) * 0x100000001b3ull;
    auto& entry = entries[(hash ^ (hash >> 29u)) % Slots];
    const auto& layout = request.layout;
    if (entry.handle != nullptr && entry.code.SharesWith(snapshot.code) && entry.codeOffset == codeOffset && entry.codeAddress == request.shader.codeAddress && entry.layout.descriptorSet == layout.descriptorSet && entry.layout.firstBinding == layout.firstBinding && entry.layout.pushConstantOffsetBytes == layout.pushConstantOffsetBytes && entry.layout.pushConstantSizeBytes == layout.pushConstantSizeBytes && entry.handle->staticKey == key) return entry.handle;
    auto handle = prepareWithPause(hash);
    if (!invocation && handle != nullptr && handle->artifact != nullptr && handle->staticKey == key) entry = {snapshot.code, codeOffset, request.shader.codeAddress, layout, handle};
    return handle;
}

std::optional<SpanDigest> trackedDigest(std::uint64_t address, std::size_t bytes) {
    std::array<std::byte, 512> small;
    std::vector<std::byte> large;
    if (bytes > small.size()) large.resize(bytes);
    const auto out = bytes > small.size() ? std::span<std::byte>(large) : std::span<std::byte>(small).first(bytes);
    if (TableUpdates::Read(address, bytes, out) == TableUpdates::Cover::All) return digestBytes(out.data(), bytes);
    auto& core = MemoryCore::Get();
    if (core.Written().Any(address, bytes) || !core.Pages().NoGpuOwnedIn(address, bytes) || !MemoryCore::TryCopyGuest(address, out.data(), bytes)) return std::nullopt;
    static_cast<void>(TableUpdates::Read(address, bytes, out));
    return digestBytes(out.data(), bytes);
}

template <typename Lap>
bool materializeStage(const ProgramInputs& inputs, ShaderRecompiler::RecompileRequest& request, const DriverDetail::ShaderSnapshot& snapshot, std::size_t codeOffset, std::uint32_t budget, ShaderMemory& shaderMemory, ProgramSet& out, const Lap& lap, StageProgram& stage, std::string& reason) {
    struct OutcomeTimer {
        std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
        std::size_t outcome = 2;
        ~OutcomeTimer() {
            auto& table = captureMemoTable();
            table.stageNanos[outcome].fetch_add(static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count()), std::memory_order_relaxed);
            table.stageCounts[outcome].fetch_add(1, std::memory_order_relaxed);
        }
    } outcomeTimer;
    GpuImages::Apply(request, snapshot.codeAddress + codeOffset * sizeof(std::uint32_t));
    std::optional<ShaderRecompiler::PreparedShaderInvocation> prepared;
    std::shared_ptr<const DriverDetail::PreparedShaderState::UserDataLink> linking;
    const auto source = prepareShader(request, snapshot, codeOffset, false, prepared, linking);
    lap(PhaseVariant);
    if (source == nullptr || source->artifact == nullptr) {
        reason = "compiled variant not reachable";
        return false;
    }
    static const bool dumpsRequests = std::getenv("APS5_DUMP_SHADERS") != nullptr;
    const std::uint32_t usedUserData = std::min<std::uint32_t>(static_cast<std::uint32_t>(request.context.userData.size()), source->artifact->info.userDataCount);
    const std::uint64_t allUsedMask = usedUserData >= 64u ? ~std::uint64_t{0} : ((std::uint64_t{1} << usedUserData) - 1u);
    const bool canMemo = !prepared && !dumpsRequests && inputs.templates != nullptr && usedUserData <= 64u;
    CaptureMemoKey memoKey;
    std::size_t memoSlot = 0;
    const auto readMode = canMemo ? ReadLists::CurrentMode() : ReadLists::Mode::Off;
    ReadLists::StageKey readKey;
    static FastTls<ReadListHit> readHitTls;
    auto& readHit = readHitTls.Get();
    readHit.list.reset();
    if (canMemo) {
        auto& table = captureMemoTable();
        const std::uint64_t lookupMask = lookupArtifactMask(table, source->artifact.get(), allUsedMask) & allUsedMask;
        memoKey.artifact = source->artifact.get();
        memoKey.codeAddress = snapshot.codeAddress + codeOffset * sizeof(std::uint32_t);
        memoKey.stage = static_cast<std::uint32_t>(request.shader.stage);
        memoKey.pushOffset = request.layout.pushConstantOffsetBytes;
        memoKey.pushBudget = request.layout.pushConstantSizeBytes;
        memoKey.firstUserSgpr = request.context.userDataBaseRegister;
        memoKey.waveSize = request.context.waveSize;
        memoKey.userDataCount = usedUserData;
        memoKey.userDataMask = lookupMask;
        for (std::uint32_t i = 0; i < usedUserData; ++i) {
            memoKey.userData[i] = ((lookupMask >> i) & 1u) != 0u ? request.context.userData[i] : 0u;
        }
        if (request.context.pixel.has_value()) {
            std::uint64_t pixelHash = 14695981039346656037ull;
            const auto mix = [&](std::uint64_t value) {
                pixelHash ^= value;
                pixelHash *= 1099511628211ull;
            };
            mix(request.context.pixel->targetMerges.size());
            for (const auto& merge : request.context.pixel->targetMerges) {
                for (const auto word : merge.descriptor) mix(word);
            }
            memoKey.pixelHash = pixelHash;
        }
        if (request.context.floatMode.has_value()) {
            const auto& mode = *request.context.floatMode;
            memoKey.floatModeBits = static_cast<std::uint64_t>(mode.floatMode) | (mode.dx10Clamp ? (std::uint64_t{1} << 32u) : 0u) | (mode.ieeeMode ? (std::uint64_t{1} << 33u) : 0u) | (mode.fp16Overflow ? (std::uint64_t{1} << 34u) : 0u) | (std::uint64_t{1} << 35u);
        }
        if (request.context.vertex.has_value()) memoKey.vertexHash = VertexFormatHash(*request.context.vertex);
        if (request.context.compute.has_value()) {
            std::uint64_t computeHash = 14695981039346656037ull;
            const auto mix = [&](std::uint64_t value) {
                computeHash ^= value;
                computeHash *= 1099511628211ull;
            };
            for (const auto threads : request.context.compute->partialThreads) mix(threads);
            memoKey.computeHash = computeHash;
        }
        if (readMode != ReadLists::Mode::Off) {
            readKey = readListKey(memoKey);
            if (runReadLists(readKey, request.context.userData, readHit) && readMode == ReadLists::Mode::On) {
                takeReadListHit(readHit, stage, out.decodeReads);
                stage.readList = readHit.state.imageMoved ? ReadLists::CloneWithState(*readHit.list, readHit.state, stage.capture, stage.words) : std::move(readHit.list);
                outcomeTimer.outcome = 0;
                lap(PhasePrepare);
                lap(PhaseCapture);
                lap(PhaseMaterialize);
                return true;
            }
        }
        memoSlot = static_cast<std::size_t>(hashCaptureMemoKey(memoKey) & (CaptureMemoTable::Sets - 1u));
        if (readMode != ReadLists::Mode::Verify) {
        std::array<std::shared_ptr<const CaptureMemoBody>, CaptureMemoTable::Ways> bodies;
        {
            std::lock_guard lock(table.stripes[memoSlot & (CaptureMemoTable::Stripes - 1u)]);
            const auto& ways = table.sets[memoSlot];
            for (std::size_t way = 0; way < ways.size(); ++way) {
                if (ways[way].Occupied() && ways[way].key == memoKey) bodies[way] = ways[way].body;
            }
        }
        bool foundKey = false;
        bool lastAllocMatched = true;
        const auto relocatedAddress = [&](const WatchedSpan& span, bool& relocated) -> std::optional<std::uint64_t> {
            if (span.baseWord < 0) return span.address;
            const auto wordIndex = static_cast<std::uint32_t>(span.baseWord);
            if (wordIndex >= request.context.userData.size()) return std::nullopt;
            const std::uint32_t newVal = request.context.userData[wordIndex];
            if (newVal == 0u || newVal > 0xfffe0000u || (newVal & 3u) != (span.baseValue & 3u)) return std::nullopt;
            if (newVal == span.baseValue) return span.address;
            relocated = true;
            return span.address - static_cast<std::uint64_t>(span.baseValue & ~std::uint32_t{3}) + static_cast<std::uint64_t>(newVal & ~std::uint32_t{3});
        };
        for (const auto& body : bodies) {
            if (body == nullptr) continue;
            const auto& entry = *body;
            foundKey = true;
            entry.used.store(table.clock.fetch_add(1, std::memory_order_relaxed) + 1, std::memory_order_relaxed);
            const bool allocMatched = entry.capture->snapshot.registeredImages.empty() ||
                                      entry.allocationsGeneration == GuestAllocations::GuestAllocationsGeneration_nid_postfix();
            bool matched = allocMatched;
            std::uint64_t currentShared = 0;
            bool anyRelocated = false;
            if (matched) {
                auto& core = MemoryCore::Get();
                const auto& written = core.Written();
                const auto& pages = core.Pages();
                const bool anyWritten = !written.Empty();
                const auto& events = Events::Shared();
                const auto latestShared = events.Serial();
                currentShared = events.SettledSerial();
                const bool noPendingFaults = latestShared != 0u && !pages.HasPendingFaults();
                const auto verifiedSerial = entry.verifiedSerial.load(std::memory_order_relaxed);
                const bool sameSerial = noPendingFaults && verifiedSerial == latestShared;
                for (std::size_t index = 0; index < entry.watched.size(); ++index) {
                    const auto& span = entry.watched[index];
                    auto& seen = entry.marks[index];
                    const auto liveAddress = relocatedAddress(span, anyRelocated);
                    if (!liveAddress.has_value()) {
                        matched = false;
                        break;
                    }
                    if (TableUpdates::Tracks(*liveAddress, span.size)) {
                        const auto stamp = TableUpdates::Stamp(*liveAddress, span.size);
                        const auto mark = seen.mark.load(std::memory_order_relaxed);
                        if (stamp != 0u && mark == SpanMark::Of(stamp, *liveAddress)) continue;
                        const bool stamped = stamp != 0u && mark != 0u && (seen.link.load(std::memory_order_relaxed) ^ mark) == *liveAddress;
                        const bool exact = stamped && (*liveAddress | span.size) % TableUpdates::History::BlockBytes == 0u;
                        const auto seenDigest = exact ? std::nullopt : trackedDigest(*liveAddress, span.size);
                        if (seenDigest == span.digest) {
                            seen.Set(stamp, *liveAddress);
                            continue;
                        }
                        matched = false;
                        break;
                    }
                    if ((anyWritten && written.Any(*liveAddress, span.size)) || !pages.NoGpuOwnedIn(*liveAddress, span.size)) {
                        matched = false;
                        break;
                    }
                    if (*liveAddress == span.address && noPendingFaults && (sameSerial || (verifiedSerial != 0u && !events.ChangedSince(*liveAddress, span.size, verifiedSerial))) && pages.QuietIn(*liveAddress, span.size)) continue;
                    const void* live = GuestMemory::OwnStoreTarget(*liveAddress, span.size);
                    if (live == nullptr || digestBytes(live, span.size) != span.digest) {
                        matched = false;
                        break;
                    }
                }
            }
            std::shared_ptr<ShaderRecompiler::ResourceCapture> patched;
            std::shared_ptr<const ShaderRecompiler::ResultTemplate> patchedShape;
            ShaderRecompiler::TemplateWords patchedWords;
            if (matched && entry.patchWords != 0u) {
                bool differs = false;
                const auto& stored = entry.capture->snapshot.userData;
                for (std::uint32_t word = 0; word < usedUserData && word < stored.size(); ++word) {
                    if (((entry.patchWords >> word) & 1u) != 0u && stored[word] != request.context.userData[word]) differs = true;
                }
                if (differs) {
                    bool usable = false;
                    try {
                        patched = std::make_shared<ShaderRecompiler::ResourceCapture>();
                        if (ShaderRecompiler::RepatchUserWords(*entry.capture, std::span<const std::uint32_t>(request.context.userData.data(), request.context.userData.size()), entry.patchWords, *patched)) {
                            const auto invocation = DriverDetail::InvocationFor(snapshot, codeOffset, request, false);
                            const auto key = invocation.TemplateKey(*patched);
                            patchedShape = key == entry.templateKey ? entry.shape : inputs.templates->Find(key);
                            if (patchedShape != nullptr && patchedShape->refillable) {
                                ShaderRecompiler::RefillTemplate(*patchedShape, patched->snapshot, patchedWords);
                                usable = true;
                                if (key != entry.templateKey) table.patchOtherShape.fetch_add(1, std::memory_order_relaxed);
                            }
                        }
                    } catch (const std::exception&) {
                        usable = false;
                    }
                    if (!usable) {
                        patched.reset();
                        patchedShape.reset();
                        matched = false;
                        table.patchRefused.fetch_add(1, std::memory_order_relaxed);
                    }
                }
            }
            if (matched) {
                entry.hitCount.fetch_add(1u, std::memory_order_relaxed);
                if (!anyRelocated) entry.verifiedSerial.store(currentShared, std::memory_order_relaxed);
                table.hits.fetch_add(1, std::memory_order_relaxed);
                if (anyRelocated) table.relocatedHits.fetch_add(1, std::memory_order_relaxed);
                if (patched != nullptr) table.patchedHits.fetch_add(1, std::memory_order_relaxed);
                maybeReportCaptureMemo(table);
                const bool repatched = patched != nullptr;
                stage.capture = repatched ? std::shared_ptr<const ShaderRecompiler::ResourceCapture>(std::move(patched)) : entry.capture;
                stage.result = repatched ? patchedShape->result : entry.result;
                stage.variant = source->artifact;
                stage.shape = repatched ? patchedShape : entry.shape;
                stage.words = repatched ? std::move(patchedWords) : entry.words;
                if (stage.shape != nullptr && stage.shape->refillable && !stage.shape->userWords.empty()) {
                    if (stage.shape->pushData) {
                        for (std::size_t word = 0; word < stage.shape->userWords.size(); ++word) {
                            const auto ud = stage.shape->userWords[word];
                            if (ud < request.context.userData.size() && (word + 1u) * sizeof(std::uint32_t) <= stage.words.pushConstants.size()) {
                                std::memcpy(stage.words.pushConstants.data() + word * sizeof(std::uint32_t), &request.context.userData[ud], sizeof(std::uint32_t));
                            }
                        }
                    } else {
                        for (auto& [position, words] : stage.words.bindings) {
                            if (position != stage.shape->shaderData) continue;
                            for (std::size_t word = 0; word < stage.shape->userWords.size(); ++word) {
                                const auto ud = stage.shape->userWords[word];
                                if (ud < request.context.userData.size() && word < words.size()) words[word] = request.context.userData[ud];
                            }
                            break;
                        }
                    }
                }
                stage.targetMerges = entry.targetMerges;
                outcomeTimer.outcome = 0;
                for (const auto& span : entry.watched) {
                    bool unusedRelocated = false;
                    const auto liveAddress = relocatedAddress(span, unusedRelocated);
                    out.decodeReads.emplace_back(liveAddress.value_or(span.address), span.size);
                }
                lap(PhasePrepare);
                lap(PhaseCapture);
                lap(PhaseMaterialize);
                return true;
            }
            lastAllocMatched = allocMatched;
            if (entry.relocatableMask != 0u) continue;
            break;
        }
        if (foundKey) {
            outcomeTimer.outcome = 1;
            table.invalidated.fetch_add(1, std::memory_order_relaxed);
            if (!lastAllocMatched) table.missAllocGen.fetch_add(1, std::memory_order_relaxed);
            else table.missWatched.fetch_add(1, std::memory_order_relaxed);
        } else {
            outcomeTimer.outcome = 1;
            table.misses.fetch_add(1, std::memory_order_relaxed);
            const auto whySlot = static_cast<std::size_t>((reinterpret_cast<std::uintptr_t>(memoKey.artifact) * 11400714819323198485ull) >> 51u) & (CaptureMemoTable::MaskSlots - 1u);
            std::lock_guard whyLock(table.maskStripes[whySlot & (CaptureMemoTable::Stripes - 1u)]);
            auto& prev = table.lastArtifactKey[whySlot];
            if (prev.artifact != memoKey.artifact) table.missFirstArtifact.fetch_add(1, std::memory_order_relaxed);
            else if (prev.userDataCount != memoKey.userDataCount || prev.userDataMask != memoKey.userDataMask || prev.userData != memoKey.userData) {
                table.missUserData.fetch_add(1, std::memory_order_relaxed);
                std::uint64_t diffMask = 0;
                const auto limit = std::min(prev.userDataCount, memoKey.userDataCount);
                for (std::uint32_t i = 0; i < limit && i < 64u; ++i) {
                    if (prev.userData[i] != memoKey.userData[i]) diffMask |= (std::uint64_t{1} << i);
                }
                const auto b = table.lastAsBase[whySlot];
                const auto v = table.lastAsValue[whySlot];
                if ((diffMask & b & ~v) != 0u) table.udChgBaseOnly.fetch_add(1, std::memory_order_relaxed);
                if ((diffMask & b & v) != 0u) table.udChgBaseVal.fetch_add(1, std::memory_order_relaxed);
                if ((diffMask & ~b & v) != 0u) table.udChgValOnly.fetch_add(1, std::memory_order_relaxed);
            }
            else if (prev.pixelHash != memoKey.pixelHash) table.missPixelHash.fetch_add(1, std::memory_order_relaxed);
            else if (prev.vertexHash != memoKey.vertexHash) table.missVertexHash.fetch_add(1, std::memory_order_relaxed);
            else if (prev.computeHash != memoKey.computeHash) table.missComputeHash.fetch_add(1, std::memory_order_relaxed);
            else table.missOtherKey.fetch_add(1, std::memory_order_relaxed);
            prev = memoKey;
        }
        maybeReportCaptureMemo(table);
        }
    }
    const bool preparedEarly = prepared.has_value();
    if (!prepared) prepared = DriverDetail::InvocationFor(snapshot, codeOffset, request, false);
    auto& invocation = *prepared;
    lap(PhasePrepare);
    const auto capturedSerial = Events::Shared().SettledSerial();
    const auto capturedChanges = TableUpdates::Changes();
    const auto capture = DriverDetail::CaptureInvocation(shaderMemory, snapshot, codeOffset, request, invocation, preparedEarly ? &linking : nullptr);
    if (linking != nullptr) {
        for (const auto& dependency : linking->dependencies) {
            for (const auto& [address, count] : dependency->runs) out.decodeReads.emplace_back(address, count * sizeof(std::uint32_t));
        }
    }
    lap(PhaseCapture);
    out.memory = shaderMemory.Regions();
    request.context.memory = out.memory;
    if (dumpsRequests) static_cast<void>(DriverDetail::Driver::dumpRequest(snapshot.codeAddress + codeOffset * sizeof(std::uint32_t), request));
    std::shared_ptr<const ShaderRecompiler::RecompileResult> result;
    std::shared_ptr<const ShaderRecompiler::ResultTemplate> shape;
    ShaderRecompiler::TemplateWords words;
    std::uint64_t templateKey = 0;
    if (inputs.templates != nullptr) {
        const auto key = invocation.TemplateKey(*capture);
        templateKey = key;
        shape = inputs.templates->Find(key);
        const bool stale = shape != nullptr && !shape->refillable && shape->snapshotKey != invocation.TemplateSnapshotKey(*capture);
        if (shape == nullptr || stale) {
            const HostStall::ClockPauseScope clockPause;
            const auto built = invocation.BuildTemplate(*capture);
            inputs.templates->CountBuild(stale);
            shape = inputs.templates->Store(key, built, stale);
            if (shape != built && !shape->refillable && shape->snapshotKey != invocation.TemplateSnapshotKey(*capture)) shape = built;
            reportLargeTemplate(*shape);
            reportModuleFork(snapshot.codeAddress + codeOffset * sizeof(std::uint32_t), *shape, capture->snapshot);
        }
        result = shape->result;
        if (shape->refillable) {
            ShaderRecompiler::RefillTemplate(*shape, capture->snapshot, words);
        } else {
            words.pushConstants = result->pushConstants;
            words.poisonedSrtReads = result->poisonedSrtReads;
        }
    } else {
        result = invocation.Materialize(*capture);
        if (result != nullptr) {
            words.pushConstants = result->pushConstants;
            words.poisonedSrtReads = result->poisonedSrtReads;
        }
    }
    lap(PhaseMaterialize);
    const auto recent = shaderMemory.TakeRecentRegions();
    if (result == nullptr) {
        reason = "materialize failed";
        return false;
    }
    if (!capture->snapshot.tables.nested.empty()) {
        reason = "nested image tables";
        return false;
    }
    if (result->pushConstants.size() > budget) {
        reason = "push constants past the stage budget";
        return false;
    }
    stage.capture = capture;
    stage.result = std::move(result);
    stage.variant = preparedEarly ? invocation.Source()->artifact : source->artifact;
    stage.shape = std::move(shape);
    stage.words = std::move(words);
    stage.targetMerges.clear();
    if (request.context.pixel && std::ranges::any_of(source->artifact->info.info.images, [](const ShaderRecompiler::ImageResource& image) { return image.targetMerge; })) {
        for (const auto& merge : request.context.pixel->targetMerges) stage.targetMerges.push_back(merge.descriptor);
    }
    if (readMode != ReadLists::Mode::Off) {
        if (readHit.list != nullptr) {
            verifyReadList(readHit, stage, snapshot.codeAddress + codeOffset * sizeof(std::uint32_t));
            readHit.list.reset();
        }
        stage.readList = learnReadList(readKey, capture, out.memory, stage, capturedSerial);
    }
    if (!canMemo) {
        captureMemoTable().skipCanMemo.fetch_add(1, std::memory_order_relaxed);
    } else if (capture->snapshot.tables.nested.empty()) {
        if (recent.size() > 512u) {
            captureMemoTable().skipRegions.fetch_add(1, std::memory_order_relaxed);
        } else {
            const std::uint64_t plain = (capture->userDataUse.asValue & ~capture->userDataUse.asComputed & allUsedMask);
            const std::uint64_t asValue = capture->userDataUse.asComputed;
            const std::uint64_t rawReloc = ((capture->userDataUse.asBase | plain) & ~asValue) & allUsedMask;
            std::uint64_t relocatable = (stage.shape != nullptr && stage.shape->refillable) ? rawReloc : 0u;
            std::vector<std::pair<std::uint64_t, std::int32_t>> reads;
            if (relocatable != 0u) {
                reads = capture->userDataUse.reads;
                std::sort(reads.begin(), reads.end());
                reads.erase(std::unique(reads.begin(), reads.end()), reads.end());
                const auto covered = [&](std::uint64_t address) {
                    return std::any_of(recent.begin(), recent.end(), [&](const ShaderRecompiler::MemoryRegion& region) {
                        return address >= region.guestAddress && address - region.guestAddress + sizeof(std::uint32_t) <= region.bytes.size();
                    });
                };
                const auto drop = [&](std::int32_t origin) {
                    if (origin >= 0) relocatable &= ~(std::uint64_t{1} << origin);
                };
                for (std::size_t i = 0; i < reads.size(); ++i) {
                    if (i + 1 < reads.size() && reads[i].first == reads[i + 1].first) {
                        drop(reads[i].second);
                        drop(reads[i + 1].second);
                    }
                    const auto origin = reads[i].second;
                    if (origin >= 0 && ((reads[i].first & 3u) != 0u || !covered(reads[i].first) || static_cast<std::uint32_t>(origin) >= usedUserData || request.context.userData[static_cast<std::uint32_t>(origin)] == 0u || request.context.userData[static_cast<std::uint32_t>(origin)] > 0xfffe0000u)) {
                        drop(origin);
                    }
                }
            }
            std::vector<WatchedSpan> watched;
            watched.reserve(recent.size());
            for (const auto& region : recent) {
                if (region.bytes.empty()) continue;
                if (relocatable == 0u || (region.bytes.size() & 3u) != 0u) {
                    watched.push_back(WatchedSpan{region.guestAddress, region.bytes.size(), digestBytes(region.bytes.data(), region.bytes.size()), -1, 0u});
                    continue;
                }
                DriverDetail::ForEachRelocationRun(region.guestAddress, region.bytes.size() / sizeof(std::uint32_t), reads, relocatable, [&](std::size_t first, std::size_t last, std::int8_t origin) {
                    const auto byteOffset = first * sizeof(std::uint32_t);
                    const auto byteSize = (last - first) * sizeof(std::uint32_t);
                    const auto baseVal = origin >= 0 ? request.context.userData[static_cast<std::uint32_t>(origin)] : 0u;
                    watched.push_back(WatchedSpan{region.guestAddress + byteOffset, byteSize, digestBytes(region.bytes.data() + byteOffset, byteSize), origin, baseVal});
                });
            }
            auto marks = std::make_unique<SpanMark[]>(watched.size());
            for (std::size_t index = 0; index < watched.size(); ++index) {
                const auto& span = watched[index];
                if (!TableUpdates::Tracks(span.address, span.size) || TableUpdates::Changes() != capturedChanges) continue;
                const auto stamp = TableUpdates::Stamp(span.address, span.size);
                marks[index].Set(TableUpdates::Changes() == capturedChanges ? stamp : 0u, span.address);
            }
            const std::size_t storedBytes = watched.size() * sizeof(WatchedSpan);
            auto& table = captureMemoTable();
            if (stage.shape == nullptr || !stage.shape->refillable) {
                table.udNonRefillable.fetch_add(1, std::memory_order_relaxed);
            } else {
                if ((capture->userDataUse.asValue & ~capture->userDataUse.asBase & allUsedMask) != 0u) table.udAsValueOnly.fetch_add(1, std::memory_order_relaxed);
                if ((capture->userDataUse.asValue & capture->userDataUse.asBase & allUsedMask) != 0u) table.udAsBaseAndValue.fetch_add(1, std::memory_order_relaxed);
                if ((rawReloc & ~relocatable) != 0u) table.udRelocDropped.fetch_add(1, std::memory_order_relaxed);
            }
            const std::uint64_t entryMask = (stage.shape != nullptr && stage.shape->refillable) ? (((capture->userDataUse.asBase | capture->userDataUse.asValue) & ~relocatable) & allUsedMask) : allUsedMask;
            const std::uint64_t effectiveMask = updateArtifactMask(table, source->artifact.get(), entryMask) & allUsedMask;
            {
                const auto whySlot = static_cast<std::size_t>((reinterpret_cast<std::uintptr_t>(source->artifact.get()) * 11400714819323198485ull) >> 51u) & (CaptureMemoTable::MaskSlots - 1u);
                std::lock_guard whyLock(table.maskStripes[whySlot & (CaptureMemoTable::Stripes - 1u)]);
                table.lastAsBase[whySlot] = capture->userDataUse.asBase;
                table.lastAsValue[whySlot] = capture->userDataUse.asValue;
            }
            if (effectiveMask != memoKey.userDataMask) {
                memoKey.userDataMask = effectiveMask;
                for (std::uint32_t i = 0; i < usedUserData; ++i) {
                    memoKey.userData[i] = ((effectiveMask >> i) & 1u) != 0u ? request.context.userData[i] : 0u;
                }
                memoSlot = static_cast<std::size_t>(hashCaptureMemoKey(memoKey) & (CaptureMemoTable::Sets - 1u));
            }
            if (table.totalWatchedBytes.load(std::memory_order_relaxed) + storedBytes > CaptureMemoTable::MaxTotalWatchedBytes) {
                evictCaptureMemo(table, (CaptureMemoTable::MaxTotalWatchedBytes * 3u) / 4u);
            }
            auto body = std::make_shared<CaptureMemoBody>();
            body->used.store(table.clock.fetch_add(1, std::memory_order_relaxed) + 1, std::memory_order_relaxed);
            body->allocationsGeneration = capture->snapshot.registeredImages.empty() ? std::uint64_t{0} : GuestAllocations::GuestAllocationsGeneration_nid_postfix();
            body->verifiedSerial.store(capturedSerial, std::memory_order_relaxed);
            body->relocatableMask = relocatable;
            body->patchWords = relocatable & plain;
            body->templateKey = templateKey;
            body->watched = std::move(watched);
            body->marks = std::move(marks);
            body->capture = stage.capture;
            body->result = stage.result;
            body->shape = stage.shape;
            body->words = stage.words;
            body->targetMerges = stage.targetMerges;
            std::shared_ptr<const CaptureMemoBody> replaced;
            {
                std::lock_guard lock(table.stripes[memoSlot & (CaptureMemoTable::Stripes - 1u)]);
                auto& ways = table.sets[memoSlot];
                const auto sameWatchedStructure = [&](const CaptureMemoBody& other) {
                    return std::ranges::equal(other.watched, body->watched, [](const WatchedSpan& left, const WatchedSpan& right) { return left.size == right.size && left.baseWord == right.baseWord && left.digest == right.digest; });
                };
                CaptureMemoEntry* target = nullptr;
                for (auto& way : ways) {
                    if (way.Occupied() && way.key == memoKey && (relocatable == 0u || (way.body->relocatableMask == relocatable && sameWatchedStructure(*way.body)))) {
                        target = &way;
                        break;
                    }
                    if (!way.Occupied() && target == nullptr) target = &way;
                }
                if (target == nullptr) {
                    target = &ways[0];
                    for (std::size_t i = 1; i < CaptureMemoTable::Ways; ++i) {
                        if ((ways[i].Hits() == 0u) != (target->Hits() == 0u) ? (ways[i].Hits() == 0u) : (ways[i].Used() < target->Used())) target = &ways[i];
                    }
                }
                const std::size_t oldBytes = target->Occupied() ? target->watchedBytes : 0u;
                const std::size_t currentTotal = table.totalWatchedBytes.load(std::memory_order_relaxed);
                if (currentTotal - oldBytes + storedBytes > CaptureMemoTable::MaxTotalWatchedBytes) {
                    table.skipCap.fetch_add(1, std::memory_order_relaxed);
                } else {
                    if (storedBytes >= oldBytes) table.totalWatchedBytes.fetch_add(storedBytes - oldBytes, std::memory_order_relaxed);
                    else table.totalWatchedBytes.fetch_sub(oldBytes - storedBytes, std::memory_order_relaxed);
                    replaced = std::exchange(target->body, std::move(body));
                    target->watchedBytes = storedBytes;
                    target->key = memoKey;
                }
            }
            {
                const auto whySlot = static_cast<std::size_t>((reinterpret_cast<std::uintptr_t>(memoKey.artifact) * 11400714819323198485ull) >> 51u) & (CaptureMemoTable::MaskSlots - 1u);
                std::lock_guard whyLock(table.maskStripes[whySlot & (CaptureMemoTable::Stripes - 1u)]);
                table.lastArtifactKey[whySlot] = memoKey;
            }
        }
    }
    return true;
}

}

std::pair<std::uint64_t, std::uint64_t> KnownBufferSpan(const ShaderRecompiler::KnownBuffer& known, const ShaderRecompiler::DescriptorValue& value) {
    if (known.Pointer()) {
        if (value.dwordCount < 2u) return {0u, 0u};
        return {value.dwords[0] | (static_cast<std::uint64_t>(value.dwords[1]) << 32u), known.pointerBytes};
    }
    if (value.dwordCount < 4u || (value.dwords[0] & value.dwords[1] & value.dwords[2] & value.dwords[3]) == 0xffffffffu) return {0u, 0u};
    const ShaderRecompiler::ShaderBufferResource descriptor{{value.dwords[0], value.dwords[1] & ~0x40000000u, value.dwords[2], value.dwords[3]}};
    return {descriptor.Base48(), descriptor.GetSize()};
}

std::pair<std::uint64_t, std::uint64_t> KnownWriteSpan(const ShaderRecompiler::KnownBuffer& known, const ShaderRecompiler::DescriptorValue& value, std::uint64_t address, std::uint64_t bytes) {
    if (!known.written || known.Pointer() || !known.WriteBounded() || value.dwordCount < 4u || address == 0u) return {address, bytes};
    const bool swizzled = (value.dwords[1] >> 31u) != 0u && ((value.dwords[1] >> 16u) & 0x3fffu) != 0u;
    const bool addsThread = ((value.dwords[3] >> 23u) & 1u) != 0u;
    if (swizzled || addsThread || known.writeBegin >= bytes) return {address, bytes};
    return {address + known.writeBegin, std::min<std::uint64_t>(known.writeEnd, bytes) - known.writeBegin};
}

ShaderRecompiler::SpirvTarget HeapTarget(const ShaderRecompiler::SpirvTarget& device) {
    auto target = device;
    target.directResources = true;
    return target;
}

bool DecodePrograms(const ProgramInputs& inputs, DriverDetail::DrawDecode& decode, std::string& reason) {
    const auto& queue = inputs.queue;
    decode.state = Graphics::DecodeState(queue, DriverDetail::VertexWorkgroupRequired(queue, inputs.registry));
    DriverDetail::DecodeGraphicsPrograms(decode, queue, inputs.registry, false, true);
    auto& state = decode.state;
    const bool meshOnly = state.stages.mesh && !state.stages.tessellation && !state.stages.tessellationGeometry && inputs.context.meshShader;
    const bool tessellationOnly = state.stages.tessellation && !state.stages.tessellationGeometry && !state.stages.mesh && inputs.context.tessellationShader;
    if (static std::atomic<std::uint32_t> lines{0}; (state.stages.mesh || state.stages.tessellation) && Downgrades::Active() && lines.fetch_add(1, std::memory_order_relaxed) < 4u) std::fprintf(stderr, "[recode-mesh] decoded: mesh %d tessellation %d with geometry %d, device mesh %d, path %d, roles %zu\n", state.stages.mesh ? 1 : 0, state.stages.tessellation ? 1 : 0, state.stages.tessellationGeometry ? 1 : 0, inputs.context.meshShader ? 1 : 0, static_cast<int>(state.stages.path), decode.roles.size());
    if (!meshOnly && !tessellationOnly && (state.stages.mesh || state.stages.tessellation || state.stages.tessellationGeometry)) {
        reason = state.stages.tessellationGeometry ? "mesh or tessellation stages: tessellation with geometry" : state.stages.tessellation ? "mesh or tessellation stages: tessellation" : "mesh or tessellation stages: mesh without device support";
        if (Downgrades::Active()) {
            static std::mutex mutex;
            static std::vector<std::uint64_t> seen;
            std::lock_guard lock(mutex);
            for (const auto& color : state.colors) {
                if (color.address == 0 || std::ranges::find(seen, color.address) != seen.end() || seen.size() >= 64u) continue;
                seen.push_back(color.address);
                std::fprintf(stderr, "[recode-refused-target] %s draw writes colour 0x%llx %ux%u format %d\n", reason.c_str(), static_cast<unsigned long long>(color.address), color.extent.width, color.extent.height, static_cast<int>(color.format));
            }
        }
        return false;
    }
    if (std::ranges::any_of(decode.roles, [](Role role) { return role == Role::GeometryBack; })) {
        reason = "geometry stage";
        return false;
    }
    if (state.sampleLocationGrid && (inputs.context.sampleLocationGridSampleCounts & state.samples) == 0u) {
        reason = "sample location grid";
        return false;
    }
    if (std::ranges::any_of(decode.programs, [](const DriverDetail::DrawProgram& program) { return program.binary.codeAddress == DriverDetail::DepthCopyPixelProgramAddress(true) || program.binary.codeAddress == DriverDetail::StencilCopyPixelProgramAddress(true); })) {
        reason = "depth or stencil copy program";
        return false;
    }
    std::span<const std::byte> fragmentHeader;
    for (const auto& program : decode.programs) {
        if (program.binary.stage != Stage::Fragment) continue;
        fragmentHeader = program.binary.header;
        break;
    }
    auto& pixel = decode.pixel;
    pixel = Graphics::DecodePixelStageInfo(queue.context, Graphics::ExportMappings(state), Graphics::PixelProgramSkipped(queue), fragmentHeader);
    Graphics::NormalizeUnusedViewportDepth(state, pixel);
    Graphics::ApplyViewportIndex(inputs.context, state);
    Graphics::ApplyDepthRemap(inputs.context, state);
    Graphics::ApplyDepthBoundsEmulation(inputs.context, state, pixel);
    Graphics::ApplyReadOnlyDepthBoundsComparison(state, pixel, readOnlyDepthBoundsCompare());
    pixel.targetExportPacking = Graphics::ExportPackings(state);
    pixel.dualSourceBlend = state.dualSourceBlend;
    pixel.reversedBlend = state.reversedBlend;
    pixel.targetMerges = Graphics::ExportTargetMerges(state);
    pixel.alphaToCoverage = state.alphaToCoverage;
    pixel.quadPixelMask = Graphics::QuadPixelMask(state);
    pixel.quadSampleMask = Graphics::QuadSampleMasks(state, pixel.sampleOrder);
    if (pixel.stencilRefExportEnable && Graphics::StencilReferenceUnused(state)) {
        const auto& capabilities = inputs.target.supportedCapabilities;
        if (std::ranges::find(capabilities, static_cast<std::uint32_t>(spv::CapabilityStencilExportEXT)) == capabilities.end()) pixel.stencilRefExportEnable = false;
    }
    if (pixel.ancillary) pixel.rasterPrimitive = Graphics::RasterPrimitiveOf(state);
    if (pixel.ancillary) pixel.layerExported = state.layerExports != 0;
    pixel.ditheredAlphaToCoverage = state.ditheredAlphaToCoverage;
    pixel.ditheredAlphaSamples = state.ditheredAlphaSamples;
    pixel.iteratesSamples = state.perSampleShading;
    pixel.sampleLocations = Graphics::PixelSampleLocations(state, pixel);
    return true;
}

void shareSupplies() {
    static const bool shared = [] {
        ShaderMemory::SetSharedSupplies(true);
        return true;
    }();
    static_cast<void>(shared);
}

void comparesWrittenPages() {
    static const bool compared = [] {
        ShaderMemory::SetPageCompare(ShaderMemory::PageCompare::On);
        return true;
    }();
    static_cast<void>(compared);
}

bool BuildPrograms(const ProgramInputs& inputs, const DrawFacts& facts, ProgramSet& out, std::string& reason) try {
    shareSupplies();
    comparesWrittenPages();
    out.stages.clear();
    out.memory.clear();
    out.decodeReads.clear();
    out.nanoseconds = {};
    auto mark = std::chrono::steady_clock::now();
    const auto lap = [&](ProgramPhase phase) {
        const auto now = std::chrono::steady_clock::now();
        out.nanoseconds[phase] += static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(now - mark).count());
        mark = now;
    };
    const bool decoded = DecodePrograms(inputs, out.decode, reason);
    lap(PhaseDecode);
    if (!decoded) return false;
    if (out.decode.state.stages.mesh) {
        if (static std::atomic<std::uint32_t> lines{0}; Downgrades::Active() && lines.fetch_add(1, std::memory_order_relaxed) < 4u) std::fprintf(stderr, "[recode-mesh] program set decoded: %zu programs, first user sgpr %u, %zu user words, indices %u size %u indexed %d indirect %d\n", out.decode.programs.size(), out.decode.programs.front().firstUserSgpr, out.decode.programs.front().userData.size(), facts.indexCount, facts.indexSize, facts.indexed ? 1 : 0, facts.indirect ? 1 : 0);
        auto& words = out.decode.programs.front().userData;
        if (out.decode.programs.front().firstUserSgpr != 0u || words.size() < ShaderRecompiler::MeshIndexBufferUserWord + 4u) {
            reason = "mesh program lacks the hidden user words";
            return false;
        }
        const Pm4::DrawParameters parameters{facts.indexAddress, facts.indirect ? std::max(facts.indexCount, 1u) : facts.indexCount, facts.indexSize, facts.indirect ? 1u : facts.instanceCount, 0u, facts.indexed};
        const auto descriptor = Graphics::MeshIndexBufferDescriptor(parameters);
        std::copy(descriptor.begin(), descriptor.end(), words.begin() + ShaderRecompiler::MeshIndexBufferUserWord);
    }
    const auto& decode = out.decode;
    const auto& programs = decode.programs;
    const auto& state = decode.state;
    auto& memory = out.memory;
    memory.reserve(2 * programs.size() + 32);
    DriverDetail::AppendProgramMemory(memory, programs);
    const auto initialMemory = memory.size();
    std::vector<ShaderRecompiler::LinkedProgram> linked;
    linked.reserve(programs.size());
    for (std::size_t i = 0; i < programs.size(); ++i) linked.push_back({decode.roles[i], programs[i].binary, programs[i].userDataBase, programs[i].firstUserSgpr, programs[i].userData});
    std::vector<std::optional<ShaderRecompiler::ShaderVertexStageInfo>> vertexInfos(programs.size());
    std::vector<Graphics::DecodeRead> reads;
    for (std::size_t i = 0; i < programs.size(); ++i) {
        const auto& program = programs[i];
        if (program.binary.stage == Stage::Fragment) continue;
        reads.clear();
        auto info = DriverDetail::DecodeOrderedVertexStageInfo(program.binary.header, program.binary.headerAddress, program.userData, reads, 8u - program.firstUserSgpr);
        for (const auto& read : reads) {
            if (read.address != 0u && read.size != 0u) out.decodeReads.emplace_back(read.address, static_cast<std::uint64_t>(read.size));
        }
        info.paClVsOutCntl = DriverDetail::PositionExportLayout(program.snapshot.get(), program.codeOffset, program.binary.code, DriverDetail::readRegister(inputs.queue.context, 0x207), program.tailContinuation.get()) | state.layerExports | state.viewportExports;
        info.depthRemapMode = state.depthRemap.mode;
        Graphics::ApplyPointSize(state, info);
        vertexInfos[i] = info;
    }
    ShaderMemory shaderMemory(memory, &nothingPending, nullptr, nullptr, &nothingPending);
    const bool hasFragment = std::ranges::any_of(programs, [](const DriverDetail::DrawProgram& program) { return program.binary.stage == Stage::Fragment; });
    std::uint32_t pushCursor = 0;
    for (std::size_t i = 0; i < programs.size(); ++i) {
        const auto& program = programs[i];
        const auto stage = program.binary.stage;
        if (program.snapshot == nullptr) {
            reason = "program without a snapshot";
            return false;
        }
        pushCursor = Graphics::StagePushOffset(pushCursor, stage, inputs.fixedSlots);
        if (pushCursor > Graphics::PushBlockBytes(inputs.fixedSlots)) {
            reason = "push offset past the push block";
            return false;
        }
        const auto budget = Graphics::StagePushBudget(Graphics::StagePushLimit(state.stages, pushCursor, state.depthRemap.mode != 0u), pushCursor, stage, inputs.fixedSlots, hasFragment);
        ShaderRecompiler::RecompileRequest request{
            program.binary,
            {Graphics::StageWaveSize(state.stages, stage), program.firstUserSgpr, program.userData, std::nullopt, stage == Stage::Fragment ? std::optional(decode.pixel) : std::nullopt, vertexInfos[i], memory, DriverDetail::RegisteredFloatMode(*program.snapshot)},
            inputs.target,
            {0, 0, pushCursor, budget},
            ShaderRecompiler::GraphicsCompileContext{program.firstUserSgpr, linked, Graphics::StageMeshConfiguration(state.stages, stage), state.stages.tessellation, {facts.indexAddress, facts.indexCount, facts.indexSize, facts.instanceCount}, std::nullopt},
        };
        lap(PhaseDecode);
        StageProgram built;
        if (!materializeStage(inputs, request, *program.snapshot, program.codeOffset, budget, shaderMemory, out, lap, built, reason)) return false;
        const auto& result = built.result;
        std::vector<ShaderRecompiler::VertexAttribute> attributes = result->vertexAttributes;
        for (auto& attribute : attributes) {
            const auto& live = vertexInfos[i];
            if (!live.has_value() || attribute.location >= live->resources.size()) {
                reason = "vertex attribute without live vertex info";
                return false;
            }
            const auto& fields = live->resources[attribute.location].fields;
            if (fields[3] != attribute.resource.fields[3] || (fields[1] >> 16u) != (attribute.resource.fields[1] >> 16u)) {
                reason = "vertex format differs from the template";
                return false;
            }
            attribute.resource = live->resources[attribute.location];
        }
        built.stage = stage;
        built.codeAddress = program.binary.codeAddress;
        built.pushOffset = result->pushConstants.empty() ? 0u : pushCursor;
        built.vertexAttributes = std::move(attributes);
        built.vertexKey = vertexInfos[i].has_value() ? VertexFormatHash(*vertexInfos[i]) : 0u;
        FormGpuKeys(built, request.context.userData);
        out.stages.push_back(std::move(built));
        pushCursor += static_cast<std::uint32_t>(out.stages.back().result->pushConstants.size());
    }
    captureBorderColors(inputs.queue, out);
    appendMaterializedReads(out.memory, initialMemory, out.decodeReads);
    if (static std::atomic<std::uint32_t> lines{0}; state.stages.mesh && Downgrades::Active() && lines.fetch_add(1, std::memory_order_relaxed) < 4u) std::fprintf(stderr, "[recode-mesh] program set built: mesh %016llx\n", static_cast<unsigned long long>(Downgrades::ProgramHash(out.stages.front().codeAddress)));
    return true;
} catch (const std::exception& error) {
    reason = error.what();
    return false;
}

bool BuildComputeProgram(const ProgramInputs& inputs, const DispatchFacts& facts, ProgramSet& out, std::string& reason) try {
    shareSupplies();
    comparesWrittenPages();
    out.stages.clear();
    out.memory.clear();
    out.decodeReads.clear();
    out.nanoseconds = {};
    auto mark = std::chrono::steady_clock::now();
    const auto lap = [&](ProgramPhase phase) {
        const auto now = std::chrono::steady_clock::now();
        out.nanoseconds[phase] += static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(now - mark).count());
        mark = now;
    };
    const auto& shader = inputs.queue.shader;
    const auto address = (static_cast<std::uint64_t>(DriverDetail::readRegister(shader, 0x20c)) << 8u) | (static_cast<std::uint64_t>(DriverDetail::readRegister(shader, 0x20d) & 0xffu) << 40u);
    if (DriverDetail::SkippedShader(address) || DriverDetail::RefusedDispatch(address)) {
        reason = "skipped or refused compute program";
        return false;
    }
    auto snapshot = DriverDetail::RegisteredProgram(inputs.registry, address, {0});
    if (snapshot == nullptr) snapshot = DriverDetail::ReadRawShader(address);
    if (snapshot == nullptr || snapshot->type != 0) {
        reason = "compute program without a compute shader";
        return false;
    }
    const auto userCount = (DriverDetail::readRegister(shader, 0x213) >> 1u) & 0x1fu;
    std::vector<std::uint32_t> userData;
    userData.reserve(userCount);
    for (std::uint32_t index = 0; index < userCount; ++index) userData.push_back(DriverDetail::readUserData(shader, 0x240 + index));
    auto compute = Graphics::DecodeComputeStageInfo(shader, snapshot->header);
    const auto codeOffset = static_cast<std::size_t>((address - snapshot->codeAddress) / sizeof(std::uint32_t));
    out.computeSnapshot = snapshot;
    out.compute = compute;
    ApplyPartialThreads(compute, facts, shader);
    if (facts.indirect && (facts.initiator & 0x20u) != 0u) {
        reason = "indirect dispatch in thread units";
        return false;
    }
    std::vector<ShaderRecompiler::MemoryRegion>& memory = out.memory;
    memory.push_back({snapshot->codeAddress, std::as_bytes(std::span(snapshot->code))});
    if (!snapshot->header.empty()) memory.push_back({snapshot->headerAddress, snapshot->header});
    const auto initialMemory = memory.size();
    const auto waveSize = (facts.initiator & 0x8000u) != 0u ? 32u : 64u;
    const auto* target = waveSize == 32u ? inputs.computeWave32 : inputs.computeWave64;
    if (target == nullptr) {
        reason = "no compute target";
        return false;
    }
    constexpr std::uint32_t budget = 128u;
    ShaderRecompiler::RecompileRequest request{
        {Stage::Compute, address, std::span(snapshot->code).subspan(codeOffset), snapshot->headerAddress, snapshot->header},
        {waveSize, 0, userData, compute, std::nullopt, std::nullopt, memory, DriverDetail::DispatchFloatMode(*snapshot, shader)},
        *target,
        {0, 0, 0, budget},
    };
    lap(PhaseDecode);
    ShaderMemory shaderMemory(memory, &nothingPending, nullptr, nullptr, &nothingPending);
    StageProgram built;
    if (!materializeStage(inputs, request, *snapshot, codeOffset, budget, shaderMemory, out, lap, built, reason)) return false;
    built.stage = Stage::Compute;
    built.codeAddress = address;
    built.pushOffset = 0u;
    FormGpuKeys(built, request.context.userData);
    out.stages.push_back(std::move(built));
    captureBorderColors(inputs.queue, out);
    appendMaterializedReads(out.memory, initialMemory, out.decodeReads);
    return true;
} catch (const std::exception& error) {
    reason = error.what();
    return false;
}

std::string ProgramSetDifference(const ProgramSet& left, const ProgramSet& right) {
    if (left.stages.size() != right.stages.size()) return "stage count";
    std::string out;
    const auto add = [&](std::size_t stage, const char* what) {
        out += "stage ";
        out += std::to_string(stage);
        out += ' ';
        out += what;
        out += "; ";
    };
    for (std::size_t index = 0; index < left.stages.size(); ++index) {
        const auto& a = left.stages[index];
        const auto& b = right.stages[index];
        if (a.codeAddress != b.codeAddress) {
            add(index, "code");
            continue;
        }
        if ((a.capture == nullptr) != (b.capture == nullptr)) {
            add(index, "capture presence");
        } else if (a.capture != nullptr && a.capture != b.capture) {
            const auto partsA = missParts(a.capture->snapshot);
            const auto partsB = missParts(b.capture->snapshot);
            for (std::size_t part = 0; part < partsA.size(); ++part) {
                if (partsA[part] != partsB[part]) add(index, MissPartNames[part]);
            }
            if (a.capture->snapshot.userData != b.capture->snapshot.userData) add(index, "captured user data");
        }
        if (a.words.pushConstants != b.words.pushConstants) add(index, "push constants");
        if (a.words.bindings.size() != b.words.bindings.size()) {
            add(index, "binding count");
        } else {
            for (std::size_t binding = 0; binding < a.words.bindings.size(); ++binding) {
                const auto& [positionA, wordsA] = a.words.bindings[binding];
                const auto& [positionB, wordsB] = b.words.bindings[binding];
                if (positionA != positionB || wordsA.size() != wordsB.size()) {
                    add(index, "binding shape");
                    break;
                }
                for (std::size_t word = 0; word < wordsA.size(); ++word) {
                    if (wordsA[word] == wordsB[word]) continue;
                    char text[96];
                    std::snprintf(text, sizeof(text), "binding %u word %zu 0x%08x/0x%08x", positionA, word, wordsA[word], wordsB[word]);
                    add(index, text);
                    break;
                }
            }
        }
        if (a.result != nullptr && b.result != nullptr && a.result != b.result && !(a.result->spirv.ContentHash() == b.result->spirv.ContentHash())) add(index, "module");
    }
    if (left.decodeReads != right.decodeReads) {
        std::size_t first = 0;
        while (first < left.decodeReads.size() && first < right.decodeReads.size() && left.decodeReads[first] == right.decodeReads[first]) ++first;
        char text[224];
        const auto at = [](const std::vector<std::pair<std::uint64_t, std::uint64_t>>& reads, std::size_t index) { return index < reads.size() ? reads[index] : std::pair<std::uint64_t, std::uint64_t>{0u, 0u}; };
        const auto a = at(left.decodeReads, first);
        const auto b = at(right.decodeReads, first);
        std::snprintf(text, sizeof(text), "decode reads %zu/%zu, first differing #%zu 0x%llx+0x%llx/0x%llx+0x%llx; ", left.decodeReads.size(), right.decodeReads.size(), first, static_cast<unsigned long long>(a.first), static_cast<unsigned long long>(a.second), static_cast<unsigned long long>(b.first), static_cast<unsigned long long>(b.second));
        out += text;
    }
    return out;
}

void TakeReadList(const ReadLists::ReadList& list, const ReadLists::RunState& state, StageProgram& stage, std::vector<std::pair<std::uint64_t, std::uint64_t>>& decodeReads) {
    takeReadList(list, state, stage, decodeReads);
}

void FormGpuKeys(StageProgram& stage, std::span<const std::uint32_t> userData) {
    stage.gpuKeys.reset();
    if (!GpuImages::Current().keys || GpuImages::Installed() == nullptr) return;
    if (stage.capture == nullptr || stage.capture->plan == nullptr || stage.variant == nullptr || !stage.capture->snapshot.tables.tables.empty() || !GpuImages::Served(stage.result.get(), stage.variant->info)) return;
    stage.gpuKeys = GpuImages::StageKeys(*stage.capture->plan, stage.variant->info, stage.capture->snapshot, userData, stage.codeAddress);
}

std::uint64_t VertexFormatHash(const ShaderRecompiler::ShaderVertexStageInfo& vertex) {
    std::uint64_t vertexHash = 14695981039346656037ull;
    const auto mix = [&](std::uint64_t value) {
        vertexHash ^= value;
        vertexHash *= 1099511628211ull;
    };
    mix(vertex.resources.size());
    for (const auto& resource : vertex.resources) {
        mix(resource.fields[3]);
        mix(resource.fields[1] >> 16u);
    }
    return vertexHash;
}

void ApplyPartialThreads(ShaderRecompiler::ShaderComputeStageInfo& compute, const DispatchFacts& facts, const Registers& shader) {
    const std::array<std::uint32_t, 3> groups{facts.groupsX, facts.groupsY, facts.groupsZ};
    if (!facts.indirect && (facts.initiator & 0x20u) != 0u) {
        for (std::uint32_t axis = 0; axis < 3; ++axis) {
            if (groups[axis] % compute.numThreads[axis] != 0u) compute.partialThreads = groups;
        }
    }
    if (!facts.indirect && (facts.initiator & 0x2u) != 0u) {
        const auto partial = Pm4::PartialGroupThreads(groups, {DriverDetail::readRegister(shader, 0x207), DriverDetail::readRegister(shader, 0x208), DriverDetail::readRegister(shader, 0x209)});
        if (partial != std::array<std::uint32_t, 3>{}) compute.partialThreads = partial;
    }
}

void NoteLaneFlip() {
    laneFlips().fetch_add(1, std::memory_order_relaxed);
}

}
