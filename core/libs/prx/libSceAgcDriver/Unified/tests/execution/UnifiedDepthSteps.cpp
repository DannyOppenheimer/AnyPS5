#include "UnifiedCellDraws.hpp"

#if defined(ANYPS5_UNIFIED)

namespace {

using namespace UnifiedCells;

enum class Order : std::uint32_t { ReadAfterWait, ReadBesideWrite, WriteAfterWait };

constexpr std::uint32_t Rounds = 9;
constexpr std::size_t DepthOffset = Rounds * PlaneStride;
constexpr std::size_t ConstantsOffset = 2u * Rounds * PlaneStride;
constexpr std::size_t BlockBytes = ConstantsOffset + Rounds * PlaneStride;
constexpr std::uint32_t WritesDepth = 0x76;
constexpr std::uint32_t TestsDepth = 0x72;
constexpr float OldDepth = 0.5f;

[[nodiscard]] Order orderOf(std::uint32_t round) { return static_cast<Order>(round % 3u); }
[[nodiscard]] float depthOf(std::uint32_t pair, std::uint32_t round) { return static_cast<float>(1u + pair + round * Pairs) / 4096.0f; }
[[nodiscard]] float colorOf(std::uint32_t pair, std::uint32_t round) { return static_cast<float>(1u + pair + 1000u * round); }

[[nodiscard]] Taken Submit(const GuestBlock& block, std::uint32_t round) {
    const auto depth = DepthOffset + round * PlaneStride;
    FillPlane(block, round * PlaneStride, Untouched);
    FillPlane(block, depth, OldDepth);
    std::vector<std::uint32_t> commands;
    AppendState(commands, block.Address(round * PlaneStride), block.Address(depth));
    const auto order = orderOf(round);
    for (std::uint32_t pair = 0; pair < Pairs; ++pair) {
        const auto constants = ConstantsOffset + round * PlaneStride + pair * ConstantsStride;
        const std::array<float, 4> color{colorOf(pair, round), 0.0f, 0.0f, 0.0f};
        std::memcpy(block.Data(constants), color.data(), sizeof(color));
        WriteTexelConstants(block, constants, block.Address(depth), DepthTiling, 2u * pair);
        for (const bool reads : {order == Order::WriteAfterWait, order != Order::WriteAfterWait}) {
            AppendQuad(commands, 2u * pair + (reads ? 1u : 0u), reads, reads ? TestsDepth : WritesDepth, depthOf(pair, round), block.Address(constants + (reads ? TexelOffset : 0u)));
            if (order != Order::ReadBesideWrite) AppendWait(commands);
        }
    }
    return SubmitDraws(commands, 2u * Pairs);
}

void Check(const GuestBlock& block, std::uint32_t round) {
    std::vector<float> drawn(Width * Height);
    AgcDriver::GuestMemory::Read(block.Address(round * PlaneStride), std::as_writable_bytes(std::span(drawn)), 4);
    const auto order = orderOf(round);
    std::size_t wrong = 0;
    std::size_t fresh = 0;
    std::string first;
    for (std::uint32_t row = 0; row < Height; ++row) {
        for (std::uint32_t column = 0; column < Width; ++column) {
            const auto cell = (row / Cell) * Columns + column / Cell;
            const auto pair = cell / 2u;
            const auto value = drawn[row * Width + column];
            const bool isRead = cell % 2u == 1u;
            const auto expected = !isRead ? colorOf(pair, round) : order == Order::WriteAfterWait ? OldDepth : depthOf(pair, round);
            if (isRead && value == depthOf(pair, round)) ++fresh;
            if (value == expected || (isRead && order == Order::ReadBesideWrite && value == OldDepth)) continue;
            if (wrong++ == 0u) first = "(" + std::to_string(column) + ", " + std::to_string(row) + ") of pair " + std::to_string(pair) + " holds " + std::to_string(value) + ", not " + std::to_string(expected);
        }
    }
    Require(wrong == 0u, "round " + std::to_string(round) + ": " + std::to_string(wrong) + " wrong pixels, first " + first);
    std::printf("round %u: every pixel right, %zu pixels read the new depth\n", round, fresh);
}

}

int main() {
    try {
        RegisterPrograms();
        static const GuestBlock block(BlockBytes);
        std::array<Taken, Rounds> taken{};
        for (std::uint32_t round = 0; round < Rounds; ++round) taken[round] = Submit(block, round);
        const auto device = AgcDriver::Unified::Resolve::AttachedDevice();
        Require(device != nullptr, "no attached Unified device");
        const bool oneLayout = device->graphicsContextRef().oneImageLayout;
        WriteBackTargets(*device);
        for (std::uint32_t round = 0; round < Rounds; ++round) {
            Check(block, round);
            const auto passes = taken[round].passes;
            const auto started = taken[round].started;
            std::printf("round %u: %llu passes for %u draws, %llu begun on their own, %s\n", round, static_cast<unsigned long long>(passes), 2u * Pairs, static_cast<unsigned long long>(started), oneLayout ? "one layout" : "a layout for every use");
            if (orderOf(round) != Order::ReadBesideWrite) Require(passes >= Pairs, "round " + std::to_string(round) + ": a depth image was read and written across a wait of the game in one pass");
            else if (oneLayout) Require(passes <= 4u, "round " + std::to_string(round) + ": draws the game left unordered took " + std::to_string(passes) + " passes");
        }
        AgcDriverShutdown_nid_postfix();
        std::puts("unified depth step tests passed");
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
