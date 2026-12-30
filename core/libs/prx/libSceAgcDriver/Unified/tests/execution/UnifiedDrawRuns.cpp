#include "prx/libSceAgcDriver/Execution/include/Driver.hpp"
#include "prx/libSceAgcDriver/Execution/include/Driver/Driver.hpp"
#include "prx/libSceAgcDriver/Execution/include/GuestMemory.hpp"
#include "prx/libSceAgcDriver/Execution/include/VulkanDevice.hpp"
#include "prx/libSceAgcDriver/Submit/include/Dcb.hpp"
#include "prx/libSceAgcDriver/Unified/include/DrawRecorder.hpp"
#include "prx/libSceAgcDriver/Unified/include/EncodedDraws.hpp"
#include "prx/libSceAgcDriver/Unified/include/RecordLoop.hpp"
#include "prx/libSceAgcDriver/Unified/include/Resolve.hpp"
#include "prx/libc/include/GuestAllocations.hpp"
#include "prx/libc/include/GuestArena.hpp"
#include "../ViewedGuestBlock.hpp"
#include "prx/libSceAgcDriver/tests/execution/VulkanTestDevice.hpp"
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <sys/mman.h>
#endif
#include <array>
#include <bit>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <iostream>
#include <mutex>
#include <span>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#if defined(ANYPS5_UNIFIED)

namespace {

using AgcDriver::Graphics::Require;
namespace EncodedDraws = AgcDriver::Unified::EncodedDraws;
namespace Loop = AgcDriver::Unified::Loop;
namespace Record = AgcDriver::Unified::Record;

constexpr std::uint32_t Width = 64;
constexpr std::uint32_t Height = 64;
constexpr std::uint32_t Cell = 4;
constexpr std::uint32_t Columns = Width / Cell;
constexpr std::uint32_t Draws = Columns * (Height / Cell);
constexpr std::uint32_t Rounds = 12;
constexpr std::size_t TargetStride = 0x10000;
constexpr std::size_t ConstantsOffset = Rounds * TargetStride;
constexpr std::size_t ConstantsStride = 0x100;
constexpr float Untouched = -9999.0f;

alignas(256) constexpr std::array<std::uint32_t, 16> CellVertexCode{
    0x7e0002b2u, 0x7e0202acu, 0x2c000105u, 0x2c020305u, 0x36000081u, 0x36020281u, 0x7e000d00u, 0x7e020d01u,
    0x1000000au, 0x06000008u, 0x1002020bu, 0x06020209u, 0x7e0602f2u, 0xf80008cfu, 0x03030100u, 0xbf810000u,
};
alignas(256) constexpr std::array<std::uint32_t, 9> PlainPixelCode{0xf4080100u, 0xfa000000u, 0xbf8cc07fu, 0x7e000204u, 0x7e020205u, 0xf800180fu, 0x01010100u, 0xbf810000u, 0xbf810000u};
alignas(256) constexpr std::array<std::uint32_t, 9> NegatedPixelCode{0xf4080100u, 0xfa000000u, 0xbf8cc07fu, 0x7e000204u, 0x7e020205u, 0x100000f3u, 0xf800180fu, 0x01010100u, 0xbf810000u};

class GuestBlock {
public:
    explicit GuestBlock(std::size_t bytes) {
#if defined(_WIN32) || defined(__linux__)
        block = ViewedGuestBlock::Allocate(bytes);
#endif
        Require(block != nullptr, "unified draw runs: cannot allocate a guest block");
        std::memset(block, 0, bytes);
        GuestAllocations::Mutation().Add(block, bytes, true, true, true);
    }
    GuestBlock(const GuestBlock&) = delete;
    GuestBlock& operator=(const GuestBlock&) = delete;

    [[nodiscard]] std::uint8_t* Data(std::size_t offset = 0) const { return block + offset; }
    [[nodiscard]] std::uint64_t Address(std::size_t offset = 0) const { return static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(block + offset)); }

private:
    std::uint8_t* block = nullptr;
};

struct Header {
    Shader shader{};
    ShaderUserData userData{};
    std::array<ShaderRegister, 4> registers{};
};

alignas(8) Header CellVertexHeader{};
alignas(8) Header PlainPixelHeader{};
alignas(8) Header NegatedPixelHeader{};

void Registered(Header& header, const std::uint32_t* code, std::size_t bytes, std::uint8_t type) {
    header.shader.file_header = 0x34333231u;
    header.shader.version = 0x18u;
    header.shader.header_size = sizeof(Header);
    header.shader.shader_size = static_cast<std::uint32_t>(bytes);
    header.shader.code = code;
    header.shader.type = type;
    header.shader.user_data = &header.userData;
    AgcDriverRegisterShader_nid_postfix(&header.shader);
}

void Append(std::vector<std::uint32_t>& commands, std::uint32_t opcode, std::initializer_list<std::uint32_t> payload) {
    commands.push_back(0xc0000000u | (static_cast<std::uint32_t>(payload.size() - 1) << 16u) | (opcode << 8u));
    commands.insert(commands.end(), payload);
}

