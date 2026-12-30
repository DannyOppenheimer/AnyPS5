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
#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <iostream>
#include <memory>
#include <mutex>
#include <span>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#if defined(ANYPS5_UNIFIED)

namespace {

using AgcDriver::Graphics::Require;
namespace Loop = AgcDriver::Unified::Loop;
namespace Record = AgcDriver::Unified::Record;

constexpr std::uint32_t Width = 64;
constexpr std::uint32_t Height = 64;
constexpr std::uint32_t Cell = 4;
constexpr std::uint32_t Columns = Width / Cell;
constexpr std::uint32_t Draws = Columns * (Height / Cell);
constexpr std::uint32_t Programs = 96;
constexpr std::uint32_t Textures = 48;
constexpr std::uint32_t Sets = 3;
constexpr std::uint32_t Passes = 2;
constexpr std::uint32_t Submissions = 24;
constexpr std::uint32_t Rounds = Passes * Submissions;
constexpr std::size_t TargetStride = 0x10000;
constexpr std::size_t PassStride = 0x70000;
constexpr std::size_t IndicesOffset = 0x10000;
constexpr std::size_t TableOffset = 0x18000;
constexpr std::uint32_t TableRecords = 64;
constexpr std::uint32_t RecordBytes = 32;
constexpr std::size_t TexturesOffset = 0x20000;
constexpr std::size_t TextureStride = 0x1000;
constexpr std::size_t TextureRow = 0x100;
constexpr std::size_t ConstantsStride = 0x100;
struct SharedConstants {
    std::size_t offset = 0;
    std::uint32_t bytes = 0;
};
constexpr std::array<SharedConstants, 3> Shared{SharedConstants{0x50000, 0x1400}, SharedConstants{0x52000, 0x5000}, SharedConstants{0x58000, 0x12000}};
constexpr std::uint32_t SharedWords = 256;
constexpr std::uint32_t SharedRun = 5;
constexpr std::uint32_t SharedWord = 24;
constexpr std::size_t IndexStride = 0x10;
constexpr std::size_t DataOffset = Rounds * TargetStride;
constexpr std::size_t DumpOffset = DataOffset + Sets * Passes * PassStride;
constexpr std::size_t BlockBytes = DumpOffset + 0x10000;
constexpr std::uint32_t UserData = 30;
constexpr std::uint32_t StampEvery = 16;
constexpr std::uint32_t Stamps = Draws / StampEvery;
constexpr std::uint32_t InterruptEvery = 24;
constexpr float Untouched = -9999.0f;

alignas(256) constexpr std::array<std::uint32_t, 17> CellVertexCode{
    0x7e0002b2u, 0x7e0202acu, 0x2c000105u, 0x2c020305u, 0x36000081u, 0x36020281u, 0x7e000d00u, 0x7e020d01u,
    0x1000000au, 0x06000008u, 0x1002020bu, 0x06020209u, 0x7e0602f2u, 0x10060625u, 0xf80008cfu, 0x03030100u, 0xbf810000u,
};
alignas(256) std::array<std::array<std::uint32_t, 64>, Programs> PixelCodes{};
alignas(64) std::atomic<std::uint32_t> Finished{0};
alignas(64) std::array<std::array<std::uint64_t, Stamps>, Rounds> Clocks{};

struct Header {
    Shader shader{};
    ShaderUserData userData{};
    std::array<ShaderRegister, 4> registers{};
};

alignas(8) Header CellVertexHeader{};
std::array<Header, Programs> PixelHeaders{};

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

[[nodiscard]] bool isTextured(std::uint32_t program) { return program % 2u == 1u; }
[[nodiscard]] bool picksTexture(std::uint32_t program) { return program % 4u == 3u; }
[[nodiscard]] float factorOf(std::uint32_t program) { return static_cast<float>(1u + program) * (program % 4u < 2u ? 1.0f : -1.0f); }
[[nodiscard]] std::uint32_t targetCount() {
    static const std::uint32_t count = [] {
        const char* value = std::getenv("AGC_STORM_TARGETS");
        return value != nullptr ? std::clamp(static_cast<std::uint32_t>(std::strtoul(value, nullptr, 10)), Passes, Rounds) : Rounds;
    }();
    return count;
}
[[nodiscard]] std::uint32_t sceneOf(std::uint32_t round) { return targetCount() < Rounds ? round % (Sets * Passes) : round; }
[[nodiscard]] std::uint32_t programOf(std::uint32_t draw, std::uint32_t round) { return (draw * 7u + sceneOf(round) * 13u + (draw / Columns) * sceneOf(round)) % Programs; }
[[nodiscard]] std::uint32_t textureOf(std::uint32_t draw, std::uint32_t round) { return (draw + sceneOf(round)) % Textures; }
[[nodiscard]] std::uint32_t recordOf(std::uint32_t texture, std::uint32_t round) { return (texture * 5u + sceneOf(round) * 11u) % Textures; }
[[nodiscard]] float texelOf(std::uint32_t texture, std::uint32_t round) { return static_cast<float>(1u << ((texture + (texture % 4u == 0u ? round : sceneOf(round))) % 5u)); }
[[nodiscard]] float valueOf(std::uint32_t draw, std::uint32_t round) { return static_cast<float>(1u + draw + 300u * round); }
[[nodiscard]] float scaleOf(std::uint32_t draw, std::uint32_t round) { return (draw + round) % 5u == 0u ? 2.0f : 1.0f; }
[[nodiscard]] bool isIndexed(std::uint32_t draw, std::uint32_t round) { return (draw + round) % 3u != 0u; }
[[nodiscard]] std::size_t targetOf(std::uint32_t round) { return round % targetCount() * TargetStride; }
[[nodiscard]] std::size_t dataOf(std::uint32_t round) { return DataOffset + ((round / Passes) % Sets * Passes + round % Passes) * PassStride; }

[[nodiscard]] bool readsShared(std::uint32_t program) { return program % 4u == 2u; }
[[nodiscard]] std::uint32_t sharedOf(std::uint32_t draw, std::uint32_t round) { return (draw / SharedRun + round) % static_cast<std::uint32_t>(Shared.size()); }
[[nodiscard]] std::uint32_t sharedWordOf(std::uint32_t program) { return (0x1000u / 4u + program * 2u) % (Shared.front().bytes / 4u); }
[[nodiscard]] float sharedValueOf(std::uint32_t shared, std::uint32_t word, std::uint32_t round) { return static_cast<float>(1u << ((shared + word / 2u + round) % 4u)); }

[[nodiscard]] float expected(std::uint32_t draw, std::uint32_t round) {
    const auto program = programOf(draw, round);
    const auto value = valueOf(draw, round) * scaleOf(draw, round) * factorOf(program) * (readsShared(program) ? sharedValueOf(sharedOf(draw, round), sharedWordOf(program), round) : 1.0f);
    return isTextured(program) ? value * texelOf(textureOf(draw, round), round) : value;
}

void MakePrograms() {
    for (std::uint32_t program = 0; program < Programs; ++program) {
        std::vector<std::uint32_t> code{0xf4080100u, 0xfa000000u};
        if (picksTexture(program)) code.insert(code.end(), {0xf4080400u, 0xfa000040u, 0x8f148505u, 0xf42c0208u, 0x28000000u});
        else if (isTextured(program)) code.insert(code.end(), {0xf40c0200u, 0xfa000020u});
        if (readsShared(program)) code.insert(code.end(), {0xf420058cu, 0xfa000000u | sharedWordOf(program) * 4u});
        code.push_back(0xbf8cc07fu);
        if (isTextured(program)) code.insert(code.end(), {0x7e040280u, 0x7e060280u, 0xf0001108u, 0x00020402u, 0xbf8c3f70u});
        code.insert(code.end(), {0x7e000204u, 0x7e020205u});
        if (isTextured(program)) code.push_back(0x10000104u);
        if (readsShared(program)) code.push_back(0x10000016u);
        code.insert(code.end(), {0x1000001du, 0x100000ffu, std::bit_cast<std::uint32_t>(factorOf(program)), 0xf800180fu, 0x01010100u, 0xbf810000u});
        std::ranges::copy(code, PixelCodes[program].begin());
        Registered(PixelHeaders[program], PixelCodes[program].data(), code.size() * sizeof(std::uint32_t), 1);
    }
}

class GuestBlock {
public:
    GuestBlock() {
#if defined(_WIN32) || defined(__linux__)
        block = ViewedGuestBlock::Allocate(BlockBytes);
#endif
        Require(block != nullptr, "unified draw storm: cannot allocate a guest block");
        std::memset(block, 0, BlockBytes);
        GuestAllocations::Mutation().Add(block, BlockBytes, true, true, true);
    }
    ~GuestBlock() { GuestAllocations::Mutation().Remove(block); }
    GuestBlock(const GuestBlock&) = delete;
    GuestBlock& operator=(const GuestBlock&) = delete;

