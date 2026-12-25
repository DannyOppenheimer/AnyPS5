#include "prx/libSceAgcDriver/Unified/include/EarlyResolve.hpp"
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>

using namespace AgcDriver::Unified::EarlyResolve;

namespace {

int failures = 0;

void Expect(bool condition, const char* what) {
    if (condition) return;
    std::fprintf(stderr, "FAIL: %s\n", what);
    ++failures;
}

constexpr std::uint64_t Base = 0x10000;

struct Memory {
    std::array<std::byte, 0x20000> bytes{};
    Range gpu{};
    Range table{};
    bool tableWhole = true;
    std::uint64_t drops = 0;
};

Memory& memory() {
    static Memory held;
    return held;
}

bool overlap(const Range& range, std::uint64_t address, std::uint64_t bytes) {
    return range.second != 0u && address < range.first + range.second && address + bytes > range.first;
}

constexpr Access Fake{
    [](std::uint64_t address, std::uint64_t bytes) { return !overlap(memory().table, address, bytes) ? Follow::None : memory().tableWhole ? Follow::All : Follow::Part; },
    [](std::uint64_t address, std::span<std::byte> out) {
        if (address < Base || address + out.size() > Base + memory().bytes.size()) return false;
        std::memcpy(out.data(), memory().bytes.data() + (address - Base), out.size());
        return true;
    },
    [](std::uint64_t address, std::uint64_t bytes) { return overlap(memory().gpu, address, bytes); },
    [] { return memory().drops; },
};

void reset() {
    memory() = Memory{};
    for (std::size_t index = 0; index < memory().bytes.size(); ++index) memory().bytes[index] = static_cast<std::byte>(index * 7u);
}

void poke(std::uint64_t address) {
    memory().bytes[address - Base] ^= std::byte{1};
}

void testUnchanged() {
    reset();
    const auto witness = Witness::Take({{Base + 64, 32}, {Base, 16}, {0, 8}, {Base + 512, 0}, {Base, 16}}, Fake);
    Expect(witness.Bytes() == 48u, "each range is held once, empty ones not at all");
    Expect(witness.Check(Fake) == Verdict::Holds, "unchanged memory holds");
    poke(Base + 16);
    poke(Base + 96);
    Expect(witness.Check(Fake) == Verdict::Holds, "a write beside the ranges does not count");
}

void testChanged() {
    for (const auto at : {Base, Base + 15, Base + 64, Base + 95}) {
        reset();
        const auto witness = Witness::Take({{Base, 16}, {Base + 64, 32}}, Fake);
        poke(at);
        Expect(witness.Check(Fake) == Verdict::Changed, "a changed byte is seen");
        poke(at);
        Expect(witness.Check(Fake) == Verdict::Holds, "the same content holds again");
    }
    reset();
    const auto large = Witness::Take({{Base + 8, 5000}, {Base + 6000, 3000}}, Fake);
    Expect(large.Check(Fake) == Verdict::Holds, "a range longer than one compare step holds");
    poke(Base + 8 + 4999);
    Expect(large.Check(Fake) == Verdict::Changed, "its last byte is compared");
    poke(Base + 8 + 4999);
    poke(Base + 6000 + 1024);
    Expect(large.Check(Fake) == Verdict::Changed, "the range after it is compared at its own place");
}

void testGpuWrites() {
    reset();
    const auto witness = Witness::Take({{Base, 16}, {Base + 64, 32}}, Fake);
    memory().gpu = {Base + 128, 64};
    Expect(witness.Check(Fake) == Verdict::Holds, "a GPU write elsewhere does not count");
    memory().gpu = {Base + 80, 4};
    Expect(witness.Check(Fake) == Verdict::GpuWritten, "a GPU write that has not landed is seen before any byte changes");
    Expect(Witness::Take({{Base + 64, 32}}, Fake).Check(Fake) == Verdict::Unsure, "memory the GPU still owned when it was read is not known");
    memory().gpu = {};
    Expect(Witness::Unknown().Check(Fake) == Verdict::Unsure, "a decode without a witness never holds");
}

void testUnreadable() {
    reset();
    Expect(Witness::Take({{Base - 8, 16}}, Fake).Check(Fake) == Verdict::Unsure, "unreadable memory is not known");
    Expect(Witness::Take({{Base, Witness::MaxBytes}}, Fake).Check(Fake) == Verdict::Holds, "the largest amount is held");
    Expect(Witness::Take({{Base, Witness::MaxBytes}, {Base + Witness::MaxBytes, 1}}, Fake).Check(Fake) == Verdict::Unsure, "more than that is not known");
    Expect(Witness::Take({{Base, ~std::uint64_t{0}}}, Fake).Check(Fake) == Verdict::Unsure, "a range without an end is not known");
}

void testFollowedTables() {
    reset();
    memory().table = {Base + 256, 256};
    const auto witness = Witness::Take({{Base, 16}, {Base + 320, 32}}, Fake);
    Expect(witness.Bytes() == 16u, "a followed table is not held");
    poke(Base + 320);
    memory().gpu = {Base + 256, 256};
    Expect(witness.Check(Fake) == Verdict::Holds, "later updates of a followed table do not count");
    memory().drops++;
    Expect(witness.Check(Fake) == Verdict::TableDropped, "a dropped table does");
    memory().gpu = {};
    const auto plain = Witness::Take({{Base, 16}}, Fake);
    memory().drops++;
    Expect(plain.Check(Fake) == Verdict::Holds, "a decode that read no table does not care");
    memory().tableWhole = false;
    Expect(Witness::Take({{Base + 320, 32}}, Fake).Check(Fake) == Verdict::Unsure, "a table followed in part is not known");
}

void testCovers() {
    reset();
    const auto witness = Witness::Take({{Base + 64, 32}, {Base, 16}}, Fake);
    const std::array<Range, 3> same{Range{Base, 16}, Range{Base + 64, 32}, Range{0, 4}};
    const std::array<Range, 1> longer{Range{Base, 20}};
    const std::array<Range, 1> other{Range{Base + 32, 16}};
    Expect(witness.Covers(same), "the same reads are covered in any order");
    Expect(!witness.Covers(longer) && !witness.Covers(other), "a longer or another read is not");
}

void testTurnKeepers() {
    TurnKeepers keepers;
    Expect(!keepers.Keeps(5) && keepers.Size() == 0u, "no program keeps its turn at first");
    Expect(keepers.Add(5) && !keepers.Add(5), "a program is added once");
    Expect(keepers.Keeps(5) && !keepers.Keeps(6), "only that program keeps its turn");
    for (std::uint64_t program = 100; keepers.Size() < TurnKeepers::MaxPrograms; ++program) keepers.Add(program);
    Expect(!keepers.Add(7) && keepers.Keeps(7), "a full list makes every program keep its turn");
}

}

int main() {
    testUnchanged();
    testChanged();
    testGpuWrites();
    testUnreadable();
    testFollowedTables();
    testCovers();
    testTurnKeepers();
    if (failures == 0) std::puts("unified early resolve tests passed");
    return failures == 0 ? 0 : 1;
}