void AppendState(std::vector<std::uint32_t>& commands, std::uint64_t color) {
    const auto vertex = reinterpret_cast<std::uintptr_t>(CellVertexCode.data());
    const std::vector<std::pair<std::uint32_t, std::uint32_t>> context{
        {0x2d5, 0x2000},
        {0x1b3, 2}, {0x1b4, 2}, {0x1b6, 0}, {0x207, 0}, {0x200, 0}, {0x203, 0x800},
        {0x2dc, 0xaa00}, {0x2f8, 0}, {0x292, 2}, {0x293, 0},
        {0x80, 0}, {0x8d, 0}, {0x83, 0xffff}, {0x8c, 0xa},
        {0x2f9, 0x2d}, {0x313, 0x6000}, {0x30e, 0xffffffff}, {0x30f, 0xffffffff},
        {0x206, 0x43f}, {0x204, 0x80000}, {0x205, 0x240},
        {0x8e, 1}, {0x8f, 0xf}, {0x202, 0xcc0010},
        {0x1c4, 0}, {0x1c5, 1}, {0x1c3, 4}, {0x31c, 0x8710},
        {0x31b, 0}, {0x31d, 0}, {0x3b0, ((Width - 1u) << 14u) | (Height - 1u)},
        {0x3b8, 0x9000000}, {0x1e0, 0},
        {0xc, 0}, {0xd, (Height << 16u) | Width},
        {0x81, 0x80000000}, {0x82, (Height << 16u) | Width},
        {0x90, 0x80000000}, {0x91, (Height << 16u) | Width},
        {0x94, 0x80000000}, {0x95, (Height << 16u) | Width},
        {0x10f, std::bit_cast<std::uint32_t>(Width / 2.0f)}, {0x110, std::bit_cast<std::uint32_t>(Width / 2.0f)},
        {0x111, std::bit_cast<std::uint32_t>(Height / 2.0f)}, {0x112, std::bit_cast<std::uint32_t>(Height / 2.0f)},
        {0x113, std::bit_cast<std::uint32_t>(1.0f)}, {0x114, 0},
        {0xb4, 0}, {0xb5, std::bit_cast<std::uint32_t>(1.0f)},
        {0x2fe, 0}, {0x302, 0}, {0x306, 0}, {0x30a, 0},
        {0x318, static_cast<std::uint32_t>(color >> 8u)}, {0x390, static_cast<std::uint32_t>(color >> 40u)},
    };
    Append(commands, 0x79, {0x242, 4});
    Append(commands, 0x79, {0x24a, 0});
    for (const auto& [offset, value] : context) Append(commands, 0x69, {offset, value});
    Append(commands, 0x76, {0xc8, static_cast<std::uint32_t>(vertex >> 8u)});
    Append(commands, 0x76, {0xc9, static_cast<std::uint32_t>(static_cast<std::uint64_t>(vertex) >> 40u)});
    Append(commands, 0x76, {0x8b, 4u << 1u});
    Append(commands, 0x76, {0x00b, 2u << 1u});
}

[[nodiscard]] bool negates(std::uint32_t draw, std::uint32_t round) { return round % 3u == 0u ? false : (draw / (round % 3u == 1u ? 5u : 1u)) % 3u == 1u; }
[[nodiscard]] float valueOf(std::uint32_t draw, std::uint32_t round) { return static_cast<float>(1u + draw + 1000u * round); }

void AppendDraw(std::vector<std::uint32_t>& commands, std::uint32_t draw, std::uint32_t round, std::uint64_t constants) {
    const auto pixel = reinterpret_cast<std::uintptr_t>(negates(draw, round) ? NegatedPixelCode.data() : PlainPixelCode.data());
    const float x = static_cast<float>((draw % Columns) * Cell) * 2.0f / static_cast<float>(Width) - 1.0f;
    const float y = static_cast<float>((draw / Columns) * Cell) * 2.0f / static_cast<float>(Height) - 1.0f;
    const float size = static_cast<float>(Cell) * 2.0f / static_cast<float>(Width);
    const std::array<std::uint32_t, 4> place{std::bit_cast<std::uint32_t>(x), std::bit_cast<std::uint32_t>(y), std::bit_cast<std::uint32_t>(size), std::bit_cast<std::uint32_t>(size)};
    for (std::uint32_t word = 0; word < place.size(); ++word) Append(commands, 0x76, {0x8cu + word, place[word]});
    Append(commands, 0x76, {0x008, static_cast<std::uint32_t>(pixel >> 8u), static_cast<std::uint32_t>(static_cast<std::uint64_t>(pixel) >> 40u)});
    Append(commands, 0x76, {0x00c, static_cast<std::uint32_t>(constants), static_cast<std::uint32_t>(constants >> 32u)});
    Append(commands, 0x2d, {6, 2});
}

void WriteBackTargets(AgcDriver::VulkanDevice& device) {
    {
        std::lock_guard gpu(AgcDriver::GuestMemory::GpuMutex());
        device.SubmitRecorded(true);
    }
    AgcDriverWaitIdle_nid_postfix();
    device.WaitIdle();
    {
        std::lock_guard record(Loop::RecordMutex());
        const auto& context = device.graphicsContextRef();
        Require(context.recorder != nullptr, "unified draw runs: the device has no recorder");
        Record::DeviceReplaced(context, *context.recorder);
    }
    device.WaitIdle();
}

