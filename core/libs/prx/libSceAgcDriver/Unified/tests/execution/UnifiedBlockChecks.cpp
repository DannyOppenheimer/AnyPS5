#include "UnifiedCellDraws.hpp"
#include <algorithm>

#if defined(ANYPS5_UNIFIED)

namespace {

using namespace UnifiedCells;

constexpr std::uint32_t Draws = 64;
constexpr std::uint32_t Rounds = 4;
constexpr std::uint32_t Indices = 24576;
constexpr std::size_t IndexBytes = Indices * sizeof(std::uint32_t);
constexpr std::size_t IndexStride = 0x20000;
constexpr std::size_t ConstantsAt = Rounds * PlaneStride;
constexpr std::size_t IndicesAt = ConstantsAt + Rounds * PlaneStride;
constexpr std::size_t BlockBytes = IndicesAt + 2u * Draws * IndexStride;
static_assert(IndexBytes <= IndexStride && Indices % 6u == 0u);

[[nodiscard]] float colorOf(std::uint32_t draw, std::uint32_t round) { return static_cast<float>(1u + draw + 1000u * round); }
[[nodiscard]] bool drawsCell(std::uint32_t draw, std::uint32_t round) { return round == 0u || (draw + round) % 3u != 0u; }
[[nodiscard]] std::size_t indicesOf(std::uint32_t draw, std::uint32_t round) { return IndicesAt + ((round / 2u) * Draws + draw) * IndexStride; }

void Submit(const GuestBlock& block, std::uint32_t round) {
    FillPlane(block, round * PlaneStride, Untouched);
    std::vector<std::uint32_t> commands;
    AppendState(commands, block.Address(round * PlaneStride));
    Append(commands, 0x2a, {1u});
    for (std::uint32_t draw = 0; draw < Draws; ++draw) {
        const auto constants = ConstantsAt + round * PlaneStride + draw * ConstantsStride;
        const std::array<float, 4> color{colorOf(draw, round), 0.0f, 0.0f, 0.0f};
        std::memcpy(block.Data(constants), color.data(), sizeof(color));
        std::vector<std::uint32_t> list(Indices, 0u);
        for (std::uint32_t at = 0; drawsCell(draw, round) && at < Indices; ++at) list[at] = at % 6u;
        std::memcpy(block.Data(indicesOf(draw, round)), list.data(), IndexBytes);
        AppendQuad(commands, draw, false, 0u, 0.25f, block.Address(constants));
        commands.resize(commands.size() - 3u);
        const auto indices = block.Address(indicesOf(draw, round));
        Append(commands, 0x27, {Indices, static_cast<std::uint32_t>(indices), static_cast<std::uint32_t>(indices >> 32u), Indices, 0u});
    }
    static_cast<void>(SubmitDraws(commands, Draws));
}

void Check(const GuestBlock& block, std::uint32_t round) {
    std::vector<float> drawn(Width * Height);
    AgcDriver::GuestMemory::Read(block.Address(round * PlaneStride), std::as_writable_bytes(std::span(drawn)), 4);
    for (std::uint32_t pixel = 0; pixel < drawn.size(); ++pixel) {
        const auto cell = (pixel / Width / Cell) * Columns + pixel % Width / Cell;
        if (cell < Draws) Require((drawn[pixel] == colorOf(cell, round)) == drawsCell(cell, round), "round " + std::to_string(round) + ", pixel " + std::to_string(pixel) + " of draw " + std::to_string(cell) + " holds " + std::to_string(drawn[pixel]) + (drawsCell(cell, round) ? ", not its colour" : ", though its indices draw nothing"));
    }
}

}

int main() {
    try {
        RegisterPrograms();
        static const GuestBlock block(BlockBytes);
        for (std::uint32_t round = 0; round < Rounds; ++round) Submit(block, round);
        const auto device = AgcDriver::Unified::Resolve::AttachedDevice();
        Require(device != nullptr, "no attached Unified device");
        WriteBackTargets(*device);
        for (std::uint32_t round = 0; round < Rounds; ++round) Check(block, round);
        AgcDriverShutdown_nid_postfix();
        std::puts("unified block check tests passed");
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
