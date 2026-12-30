#include "UnifiedCellDraws.hpp"
#include <algorithm>

#if defined(ANYPS5_UNIFIED)

namespace {

using namespace UnifiedCells;

enum class Pattern : std::uint32_t { Query, StoresConstants, Interrupted };

constexpr std::uint32_t Patterns = 3;
constexpr std::uint32_t Rounds = 4;
constexpr std::uint32_t Draws = 2u * Pairs;
constexpr std::size_t SlotStride = 0x110;
constexpr std::size_t FlagOffset = 0x100;
constexpr std::size_t PartBytes = 5u * PlaneStride;
constexpr std::size_t BlockBytes = Patterns * Rounds * PartBytes;
constexpr std::uint64_t Ready = std::uint64_t{1} << 63u;
constexpr std::uint32_t InterruptEvery = 11;

[[nodiscard]] float colorOf(std::uint32_t draw, std::uint32_t round) { return static_cast<float>(1u + draw + 1000u * round); }
[[nodiscard]] std::uint32_t flagOf(std::uint32_t draw, std::uint32_t round) { return 0x10000u * (round + 1u) + draw + 1u; }

struct Layout {
    Layout(Pattern pattern, std::uint32_t round) : color((static_cast<std::uint32_t>(pattern) * Rounds + round) * PartBytes), constants(color + PlaneStride), queries(constants + PlaneStride) {}

    [[nodiscard]] std::size_t ConstantsOf(std::uint32_t draw) const { return constants + draw * ConstantsStride; }
    [[nodiscard]] std::size_t QueryOf(std::uint32_t draw) const { return queries + draw * SlotStride; }

    std::size_t color;
    std::size_t constants;
    std::size_t queries;
};

void AppendDump(std::vector<std::uint32_t>& commands, std::uint64_t address) {
    Append(commands, 0x46, {0x139u, static_cast<std::uint32_t>(address), static_cast<std::uint32_t>(address >> 32u)});
}

void AppendClear(std::vector<std::uint32_t>& commands, std::uint64_t address, std::uint32_t words) {
    commands.push_back(0xc0000000u | ((words + 2u) << 16u) | (0x37u << 8u));
    commands.insert(commands.end(), {0x04100500u, static_cast<std::uint32_t>(address), static_cast<std::uint32_t>(address >> 32u)});
    commands.insert(commands.end(), words, 0u);
}

void AppendRelease(std::vector<std::uint32_t>& commands, std::uint64_t address, std::uint32_t value) {
    Append(commands, 0x49, {0x528u | (1u << 12u), 1u << 29u, static_cast<std::uint32_t>(address), static_cast<std::uint32_t>(address >> 32u), value, 0u, 0u});
}

void Submit(const GuestBlock& block, Pattern pattern, std::uint32_t round) {
    const Layout at(pattern, round);
    FillPlane(block, at.color, Untouched);
    std::vector<std::uint32_t> commands;
    AppendState(commands, block.Address(at.color));
    for (std::uint32_t draw = 0; draw < Draws; ++draw) {
        const std::array<float, 4> color{colorOf(draw, round), 0.0f, 0.0f, 0.0f};
        std::memcpy(block.Data(at.ConstantsOf(draw)), color.data(), sizeof(color));
        std::memset(block.Data(at.QueryOf(draw)), 0xcc, SlotStride);
        const auto query = block.Address(at.QueryOf(draw));
        AppendClear(commands, query, FlagOffset / sizeof(std::uint32_t));
        AppendDump(commands, query);
        AppendQuad(commands, draw, false, 0u, 0.25f, block.Address(at.ConstantsOf(draw)));
        AppendDump(commands, query + 8u);
        if (pattern == Pattern::StoresConstants) AppendLabel(commands, block.Address(at.ConstantsOf((draw + Draws / 2u) % Draws)) + 12u, draw);
        AppendRelease(commands, query + FlagOffset, flagOf(draw, round));
        if (pattern != Pattern::Interrupted || draw % InterruptEvery != 0u) Append(commands, 0x46, {0x410u});
        else AppendWait(commands);
    }
    static_cast<void>(SubmitDraws(commands, Draws));
}

void WarmUp(const GuestBlock& block) {
    const Layout at(Pattern::Query, 0u);
    std::vector<std::uint32_t> commands;
    AppendState(commands, block.Address(at.color));
    AppendQuad(commands, 0u, false, 0u, 0.25f, block.Address(at.constants));
    static_cast<void>(SubmitDraws(commands, 1u));
}

[[nodiscard]] std::uint64_t counted(const GuestBlock& block, std::size_t query, std::size_t behind, const std::string& what) {
    std::array<std::uint64_t, FlagOffset / sizeof(std::uint64_t)> words{};
    AgcDriver::GuestMemory::Read(block.Address(query), std::as_writable_bytes(std::span(words)), 4);
    std::uint64_t sum = 0;
    for (std::size_t each = behind; each < words.size(); each += 2u) {
        Require((words[each] & Ready) != 0u, what + "counter word " + std::to_string(each) + " never became ready");
        sum += words[each] & ~Ready;
    }
    return sum;
}

void Check(const GuestBlock& block, Pattern pattern, std::uint32_t round) {
    const Layout at(pattern, round);
    const auto what = "pattern " + std::to_string(static_cast<std::uint32_t>(pattern)) + ", round " + std::to_string(round) + ", ";
    std::vector<float> drawn(Width * Height);
    AgcDriver::GuestMemory::Read(block.Address(at.color), std::as_writable_bytes(std::span(drawn)), 4);
    for (std::uint32_t pixel = 0; pixel < drawn.size(); ++pixel) {
        const auto cell = (pixel / Width / Cell) * Columns + pixel % Width / Cell;
        if (cell < Draws) Require(drawn[pixel] == colorOf(cell, round), what + "pixel " + std::to_string(pixel) + " of draw " + std::to_string(cell) + " holds " + std::to_string(drawn[pixel]));
    }
    std::uint64_t before = 0;
    for (std::uint32_t draw = 0; draw < Draws; ++draw) {
        const auto each = what + "query " + std::to_string(draw) + ": ";
        const auto begin = counted(block, at.QueryOf(draw), 0u, each);
        const auto end = counted(block, at.QueryOf(draw), 1u, each);
        Require(end - begin == Cell * Cell, each + "counted " + std::to_string(end - begin) + " samples, not " + std::to_string(Cell * Cell));
        Require(draw == 0u || begin == before, each + "does not go on where the one before it ended");
        before = end;
        std::array<std::uint32_t, (SlotStride - FlagOffset) / sizeof(std::uint32_t)> tail{};
        AgcDriver::GuestMemory::Read(block.Address(at.QueryOf(draw) + FlagOffset), std::as_writable_bytes(std::span(tail)), 4);
        Require(tail[0] == flagOf(draw, round), each + "its flag holds " + std::to_string(tail[0]));
        Require(std::all_of(tail.begin() + 1, tail.end(), [](std::uint32_t word) { return word == 0xccccccccu; }), each + "bytes behind its flag were written");
    }
}

}

