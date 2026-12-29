#include "prx/libSceAgcDriver/Unified/src/DrawRecorder/Recorder.hpp"

namespace AgcDriver::Unified::Record {

namespace {

inline bool DrawRecorder::chainBlockSame(const Resolve::ResolvedDraw& draw, std::uint32_t stage, bool known, std::span<const std::byte> mine, std::span<const std::byte> theirs) {
    if (mine.size() != theirs.size()) return false;
    const auto inRing = [&](std::uint64_t address) { return address >= ringAddress && address - ringAddress < ring->Bytes().size(); };
    const auto* variant = draw.stages[stage].program.variant.get();
    const auto first = variant != nullptr ? variant->info.bindings.KnownBufferDword() : 0u;
    const auto count = known && variant != nullptr ? variant->info.bindings.knownBufferCount : 0u;
    for (std::size_t dword = 0; (dword + 1u) * sizeof(std::uint32_t) <= mine.size(); ++dword) {
        std::uint32_t a = 0;
        std::uint32_t b = 0;
        std::memcpy(&a, mine.data() + dword * sizeof(a), sizeof(a));
        std::memcpy(&b, theirs.data() + dword * sizeof(b), sizeof(b));
        if (a == b) continue;
        const auto index = dword >= first ? (dword - first) / ShaderRecompiler::KnownBufferDwords : count;
        const auto word = dword >= first ? (dword - first) % ShaderRecompiler::KnownBufferDwords : 0u;
        if (index >= count || word > 1u) return false;
        std::array<std::uint64_t, 2> devices{};
        const auto at = (first + index * ShaderRecompiler::KnownBufferDwords) * sizeof(std::uint32_t);
        std::memcpy(&devices[0], mine.data() + at, sizeof(std::uint64_t));
        std::memcpy(&devices[1], theirs.data() + at, sizeof(std::uint64_t));
        const auto bytes = std::min(static_cast<std::size_t>(draw.stages[stage].knownBuffers[index].bytes), ChainCompareBytes);
        if (inRing(devices[0]) != inRing(devices[1])) {
            ++chainCounts.compareCopies;
        } else if (!inRing(devices[0]) || std::memcmp(ring->Bytes().data() + (devices[0] - ringAddress), ring->Bytes().data() + (devices[1] - ringAddress), bytes) != 0) {
            return false;
        }
        dword = first + index * ShaderRecompiler::KnownBufferDwords + 1u;
    }
    return true;
}

inline std::string DrawRecorder::chainDifference(const Resolve::ResolvedDraw& draw, const ChainNormal& normal) {
    const auto& next = main.chain->Next();
    if (normal.pipeline != main.chain->pipeline.get()) return "pipeline";
    const bool general = !normal.continued && chainKeepsGeneral;
    if (!normal.continued && !main.chain->later && !general) return "the normal path ended the pass" + (chainEndedIn != nullptr ? " in " + std::string(chainEndedIn) : std::string{}) + chainForcedBy;
    if (normal.passKey != main.chain->passKey && !general) return "pass key";
    if (normal.pushStages != main.chain->pushStages) return "push stages";
    const auto input = [&](VkBuffer buffer, VkDeviceSize offset, const DrawInput& mine) {
        if (buffer == mine.buffer && offset == mine.offset) return true;
        if (buffer != ring->Handle() && mine.buffer != ring->Handle()) return false;
        ++chainCounts.compareCopies;
        return true;
    };
    if (normal.vertexBuffers.size() != next.vertexCount) return "vertex buffer count";
    for (std::uint32_t index = 0; index < next.vertexCount; ++index) {
        if (!input(normal.vertexBuffers[index], normal.vertexOffsets[index], {next.vertexBuffers[index], next.vertexOffsets[index]})) return "vertex buffer " + std::to_string(index);
    }
    if (normal.index.has_value() != (next.indexType != VK_INDEX_TYPE_MAX_ENUM) || (normal.index.has_value() && !input(normal.index->buffer, normal.index->offset, next.index))) return "index buffer";
    const auto argumentsAt = [&](VkDeviceSize offset) { return ring->Bytes().data() + offset; };
    if (normal.arguments != next.arguments) return "indirect arguments, the normal path reads them from another buffer";
    if (normal.argumentOffset != next.argumentOffset && (next.argumentCopy == 0u || std::memcmp(argumentsAt(normal.argumentOffset), argumentsAt(next.argumentOffset), next.argumentCopy) != 0)) return next.argumentCopy == 0u ? "indirect arguments at another place" : "indirect arguments with other values";
    for (std::uint32_t set = 0; set < (main.chain->split ? 2u : 1u); ++set) {
        if (normal.sets[set] != main.chain->sets[set] && !main.chain->later) {
            for (const auto& binding : draw.layout.bindings) {
                if (binding.set != set || binding.source != Bindings::Source::TableMap) continue;
                const auto& map = stageTableMap(binding.stage, draw.stages[binding.stage]);
                if (binding.stage >= main.chain->tables.size() || map == nullptr || main.chain->tables[binding.stage] == nullptr) return "descriptor set " + std::to_string(set);
                if (const auto change = Tables::MapDifference(*main.chain->tables[binding.stage], *map); !change.empty()) return "descriptor set " + std::to_string(set) + ", image table " + change;
            }
            ++chainCounts.compareSets;
        }
        if (normal.counts[set] != main.chain->wordCounts[set]) return "word binding count";
        for (std::uint32_t index = 0; index < main.chain->wordCounts[set]; ++index) {
            if (normal.offsets[set][index] == next.offsets[set][index]) continue;
            const auto& binding = *main.chain->words[set][index];
            const auto& stage = draw.stages[binding.stage];
            const bool data = DrawInputs::ShaderDataBinding(stage, binding.index);
            const auto bytes = std::max<std::size_t>({DrawInputs::WordsOf(stageWords(binding.stage, stage), stage.program, binding.index).size_bytes(), data && stage.program.variant != nullptr ? stage.program.variant->info.bindings.ShaderDataDwords() * sizeof(std::uint32_t) : 0u, 16u});
            const auto held = ring->Bytes();
            if (!chainBlockSame(draw, binding.stage, data, held.subspan(next.offsets[set][index], bytes), held.subspan(normal.offsets[set][index], bytes))) return "words of binding " + std::to_string(binding.binding) + " in set " + std::to_string(set);
        }
    }
    constexpr std::size_t LevelsBegin = ShaderRecompiler::TessellationLevelPushOffsetBytes;
    if (draw.state->stages.tessellation.has_value() && std::memcmp(next.block.data() + LevelsBegin, normal.block.data() + LevelsBegin, ShaderRecompiler::TessellationLevelPushBytes) != 0) return "tessellation levels";
    constexpr std::size_t MeshWordsBegin = ShaderRecompiler::MeshDrawPushOffsetBytes;
    if (draw.state->stages.mesh.has_value() && !sameMeshWords(std::span<const std::byte>(next.block).subspan(MeshWordsBegin), normal.block.subspan(MeshWordsBegin))) return "mesh draw words";
    for (std::uint32_t stage = 0; stage < draw.stages.size(); ++stage) {
        const auto& program = draw.stages[stage].program;
        const auto size = program.words.pushConstants.size();
        const bool known = program.variant != nullptr && program.variant->info.bindings.UsesPushData();
        if (size != 0u && !chainBlockSame(draw, stage, known, std::span<const std::byte>(next.block).subspan(program.pushOffset, size), normal.block.subspan(program.pushOffset, size))) return "push data of stage " + std::to_string(stage);
    }
    return {};
}

inline std::string DrawRecorder::forcedText(const RecordPlans::PassInputs& inputs, const Resolve::ResolvedDraw& draw, const Pm4::DrawParameters& parameters) const {
    std::string text = " for";
    if (!inputs.merges) text += " merging off,";
    if (!inputs.complete) text += " incomplete resources,";
    if (inputs.storesImages) text += " written images,";
    if (inputs.meshPatch) text += " mesh arguments,";
    if (inputs.argumentPatch) text += " patched arguments,";
    if (inputs.indirectProbe) text += " probed arguments,";
    if (!inputs.feedback) return text;
    for (std::size_t index = 0; index < draw.uses.size(); ++index) {
        const auto& use = draw.uses[index];
        if (use.size == 0u || use.write || (index >= draw.targetBegin && index < draw.targetEnd)) continue;
        const std::array range{std::pair{use.address, use.address + use.size}};
        if (!RecordPlans::PassFeedback(true, range, passTargets)) continue;
        char detail[96];
        std::snprintf(detail, sizeof(detail), " a read target 0x%llx+0x%llx as %s %zu,", static_cast<unsigned long long>(use.address), static_cast<unsigned long long>(use.size), index >= draw.imageBegin ? "image" : "buffer", index);
        text += detail;
    }
    const auto held = std::ranges::count_if(main.chain->opener->uses, [&](const auto& use) { return use.size != 0u && !use.write && RecordPlans::PassFeedback(true, std::array{std::pair{use.address, use.address + use.size}}, passTargets); });
    text += " " + std::to_string(held) + " of them in the opener, " + std::to_string(passTargets.size()) + " targets, " + (parameters.indirect.has_value() ? "indirect" : "direct");
    return text;
}

inline void DrawRecorder::noteChainStep(Graphics::Recorder* recorder, const char* step) {
    if (!main.chain->expecting || chainEndedIn != nullptr || recorder == nullptr || (recorder->RenderPassOpen() && recorder->RenderPassGeneration() == main.chain->generation)) return;
    chainEndedIn = step;
}

inline void DrawRecorder::compareChain(const Resolve::ResolvedDraw& draw, const ChainNormal& normal, Graphics::PassBreak broke) {
    main.chain->expecting = false;
    ++chainCounts.compared;
    const auto difference = chainDifference(draw, normal);
    main.chain->matched = difference.empty() && normal.continued;
    if (difference.empty()) {
        (chainKeepsGeneral ? chainCounts.compareGeneral : chainCounts.compareLater) += normal.continued ? 0u : 1u;
        return;
    }
    ++chainCounts.differed;
    if (chainDifferences++ >= 64u) return;
    std::fprintf(stderr, "[recode-draw-chain-differs] program %016llx: %s (pass break %s)\n", static_cast<unsigned long long>(Downgrades::ProgramHash(draw.stages.back().program.codeAddress)), difference.c_str(), normal.continued ? "none" : Graphics::PassBreakNames[static_cast<std::size_t>(broke)]);
}

}

}
