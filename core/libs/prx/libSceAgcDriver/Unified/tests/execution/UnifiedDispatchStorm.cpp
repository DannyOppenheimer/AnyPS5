#include "prx/libSceAgcDriver/Execution/include/Driver.hpp"
#include "prx/libSceAgcDriver/Execution/include/Driver/Driver.hpp"
#include "prx/libSceAgcDriver/Execution/include/GuestMemory.hpp"
#include "prx/libSceAgcDriver/Submit/include/Dcb.hpp"
#include "prx/libSceAgcDriver/Unified/include/DrawRecorder.hpp"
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
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <iostream>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#if defined(ANYPS5_UNIFIED)

namespace {

using AgcDriver::Graphics::Require;
namespace Loop = AgcDriver::Unified::Loop;
namespace Record = AgcDriver::Unified::Record;

constexpr std::uint32_t Chains = 24;
constexpr std::uint32_t Steps = 12;
constexpr std::uint32_t Programs = 40;
constexpr std::uint32_t Threads = 64;
constexpr std::uint32_t Sets = 3;
constexpr std::uint32_t Submissions = 48;
constexpr std::uint32_t Words = Threads;
constexpr std::size_t BufferStride = 0x400;
constexpr std::size_t ChainStride = (Steps + 1u) * BufferStride;
constexpr std::size_t ConstantsStride = 0x40;
constexpr std::size_t ConstantsOffset = Chains * ChainStride;
constexpr std::size_t ArgumentsOffset = ConstantsOffset + Chains * Steps * ConstantsStride;
constexpr std::size_t ImageStride = 0x10000;
constexpr std::size_t ImagesOffset = (ArgumentsOffset + 0x1000u + 0xffffu) & ~std::size_t{0xffff};
constexpr std::size_t SetStride = ImagesOffset + (Chains + 2u) / 3u * ImageStride;
constexpr std::size_t BlockBytes = Submissions * SetStride;

enum class Kind : std::uint32_t { Buffers, Stores, Loads, Count };

alignas(256) std::array<std::array<std::uint32_t, 64>, Programs * static_cast<std::uint32_t>(Kind::Count)> Codes{};
alignas(64) std::atomic<std::uint32_t> Finished{0};

struct Header {
    Shader shader{};
    ShaderUserData userData{};
    std::array<ShaderRegister, 4> registers{};
};
std::array<Header, Codes.size()> Headers{};

std::uint32_t Low(std::uint64_t address) { return static_cast<std::uint32_t>(address); }
std::uint32_t High(std::uint64_t address) { return static_cast<std::uint32_t>(address >> 32u); }

void Append(std::vector<std::uint32_t>& commands, std::uint32_t opcode, std::initializer_list<std::uint32_t> payload) {
    commands.push_back(0xc0000000u | (static_cast<std::uint32_t>(payload.size() - 1) << 16u) | (opcode << 8u));
    commands.insert(commands.end(), payload);
}

[[nodiscard]] std::uint32_t mixOf(std::uint32_t program) { return 0x01000193u * (program + 1u); }
[[nodiscard]] bool readsPointer(std::uint32_t program) { return program % 2u == 0u; }
[[nodiscard]] std::uint32_t programOf(std::uint32_t chain, std::uint32_t step, std::uint32_t submission) { return (chain * 5u + step * 11u + submission) % Programs; }
[[nodiscard]] Kind kindOf(std::uint32_t chain, std::uint32_t step) { return chain % 3u != 1u || step % 4u == 0u || step % 4u == 3u ? Kind::Buffers : step % 4u == 1u ? Kind::Stores : Kind::Loads; }
[[nodiscard]] std::uint32_t codeOf(std::uint32_t program, Kind kind) { return program + Programs * static_cast<std::uint32_t>(kind); }
[[nodiscard]] bool readsWritten(std::uint32_t chain, std::uint32_t step, std::uint32_t submission) { return step != 0u && (chain + step + submission) % 4u == 0u && (step == 1u || kindOf((chain + 1u) % Chains, step - 2u) != Kind::Stores); }
[[nodiscard]] bool isIndirect(std::uint32_t chain, std::uint32_t step) { return (chain + step) % 5u == 0u; }
[[nodiscard]] bool breaksStep(std::uint32_t step) { return step % 4u != 3u; }

void MakePrograms() {
    for (std::uint32_t index = 0; index < Codes.size(); ++index) {
        const auto program = index % Programs;
        const auto kind = static_cast<Kind>(index / Programs);
        const auto constants = kind == Kind::Buffers ? 4u : 6u;
        std::vector<std::uint32_t> code{0x34020082u, (readsPointer(program) ? 0xf4040500u : 0xf4240500u) | constants, 0xfa000000u};
        if (kind != Kind::Buffers) code.insert(code.end(), {0x7e080300u, 0x7e0a0280u});
        if (kind == Kind::Loads) code.insert(code.end(), {0xf0001108u, 0x00000204u});
        else code.insert(code.end(), {0xe0301000u, 0x80000201u});
        code.insert(code.end(), {0xbf8c0000u, 0x4a040414u, 0x3a0404ffu, mixOf(program), 0x4a040415u});
        if (kind == Kind::Stores) code.insert(code.end(), {0xf0201108u, 0x00010204u, 0xbf810000u});
        else code.insert(code.end(), {0xe0701000u, kind == Kind::Loads ? 0x80020201u : 0x80010201u, 0xbf810000u});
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
        Require(block != nullptr, "dispatch storm: cannot allocate a guest block");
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

[[nodiscard]] std::size_t setOf(std::uint32_t submission) { return submission % Sets * SetStride; }
[[nodiscard]] std::size_t resultOf(std::uint32_t submission) { return (Sets + submission % (Submissions - Sets)) * SetStride; }
[[nodiscard]] std::size_t bufferAt(std::uint32_t chain, std::uint32_t step) { return chain * ChainStride + step * BufferStride; }
[[nodiscard]] std::size_t imageAt(std::uint32_t chain) { return ImagesOffset + chain / 3u * ImageStride; }
[[nodiscard]] std::size_t constantsAt(std::uint32_t chain, std::uint32_t step) { return ConstantsOffset + (chain * Steps + step) * ConstantsStride; }

struct Values {
    std::array<std::array<std::array<std::uint32_t, Words>, Steps + 1u>, Chains> buffers{};
    std::array<std::array<std::array<std::uint32_t, 2>, Steps>, Chains> constants{};
};

[[nodiscard]] std::unique_ptr<Values> work(std::uint32_t lap, std::uint32_t submission) {
    auto values = std::make_unique<Values>();
    for (std::uint32_t chain = 0; chain < Chains; ++chain) {
        for (std::uint32_t word = 0; word < Words; ++word) values->buffers[chain][0][word] = lap * 7919u + submission * 104729u + chain * 1299709u + word * 15485863u;
        for (std::uint32_t step = 0; step < Steps; ++step) values->constants[chain][step] = {submission * 31u + chain * 1009u + step * 9176u + lap, (submission + 1u) * (chain + 3u) * (step + 5u)};
    }
    for (std::uint32_t step = 0; step < Steps; ++step) {
        for (std::uint32_t chain = 0; chain < Chains; ++chain) {
            const auto program = programOf(chain, step, submission);
            const auto from = readsWritten(chain, step, submission) ? std::array{values->buffers[(chain + 1u) % Chains][step - 1u][0], values->buffers[(chain + 1u) % Chains][step - 1u][1]} : values->constants[chain][step];
            for (std::uint32_t word = 0; word < Words; ++word) values->buffers[chain][step + 1u][word] = ((values->buffers[chain][step][word] + from[0]) ^ mixOf(program)) + from[1];
        }
    }
    return values;
}

void Fill(const GuestBlock& block, std::uint32_t submission, const Values& values) {
    const auto set = setOf(submission);
    for (std::uint32_t chain = 0; chain < Chains; ++chain) {
        std::memcpy(block.Data(set + bufferAt(chain, 0)), values.buffers[chain][0].data(), sizeof(values.buffers[chain][0]));
        for (std::uint32_t step = 0; step < Steps; ++step) std::memcpy(block.Data(set + constantsAt(chain, step)), values.constants[chain][step].data(), sizeof(values.constants[chain][step]));
    }
    const std::array<std::uint32_t, 4> groups{1u, 1u, 1u, 0u};
    for (std::uint32_t place = 0; place < 8u; ++place) std::memcpy(block.Data(set + ArgumentsOffset + place * sizeof(groups)), groups.data(), sizeof(groups));
}

[[nodiscard]] std::array<std::uint32_t, 4> descriptorOf(std::uint64_t address, std::uint32_t bytes) { return {Low(address), High(address) & 0xffffu, bytes, 0x31016facu}; }

[[nodiscard]] std::array<std::uint32_t, 8> imageOf(std::uint64_t address) {
    constexpr std::uint32_t Format32Uint = 20;
    constexpr std::uint32_t RenderTargetTileMode = 0x1b;
    constexpr std::uint32_t Type2D = 9;
    return {static_cast<std::uint32_t>(address >> 8u), static_cast<std::uint32_t>((address >> 40u) & 0xffu) | (Format32Uint << 20u) | (((Words - 1u) & 3u) << 30u), (Words - 1u) >> 2u, 0xfacu | (RenderTargetTileMode << 20u) | (Type2D << 28u), 0u, 0u, 0u, 0u};
}

void AppendDispatch(std::vector<std::uint32_t>& commands, const GuestBlock& block, std::uint32_t submission, std::uint32_t chain, std::uint32_t step) {
    const auto set = setOf(submission);
    const auto program = programOf(chain, step, submission);
    const auto kind = kindOf(chain, step);
    const auto code = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(Codes[codeOf(program, kind)].data()));
    const auto constants = block.Address(set + (readsWritten(chain, step, submission) ? bufferAt((chain + 1u) % Chains, step - 1u) : constantsAt(chain, step)));
    std::array<std::uint32_t, 16> user{};
    const auto image = imageOf(block.Address(set + imageAt(chain)));
    const auto input = descriptorOf(block.Address(set + bufferAt(chain, step)), Words * 4u);
    const auto output = descriptorOf(step + 1u == Steps ? block.Address(resultOf(submission) + bufferAt(chain, 0)) : block.Address(set + bufferAt(chain, step + 1u)), Words * 4u);
    if (kind == Kind::Loads) std::ranges::copy(image, user.begin());
    else std::ranges::copy(input, user.begin());
    if (kind == Kind::Stores) std::ranges::copy(image, user.begin() + 4);
    else std::ranges::copy(output, user.begin() + (kind == Kind::Loads ? 8 : 4));
    const auto place = kind == Kind::Buffers ? 8u : 12u;
    if (readsPointer(program)) {
        user[place] = Low(constants);
        user[place + 1u] = High(constants);
    } else {
        std::ranges::copy(descriptorOf(constants, 16u), user.begin() + place);
    }
    Append(commands, 0x76, {0x20c, static_cast<std::uint32_t>(code >> 8u)});
    Append(commands, 0x76, {0x20d, static_cast<std::uint32_t>(code >> 40u) & 0xffu});
    Append(commands, 0x76, {0x207, Threads});
    Append(commands, 0x76, {0x213, 16u << 1u});
    for (std::uint32_t word = 0; word < user.size(); ++word) Append(commands, 0x76, {0x240 + word, user[word]});
    if (isIndirect(chain, step)) Append(commands, 0x16, {chain % 8u * 16u, 0x41u});
    else Append(commands, 0x15, {1u, 1u, 1u, 0x41u});
}

void AwaitFinished(std::uint32_t submission) {
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    while (Finished.load(std::memory_order_acquire) < submission) {
        Require(std::chrono::steady_clock::now() < until, "submission " + std::to_string(submission) + " did not finish");
        std::this_thread::yield();
    }
}

void Submit(const GuestBlock& block, std::uint32_t submission, std::uint32_t stamp, const Values& values, std::vector<std::uint32_t>& commands) {
    commands.clear();
    Fill(block, submission, values);
    Append(commands, 0x76, {0x208, 1u});
    Append(commands, 0x76, {0x209, 1u});
    const auto arguments = block.Address(setOf(submission) + ArgumentsOffset);
    Append(commands, 0x11, {1u, Low(arguments), High(arguments)});
    commands[commands.size() - 4u] |= 2u;
    for (std::uint32_t step = 0; step < Steps; ++step) {
        for (std::uint32_t chain = 0; chain < Chains; ++chain) AppendDispatch(commands, block, submission, chain, step);
        if (breaksStep(step)) Append(commands, 0x58, {0x02007fc0u, 0u, 0u, 0u, 0u, 10u, 0x200u});
        else Append(commands, 0x46, {0x407u});
    }
    const auto label = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(&Finished));
    Append(commands, 0x49, {0x06200504u, 0x20000000u, Low(label), High(label), stamp, 0u, 0u});
    const Packet packet{commands.data(), static_cast<std::uint32_t>(commands.size()), 0, {}};
    Require(sceAgcDriverSubmitDcb(&packet) == 0, "the submission failed");
}

[[nodiscard]] std::size_t Check(const GuestBlock& block, std::uint32_t lap, std::uint32_t submission) {
    const auto values = work(lap, submission);
    std::size_t wrong = 0;
    for (std::uint32_t chain = 0; chain < Chains; ++chain) {
        std::array<std::uint32_t, Words> found{};
        AgcDriver::GuestMemory::Read(block.Address(resultOf(submission) + bufferAt(chain, 0)), std::as_writable_bytes(std::span(found)), 4);
        const auto& wanted = values->buffers[chain][Steps];
        if (found == wanted) continue;
        const auto first = static_cast<std::size_t>(std::ranges::mismatch(found, wanted).in1 - found.begin());
        if (wrong++ < 16u) std::printf("lap %u, submission %u, chain %u: word %zu holds 0x%08x, not 0x%08x\n", lap, submission, chain, first, found[first], wanted[first]);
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
            const auto place = (seed >> 8u) % (Chains * Steps);
            *reinterpret_cast<volatile std::uint32_t*>(block.Data((seed >> 20u) % Sets * SetStride + ConstantsOffset + place * ConstantsStride + 0x20u)) = seed;
            for (int spin = 0; spin < 40; ++spin) std::atomic_signal_fence(std::memory_order_seq_cst);
        }
    }

