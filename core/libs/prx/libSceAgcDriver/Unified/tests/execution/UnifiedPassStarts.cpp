#include "UnifiedCellDraws.hpp"

#if defined(ANYPS5_UNIFIED)

namespace {

using namespace UnifiedCells;

constexpr std::uint32_t Rounds = 8;
constexpr std::uint32_t PlanesPerRound = 3;
constexpr std::uint32_t FreshTargets = 24;
constexpr std::uint32_t LabelledDraws = 96;
constexpr std::size_t ConstantsOffset = Rounds * PlanesPerRound * PlaneStride;
constexpr std::size_t FreshOffset = ConstantsOffset + Rounds * PlaneStride;
constexpr std::size_t FreshConstants = FreshOffset + FreshTargets * PlaneStride;
constexpr std::size_t LabelledOffset = FreshConstants + PlaneStride;
constexpr std::size_t LabelledConstants = LabelledOffset + PlaneStride;
constexpr std::size_t LabelOffset = LabelledConstants + PlaneStride;
constexpr std::size_t TurnsOffset = LabelOffset + PlaneStride;
constexpr std::size_t ViewsOffset = TurnsOffset + 2u * PlaneStride;
constexpr std::size_t SourceOffset = ViewsOffset + PlaneStride;
constexpr std::size_t ViewsConstants = SourceOffset + PlaneStride;
constexpr std::size_t BlockBytes = ViewsConstants + PlaneStride;
constexpr float SourceValue = 0.625f;

[[nodiscard]] float colorOf(std::uint32_t pair, std::uint32_t round) { return static_cast<float>(1u + pair + 1000u * round); }
[[nodiscard]] std::size_t planeOf(std::uint32_t round, std::uint32_t plane) { return (round * PlanesPerRound + plane) * PlaneStride; }

[[nodiscard]] Taken Submit(const GuestBlock& block, std::uint32_t round) {
    const bool hasDepth = round % 2u == 1u;
    FillPlane(block, planeOf(round, 0u), Untouched);
    FillPlane(block, planeOf(round, 1u), Untouched);
    FillPlane(block, planeOf(round, 2u), 0.5f);
    std::vector<std::uint32_t> commands;
    AppendState(commands, block.Address(planeOf(round, 0u)), hasDepth ? block.Address(planeOf(round, 2u)) : 0u);
    for (std::uint32_t pair = 0; pair < Pairs; ++pair) {
        const auto constants = ConstantsOffset + round * PlaneStride + pair * ConstantsStride;
        const std::array<float, 4> color{colorOf(pair, round), 0.0f, 0.0f, 0.0f};
        std::memcpy(block.Data(constants), color.data(), sizeof(color));
        WriteTexelConstants(block, constants, block.Address(planeOf(round, 0u)), 0u, 2u * pair);
        for (const bool reads : {false, true}) {
            AppendColor(commands, block.Address(planeOf(round, reads ? 1u : 0u)));
            AppendQuad(commands, 2u * pair + (reads ? 1u : 0u), reads, hasDepth ? 0x76u : 0u, 0.25f, block.Address(constants + (reads ? TexelOffset : 0u)));
            AppendWait(commands);
        }
    }
    return SubmitDraws(commands, 2u * Pairs);
}

void WriteColor(const GuestBlock& block, std::size_t constants, float value) {
    const std::array<float, 4> color{value, 0.0f, 0.0f, 0.0f};
    std::memcpy(block.Data(constants), color.data(), sizeof(color));
}

[[nodiscard]] float freshColor(std::uint32_t target) { return static_cast<float>(20000u + target); }
[[nodiscard]] float labelledColor(std::uint32_t draw) { return static_cast<float>(30000u + draw); }

[[nodiscard]] Taken SubmitFresh(const GuestBlock& block) {
    std::vector<std::uint32_t> commands;
    AppendState(commands, block.Address(FreshOffset));
    for (std::uint32_t target = 0; target < FreshTargets; ++target) {
        const auto constants = FreshConstants + target * ConstantsStride;
        WriteColor(block, constants, freshColor(target));
        AppendColor(commands, block.Address(FreshOffset + target * PlaneStride));
        AppendQuad(commands, target, false, 0u, 0.25f, block.Address(constants));
        AppendWait(commands);
    }
    return SubmitDraws(commands, FreshTargets);
}

[[nodiscard]] Taken SubmitLabelled(const GuestBlock& block) {
    std::vector<std::uint32_t> commands;
    AppendState(commands, block.Address(LabelledOffset));
    for (std::uint32_t draw = 0; draw < LabelledDraws; ++draw) {
        const auto constants = LabelledConstants + draw * ConstantsStride;
        WriteColor(block, constants, labelledColor(draw));
        AppendQuad(commands, draw, false, 0u, 0.25f, block.Address(constants));
        AppendLabel(commands, block.Address(LabelOffset + draw * sizeof(std::uint32_t)), draw + 1u);
    }
    return SubmitDraws(commands, LabelledDraws);
}

[[nodiscard]] Taken SubmitTurns(const GuestBlock& block) {
    std::vector<std::uint32_t> commands;
    AppendState(commands, block.Address(TurnsOffset));
    for (std::uint32_t draw = 0; draw < LabelledDraws; ++draw) {
        AppendColor(commands, block.Address(TurnsOffset + draw % 2u * PlaneStride));
        AppendQuad(commands, draw, false, 0u, 0.25f, block.Address(LabelledConstants + draw * ConstantsStride));
        AppendLabel(commands, block.Address(LabelOffset + draw * sizeof(std::uint32_t)), draw + 1001u);
    }
    return SubmitDraws(commands, LabelledDraws);
}

void WriteViewConstants(const GuestBlock& block, std::size_t constants, std::uint32_t draw) {
    constexpr std::array<std::uint32_t, 6> Selects{0u, 1u, 4u, 5u, 6u, 7u};
    WriteTexelConstants(block, constants, block.Address(SourceOffset), 0u, draw);
    const std::uint32_t shape = 4u | Selects[draw % 6u] << 3u | Selects[draw / 6u % 6u] << 6u | Selects[draw / 36u % 6u] << 9u | (9u << 28u);
    std::memcpy(block.Data(constants + TexelOffset + 0x1c), &shape, sizeof(shape));
}

[[nodiscard]] Taken SubmitViews(const GuestBlock& block) {
    FillPlane(block, SourceOffset, SourceValue);
    std::vector<std::uint32_t> commands;
    AppendState(commands, block.Address(ViewsOffset));
    for (std::uint32_t draw = 0; draw < LabelledDraws; ++draw) {
        const auto constants = ViewsConstants + draw * ConstantsStride;
        WriteViewConstants(block, constants, draw);
        AppendQuad(commands, draw, true, 0u, 0.25f, block.Address(constants + TexelOffset));
        AppendLabel(commands, block.Address(LabelOffset + draw * sizeof(std::uint32_t)), draw + 2001u);
    }
    return SubmitDraws(commands, LabelledDraws);
}

void CheckCell(const GuestBlock& block, std::size_t plane, std::uint32_t cell, float expected, const std::string& what) {
    std::vector<float> drawn(Width * Height);
    AgcDriver::GuestMemory::Read(block.Address(plane), std::as_writable_bytes(std::span(drawn)), 4);
    for (std::uint32_t at = 0; at < drawn.size(); ++at) {
        if ((at / Width / Cell) * Columns + at % Width / Cell == cell) Require(drawn[at] == expected, what + ": pixel " + std::to_string(at) + " holds " + std::to_string(drawn[at]) + ", not " + std::to_string(expected));
    }
}

void Check(const GuestBlock& block, std::uint32_t round) {
    for (std::uint32_t plane = 0; plane < 2u; ++plane) {
        std::vector<float> drawn(Width * Height);
        AgcDriver::GuestMemory::Read(block.Address(planeOf(round, plane)), std::as_writable_bytes(std::span(drawn)), 4);
        for (std::uint32_t at = 0; at < drawn.size(); ++at) {
            const auto cell = (at / Width / Cell) * Columns + at % Width / Cell;
            if (cell % 2u != plane) continue;
            const auto expected = colorOf(cell / 2u, round);
            Require(drawn[at] == expected, "round " + std::to_string(round) + ", image " + std::to_string(plane) + ": pixel " + std::to_string(at) + " holds " + std::to_string(drawn[at]) + ", not " + std::to_string(expected));
        }
    }
}

}

