#ifndef CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_TESTS_EXECUTION_UNIFIEDCOMPUTEJOBS_HPP
#define CORE_LIBS_PRX_LIBSCEAGCDRIVER_UNIFIED_TESTS_EXECUTION_UNIFIEDCOMPUTEJOBS_HPP

#include "prx/libSceAgcDriver/Submit/include/Dcb.hpp"
#include "prx/libc/include/GuestAllocations.hpp"
#include "../ViewedGuestBlock.hpp"
#include "prx/libSceAgcDriver/tests/execution/VulkanTestDevice.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <span>
#include <string>
#include <thread>
#include <vector>

#if defined(ANYPS5_UNIFIED)

namespace ComputeJobs {

using AgcDriver::Graphics::Require;

struct Header {
    Shader shader{};
    ShaderUserData userData{};
    std::array<ShaderRegister, 4> registers{};
};

inline std::uint32_t Low(std::uint64_t address) { return static_cast<std::uint32_t>(address); }
inline std::uint32_t High(std::uint64_t address) { return static_cast<std::uint32_t>(address >> 32u); }

template <typename TPointed>
[[nodiscard]] std::uint64_t AddressOf(const TPointed* pointer) { return static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(pointer)); }

inline void Append(std::vector<std::uint32_t>& commands, std::uint32_t opcode, std::initializer_list<std::uint32_t> payload) {
    commands.push_back(0xc0000000u | (static_cast<std::uint32_t>(payload.size() - 1) << 16u) | (opcode << 8u));
    commands.insert(commands.end(), payload);
}

inline void RegisterProgram(Header& header, std::span<const std::uint32_t> code, const std::uint32_t* place) {
    header.shader.file_header = 0x34333231u;
    header.shader.version = 0x18u;
    header.shader.header_size = sizeof(Header);
    header.shader.shader_size = static_cast<std::uint32_t>(code.size_bytes());
    header.shader.code = place;
    header.shader.type = 0;
    header.shader.user_data = &header.userData;
    AgcDriverRegisterShader_nid_postfix(&header.shader);
}

class GuestBlock {
public:
    explicit GuestBlock(std::size_t bytes) {
#if defined(_WIN32) || defined(__linux__)
        block = ViewedGuestBlock::Allocate(bytes);
#endif
        Require(block != nullptr, "compute jobs: cannot allocate a guest block");
        std::memset(block, 0, bytes);
        GuestAllocations::Mutation().Add(block, bytes, true, true, true);
    }
    ~GuestBlock() { GuestAllocations::Mutation().Remove(block); }
    GuestBlock(const GuestBlock&) = delete;
    GuestBlock& operator=(const GuestBlock&) = delete;

    [[nodiscard]] std::uint8_t* Data(std::size_t offset = 0) const { return block + offset; }
    [[nodiscard]] std::uint64_t Address(std::size_t offset = 0) const { return AddressOf(block + offset); }

private:
    std::uint8_t* block = nullptr;
};

[[nodiscard]] inline std::array<std::uint32_t, 4> DescriptorOf(std::uint64_t address, std::uint32_t bytes) { return {Low(address), High(address) & 0xffffu, bytes, 0x31016facu}; }

inline void AppendProgram(std::vector<std::uint32_t>& commands, std::uint64_t code, std::uint32_t threads, std::span<const std::uint32_t> user) {
    Append(commands, 0x76, {0x20c, static_cast<std::uint32_t>(code >> 8u)});
    Append(commands, 0x76, {0x20d, static_cast<std::uint32_t>(code >> 40u) & 0xffu});
    Append(commands, 0x76, {0x207, threads});
    Append(commands, 0x76, {0x213, 16u << 1u});
    for (std::uint32_t word = 0; word < user.size(); ++word) Append(commands, 0x76, {0x240 + word, user[word]});
}

inline void AppendFlatGroups(std::vector<std::uint32_t>& commands) {
    Append(commands, 0x76, {0x208, 1u});
    Append(commands, 0x76, {0x209, 1u});
}

inline void AppendDispatch(std::vector<std::uint32_t>& commands) { Append(commands, 0x15, {1u, 1u, 1u, 0x41u}); }

inline void AppendBarrier(std::vector<std::uint32_t>& commands) { Append(commands, 0x58, {0x02007fc0u, 0u, 0u, 0u, 0u, 10u, 0x200u}); }

inline void Submit(std::vector<std::uint32_t>& commands, const std::atomic<std::uint32_t>& finished, std::uint32_t stamp) {
    const auto label = AddressOf(&finished);
    Append(commands, 0x49, {0x06200504u, 0x20000000u, Low(label), High(label), stamp, 0u, 0u});
    const Packet packet{commands.data(), static_cast<std::uint32_t>(commands.size()), 0, {}};
    Require(sceAgcDriverSubmitDcb(&packet) == 0, "the submission failed");
}

inline void AwaitFinished(const std::atomic<std::uint32_t>& finished, std::uint32_t stamp) {
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    while (finished.load(std::memory_order_acquire) < stamp) {
        Require(std::chrono::steady_clock::now() < until, "submission " + std::to_string(stamp) + " did not finish");
        std::this_thread::yield();
    }
}

}

#endif

#endif