    [[nodiscard]] std::uint8_t* Data(std::size_t offset = 0) const { return block + offset; }
    [[nodiscard]] std::uint64_t Address(std::size_t offset = 0) const { return static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(block + offset)); }

private:
    std::uint8_t* block = nullptr;
};

[[nodiscard]] std::array<std::uint32_t, 8> imageOf(std::uint64_t texels) {
    return {static_cast<std::uint32_t>(texels >> 8u), static_cast<std::uint32_t>((texels >> 40u) & 0xffu) | (22u << 20u) | (3u << 30u), 3u << 14u, 0xfacu | (9u << 28u), 0u, 0u, 0u, 0u};
}

void Fill(const GuestBlock& block, std::uint32_t round) {
    const auto data = dataOf(round);
    const auto table = block.Address(data + TableOffset);
    const std::array<std::uint32_t, 4> heap{static_cast<std::uint32_t>(table), (static_cast<std::uint32_t>(table >> 32u) & 0xffffu) | (RecordBytes << 16u), TableRecords, 0x31016facu};
    for (std::uint32_t texture = 0; texture < Textures; ++texture) {
        const std::array<float, 4> texels{texelOf(texture, round), 7.0f, 7.0f, 7.0f};
        for (std::uint32_t row = 0; row < 4u; ++row) std::memcpy(block.Data(data + TexturesOffset + texture * TextureStride + row * TextureRow), texels.data(), sizeof(texels));
        const auto image = imageOf(block.Address(data + TexturesOffset + texture * TextureStride));
        std::memcpy(block.Data(data + TableOffset + recordOf(texture, round) * RecordBytes), image.data(), sizeof(image));
    }
    for (std::uint32_t draw = 0; draw < Draws; ++draw) {
        auto* const constants = block.Data(data + draw * ConstantsStride);
        const std::array<float, 4> words{valueOf(draw, round), std::bit_cast<float>(recordOf(textureOf(draw, round), round)), 0.0f, 0.0f};
        std::memcpy(constants, words.data(), sizeof(words));
        const auto texels = block.Address(data + TexturesOffset + textureOf(draw, round) * TextureStride);
        const auto image = imageOf(texels);
        std::memcpy(constants + 0x20, image.data(), sizeof(image));
        std::memcpy(constants + 0x40, heap.data(), sizeof(heap));
        const std::array<std::uint16_t, 6> indices = draw % 2u == 0u ? std::array<std::uint16_t, 6>{0, 1, 2, 3, 4, 5} : std::array<std::uint16_t, 6>{4, 5, 3, 1, 2, 0};
        std::memcpy(block.Data(data + IndicesOffset + draw * IndexStride), indices.data(), sizeof(indices));
    }
    for (std::uint32_t shared = 0; shared < Shared.size(); ++shared) {
        for (std::uint32_t word = 0x1000u / 4u; word < 0x1000u / 4u + SharedWords; ++word) {
            const auto value = sharedValueOf(shared, word, round);
            std::memcpy(block.Data(data + Shared[shared].offset + word * sizeof(float)), &value, sizeof(value));
        }
    }
    for (std::uint32_t word = 0; round < targetCount() && word < Width * Height; ++word) std::memcpy(block.Data(round * TargetStride + word * sizeof(float)), &Untouched, sizeof(float));
}

