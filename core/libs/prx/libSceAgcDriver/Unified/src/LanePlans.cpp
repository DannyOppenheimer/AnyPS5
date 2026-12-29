#include "prx/libSceAgcDriver/Unified/include/LanePlans.hpp"
#include "prx/libSceAgcDriver/Unified/include/Events.hpp"
#include "prx/libSceAgcDriver/Unified/include/FastLock.hpp"
#include "prx/libSceAgcDriver/Unified/include/GpuImages.hpp"
#include "prx/libSceAgcDriver/Unified/include/SlotPatch.hpp"
#include "prx/libSceAgcDriver/Unified/include/StructKey.hpp"
#include "prx/libSceAgcDriver/Unified/include/TableMirror.hpp"
#include "prx/libSceAgcDriver/Unified/include/Waits.hpp"
#include "prx/libSceAgcDriver/Execution/include/Driver/Diagnostics.hpp"
#include "prx/libSceAgcDriver/Execution/include/Driver/Draw/DrawCache.hpp"
#include "prx/libSceAgcDriver/Execution/include/Driver/Shaders/ShaderRegistry.hpp"
#include "prx/libSceAgcDriver/Execution/include/GuestMemory.hpp"
#include "prx/libSceAgcDriver/Graphics/include/State.hpp"
#include "prx/libSceAgcDriver/Graphics/include/Texture.hpp"
#include "RdnaDecoder/RdnaInstructionDecoder.hpp"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <functional>
#include <map>
#include <shared_mutex>
#include <unordered_map>

