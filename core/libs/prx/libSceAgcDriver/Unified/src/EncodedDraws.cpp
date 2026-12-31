#include "prx/libSceAgcDriver/Unified/include/EncodedDraws.hpp"
#include "RuntimeAbi.hpp"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <new>
#include <utility>

namespace AgcDriver::Unified::EncodedDraws {

namespace {

constexpr std::size_t DrawWeight = 768;

constexpr std::size_t aligned(std::size_t bytes) {
    return (bytes + 15u) & ~std::size_t{15};
}

Expander& expander() {
    static auto& held = *new Expander();
    return held;
}

struct SetupMessage {
    Setup setup;
    std::uint32_t at = 0;
    std::uint32_t slots = 0;
};

struct PackMessage {
    std::shared_ptr<const DrawPacks::Pack> pack;
    std::uint32_t at = 0;
};

struct PlacesMessage {
    std::uint32_t at = 0;
    std::uint32_t places = 0;
    std::uint32_t inputs = 0;
    std::uint32_t written = 0;
};

struct ExpectedMessage {
    Drawn drawn;
    std::uint32_t words = 0;
};

template <typename TMessage>
TMessage& at(std::byte* payload) {
    return *std::launder(reinterpret_cast<TMessage*>(payload));
}

void openSetup(std::byte* payload) {
    const auto& message = at<SetupMessage>(payload);
    expander().Open(message.at, message.setup, {reinterpret_cast<const std::uint32_t*>(payload + aligned(sizeof(SetupMessage))), message.slots});
}

void takePack(std::byte* payload) {
    auto& message = at<PackMessage>(payload);
    expander().Take(message.at, std::move(message.pack));
    std::destroy_at(&message);
}

void putPlaces(std::byte* payload) {
    const auto& message = at<PlacesMessage>(payload);
    const auto* const places = payload + aligned(sizeof(PlacesMessage));
    const auto* const inputs = places + aligned(message.places * sizeof(Place));
    const auto* const written = inputs + aligned(message.inputs * sizeof(Input));
    expander().Put(message.at, {reinterpret_cast<const Place*>(places), message.places}, {reinterpret_cast<const Input*>(inputs), message.inputs}, {reinterpret_cast<const Place*>(written), message.written});
}

void expectDraw(std::byte* payload) {
    const auto& message = at<ExpectedMessage>(payload);
    expander().Expect(message.drawn, {payload + aligned(sizeof(ExpectedMessage)), message.words});
}

void drawBlock(std::byte* payload) {
    expander().Draw(at<Block>(payload), CommandEncoder::DirectCalls());
}

}

Mode ModeOf(const char* value) {
    if (value == nullptr || *value == '\0') return Mode::On;
    if (std::strcmp(value, "0") == 0) return Mode::Off;
    return std::strcmp(value, "compare") == 0 ? Mode::Compare : Mode::On;
}

Mode Chosen() {
    static const Mode mode = ModeOf(std::getenv("APS5_RECODE_ENCODED_DRAWS"));
    return mode;
}

void Expander::Open(std::uint32_t at, const Setup& facts, std::span<const std::uint32_t> slots) {
    auto& held = setups[at];
    held.facts = facts;
    held.slots.assign(slots.begin(), slots.end());
}

void Expander::Take(std::uint32_t at, std::shared_ptr<const DrawPacks::Pack> pack) {
    auto& held = packs[at];
    held.pack = std::move(pack);
    ++held.stamp;
}

void Expander::Put(std::uint32_t at, std::span<const Place> places, std::span<const Input> inputs, std::span<const Place> written) {
    auto& held = packs[at];
    for (const auto& place : places) held.places[place.constant] = {place.device, held.stamp};
    for (const auto& input : inputs) held.inputs[input.span] = {input.handle, input.offset, held.stamp};
    for (const auto& target : written) held.written[target.constant] = {target.device, held.stamp};
}

void Expander::Expect(const Drawn& drawn, std::span<const std::byte> words) {
    expected.push_back({drawn, {words.begin(), words.end()}});
}

void Expander::fill(const HeldSetup& setup, const HeldPack& held, const DrawPacks::Draw& entry, bool patched, Bytes& bytes) {
    const auto& pack = *held.pack;
    const auto& layout = setup.facts.layout;
    std::memcpy(bytes.data(), pack.data.data() + entry.dataBegin, layout.Bytes());
    const auto* slots = setup.slots.data();
    for (std::size_t stage = 0; stage < setup.facts.slots.size(); ++stage) {
        const auto count = setup.facts.slots[stage];
        if (count != 0u) std::memcpy(bytes.data() + layout.stages[stage].slots, slots, count * sizeof(std::uint32_t));
        slots += count;
    }
    const auto end = patched ? entry.knownEnd : entry.copiedBegin;
    for (auto at = entry.knownBegin; at < end; ++at) {
        const auto& word = pack.known[at];
        const auto device = held.DeviceOf(word.constant);
        if (device != 0u) std::memcpy(bytes.data() + word.at, &device, sizeof(device));
        else if (at < entry.copiedBegin) noteUnplaced(held, "constant", word.constant);
    }
    for (std::size_t at = entry.writtenBegin; at < entry.writtenEnd; ++at) {
        const auto& target = pack.written[at];
        const auto device = held.WrittenOf(static_cast<std::uint32_t>(at));
        if (device == 0u) {
            noteUnplaced(held, "written", static_cast<std::uint32_t>(at));
            continue;
        }
        for (const auto place : target.at) {
            if (place != DrawPacks::NoPlace) std::memcpy(bytes.data() + place, &device, sizeof(device));
        }
    }
}

void Expander::bind(const HeldPack& held, const DrawPacks::Draw& entry, const DrawPacks::Call& call, Drawn& now) {
    const auto& pack = *held.pack;
    const auto inputOf = [&](std::uint32_t index) {
        const auto& input = pack.inputs[entry.inputsBegin + index];
        const auto [handle, offset] = held.PlaceOf(input.span);
        if (handle == 0u) noteUnplaced(held, "input", input.span);
        return std::pair{reinterpret_cast<VkBuffer>(static_cast<std::uintptr_t>(handle)), static_cast<VkDeviceSize>(offset + input.offset)};
    };
    now.vertexCount = entry.vertexCount;
    for (std::uint32_t index = 0; index < now.vertexCount; ++index) std::tie(now.vertexBuffers[index], now.vertexOffsets[index]) = inputOf(index);
    now.indexType = call.indexSize == 0u ? VK_INDEX_TYPE_MAX_ENUM : call.indexSize == 2u ? VK_INDEX_TYPE_UINT16 : VK_INDEX_TYPE_UINT32;
    if (call.indexSize != 0u) std::tie(now.indexBuffer, now.indexOffset) = inputOf(now.vertexCount);
}

void Expander::noteUnplaced(const HeldPack& held, const char* what, std::uint32_t at) {
    if (unplaced.fetch_add(1u, std::memory_order_relaxed) >= 64u) return;
    std::fprintf(stderr, "[recode-encoded-draw-unplaced] %s %u of pack %llu has no place\n", what, at, static_cast<unsigned long long>(held.pack->id));
}

void Expander::Draw(const Block& block, const CommandEncoder::DrawCalls& calls) {
    const auto& setup = setups[block.setup];
    const auto& held = packs[block.pack];
    const auto& pack = *held.pack;
    const auto& facts = setup.facts;
    const auto& layout = facts.layout;
    alignas(64) Bytes bytes;
    std::array<Drawn, 2> drawn;
    for (std::uint32_t index = 0; index < block.count; ++index) {
        const auto& entry = pack.draws[block.first + index];
        const auto& call = pack.calls[block.first + index];
        const bool first = index == 0u;
        auto& now = drawn[index & 1u];
        const auto& last = drawn[(index & 1u) ^ 1u];
        fill(setup, held, entry, block.patched, bytes);
        std::memcpy(now.push.data(), bytes.data(), layout.pushBytes);
        if (index < 2u) std::memset(now.push.data() + layout.pushBytes, 0, now.push.size() - layout.pushBytes);
        const auto placed = block.wordsAt + std::uint64_t{index} * block.stride;
        if (layout.wordBytes != 0u) std::memcpy(block.words + std::size_t{index} * block.stride, bytes.data() + layout.wordsBegin, layout.wordBytes);
        bind(held, entry, call, now);
        if (block.compared) compare(now, std::span<const std::byte>(bytes).subspan(layout.wordsBegin, layout.wordBytes), block, index);
        std::array<std::array<std::uint32_t, DrawPacks::SetBlocks>, 2> offsets;
        for (std::uint32_t at = 0; at < layout.blockCount; ++at) offsets[layout.blocks[at].set][layout.blocks[at].slot] = static_cast<std::uint32_t>(placed + (layout.blocks[at].at - layout.wordsBegin));
        for (std::uint32_t set = 0; set < facts.setCount; ++set) {
            const auto count = facts.offsets[set];
            if (!first && count == 0u) continue;
            calls.bindDescriptorSets(block.commands, VK_PIPELINE_BIND_POINT_GRAPHICS, facts.pipelineLayout, set == 0u ? ShaderRecompiler::RuntimeAbi::DescriptorSet : ShaderRecompiler::RuntimeAbi::FragmentDescriptorSet, 1, &facts.sets[set], count, count != 0u ? offsets[set].data() : nullptr);
        }
        for (std::uint32_t at = 0; at < facts.pushCount; ++at) {
            const auto& range = facts.pushes[at];
            if (!first && std::memcmp(now.push.data() + range.offset, last.push.data() + range.offset, range.size) == 0) continue;
            calls.pushConstants(block.commands, facts.pipelineLayout, range.stageFlags, range.offset, range.size, now.push.data() + range.offset);
        }
        if (now.vertexCount != 0u && (first || !std::equal(now.vertexBuffers.begin(), now.vertexBuffers.begin() + now.vertexCount, last.vertexBuffers.begin()) || !std::equal(now.vertexOffsets.begin(), now.vertexOffsets.begin() + now.vertexCount, last.vertexOffsets.begin()))) {
            calls.bindVertexBuffers(block.commands, 0, now.vertexCount, now.vertexBuffers.data(), now.vertexOffsets.data());
        }
        if (call.indexSize == 0u) {
            now.indexBuffer = first ? VK_NULL_HANDLE : last.indexBuffer;
            now.indexOffset = first ? 0u : last.indexOffset;
            now.indexType = first ? VK_INDEX_TYPE_MAX_ENUM : last.indexType;
            calls.draw(block.commands, call.count, call.instances, call.firstVertex, call.firstInstance);
            continue;
        }
        if (first || now.indexType != last.indexType || now.indexBuffer != last.indexBuffer || now.indexOffset != last.indexOffset) calls.bindIndexBuffer(block.commands, now.indexBuffer, now.indexOffset, now.indexType);
        calls.drawIndexed(block.commands, call.count, call.instances, 0, static_cast<std::int32_t>(call.firstVertex), call.firstInstance);
    }
}

void Expander::compare(const Drawn& now, std::span<const std::byte> words, const Block& block, std::uint32_t index) {
    const char* difference = nullptr;
    if (expected.empty()) {
        difference = "nothing to compare with";
    } else {
        const auto& right = expected.front();
        const auto inputs = static_cast<std::ptrdiff_t>(now.vertexCount);
        if (now.push != right.drawn.push) difference = "push data";
        else if (!std::ranges::equal(words, right.words)) difference = "words";
        else if (now.vertexCount != right.drawn.vertexCount || !std::equal(now.vertexBuffers.begin(), now.vertexBuffers.begin() + inputs, right.drawn.vertexBuffers.begin()) || !std::equal(now.vertexOffsets.begin(), now.vertexOffsets.begin() + inputs, right.drawn.vertexOffsets.begin())) difference = "vertex buffers";
        else if (now.indexType != right.drawn.indexType || (now.indexType != VK_INDEX_TYPE_MAX_ENUM && (now.indexBuffer != right.drawn.indexBuffer || now.indexOffset != right.drawn.indexOffset))) difference = "index buffer";
        expected.pop_front();
    }
    compared.fetch_add(1u, std::memory_order_relaxed);
    if (difference == nullptr || differed.fetch_add(1u, std::memory_order_relaxed) >= 64u) return;
    std::fprintf(stderr, "[recode-encoded-draw-differs] draw %u of pack %llu, number %u of %u behind each other: %s\n", block.first + index, static_cast<unsigned long long>(packs[block.pack].pack->id), index, block.count, difference);
}

void SendSetup(std::uint32_t at, const Setup& setup, std::span<const std::vector<std::uint32_t>> slots) {
    std::size_t count = 0;
    for (const auto& stage : slots) count += stage.size();
    auto* const payload = CommandEncoder::BeginWork(&openSetup, aligned(sizeof(SetupMessage)) + count * sizeof(std::uint32_t));
    auto* const message = std::construct_at(reinterpret_cast<SetupMessage*>(payload), setup, at, static_cast<std::uint32_t>(count));
    auto* out = payload + aligned(sizeof(SetupMessage));
    for (std::size_t stage = 0; stage < message->setup.slots.size(); ++stage) {
        message->setup.slots[stage] = stage < slots.size() ? static_cast<std::uint32_t>(slots[stage].size()) : 0u;
        if (message->setup.slots[stage] == 0u) continue;
        std::memcpy(out, slots[stage].data(), slots[stage].size() * sizeof(std::uint32_t));
        out += slots[stage].size() * sizeof(std::uint32_t);
    }
    CommandEncoder::EndWork();
}

void SendPack(std::uint32_t at, const std::shared_ptr<const DrawPacks::Pack>& pack) {
    std::construct_at(reinterpret_cast<PackMessage*>(CommandEncoder::BeginWork(&takePack, sizeof(PackMessage))), pack, at);
    CommandEncoder::EndWork();
}

void SendPlaces(std::uint32_t at, std::span<const Place> places, std::span<const Input> inputs, std::span<const Place> written) {
    if (places.empty() && inputs.empty() && written.empty()) return;
    const auto first = aligned(sizeof(PlacesMessage));
    const auto second = first + aligned(places.size_bytes());
    const auto third = second + aligned(inputs.size_bytes());
    auto* const payload = CommandEncoder::BeginWork(&putPlaces, third + written.size_bytes());
    std::construct_at(reinterpret_cast<PlacesMessage*>(payload), at, static_cast<std::uint32_t>(places.size()), static_cast<std::uint32_t>(inputs.size()), static_cast<std::uint32_t>(written.size()));
    if (!places.empty()) std::memcpy(payload + first, places.data(), places.size_bytes());
    if (!inputs.empty()) std::memcpy(payload + second, inputs.data(), inputs.size_bytes());
    if (!written.empty()) std::memcpy(payload + third, written.data(), written.size_bytes());
    CommandEncoder::EndWork();
}

void SendExpected(const Drawn& drawn, std::span<const std::byte> words) {
    const auto first = aligned(sizeof(ExpectedMessage));
    auto* const payload = CommandEncoder::BeginWork(&expectDraw, first + words.size());
    std::construct_at(reinterpret_cast<ExpectedMessage*>(payload), drawn, static_cast<std::uint32_t>(words.size()));
    if (!words.empty()) std::memcpy(payload + first, words.data(), words.size());
    CommandEncoder::EndWork();
}

void Send(const Block& block) {
    std::construct_at(reinterpret_cast<Block*>(CommandEncoder::BeginWork(&drawBlock, sizeof(Block))), block);
    CommandEncoder::EndWork(std::size_t{block.count} * DrawWeight);
}

Checks Checked() {
    return {expander().Compared(), expander().Differed(), expander().Unplaced()};
}

std::string Line() {
    if (Chosen() != Mode::Compare) return {};
    const auto checks = Checked();
    char text[128];
    std::snprintf(text, sizeof(text), "[recode-encoded-draws] compared %llu, differed %llu", static_cast<unsigned long long>(checks.compared), static_cast<unsigned long long>(checks.differed));
    return text;
}

}
