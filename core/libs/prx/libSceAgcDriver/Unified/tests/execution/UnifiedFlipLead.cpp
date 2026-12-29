#include "prx/libSceAgcDriver/Execution/include/Driver.hpp"
#include "prx/libSceAgcDriver/Execution/include/VideoOutput.hpp"
#include "prx/libSceAgcDriver/Submit/include/Dcb.hpp"
#include "prx/libSceAgcDriver/Unified/include/RecordQueue.hpp"
#include "prx/libSceAgcDriver/tests/execution/VulkanTestDevice.hpp"
#include "prx/libc/include/GuestAllocations.hpp"
#include "../ViewedGuestBlock.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <exception>
#include <initializer_list>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#if defined(ANYPS5_UNIFIED)

namespace {

using AgcDriver::Graphics::Require;
using Clock = std::chrono::steady_clock;

constexpr std::uint32_t Port = 7;
constexpr std::uint32_t Threads = 64;
constexpr std::uint32_t Groups = 512;
constexpr std::uint32_t MostRepeats = 4000;
constexpr std::size_t BlockBytes = 0x10000;
constexpr std::size_t OutputOffset = 0x4000;
constexpr double WantedMilliseconds = 120.0;
constexpr double LeastMilliseconds = 30.0;
constexpr auto LandingTime = std::chrono::milliseconds(5);

alignas(256) std::array<std::uint32_t, 64> Code{};
alignas(64) std::atomic<std::uint32_t> Fence{0};

struct Header {
    Shader shader{};
    ShaderUserData userData{};
    std::array<ShaderRegister, 4> registers{};
};
Header ProgramHeader{};

class Request final : public AgcDriver::IFlipRequest {
public:
    explicit Request(std::shared_ptr<std::atomic<int>> ready) : ready(std::move(ready)) {}
    void GpuReady(const std::shared_ptr<AgcDriver::FrameTiming>&) override { ready->fetch_add(1); }
    void Fail(std::exception_ptr) noexcept override {}

private:
    std::shared_ptr<std::atomic<int>> ready;
};

class Output final : public AgcDriver::IVideoOutput {
public:
    void Fail(std::exception_ptr) noexcept override {}
    std::shared_ptr<AgcDriver::IFlipRequest> Reserve(const AgcDriver::FlipInfo&) override { return std::make_shared<Request>(ready); }
    std::shared_ptr<std::atomic<int>> ready = std::make_shared<std::atomic<int>>(0);
};

std::uint32_t Low(std::uint64_t address) { return static_cast<std::uint32_t>(address); }
std::uint32_t High(std::uint64_t address) { return static_cast<std::uint32_t>(address >> 32u); }

void Append(std::vector<std::uint32_t>& commands, std::uint32_t opcode, std::initializer_list<std::uint32_t> payload) {
    commands.push_back(0xc0000000u | (static_cast<std::uint32_t>(payload.size() - 1) << 16u) | (opcode << 8u));
    commands.insert(commands.end(), payload);
}

void MakeProgram() {
    constexpr std::array<std::uint32_t, 11> code{0x34020082u, 0xf4240504u, 0xfa000000u, 0xe0301000u, 0x80000201u, 0xbf8c0000u, 0x4a040414u, 0x4a040415u, 0xe0701000u, 0x80010201u, 0xbf810000u};
    std::ranges::copy(code, Code.begin());
    ProgramHeader.shader.file_header = 0x34333231u;
    ProgramHeader.shader.version = 0x18u;
    ProgramHeader.shader.header_size = sizeof(Header);
    ProgramHeader.shader.shader_size = static_cast<std::uint32_t>(code.size() * sizeof(std::uint32_t));
    ProgramHeader.shader.code = Code.data();
    ProgramHeader.shader.type = 0;
    ProgramHeader.shader.user_data = &ProgramHeader.userData;
    AgcDriverRegisterShader_nid_postfix(&ProgramHeader.shader);
}

class GuestBlock {
public:
    GuestBlock() {
#if defined(_WIN32) || defined(__linux__)
        block = ViewedGuestBlock::Allocate(BlockBytes);
#endif
        Require(block != nullptr, "flip lead: cannot allocate a guest block");
        std::memset(block, 0, BlockBytes);
        GuestAllocations::Mutation().Add(block, BlockBytes, true, true, true);
    }
    ~GuestBlock() { GuestAllocations::Mutation().Remove(block); }
    GuestBlock(const GuestBlock&) = delete;
    GuestBlock& operator=(const GuestBlock&) = delete;

    [[nodiscard]] std::uint64_t Address(std::size_t offset = 0) const { return static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(block + offset)); }

private:
    std::uint8_t* block = nullptr;
};