void AppendUserData(std::vector<std::uint32_t>& commands, const std::array<std::uint32_t, 1u + UserData>& words) {
    commands.push_back(0xc0000000u | (UserData << 16u) | (0x76u << 8u));
    commands.insert(commands.end(), words.begin(), words.end());
}

void AppendDraw(std::vector<std::uint32_t>& commands, const GuestBlock& block, std::uint32_t draw, std::uint32_t round) {
    const auto data = dataOf(round);
    const auto pixel = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(PixelCodes[programOf(draw, round)].data()));
    const auto constants = block.Address(data + draw * ConstantsStride);
    const float x = static_cast<float>((draw % Columns) * Cell) * 2.0f / static_cast<float>(Width) - 1.0f;
    const float y = static_cast<float>((draw / Columns) * Cell) * 2.0f / static_cast<float>(Height) - 1.0f;
    const float size = static_cast<float>(Cell) * 2.0f / static_cast<float>(Width);
    const std::array<std::uint32_t, 4> place{std::bit_cast<std::uint32_t>(x), std::bit_cast<std::uint32_t>(y), std::bit_cast<std::uint32_t>(size), std::bit_cast<std::uint32_t>(size)};
    std::array<std::uint32_t, 1u + UserData> data32{0x08cu, place[0], place[1], place[2], place[3]};
    for (std::uint32_t word = 4; word < UserData; ++word) data32[1u + word] = 0x40000000u + draw * 64u + word;
    data32[UserData] = std::bit_cast<std::uint32_t>(1.0f);
    AppendUserData(commands, data32);
    Append(commands, 0x76, {0x008, static_cast<std::uint32_t>(pixel >> 8u), static_cast<std::uint32_t>(pixel >> 40u)});
    data32 = {0x00cu, static_cast<std::uint32_t>(constants), static_cast<std::uint32_t>(constants >> 32u)};
    for (std::uint32_t word = 2; word < UserData; ++word) data32[1u + word] = 0x3f800000u + draw * 64u + word;
    if (readsShared(programOf(draw, round))) {
        const auto& shared = Shared[sharedOf(draw, round)];
        const auto address = block.Address(data + shared.offset);
        const std::array<std::uint32_t, 4> buffer{static_cast<std::uint32_t>(address), static_cast<std::uint32_t>(address >> 32u) & 0xffffu, shared.bytes, 0x31016facu};
        std::ranges::copy(buffer, data32.begin() + 1u + SharedWord);
    }
    data32[UserData] = std::bit_cast<std::uint32_t>(scaleOf(draw, round));
    AppendUserData(commands, data32);
    if (!isIndexed(draw, round)) {
        Append(commands, 0x2d, {6, 2});
        return;
    }
    const auto indices = block.Address(data + IndicesOffset + draw * IndexStride);
    Append(commands, 0x27, {6, static_cast<std::uint32_t>(indices), static_cast<std::uint32_t>(indices >> 32u), 6, 0});
}

