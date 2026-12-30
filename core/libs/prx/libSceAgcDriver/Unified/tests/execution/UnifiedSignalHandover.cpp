#include "prx/libSceAgcDriver/Execution/include/Driver.hpp"
#include "prx/libSceAgcDriver/Execution/include/Driver/Driver.hpp"
#include "prx/libSceAgcDriver/Execution/include/GuestMemory.hpp"
#include "prx/libSceAgcDriver/Submit/include/Acb.hpp"
#include "prx/libSceAgcDriver/Submit/include/Dcb.hpp"
#include "prx/libSceAgcDriver/Unified/include/RecordLoop.hpp"
#include "prx/libc/include/GuestAllocations.hpp"
#include "../ViewedGuestBlock.hpp"
#include "prx/libSceAgcDriver/tests/execution/VulkanTestDevice.hpp"
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <iostream>
#include <span>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#if defined(ANYPS5_UNIFIED)

namespace {

using AgcDriver::Graphics::Require;

constexpr std::uint32_t ComputeQueue = 0x20;
constexpr std::uint32_t GraphicsQueue = 0;
constexpr std::uint32_t Game = ~std::uint32_t{0};
constexpr std::uint32_t Words = 64;
constexpr std::uint32_t Rounds = 16;
constexpr std::uint32_t Mix = 0x01000193u;
constexpr std::size_t PageBytes = 0x4000;
constexpr std::size_t InputBytes = 0x20000;
constexpr std::size_t ConstantsAt = InputBytes;
constexpr std::size_t ResultsAt = ConstantsAt + PageBytes;
constexpr std::size_t ResultStride = 0x400;
constexpr std::size_t OtherAt = ResultsAt + 4u * PageBytes;
constexpr std::size_t TableAt = OtherAt + 4u * PageBytes;
constexpr std::size_t PlacesAt = TableAt + PageBytes;
constexpr std::size_t BeforeAt = PlacesAt + 4u * PageBytes;
constexpr std::uint32_t Jobs = 20;
constexpr std::size_t JobsAt = BeforeAt + PageBytes;
constexpr std::size_t BlockBytes = JobsAt + 4u * PageBytes;
static_assert(Jobs * ResultStride <= 4u * PageBytes);
constexpr auto DecodeTime = std::chrono::milliseconds(3);

enum class Changes : std::uint32_t { Constants, Input, Both, Table };

struct Case {
    const char* name;
    std::uint32_t waits;
    std::uint32_t signals;
    Changes changes;
    bool pointer;
    bool works;
    bool split = false;
    bool relayed = false;
};

alignas(256) std::array<std::array<std::uint32_t, 64>, 3> Codes{};
alignas(64) std::atomic<std::uint32_t> Signal{0};
alignas(64) std::atomic<std::uint32_t> GameSignal{0};
alignas(64) std::atomic<std::uint32_t> Relay{0};
alignas(64) std::atomic<std::uint32_t> Pulse{0};
alignas(64) std::atomic<std::uint32_t> Finished{0};
alignas(64) std::atomic<std::uint32_t> ReadBefore{0};

struct Header {
    Shader shader{};
    ShaderUserData userData{};
    std::array<ShaderRegister, 4> registers{};
};
std::array<Header, Codes.size()> Headers{};

std::uint32_t Low(std::uint64_t address) { return static_cast<std::uint32_t>(address); }
std::uint32_t High(std::uint64_t address) { return static_cast<std::uint32_t>(address >> 32u); }
std::uint64_t AddressOf(const std::atomic<std::uint32_t>& label) { return static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(&label)); }

void Append(std::vector<std::uint32_t>& commands, std::uint32_t opcode, std::initializer_list<std::uint32_t> payload) {
    commands.push_back(0xc0000000u | (static_cast<std::uint32_t>(payload.size() - 1) << 16u) | (opcode << 8u));
    commands.insert(commands.end(), payload);
}

