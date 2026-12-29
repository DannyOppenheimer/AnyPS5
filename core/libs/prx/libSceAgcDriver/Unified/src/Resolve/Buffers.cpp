#include "prx/libSceAgcDriver/Unified/src/Resolve/Resolver.hpp"

namespace AgcDriver::Unified::Resolve {

namespace {

inline std::uint64_t Resolver::translateKnownRead(std::uint64_t address, std::uint64_t bytes, std::uint64_t removals) {
    struct Entry {
        std::uint64_t address = 0;
        std::uint64_t bytes = 0;
        std::uint64_t removals = 0;
        std::uint64_t frame = 0;
        std::uint64_t mapped = 0;
        bool known = false;
    };
    static FastTls<std::array<Entry, 4096>> cacheTls;
    auto& cache = cacheTls.Get();
    auto& residency = ResidencyService::Get();
    const auto frame = residency.Frame();
    auto& entry = cache[static_cast<std::size_t>(((address * 11400714819323198485ull) ^ (bytes * 14029467366897019727ull)) >> 52u)];
    if (entry.known && entry.address == address && entry.bytes == bytes && entry.removals == removals && entry.frame == frame) return entry.mapped;
    const auto reach = std::max<std::uint64_t>(bytes, 32u);
    auto mapped = residency.TranslateMapped(address, reach);
    if (mapped == 0u && reach != bytes) mapped = residency.TranslateMapped(address, bytes);
    entry = {address, bytes, removals, frame, mapped, true};
    return mapped;
}

inline void Resolver::bufferUses(const std::shared_ptr<const ShaderRecompiler::CompiledVariant>& variantShared, const std::shared_ptr<const ShaderRecompiler::IrResourcePlan>& planShared, const ShaderRecompiler::ResourceSnapshot& snapshot, std::vector<GuestUse>& uses, std::vector<KnownBufferMemo>* knownMemo) {
    const auto& variant = *variantShared;
    const auto* plan = planShared.get();
    const auto& buffers = variant.info.info.buffers;
    for (std::size_t index = 0; index < buffers.size() && index < snapshot.buffers.size(); ++index) {
        const auto& value = snapshot.buffers[index];
        if (value.dwordCount < 4u) continue;
        const ShaderRecompiler::ShaderBufferResource descriptor{{value.dwords[0], value.dwords[1] & ~0x40000000u, value.dwords[2], value.dwords[3]}};
        const auto address = descriptor.Base48();
        const auto bytes = static_cast<std::uint64_t>(descriptor.GetSize());
        if (address == 0u || bytes == 0u) continue;
        uses.push_back({address, bytes, buffers[index].written || buffers[index].atomic, buffers[index].written && !buffers[index].read && !buffers[index].atomic});
    }
    const auto& known = variant.info.info.knownBuffers;
    const std::size_t memoCount = knownMemo != nullptr ? variant.info.bindings.knownBufferCount : 0u;
    const std::size_t loopCount = std::max(snapshot.knownBuffers.size(), memoCount);
    const bool anyWrittenKnown = std::ranges::any_of(known, [](const ShaderRecompiler::KnownBuffer& info) { return info.written && !info.Pointer(); });
    std::uint64_t writeOnlyMask = 0ull;
    if (anyWrittenKnown && variant.info.bindings.knownBufferCount != 0u) {
        struct WriteOnlyCacheEntry {
            const ShaderRecompiler::CompiledVariant* variant = nullptr;
            std::weak_ptr<const ShaderRecompiler::CompiledVariant> variantWeak;
            const ShaderRecompiler::IrResourcePlan* plan = nullptr;
            std::weak_ptr<const ShaderRecompiler::IrResourcePlan> planWeak;
            std::uint64_t hashLo = 0;
            std::uint64_t hashHi = 0;
            std::uint32_t knownDword = 0;
            std::uint32_t knownCount = 0;
            std::uint64_t mask = 0;
            bool valid = false;
        };
        static FastTls<std::array<WriteOnlyCacheEntry, 1024>> writeOnlyCacheTls;
        auto& writeOnlyCache = writeOnlyCacheTls.Get();
        const auto spirvHash = variant.artifact.spirv.ContentHash();
        const auto knownDword = variant.info.bindings.KnownBufferDword();
        const auto knownCount = variant.info.bindings.knownBufferCount;
        const auto slotKey = ((spirvHash.low * 0x9e3779b97f4a7c15ull) ^ (static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(plan)) * 0xbf58476d1ce4e5b9ull) ^ (static_cast<std::uint64_t>(knownDword) << 16u) ^ knownCount) * 0x94d049bb133111ebull;
        const auto slot = static_cast<std::size_t>((slotKey >> 54u) & 1023u);
        auto& entry = writeOnlyCache[slot];
        if (entry.valid && entry.variant == variantShared.get() && !entry.variantWeak.expired() && entry.plan == plan && (plan == nullptr || !entry.planWeak.expired()) && entry.hashLo == spirvHash.low && entry.hashHi == spirvHash.high && entry.knownDword == knownDword && entry.knownCount == knownCount) {
            writeOnlyMask = entry.mask;
        } else {
            const auto guestBases = Unified::CollectKnownBufferGuestBases(variant.info, plan);
            writeOnlyMask = Unified::ShaderKnownBufferWriteOnlyMask(variant.artifact.spirv, knownDword, knownCount, guestBases);
            entry = {variantShared.get(), variantShared, plan, planShared, spirvHash.low, spirvHash.high, knownDword, knownCount, writeOnlyMask, true};
        }
    }
    const bool memoActive = knownMemo != nullptr;
    const std::uint64_t removals = memoActive ? ResidencyService::Get().Removals() : 0u;
    if (knownMemo != nullptr) {
        knownMemo->clear();
        knownMemo->reserve(memoCount);
    }
    const bool cleanSnapshot = snapshot.srtPoison.empty() && snapshot.nullRootReads == 0u;
    for (std::size_t index = 0; index < loopCount; ++index) {
        const auto& info = index < known.size() ? known[index] : ShaderRecompiler::KnownBuffer{};
        const auto [address, bytes] = index < snapshot.knownBuffers.size() ? KnownBufferSpan(info, snapshot.knownBuffers[index]) : std::pair<std::uint64_t, std::uint64_t>{0u, 0u};
        const bool resolvedEmpty = cleanSnapshot && !info.Pointer() && index < snapshot.knownBuffers.size() && snapshot.knownBuffers[index].dwordCount >= 4u && (address == 0u || bytes == 0u);
        if (address != 0u && bytes != 0u && index < snapshot.knownBuffers.size()) {
            const auto [useAddress, useBytes] = info.written ? KnownWriteSpan(info, snapshot.knownBuffers[index], address, bytes) : std::pair<std::uint64_t, std::uint64_t>{address, bytes};
            bool writeOnly = info.written && !info.Pointer() && index < 64u && ((writeOnlyMask >> index) & 1ull) != 0ull;
            if (writeOnly) {
                for (std::size_t other = 0; other < known.size(); ++other) {
                    if (other != index && !known[other].written && known[other].source == info.source) {
                        writeOnly = false;
                        break;
                    }
                }
            }
            uses.push_back({useAddress, useBytes, info.written, writeOnly});
        }
        if (index < memoCount) {
            std::uint64_t mapped = 0u;
            std::uint64_t itemRemovals = 0u;
            if (memoActive && address != 0u && bytes != 0u && !info.written) {
                mapped = translateKnownRead(address, bytes, removals);
                if (mapped != 0u) itemRemovals = removals;
            }
            knownMemo->push_back({address, bytes, mapped, itemRemovals, info.written, info.Pointer(), resolvedEmpty});
        }
    }
}

inline std::uint64_t Resolver::surfaceBudget(const Graphics::Context& context) {
    std::uint64_t deviceLocal = 0u;
    for (std::uint32_t i = 0; i < context.memory.memoryHeapCount; ++i) {
        const auto& heap = context.memory.memoryHeaps[i];
        if ((heap.flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) != 0) deviceLocal = std::max<std::uint64_t>(deviceLocal, heap.size);
    }
    if (deviceLocal == 0u) return std::uint64_t{3072} << 20u;
    return std::clamp<std::uint64_t>((deviceLocal / 8u) * 3u, std::uint64_t{2048} << 20u, std::uint64_t{12288} << 20u);
}

inline std::uint64_t Resolver::templateBudget() {
    const std::uint64_t megabytes = 512u;
    return megabytes << 20u;
}

}

}