void AppendDump(std::vector<std::uint32_t>& commands, std::uint64_t address) {
    Append(commands, 0x46, {0x138u, (0xffu << 11u) | (2u << 9u), 0u});
    Append(commands, 0x46, {0x139u, static_cast<std::uint32_t>(address), static_cast<std::uint32_t>(address >> 32u)});
}

void AppendProfile(std::vector<std::uint32_t>& commands, std::uint32_t draw, std::uint32_t round) {
    if (draw % StampEvery == StampEvery - 1u) {
        const auto clock = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(&Clocks[round][draw / StampEvery]));
        Append(commands, 0x49, {0x528u, 0x60010000u, static_cast<std::uint32_t>(clock), static_cast<std::uint32_t>(clock >> 32u), 0u, 0u, 0u});
    }
    if (draw % InterruptEvery == 0u) Append(commands, 0x49, {0x06000514u, 0x01010000u, 0u, 0u, 0u, 0u, 0xabcdu});
}

void CheckClocks(std::uint32_t submission) {
    std::uint64_t before = 0;
    for (std::uint32_t round = submission * Passes; round < (submission + 1u) * Passes; ++round) {
        for (std::uint32_t stamp = 0; stamp < Stamps; ++stamp) {
            const auto clock = std::atomic_ref(Clocks[round][stamp]).load(std::memory_order_acquire);
            Require(clock != 0u && clock >= before, "round " + std::to_string(round) + ": clock stamp " + std::to_string(stamp) + " holds " + std::to_string(clock) + " after " + std::to_string(before));
            before = clock;
        }
    }
}

