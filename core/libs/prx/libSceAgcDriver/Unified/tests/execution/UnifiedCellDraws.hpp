#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_TESTS_EXECUTION_UNIFIEDCELLDRAWS_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_TESTS_EXECUTION_UNIFIEDCELLDRAWS_HPP

#include "prx/libSceAgcDriver/Execution/include/Driver.hpp"
#include "prx/libSceAgcDriver/Execution/include/Driver/Driver.hpp"
#include "prx/libSceAgcDriver/Execution/include/GuestMemory.hpp"
#include "prx/libSceAgcDriver/Execution/include/VulkanDevice.hpp"
#include "prx/libSceAgcDriver/Submit/include/Dcb.hpp"
#include "prx/libSceAgcDriver/Unified/include/DrawRecorder.hpp"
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

namespace UnifiedCells {

using AgcDriver::Graphics::Require;
namespace Loop = AgcDriver::Unified::Loop;
namespace Record = AgcDriver::Unified::Record;

inline constexpr std::uint32_t Width = 64;
inline constexpr std::uint32_t Height = 64;
inline constexpr std::uint32_t Cell = 4;
inline constexpr std::uint32_t Columns = Width / Cell;
inline constexpr std::uint32_t Pairs = Columns * (Height / Cell) / 2u;
inline constexpr std::size_t PlaneStride = 0x10000;
inline constexpr std::size_t ConstantsStride = 0x100;
inline constexpr std::size_t TexelOffset = 0x40;
inline constexpr float Untouched = -9999.0f;
inline constexpr std::uint32_t DepthTiling = 24;

alignas(256) inline constexpr std::array<std::uint32_t, 16> CellVertexCode{
    0x7e0002b2u, 0x7e0202acu, 0x2c000105u, 0x2c020305u, 0x36000081u, 0x36020281u, 0x7e000d00u, 0x7e020d01u,
    0x1000000au, 0x06000008u, 0x1002020bu, 0x06020209u, 0x7e0602f2u, 0xf80008cfu, 0x03030100u, 0xbf810000u,
};
alignas(256) inline constexpr std::array<std::uint32_t, 9> PlainPixelCode{0xf4080100u, 0xfa000000u, 0xbf8cc07fu, 0x7e000204u, 0x7e020205u, 0xf800180fu, 0x01010100u, 0xbf810000u, 0xbf810000u};
alignas(256) inline constexpr std::array<std::uint32_t, 14> TexelPixelCode{
    0xf4080100u, 0xfa000000u, 0xf40c0200u, 0xfa000010u, 0xbf8cc07fu, 0x7e000204u, 0x7e020205u,
    0xf0001108u, 0x00020200u, 0x7e060280u, 0xbf8c3f70u, 0xf800180fu, 0x03030302u, 0xbf810000u,
};

class GuestBlock {
public:
    explicit GuestBlock(std::size_t bytes) {
#if defined(_WIN32) || defined(__linux__)
        block = ViewedGuestBlock::Allocate(bytes);
#endif
        Require(block != nullptr, "unified cell draws: cannot allocate a guest block");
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

alignas(8) inline Header CellVertexHeader{};
alignas(8) inline Header PlainPixelHeader{};
alignas(8) inline Header TexelPixelHeader{};

inline void Registered(Header& header, const std::uint32_t* code, std::size_t bytes, std::uint8_t type) {
    header.shader.file_header = 0x34333231u;
    header.shader.version = 0x18u;
    header.shader.header_size = sizeof(Header);
    header.shader.shader_size = static_cast<std::uint32_t>(bytes);
    header.shader.code = code;
    header.shader.type = type;
    header.shader.user_data = &header.userData;
    AgcDriverRegisterShader_nid_postfix(&header.shader);
}

inline void Append(std::vector<std::uint32_t>& commands, std::uint32_t opcode, std::initializer_list<std::uint32_t> payload) {
    commands.push_back(0xc0000000u | (static_cast<std::uint32_t>(payload.size() - 1) << 16u) | (opcode << 8u));
    commands.insert(commands.end(), payload);
}

[[nodiscard]] inline std::uint32_t bitsOf(float value) { return std::bit_cast<std::uint32_t>(value); }

inline void RegisterPrograms() {
    Registered(CellVertexHeader, CellVertexCode.data(), sizeof(CellVertexCode), 2);
    Registered(PlainPixelHeader, PlainPixelCode.data(), sizeof(PlainPixelCode), 1);
    Registered(TexelPixelHeader, TexelPixelCode.data(), sizeof(TexelPixelCode), 1);
}

inline void AppendColor(std::vector<std::uint32_t>& commands, std::uint64_t color) {
    Append(commands, 0x69, {0x318, static_cast<std::uint32_t>(color >> 8u)});
    Append(commands, 0x69, {0x390, static_cast<std::uint32_t>(color >> 40u)});
}

inline void AppendState(std::vector<std::uint32_t>& commands, std::uint64_t color, std::uint64_t depth = 0u) {
    const auto vertex = reinterpret_cast<std::uintptr_t>(CellVertexCode.data());
    const std::vector<std::pair<std::uint32_t, std::uint32_t>> context{
        {0x2d5, 0x2000},
        {0x1b3, 2}, {0x1b4, 2}, {0x1b6, 0}, {0x207, 0}, {0x203, 0},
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
        {0x10f, bitsOf(Width / 2.0f)}, {0x110, bitsOf(Width / 2.0f)}, {0x111, bitsOf(Height / 2.0f)}, {0x112, bitsOf(Height / 2.0f)}, {0x113, 0},
        {0xb4, 0}, {0xb5, bitsOf(1.0f)},
        {0x2fe, 0}, {0x302, 0}, {0x306, 0}, {0x30a, 0},
        {0x000, 0}, {0x002, 0}, {0x007, ((Height - 1u) << 16u) | (Width - 1u)}, {0x008, 0}, {0x009, bitsOf(1.0f)}, {0x00a, 0}, {0x00b, 0}, {0x010, depth == 0u ? 0u : 3u | (DepthTiling << 4u)}, {0x011, 0},
        {0x012, static_cast<std::uint32_t>(depth >> 8u)}, {0x014, static_cast<std::uint32_t>(depth >> 8u)},
        {0x01a, static_cast<std::uint32_t>(depth >> 40u)}, {0x01c, static_cast<std::uint32_t>(depth >> 40u)},
    };
    Append(commands, 0x79, {0x242, 4});
    Append(commands, 0x79, {0x24a, 0});
    for (const auto& [offset, value] : context) Append(commands, 0x69, {offset, value});
    AppendColor(commands, color);
    Append(commands, 0x76, {0xc8, static_cast<std::uint32_t>(vertex >> 8u)});
    Append(commands, 0x76, {0xc9, static_cast<std::uint32_t>(static_cast<std::uint64_t>(vertex) >> 40u)});
    Append(commands, 0x76, {0x8b, 4u << 1u});
    Append(commands, 0x76, {0x00b, 2u << 1u});
}

inline void AppendQuad(std::vector<std::uint32_t>& commands, std::uint32_t cell, const std::uint32_t* pixelCode, std::uint32_t depthControl, float depth, std::uint64_t constants) {
    const auto pixel = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(pixelCode));
    const float x = static_cast<float>((cell % Columns) * Cell) * 2.0f / static_cast<float>(Width) - 1.0f;
    const float y = static_cast<float>((cell / Columns) * Cell) * 2.0f / static_cast<float>(Height) - 1.0f;
    const float size = static_cast<float>(Cell) * 2.0f / static_cast<float>(Width);
    const std::array<std::uint32_t, 4> place{bitsOf(x), bitsOf(y), bitsOf(size), bitsOf(size)};
    Append(commands, 0x69, {0x200, depthControl});
    Append(commands, 0x69, {0x114, bitsOf(depth)});
    for (std::uint32_t word = 0; word < place.size(); ++word) Append(commands, 0x76, {0x8cu + word, place[word]});
    Append(commands, 0x76, {0x008, static_cast<std::uint32_t>(pixel >> 8u), static_cast<std::uint32_t>(pixel >> 40u)});
    Append(commands, 0x76, {0x00c, static_cast<std::uint32_t>(constants), static_cast<std::uint32_t>(constants >> 32u)});
    Append(commands, 0x2d, {6, 2});
}

inline void AppendQuad(std::vector<std::uint32_t>& commands, std::uint32_t cell, bool readsTexel, std::uint32_t depthControl, float depth, std::uint64_t constants) {
    AppendQuad(commands, cell, readsTexel ? TexelPixelCode.data() : PlainPixelCode.data(), depthControl, depth, constants);
}

inline void AppendWait(std::vector<std::uint32_t>& commands) {
    Append(commands, 0x46, {0x410u});
    Append(commands, 0x58, {0x02007fc0u, 0u, 0u, 0u, 0u, 10u, 0x200u});
}

inline void AppendLabel(std::vector<std::uint32_t>& commands, std::uint64_t address, std::uint32_t value) {
    Append(commands, 0x37, {0x04100500u, static_cast<std::uint32_t>(address), static_cast<std::uint32_t>(address >> 32u), value});
}

inline void WriteTexelConstants(const GuestBlock& block, std::size_t constants, std::uint64_t image, std::uint32_t tiling, std::uint32_t cell) {
    const std::array<std::uint32_t, 4> texel{(cell % Columns) * Cell + 1u, (cell / Columns) * Cell + 2u, 0u, 0u};
    const std::array<std::uint32_t, 8> words{static_cast<std::uint32_t>(image >> 8u), static_cast<std::uint32_t>((image >> 40u) & 0xffu) | (22u << 20u) | (3u << 30u), 15u | ((Height - 1u) << 14u), 0xfacu | (tiling << 20u) | (9u << 28u), 0u, 0u, 0u, 0u};
    std::memcpy(block.Data(constants + TexelOffset), texel.data(), sizeof(texel));
    std::memcpy(block.Data(constants + TexelOffset + 0x10), words.data(), sizeof(words));
}

inline void FillPlane(const GuestBlock& block, std::size_t plane, float value) {
    for (std::size_t at = 0; at < PlaneStride; at += sizeof(float)) std::memcpy(block.Data(plane + at), &value, sizeof(float));
}

struct Taken {
    std::uint64_t passes = 0;
    std::uint64_t started = 0;
    std::uint64_t takenUp = 0;
};

[[nodiscard]] inline Taken SubmitDraws(std::vector<std::uint32_t>& commands, std::uint32_t draws) {
    const auto before = Loop::Counts();
    const auto passes = Record::PassesBegun();
    const auto started = Record::PassesStarted();
    const auto takenUp = Record::PassesTakenUp();
    const Packet packet{commands.data(), static_cast<std::uint32_t>(commands.size()), 0, {}};
    Require(sceAgcDriverSubmitDcb(&packet) == 0, "the submission failed");
    AgcDriverWaitIdle_nid_postfix();
    Require(Loop::WaitCaughtUp(std::chrono::seconds(20)), "the recorder did not catch up");
    const auto counts = Loop::Counts();
    Require(counts.draws - before.draws == draws && counts.refused == before.refused, "recorded " + std::to_string(counts.draws - before.draws) + " of " + std::to_string(draws) + " draws, refused " + std::to_string(counts.refused - before.refused));
    return {Record::PassesBegun() - passes, Record::PassesStarted() - started, Record::PassesTakenUp() - takenUp};
}

inline void WriteBackTargets(AgcDriver::VulkanDevice& device) {
    {
        std::lock_guard gpu(AgcDriver::GuestMemory::GpuMutex());
        device.SubmitRecorded(true);
    }
    AgcDriverWaitIdle_nid_postfix();
    device.WaitIdle();
    {
        std::lock_guard record(Loop::RecordMutex());
        const auto& context = device.graphicsContextRef();
        Require(context.recorder != nullptr, "unified cell draws: the device has no recorder");
        Record::DeviceReplaced(context, *context.recorder);
    }
    device.WaitIdle();
}

}

#endif

#endif