namespace AgcDriver::Unified::Resolve::Plans {

namespace {

constexpr std::size_t Shards = 16;
constexpr std::size_t Misses = static_cast<std::size_t>(Miss::Count);
constexpr std::size_t Checks = static_cast<std::size_t>(Check::Count);
constexpr std::size_t Counts = static_cast<std::size_t>(Count::Count);

struct Entry {
    std::shared_ptr<const KeyPlans> held;
    std::uint64_t poisonedUntil = 0;
};

struct Shard {
    SrwMutex mutex;
    std::unordered_map<std::uint64_t, Entry> entries;
};

struct Table {
    std::array<Shard, Shards> shards;
    std::atomic<std::size_t> plans{0};
    std::atomic<std::size_t> bytes{0};
};

Table& table() {
    static auto& shared = *new Table();
    return shared;
}

Shard& shardOf(std::uint64_t key) {
    return table().shards[static_cast<std::size_t>(key ^ (key >> 29u)) & (Shards - 1u)];
}

struct Counters {
    std::array<std::atomic<std::uint64_t>, Misses> misses{};
    std::array<std::atomic<std::uint64_t>, Checks> checks{};
    std::array<std::atomic<std::uint64_t>, Counts> counts{};
    std::array<std::atomic<std::uint64_t>, Misses> total{};
    SrwMutex reasonMutex;
    std::map<std::string, std::uint64_t> reasons;
};

Counters& counters() {
    static auto& shared = *new Counters();
    return shared;
}

std::atomic<std::uint64_t>& frames() {
    static std::atomic<std::uint64_t> shared{1};
    return shared;
}

void hold(const Plan& plan) {
    auto& all = table();
    all.plans.fetch_add(1, std::memory_order_relaxed);
    all.bytes.fetch_add(plan.bytes, std::memory_order_relaxed);
}

void release(const Plan* plan) {
    if (plan == nullptr) return;
    auto& all = table();
    all.plans.fetch_sub(1, std::memory_order_relaxed);
    all.bytes.fetch_sub(plan->bytes, std::memory_order_relaxed);
}

void releaseAll(const Entry& entry) {
    if (entry.held == nullptr) return;
    release(entry.held->refusal.get());
    for (const auto& group : entry.held->groups) {
        for (const auto& [chosen, plan] : group.plans) release(plan.get());
    }
}

template <typename Drops>
std::size_t drop(Entry& entry, const Drops& drops) {
    auto kept = std::make_shared<KeyPlans>();
    std::size_t dropped = 0;
    if (const auto& refusal = entry.held->refusal; refusal != nullptr) {
        if (drops(*refusal)) release(refusal.get());
        else kept->refusal = refusal;
    }
    for (const auto& group : entry.held->groups) {
        PlanGroup left{group.choice, {}};
        for (const auto& held : group.plans) {
            if (drops(*held.second)) {
                release(held.second.get());
                ++dropped;
            } else {
                left.plans.push_back(held);
            }
        }
        if (!left.plans.empty()) kept->groups.push_back(std::move(left));
    }
    entry.held = kept->Count() != 0u || kept->refusal != nullptr ? std::move(kept) : nullptr;
    return dropped;
}

bool idle(const Plan& plan, std::uint64_t frame, std::uint64_t frames) {
    if (plan.refusal != nullptr) return plan.until <= frame;
    return plan.used.load(std::memory_order_relaxed) + frames < frame;
}

bool anyIdle(const KeyPlans& held, std::uint64_t frame, std::uint64_t frames) {
    if (held.refusal != nullptr && idle(*held.refusal, frame, frames)) return true;
    return std::ranges::any_of(held.groups, [&](const PlanGroup& group) {
        return std::ranges::any_of(group.plans, [&](const auto& plan) { return idle(*plan.second, frame, frames); });
    });
}

void sweep(Shard& shard, std::uint64_t frame, std::uint64_t frames) {
    std::vector<std::uint64_t> keys;
    {
        std::shared_lock lock(shard.mutex);
        for (const auto& [key, entry] : shard.entries) {
            if (entry.held != nullptr ? anyIdle(*entry.held, frame, frames) : entry.poisonedUntil <= frame) keys.push_back(key);
        }
    }
    if (keys.empty()) return;
    std::size_t evicted = 0;
    std::lock_guard lock(shard.mutex);
    for (const auto key : keys) {
        const auto at = shard.entries.find(key);
        if (at == shard.entries.end()) continue;
        if (at->second.held != nullptr) evicted += drop(at->second, [&](const Plan& plan) { return idle(plan, frame, frames); });
        if (at->second.held == nullptr && at->second.poisonedUntil <= frame) shard.entries.erase(at);
    }
    if (evicted != 0u) Note(Count::Evicted, evicted);
}

void sweepAll(std::uint64_t frame, std::uint64_t frames) {
    for (auto& shard : table().shards) sweep(shard, frame, frames);
}

bool overCap() {
    auto& all = table();
    constexpr std::size_t ByteCap = std::size_t{128} << 20u;
    return all.plans.load(std::memory_order_relaxed) >= PlanCap || all.bytes.load(std::memory_order_relaxed) >= ByteCap;
}

std::uint64_t mixChoice(std::uint64_t hash, std::uint64_t value) {
    hash ^= value + 0x9e3779b97f4a7c15ull + (hash << 6u) + (hash >> 2u);
    return hash * 0xbf58476d1ce4e5b9ull;
}

std::uint64_t mixWord(std::uint64_t hash, std::uint32_t value, std::uint32_t mask, bool zero) {
    return mixChoice(hash, (static_cast<std::uint64_t>(zero && (value & ~mask) == 0u ? 1u : 0u) << 32u) | (value & mask));
}

bool sameChoice(const Plan& left, const Plan& right) {
    if (!SameLists(left, right) || left.patchCount != right.patchCount || left.compared != right.compared || left.overlaps != right.overlaps || left.partialThreads != right.partialThreads || left.addresses.size() != right.addresses.size()) return false;
    for (std::size_t index = 0; index < left.addresses.size(); ++index) {
        const auto& x = left.addresses[index];
        const auto& y = right.addresses[index];
        if (x.position != y.position || x.keyMask != y.keyMask || x.learned.source != y.learned.source || ((x.learned.value ^ y.learned.value) & x.keyMask) != 0u) return false;
    }
    for (std::size_t index = 0; index < left.stages.size(); ++index) {
        if (left.stages[index].program.vertexKey != right.stages[index].program.vertexKey || left.stages[index].slots != right.stages[index].slots) return false;
    }
    return true;
}

bool stillHolds(const Plan& held, const Plan& plan) {
    if (held.stages.empty() || held.stages[0].program.result == nullptr || held.layout.split != plan.layout.split || held.layout.keys != plan.layout.keys || held.targetUses.size() != plan.targetUses.size()) return false;
    for (std::size_t index = 0; index < held.targetUses.size(); ++index) {
        if (held.targetUses[index].write != plan.targetUses[index].write) return false;
    }
    for (std::size_t index = 0; index < held.stages.size(); ++index) {
        const auto& x = held.stages[index];
        const auto& y = plan.stages[index];
        if (x.program.result != y.program.result || x.program.variant != y.program.variant || x.tableMap != y.tableMap || x.deferredImages.size() != y.deferredImages.size() || x.learn.owners.size() != y.learn.owners.size() || x.learn.storageWrittenVersion != y.learn.storageWrittenVersion || x.learn.imageSpans.size() != y.learn.imageSpans.size()) return false;
        for (std::size_t owner = 0; owner < x.learn.owners.size(); ++owner) {
            const auto now = x.learn.owners[owner].lock();
            if (now == nullptr || now != y.learn.owners[owner].lock()) return false;
        }
    }
    return true;
}

bool olderThan(const Plan& left, const Plan& right) {
    const auto leftFrame = left.used.load(std::memory_order_relaxed);
    const auto rightFrame = right.used.load(std::memory_order_relaxed);
    if (leftFrame != rightFrame) return leftFrame < rightFrame;
    return left.lastAccess.load(std::memory_order_relaxed) < right.lastAccess.load(std::memory_order_relaxed);
}

constexpr auto byChoice = [](const auto& plan, std::uint64_t chosen) { return plan.first < chosen; };

constexpr std::size_t ImageWords = 8;

bool resized(const std::array<std::uint32_t, ImageWords>& before, const std::array<std::uint32_t, ImageWords>& now) {
    if (((before[1] ^ now[1]) & ReadLists::ImageKeyBits(1u, false)) != 0u) return true;
    return !std::equal(before.begin() + 2, before.end(), now.begin() + 2);
}

bool sameShaderData(std::span<const std::uint32_t> left, std::span<const std::uint32_t> right, const ShaderRecompiler::IrBindingLayout& layout) {
    constexpr std::size_t MetadataWords = sizeof(ShaderRecompiler::RuntimeAbi::ResourceMetadata) / sizeof(std::uint32_t);
    constexpr std::size_t DescriptorAt = offsetof(ShaderRecompiler::RuntimeAbi::ResourceMetadata, descriptor) / sizeof(std::uint32_t);
    if (left.size() != right.size()) return false;
    const std::size_t first = layout.ImageMetadataDword();
    const std::size_t end = first + layout.runtimeImageCount * MetadataWords;
    for (std::size_t index = 0; index < left.size(); ++index) {
        if (left[index] == right[index]) continue;
        const auto member = index >= first && index < end ? (index - first) % MetadataWords : 0u;
        if (member < DescriptorAt || ((left[index] ^ right[index]) & ReadLists::ImageKeyBits(static_cast<std::uint32_t>(member - DescriptorAt), true)) != 0u) return false;
    }
    return true;
}

bool samePushConstants(const StageProgram& left, const StageProgram& right) {
    const auto& a = left.words.pushConstants;
    const auto& b = right.words.pushConstants;
    if (a == b) return true;
    if (a.size() != b.size() || a.size() % sizeof(std::uint32_t) != 0u || left.variant == nullptr) return false;
    std::vector<std::uint32_t> leftWords(a.size() / sizeof(std::uint32_t));
    std::vector<std::uint32_t> rightWords(leftWords.size());
    std::memcpy(leftWords.data(), a.data(), a.size());
    std::memcpy(rightWords.data(), b.data(), b.size());
    return sameShaderData(leftWords, rightWords, left.variant->info.bindings);
}

bool sameBindingWords(const StageProgram& left, const StageProgram& right) {
    const auto& a = left.words.bindings;
    const auto& b = right.words.bindings;
    if (a == b) return true;
    if (a.size() != b.size() || left.variant == nullptr || left.shape == nullptr) return false;
    for (std::size_t index = 0; index < a.size(); ++index) {
        if (a[index] == b[index]) continue;
        if (a[index].first != b[index].first || a[index].first != left.shape->shaderData || !sameShaderData(a[index].second, b[index].second, left.variant->info.bindings)) return false;
    }
    return true;
}

bool sameSnapshot(const ShaderRecompiler::ResourceSnapshot& a, const ShaderRecompiler::ResourceSnapshot& b) {
    return a.buffers == b.buffers && a.knownBuffers == b.knownBuffers && a.images == b.images && a.samplers == b.samplers && a.flattenedSrt == b.flattenedSrt && a.userData == b.userData;
}

const char* stageDifference(const ResolvedStage& a, const ResolvedStage& b) {
    const auto& left = a.program;
    const auto& right = b.program;
    if (left.stage != right.stage || left.codeAddress != right.codeAddress) return "program";
    if (left.pushOffset != right.pushOffset) return "push offset";
    if (left.result != right.result && (left.result == nullptr || right.result == nullptr || !(left.result->spirv.ContentHash() == right.result->spirv.ContentHash()))) return "module";
    if (left.variant != right.variant) return "variant";
    if ((left.capture == nullptr) != (right.capture == nullptr)) return "capture presence";
    if (left.capture != nullptr && left.capture != right.capture && !sameSnapshot(left.capture->snapshot, right.capture->snapshot)) return "captured resources";
    if (!samePushConstants(left, right)) return "push constants";
    if (!sameBindingWords(left, right)) return "binding words";
    if (left.words.poisonedSrtReads != right.words.poisonedSrtReads) return "poisoned SRT reads";
    if (left.targetMerges != right.targetMerges) return "target merges";
    if (left.vertexAttributes.size() != right.vertexAttributes.size()) return "vertex attributes";
    for (std::size_t index = 0; index < left.vertexAttributes.size(); ++index) {
        const auto& x = left.vertexAttributes[index];
        const auto& y = right.vertexAttributes[index];
        if (x.location != y.location || x.components != y.components || x.fetchIndex != y.fetchIndex || x.formatComponents != y.formatComponents || x.resource.fields != y.resource.fields) return "vertex attributes";
    }
    if (a.slots != b.slots) return "slots";
    if ((a.tableMap == nullptr) != (b.tableMap == nullptr)) return "table map";
    if (a.owners.size() != b.owners.size()) return "image owners";
    for (std::size_t index = 0; index < a.owners.size(); ++index) {
        if (a.owners[index] != b.owners[index]) return "image owners";
    }
    if (a.deferredImages.size() != b.deferredImages.size()) return "deferred images";
    for (std::size_t index = 0; index < a.deferredImages.size(); ++index) {
        const auto& x = a.deferredImages[index];
        const auto& y = b.deferredImages[index];
        if (x.index != y.index || x.request.kind != y.request.kind || x.request.flags != y.request.flags || x.request.words != y.request.words) return "deferred images";
    }
    if (a.knownBuffers.size() != b.knownBuffers.size()) return "known buffers";
    for (std::size_t index = 0; index < a.knownBuffers.size(); ++index) {
        const auto& x = a.knownBuffers[index];
        const auto& y = b.knownBuffers[index];
        if (x.address != y.address || x.bytes != y.bytes || x.written != y.written || x.pointer != y.pointer) return "known buffers";
    }
    return nullptr;
}

constexpr std::size_t ColourSlots = 8;
constexpr std::size_t CmaskBases = 8;
constexpr std::size_t FmaskBases = 16;
constexpr std::size_t DccBases = 24;
constexpr std::size_t DepthRead = 32;
constexpr std::size_t StencilRead = 33;
constexpr std::size_t DepthWrite = 34;
constexpr std::size_t StencilWrite = 35;
constexpr std::size_t HtileBase = 36;
constexpr std::uint32_t ColourStride = 0xf;
constexpr std::uint32_t BaseVertexRegister = 0x24a;
constexpr std::size_t MaxStages = 8;
constexpr std::uint64_t KeyedAddressBytes = std::uint64_t{1} << 16u;

using Deltas = std::array<std::uint64_t, TargetBases>;

struct BaseRegister {
    std::size_t base = TargetBases;
    bool high = false;
};

BaseRegister baseRegisterOf(std::uint32_t offset) {
    switch (offset) {
        case 0x005u: return {HtileBase, false};
        case 0x012u: return {DepthRead, false};
        case 0x013u: return {StencilRead, false};
        case 0x014u: return {DepthWrite, false};
        case 0x015u: return {StencilWrite, false};
        case 0x01au: return {DepthRead, true};
        case 0x01bu: return {StencilRead, true};
        case 0x01cu: return {DepthWrite, true};
        case 0x01du: return {StencilWrite, true};
        case 0x01eu: return {HtileBase, true};
        default: break;
    }
    if (offset >= 0x318u && offset < 0x318u + ColourSlots * ColourStride) {
        const auto slot = static_cast<std::size_t>((offset - 0x318u) / ColourStride);
        switch ((offset - 0x318u) % ColourStride) {
            case 0x0u: return {slot, false};
            case 0x7u: return {CmaskBases + slot, false};
            case 0x9u: return {FmaskBases + slot, false};
            case 0xdu: return {DccBases + slot, false};
            default: return {};
        }
    }
    if (offset >= 0x390u && offset < 0x390u + 4u * ColourSlots) return {static_cast<std::size_t>(offset - 0x390u), true};
    return {};
}

std::uint64_t combined(std::span<const PatchWord> patch, const TargetBase& base) {
    const std::uint64_t low = base.low < patch.size() ? patch[base.low].value : 0u;
    const std::uint64_t high = base.high < patch.size() ? patch[base.high].value : 0u;
    return ((high & 0xffu) << 40u) | (low << 8u);
}

bool shift(std::uint64_t& field, std::uint64_t delta) {
    if (field == 0u || delta == 0u) return true;
    field += delta;
    return field != 0u;
}

bool relocate(Graphics::ColorTarget& target, const Deltas& deltas) {
    if (target.slot >= ColourSlots) return false;
    const auto slot = static_cast<std::size_t>(target.slot);
    const auto colour = deltas[slot];
    const auto dcc = deltas[DccBases + slot];
    return shift(target.address, colour) && shift(target.surfaceAddress, colour) && shift(target.arrayAddress, colour) && shift(target.cmaskAddress, deltas[CmaskBases + slot]) && shift(target.fmaskAddress, deltas[FmaskBases + slot]) && shift(target.dccAddress, dcc) && shift(target.chainDccAddress, dcc);
}

bool relocate(Graphics::State& state, const Deltas& deltas) {
    for (auto& target : state.colors) {
        if (!relocate(target, deltas)) return false;
    }
    if (!relocate(state.color, deltas)) return false;
    if (!state.depth) return true;
    auto& depth = *state.depth;
    return shift(depth.address, deltas[DepthRead]) && shift(depth.stencilAddress, deltas[StencilRead]) && shift(depth.htileAddress, deltas[HtileBase]);
}

bool clearWordOf(std::uint32_t offset, ClearWord& clear) {
    if (offset < StructKey::ClearWordBase) return false;
    clear.slot = (offset - StructKey::ClearWordBase) / StructKey::ColourRegisterStride;
    clear.word = (offset - StructKey::ClearWordBase) % StructKey::ColourRegisterStride;
    return clear.slot < StructKey::ColourSlotCount && clear.word < 2u;
}

bool clearsDiffer(const Graphics::ColorTarget& target, const ClearWord& clear, std::uint32_t value) {
    return target.slot == clear.slot && target.clearWords[clear.word] != value;
}

bool clearsDiffer(const Graphics::State& state, const Plan& plan, std::span<const PatchWord> patch) {
    return std::ranges::any_of(plan.clears, [&](const ClearWord& clear) {
        const auto value = patch[clear.position].value;
        return (state.hasColorTarget && clearsDiffer(state.color, clear, value)) || std::ranges::any_of(state.colors, [&](const Graphics::ColorTarget& target) { return clearsDiffer(target, clear, value); });
    });
}

void takeClears(Graphics::State& state, const Plan& plan, std::span<const PatchWord> patch) {
    for (const auto& clear : plan.clears) {
        const auto value = patch[clear.position].value;
        if (state.hasColorTarget && state.color.slot == clear.slot) state.color.clearWords[clear.word] = value;
        for (auto& target : state.colors) {
            if (target.slot == clear.slot) target.clearWords[clear.word] = value;
        }
    }
}

struct ClearedStates {
    static constexpr std::size_t Slots = 256;
    struct Held {
        std::shared_ptr<const Graphics::State> learned;
        std::shared_ptr<const Graphics::State> cleared;
    };
    std::vector<Held> held = std::vector<Held>(Slots);

