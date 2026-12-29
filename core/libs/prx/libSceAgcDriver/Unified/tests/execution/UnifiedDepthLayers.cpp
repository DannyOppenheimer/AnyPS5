#include "UnifiedCellDraws.hpp"

#if defined(ANYPS5_UNIFIED)

namespace {

using namespace UnifiedCells;

constexpr std::uint32_t Rounds = 4;
constexpr std::uint32_t Layers = 2;
constexpr std::size_t DepthOffset = 0;
constexpr std::size_t MarksOffset = DepthOffset + Layers * PlaneStride;
constexpr std::size_t ReadOffset = MarksOffset + PlaneStride;
constexpr std::size_t ConstantsOffset = ReadOffset + Rounds * PlaneStride;
constexpr std::size_t BlockBytes = ConstantsOffset + Rounds * PlaneStride;

alignas(256) constexpr std::array<std::uint32_t, 15> LayerPixelCode{
    0xf4080100u, 0xfa000000u, 0xf40c0200u, 0xfa000010u, 0xbf8cc07fu, 0x7e000204u, 0x7e020205u, 0x7e040206u,
    0xf0001128u, 0x00020200u, 0x7e060280u, 0xbf8c3f70u, 0xf800180fu, 0x03030302u, 0xbf810000u,
};
alignas(8) Header LayerPixelHeader{};

[[nodiscard]] float depthOf(std::uint32_t cell, std::uint32_t round) { return static_cast<float>(1u + cell + Pairs * round) / 4096.0f; }

void AppendDepth(std::vector<std::uint32_t>& commands, std::uint64_t depth) {
    Append(commands, 0x69, {0x010u, depth == 0u ? 0u : 3u | (DepthTiling << 4u)});
    for (const auto base : {0x012u, 0x014u}) Append(commands, 0x69, {base, static_cast<std::uint32_t>(depth >> 8u)});
    for (const auto base : {0x01au, 0x01cu}) Append(commands, 0x69, {base, static_cast<std::uint32_t>(depth >> 40u)});
}

void WriteLayerConstants(const GuestBlock& block, std::size_t constants, std::uint32_t cell) {
    WriteTexelConstants(block, constants, block.Address(DepthOffset), DepthTiling, cell);
    const std::uint32_t layer = cell % Layers;
    const std::uint32_t shape = 0xfacu | (DepthTiling << 20u) | (13u << 28u);
    const std::uint32_t lastLayer = Layers - 1u;
    std::memcpy(block.Data(constants + TexelOffset + 0x08), &layer, sizeof(layer));
    std::memcpy(block.Data(constants + TexelOffset + 0x1c), &shape, sizeof(shape));
    std::memcpy(block.Data(constants + TexelOffset + 0x20), &lastLayer, sizeof(lastLayer));
}

[[nodiscard]] Taken Submit(const GuestBlock& block, std::uint32_t round) {
    const auto read = ReadOffset + round * PlaneStride;
    FillPlane(block, read, Untouched);
    std::vector<std::uint32_t> commands;
    AppendState(commands, block.Address(MarksOffset), block.Address(DepthOffset));
    for (std::uint32_t cell = 0; cell < Pairs; ++cell) {
        const auto constants = ConstantsOffset + round * PlaneStride + cell * ConstantsStride;
        const std::array<float, 4> color{static_cast<float>(cell), 0.0f, 0.0f, 0.0f};
        std::memcpy(block.Data(constants), color.data(), sizeof(color));
        WriteLayerConstants(block, constants, cell);
        AppendColor(commands, block.Address(MarksOffset));
        AppendDepth(commands, block.Address(DepthOffset + (cell % Layers) * PlaneStride));
        AppendQuad(commands, cell, false, 0x76u, depthOf(cell, round), block.Address(constants));
        AppendWait(commands);
        AppendColor(commands, block.Address(read));
        AppendDepth(commands, 0u);
        AppendQuad(commands, cell, LayerPixelCode.data(), 0u, 0.25f, block.Address(constants + TexelOffset));
        AppendWait(commands);
    }
    return SubmitDraws(commands, 2u * Pairs);
}

void Check(const GuestBlock& block, std::uint32_t round) {
    std::vector<float> drawn(Width * Height);
    AgcDriver::GuestMemory::Read(block.Address(ReadOffset + round * PlaneStride), std::as_writable_bytes(std::span(drawn)), 4);
    std::uint32_t old = 0;
    std::string first;
    for (std::uint32_t at = 0; at < drawn.size(); ++at) {
        const auto cell = (at / Width / Cell) * Columns + at % Width / Cell;
        if (cell >= Pairs || drawn[at] == depthOf(cell, round)) continue;
        if (first.empty()) first = "pixel " + std::to_string(at) + " read " + std::to_string(drawn[at]) + " from layer " + std::to_string(cell % Layers) + ", drawn was " + std::to_string(depthOf(cell, round));
        ++old;
    }
    Require(old == 0u, "round " + std::to_string(round) + ": " + std::to_string(old) + " pixels did not read what the draw before them wrote into the layer; " + first);
}

}

int main() {
    try {
        RegisterPrograms();
        Registered(LayerPixelHeader, LayerPixelCode.data(), sizeof(LayerPixelCode), 1);
        static const GuestBlock block(BlockBytes);
        std::array<Taken, Rounds> taken{};
        for (std::uint32_t round = 0; round < Rounds; ++round) taken[round] = Submit(block, round);
        const auto device = AgcDriver::Unified::Resolve::AttachedDevice();
        Require(device != nullptr, "no attached Unified device");
        const bool startsPasses = device->graphicsContextRef().oneImageLayout && Record::StartsPasses();
        WriteBackTargets(*device);
        std::uint64_t started = 0;
        for (std::uint32_t round = 0; round < Rounds; ++round) {
            std::printf("round %u: %llu passes for %u draws, %llu begun on their own\n", round, static_cast<unsigned long long>(taken[round].passes), 2u * Pairs, static_cast<unsigned long long>(taken[round].started));
            Check(block, round);
            started += taken[round].started;
        }
        AgcDriverShutdown_nid_postfix();
        Require(!startsPasses || started >= Rounds * Pairs, "only " + std::to_string(started) + " passes began on their own");
        std::puts("unified depth layer tests passed");
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        AgcDriverShutdown_nid_postfix();
        return 1;
    }
}

#else
int main() {
    std::puts("skipped, the unified backend is not built");
    return VulkanTestSkipped;
}
#endif
