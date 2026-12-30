#include "prx/libSceAgcDriver/Execution/include/Driver.hpp"
#include "prx/libSceAgcDriver/Execution/include/Driver/Driver.hpp"
#include "prx/libSceAgcDriver/Execution/include/GuestMemory.hpp"
#include "prx/libSceAgcDriver/Unified/include/DrawRecorder.hpp"
#include "prx/libSceAgcDriver/Unified/include/RecordLoop.hpp"
#include "prx/libSceAgcDriver/Unified/include/RouteMemory.hpp"
#include "UnifiedComputeJobs.hpp"
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <stdexcept>

#if defined(ANYPS5_UNIFIED)

namespace {

using namespace ComputeJobs;
namespace Loop = AgcDriver::Unified::Loop;
namespace Record = AgcDriver::Unified::Record;
namespace RouteMemory = AgcDriver::Unified::RouteMemory;

constexpr std::uint32_t Pages = 1536;
constexpr std::uint32_t JobsTogether = 16;
constexpr std::uint32_t PagesAhead = 4;
constexpr std::uint32_t Words = 64;
constexpr std::uint32_t Mix = 0x5bd1e995u;
constexpr std::size_t PageStride = 0x1000;
constexpr std::uint32_t ResidentStride = 0x20000;
constexpr std::size_t ResultStride = 0x100;
constexpr std::size_t GameWord = 0x800;
constexpr std::size_t ResultsOffset = Pages * PageStride;
constexpr std::size_t SourceOffset = ResultsOffset + Pages * ResultStride;
constexpr std::size_t ConstantsOffset = SourceOffset + PageStride;
constexpr std::size_t BlockBytes = ConstantsOffset + PageStride;

using Line = std::array<std::uint32_t, Words>;

alignas(256) std::array<std::uint32_t, 64> Code{0x34020082u, 0xf4240504u, 0xfa000000u, 0xe0301000u, 0x80000201u, 0xbf8c0000u, 0x4a040414u, 0x3a0404ffu, Mix, 0x4a040415u, 0xe0701000u, 0x80010201u, 0xbf810000u};
constexpr std::size_t CodeWords = 13;
alignas(64) std::atomic<std::uint32_t> Finished{0};
Header Program{};

struct Job {
    std::size_t from = SourceOffset;
    std::size_t to = 0;
    std::uint32_t readable = sizeof(Line);
};

[[nodiscard]] Line worked(Line line, const std::array<std::uint32_t, 2>& constants) {
    for (auto& word : line) word = ((word + constants[0]) ^ Mix) + constants[1];
    return line;
}

template <typename TJobOf>
void SubmitForEveryPage(const GuestBlock& block, std::uint32_t& stamp, TJobOf&& jobOf) {
    std::vector<std::uint32_t> commands;
    for (std::uint32_t first = 0; first < Pages; first += JobsTogether) {
        commands.clear();
        AppendFlatGroups(commands);
        AppendBarrier(commands);
        for (auto page = first; page < std::min(first + JobsTogether, Pages); ++page) {
            const Job job = jobOf(page);
            std::array<std::uint32_t, 12> user{};
            std::ranges::copy(DescriptorOf(block.Address(job.from), job.readable), user.begin());
            std::ranges::copy(DescriptorOf(block.Address(job.to), sizeof(Line)), user.begin() + 4);
            std::ranges::copy(DescriptorOf(block.Address(ConstantsOffset), 16u), user.begin() + 8);
            AppendProgram(commands, AddressOf(Code.data()), Words, user);
            AppendDispatch(commands);
        }
        Submit(commands, Finished, ++stamp);
    }
}

class Beside {
public:
    explicit Beside(const GuestBlock& block)
        : thread([this, &block, before = Loop::Counts().dispatches] {
              for (std::uint32_t round = 1; !stops.load(std::memory_order_relaxed); ++round) {
                  const auto page = Loop::Counts().dispatches - before + round % PagesAhead;
                  if (page >= Pages) continue;
                  *reinterpret_cast<volatile std::uint32_t*>(block.Data(page * PageStride + GameWord)) = round;
                  RouteMemory::ConsumeNow();
              }
          }) {}
    ~Beside() {
        stops.store(true, std::memory_order_relaxed);
        thread.join();
    }

private:
    std::atomic<bool> stops{false};
    std::thread thread;
};

[[nodiscard]] std::size_t RunLap(std::uint32_t lap, std::uint32_t& stamp) {
    const GuestBlock block(BlockBytes);
    const std::array<std::uint32_t, 2> constants{lap * 7919u + 17u, lap * 104729u + 3u};
    Line source;
    for (std::uint32_t word = 0; word < Words; ++word) source[word] = lap * 15485863u + word * 1299709u;
    std::memcpy(block.Data(SourceOffset), source.data(), sizeof(source));
    std::memcpy(block.Data(ConstantsOffset), constants.data(), sizeof(constants));
    const auto pageOf = [](std::uint32_t page) { return page * PageStride; };
    const auto resultOf = [](std::uint32_t page) { return ResultsOffset + page * ResultStride; };
    SubmitForEveryPage(block, stamp, [&](std::uint32_t page) { return Job{pageOf(page) & ~(ResidentStride - 1u), resultOf(page), ResidentStride}; });
    AwaitFinished(Finished, stamp);
    {
        const Beside beside(block);
        SubmitForEveryPage(block, stamp, [&](std::uint32_t page) { return Job{SourceOffset, pageOf(page)}; });
        AwaitFinished(Finished, stamp);
    }
    SubmitForEveryPage(block, stamp, [&](std::uint32_t page) { return Job{pageOf(page), resultOf(page)}; });
    AwaitFinished(Finished, stamp);
    const auto wanted = worked(worked(source, constants), constants);
    std::size_t lost = 0;
    for (std::uint32_t page = 0; page < Pages; ++page) {
        Line found{};
        AgcDriver::GuestMemory::Read(block.Address(resultOf(page)), std::as_writable_bytes(std::span(found)), 4);
        if (found == wanted) continue;
        if (lost++ < 4u) std::printf("lap %u, page %u: the result of its first write is %s\n", lap, page, found == worked(Line{}, constants) ? "gone, the page is as the game left it" : "wrong");
    }
    return lost;
}

[[nodiscard]] std::uint32_t lapCount() {
    const char* value = std::getenv("AGC_FIRST_WRITE_LAPS");
    return value != nullptr ? static_cast<std::uint32_t>(std::strtoul(value, nullptr, 10)) : 12u;
}

}

int main() {
    try {
        RegisterProgram(Program, std::span(Code).first(CodeWords), Code.data());
        std::uint32_t stamp = 0;
        std::size_t lost = 0;
        const auto laps = lapCount();
        for (std::uint32_t lap = 0; lap < laps; ++lap) lost += RunLap(lap, stamp);
        Require(Loop::WaitCaughtUp(std::chrono::seconds(20)), "the recorder did not catch up");
        const auto shorts = Record::ShortDispatchesRecorded();
        const auto counts = Loop::Counts();
        AgcDriverShutdown_nid_postfix();
        std::printf("%u laps, %llu dispatches, %llu refused, %llu on the short path, %zu of %u first writes lost\n", laps, static_cast<unsigned long long>(counts.dispatches), static_cast<unsigned long long>(counts.refused), static_cast<unsigned long long>(shorts), lost, laps * Pages);
        if (lost != 0u || shorts < counts.dispatches / 4u) return 1;
        std::puts("unified first write tests passed");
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
