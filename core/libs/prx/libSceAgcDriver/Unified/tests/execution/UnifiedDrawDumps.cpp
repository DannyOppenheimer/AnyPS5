#include "UnifiedCellDraws.hpp"

#if defined(ANYPS5_UNIFIED)

namespace {

using namespace UnifiedCells;

enum class Place : std::uint32_t { Apart, BesideConstants, InImage };

constexpr std::uint32_t Places = 3;
constexpr std::uint32_t Rounds = 3;
constexpr std::uint32_t Draws = 2u * Pairs;
constexpr std::uint32_t Turns = 24;
constexpr std::size_t DumpStride = 0x100;
constexpr std::size_t SlotStride = 0x400;
constexpr std::size_t SlotsBytes = Draws * SlotStride;
constexpr std::size_t RoundBytes = 3u * PlaneStride + SlotsBytes;
constexpr std::size_t BlockBytes = Places * Rounds * RoundBytes;
constexpr std::uint64_t Ready = std::uint64_t{1} << 63u;
constexpr float Before = 5.0f;

[[nodiscard]] float colorOf(std::uint32_t draw, std::uint32_t round) { return static_cast<float>(1u + draw + 1000u * round); }

struct Layout {
    Layout(Place place, std::uint32_t round) : color((static_cast<std::uint32_t>(place) * Rounds + round) * RoundBytes), image(color + PlaneStride), slots(image + PlaneStride), dumps(slots + SlotsBytes) {}

    [[nodiscard]] std::size_t DumpAt(Place place, std::uint32_t draw, bool behind) const {
        const auto each = (2u * draw + (behind ? 1u : 0u)) * DumpStride;
        switch (place) {
            case Place::Apart: return dumps + each % PlaneStride;
            case Place::InImage: return image + each % (Width * Height * sizeof(float));
            case Place::BesideConstants: return slots + draw * SlotStride + DumpStride * (behind ? 2u : 1u);
        }
        return dumps;
    }

