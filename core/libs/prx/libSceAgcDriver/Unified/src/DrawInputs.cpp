#include "prx/libSceAgcDriver/Unified/include/DrawInputs.hpp"
#include "prx/libSceAgcDriver/Graphics/include/VertexInput.hpp"
#include "prx/libSceAgcDriver/Unified/include/AllocationRanges.hpp"
#include "prx/libSceAgcDriver/Unified/include/FastLock.hpp"
#include "prx/libSceAgcDriver/Unified/include/MemoryCore.hpp"
#include "prx/libSceAgcDriver/Unified/include/MirrorHost.hpp"
#include "prx/libSceAgcDriver/Unified/include/StreamMemory.hpp"
#include "prx/libc/include/GuestAllocations.hpp"
#include <algorithm>
#include <cstdlib>
#include <optional>

namespace AgcDriver::Unified::DrawInputs {

namespace {

bool servesStreams() {
    static const bool serves = StreamMemory::Enabled();
    return serves;
}

std::optional<AllocationSpan> registeredSpan(std::uint64_t address) {
    const auto found = GuestAllocations::GuestAllocationsLookup_nid_postfix(static_cast<std::uintptr_t>(address), false);
    if (!found || found->bytes == 0u) return std::nullopt;
    return AllocationSpan{found->address, found->address + found->bytes};
}

bool allocationChanges(std::uint64_t since, std::vector<std::pair<std::uint64_t, std::uint64_t>>& spans, std::uint64_t& current) {
    return GuestAllocations::GuestAllocationsChangesSince_nid_no_patch(since, spans, current);
}

}

std::uint64_t WrittenCopyLimit() {
    return servesStreams() ? std::max(InputCopyLimitBytes, StreamMemory::CopyLimitBytes) : InputCopyLimitBytes;
}

std::uint64_t VertexAddress(const ShaderRecompiler::VertexAttribute& attribute) {
    const auto& fields = attribute.resource.fields;
    return fields[0] | (static_cast<std::uint64_t>(fields[1] & 0xffffu) << 32u);
}

std::uint64_t UnclampedEnd(const ShaderRecompiler::VertexAttribute& attribute, std::uint64_t address, std::uint64_t end) {
    constexpr std::uint64_t Cap = 64ull << 20u;
    static const bool extends = std::getenv("APS5_RECODE_NO_UNCLAMPED_INPUT_RANGES") == nullptr;
    if (!extends || !Mirror::WritesEnabled() || Graphics::NullVertexDescriptor(attribute)) return end;
    const auto stride = (attribute.resource.fields[1] >> 16u) & 0x3fffu;
    if (stride == 0u || Graphics::VertexBufferOutOfBoundsSelect(attribute) > 1u) return end;
    static FastTls<AllocationRanges<registeredSpan, allocationChanges>> rangesTls;
    const auto found = rangesTls.Get().Find(address, GuestAllocations::GuestAllocationsGeneration_nid_postfix());
    if (!found) return end;
    return std::max(end, std::min<std::uint64_t>(found->end, address + Cap));
}

std::uint64_t StreamClamped(std::uint64_t address, std::uint64_t end, std::uint64_t extended) {
    if (!servesStreams() || extended == end) return extended;
    return MemoryCore::Get().Pages().StreamIn(address, extended - address) ? end : extended;
}

bool ShaderDataBinding(const Resolve::ResolvedStage& stage, std::uint32_t index) {
    const auto& bindings = stage.program.result->bindings;
    return index < bindings.size() && bindings[index].role == ShaderRecompiler::DescriptorRole::ShaderData;
}

bool HasShaderData(const ShaderRecompiler::RecompileResult& result) {
    return std::ranges::any_of(result.bindings, [](const ShaderRecompiler::DescriptorBinding& binding) { return binding.role == ShaderRecompiler::DescriptorRole::ShaderData; });
}

std::span<const std::uint32_t> WordsOf(const ShaderRecompiler::TemplateWords& stageWords, const Resolve::StageProgram& program, std::uint32_t index) {
    for (const auto& [position, words] : stageWords.bindings) {
        if (position == index) return words;
    }
    return program.result->bindings.at(index).guestDescriptor;
}

}
