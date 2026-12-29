#include "prx/libSceAgcDriver/Unified/include/SampleFold.hpp"
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <random>
#include <vector>

using AgcDriver::Unified::SampleFold;

namespace {

int failures = 0;

void Expect(bool condition, const char* what) {
    if (condition) return;
    std::fprintf(stderr, "FAIL: %s\n", what);
    ++failures;
}

bool apart(std::vector<std::uint64_t> targets) {
    return SampleFold::SlotsApart(targets);
}

bool apartByEveryPair(const std::vector<std::uint64_t>& targets) {
    for (std::size_t left = 0; left < targets.size(); ++left) {
        for (std::size_t right = left + 1u; right < targets.size(); ++right) {
            for (std::uint64_t mine = 0; mine < 16u; ++mine) {
                for (std::uint64_t other = 0; other < 16u; ++other) {
                    const auto a = targets[left] + mine * SampleFold::SlotStride;
                    const auto b = targets[right] + other * SampleFold::SlotStride;
                    if (a < b + SampleFold::SlotBytes && b < a + SampleFold::SlotBytes) return false;
                }
            }
        }
    }
    return true;
}

void testQueries() {
    Expect(apart({}) && apart({0x1000}), "no dump and one dump are apart");
    Expect(apart({0x1000, 0x1008}), "the two dumps of a query lie between each other's slots");
    Expect(!apart({0x1000, 0x1000}), "a counter dumped twice is not apart");
    Expect(!apart({0x1000, 0x10f0}), "the last slot of one dump and the first of another are the same");
    Expect(apart({0x1000, 0x1100, 0x1008, 0x1108}), "two queries side by side are apart in any order");
    Expect(!apart({0x1000, 0x1004}) && !apart({0x1000, 0x100c}), "slots shifted by a word overlap");
    Expect(apart({0x1000, 0x10f8}), "a dump right behind the last slot of another is apart");
}

void testAgainstEveryPair() {
    std::mt19937 random(5u);
    int held = 0, refused = 0;
    for (int round = 0; round < 4000; ++round) {
        std::vector<std::uint64_t> targets(2u + random() % 7u);
        for (auto& target : targets) target = 0x10000u + (round % 3 == 0 ? 4u : 8u) * (random() % (round % 2 == 0 ? 700u : 90u));
        const bool expected = apartByEveryPair(targets);
        ++(expected ? held : refused);
        if (apart(targets) == expected) continue;
        Expect(false, "the quick answer differs from the one of every pair of slots");
        return;
    }
    Expect(held > 300 && refused > 300, "both answers came up often enough");
}

}

int main() {
    testQueries();
    testAgainstEveryPair();
    if (failures != 0) return 1;
    std::puts("sample fold tests passed");
    return 0;
}