void MakePrograms() {
    for (std::size_t index = 0; index < Codes.size(); ++index) {
        std::vector<std::uint32_t> code{0x34020082u, (index == 1u ? 0xf4040500u : 0xf4240500u) | 4u, 0xfa000000u, 0xe0301000u, 0x80000201u, 0xbf8c0000u, 0x4a040414u, 0x3a0404ffu, Mix, 0x4a040415u, 0xe0701000u, 0x80010201u, 0xbf810000u};
        if (index == 2u) code = {0x34020082u, 0xf4080600u | 6u, 0xfa000000u, 0xf4240500u | 4u, 0xfa000000u, 0xbf8c0000u, 0xe0301000u, 0x80060201u, 0xbf8c0000u, 0x4a040414u, 0x3a0404ffu, Mix, 0x4a040415u, 0xe0701000u, 0x80010201u, 0xbf810000u};
        std::ranges::copy(code, Codes[index].begin());
        auto& header = Headers[index];
        header.shader.file_header = 0x34333231u;
        header.shader.version = 0x18u;
        header.shader.header_size = sizeof(Header);
        header.shader.shader_size = static_cast<std::uint32_t>(code.size() * sizeof(std::uint32_t));
        header.shader.code = Codes[index].data();
        header.shader.type = 0;
        header.shader.user_data = &header.userData;
        AgcDriverRegisterShader_nid_postfix(&header.shader);
    }
}

class GuestBlock {
public:
    GuestBlock() {
#if defined(_WIN32) || defined(__linux__)
        block = ViewedGuestBlock::Allocate(BlockBytes);
#endif
        Require(block != nullptr, "signal hand-over: cannot allocate a guest block");
        std::memset(block, 0, BlockBytes);
        GuestAllocations::Mutation().Add(block, BlockBytes, true, true, true);
    }
    ~GuestBlock() { GuestAllocations::Mutation().Remove(block); }
    GuestBlock(const GuestBlock&) = delete;
    GuestBlock& operator=(const GuestBlock&) = delete;

    [[nodiscard]] std::uint8_t* Data(std::size_t offset) const { return block + offset; }
    [[nodiscard]] std::uint64_t Address(std::size_t offset) const { return static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(block + offset)); }

private:
    std::uint8_t* block = nullptr;
};

[[nodiscard]] std::uint32_t inputOf(std::uint32_t stamp, std::uint32_t word) { return stamp * 7919u + word * 15485863u; }
[[nodiscard]] std::array<std::uint32_t, 2> constantsOf(std::uint32_t stamp) { return {stamp * 104729u + 5u, stamp * 1299709u + 3u}; }
[[nodiscard]] std::array<std::uint32_t, 4> descriptorOf(std::uint64_t address, std::uint32_t bytes) { return {Low(address), High(address) & 0xffffu, bytes, 0x31016facu}; }

void WriteInput(const GuestBlock& block, std::uint32_t stamp) {
    std::array<std::uint32_t, Words> words{};
    for (std::uint32_t word = 0; word < Words; ++word) words[word] = inputOf(stamp, word);
    std::memcpy(block.Data(0), words.data(), sizeof(words));
}

void WriteConstants(const GuestBlock& block, std::uint32_t stamp) {
    const auto words = constantsOf(stamp);
    std::memcpy(block.Data(ConstantsAt), words.data(), sizeof(words));
}

void WriteTable(const GuestBlock& block, std::uint32_t stamp) {
    const auto place = PlacesAt + (stamp % 32u) * ResultStride;
    std::array<std::uint32_t, Words> words{};
    for (std::uint32_t word = 0; word < Words; ++word) words[word] = inputOf(stamp, word);
    std::memcpy(block.Data(place), words.data(), sizeof(words));
    const auto descriptor = descriptorOf(block.Address(place), Words * 4u);
    std::memcpy(block.Data(TableAt), descriptor.data(), sizeof(descriptor));
}

void AppendDispatch(std::vector<std::uint32_t>& commands, const GuestBlock& block, const Case& test, std::size_t output) {
    const bool pointer = test.pointer;
    const bool table = test.changes == Changes::Table;
    const auto code = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(Codes[table ? 2u : pointer ? 1u : 0u].data()));
    std::array<std::uint32_t, 16> user{};
    std::ranges::copy(descriptorOf(block.Address(0), static_cast<std::uint32_t>(InputBytes)), user.begin());
    std::ranges::copy(descriptorOf(block.Address(output), Words * 4u), user.begin() + 4);
    const auto constants = block.Address(ConstantsAt);
    if (pointer) std::ranges::copy(std::array{Low(constants), High(constants)}, user.begin() + 8);
    else std::ranges::copy(descriptorOf(constants, 16u), user.begin() + 8);
    if (table) std::ranges::copy(std::array{Low(block.Address(TableAt)), High(block.Address(TableAt))}, user.begin() + 12);
    Append(commands, 0x76, {0x20c, static_cast<std::uint32_t>(code >> 8u)});
    Append(commands, 0x76, {0x20d, static_cast<std::uint32_t>(code >> 40u) & 0xffu});
    Append(commands, 0x76, {0x207, Words, 1u, 1u});
    Append(commands, 0x76, {0x213, 16u << 1u});
    for (std::uint32_t word = 0; word < user.size(); ++word) Append(commands, 0x76, {0x240 + word, user[word]});
    Append(commands, 0x15, {1u, 1u, 1u, 0x41u});
}

