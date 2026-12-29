#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_TESTS_PLANDIFFERENCE_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_TESTS_PLANDIFFERENCE_HPP

#include "prx/libSceAgcDriver/Unified/include/LanePlans.hpp"
#include "prx/libSceAgcDriver/Graphics/include/State.hpp"
#include "Recompiler.hpp"
#include <algorithm>
#include <cstddef>
#include <cstring>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace AgcDriver::Unified::Resolve::Plans {

inline bool sameShaderData(std::span<const std::uint32_t> left, std::span<const std::uint32_t> right, const ShaderRecompiler::IrBindingLayout& layout) {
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

inline bool samePushConstants(const StageProgram& left, const StageProgram& right) {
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

inline bool sameBindingWords(const StageProgram& left, const StageProgram& right) {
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

inline bool sameSnapshot(const ShaderRecompiler::ResourceSnapshot& a, const ShaderRecompiler::ResourceSnapshot& b) {
    return a.buffers == b.buffers && a.knownBuffers == b.knownBuffers && a.images == b.images && a.samplers == b.samplers && a.flattenedSrt == b.flattenedSrt && a.userData == b.userData;
}

inline const char* stageDifference(const ResolvedStage& a, const ResolvedStage& b) {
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

inline bool CoversReads(std::span<const std::pair<std::uint64_t, std::uint64_t>> held, std::span<const std::pair<std::uint64_t, std::uint64_t>> wanted) {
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

inline std::string Difference(const ResolvedDraw& replayed, const ResolvedDraw& full) {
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

}

#endif