    std::size_t color;
    std::size_t image;
    std::size_t slots;
    std::size_t dumps;
};

void AppendDump(std::vector<std::uint32_t>& commands, std::uint64_t address) {
    Append(commands, 0x46, {0x139u, static_cast<std::uint32_t>(address), static_cast<std::uint32_t>(address >> 32u)});
}

[[nodiscard]] std::uint32_t drawsOf(Place place) { return place == Place::InImage ? 2u * Turns : Draws; }

[[nodiscard]] std::uint64_t Submit(const GuestBlock& block, Place place, std::uint32_t round) {
    const Layout at(place, round);
    FillPlane(block, at.color, Untouched);
    FillPlane(block, at.image, Before);
    std::vector<std::uint32_t> commands;
    AppendState(commands, block.Address(at.color));
    const auto draws = drawsOf(place);
    for (std::uint32_t draw = 0; draw < draws; ++draw) {
        const auto constants = at.slots + draw * SlotStride;
        const std::array<float, 4> color{colorOf(draw, round), 0.0f, 0.0f, 0.0f};
        std::memcpy(block.Data(constants), color.data(), sizeof(color));
        if (place != Place::InImage) {
            AppendDump(commands, block.Address(at.DumpAt(place, draw, false)));
            AppendQuad(commands, draw, false, 0u, 0.25f, block.Address(constants));
            AppendDump(commands, block.Address(at.DumpAt(place, draw, true)));
            continue;
        }
        WriteTexelConstants(block, constants, block.Address(at.image), 0u, 0u);
        const std::array<std::uint32_t, 4> texel{1u, draw / 2u, 0u, 0u};
        std::memcpy(block.Data(constants + TexelOffset), texel.data(), sizeof(texel));
        AppendQuad(commands, draw, true, 0u, 0.25f, block.Address(constants + TexelOffset));
        if (draw % 2u == 0u) AppendDump(commands, block.Address(at.image + draw / 2u * DumpStride));
    }
    const auto passed = Record::StoresPassed();
    static_cast<void>(SubmitDraws(commands, draws));
    return Record::StoresPassed() - passed;
}

void WarmUp(const GuestBlock& block) {
    std::vector<std::uint32_t> commands;
    AppendState(commands, block.Address());
    AppendQuad(commands, 0u, false, 0u, 0.25f, block.Address(Layout(Place::Apart, 0u).slots));
    static_cast<void>(SubmitDraws(commands, 1u));
}

[[nodiscard]] std::uint64_t countedAt(const GuestBlock& block, std::size_t place) {
    std::array<std::uint64_t, 31> words{};
    AgcDriver::GuestMemory::Read(block.Address(place), std::as_writable_bytes(std::span(words)), 4);
    Require((words[0] & Ready) != 0u, "the counter at " + std::to_string(place) + " never became ready");
    std::uint64_t sum = 0;
    for (std::size_t each = 0; each < words.size(); each += 2u) sum += words[each] & ~Ready;
    return sum;
}

void Check(const GuestBlock& block, Place place, std::uint32_t round) {
    const Layout at(place, round);
    const auto what = "place " + std::to_string(static_cast<std::uint32_t>(place)) + ", round " + std::to_string(round) + ": ";
    std::vector<float> drawn(Width * Height);
    AgcDriver::GuestMemory::Read(block.Address(at.color), std::as_writable_bytes(std::span(drawn)), 4);
    const auto draws = drawsOf(place);
    for (std::uint32_t pixel = 0; pixel < drawn.size(); ++pixel) {
        const auto cell = (pixel / Width / Cell) * Columns + pixel % Width / Cell;
        if (cell >= draws || (place == Place::InImage && cell % 2u == 1u)) continue;
        const auto expected = place == Place::InImage ? Before : colorOf(cell, round);
        Require(drawn[pixel] == expected, what + "pixel " + std::to_string(pixel) + " of draw " + std::to_string(cell) + " holds " + std::to_string(drawn[pixel]) + ", not " + std::to_string(expected));
    }
    if (place == Place::InImage) return;
    const auto kept = place == Place::Apart ? static_cast<std::uint32_t>(PlaneStride / (2u * DumpStride)) : draws;
    for (std::uint32_t draw = draws - kept; draw < draws; ++draw) {
        const auto counted = countedAt(block, at.DumpAt(place, draw, true)) - countedAt(block, at.DumpAt(place, draw, false));
        Require(counted == Cell * Cell, what + "draw " + std::to_string(draw) + " counted " + std::to_string(counted) + " samples, not " + std::to_string(Cell * Cell));
    }
}

}

int main() {
    try {
        RegisterPrograms();
        static const GuestBlock block(BlockBytes);
        std::array<std::uint64_t, Places> passed{};
        WarmUp(block);
        for (std::uint32_t round = 0; round < Rounds; ++round) {
            for (std::uint32_t place = 0; place < Places; ++place) passed[place] += Submit(block, static_cast<Place>(place), round);
        }
        const auto device = AgcDriver::Unified::Resolve::AttachedDevice();
        Require(device != nullptr, "no attached Unified device");
        WriteBackTargets(*device);
        for (std::uint32_t round = 0; round < Rounds; ++round) {
            for (std::uint32_t place = 0; place < Places; ++place) Check(block, static_cast<Place>(place), round);
        }
        AgcDriverShutdown_nid_postfix();
        std::printf("occlusion dumps that left the setups open: %llu of %u beside the draws' memory, %llu among their constants, %llu in an image\n", static_cast<unsigned long long>(passed[0]), 2u * Rounds * Draws, static_cast<unsigned long long>(passed[1]), static_cast<unsigned long long>(passed[2]));
        Require(passed[0] >= Rounds * Draws, "most dumps beside the draws' memory still closed the setups");
        Require(passed[2] == 0u, "a dump into an image left the setups open");
        std::puts("unified draw dump tests passed");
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