void AppendWork(std::vector<std::uint32_t>& commands, const GuestBlock& block, std::uint32_t repeats) {
    const auto code = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(Code.data()));
    const auto input = block.Address();
    const auto output = block.Address(OutputOffset);
    const std::array<std::uint32_t, 12> user{Low(input), High(input) & 0xffffu, 0x100u, 0x31016facu, Low(output), High(output) & 0xffffu, 0x100u, 0x31016facu, Low(input), High(input) & 0xffffu, 0x100u, 0x31016facu};
    Append(commands, 0x76, {0x208, 1u});
    Append(commands, 0x76, {0x209, 1u});
    Append(commands, 0x76, {0x20c, static_cast<std::uint32_t>(code >> 8u)});
    Append(commands, 0x76, {0x20d, static_cast<std::uint32_t>(code >> 40u) & 0xffu});
    Append(commands, 0x76, {0x207, Threads});
    Append(commands, 0x76, {0x213, static_cast<std::uint32_t>(user.size()) << 1u});
    for (std::uint32_t word = 0; word < user.size(); ++word) Append(commands, 0x76, {0x240 + word, user[word]});
    for (std::uint32_t repeat = 0; repeat < repeats; ++repeat) {
        Append(commands, 0x15, {Groups, Groups, 1u, 0x41u});
        Append(commands, 0x58, {0x02007fc0u, 0u, 0u, 0u, 0u, 10u, 0x200u});
    }
}

void AppendLabel(std::vector<std::uint32_t>& commands, std::uint32_t value) {
    const auto label = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(&Fence));
    Append(commands, 0x49, {0x06200504u, 0x20000000u, Low(label), High(label), value, 0u, 0u});
}

void AppendFlip(std::vector<std::uint32_t>& commands) { commands.insert(commands.end(), {0xc004105cu, Port, 0u, 1u, 0u, 0u}); }

void Submit(std::vector<std::uint32_t>& commands) {
    const Packet packet{commands.data(), static_cast<std::uint32_t>(commands.size()), 0, {}};
    Require(sceAgcDriverSubmitDcb(&packet) == 0, "a submission failed");
}

void AwaitLabel(std::uint32_t value) {
    const auto until = Clock::now() + std::chrono::seconds(30);
    while (Fence.load(std::memory_order_acquire) != value) {
        Require(Clock::now() < until, "label " + std::to_string(value) + " never came");
        std::this_thread::yield();
    }
}

[[nodiscard]] bool Lands(std::uint32_t value) {
    const auto until = Clock::now() + LandingTime;
    while (Fence.load(std::memory_order_acquire) != value) {
        if (Clock::now() >= until) return false;
        std::this_thread::yield();
    }
    return true;
}

[[nodiscard]] double Milliseconds(Clock::time_point since) { return std::chrono::duration<double, std::milli>(Clock::now() - since).count(); }

[[nodiscard]] double Timed(const GuestBlock& block, std::uint32_t repeats, std::uint32_t value) {
    std::vector<std::uint32_t> commands;
    AppendWork(commands, block, repeats);
    AppendLabel(commands, value);
    const auto started = Clock::now();
    Submit(commands);
    AwaitLabel(value);
    return Milliseconds(started);
}

[[nodiscard]] std::uint32_t RepeatsFor(const GuestBlock& block, double& expected) {
    static_cast<void>(Timed(block, 1u, 1u));
    std::uint32_t repeats = 8;
    std::uint32_t value = 2;
    for (;;) {
        expected = Timed(block, repeats, value++);
        if (expected >= WantedMilliseconds * 0.5 || repeats >= MostRepeats) return repeats;
        repeats = std::min(MostRepeats, static_cast<std::uint32_t>(static_cast<double>(repeats) * std::clamp(WantedMilliseconds / std::max(expected, 0.1), 2.0, 16.0)));
    }
}

}

int main() {
    try {
        MakeProgram();
        const GuestBlock block;
        const auto output = std::make_shared<Output>();
        AgcDriverRegisterVideoOutput_nid_postfix(Port, output);
        double expected = 0.0;
        const auto repeats = RepeatsFor(block, expected);
        const bool measurable = expected >= LeastMilliseconds;
        const bool leads = AgcDriver::Unified::Loop::ReleasesRecordedFlips();
        std::vector<std::uint32_t> frame;
        std::vector<std::uint32_t> flip;
        AppendFlip(flip);
        Fence.store(0u, std::memory_order_release);
        AppendWork(frame, block, repeats);
        AppendLabel(frame, 100u);
        AppendFlip(frame);
        const auto started = Clock::now();
        Submit(frame);
        Submit(flip);
        const auto second = Milliseconds(started);
        const bool behindFirst = Lands(100u);
        Submit(flip);
        const auto third = Milliseconds(started);
        const bool behindSecond = Lands(100u);
        std::vector<std::uint32_t> trailing;
        AppendWork(trailing, block, repeats);
        AppendFlip(trailing);
        AppendLabel(trailing, 200u);
        Submit(trailing);
        Submit(flip);
        const bool behindLabel = Fence.load(std::memory_order_acquire) == 200u;
        AgcDriverWaitIdle_nid_postfix();
        const auto until = Clock::now() + std::chrono::seconds(10);
        while (output->ready->load() != 5 && Clock::now() < until) std::this_thread::yield();
        const auto ready = output->ready->load();
        AgcDriverUnregisterVideoOutput_nid_postfix(Port, output);
        AgcDriverShutdown_nid_postfix();
        std::printf("%u jobs take %.1f ms; the second flip returned after %.1f ms, the third after %.1f ms\n", repeats, expected, second, third);
        Require(ready == 5, "only " + std::to_string(ready) + " of 5 flips came out");
        Require(!measurable || behindFirst != leads, leads ? "the title waited for the card although the frame before was recorded" : "the title went on before the card was done with the frame before");
        Require(behindSecond, "the title got further ahead than one frame");
        Require(behindLabel, "the title went on before a label behind the flip was written");
        std::puts("unified flip lead tests passed");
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