    std::atomic<bool> stops{false};
    std::thread thread;
};

[[nodiscard]] std::uint32_t lapCount() {
    const char* value = std::getenv("AGC_STORM_LAPS");
    return value != nullptr ? static_cast<std::uint32_t>(std::strtoul(value, nullptr, 10)) : 6u;
}

}

int main() {
    try {
        MakePrograms();
        std::vector<std::vector<std::uint32_t>> commands(Submissions);
        std::uint32_t stamp = 0;
        std::size_t wrong = 0;
        const auto laps = lapCount();
        for (std::uint32_t lap = 0; lap < laps && wrong == 0u; ++lap) {
            const GuestBlock block;
            {
                std::unique_ptr<Writer> writer;
                if (std::getenv("AGC_STORM_QUIET") == nullptr) writer = std::make_unique<Writer>(block);
                for (std::uint32_t submission = 0; submission < Submissions - Sets; ++submission) {
                    if (stamp >= Sets) AwaitFinished(stamp - Sets + 1u);
                    Submit(block, submission, ++stamp, *work(lap, submission), commands[submission]);
                }
                AwaitFinished(stamp);
            }
            for (std::uint32_t submission = 0; submission < Submissions - Sets; ++submission) wrong += Check(block, lap, submission);
        }
        Require(Loop::WaitCaughtUp(std::chrono::seconds(20)), "the recorder did not catch up");
        const auto report = Record::RecordLine();
        if (std::getenv("AGC_STORM_REPORT") != nullptr) std::fprintf(stderr, "%s\n", report.c_str());
        const auto shorts = Record::ShortDispatchesRecorded();
        const auto counts = Loop::Counts();
        AgcDriverShutdown_nid_postfix();
        std::printf("%u laps, %llu dispatches, %llu refused, %llu on the short path, %zu wrong results\n", laps, static_cast<unsigned long long>(counts.dispatches), static_cast<unsigned long long>(counts.refused), static_cast<unsigned long long>(shorts), wrong);
        if (wrong != 0u || (std::getenv("AGC_EXPECTS_SHORT") != nullptr && shorts < counts.dispatches / 2u)) return 1;
        std::puts("unified dispatch storm tests passed");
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
