#include "prx/libSceAgcDriver/Unified/src/DrawRecorder/Recorder.hpp"

namespace AgcDriver::Unified::Record {

namespace {

inline bool DrawRecorder::encodesDraws() {
    static const bool plain = EncodedDraws::Chosen() != EncodedDraws::Mode::Off && DrawChain::Chosen() == DrawChain::Mode::On && DrawPacks::Chosen() == DrawChain::Mode::On && CommandEncoder::Enabled() && !writesFaultTokens();
    return plain && CommandEncoder::OnRecordThread();
}

inline void DrawRecorder::sendPlaces(Hand& hand, const Context& context, const PackedDraw& source) {
    static_assert(EncodedDraws::Packs == std::tuple_size_v<decltype(hand.packUses)>);
    auto& use = *hand.packUse;
    if (use.unsendable) return;
    use.unsendable = !encoding || source.owner == nullptr || use.failed || !hand.chainReusesCopies;
    if (use.unsendable) return;
    const auto& pack = *source.pack;
    encodedPlaces.clear();
    encodedInputs.clear();
    for (const auto constant : hand.packConstants) {
        const auto device = placePackConstant(hand, context, pack.constants[constant], use.places[constant], context.recorder->CompletedThrough());
        if (device == 0u) {
            use.unsendable = true;
            return;
        }
        encodedPlaces.push_back({constant, device});
    }
    for (const auto span : hand.packSpans) encodedInputs.push_back({span, use.served[span].handle, use.served[span].offset});
    for (const auto span : hand.packCopies) encodedInputs.push_back({span, use.served[span].handle, use.served[span].offset});
    const auto at = static_cast<std::uint32_t>(&use - hand.packUses.data());
    if (!std::exchange(use.sent, true)) EncodedDraws::SendPack(at, *source.owner);
    EncodedDraws::SendPlaces(at, encodedPlaces, encodedInputs);
}

inline std::uint32_t DrawRecorder::encodedDraws(const Hand& hand, std::span<const RunDraw> rest) const {
    const auto& use = *hand.packUse;
    const auto& first = rest.front();
    if (!encoding || !use.sent || use.unsendable || use.failed || !hand.chain->encodes || !hand.chainReusesCopies || chainReadsUnnamed(hand) || !first.pack->calls[first.packDraw].plain) return 0u;
    std::uint32_t count = 1;
    for (; count < rest.size(); ++count) {
        const auto& next = rest[count];
        if (next.apart || next.pack != first.pack || next.packDraw != first.packDraw + count || !first.pack->calls[next.packDraw].follows || !use.Asked(next.packDraw)) break;
    }
    return count;
}

inline std::optional<EncodedDraws::Block> DrawRecorder::placeBlock(Hand& hand, const RunDraw& first, std::uint32_t count, std::uint64_t completed) {
    const auto& layout = hand.chain->packed;
    EncodedDraws::Block block;
    block.setup = static_cast<std::uint32_t>(hand.chain - hand.chains.data());
    block.pack = static_cast<std::uint32_t>(hand.packUse - hand.packUses.data());
    block.first = first.packDraw;
    block.count = count;
    block.patched = hand.packUse->changed;
    if (layout.wordBytes == 0u) return block;
    block.stride = static_cast<std::uint32_t>((layout.wordBytes + alignment - 1u) / alignment * alignment);
    const auto bytes = ring->Bytes();
    if (bytes.size() < space->Capacity()) return std::nullopt;
    const auto placed = space->Allocate(std::uint64_t{block.stride} * count, hand.chain->serial, completed);
    if (!placed.has_value()) return std::nullopt;
    block.wordsAt = *placed;
    block.words = bytes.data() + *placed;
    return block;
}

inline void DrawRecorder::sendSetup(const Hand& hand) {
    const auto& chain = *hand.chain;
    EncodedDraws::Setup setup;
    setup.layout = chain.packed;
    setup.pipelineLayout = chain.pipeline->Layout();
    setup.sets = chain.sets;
    setup.offsets = chain.wordCounts;
    setup.setCount = chain.split ? 2u : 1u;
    setup.pushCount = chain.pipeline->PushRanges(chain.pushStages, setup.pushes);
    EncodedDraws::SendSetup(static_cast<std::uint32_t>(&chain - hand.chains.data()), setup, chain.slots);
}

inline bool DrawRecorder::sendExpected(Hand& hand, const Context& context, std::span<const RunDraw> draws, std::uint64_t completed) {
    const auto& layout = hand.chain->packed;
    for (const auto& item : draws) {
        auto& usual = hand.packNext;
        if (buildPacked(hand, context, *item.pack, item.pack->draws[item.packDraw], *item.parameters, usual, completed) != DrawChain::Miss::None) return false;
        EncodedDraws::Drawn drawn;
        drawn.push = usual.block;
        drawn.vertexCount = usual.vertexCount;
        std::copy_n(usual.vertexBuffers.begin(), usual.vertexCount, drawn.vertexBuffers.begin());
        std::copy_n(usual.vertexOffsets.begin(), usual.vertexCount, drawn.vertexOffsets.begin());
        drawn.indexType = usual.indexType;
        drawn.indexBuffer = usual.index.buffer;
        drawn.indexOffset = usual.index.offset;
        std::span<const std::byte> words;
        if (layout.wordBytes != 0u) words = std::span<const std::byte>(ring->Bytes()).subspan(usual.offsets[layout.blocks[0].set][layout.blocks[0].slot] - (layout.blocks[0].at - layout.wordsBegin), layout.wordBytes);
        EncodedDraws::SendExpected(drawn, words);
    }
    return true;
}

inline void DrawRecorder::sendBlock(Hand& hand, const Context& context, Graphics::Recorder& recorder, VkCommandBuffer commands, std::span<const RunDraw> draws, EncodedDraws::Block block) {
    auto& chain = *hand.chain;
    auto& use = *hand.packUse;
    const auto& draw = **draws.front().draw;
    const auto& pack = *draws.front().pack;
    chain.bound = false;
    if (EncodedDraws::Chosen() == EncodedDraws::Mode::Compare) block.compared = sendExpected(hand, context, draws, recorder.CompletedThrough());
    if (!std::exchange(chain.encoded, true)) sendSetup(hand);
    chain.pipeline->Continue(recorder.GraphicsState(), *draw.state, chain.masked.has_value() ? &*chain.masked : nullptr);
    const auto bind = cmdBindDescriptorSetsFn != nullptr ? cmdBindDescriptorSetsFn : context.Resolved(&Graphics::DeviceFunctions::cmdBindDescriptorSets, "vkCmdBindDescriptorSets");
    bindChainSet(hand, bind, commands, ShaderRecompiler::RuntimeAbi::DirectHeapSet, chain.heap->Set(), {});
    for (; use.chunks < pack.draws[draws.back().packDraw].chunksEnd; ++use.chunks) recorder.Keep(std::const_pointer_cast<DrawPacks::Chunk>(pack.chunks[use.chunks]));
    recorder.NoteSampledDraw(commands);
    const auto timing = recorder.BeginInPassGpuTiming(DrawTimingKey | (std::uint64_t{0x7ec} << 48u) | (chain.timedProgram & 0xffffffffffffull));
    block.commands = commands;
    EncodedDraws::Send(block);
    recorder.EndGpuTiming(timing);
    packCounts.packed += draws.size();
    packCounts.blocks += 1u;
    packCounts.blockDraws += draws.size();
}

}

}