int main() {
    try {
        RegisterPrograms();
        static const GuestBlock block(BlockBytes);
        WarmUp(block);
        std::array<std::uint64_t, Patterns> followed{};
        const auto sentBefore = AgcDriver::Unified::Loop::Counts().countersSent;
        for (std::uint32_t round = 0; round < Rounds; ++round) {
            for (std::uint32_t pattern = 0; pattern < Patterns; ++pattern) {
                const auto before = Record::FollowedDraws();
                Submit(block, static_cast<Pattern>(pattern), round);
                followed[pattern] += Record::FollowedDraws() - before;
            }
        }
        const auto device = AgcDriver::Unified::Resolve::AttachedDevice();
        Require(device != nullptr, "no attached Unified device");
        WriteBackTargets(*device);
        const auto sent = AgcDriver::Unified::Loop::Counts().countersSent - sentBefore;
        Require(sent == Rounds * Patterns, "a submission with queries was not sent when it ended: " + std::to_string(sent) + " of " + std::to_string(Rounds * Patterns));
        for (std::uint32_t round = 0; round < Rounds; ++round) {
            for (std::uint32_t pattern = 0; pattern < Patterns; ++pattern) Check(block, static_cast<Pattern>(pattern), round);
        }
        AgcDriverShutdown_nid_postfix();
        std::printf("draws that followed another in a row: %llu of %u with queries, %llu with stores into constants, %llu with waits between\n", static_cast<unsigned long long>(followed[0]), Rounds * Draws, static_cast<unsigned long long>(followed[1]), static_cast<unsigned long long>(followed[2]));
        const char* const plain = std::getenv("APS5_RECODE_DRAW_CHAIN");
        const bool makesBlocks = AgcDriver::Unified::RecordAhead::OnBuilders();
        if (!makesBlocks) std::puts("too few processor threads for blocks, only the counters are checked");
        Require(plain != nullptr || !makesBlocks || followed[0] >= Rounds * Draws / 2u, "most draws between queries still stand alone");
        std::puts("unified query row tests passed");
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
