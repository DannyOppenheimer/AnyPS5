#include "prx/libSceAgcDriver/Execution/include/Driver.hpp"
#include "prx/libSceAgcDriver/Execution/include/GuestMemory.hpp"
#include "prx/libSceAgcDriver/Unified/include/RecordLoop.hpp"
#include "prx/libkernel/include/Api.hpp"
#include "UnifiedComputeJobs.hpp"
#include <cstdio>
#include <iostream>
#include <stdexcept>

#if defined(ANYPS5_UNIFIED)

namespace {

using namespace ComputeJobs;
namespace Loop = AgcDriver::Unified::Loop;

constexpr std::size_t MappingBytes = 0x200000;
constexpr std::size_t PageStride = 0x1000;
constexpr std::uint32_t Pages = 64;
constexpr std::uint32_t Words = 1024;
constexpr std::uint32_t Mix = 0x5bd1e995u;
constexpr int CpuGpuReadWrite = 0x33;
constexpr int FixedFlag = 0x10;
constexpr std::int64_t SearchEnd = 0x7fffffffffll;
constexpr std::size_t ConstantsOffset = PageStride;
constexpr std::size_t BlockBytes = 2 * PageStride;

using Line = std::array<std::uint32_t, Words>;

alignas(256) std::array<std::uint32_t, 64> Code{0x34020082u, 0xf4240504u, 0xfa000000u, 0xe0301000u, 0x80000201u, 0xbf8c0000u, 0x4a040414u, 0x3a0404ffu, Mix, 0x4a040415u, 0xe0701000u, 0x80010201u, 0xbf810000u};
constexpr std::size_t CodeWords = 13;
constexpr std::array<std::uint32_t, 2> Constants{7919u, 104729u};
alignas(64) std::atomic<std::uint32_t> Finished{0};
Header Program{};

enum class Leaves { Kept, Unmapped, Reserved, Released };

struct Case {
    const char* name;
    Leaves leaves;
    bool reallocates;
};

constexpr std::array Cases{
    Case{"never unmapped", Leaves::Kept, false},
    Case{"unmapped and mapped again", Leaves::Unmapped, false},
    Case{"unmapped, freed and mapped again", Leaves::Unmapped, true},
    Case{"reserved over, freed and mapped again", Leaves::Reserved, true},
    Case{"freed while mapped and mapped again", Leaves::Released, true},
};

[[nodiscard]] Line worked(Line line) {
    for (auto& word : line) word = ((word + Constants[0]) ^ Mix) + Constants[1];
    return line;
}

[[nodiscard]] Line lineOf(std::uint32_t seed) {
    Line line;
    for (std::uint32_t word = 0; word < Words; ++word) line[word] = seed * 15485863u + word * 1299709u + 1u;
    return line;
}

template <typename TFrom, typename TTo>
void RunJobs(const GuestBlock& block, std::uint32_t& stamp, TFrom&& from, TTo&& to) {
    std::vector<std::uint32_t> commands;
    AppendFlatGroups(commands);
    AppendBarrier(commands);
    for (std::uint32_t page = 0; page < Pages; ++page) {
        std::array<std::uint32_t, 12> user{};
        std::ranges::copy(DescriptorOf(from(page), sizeof(Line)), user.begin());
        std::ranges::copy(DescriptorOf(to(page), sizeof(Line)), user.begin() + 4);
        std::ranges::copy(DescriptorOf(block.Address(ConstantsOffset), 16u), user.begin() + 8);
        AppendProgram(commands, AddressOf(Code.data()), Words, user);
        AppendDispatch(commands);
    }
    AppendBarrier(commands);
    Submit(commands, Finished, ++stamp);
    AwaitFinished(Finished, stamp);
    Require(Loop::WaitCaughtUp(std::chrono::seconds(20)), "the recorder did not catch up");
}

[[nodiscard]] std::int64_t AllocateAt(std::int64_t start, std::int64_t end) {
    std::int64_t physical = -1;
    Require(sceKernelAllocateDirectMemory(start, end, MappingBytes, MappingBytes, 0, &physical) == 0, "cannot allocate direct memory");
    return physical;
}

[[nodiscard]] std::uint8_t* MapAt(void* place, std::int64_t physical) {
    Require(sceKernelMapDirectMemory(&place, MappingBytes, CpuGpuReadWrite, place != nullptr ? FixedFlag : 0, physical, MappingBytes) == 0 && place != nullptr, "cannot map direct memory");
    return static_cast<std::uint8_t*>(place);
}

[[nodiscard]] std::uint32_t WrongPages(const std::uint8_t* memory, const Line& wanted) {
    std::uint32_t wrong = 0;
    for (std::uint32_t page = 0; page < Pages; ++page) wrong += std::memcmp(memory + page * PageStride, wanted.data(), sizeof(wanted)) != 0 ? 1u : 0u;
    return wrong;
}

[[nodiscard]] std::uint32_t RunCase(const GuestBlock& block, const std::uint8_t* results, const Case& test, std::uint32_t seed, std::uint32_t& stamp) {
    const auto source = lineOf(seed);
    std::memcpy(block.Data(), source.data(), sizeof(source));
    auto physical = AllocateAt(0, SearchEnd);
    auto* memory = MapAt(nullptr, physical);
    const auto pageOf = [&](std::uint32_t page) { return AddressOf(memory + page * PageStride); };
    const auto resultOf = [&](std::uint32_t page) { return AddressOf(results + page * PageStride); };
    RunJobs(block, stamp, [&](std::uint32_t) { return block.Address(); }, pageOf);
    if (test.leaves == Leaves::Reserved) {
        void* place = memory;
        Require(sceKernelReserveVirtualRange(&place, MappingBytes, FixedFlag, MappingBytes) == 0 && place == memory, "cannot reserve over the mapping");
    } else if (test.leaves == Leaves::Unmapped) {
        Require(sceKernelMunmap(AddressOf(memory), MappingBytes) == 0, "cannot unmap");
    }
    if (test.reallocates) {
        Require(sceKernelReleaseDirectMemory(physical, MappingBytes) == 0, "cannot free direct memory");
        const auto again = AllocateAt(physical, physical + static_cast<std::int64_t>(MappingBytes));
        Require(again == physical, "the same direct memory was not handed out again");
    }
    if (test.leaves != Leaves::Kept) Require(MapAt(memory, physical) == memory, "the mapping moved");
    AgcDriver::GuestMemory::FlushGpuWrites(AddressOf(memory), MappingBytes);
    const auto wanted = test.reallocates ? Line{} : worked(source);
    const auto stale = WrongPages(memory, wanted);
    const auto written = lineOf(seed + 100u);
    for (std::uint32_t page = 0; page < Pages; ++page) std::memcpy(memory + page * PageStride, written.data(), sizeof(written));
    AgcDriver::GuestMemory::FlushGpuWrites(AddressOf(memory), MappingBytes);
    const auto lost = WrongPages(memory, written);
    RunJobs(block, stamp, pageOf, resultOf);
    AgcDriver::GuestMemory::FlushGpuWrites(resultOf(0), Pages * PageStride);
    const auto unread = WrongPages(results, worked(written));
    std::printf("%s: %u pages with wrong contents, %u lost what the game wrote, %u read wrong by the card\n", test.name, stale, lost, unread);
    Require(sceKernelReleaseDirectMemory(physical, MappingBytes) == 0, "cannot free direct memory at the end");
    return stale + lost + unread;
}

}

