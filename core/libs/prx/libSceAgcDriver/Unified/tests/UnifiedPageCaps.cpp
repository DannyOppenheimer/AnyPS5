#include "prx/libc/include/PageCaps.hpp"
#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <random>
#include <thread>
#include <vector>

namespace {

using GuestArena::PageCaps;

constexpr std::uintptr_t Page = PageCaps::PageBytes;

int failures = 0;

void Expect(bool condition, const char* what) {
    if (condition) return;
    std::fprintf(stderr, "FAIL: %s\n", what);
    ++failures;
}

void testAgainstAList(std::uintptr_t base, std::uint32_t seed) {
    constexpr std::size_t Pages = 3000;
    const auto caps = std::make_unique<PageCaps>();
    std::vector<std::uint8_t> list(Pages, 0u);
    std::mt19937 random(seed);
    const auto at = [&](std::size_t page) { return base + page * Page; };
    bool same = true;
    for (int round = 0; round < 6000 && same; ++round) {
        const auto first = random() % Pages;
        const auto last = std::min<std::size_t>(Pages, first + 1u + (random() % 8u == 0u ? random() % Pages : random() % 40u));
        const auto cap = static_cast<std::uint8_t>(random() % 3u);
        caps->Set(at(first), at(last), cap);
        std::fill(list.begin() + static_cast<std::ptrdiff_t>(first), list.begin() + static_cast<std::ptrdiff_t>(last), cap);
        const auto from = random() % Pages;
        const auto to = from + 1u + random() % (Pages - from);
        const auto begin = list.begin() + static_cast<std::ptrdiff_t>(from);
        const auto end = list.begin() + static_cast<std::ptrdiff_t>(to);
        same = same && caps->At(at(from)) == list[from] && caps->At(at(from) + Page - 1u) == list[from];
        same = same && caps->Count(at(from), at(to)) == static_cast<std::size_t>(std::count_if(begin, end, [](auto held) { return held != 0u; }));
        same = same && caps->AnyIn(at(from), at(to)) == std::any_of(begin, end, [](auto held) { return held != 0u; });
        same = same && caps->RunEnd(at(from), at(to)) == at(static_cast<std::size_t>(std::find_if(begin, end, [&](auto held) { return held != list[from]; }) - list.begin()));
    }
    Expect(same, "caps are what a plain list says");
    Expect(caps->At(at(Pages + 5000u)) == 0u && !caps->AnyIn(at(Pages), at(Pages + 100000u)), "pages nobody touched have no cap");
}

void testNeighboursSetSideBySide() {
    constexpr std::size_t Threads = 6;
    constexpr std::size_t Block = 16;
    constexpr std::uintptr_t Base = 0x500000000u;
    const auto caps = std::make_unique<PageCaps>();
    std::atomic<int> wrong{0};
    std::vector<std::thread> threads;
    for (std::size_t thread = 0; thread < Threads; ++thread) {
        threads.emplace_back([&, thread] {
            std::mt19937 random(static_cast<std::uint32_t>(thread) + 1u);
            std::array<std::uint8_t, Block> mine{};
            const auto at = [&](std::size_t page) { return Base + (thread * Block + page) * Page; };
            for (int round = 0; round < 60000; ++round) {
                const auto first = random() % Block;
                const auto last = std::min<std::size_t>(Block, first + 1u + random() % 4u);
                const auto cap = static_cast<std::uint8_t>(random() % 3u);
                caps->Set(at(first), at(last), cap);
                std::fill(mine.begin() + static_cast<std::ptrdiff_t>(first), mine.begin() + static_cast<std::ptrdiff_t>(last), cap);
                const auto asked = random() % Block;
                if (caps->At(at(asked)) != mine[asked]) ++wrong;
            }
        });
    }
    for (auto& thread : threads) thread.join();
    Expect(wrong == 0, "blocks beside each other keep their own caps");
}

void testEdges() {
    const auto caps = std::make_unique<PageCaps>();
    constexpr std::uintptr_t Region = std::uintptr_t{1} << 34u;
    caps->Set(Region * 3u - Page, Region * 3u + 2u * Page, 1u);
    Expect(caps->At(Region * 3u - Page) == 1u && caps->At(Region * 3u + Page) == 1u && caps->At(Region * 3u + 2u * Page) == 0u, "a run goes across two regions");
    Expect(caps->Count(0u, Region * 8u) == 3u && caps->AnyIn(0u, Region * 8u), "a wide question finds three pages");
    Expect(caps->RunEnd(Region * 3u - Page, Region * 8u) == Region * 3u + 2u * Page, "the run ends behind its last page");
    caps->Set(0u, Region * 8u, 0u);
    Expect(caps->Count(0u, Region * 8u) == 0u, "a wide opening leaves none");
    caps->Set(std::uintptr_t{1} << 48u, (std::uintptr_t{1} << 48u) + Page, 2u);
    Expect(caps->At(std::uintptr_t{1} << 48u) == 0u && !caps->AnyIn(Page, Page), "addresses no process has and empty ranges are left alone");
}

}

int main() {
    testAgainstAList(0x500000000u, 1u);
    testAgainstAList((std::uintptr_t{1} << 34u) * 5u - 1500u * Page, 2u);
    testAgainstAList(0x7ff600000000u + 7u * Page, 3u);
    testNeighboursSetSideBySide();
    testEdges();
    if (failures != 0) {
        std::fprintf(stderr, "%d failure(s)\n", failures);
        return 1;
    }
    std::puts("unified page cap tests passed");
    return 0;
}
