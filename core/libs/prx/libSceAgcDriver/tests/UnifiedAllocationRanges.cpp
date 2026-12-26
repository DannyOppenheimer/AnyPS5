#include "prx/libSceAgcDriver/Unified/include/AllocationRanges.hpp"
#include <cstdio>
#include <map>
#include <random>

using namespace AgcDriver::Unified;

namespace {

int failures = 0;

void check(bool condition, const char* text) {
    if (condition) return;
    std::printf("FAIL: %s\n", text);
    ++failures;
}

struct Change {
    std::uint64_t generation = 0;
    std::uint64_t begin = 0;
    std::uint64_t end = 0;
};

std::map<std::uint64_t, std::uint64_t> ranges;
std::vector<Change> changeLog;
std::uint64_t generation = 1;
bool complete = true;
std::uint64_t lookups = 0;

std::optional<AllocationSpan> lookup(std::uint64_t address) {
    lookups++;
    const auto next = ranges.upper_bound(address);
    if (next == ranges.begin()) return std::nullopt;
    const auto& [begin, end] = *std::prev(next);
    if (address >= end) return std::nullopt;
    return AllocationSpan{begin, end};
}

bool changesSince(std::uint64_t since, std::vector<std::pair<std::uint64_t, std::uint64_t>>& spans, std::uint64_t& current) {
    current = generation;
    if (!complete) return false;
    for (const auto& change : changeLog) {
        if (change.generation > since) spans.emplace_back(change.begin, change.end);
    }
    return true;
}

using Ranges = AllocationRanges<lookup, changesSince>;

void change(std::uint64_t begin, std::uint64_t end) {
    changeLog.push_back({++generation, begin, end});
}

void reset() {
    ranges.clear();
    changeLog.clear();
    generation = 1;
    complete = true;
    lookups = 0;
}

void testUnrelatedChangeKeepsRanges() {
    reset();
    ranges = {{0x1000, 0x2000}, {0x8000, 0x9000}};
    Ranges held;
    check(held.Find(0x1800, generation)->end == 0x2000 && held.Find(0x8000, generation)->end == 0x9000 && lookups == 2u, "two ranges take two lookups");
    ranges[0x20000] = 0x21000;
    change(0x20000, 0x21000);
    check(held.Find(0x1000, generation)->end == 0x2000 && held.Find(0x8fff, generation)->end == 0x9000 && lookups == 2u, "an unrelated change made a range be looked up again");
    check(!held.Find(0x5000, generation), "an address outside every range was found");
}

void testNeighbourMerges() {
    reset();
    ranges = {{0x1000, 0x2000}};
    Ranges held;
    check(held.Find(0x1000, generation)->end == 0x2000, "the range is found");
    ranges[0x1000] = 0x3000;
    change(0x2000, 0x3000);
    check(held.Find(0x1000, generation)->end == 0x3000, "a range grown at its end kept its old end");
}

void testUnmapAndIncompleteLog() {
    reset();
    ranges = {{0x1000, 0x4000}};
    Ranges held;
    check(held.Find(0x3000, generation).has_value(), "the range is found");
    ranges = {{0x1000, 0x2000}};
    change(0x2000, 0x4000);
    check(!held.Find(0x3000, generation) && held.Find(0x1000, generation)->end == 0x2000, "an unmapped part was still found");
    ranges = {{0x1000, 0x1800}};
    ++generation;
    complete = false;
    check(held.Find(0x1000, generation)->end == 0x1800, "an incomplete change log kept a range");
}

void testRandomChanges() {
    reset();
    std::mt19937_64 random(7u);
    Ranges held;
    for (std::uint32_t round = 0; round < 200000u; ++round) {
        if (random() % 8u == 0u) {
            const auto begin = (random() % 256u) * 0x1000u;
            const auto end = begin + (1u + random() % 16u) * 0x1000u;
            std::map<std::uint64_t, std::uint64_t> next;
            for (const auto& [from, to] : ranges) {
                if (from < begin) next[from] = std::min(to, begin);
                if (to > end) next[std::max(from, end)] = to;
            }
            if (random() % 2u == 0u) {
                auto first = begin;
                auto past = end;
                if (const auto after = next.find(end); after != next.end()) {
                    past = after->second;
                    next.erase(after);
                }
                for (const auto& [from, to] : next) {
                    if (to == begin) first = from;
                }
                next[first] = past;
            }
            ranges = std::move(next);
            change(begin, end);
            if (changeLog.size() > 64u) changeLog.erase(changeLog.begin(), changeLog.begin() + 32);
        }
        const auto address = random() % 0x110000u;
        const auto next = ranges.upper_bound(address);
        const bool inside = next != ranges.begin() && address < std::prev(next)->second;
        const auto found = held.Find(address, generation);
        if (found.has_value() != inside || (inside && (found->begin != std::prev(next)->first || found->end != std::prev(next)->second))) {
            check(false, "a random change left a wrong range");
            return;
        }
    }
    check(lookups < 200000u, "every find looked the range up");
}

}

int main() {
    testUnrelatedChangeKeepsRanges();
    testNeighbourMerges();
    testUnmapAndIncompleteLog();
    testRandomChanges();
    if (failures != 0) return 1;
    std::printf("allocation range tests passed\n");
    return 0;
}
