#include "prx/libSceAgcDriver/Unified/include/SlotPatch.hpp"
#include <algorithm>
#include <stdexcept>
#include <cstring>

namespace AgcDriver::Unified::Resolve {

void RefillWords(const ShaderRecompiler::ResultTemplate& entry, const ShaderRecompiler::ResourceSnapshot& snapshot, ShaderRecompiler::TemplateWords& out) {
    const auto& result = *entry.result;
    const bool userBinding = !entry.userWords.empty() && !entry.pushData;
    const bool flatBinding = entry.flattenedSrt != ShaderRecompiler::ResultTemplate::NoBinding;
    out.pushConstants.assign(result.pushConstants.begin(), result.pushConstants.end());
    out.bindings.resize(entry.buffers.size() + (userBinding ? 1u : 0u) + (flatBinding ? 1u : 0u));
    auto next = out.bindings.begin();
    for (const auto& [binding, resources] : entry.buffers) {
        auto& [position, words] = *next++;
        position = binding;
        words.resize(resources.size() * 4u);
        if (result.bindings.at(position).guestDescriptor.size() != words.size()) throw std::runtime_error("a refilled guest buffer binding changed its width");
        for (std::size_t element = 0; element < resources.size(); ++element) std::copy_n(snapshot.buffers.at(resources[element]).dwords.begin(), 4u, words.begin() + static_cast<std::ptrdiff_t>(element * 4u));
    }
    if (userBinding) {
        auto& [position, words] = *next++;
        position = entry.shaderData;
        words = result.bindings.at(entry.shaderData).guestDescriptor;
        if (entry.userWords.size() > words.size()) throw std::runtime_error("refilled user data lies outside the shader data");
        for (std::size_t word = 0; word < entry.userWords.size(); ++word) words[word] = snapshot.userData.at(entry.userWords[word]);
    } else if (!entry.userWords.empty()) {
        if (entry.userWords.size() * sizeof(std::uint32_t) > out.pushConstants.size()) throw std::runtime_error("refilled user data lies outside the push data");
        for (std::size_t word = 0; word < entry.userWords.size(); ++word) std::memcpy(out.pushConstants.data() + word * sizeof(std::uint32_t), &snapshot.userData.at(entry.userWords[word]), sizeof(std::uint32_t));
    }
    if (flatBinding) {
        next->first = entry.flattenedSrt;
        next->second = snapshot.flattenedSrt;
    }
    out.poisonedSrtReads = static_cast<std::uint32_t>(snapshot.srtPoison.size()) + snapshot.nullRootReads;
}

bool PatchSlots(const ShaderRecompiler::RecompileResult& result, std::span<const std::uint32_t> slots, ShaderRecompiler::TemplateWords& words, std::string& reason, std::uint32_t shaderDataBinding) {
    if (!result.directHeap) {
        if (slots.empty()) return true;
        reason = "slots for a stage without a descriptor heap";
        return false;
    }
    if (slots.size() != result.directSlotCount) {
        reason = "slot count differs from the stage's direct slots";
        return false;
    }
    const auto end = static_cast<std::size_t>(result.directSlotDword) + slots.size();
    auto shaderData = result.bindings.end();
    if (shaderDataBinding < result.bindings.size() && result.bindings[shaderDataBinding].role == ShaderRecompiler::DescriptorRole::ShaderData) {
        shaderData = result.bindings.begin() + static_cast<std::ptrdiff_t>(shaderDataBinding);
    } else {
        shaderData = std::ranges::find_if(result.bindings, [](const ShaderRecompiler::DescriptorBinding& binding) { return binding.role == ShaderRecompiler::DescriptorRole::ShaderData; });
    }
    if (shaderData != result.bindings.end()) {
        const auto index = static_cast<std::uint32_t>(shaderData - result.bindings.begin());
        auto refilled = std::ranges::find_if(words.bindings, [&](const auto& pair) { return pair.first == index; });
        if (refilled == words.bindings.end()) {
            words.bindings.emplace_back(index, shaderData->guestDescriptor);
            refilled = std::prev(words.bindings.end());
        }
        auto& target = refilled->second;
        if (target.size() < end) target.resize(end, 0u);
        std::ranges::copy(slots, target.begin() + result.directSlotDword);
        return true;
    }
    if (end * sizeof(std::uint32_t) > words.pushConstants.size()) {
        reason = "direct slots lie outside the push data";
        return false;
    }
    std::memcpy(words.pushConstants.data() + static_cast<std::size_t>(result.directSlotDword) * sizeof(std::uint32_t), slots.data(), slots.size_bytes());
    return true;
}

}