int main() {
    try {
        RegisterProgram(Program, std::span(Code).first(CodeWords), Code.data());
        static const GuestBlock block(BlockBytes);
        std::memcpy(block.Data(ConstantsOffset), Constants.data(), sizeof(Constants));
        const auto resultsAt = AllocateAt(0, SearchEnd);
        const auto* results = MapAt(nullptr, resultsAt);
        std::uint32_t stamp = 0;
        std::uint32_t wrong = 0;
        std::uint32_t seed = 0;
        for (const auto& test : Cases) wrong += RunCase(block, results, test, ++seed, stamp);
        Require(sceKernelReleaseDirectMemory(resultsAt, MappingBytes) == 0, "cannot free the results");
        const auto counts = Loop::Counts();
        AgcDriverShutdown_nid_postfix();
        std::printf("%llu dispatches, %llu refused, %u wrong pages\n", static_cast<unsigned long long>(counts.dispatches), static_cast<unsigned long long>(counts.refused), wrong);
        if (wrong != 0u || counts.refused != 0u) return 1;
        std::puts("unified remapped memory tests passed");
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        AgcDriverShutdown_nid_postfix();
        return 1;
    }
}

#else
#include "prx/libSceAgcDriver/tests/execution/VulkanTestDevice.hpp"
int main() {
    std::puts("skipped, the unified backend is not built");
    return VulkanTestSkipped;
}
#endif