void AppendWait(std::vector<std::uint32_t>& commands, const std::atomic<std::uint32_t>& label, std::uint32_t value) {
    Append(commands, 0x3c, {0x15u, Low(AddressOf(label)), High(AddressOf(label)), value, 0xffffffffu, 10u});
}

void AppendStore(std::vector<std::uint32_t>& commands, const std::atomic<std::uint32_t>& label, std::uint32_t value) {
    Append(commands, 0x49, {0x06200504u, 0x20000000u, Low(AddressOf(label)), High(AddressOf(label)), value, 0u, 0u});
}

void Submit(std::uint32_t queue, std::vector<std::uint32_t>& commands) {
    const Packet packet{commands.data(), static_cast<std::uint32_t>(commands.size()), 0, {}};
    Require((queue == GraphicsQueue ? sceAgcDriverSubmitDcb(&packet) : sceAgcDriverSubmitAcb(queue, &packet)) == 0, "a submission failed");
}

void Await(const std::atomic<std::uint32_t>& label, std::uint32_t value, const std::string& what) {
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    while (label.load(std::memory_order_acquire) < value) {
        Require(std::chrono::steady_clock::now() < until, what + " did not finish");
        std::this_thread::sleep_for(std::chrono::microseconds(100));
    }
}

[[nodiscard]] std::uint32_t Run(const GuestBlock& block, const Case& test, std::uint32_t& stamp) {
    std::uint32_t wrong = 0;
    WriteInput(block, stamp);
    WriteConstants(block, stamp);
    WriteTable(block, stamp);
    auto input = stamp;
    auto constants = stamp;
    for (std::uint32_t round = 0; round < Rounds; ++round) {
        const auto signal = ++stamp;
        const auto output = ResultsAt + round * ResultStride;
        std::vector<std::uint32_t> waiting;
        const auto earlier = constants;
        const auto earlierInput = input;
        if (test.split) {
            AppendDispatch(waiting, block, test, BeforeAt);
            AppendStore(waiting, ReadBefore, signal);
        }
        const auto& awaited = test.relayed ? Relay : test.signals == Game ? GameSignal : Signal;
        AppendWait(waiting, awaited, signal);
        AppendDispatch(waiting, block, test, output);
        for (std::uint32_t job = 0; test.split && job < Jobs; ++job) AppendDispatch(waiting, block, test, JobsAt + job * ResultStride);
        AppendStore(waiting, Finished, signal);
        Submit(test.waits, waiting);
        std::vector<std::uint32_t> relaying;
        if (test.relayed) {
            AppendWait(relaying, GameSignal, signal);
            AppendStore(relaying, Relay, signal);
            Submit(test.waits == GraphicsQueue ? ComputeQueue : GraphicsQueue, relaying);
        }
        std::this_thread::sleep_for(DecodeTime);
        if (test.split) Await(ReadBefore, signal, std::string(test.name) + ", the job in front of the wait, round " + std::to_string(round));
        if (test.changes == Changes::Input || test.changes == Changes::Both) WriteInput(block, input = signal);
        if (test.changes == Changes::Constants || test.changes == Changes::Both) WriteConstants(block, constants = signal);
        if (test.changes == Changes::Table) WriteTable(block, input = signal);
        std::vector<std::uint32_t> signalling;
        if (test.signals == Game) {
            GameSignal.store(signal, std::memory_order_release);
        } else {
            if (test.works) AppendDispatch(signalling, block, test, OtherAt);
            AppendStore(signalling, Signal, signal);
            Submit(test.signals, signalling);
        }
        Await(Finished, signal, std::string(test.name) + ", round " + std::to_string(round));
        AgcDriverWaitIdle_nid_postfix();
        const auto holds = [&](std::size_t at, std::uint32_t with, std::uint32_t read) {
            std::array<std::uint32_t, Words> found{};
            AgcDriver::GuestMemory::Read(block.Address(at), std::as_writable_bytes(std::span(found)), 4);
            const auto from = constantsOf(with);
            for (std::uint32_t word = 0; word < Words; ++word) {
                if (found[word] != ((inputOf(read, word) + from[0]) ^ Mix) + from[1]) return false;
            }
            return true;
        };
        const bool before = !test.split || holds(BeforeAt, earlier, earlierInput);
        bool behind = holds(output, constants, input);
        for (std::uint32_t job = 0; test.split && job < Jobs; ++job) behind = behind && holds(JobsAt + job * ResultStride, constants, input);
        if (before && behind) continue;
        ++wrong;
        std::printf("%s, round %u: wrong %s the wait\n", test.name, round, before ? "behind" : behind ? "in front of" : "on both sides of");
    }
    std::printf("%s: %u of %u rounds read the wrong memory\n", test.name, wrong, Rounds);
    return wrong;
}

