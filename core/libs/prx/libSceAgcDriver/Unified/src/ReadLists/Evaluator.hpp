#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_SRC_READLISTS_EVALUATOR_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_SRC_READLISTS_EVALUATOR_HPP

#include "prx/libSceAgcDriver/Unified/src/ReadLists/Shared.hpp"

namespace AgcDriver::Unified::ReadLists {

namespace {

bool signedAddress(std::uint64_t base, std::int64_t offset, std::uint64_t& result) {
    if (base > AddressMask) return false;
    if (offset < 0) {
        const auto magnitude = std::uint64_t{0} - static_cast<std::uint64_t>(offset);
        if (magnitude > base) return false;
        result = base - magnitude;
        return true;
    }
    const auto magnitude = static_cast<std::uint64_t>(offset);
    if (magnitude > AddressMask - base) return false;
    result = base + magnitude;
    return true;
}

template <typename Snapshot>
auto* outputValue(Snapshot& snapshot, const Patch& patch) {
    auto* values = patch.role == Role::Buffer ? &snapshot.buffers : (patch.role == Role::KnownBuffer || patch.role == Role::KnownPointer) ? &snapshot.knownBuffers : patch.role == Role::Image ? &snapshot.images : nullptr;
    using Value = std::remove_reference_t<decltype((*values)[0])>;
    if (values == nullptr || patch.index >= values->size() || patch.dword >= (*values)[patch.index].dwords.size()) return static_cast<Value*>(nullptr);
    return &(*values)[patch.index];
}

bool outputMatches(const ShaderRecompiler::ResourceSnapshot& snapshot, const Patch& patch, std::uint32_t value) {
    if (patch.role == Role::Flat) return patch.index < snapshot.flattenedSrt.size() && snapshot.flattenedSrt[patch.index] == value;
    const auto* descriptor = outputValue(snapshot, patch);
    return descriptor != nullptr && patch.dword < descriptor->dwordCount && descriptor->dwords[patch.dword] == value;
}

struct Entry {
    StageKey key;
    std::shared_ptr<const ReadList> list;
    std::uint64_t used = 0;
};

struct Table {
    static constexpr std::size_t Sets = 4096;
    static constexpr std::size_t Stripes = 64;
    std::array<std::mutex, Stripes> stripes;
    std::array<std::vector<Entry>, Sets> sets{};
    std::atomic<std::uint64_t> clock{0};
};

Table& table() {
    static auto* held = new Table();
    return *held;
}

void keepImageKeys(ReadList& list, const ShaderRecompiler::ResourceSnapshot* snapshot);

}

}

#endif
