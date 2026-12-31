#include "prx/libSceAgcDriver/Unified/include/StructKey.hpp"
#include "prx/libSceAgcDriver/Execution/include/QueueState.hpp"
#include "prx/libSceAgcDriver/Execution/include/Driver/Draw/DrawRegisterKey.hpp"
#include <algorithm>
#include <atomic>
#include <bit>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <utility>

namespace AgcDriver::Unified {

namespace {

std::uint64_t mix(std::uint64_t hash, std::uint64_t value) {
    hash ^= value + 0x9e3779b97f4a7c15ull + (hash << 6u) + (hash >> 2u);
    return hash * 0xbf58476d1ce4e5b9ull;
}

std::uint64_t contribution(std::uint32_t offset, std::uint32_t value) {
    auto hash = ((static_cast<std::uint64_t>(offset) << 32u) | value) + 0x9e3779b97f4a7c15ull;
    hash = (hash ^ (hash >> 30u)) * 0xbf58476d1ce4e5b9ull;
    hash = (hash ^ (hash >> 27u)) * 0x94d049bb133111ebull;
    return hash ^ (hash >> 31u);
}

enum class KeptBanks : std::uint8_t { Off, On, Compare };

KeptBanks keepsBanks() {
    static const KeptBanks mode = [] {
        const char* value = std::getenv("APS5_RECODE_KEEP_REGISTER_KEYS");
        if (value == nullptr) return KeptBanks::On;
        if (std::strcmp(value, "compare") == 0) return KeptBanks::Compare;
        return std::strcmp(value, "0") == 0 ? KeptBanks::Off : KeptBanks::On;
    }();
    return mode;
}

constexpr std::size_t TargetAddressCount = 74;

constexpr std::array<std::uint32_t, TargetAddressCount> targetAddresses = [] {
    std::array<std::uint32_t, TargetAddressCount> list{};
    std::size_t at = 0;
    for (const auto offset : {0x005u, 0x012u, 0x013u, 0x014u, 0x015u, 0x01au, 0x01bu, 0x01cu, 0x01du, 0x01eu}) list[at++] = offset;
    for (std::uint32_t slot = 0; slot < 8u; ++slot) {
        for (const auto word : {0x318u, 0x31fu, 0x321u, 0x325u}) list[at++] = word + slot * 0xfu;
    }
    for (const auto base : {0x390u, 0x398u, 0x3a0u, 0x3a8u}) {
        for (std::uint32_t slot = 0; slot < 8u; ++slot) list[at++] = base + slot;
    }
    return list;
}();

constexpr std::array<std::uint32_t, 12> drawPrograms{0x008u, 0x009u, 0x048u, 0x049u, 0x088u, 0x089u, 0x0c8u, 0x0c9u, 0x108u, 0x109u, 0x148u, 0x149u};
constexpr std::array<std::uint32_t, 10> computeRegisters{0x204u, 0x205u, 0x206u, 0x207u, 0x208u, 0x209u, 0x212u, 0x213u, 0x215u, 0x228u};

std::uint32_t drawDataWords(std::uint32_t opcode) {
    switch (opcode) {
        case 0x27: return 0x1eu;
        case 0x2d: return 0x02u;
        case 0x35: return 0x0eu;
        case 0x24: case 0x25: return 0x02u;
        case 0x2c: case 0x38: return 0x02u | 0x20u | 0x40u | 0x80u;
        default: return 0u;
    }
}

std::uint32_t dispatchDataWords(std::uint32_t opcode, std::size_t words) {
    if (opcode == 0x15) return 0x0eu;
    return words == 4u ? 0x06u : 0x02u;
}

void pushWindow(std::vector<PatchWord>& words, const Registers& registers, std::uint32_t base, std::uint32_t count, std::uint64_t& layout) {
    const auto held = registers.PresentIn(base, count);
    layout = mix(layout, (static_cast<std::uint64_t>(base) << 40u) | held);
    if (held == 0u) return;
    const auto* const values = registers.ValuesAt(base);
    if (held == (std::uint64_t{1} << count) - 1u) {
        const auto first = words.size();
        words.resize(first + count);
        for (std::uint32_t index = 0; index < count; ++index) words[first + index] = {PatchFrom(PatchSource::Shader, base + index), values[index]};
        return;
    }
    for (auto bits = held; bits != 0u; bits &= bits - 1u) {
        const auto index = static_cast<std::uint32_t>(std::countr_zero(bits));
        words.push_back({PatchFrom(PatchSource::Shader, base + index), values[index]});
    }
}

std::uint64_t present(const Registers& registers, std::uint32_t offset) {
    return registers.contains(offset) ? (std::uint64_t{1} << 32u) | *registers.ValuesAt(offset) : 0u;
}

}

namespace StructKey {

bool Enabled() {
    static const bool on = [] {
        const char* recordReplay = std::getenv("APS5_RECODE_RECORD_REPLAY");
        return recordReplay == nullptr || std::strcmp(recordReplay, "0") != 0;
    }();
    return on;
}

std::span<const std::uint32_t> TargetAddressRegisters() {
    return targetAddresses;
}

}

StructKeys::StructKeys() {
    context.words.reserve(TargetAddressCount);
    drawShader.words.reserve(128);
    dispatchShader.words.reserve(16);
}

void StructKeys::begin() {
    const auto offset = static_cast<std::size_t>(written & (PatchCapacity - 1u));
    if (offset + PatchLimit > PatchCapacity) written += PatchCapacity - offset;
    patchFirst = written;
    parts = {};
}

void StructKeys::push(PatchSource source, std::uint32_t index, std::uint32_t value) {
    if (written - patchFirst >= PatchLimit) return;
    ring[static_cast<std::size_t>(written & (PatchCapacity - 1u))] = {PatchFrom(source, index), value};
    ++written;
}

void StructKeys::pushWide(PatchSource source, std::uint32_t lowIndex, std::uint64_t value) {
    push(source, lowIndex, static_cast<std::uint32_t>(value));
    push(source, lowIndex + 1u, static_cast<std::uint32_t>(value >> 32u));
}

void StructKeys::append(const BankPart& bank) {
    const auto count = std::min(bank.words.size(), PatchLimit - static_cast<std::size_t>(written - patchFirst));
    std::copy_n(bank.words.begin(), count, ring.begin() + static_cast<std::ptrdiff_t>(written & (PatchCapacity - 1u)));
    written += count;
}

std::uint64_t StructKeys::packetPart(const Operation& operation, std::span<const std::uint32_t> packet, std::uint32_t dataWords) {
    auto part = mix(mix(0x7061636b6574ull, static_cast<std::uint64_t>(operation.kind)), operation.predicated ? 1u : 0u);
    if (packet.empty()) return part;
    part = mix(part, packet[0]);
    for (std::size_t index = 1; index < packet.size(); ++index) {
        if (index < 32u && ((dataWords >> index) & 1u) != 0u) push(PatchSource::Packet, static_cast<std::uint32_t>(index), packet[index]);
        else part = mix(part, (static_cast<std::uint64_t>(index) << 32u) | packet[index]);
    }
    return part;
}

void StructKeys::refresh(BankPart& bank, std::uint64_t version, const QueueState& queue, void (StructKeys::*compute)(const QueueState&)) {
    const auto mode = keepsBanks();
    if (version == 0u || bank.id != version || mode == KeptBanks::Off) {
        (this->*compute)(queue);
        bank.id = version;
        return;
    }
    if (mode != KeptBanks::Compare) return;
    const auto kept = bank;
    (this->*compute)(queue);
    static std::atomic<std::uint64_t> compared{0};
    static std::atomic<std::uint64_t> differed{0};
    const auto count = compared.fetch_add(1, std::memory_order_relaxed) + 1u;
    if (!(kept == bank) && differed.fetch_add(1, std::memory_order_relaxed) < 64u) std::fprintf(stderr, "[recode-kept-registers-differ] version %llu: the registers changed without a note\n", static_cast<unsigned long long>(version));
    if (count % (std::uint64_t{1} << 20u) == 0u) std::fprintf(stderr, "[recode-kept-registers] %llu compared, %llu differed\n", static_cast<unsigned long long>(count), static_cast<unsigned long long>(differed.load(std::memory_order_relaxed)));
}

void StructKeys::contextPart(const QueueState& queue) {
    context.words.clear();
    const auto& registers = queue.context;
    auto part = DriverDetail::DrawKeyFingerprint(registers, Graphics::RegisterBank::Context);
    std::uint64_t layout = 0x636f6e74657874ull;
    std::array<std::uint32_t, TargetAddressCount> targetValues{};
    std::array<std::uint64_t, 2> targetPresent{};
    for (std::size_t idx = 0; idx < TargetAddressCount; ++idx) {
        const auto offset = targetAddresses[idx];
        if (!registers.contains(offset)) continue;
        const auto value = *registers.ValuesAt(offset);
        targetValues[idx] = value;
        targetPresent[idx >> 6u] |= std::uint64_t{1} << (idx & 63u);
        part ^= contribution(offset, value);
        layout = mix(layout, offset);
        context.words.push_back({PatchFrom(PatchSource::Context, offset), value});
    }
    for (std::uint32_t slot = 0; slot < StructKey::ColourSlotCount; ++slot) {
        for (std::uint32_t word = 0; word < 2u; ++word) {
            const auto offset = StructKey::ClearWordBase + word + slot * StructKey::ColourRegisterStride;
            if (!registers.contains(offset)) continue;
            const auto value = *registers.ValuesAt(offset);
            part ^= contribution(offset, value);
            layout = mix(layout, offset);
            context.words.push_back({PatchFrom(PatchSource::Context, offset), value});
        }
    }
    std::uint64_t nonZero = 0;
    if ((targetValues[0] | targetValues[9]) != 0u) nonZero |= 1ull << 0u;
    if ((targetValues[1] | targetValues[5]) != 0u) nonZero |= 1ull << 1u;
    if ((targetValues[2] | targetValues[6]) != 0u) nonZero |= 1ull << 2u;
    if ((targetValues[3] | targetValues[7]) != 0u) nonZero |= 1ull << 3u;
    if ((targetValues[4] | targetValues[8]) != 0u) nonZero |= 1ull << 4u;
    for (std::size_t slot = 0; slot < 8u; ++slot) {
        const auto loBase = 10u + slot * 4u;
        const auto pairBase = 5u + slot * 4u;
        if ((targetValues[loBase + 0u] | targetValues[42u + slot]) != 0u) nonZero |= std::uint64_t{1} << (pairBase + 0u);
        if ((targetValues[loBase + 1u] | targetValues[50u + slot]) != 0u) nonZero |= std::uint64_t{1} << (pairBase + 1u);
        if ((targetValues[loBase + 2u] | targetValues[58u + slot]) != 0u) nonZero |= std::uint64_t{1} << (pairBase + 2u);
        if ((targetValues[loBase + 3u] | targetValues[66u + slot]) != 0u) nonZero |= std::uint64_t{1} << (pairBase + 3u);
    }
    const auto p = [&](std::size_t idx) -> std::uint64_t {
        return ((targetPresent[idx >> 6u] >> (idx & 63u)) & 1u) != 0u ? (std::uint64_t{1} << 32u) | targetValues[idx] : 0u;
    };
    const bool depthInPlace = mix(p(1u), p(5u)) == mix(p(3u), p(7u));
    const bool stencilInPlace = mix(p(2u), p(6u)) == mix(p(4u), p(8u));
    context.part = part;
    context.layout = mix(mix(layout, nonZero), (depthInPlace ? 1u : 0u) | (stencilInPlace ? 2u : 0u));
}

void StructKeys::drawShaderPart(const QueueState& queue) {
    drawShader.words.clear();
    const auto& registers = queue.shader;
    drawShader.part = DriverDetail::DrawKeyFingerprint(registers, Graphics::RegisterBank::Shader);
    std::uint64_t program = 0x70726f6772616dull;
    for (const auto offset : drawPrograms) program = mix(program, present(registers, offset));
    drawShader.program = program;
    drawShaderBase = mix(drawShader.part, program) | 1u;
    std::uint64_t layout = 0x75736572ull;
    const auto words = [&](std::uint32_t base, std::uint32_t count) { pushWindow(drawShader.words, registers, base, count, layout); };
    for (const auto base : {0x00cu, 0x04cu, 0x08cu, 0x10cu}) {
        const auto limit = base == 0x04cu ? 16u : 32u;
        const auto resources = present(registers, base - 1u);
        const auto value = static_cast<std::uint32_t>(resources);
        const auto count = resources == 0u ? 0u : ((value >> 1u) & 0x1fu) | (((value >> 27u) & 1u) << 5u);
        words(base, std::min(count, limit));
    }
    words(0x082u, 2u);
    words(0x102u, 2u);
    drawShader.layout = layout;
}

void StructKeys::dispatchShaderPart(const QueueState& queue) {
    dispatchShader.words.clear();
    const auto& registers = queue.shader;
    std::uint64_t part = 0x636f6d70757465ull;
    for (const auto offset : computeRegisters) part = mix(part, present(registers, offset));
    dispatchShader.part = part;
    dispatchShader.program = mix(mix(0x70726f6772616dull, present(registers, 0x20cu)), present(registers, 0x20du));
    std::uint64_t layout = 0x75736572ull;
    const auto rsrc2 = present(registers, 0x213u);
    const auto count = std::min<std::uint32_t>((static_cast<std::uint32_t>(rsrc2) >> 1u) & 0x1fu, 16u);
    pushWindow(dispatchShader.words, registers, 0x240u, count, layout);
    dispatchShader.layout = layout;
}

void StructKeys::userConfigPart(const QueueState& queue) {
    userConfig.words.clear();
    userConfig.part = DriverDetail::DrawKeyFingerprint(queue.userConfig, Graphics::RegisterBank::UserConfig);
    const auto it = queue.userConfig.find(0x24au);
    userConfig.layout = mix(0x636f6e666967ull, it != queue.userConfig.end() ? 1u : 0u);
    if (it != queue.userConfig.end()) userConfig.words.push_back({PatchFrom(PatchSource::UserConfig, 0x24au), it->second});
}

void StructKeys::Draw(Operation& operation, std::span<const std::uint32_t> packet, const QueueState& queue, const BankVersions& versions) {
    begin();
    const auto opcode = packet.empty() ? 0u : (packet[0] >> 8u) & 0xffu;
    parts[static_cast<std::size_t>(KeyPart::Packet)] = packetPart(operation, packet, drawDataWords(opcode));
    pushWide(PatchSource::Scalar, static_cast<std::uint32_t>(PatchScalar::IndexBaseLow), queue.indexBase);
    pushWide(PatchSource::Scalar, static_cast<std::uint32_t>(PatchScalar::DrawIndirectBaseLow), queue.drawIndirectBase);
    if (queue.indexBufferSize) push(PatchSource::Scalar, static_cast<std::uint32_t>(PatchScalar::IndexBufferSize), *queue.indexBufferSize);
    push(PatchSource::Scalar, static_cast<std::uint32_t>(PatchScalar::InstanceCount), queue.instanceCount);
    auto scalars = mix(mix(0x7363616c617273ull, queue.indexType), queue.indexBufferSize.has_value() ? 1u : 0u);
    if (queue.splitRenderExtent) scalars = mix(scalars, (static_cast<std::uint64_t>((*queue.splitRenderExtent)[0]) << 32u) | (*queue.splitRenderExtent)[1]);
    parts[static_cast<std::size_t>(KeyPart::Scalars)] = scalars;
    refresh(context, versions.context, queue, &StructKeys::contextPart);
    refresh(drawShader, versions.shader, queue, &StructKeys::drawShaderPart);
    refresh(userConfig, versions.userConfig, queue, &StructKeys::userConfigPart);
    append(context);
    append(drawShader);
    append(userConfig);
    parts[static_cast<std::size_t>(KeyPart::Program)] = drawShader.program;
    parts[static_cast<std::size_t>(KeyPart::Shader)] = drawShader.part;
    parts[static_cast<std::size_t>(KeyPart::Context)] = context.part;
    parts[static_cast<std::size_t>(KeyPart::UserConfig)] = userConfig.part;
    parts[static_cast<std::size_t>(KeyPart::Layout)] = mix(mix(drawShader.layout, context.layout), userConfig.layout);
    finish(operation, OpClass::Draw);
}

void StructKeys::Dispatch(Operation& operation, std::span<const std::uint32_t> packet, const QueueState& queue, const BankVersions& versions) {
    begin();
    const auto opcode = packet.empty() ? 0u : (packet[0] >> 8u) & 0xffu;
    parts[static_cast<std::size_t>(KeyPart::Packet)] = packetPart(operation, packet, dispatchDataWords(opcode, packet.size()));
    if (opcode == 0x16u && packet.size() == 3u) pushWide(PatchSource::Scalar, static_cast<std::uint32_t>(PatchScalar::DispatchIndirectBaseLow), queue.dispatchIndirectBase);
    refresh(dispatchShader, versions.shader, queue, &StructKeys::dispatchShaderPart);
    append(dispatchShader);
    parts[static_cast<std::size_t>(KeyPart::Program)] = dispatchShader.program;
    parts[static_cast<std::size_t>(KeyPart::Shader)] = dispatchShader.part;
    parts[static_cast<std::size_t>(KeyPart::Layout)] = dispatchShader.layout;
    finish(operation, OpClass::Dispatch);
}

void StructKeys::Other(Operation& operation) {
    begin();
    auto part = mix(mix(0x6f74686572ull, static_cast<std::uint64_t>(operation.kind)), operation.opcode);
    part = mix(mix(part, operation.size), operation.mask);
    part = mix(mix(part, operation.function), operation.predicated ? 1u : 0u);
    parts[static_cast<std::size_t>(KeyPart::Packet)] = part;
    if (operation.kind != OpKind::SubmissionEnd && operation.kind != OpKind::Marker) {
        pushWide(PatchSource::Field, static_cast<std::uint32_t>(PatchField::AddressLow), operation.address);
        pushWide(PatchSource::Field, static_cast<std::uint32_t>(PatchField::ValueLow), operation.value);
    }
    finish(operation, OpClass::Other);
}

void StructKeys::finish(Operation& operation, OpClass kind) {
    auto key = mix(0x6b6579ull, static_cast<std::uint64_t>(kind));
    for (const auto part : parts) key = mix(key, part);
    if (key == 0u) key = 1u;
    auto& facts = operation.structure;
    facts.key = key;
    facts.run = run;
    facts.position = position++;
    facts.patchFirst = patchFirst;
    facts.patchCount = static_cast<std::uint32_t>(written - patchFirst);
    if (!CutsRun(operation.kind)) return;
    ++run;
    position = 0;
}

std::span<const PatchWord> StructKeys::Patch(const Operation& operation) const {
    const auto& facts = operation.structure;
    if (!facts.Present() || facts.patchCount == 0u) return {};
    if (facts.patchFirst + facts.patchCount > written || written - facts.patchFirst > PatchCapacity) return {};
    return {ring.data() + static_cast<std::size_t>(facts.patchFirst & (PatchCapacity - 1u)), facts.patchCount};
}

}