int main() {
    try {
        RegisterPrograms();
        static const GuestBlock block(BlockBytes);
        std::array<Taken, Rounds> taken{};
        for (std::uint32_t round = 0; round < Rounds; ++round) taken[round] = Submit(block, round);
        const auto fresh = SubmitFresh(block);
        const auto labelled = SubmitLabelled(block);
        const auto turns = SubmitTurns(block);
        const auto views = SubmitViews(block);
        const auto device = AgcDriver::Unified::Resolve::AttachedDevice();
        Require(device != nullptr, "no attached Unified device");
        const bool startsPasses = device->graphicsContextRef().oneImageLayout && Record::StartsPasses();
        WriteBackTargets(*device);
        std::uint64_t started = 0;
        for (std::uint32_t round = 0; round < Rounds; ++round) {
            Check(block, round);
            std::printf("round %u: every pixel right, %llu passes for %u draws, %llu begun on their own\n", round, static_cast<unsigned long long>(taken[round].passes), 2u * Pairs, static_cast<unsigned long long>(taken[round].started));
            Require(taken[round].passes >= 2u * Pairs, "round " + std::to_string(round) + ": draws into two images shared a pass");
            started += taken[round].started;
        }
        for (std::uint32_t target = 0; target < FreshTargets; ++target) CheckCell(block, FreshOffset + target * PlaneStride, target, freshColor(target), "new image " + std::to_string(target));
        for (std::uint32_t draw = 0; draw < LabelledDraws; ++draw) CheckCell(block, LabelledOffset, draw, labelledColor(draw), "draw before label " + std::to_string(draw));
        for (std::uint32_t draw = 0; draw < LabelledDraws; ++draw) CheckCell(block, TurnsOffset + draw % 2u * PlaneStride, draw, labelledColor(draw), "draw in turn " + std::to_string(draw));
        for (std::uint32_t draw = 0; draw < LabelledDraws; ++draw) CheckCell(block, ViewsOffset, draw, SourceValue, "draw through view " + std::to_string(draw));
        std::printf("%u draws through views never seen: %llu passes, %llu times the open pass taken up again\n", LabelledDraws, static_cast<unsigned long long>(views.passes), static_cast<unsigned long long>(views.takenUp));
        std::printf("%u draws into two images in turn with labels between them: %llu passes, %llu begun on their own\n", LabelledDraws, static_cast<unsigned long long>(turns.passes), static_cast<unsigned long long>(turns.started));
        std::printf("%u new images: %llu passes, %llu begun on their own; %u draws with labels between them: %llu passes, %llu times the open pass taken up again\n", FreshTargets, static_cast<unsigned long long>(fresh.passes), static_cast<unsigned long long>(fresh.started), LabelledDraws,
            static_cast<unsigned long long>(labelled.passes), static_cast<unsigned long long>(labelled.takenUp));
        AgcDriverShutdown_nid_postfix();
        Require(!startsPasses || (views.passes <= 4u && views.takenUp >= LabelledDraws / 2u), "draws through new views took " + std::to_string(views.passes) + " passes and took the open one up again " + std::to_string(views.takenUp) + " times");
        Require(!startsPasses || turns.started >= LabelledDraws - 2u, "only " + std::to_string(turns.started) + " passes behind labels began on their own");
        Require(!startsPasses || fresh.started >= FreshTargets - 2u, "only " + std::to_string(fresh.started) + " passes into new images began on their own");
        Require(!startsPasses || started >= Rounds * Pairs, "only " + std::to_string(started) + " passes began on their own");
        std::puts("unified pass start tests passed");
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