[[nodiscard]] std::uint64_t Submit(const GuestBlock& block, std::uint32_t round) {
    for (std::uint32_t draw = 0; draw < Draws; ++draw) {
        const std::array<float, 4> words{valueOf(draw, round), 0.0f, 0.0f, 0.0f};
        std::memcpy(block.Data(ConstantsOffset + draw * ConstantsStride), words.data(), sizeof(words));
    }
    for (std::uint32_t word = 0; word < Width * Height; ++word) std::memcpy(block.Data(round * TargetStride + word * sizeof(float)), &Untouched, sizeof(float));
    std::vector<std::uint32_t> commands;
    AppendState(commands, block.Address(round * TargetStride));
    for (std::uint32_t draw = 0; draw < Draws; ++draw) AppendDraw(commands, draw, round, block.Address(ConstantsOffset + draw * ConstantsStride));
    const auto before = Loop::Counts();
    const auto followed = Record::FollowedDraws();
    const Packet packet{commands.data(), static_cast<std::uint32_t>(commands.size()), 0, {}};
    Require(sceAgcDriverSubmitDcb(&packet) == 0, "the submission failed");
    AgcDriverWaitIdle_nid_postfix();
    Require(Loop::WaitCaughtUp(std::chrono::seconds(20)), "the recorder did not catch up");
    const auto counts = Loop::Counts();
    Require(counts.draws - before.draws == Draws && counts.refused == before.refused, "recorded " + std::to_string(counts.draws - before.draws) + " of " + std::to_string(Draws) + " draws, refused " + std::to_string(counts.refused - before.refused));
    return Record::FollowedDraws() - followed;
}

void Check(const GuestBlock& block, std::uint32_t round) {
    std::vector<float> drawn(Width * Height);
    AgcDriver::GuestMemory::Read(block.Address(round * TargetStride), std::as_writable_bytes(std::span(drawn)), 4);
    std::size_t wrong = 0;
    std::string first;
    for (std::uint32_t row = 0; row < Height; ++row) {
        for (std::uint32_t column = 0; column < Width; ++column) {
            const auto draw = (row / Cell) * Columns + column / Cell;
            const auto expected = negates(draw, round) ? -valueOf(draw, round) : valueOf(draw, round);
            const auto value = drawn[row * Width + column];
            if (value == expected) continue;
            if (wrong++ == 0u) first = "(" + std::to_string(column) + ", " + std::to_string(row) + ") of draw " + std::to_string(draw) + " holds " + std::to_string(value) + ", not " + std::to_string(expected);
        }
    }
    Require(wrong == 0u, "round " + std::to_string(round) + ": " + std::to_string(wrong) + " wrong pixels, first " + first);
}

}

int main() {
    try {
        Registered(CellVertexHeader, CellVertexCode.data(), sizeof(CellVertexCode), 2);
        Registered(PlainPixelHeader, PlainPixelCode.data(), sizeof(PlainPixelCode), 1);
        Registered(NegatedPixelHeader, NegatedPixelCode.data(), sizeof(NegatedPixelCode), 1);
        static const GuestBlock block(0x100000);
        std::array<std::uint64_t, Rounds> behind{};
        for (std::uint32_t round = 0; round < Rounds; ++round) behind[round] = Submit(block, round);
        const auto device = AgcDriver::Unified::Resolve::AttachedDevice();
        Require(device != nullptr, "no attached Unified device");
        WriteBackTargets(*device);
        std::uint64_t followed = 0;
        for (std::uint32_t round = 0; round < Rounds; ++round) {
            Check(block, round);
            std::printf("round %u: every pixel right, %llu of %u draws recorded in a block behind another\n", round, static_cast<unsigned long long>(behind[round]), Draws);
            followed += behind[round];
        }
        const auto left = Record::DrawsLeftToEncoder();
        const auto checks = EncodedDraws::Checked();
        AgcDriverShutdown_nid_postfix();
        const bool makesBlocks = AgcDriver::Unified::RecordAhead::OnBuilders();
        if (!makesBlocks) std::puts("too few processor threads for blocks, only the pixels are checked");
        if (makesBlocks && followed == 0u) {
            std::puts("no draw was recorded in a block behind another");
            return 1;
        }
        std::printf("%llu draws were left to the encoder thread, %llu compared, %llu differed\n", static_cast<unsigned long long>(left), static_cast<unsigned long long>(checks.compared), static_cast<unsigned long long>(checks.differed));
        const auto mode = EncodedDraws::Chosen();
        Require((left != 0u) == (makesBlocks && mode != EncodedDraws::Mode::Off), "the encoder thread got the wrong share of the draws");
        Require(checks.differed == 0u && (mode != EncodedDraws::Mode::Compare || checks.compared == left), "draws written by the encoder thread differ from the usual way");
        std::puts("unified draw run tests passed");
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