void RunLate(const GuestBlock& block, std::uint32_t& stamp) {
    const Case test{"a signal the game cleared before the wait was reached", ComputeQueue, GraphicsQueue, Changes::Constants, false, false};
    const auto lateBefore = AgcDriver::Unified::Loop::Counts().waitsReachedLate;
    for (std::uint32_t round = 0; round < Rounds; ++round) {
        const auto signal = ++stamp;
        Pulse.store(0u, std::memory_order_release);
        std::vector<std::uint32_t> waiting;
        AppendWait(waiting, GameSignal, signal);
        Append(waiting, 0x3c, {0x13u, Low(AddressOf(Pulse)), High(AddressOf(Pulse)), 1u, 0xffffffffu, 10u});
        AppendDispatch(waiting, block, test, ResultsAt);
        AppendStore(waiting, Finished, signal);
        Submit(test.waits, waiting);
        std::vector<std::uint32_t> signalling;
        AppendStore(signalling, Pulse, 1u);
        Submit(test.signals, signalling);
        Await(Pulse, 1u, "the pulse");
        Pulse.store(0u, std::memory_order_release);
        GameSignal.store(signal, std::memory_order_release);
        Await(Finished, signal, test.name + std::string(", round ") + std::to_string(round));
    }
    const auto late = AgcDriver::Unified::Loop::Counts().waitsReachedLate - lateBefore;
    std::printf("%s: %llu of %u waits passed\n", test.name, static_cast<unsigned long long>(late), Rounds);
    Require(late == Rounds, "a wait passed for another reason");
}

}

int main() {
    try {
        MakePrograms();
        static const GuestBlock block;
        std::uint32_t stamp = 0;
        std::uint32_t wrong = 0;
        for (const auto& test : std::array{
                 Case{"constants, a signal without other work", ComputeQueue, GraphicsQueue, Changes::Constants, false, false},
                 Case{"constants by pointer, a signal without other work", ComputeQueue, GraphicsQueue, Changes::Constants, true, false},
                 Case{"input, a signal without other work", ComputeQueue, GraphicsQueue, Changes::Input, false, false},
                 Case{"constants, a signal behind work", ComputeQueue, GraphicsQueue, Changes::Constants, false, true},
                 Case{"input, a signal behind work", ComputeQueue, GraphicsQueue, Changes::Input, false, true},
                 Case{"both, a signal behind work", ComputeQueue, GraphicsQueue, Changes::Both, true, true},
                 Case{"constants, queue 0 waits", GraphicsQueue, ComputeQueue, Changes::Constants, false, false},
                 Case{"input, queue 0 waits", GraphicsQueue, ComputeQueue, Changes::Input, false, true},
                 Case{"descriptor in memory, a signal without other work", ComputeQueue, GraphicsQueue, Changes::Table, false, false},
                 Case{"descriptor in memory, a signal behind work", ComputeQueue, GraphicsQueue, Changes::Table, false, true},
                 Case{"constants, the same ones in front of the wait and in many jobs behind it", ComputeQueue, GraphicsQueue, Changes::Constants, false, false, true},
                 Case{"constants, the same ones on both sides of a wait of queue 0", GraphicsQueue, ComputeQueue, Changes::Constants, true, true, true},
                 Case{"both, the game signals", ComputeQueue, Game, Changes::Both, false, false, true},
                 Case{"both, the game signals queue 0", GraphicsQueue, Game, Changes::Both, true, false, false},
                 Case{"both, the game signals through another queue", ComputeQueue, Game, Changes::Both, false, false, false, true},
                 Case{"both, the game signals queue 0 through another queue", GraphicsQueue, Game, Changes::Both, true, false, true, true},
             }) wrong += Run(block, test, stamp);
        RunLate(block, stamp);
        const auto counts = AgcDriver::Unified::Loop::Counts();
        AgcDriverShutdown_nid_postfix();
        std::printf("%llu of %llu waits took over the memory of a later submission\n", static_cast<unsigned long long>(counts.waitsHandedOver), static_cast<unsigned long long>(counts.waits));
        if (wrong != 0u || counts.waitsHandedOver < stamp / 2u) return 1;
        std::puts("unified signal hand-over tests passed");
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