void AwaitFinished(std::uint32_t submission) {
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    while (Finished.load(std::memory_order_acquire) < submission) {
        Require(std::chrono::steady_clock::now() < until, "submission " + std::to_string(submission) + " did not finish");
        std::this_thread::yield();
    }
}

void Submit(const GuestBlock& block, std::uint32_t submission, std::uint32_t stamp, std::vector<std::uint32_t>& commands) {
    commands.clear();
    const bool isCounting = std::getenv("AGC_STORM_NO_SAMPLES") == nullptr;
    for (std::uint32_t pass = 0; pass < Passes; ++pass) {
        const auto round = submission * Passes + pass;
        Fill(block, round);
        AppendState(commands, block.Address(targetOf(round)));
        Append(commands, 0x76, {0x8b, UserData << 1u});
        Append(commands, 0x76, {0x00b, UserData << 1u});
        Append(commands, 0x2a, {0});
        if (isCounting) AppendDump(commands, block.Address(DumpOffset + round * 0x100u));
        for (auto& clock : Clocks[round]) std::atomic_ref(clock).store(0u, std::memory_order_relaxed);
        for (std::uint32_t draw = 0; draw < Draws; ++draw) {
            AppendDraw(commands, block, draw, round);
            if (std::getenv("AGC_STORM_PLAIN") == nullptr) AppendProfile(commands, draw, round);
        }
        if (isCounting) AppendDump(commands, block.Address(DumpOffset + round * 0x100u + 8u));
    }
    const auto label = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(&Finished));
    Append(commands, 0x49, {0x06200504u, 0x20000000u, static_cast<std::uint32_t>(label), static_cast<std::uint32_t>(label >> 32u), stamp, 0u, 0u});
    const Packet packet{commands.data(), static_cast<std::uint32_t>(commands.size()), 0, {}};
    Require(sceAgcDriverSubmitDcb(&packet) == 0, "the submission failed");
}

[[nodiscard]] std::size_t Check(const GuestBlock& block, std::uint32_t lap, std::uint32_t round) {
    std::vector<float> drawn(Width * Height);
    AgcDriver::GuestMemory::Read(block.Address(targetOf(round)), std::as_writable_bytes(std::span(drawn)), 4);
    std::size_t wrong = 0;
    for (std::uint32_t row = 0; row < Height; ++row) {
        for (std::uint32_t column = 0; column < Width; ++column) {
            const auto draw = (row / Cell) * Columns + column / Cell;
            const auto value = drawn[row * Width + column];
            if (value == expected(draw, round)) continue;
            if (wrong++ < 64u && column % Cell == 0u && row % Cell == 0u) std::printf("lap %u, round %u: draw %u (program %u, texture %u, %s) holds %f, not %f; the factor is %f\n", lap, round, draw, programOf(draw, round), textureOf(draw, round), picksTexture(programOf(draw, round)) ? "picked" : isIndexed(draw, round) ? "indexed" : "plain", static_cast<double>(value), static_cast<double>(expected(draw, round)), static_cast<double>(value / expected(draw, round) * factorOf(programOf(draw, round))));
        }
    }
    return wrong;
}

