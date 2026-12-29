#include "prx/libSceAgcDriver/Unified/include/LandingBytes.hpp"
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <random>
#include <span>
#include <vector>

namespace {

using AgcDriver::Unified::Loop::LandingBytes;

int failures = 0;

void Expect(bool condition, const char* what) {
    if (condition) return;
    std::fprintf(stderr, "FAIL: %s\n", what);
    ++failures;
}

std::vector<std::byte> bytesOf(std::size_t count, std::uint8_t value) { return std::vector<std::byte>(count, std::byte{value}); }

struct Run {
    std::uint64_t address = 0;
    std::vector<std::byte> bytes;
};

std::vector<Run> runsOf(const LandingBytes& joined) {
    std::vector<Run> runs;
    joined.ForEachRun([&](std::uint64_t address, std::span<const std::byte> bytes) { runs.push_back({address, {bytes.begin(), bytes.end()}}); });
    return runs;
}

void clearAndDumpsBecomeOneRun() {
    constexpr std::uint64_t Slot = 0x300001100ull;
    LandingBytes joined;
    joined.Begin(Slot);
    Expect(joined.Takes(Slot, 256u), "a cleared slot starts a run");
    joined.Put(Slot, bytesOf(256u, 0u));
    for (const auto dump : {Slot, Slot + 8u}) {
        Expect(joined.Takes(dump, 248u), "a dump into the cleared slot joins it");
        for (std::uint64_t block = 0; block < 16u; ++block) joined.Put(dump + block * 16u, bytesOf(8u, dump == Slot ? 1u : 2u));
    }
    const auto runs = runsOf(joined);
    Expect(runs.size() == 1u && runs[0].address == Slot && runs[0].bytes.size() == 256u, "the clear and both dumps are one run");
    bool right = true;
    for (std::size_t at = 0; right && at < runs[0].bytes.size(); ++at) right = runs[0].bytes[at] == std::byte{at / 8u % 2u == 0u ? std::uint8_t{1} : std::uint8_t{2}};
    Expect(right, "each counter word holds the value of its own dump");
}

void aLoneDumpLeavesItsGaps() {
    constexpr std::uint64_t Slot = 0x300002000ull;
    LandingBytes joined;
    joined.Begin(Slot + 8u);
    for (std::uint64_t block = 0; block < 16u; ++block) joined.Put(Slot + 8u + block * 16u, bytesOf(8u, 7u));
    const auto runs = runsOf(joined);
    Expect(runs.size() == 16u && runs[0].address == Slot + 8u && runs[15].address == Slot + 8u + 240u && runs[3].bytes.size() == 8u, "a lone dump writes its sixteen words and nothing between them");
}

void whatDoesNotFitIsRefused() {
    LandingBytes joined;
    joined.Begin(0x1000u);
    joined.Put(0x1000u, bytesOf(16u, 1u));
    Expect(!joined.Takes(0x1014u, 8u), "bytes behind a gap start a run of their own");
    Expect(!joined.Takes(0xff8u, 8u), "bytes in front of the first ones start a run of their own");
    Expect(!joined.Takes(0x1002u, 4u) && !joined.Takes(0x1004u, 3u), "only whole words join");
    Expect(joined.Takes(0x1010u, LandingBytes::Room - 16u) && !joined.Takes(0x1010u, LandingBytes::Room - 12u), "a run ends at its room");
    Expect(joined.Takes(0x1010u, 0u), "nothing always fits");
}

void randomPiecesMatchAMap() {
    std::mt19937 random(20261229u);
    LandingBytes joined;
    for (std::uint32_t round = 0; round < 400u; ++round) {
        const std::uint64_t first = 0x40000000ull + (random() % 1024u) * 4u;
        joined.Begin(first);
        std::map<std::uint64_t, std::byte> expected;
        std::uint64_t end = first;
        for (std::uint32_t piece = 0; piece < 1u + random() % 24u; ++piece) {
            const auto address = first + (random() % ((end - first) / 4u + 1u)) * 4u;
            const auto count = static_cast<std::size_t>(random() % 48u) * 4u;
            if (!joined.Takes(address, count)) continue;
            std::vector<std::byte> bytes(count);
            for (auto& byte : bytes) byte = static_cast<std::byte>(random());
            joined.Put(address, bytes);
            for (std::size_t at = 0; at < count; ++at) expected[address + at] = bytes[at];
            end = std::max(end, address + count);
        }
        std::map<std::uint64_t, std::byte> found;
        std::uint64_t behind = 0;
        bool apart = true;
        for (const auto& run : runsOf(joined)) {
            apart = apart && !run.bytes.empty() && (behind == 0u || run.address > behind);
            behind = run.address + run.bytes.size();
            for (std::size_t at = 0; at < run.bytes.size(); ++at) found[run.address + at] = run.bytes[at];
        }
        Expect(apart, "runs are in order and do not touch");
        Expect(found == expected, "the runs hold the newest byte of every place that was written");
        if (failures != 0) return;
    }
}

}

int main() {
    clearAndDumpsBecomeOneRun();
    aLoneDumpLeavesItsGaps();
    whatDoesNotFitIsRefused();
    randomPiecesMatchAMap();
    if (failures != 0) return 1;
    std::puts("landing bytes: all passed");
    return 0;
}