    std::shared_ptr<const Graphics::State> Take(const Plan& plan, std::span<const PatchWord> patch) {
        const auto address = reinterpret_cast<std::uintptr_t>(plan.state.get());
        auto& entry = held[static_cast<std::size_t>((address >> 4u) ^ (address >> 14u)) & (Slots - 1u)];
        if (entry.learned == plan.state && !clearsDiffer(*entry.cleared, plan, patch)) return entry.cleared;
        auto made = std::make_shared<Graphics::State>(*plan.state);
        takeClears(*made, plan, patch);
        entry = {plan.state, std::move(made)};
        return entry.cleared;
    }
};

bool reachable(const Graphics::State& state, const Deltas& deltas) {
    const bool gcn = ShaderRecompiler::GcnGuestShaders();
    for (const auto& target : state.colors) {
        const auto slot = static_cast<std::size_t>(target.slot);
        if (deltas[slot] != 0u && !GuestMemory::Accessible(reinterpret_cast<const void*>(static_cast<std::uintptr_t>(target.address)), target.bytes, true)) return false;
        if (!gcn && target.samples == 1u && target.cmaskAddress != 0u && deltas[CmaskBases + slot] != 0u && !GuestMemory::Accessible(reinterpret_cast<const void*>(static_cast<std::uintptr_t>(target.cmaskAddress)), target.cmaskBytes, true)) return false;
    }
    return true;
}

bool overlaps(const GuestUse& left, const GuestUse& right) {
    return left.size != 0u && right.size != 0u && left.address < right.address + right.size && right.address < left.address + left.size;
}

}

bool IsTargetAddress(std::uint32_t contextOffset) {
    return baseRegisterOf(contextOffset).base < TargetBases;
}

std::uint32_t InstancePatches(const Graphics::State& state, const DrawFacts& facts) {
    const auto& tessellation = state.stages.tessellation;
    if (!tessellation || facts.instanceCount <= 1u || tessellation->breakAtInstance || tessellation->inputControlPoints == 0u) return 0u;
    return facts.indexCount / tessellation->inputControlPoints;
}

void LearnPatch(Plan& plan, std::span<const PatchWord> patch) {
    plan.compared.clear();
    plan.addresses.clear();
    plan.clears.clear();
    plan.bases = {};
    const bool gcn = ShaderRecompiler::GcnGuestShaders();
    for (std::size_t index = 0; index < patch.size(); ++index) {
        const auto& word = patch[index];
        const auto source = word.Source();
        if (source != PatchSource::Context && source != PatchSource::UserConfig) continue;
        const auto position = static_cast<std::uint32_t>(index);
        if (source == PatchSource::UserConfig && word.Index() == BaseVertexRegister) continue;
        ClearWord clear{position};
        if (source == PatchSource::Context && clearWordOf(word.Index(), clear)) {
            plan.clears.push_back(clear);
            continue;
        }
        const auto place = source == PatchSource::Context ? baseRegisterOf(word.Index()) : BaseRegister{};
        if (place.base >= TargetBases) {
            plan.compared.emplace_back(position, word);
            continue;
        }
        auto& base = plan.bases[place.base];
        (place.high ? base.high : base.low) = position;
        const auto keyMask = !place.high ? AddressKeyBits : gcn && place.base < DepthRead ? ~0u : ~AddressKeyBits;
        plan.addresses.push_back({position, keyMask, word});
    }
    for (auto& base : plan.bases) base.learned = combined(patch, base);
}

void OverlapPattern(const ResolvedDraw& draw, std::vector<std::uint32_t>& pattern) {
    pattern.clear();
    const auto& uses = draw.uses;
    const auto begin = std::min(draw.targetBegin, uses.size());
    const auto end = std::clamp(draw.targetEnd, begin, uses.size());
    for (auto target = begin; target < end; ++target) {
        for (std::size_t other = 0; other < uses.size(); ++other) {
            if (other == target || (other >= begin && other < target) || !overlaps(uses[target], uses[other])) continue;
            const auto region = other < begin ? 0u : other < end ? 1u : 2u;
            const auto index = other < begin ? other : other < end ? other - begin : other - end;
            const bool same = uses[target].address == uses[other].address && uses[target].size == uses[other].size;
            pattern.push_back((static_cast<std::uint32_t>(target - begin) << 24u) | (region << 22u) | ((static_cast<std::uint32_t>(index) & 0xfffffu) << 2u) | (same ? 1u : 2u));
        }
    }
}

bool Enabled() {
    static const bool on = [] {
        const char* recordReplay = std::getenv("APS5_RECODE_RECORD_REPLAY");
        return recordReplay == nullptr || *recordReplay == '\0' || std::strcmp(recordReplay, "0") != 0;
    }();
    return on;
}

std::uint64_t Frame() {
    return frames().load(std::memory_order_relaxed);
}

void NoteFlip() {
    const auto frame = frames().fetch_add(1, std::memory_order_relaxed) + 1u;
    EndFrame(frame);
}

std::size_t KeyPlans::Count() const {
    std::size_t count = 0;
    for (const auto& group : groups) count += group.plans.size();
    return count;
}

Found Lookup(std::uint64_t key, std::uint64_t frame) {
    Found found;
    auto& shard = shardOf(key);
    std::shared_lock lock(shard.mutex);
    const auto at = shard.entries.find(key);
    if (at == shard.entries.end()) return found;
    found.poisoned = at->second.poisonedUntil > frame;
    if (found.poisoned || at->second.held == nullptr) return found;
    if (const auto& refusal = at->second.held->refusal; refusal != nullptr && refusal->until <= frame) return found;
    found.held = at->second.held;
    return found;
}

void Choose(Plan& plan) {
    plan.choice = {};
    plan.chosen = 0u;
    if (plan.stages.size() > MaxStages) return;
    auto& choice = plan.choice;
    std::uint64_t hash = 0;
    for (std::size_t index = 0; index < plan.stages.size(); ++index) {
        const auto& stage = plan.stages[index];
        if (stage.source.decodesVertex) {
            choice.vertexStages |= 1u << index;
            hash = mixChoice(hash, stage.program.vertexKey);
        }
        const auto& list = stage.program.readList;
        if (list == nullptr || list->shape == nullptr) continue;
        const auto masks = ReadLists::KeyMasks(*list);
        for (const auto leaf : list->shape->userChecks) {
            const auto kind = list->shape->kinds[leaf];
            const auto mask = masks[leaf];
            const bool zero = kind != ReadLists::LeafKind::Image && mask != ~std::uint32_t{0};
            if (kind == ReadLists::LeafKind::Pass || (mask == 0u && !zero)) continue;
            choice.words.push_back({static_cast<std::uint8_t>(index), static_cast<std::uint8_t>(leaf), zero, mask});
            hash = mixWord(hash, list->learned[leaf], mask, zero);
        }
    }
    for (const auto& [position, word] : plan.compared) {
        choice.patched.emplace_back(position, ~std::uint32_t{0});
        hash = mixWord(hash, word.value, ~std::uint32_t{0}, false);
    }
    for (const auto& address : plan.addresses) {
        choice.patched.emplace_back(address.position, address.keyMask);
        hash = mixWord(hash, address.learned.value, address.keyMask, false);
    }
    plan.chosen = hash;
}

namespace {

std::uint64_t chosenBy(const Choice& choice, const Plan& sample, const Live& live, DrawInputs& inputs) {
    std::uint64_t hash = 0;
    std::size_t next = 0;
    for (std::size_t index = 0; index < sample.stages.size(); ++index) {
        const bool decodes = ((choice.vertexStages >> index) & 1u) != 0u;
        if (!decodes && (next >= choice.words.size() || choice.words[next].stage != index)) continue;
        auto& stage = inputs.At(inputs.Of(sample.stages[index].source, *live.shader, live.registry, live.lookup));
        if (decodes) {
            if (!stage.decoded && stage.snapshot != nullptr) DrawInputs::DecodeVertex(stage);
            hash = mixChoice(hash, stage.vertexFormat);
        }
        for (; next < choice.words.size() && choice.words[next].stage == index; ++next) {
            const auto& word = choice.words[next];
            hash = mixWord(hash, word.word < stage.userData.size() ? stage.userData[word.word] : 0u, word.mask, word.zero);
        }
    }
    for (const auto& [position, mask] : choice.patched) hash = mixWord(hash, position < live.patch.size() ? live.patch[position].value : 0u, mask, false);
    return hash;
}

}

void Select(const Found& found, const Live& live, Candidates& out) try {
    out.clear();
    if (found.held == nullptr || live.shader == nullptr || live.lookup == nullptr) return;
    static FastTls<DrawInputs> ownInputs;
    if (live.inputs == nullptr) ownInputs.Get().Begin(live.operation != nullptr ? &live.operation->draw : nullptr);
    auto& inputs = live.inputs != nullptr ? *live.inputs : ownInputs.Get();
    for (const auto& group : found.held->groups) {
        const auto chosen = chosenBy(group.choice, *group.plans.front().second, live, inputs);
        for (auto at = std::lower_bound(group.plans.begin(), group.plans.end(), chosen, byChoice); at != group.plans.end() && at->first == chosen; ++at) out.push_back({at->second->lastAccess.load(std::memory_order_relaxed), &at->second});
    }
    if (out.size() > 1u) std::ranges::sort(out, std::ranges::greater{}, &Candidate::access);
} catch (const std::exception&) {
    out.clear();
}

void Touch(const Plan& plan, std::uint64_t frame) {
    if (plan.used.load(std::memory_order_relaxed) != frame) plan.used.store(frame, std::memory_order_relaxed);
    plan.lastAccess.store(static_cast<std::uint64_t>(Waits::Now()), std::memory_order_relaxed);
}

void Store(std::shared_ptr<const Plan> plan, std::uint64_t frame) {
    if (plan == nullptr || plan->key == 0u) return;
    if (plan->refusal == nullptr && overCap()) {
        sweepAll(frame, 1u);
        if (overCap()) {
            Note(Count::Refused);
            NoteRefusal("plan memory cap");
            return;
        }
    }
    Touch(*plan, frame);
    auto& shard = shardOf(plan->key);
    std::lock_guard lock(shard.mutex);
    auto& entry = shard.entries[plan->key];
    if (entry.poisonedUntil > frame) return;
    if (plan->refusal != nullptr) {
        if (entry.held != nullptr && entry.held->Count() != 0u) return;
        releaseAll(entry);
        hold(*plan);
        auto next = std::make_shared<KeyPlans>();
        next->refusal = std::move(plan);
        entry.held = std::move(next);
        return;
    }
    if (entry.held != nullptr) {
        for (const auto& group : entry.held->groups) {
            if (!(group.choice == plan->choice)) continue;
            for (auto at = std::lower_bound(group.plans.begin(), group.plans.end(), plan->chosen, byChoice); at != group.plans.end() && at->first == plan->chosen; ++at) {
                const auto& held = *at->second;
                if (!sameChoice(held, *plan) || !stillHolds(held, *plan)) continue;
                for (std::size_t index = 0; index < held.stages.size(); ++index) held.stages[index].learn.stamps.Store(plan->stages[index].learn.stamps.Load());
                Touch(held, frame);
                return;
            }
        }
    }
    auto next = entry.held != nullptr ? std::make_shared<KeyPlans>(*entry.held) : std::make_shared<KeyPlans>();
    if (next->refusal != nullptr) release(next->refusal.get());
    next->refusal.reset();
    hold(*plan);
    const auto evict = [&](PlanGroup& from, std::size_t index) {
        release(from.plans[index].second.get());
        Note(Count::Evicted);
        from.plans.erase(from.plans.begin() + static_cast<std::ptrdiff_t>(index));
    };
    if (next->Count() >= PlansPerKey) {
        PlanGroup* from = nullptr;
        std::size_t oldest = 0;
        for (auto& group : next->groups) {
            for (std::size_t index = 0; index < group.plans.size(); ++index) {
                if (from != nullptr && !olderThan(*group.plans[index].second, *from->plans[oldest].second)) continue;
                from = &group;
                oldest = index;
            }
        }
        if (from != nullptr) evict(*from, oldest);
        std::erase_if(next->groups, [](const PlanGroup& group) { return group.plans.empty(); });
    }
    auto group = std::ranges::find_if(next->groups, [&](const PlanGroup& held) { return held.choice == plan->choice; });
    if (group == next->groups.end()) group = next->groups.insert(next->groups.end(), PlanGroup{plan->choice, {}});
    const auto first = static_cast<std::size_t>(std::lower_bound(group->plans.begin(), group->plans.end(), plan->chosen, byChoice) - group->plans.begin());
    std::size_t count = 0;
    std::size_t oldest = first;
    std::size_t same = PlansPerKey + 1u;
    for (; first + count < group->plans.size() && group->plans[first + count].first == plan->chosen; ++count) {
        const auto& held = *group->plans[first + count].second;
        if (sameChoice(held, *plan)) same = first + count;
        if (olderThan(held, *group->plans[oldest].second)) oldest = first + count;
    }
    if (same <= PlansPerKey) evict(*group, same);
    else if (count >= PlansPerChoice) evict(*group, oldest);
    group->plans.emplace(group->plans.begin() + static_cast<std::ptrdiff_t>(first), plan->chosen, std::move(plan));
    entry.held = std::move(next);
}

void Poison(std::uint64_t key, std::uint64_t frame) {
    auto& shard = shardOf(key);
    std::lock_guard lock(shard.mutex);
    auto& entry = shard.entries[key];
    releaseAll(entry);
    entry.held.reset();
    entry.poisonedUntil = frame + PoisonFrames;
    Note(Count::Poisoned);
}

void EndFrame(std::uint64_t frame) {
    static_assert(Shards == SweepFrames);
    sweep(table().shards[static_cast<std::size_t>(frame % SweepFrames)], frame, IdleFrames);
}

void Clear() {
    for (auto& shard : table().shards) {
        std::lock_guard lock(shard.mutex);
        for (const auto& [key, entry] : shard.entries) releaseAll(entry);
        shard.entries.clear();
    }
}

std::size_t PlanCount() {
    return table().plans.load(std::memory_order_relaxed);
}

std::size_t PlanBytes() {
    return table().bytes.load(std::memory_order_relaxed);
}

std::size_t EstimateBytes(const Plan& plan) {
    std::size_t bytes = sizeof(Plan) + plan.compared.size() * sizeof(std::pair<std::uint32_t, PatchWord>) + plan.addresses.size() * sizeof(AddressWord) + plan.clears.size() * sizeof(ClearWord) + plan.overlaps.size() * sizeof(std::uint32_t) + plan.targetUses.size() * sizeof(GuestUse) + plan.layout.bindings.size() * sizeof(Bindings::Binding) + (plan.layout.keys[0].size() + plan.layout.keys[1].size()) * sizeof(std::uint32_t);
    for (const auto& stage : plan.stages) {
        bytes += sizeof(PlanStage) + stage.slots.size() * sizeof(std::uint32_t) + stage.deferredImages.size() * sizeof(Heap::DeferredImage);
        bytes += stage.learn.owners.size() * sizeof(std::weak_ptr<const void>) + (stage.learn.imageUses.size() + stage.learn.tableUses.size()) * sizeof(Heap::ImageUse) + stage.learn.imageSpans.size() * sizeof(Heap::Span);
        bytes += (stage.deferredImageIndex.size() + stage.deferredUseIndex.size()) * sizeof(std::uint16_t);
        bytes += stage.program.vertexAttributes.size() * sizeof(ShaderRecompiler::VertexAttribute) + stage.program.words.pushConstants.size();
        for (const auto& [position, words] : stage.program.words.bindings) bytes += sizeof(position) + words.size() * sizeof(std::uint32_t);
    }
    return bytes;
}

bool SameLists(const Plan& left, const Plan& right) {
    if (left.stages.size() != right.stages.size() || left.dispatch != right.dispatch) return false;
    for (std::size_t index = 0; index < left.stages.size(); ++index) {
        const auto& a = left.stages[index].program.readList;
        const auto& b = right.stages[index].program.readList;
        if (a == b) continue;
        if (a == nullptr || b == nullptr || a->shape == nullptr || a->shape != b->shape || a->signature != b->signature) return false;
    }
    return true;
}

Miss MissOf(ReadLists::Outcome outcome) {
    switch (outcome) {
        case ReadLists::Outcome::Hit: return Miss::None;
        case ReadLists::Outcome::KeyChanged: return Miss::KeyChanged;
        case ReadLists::Outcome::ImageMoved: return Miss::ImageMoved;
        case ReadLists::Outcome::GpuOwned: return Miss::GpuOwned;
        case ReadLists::Outcome::Unreadable: return Miss::Unreadable;
        case ReadLists::Outcome::ShortUserData: return Miss::ShortUserData;
        default: return Miss::Unsafe;
    }
}

bool IsIndirectDraw(const Operation& operation) {
    return IsDraw(operation.kind) && (operation.draw.indirect || operation.kind == OpKind::DrawIndirect);
}

Miss Gate(const Operation& operation, std::size_t patchWords, bool indirectPlans) {
    if (!IsDraw(operation.kind) && !IsDispatch(operation.kind)) return Miss::Sync;
    if (!indirectPlans && IsIndirectDraw(operation)) return Miss::GpuWritten;
    if (!operation.structure.Present() || patchWords == 0u || patchWords != operation.structure.patchCount) return Miss::Unplanned;
    return Miss::None;
}

std::uint32_t DrawInputs::Of(const StageSource& source, const Registers& shader, const void* registry, ProgramLookup lookup) {
    for (std::uint32_t index = 0; index < count; ++index) {
        const auto& known = held[index];
        if (known.address == source.address && known.type == source.type && known.resourceRegister == source.resourceRegister && known.userDataBase == source.userDataBase && known.hiddenUserWords == source.hiddenUserWords && known.mergedPointer == source.mergedPointer && known.compute == source.compute && known.nullPixel == source.nullPixel) return index;
    }
    if (count == held.size()) held.emplace_back();
    auto& made = held[count];
    made.address = source.address;
    made.type = source.type;
    made.resourceRegister = source.resourceRegister;
    made.userDataBase = source.userDataBase;
    made.hiddenUserWords = source.hiddenUserWords;
    made.mergedPointer = source.mergedPointer;
    made.compute = source.compute;
    made.nullPixel = source.nullPixel;
    made.decoded = false;
    made.reads.clear();
    made.userData.clear();
    made.snapshot = lookup(registry, source.address, source.type);
    std::uint32_t words = 0;
    if (source.compute) {
        words = (DriverDetail::readRegister(shader, source.resourceRegister) >> 1u) & 0x1fu;
    } else if (!source.nullPixel) {
        const auto resources = DriverDetail::readUserData(shader, source.resourceRegister);
        words = ((resources >> 1u) & 0x1fu) | (((resources >> 27u) & 1u) << 5u);
    }
    made.countRefused = words > 32u;
    if (made.countRefused) return count++;
    if (source.mergedPointer != 0u) {
        constexpr std::size_t MergedWords = 8;
        const auto pointer = [&](std::uint32_t offset) {
            const auto found = shader.find(offset);
            return found == shader.end() ? 0u : static_cast<std::uint32_t>((*found).second);
        };
        made.userData.assign(MergedWords, 0u);
        made.userData[0] = pointer(source.mergedPointer);
        made.userData[1] = pointer(source.mergedPointer + 1u);
        const auto address = static_cast<std::uint64_t>(made.userData[0]) | (static_cast<std::uint64_t>(made.userData[1]) << 32u);
        if (source.mergedPointerRequired && (address == 0u || !GuestMemory::Accessible(reinterpret_cast<const void*>(static_cast<std::uintptr_t>(address)), 8u))) made.countRefused = true;
    }
    for (std::uint32_t word = 0; word < words; ++word) made.userData.push_back(DriverDetail::readUserData(shader, source.userDataBase + word));
    if (source.readsIndices) {
        if (facts == nullptr || made.userData.size() < ShaderRecompiler::MeshIndexBufferUserWord + 4u) made.countRefused = true;
        else std::ranges::copy(MeshIndexWords(*facts), made.userData.begin() + ShaderRecompiler::MeshIndexBufferUserWord);
    }
    return count++;
}

void DrawInputs::DecodeVertex(StageInputs& inputs) {
    inputs.vertex = DriverDetail::DecodeOrderedVertexStageInfo(inputs.snapshot->header, inputs.snapshot->headerAddress, inputs.userData, inputs.reads, inputs.hiddenUserWords);
    inputs.vertexFormat = VertexFormatHash(inputs.vertex);
    inputs.decoded = true;
}

Miss Replay(const Plan& plan, const Live& live, ResolvedDraw& out, Check& check, bool* targetsMoved) try {
    const auto fail = [&](Check failed) {
        check = failed;
        return Miss::Check;
    };
    if (targetsMoved != nullptr) *targetsMoved = false;
    if (plan.refusal != nullptr || live.operation == nullptr || live.shader == nullptr || live.lookup == nullptr || live.bufferUses == nullptr) return Miss::Unplanned;
    const auto& operation = *live.operation;
    if (plan.patchCount != live.patch.size()) return fail(Check::Patch);
    if (plan.state != nullptr && plan.instancePatches != InstancePatches(*plan.state, operation.draw)) return fail(Check::Patch);
    for (const auto& [position, word] : plan.compared) {
        if (position >= live.patch.size() || !(live.patch[position] == word)) return fail(Check::Patch);
    }
    bool differs = false;
    for (const auto& address : plan.addresses) {
        if (address.position >= live.patch.size()) return fail(Check::Patch);
        const auto& word = live.patch[address.position];
        if (word.source != address.learned.source || ((word.value ^ address.learned.value) & address.keyMask) != 0u) return fail(Check::TargetBits);
        differs = differs || word.value != address.learned.value;
    }
    Deltas deltas{};
    bool moved = false;
    if (differs) {
        for (std::size_t index = 0; index < TargetBases; ++index) {
            const auto& base = plan.bases[index];
            if (base.low == NoWord && base.high == NoWord) continue;
            const auto now = combined(live.patch, base);
            if ((now < KeyedAddressBytes) != (base.learned < KeyedAddressBytes)) return fail(Check::TargetBits);
            deltas[index] = now - base.learned;
            moved = moved || deltas[index] != 0u;
        }
        const auto inPlace = [&](std::size_t read, std::size_t write) { return (combined(live.patch, plan.bases[read]) == combined(live.patch, plan.bases[write])) == (plan.bases[read].learned == plan.bases[write].learned); };
        if (!inPlace(DepthRead, DepthWrite) || !inPlace(StencilRead, StencilWrite)) return fail(Check::TargetBits);
    }
    const auto stageCount = plan.stages.size();
    struct ReplayScratch {
        DrawInputs inputs;
        std::vector<ReadLists::RunState> runStates;
        std::vector<StageProgram> programs;
        std::array<std::vector<Heap::ImageUse>, MaxStages> movedImageUses{};
        std::vector<std::pair<std::uint64_t, std::uint64_t>> held;
        std::vector<std::uint32_t> pattern;
        ClearedStates clearedStates;
    };
    static FastTls<ReplayScratch> scratchTls;
    auto& scratch = scratchTls.Get();
    if (live.inputs == nullptr) scratch.inputs.Begin(&operation.draw);
    auto& inputs = live.inputs != nullptr ? *live.inputs : scratch.inputs;
    auto& runStates = scratch.runStates;
    if (stageCount > MaxStages) return Miss::Unplanned;
    if (runStates.size() < stageCount) runStates.resize(stageCount);
    const auto& shader = *live.shader;
    std::array<std::uint32_t, MaxStages> inputOf{};
    for (std::size_t index = 0; index < stageCount; ++index) {
        const auto& source = plan.stages[index].source;
        inputOf[index] = inputs.Of(source, shader, live.registry, live.lookup);
        auto& stageInputs = inputs.At(inputOf[index]);
        if (stageInputs.snapshot == nullptr || stageInputs.snapshot != source.snapshot) return fail(Check::Program);
        if (source.compute && (DriverDetail::SkippedShader(source.address) || DriverDetail::RefusedDispatch(source.address))) return fail(Check::Program);
        if (stageInputs.countRefused) return fail(Check::UserData);
        if (!source.decodesVertex) continue;
        if (!stageInputs.decoded) DrawInputs::DecodeVertex(stageInputs);
        if (stageInputs.vertexFormat != plan.stages[index].program.vertexKey) return fail(Check::Vertex);
    }
    for (std::size_t index = 0; index < stageCount; ++index) {
        const auto& stage = plan.stages[index];
        if (stage.program.readList == nullptr) return Miss::Unplanned;
        const auto& list = *stage.program.readList;
        if (list.registeredImages && list.allocationsGeneration != live.allocationsGeneration) return Miss::Allocations;
        if (live.cache != nullptr) live.cache->Restart();
        if (const auto outcome = ReadLists::Run(list, inputs.At(inputOf[index]).userData, live.reader, runStates[index], stage.allDirectImagesDeferred); outcome != ReadLists::Outcome::Hit) return MissOf(outcome);
    }
    std::shared_ptr<Graphics::State> movedState;
    if (moved && !plan.dispatch) {
        if (plan.state == nullptr) return Miss::Unplanned;
        movedState = std::make_shared<Graphics::State>(*plan.state);
        if (!relocate(*movedState, deltas) || !reachable(*movedState, deltas)) return fail(Check::TargetMemory);
        takeClears(*movedState, plan, live.patch);
    }
    out = ResolvedDraw{operation, {}, {}, true};
    for (std::size_t index = 0; index < stageCount; ++index) {
        const auto& stage = plan.stages[index];
        const auto& stageInputs = inputs.At(inputOf[index]);
        if (index == 0u && !plan.dispatch && stage.program.result != nullptr) out.offsets = OffsetsOf(*stage.program.result, stageInputs.userData, 8u - stage.source.hiddenUserWords, stage.source.userDataBase, stage.source.mergedPointer != 0u ? 8u : 0u);
        if (!stage.source.decodesVertex) continue;
        for (const auto& read : stageInputs.reads) {
            if (read.address != 0u && read.size != 0u) out.decodeReads.emplace_back(read.address, static_cast<std::uint64_t>(read.size));
        }
    }
    auto& programs = scratch.programs;
    programs.clear();
    programs.resize(stageCount);
    std::array<bool, MaxStages> stageMovedImage{};
    for (std::size_t index = 0; index < stageCount; ++index) {
        const auto& stage = plan.stages[index];
        const auto& learned = stage.program;
        const auto& list = *learned.readList;
        const auto& runState = runStates[index];
        auto& program = programs[index];
        TakeReadList(list, runState, program, out.decodeReads);
        if (runState.changed && learned.capture != nullptr) {
            if (program.capture->snapshot.samplers != learned.capture->snapshot.samplers) return fail(Check::Slots);
            if (!runState.imageMoved) {
                if (program.capture->snapshot.images != learned.capture->snapshot.images) return fail(Check::Slots);
            } else {
                const auto& curImages = program.capture->snapshot.images;
                const auto& oldImages = learned.capture->snapshot.images;
                if (curImages.size() != oldImages.size()) return fail(Check::Slots);
                const auto& resizable = list.shape->graph.resizable;
                for (std::size_t img = 0; img < curImages.size(); ++img) {
                    if (curImages[img] == oldImages[img]) continue;
                    const bool tracked = std::ranges::any_of(stage.deferredImageIndex, [&](std::uint16_t mapped) { return mapped == img; });
                    if (!tracked) return fail(Check::Slots);
                    const bool resizes = img < resizable.size() && resizable[img] != 0u;
                    for (std::uint32_t w = 1u; w < ImageWords; ++w) {
                        if (((curImages[img].dwords[w] ^ oldImages[img].dwords[w]) & ReadLists::ImageKeyBits(w, resizes)) != 0u) return fail(Check::Slots);
                    }
                    const bool curNull = curImages[img].dwords[0] == 0u && (curImages[img].dwords[1] & 0xffu) == 0u;
                    const bool oldNull = oldImages[img].dwords[0] == 0u && (oldImages[img].dwords[1] & 0xffu) == 0u;
                    if (curNull != oldNull) return fail(Check::Slots);
                }
                stageMovedImage[index] = true;
            }
        }
        program.stage = learned.stage;
        program.codeAddress = learned.codeAddress;
        program.pushOffset = learned.pushOffset;
        program.readList = learned.readList;
        program.vertexKey = learned.vertexKey;
        program.vertexAttributes = learned.vertexAttributes;
        FormGpuKeys(program, inputs.At(inputOf[index]).userData);
        if (plan.stages[index].source.decodesVertex) {
            const auto& vertex = inputs.At(inputOf[index]).vertex;
            for (auto& attribute : program.vertexAttributes) {
                if (attribute.location >= vertex.resources.size()) return fail(Check::Vertex);
                attribute.resource = vertex.resources[attribute.location];
            }
        }
    }
    if (plan.dispatch) {
        if (!plan.compute.has_value()) return Miss::Unplanned;
        auto compute = *plan.compute;
        ApplyPartialThreads(compute, operation.dispatch, shader);
        if (compute.partialThreads != plan.partialThreads) return fail(Check::PartialThreads);
        const auto& facts = operation.dispatch;
        if (facts.indirect) {
            if (facts.indirectAddress != 0u) out.uses.push_back({facts.indirectAddress, 3u * sizeof(std::uint32_t), false});
            else out.complete = false;
        }
    } else {
        const auto& facts = operation.draw;
        if (facts.indexed && facts.indexAddress != 0u) out.uses.push_back({facts.indexAddress, static_cast<std::uint64_t>(facts.indexCount) * facts.indexSize, false});
        if (facts.indirect) {
            if (facts.indirectAddress != 0u && facts.indirectBytes != 0u) out.uses.push_back({facts.indirectAddress, facts.indirectBytes, false});
            else out.complete = false;
            if (facts.countAddress != 0u) out.uses.push_back({facts.countAddress, sizeof(std::uint32_t), false});
        }
    }
    for (const auto& [address, size] : out.decodeReads) {
        if (address != 0u && size != 0u) out.uses.push_back({address, size, false});
    }
    if (!plan.dispatch) {
        out.targetBegin = out.uses.size();
        if (movedState != nullptr) {
            TargetUses(*movedState, out.uses);
            out.state = std::move(movedState);
        } else {
            out.uses.insert(out.uses.end(), plan.targetUses.begin(), plan.targetUses.end());
            out.state = plan.state != nullptr && clearsDiffer(*plan.state, plan, live.patch) ? scratch.clearedStates.Take(plan, live.patch) : plan.state;
        }
        out.targetEnd = out.uses.size();
    }
    std::size_t imageCount = 0;
    std::size_t tableUseCount = 0;
    auto& movedImageUses = scratch.movedImageUses;
    for (std::size_t i = 0; i < movedImageUses.size(); ++i) movedImageUses[i].clear();
    out.stages.reserve(stageCount);
    for (std::size_t index = 0; index < stageCount; ++index) {
        const auto& stage = plan.stages[index];
        const auto& learn = stage.learn;
        if (!learn.imageSpans.empty()) {
            if (learn.storageWrittenVersion != live.storageWrittenVersion) return fail(Check::Images);
            const auto stamps = learn.stamps.Load();
            if (live.now.shared != stamps.shared || live.now.images != stamps.images) {
                for (const auto& span : learn.imageSpans) {
                    if (Events::Shared().ChangedSince(span.address, span.bytes, stamps.shared) || Events::Images().ChangedSince(span.address, span.bytes, stamps.images)) return fail(Check::Images);
                }
            }
        }
        std::vector<std::shared_ptr<const void>> owners;
        owners.reserve(learn.owners.size());
        for (const auto& weak : learn.owners) {
            auto owner = weak.lock();
            if (owner == nullptr) return fail(Check::Owners);
            owners.push_back(std::move(owner));
        }
        auto& program = programs[index];
        std::vector<KnownBufferMemo> knownMemo;
        live.bufferUses(program.variant, program.capture->plan, program.capture->snapshot, out.uses, &knownMemo);
        std::vector<Heap::DeferredImage> deferred = stage.deferredImages;
        if (index < stageMovedImage.size() && stageMovedImage[index]) {
            movedImageUses[index] = learn.imageUses;
            const auto& curImages = program.capture->snapshot.images;
            if (deferred.size() != stage.deferredImageIndex.size() || deferred.size() != stage.deferredUseIndex.size()) return fail(Check::Slots);
            for (std::size_t k = 0; k < deferred.size(); ++k) {
                const auto imgIdx = stage.deferredImageIndex[k];
                const auto useIdx = stage.deferredUseIndex[k];
                if (imgIdx >= curImages.size() || useIdx >= movedImageUses[index].size()) return fail(Check::Slots);
                const auto& dwords = curImages[imgIdx].dwords;
                if (const auto& before = stage.program.capture->snapshot.images[imgIdx].dwords; resized(before, dwords)) {
                    constexpr std::uint32_t UnnormalizedCoordinates = 1u << 15u;
                    constexpr std::uint32_t LevelBits = 0x000ff000u;
                    const bool levelsMoved = ((before[3] ^ dwords[3]) & LevelBits) != 0u;
                    const auto& samplers = program.capture->snapshot.samplers;
                    if (deferred[k].request.words != before || live.imageSpan == nullptr) return fail(Check::Slots);
                    if (levelsMoved && std::ranges::any_of(samplers, [](const auto& sampler) { return (sampler.dwords[0] & UnnormalizedCoordinates) != 0u; })) return fail(Check::Slots);
                    const auto span = live.imageSpan(dwords);
                    if (!span.has_value() || span->address == 0u || span->bytes == 0u) return fail(Check::Slots);
                    deferred[k].request.words = dwords;
                    movedImageUses[index][useIdx].memory = *span;
                    continue;
                }
                if (deferred[k].request.words[0] == dwords[0] && (deferred[k].request.words[1] & 0xffu) == (dwords[1] & 0xffu)) continue;
                deferred[k].request.words[0] = dwords[0];
                deferred[k].request.words[1] = (deferred[k].request.words[1] & 0xffffff00u) | (dwords[1] & 0xffu);
                const auto curBase = Graphics::DecodeTextureResource(deferred[k].request.words).baseAddress;
                if (curBase == 0u) return fail(Check::Slots);
                movedImageUses[index][useIdx].memory.address = curBase;
            }
        }
        ResolvedStage resolved{std::move(program), stage.slots, stage.tableMap, std::move(owners), std::move(deferred), std::move(knownMemo)};
        if (resolved.tableMap != nullptr) {
            if (auto* table = GpuImages::Installed(); table != nullptr && resolved.program.variant != nullptr && resolved.program.capture != nullptr) {
                table->Register(GpuImages::UsesOf(resolved.program.variant->info, resolved.program.capture->snapshot));
            }
        }
        std::string reason;
        if (!PatchSlots(*resolved.program.result, resolved.slots, resolved.program.words, reason)) return fail(Check::Slots);
        imageCount += learn.imageUses.size();
        tableUseCount += learn.tableUses.size();
        out.stages.push_back(std::move(resolved));
    }
    out.imageBegin = out.uses.size();
    out.uses.reserve(out.uses.size() + tableUseCount + imageCount);
    if (tableUseCount != 0u) {
        auto& held = scratch.held;
        held.clear();
        if (!plan.dispatch) {
            for (auto idx = out.targetBegin; idx < out.targetEnd; ++idx) held.emplace_back(out.uses[idx].address, out.uses[idx].address + out.uses[idx].size);
        }
        for (const auto& stage : plan.stages) {
            for (const auto& use : stage.learn.tableUses) {
                const auto useBegin = use.memory.address;
                const auto useEnd = useBegin + use.memory.bytes;
                bool overlapsHeld = false;
                for (const auto& [hBegin, hEnd] : held) {
                    if (useBegin < hEnd && hBegin < useEnd) {
                        overlapsHeld = true;
                        break;
                    }
                }
                if (!overlapsHeld) {
                    out.uses.push_back({useBegin, use.memory.bytes, use.write});
                } else {
                    for (const auto& [begin, end] : Tables::Outside({useBegin, useEnd}, held)) out.uses.push_back({begin, end - begin, use.write});
                }
            }
        }
    }
    for (std::size_t index = 0; index < stageCount; ++index) {
        const auto& usesVec = (index < stageMovedImage.size() && stageMovedImage[index]) ? movedImageUses[index] : plan.stages[index].learn.imageUses;
        for (const auto& use : usesVec) out.uses.push_back({use.memory.address, use.memory.bytes, use.write});
    }
    if (!plan.dispatch) {
        auto& pattern = scratch.pattern;
        OverlapPattern(out, pattern);
        if (pattern != plan.overlaps) return Miss::TargetOverlap;
    }
    out.layout = plan.layout;
    if (targetsMoved != nullptr) *targetsMoved = moved && !plan.dispatch;
    return Miss::None;
} catch (const std::exception&) {
    check = Check::Threw;
    return Miss::Check;
}

bool CoversReads(std::span<const std::pair<std::uint64_t, std::uint64_t>> held, std::span<const std::pair<std::uint64_t, std::uint64_t>> wanted) {
    std::vector<std::pair<std::uint64_t, std::uint64_t>> spans;
    spans.reserve(held.size());
    for (const auto& [address, bytes] : held) {
        if (bytes != 0u) spans.emplace_back(address, address + bytes);
    }
    std::ranges::sort(spans);
    std::size_t kept = 0;
    for (const auto& span : spans) {
        if (kept != 0u && span.first <= spans[kept - 1u].second) spans[kept - 1u].second = std::max(spans[kept - 1u].second, span.second);
        else spans[kept++] = span;
    }
    spans.resize(kept);
    return std::ranges::all_of(wanted, [&](const auto& read) {
        if (read.second == 0u) return true;
        const auto after = std::ranges::upper_bound(spans, read.first, {}, &std::pair<std::uint64_t, std::uint64_t>::first);
        return after != spans.begin() && read.first + read.second <= std::prev(after)->second;
    });
}

std::string Difference(const ResolvedDraw& replayed, const ResolvedDraw& full) {
    if (replayed.stages.size() != full.stages.size()) return "stage count";
    for (std::size_t index = 0; index < replayed.stages.size(); ++index) {
        if (const auto* what = stageDifference(replayed.stages[index], full.stages[index]); what != nullptr) return "stage " + std::to_string(index) + " " + what;
    }
    if (replayed.complete != full.complete) return "completeness";
    if (replayed.layout.split != full.layout.split || replayed.layout.keys != full.layout.keys || replayed.layout.bindings.size() != full.layout.bindings.size()) return "binding layout";
    if ((replayed.state == nullptr) != (full.state == nullptr)) return "state presence";
    if (replayed.state != nullptr && replayed.state != full.state) {
        const auto& left = *replayed.state;
        const auto& right = *full.state;
        if (left.colors != right.colors) return "colour targets";
        if (left.hasColorTarget != right.hasColorTarget || (left.hasColorTarget && !(left.color == right.color))) return "first colour target";
        if (left.depth != right.depth) return "depth target";
        if (left.renderExtent.width != right.renderExtent.width || left.renderExtent.height != right.renderExtent.height || left.renderLayers != right.renderLayers) return "render extent";
        if (left.samples != right.samples || left.depthTest != right.depthTest || left.depthWrite != right.depthWrite || left.stencilTest != right.stencilTest || left.blends.size() != right.blends.size()) return "target state";
        if (left.scissor.offset.x != right.scissor.offset.x || left.scissor.offset.y != right.scissor.offset.y || left.scissor.extent.width != right.scissor.extent.width || left.scissor.extent.height != right.scissor.extent.height) return "scissor";
    }
    if (!CoversReads(replayed.decodeReads, full.decodeReads)) return "decode reads";
    if (replayed.targetBegin != full.targetBegin || replayed.targetEnd != full.targetEnd) return "target range";
    if (replayed.imageBegin != full.imageBegin) return "image range";
    if (replayed.uses.size() != full.uses.size()) return "use count";
    for (std::size_t index = 0; index < replayed.uses.size(); ++index) {
        if (replayed.uses[index] == full.uses[index]) continue;
        const bool target = index >= full.targetBegin && index < full.targetEnd;
        return std::string(target ? "target use " : index >= full.imageBegin ? "image use " : "buffer use ") + std::to_string(index);
    }
    return {};
}

void Note(Miss miss) {
    auto& all = counters();
    all.misses[static_cast<std::size_t>(miss)].fetch_add(1, std::memory_order_relaxed);
    all.total[static_cast<std::size_t>(miss)].fetch_add(1, std::memory_order_relaxed);
}

void NoteCheck(Check check) {
    counters().checks[static_cast<std::size_t>(check)].fetch_add(1, std::memory_order_relaxed);
}

void Note(Count count, std::uint64_t amount) {
    counters().counts[static_cast<std::size_t>(count)].fetch_add(amount, std::memory_order_relaxed);
}

void NoteRefusal(const char* reason) {
    auto& all = counters();
    std::lock_guard lock(all.reasonMutex);
    if (all.reasons.size() < 32u || all.reasons.contains(reason)) all.reasons[reason]++;
}

std::uint64_t Counted(Miss miss) {
    return counters().total[static_cast<std::size_t>(miss)].load(std::memory_order_relaxed);
}

std::uint64_t Counted(Count count) {
    return counters().counts[static_cast<std::size_t>(count)].load(std::memory_order_relaxed);
}

std::string CensusText() {
    if (!Enabled()) return {};
    auto& all = counters();
    std::array<std::uint64_t, Misses> misses{};
    std::array<std::uint64_t, Checks> checks{};
    std::array<std::uint64_t, Counts> counts{};
    std::uint64_t attempts = 0;
    for (std::size_t index = 0; index < Misses; ++index) {
        misses[index] = all.misses[index].exchange(0, std::memory_order_relaxed);
        if (index != static_cast<std::size_t>(Miss::Sync)) attempts += misses[index];
    }
    for (std::size_t index = 0; index < Checks; ++index) checks[index] = all.checks[index].exchange(0, std::memory_order_relaxed);
    for (std::size_t index = 0; index < Counts; ++index) counts[index] = all.counts[index].exchange(0, std::memory_order_relaxed);
    const auto at = [&](Miss miss) { return static_cast<unsigned long long>(misses[static_cast<std::size_t>(miss)]); };
    const auto checked = [&](Check value) { return static_cast<unsigned long long>(checks[static_cast<std::size_t>(value)]); };
    const auto counted = [&](Count value) { return static_cast<unsigned long long>(counts[static_cast<std::size_t>(value)]); };
    const auto hits = misses[static_cast<std::size_t>(Miss::None)];
    char text[1536];
    std::snprintf(text, sizeof(text), "; plans: %llu draws and dispatches, %llu replayed (%.1f %%, %llu with moved targets); misses: no plan %llu, read list key changed %llu, image moved %llu, GPU-owned %llu, unreadable %llu, unsafe %llu, short user data %llu, allocations %llu, failed check %llu (patch %llu, target bits %llu, target memory %llu, program %llu, user data %llu, vertex %llu, partial threads %llu, images %llu, owners %llu, slots %llu, threw %llu), target overlap %llu, GPU-written %llu, poisoned %llu, unplanned %llu; sync %llu; learned %llu, refused %llu, evicted %llu, poisoned %llu, held %zu (%.1f MiB)",
        static_cast<unsigned long long>(attempts), static_cast<unsigned long long>(hits), attempts == 0u ? 0.0 : 100.0 * static_cast<double>(hits) / static_cast<double>(attempts), counted(Count::TargetsMoved), at(Miss::NoPlan), at(Miss::KeyChanged), at(Miss::ImageMoved), at(Miss::GpuOwned), at(Miss::Unreadable), at(Miss::Unsafe), at(Miss::ShortUserData), at(Miss::Allocations), at(Miss::Check),
        checked(Check::Patch), checked(Check::TargetBits), checked(Check::TargetMemory), checked(Check::Program), checked(Check::UserData), checked(Check::Vertex), checked(Check::PartialThreads), checked(Check::Images), checked(Check::Owners), checked(Check::Slots), checked(Check::Threw), at(Miss::TargetOverlap), at(Miss::GpuWritten), at(Miss::Poisoned), at(Miss::Unplanned), at(Miss::Sync),
        counted(Count::Learned), counted(Count::Refused), counted(Count::Evicted), counted(Count::Poisoned), PlanCount(), static_cast<double>(PlanBytes()) / 1048576.0);
    std::string line = text;
    std::snprintf(text, sizeof(text), "; indirect draws planned %llu, replayed %llu, missed %llu", counted(Count::IndirectLearned), counted(Count::IndirectReplayed), counted(Count::IndirectMissed));
    line += text;
    std::vector<std::pair<std::uint64_t, std::string>> reasons;
    {
        std::lock_guard lock(all.reasonMutex);
        for (const auto& [reason, count] : all.reasons) reasons.emplace_back(count, reason);
        all.reasons.clear();
    }
    std::sort(reasons.begin(), reasons.end(), std::greater<>());
    for (std::size_t index = 0; index < reasons.size() && index < 4u; ++index) line += (index == 0u ? "; refusals: " : ", ") + reasons[index].second + " " + std::to_string(reasons[index].first);
    return line;
}

}