class Writer {
public:
    explicit Writer(const GuestBlock& block) : thread([this, &block] { run(block); }) {}
    ~Writer() {
        stops.store(true, std::memory_order_relaxed);
        thread.join();
    }

private:
    void run(const GuestBlock& block) {
        std::uint32_t seed = 0x9e3779b9u;
        while (!stops.load(std::memory_order_relaxed)) {
            seed = seed * 1664525u + 1013904223u;
            const auto data = DataOffset + (seed >> 8u) % (Sets * Passes) * PassStride;
            const auto what = (seed >> 16u) % 12u;
            const auto draw = (seed >> 20u) % Draws;
            auto* const at = what > 8u ? block.Data(data + Shared[what - 9u].offset + draw * sizeof(std::uint32_t)) : what == 8u ? block.Data(data + TableOffset + (Textures + draw % (TableRecords - Textures)) * RecordBytes) : what < 5u ? block.Data(data + draw * ConstantsStride + 0xc0u) : what < 7u ? block.Data(data + IndicesOffset + draw * IndexStride + 12u) : block.Data(data + TexturesOffset + draw % Textures * TextureStride + draw % 4u * TextureRow + 0x40u);
            *reinterpret_cast<volatile std::uint32_t*>(at) = seed;
            for (int spin = 0; spin < 40; ++spin) std::atomic_signal_fence(std::memory_order_seq_cst);
        }
    }

    std::atomic<bool> stops{false};
    std::thread thread;
};

[[nodiscard]] std::uint32_t lapCount() {
    const char* value = std::getenv("AGC_STORM_LAPS");
    return value != nullptr ? static_cast<std::uint32_t>(std::strtoul(value, nullptr, 10)) : 4u;
}

}

int main() {
    try {
        Registered(CellVertexHeader, CellVertexCode.data(), sizeof(CellVertexCode), 2);
        MakePrograms();
        std::vector<std::vector<std::uint32_t>> commands(Submissions);
        std::uint32_t stamp = 0;
        std::size_t wrong = 0;
        const auto laps = lapCount();
        for (std::uint32_t lap = 0; lap < laps; ++lap) {
            const GuestBlock block;
            {
                std::unique_ptr<Writer> writer;
                if (std::getenv("AGC_STORM_QUIET") == nullptr) writer = std::make_unique<Writer>(block);
                for (std::uint32_t submission = 0; submission < Submissions; ++submission) {
                    if (stamp >= Sets) AwaitFinished(stamp - Sets + 1u);
                    if (submission >= Sets && std::getenv("AGC_STORM_PLAIN") == nullptr) CheckClocks(submission - Sets);
                    Submit(block, submission, ++stamp, commands[submission]);
                }
                AwaitFinished(stamp);
            }
            Require(Loop::WaitCaughtUp(std::chrono::seconds(20)), "the recorder did not catch up");
            const auto device = AgcDriver::Unified::Resolve::AttachedDevice();
            Require(device != nullptr, "no attached Unified device");
            WriteBackTargets(*device);
            for (std::uint32_t round = Rounds - targetCount(); round < Rounds; ++round) wrong += Check(block, lap, round);
            if (wrong != 0u) break;
        }
        const auto report = Record::RecordLine();
        if (std::getenv("AGC_STORM_REPORT") != nullptr) std::fprintf(stderr, "%s\n", report.c_str());
        const auto followed = Record::FollowedDraws();
        const auto picked = AgcDriver::Unified::Resolve::PickedTableCount();
        const auto counts = Loop::Counts();
        const auto unplaced = AgcDriver::Unified::EncodedDraws::Checked().unplaced;
        AgcDriverShutdown_nid_postfix();
        std::printf("%u laps, %llu draws, %llu refused, %llu in a block behind another, %zu maps of picked pictures, %llu inputs or constants without a place, %zu wrong pixels\n", laps, static_cast<unsigned long long>(counts.draws), static_cast<unsigned long long>(counts.refused), static_cast<unsigned long long>(followed), picked, static_cast<unsigned long long>(unplaced), wrong);
        const bool makesBlocks = AgcDriver::Unified::RecordAhead::OnBuilders();
        if (!makesBlocks) std::puts("too few processor threads for blocks, only the pixels are checked");
        if (wrong != 0u || unplaced != 0u || picked == 0u || (makesBlocks && std::getenv("AGC_EXPECTS_BLOCKS") != nullptr && followed < counts.draws / 2u)) return 1;
        std::puts("unified draw storm tests passed");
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
